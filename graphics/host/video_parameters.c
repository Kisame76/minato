/* The reorder depth of an H.264 or HEVC stream from its SPS, its parameter sets' IDs, and the sets a slice and a PPS
   name (ADR-0060 e2b3, video_parameters.h). The bytes are the guest's, so every read is bounded: emulation
   prevention bytes go into a copy of at most 4096 bytes (a slice's first 64 alone), each bit is read inside it, an
   Exp-Golomb code has at most 31 leading zeros, each count the syntax loops over is checked against the standard's
   limit before the loop, and each ID against the standard's. A parse that fails answers -1. */
#include "video_parameters.h"

#include <stdint.h>
#include <string.h>

enum { max_sps = 4096, max_depth = 16 };

struct bits {
    uint8_t bytes[max_sps];
    size_t size, at;  // `at` in bits
    int failed;
};

/* Copies the NAL unit's payload after its header, without emulation prevention bytes (00 00 03). */
static int load(struct bits *bits, const uint8_t *nal, size_t size, size_t header) {
    if (nal == NULL || size <= header || size > max_sps) return 0;
    bits->size = 0, bits->at = 0, bits->failed = 0;
    int zeros = 0;
    for (size_t index = header; index < size; index++) {
        if (zeros >= 2 && nal[index] == 3) {
            zeros = 0;
            continue;
        }
        bits->bytes[bits->size++] = nal[index];
        zeros = nal[index] == 0 ? zeros + 1 : 0;
    }
    return 1;
}

static uint32_t u(struct bits *bits, unsigned count) {
    uint32_t value = 0;
    for (unsigned n = 0; n < count; n++) {
        if (bits->at >= bits->size * 8) {
            bits->failed = 1;
            return 0;
        }
        value = (value << 1) | ((bits->bytes[bits->at / 8] >> (7 - bits->at % 8)) & 1u);
        bits->at++;
    }
    return value;
}

static void skip(struct bits *bits, size_t count) {
    if (count > bits->size * 8 - bits->at) {
        bits->failed = 1;
        bits->at = bits->size * 8;
        return;
    }
    bits->at += count;
}

static uint32_t ue(struct bits *bits) {
    unsigned zeros = 0;
    while (!bits->failed && u(bits, 1) == 0) {
        if (++zeros > 31) {
            bits->failed = 1;
            return 0;
        }
    }
    if (bits->failed) return 0;
    const uint64_t value = ((uint64_t)1 << zeros) - 1 + u(bits, zeros);
    if (value > UINT32_MAX) {
        bits->failed = 1;
        return 0;
    }
    return (uint32_t)value;
}

static int32_t se(struct bits *bits) {
    const uint32_t code = ue(bits);
    return code % 2 != 0 ? (int32_t)((code + 1) / 2) : -(int32_t)(code / 2);
}

/* ue with an upper limit; beyond it the parse fails. */
static uint32_t ue_max(struct bits *bits, uint32_t limit) {
    const uint32_t value = ue(bits);
    if (value > limit) bits->failed = 1;
    return value;
}

/* H.264's scaling_list (7.3.2.1.1.1): only read past. */
static void avc_scaling_list(struct bits *bits, int size) {
    int32_t last = 8, next = 8;
    for (int j = 0; j < size && !bits->failed; j++) {
        if (next != 0) {
            const int32_t delta = se(bits);
            if (delta < -128 || delta > 127) {
                bits->failed = 1;
                return;
            }
            next = (last + delta + 256) % 256;
        }
        last = next == 0 ? last : next;
    }
}

/* H.264's hrd_parameters (E.1.2): only read past. */
static void avc_hrd(struct bits *bits) {
    const uint32_t count = ue_max(bits, 31) + 1;
    u(bits, 8);
    for (uint32_t n = 0; n < count && !bits->failed; n++) {
        ue(bits), ue(bits), u(bits, 1);
    }
    u(bits, 20);
}

/* H.264's MaxDpbMbs by level_idc (Table A-1); 0 for a level it does not have. */
static uint32_t avc_max_dpb_mbs(uint32_t level) {
    switch (level) {
        case 9: case 10: return 396;
        case 11: return 900;
        case 12: case 13: case 20: return 2376;
        case 21: return 4752;
        case 22: case 30: return 8100;
        case 31: return 18000;
        case 32: return 20480;
        case 40: case 41: return 32768;
        case 42: return 34816;
        case 50: return 110400;
        case 51: case 52: return 184320;
        case 60: case 61: case 62: return 696320;
        default: return 0;
    }
}

int minato_avc_reorder_depth(const uint8_t *sps, size_t size) {
    static __thread struct bits bits;
    if (!load(&bits, sps, size, 1) || (sps[0] & 0x1f) != 7) return -1;
    const uint32_t profile = u(&bits, 8);
    u(&bits, 8);  // the constraint flags
    const uint32_t level = u(&bits, 8);
    ue_max(&bits, 31);  // seq_parameter_set_id
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
        profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        const uint32_t chroma = ue_max(&bits, 3);
        if (chroma == 3) u(&bits, 1);
        ue_max(&bits, 6), ue_max(&bits, 6), u(&bits, 1);
        if (u(&bits, 1)) {  // seq_scaling_matrix_present_flag
            for (int list = 0; list < (chroma != 3 ? 8 : 12) && !bits.failed; list++) {
                if (u(&bits, 1)) avc_scaling_list(&bits, list < 6 ? 16 : 64);
            }
        }
    }
    ue_max(&bits, 12);  // log2_max_frame_num_minus4
    const uint32_t poc_type = ue_max(&bits, 2);
    if (poc_type == 0) {
        ue_max(&bits, 12);
    } else if (poc_type == 1) {
        u(&bits, 1), se(&bits), se(&bits);
        const uint32_t cycle = ue_max(&bits, 255);
        for (uint32_t n = 0; n < cycle && !bits.failed; n++) se(&bits);
    }
    ue_max(&bits, 16), u(&bits, 1);  // max_num_ref_frames, gaps_in_frame_num_value_allowed_flag
    const uint32_t width_mbs = ue_max(&bits, 1023) + 1, height_units = ue_max(&bits, 1023) + 1;
    const uint32_t frame_mbs_only = u(&bits, 1);
    if (!frame_mbs_only) u(&bits, 1);
    u(&bits, 1);
    if (u(&bits, 1)) ue(&bits), ue(&bits), ue(&bits), ue(&bits);  // the cropping
    int depth = -1;
    if (u(&bits, 1)) {  // vui_parameters_present_flag (E.1.1)
        if (u(&bits, 1) && u(&bits, 8) == 255) u(&bits, 32);
        if (u(&bits, 1)) u(&bits, 1);
        if (u(&bits, 1)) {
            u(&bits, 4);
            if (u(&bits, 1)) u(&bits, 24);
        }
        if (u(&bits, 1)) ue(&bits), ue(&bits);
        if (u(&bits, 1)) skip(&bits, 65);
        const uint32_t nal_hrd = u(&bits, 1);
        if (nal_hrd) avc_hrd(&bits);
        const uint32_t vcl_hrd = u(&bits, 1);
        if (vcl_hrd) avc_hrd(&bits);
        if (nal_hrd || vcl_hrd) u(&bits, 1);
        u(&bits, 1);
        if (u(&bits, 1)) {  // bitstream_restriction_flag
            u(&bits, 1), ue(&bits), ue(&bits), ue(&bits), ue(&bits);
            depth = (int)ue_max(&bits, max_depth);  // max_num_reorder_frames
            ue_max(&bits, max_depth);
        }
    }
    if (bits.failed) return -1;
    if (depth >= 0) return depth;
    if (profile == 66) return 0;  // Baseline has no B slices: frames come in decode order
    // Without a restriction, a decoder holds as many frames as the level's DPB has room for (A.3.1 h).
    const uint32_t mbs = avc_max_dpb_mbs(level);
    const uint64_t frame = (uint64_t)width_mbs * height_units * (frame_mbs_only ? 1 : 2);
    if (mbs == 0 || frame == 0) return max_depth;
    const uint64_t frames = mbs / frame;
    return frames > max_depth ? max_depth : (int)frames;
}

/* HEVC's profile_tier_level (7.3.3) with its sub-layers: only read past. */
static void hevc_profile_tier_level(struct bits *bits, uint32_t sub_layers) {
    skip(bits, 96);  // the general profile, tier and level
    uint32_t profile_present[8] = {0}, level_present[8] = {0};
    for (uint32_t n = 0; n < sub_layers; n++) {
        profile_present[n] = u(bits, 1);
        level_present[n] = u(bits, 1);
    }
    if (sub_layers > 0) skip(bits, 2 * (8 - sub_layers));
    for (uint32_t n = 0; n < sub_layers; n++) {
        if (profile_present[n]) skip(bits, 88);
        if (level_present[n]) skip(bits, 8);
    }
}

int minato_hevc_reorder_depth(const uint8_t *sps, size_t size) {
    static __thread struct bits bits;
    if (!load(&bits, sps, size, 2) || ((sps[0] >> 1) & 0x3f) != 33) return -1;
    u(&bits, 4);  // sps_video_parameter_set_id
    const uint32_t sub_layers = u(&bits, 3);  // sps_max_sub_layers_minus1
    if (sub_layers > 6) return -1;
    u(&bits, 1);
    hevc_profile_tier_level(&bits, sub_layers);
    ue_max(&bits, 15);  // sps_seq_parameter_set_id
    if (ue_max(&bits, 3) == 3) u(&bits, 1);  // chroma_format_idc, separate_colour_plane_flag
    ue(&bits), ue(&bits);  // the picture's size
    if (u(&bits, 1)) ue(&bits), ue(&bits), ue(&bits), ue(&bits);  // the conformance window
    ue_max(&bits, 8), ue_max(&bits, 8), ue_max(&bits, 12);  // bit depths, log2_max_pic_order_cnt_lsb_minus4
    const uint32_t all_layers = u(&bits, 1);  // sps_sub_layer_ordering_info_present_flag
    uint32_t depth = 0;
    for (uint32_t n = all_layers ? 0 : sub_layers; n <= sub_layers && !bits.failed; n++) {
        ue_max(&bits, max_depth);
        depth = ue_max(&bits, max_depth);  // sps_max_num_reorder_pics: the highest sub-layer's last
        ue(&bits);
    }
    return bits.failed ? -1 : (int)depth;
}

int minato_avc_parameter_set_id(const uint8_t *nal, size_t size) {
    static __thread struct bits bits;
    if (!load(&bits, nal, size, 1)) return -1;
    uint32_t id;
    if ((nal[0] & 0x1f) == 7) {
        u(&bits, 24);  // profile_idc, the constraint flags, level_idc
        id = ue_max(&bits, 31);
    } else if ((nal[0] & 0x1f) == 8) {
        id = ue_max(&bits, 255);
    } else {
        return -1;
    }
    return bits.failed ? -1 : (int)id;
}

int minato_hevc_parameter_set_id(const uint8_t *nal, size_t size) {
    static __thread struct bits bits;
    if (!load(&bits, nal, size, 2)) return -1;
    const unsigned kind = (nal[0] >> 1) & 0x3f;
    uint32_t id;
    if (kind == 32) {
        id = u(&bits, 4);
    } else if (kind == 33) {
        u(&bits, 4);
        const uint32_t sub_layers = u(&bits, 3);
        if (sub_layers > 6) return -1;
        u(&bits, 1);
        hevc_profile_tier_level(&bits, sub_layers);
        id = ue_max(&bits, 15);
    } else if (kind == 34) {
        id = ue_max(&bits, 63);
    } else {
        return -1;
    }
    return bits.failed ? -1 : (int)id;
}

/* A slice's header lies in its first bytes: past them, the slice's data is not read. */
enum { slice_header = 64 };

int minato_avc_slice_pps_id(const uint8_t *nal, size_t size) {
    static __thread struct bits bits;
    if (nal == NULL || size == 0 || (nal[0] & 0x1f) < 1 || (nal[0] & 0x1f) > 5) return -1;
    if (!load(&bits, nal, size < slice_header ? size : slice_header, 1)) return -1;
    ue(&bits);           // first_mb_in_slice
    ue_max(&bits, 9);    // slice_type
    const uint32_t id = ue_max(&bits, 255);
    return bits.failed ? -1 : (int)id;
}

int minato_avc_pps_sps_id(const uint8_t *nal, size_t size) {
    static __thread struct bits bits;
    if (!load(&bits, nal, size, 1) || (nal[0] & 0x1f) != 8) return -1;
    ue_max(&bits, 255);  // pic_parameter_set_id
    const uint32_t id = ue_max(&bits, 31);
    return bits.failed ? -1 : (int)id;
}

int minato_hevc_slice_pps_id(const uint8_t *nal, size_t size) {
    static __thread struct bits bits;
    if (nal == NULL || size == 0) return -1;
    const unsigned kind = (nal[0] >> 1) & 0x3f;
    if (kind > 21 || (kind > 9 && kind < 16)) return -1;
    if (!load(&bits, nal, size < slice_header ? size : slice_header, 2)) return -1;
    u(&bits, 1);  // first_slice_segment_in_pic_flag
    if (kind >= 16) u(&bits, 1);  // an IRAP picture's no_output_of_prior_pics_flag
    const uint32_t id = ue_max(&bits, 63);
    return bits.failed ? -1 : (int)id;
}

int minato_hevc_pps_sps_id(const uint8_t *nal, size_t size) {
    static __thread struct bits bits;
    if (!load(&bits, nal, size, 2) || ((nal[0] >> 1) & 0x3f) != 34) return -1;
    ue_max(&bits, 63);  // pps_pic_parameter_set_id
    const uint32_t id = ue_max(&bits, 15);
    return bits.failed ? -1 : (int)id;
}

/* `size` bytes as they are, without emulation prevention, at most the reader's; 0 for none. */
static int load_plain(struct bits *bits, const uint8_t *bytes, size_t size) {
    if (bytes == NULL || size == 0) return 0;
    bits->size = size < max_sps ? size : max_sps, bits->at = 0, bits->failed = 0;
    memcpy(bits->bytes, bytes, bits->size);
    return 1;
}

/* An uncompressed header's first fields (VP9's 6.2): 1 with the profile and, unless the frame is an earlier one shown
   again, `key` and `shown`; 0 for bytes that begin no frame. */
static int vp9_frame(struct bits *bits, const uint8_t *frame, size_t size, uint32_t *profile, int *key, int *shown) {
    if (!load_plain(bits, frame, size < slice_header ? size : slice_header) || u(bits, 2) != 2) return 0;
    *profile = u(bits, 1);
    *profile |= u(bits, 1) << 1;
    if (*profile == 3 && u(bits, 1) != 0) return 0;  // reserved_zero
    const int again = u(bits, 1) != 0;               // show_existing_frame
    *key = !again && u(bits, 1) == 0;
    *shown = again || u(bits, 1) != 0;
    return !bits->failed;
}

/* The frames of a VP9 unit: a superframe's, whose index (Annex B) is its marker, each frame's size and the marker
   again, or the unit alone. Their count with their lengths, some of which may be 0; 0 for an index whose sizes lie. */
static size_t vp9_frames(const uint8_t *unit, size_t size, size_t lengths[8]) {
    if (unit == NULL || size == 0) return 0;
    const uint8_t marker = unit[size - 1];
    const size_t frames = (marker & 7u) + 1, bytes = (marker >> 3 & 3u) + 1, index = 2 + frames * bytes;
    lengths[0] = size;
    if ((marker & 0xe0) != 0xc0 || size < index || unit[size - index] != marker) return 1;
    size_t left = size - index;
    const uint8_t *sizes = unit + left + 1;
    for (size_t frame = 0; frame < frames; frame++) {
        size_t length = 0;
        for (size_t byte = 0; byte < bytes; byte++) length |= (size_t)sizes[frame * bytes + byte] << (8 * byte);
        if (length > left) return 0;
        lengths[frame] = length, left -= length;
    }
    return frames;
}

/* A key frame's configuration; 0 for another frame, and for one it cannot read or vpcC cannot describe. */
static int vp9_key_config(const uint8_t *frame, size_t size, struct minato_stream_config *config) {
    static __thread struct bits bits;
    // VP9's color_space as the matrix coefficients of ISO/IEC 23091-2: unknown, BT.601, BT.709, SMPTE 170, SMPTE 240,
    // BT.2020, reserved, RGB.
    static const uint8_t matrices[] = {2, 6, 1, 6, 7, 9, 2, 0};
    uint32_t profile = 0;
    int key = 0, shown = 0;
    if (!vp9_frame(&bits, frame, size, &profile, &key, &shown) || !key) return 0;
    u(&bits, 1);  // error_resilient_mode
    if (u(&bits, 24) != 0x498342) return 0;
    const uint32_t depth = profile >= 2 ? (u(&bits, 1) ? 12 : 10) : 8, space = u(&bits, 3);
    uint32_t full = 1, across = 1, down = 1;
    if (space != 7) {
        full = u(&bits, 1);
        if (profile & 1) across = u(&bits, 1), down = u(&bits, 1), u(&bits, 1);
    } else {
        if (!(profile & 1)) return 0;
        across = 0, down = 0, u(&bits, 1);
    }
    const uint32_t width = u(&bits, 16) + 1, height = u(&bits, 16) + 1;
    if (bits.failed || (down && !across)) return 0;  // 4:4:0: vpcC's chromaSubsampling has no value for it
    const uint32_t chroma = down ? 1 : across ? 2 : 3;
    memset(config, 0, sizeof *config);
    config->width = width, config->height = height;
    // Version 1, no flags; the profile; no level; the depth, the chroma and the range; the primaries and the transfer
    // unspecified; the matrix; no codec initialization data.
    const uint8_t record[] = {1, 0, 0, 0, (uint8_t)profile, 0, (uint8_t)(depth << 4 | chroma << 1 | full), 2, 2,
                              matrices[space], 0, 0};
    memcpy(config->record, record, sizeof record);
    config->record_size = sizeof record;
    return 1;
}

int minato_vp9_config(const uint8_t *unit, size_t size, struct minato_stream_config *config) {
    size_t lengths[8], at = 0;
    const size_t frames = config != NULL ? vp9_frames(unit, size, lengths) : 0;
    for (size_t frame = 0; frame < frames; at += lengths[frame++]) {
        if (vp9_key_config(unit + at, lengths[frame], config)) return 1;
    }
    return 0;
}

int minato_vp9_hidden(const uint8_t *unit, size_t size) {
    static __thread struct bits bits;
    size_t lengths[8], at = 0;
    const size_t frames = vp9_frames(unit, size, lengths);
    uint32_t profile = 0;
    int key = 0, shown = 0;
    for (size_t frame = 0; frame < frames; at += lengths[frame++]) {
        if (lengths[frame] == 0) continue;
        if (!vp9_frame(&bits, unit + at, lengths[frame], &profile, &key, &shown) || shown) return 0;
    }
    return at > 0;
}

/* An unsigned leb128 (AV1's 4.10.5) at `*at`, which goes past it; UINT64_MAX for one that does not end. */
static uint64_t leb128(const uint8_t *bytes, size_t size, size_t *at) {
    uint64_t value = 0;
    for (unsigned n = 0; n < 8 && *at < size; n++) {
        const uint8_t byte = bytes[(*at)++];
        value |= (uint64_t)(byte & 0x7f) << (7 * n);
        if ((byte & 0x80) == 0) return value;
    }
    return UINT64_MAX;
}

/* `count` bits as 0, and past them. */
static void erase(struct bits *bits, size_t count) {
    const size_t from = bits->at;
    skip(bits, count);
    for (size_t at = from; at < bits->at; at++) bits->bytes[at / 8] &= (uint8_t)~(0x80u >> at % 8);
}

/* An AV1 sequence header's payload (5.5) into the size and av1C. */
static int av1_sequence(const uint8_t *payload, size_t size, struct minato_stream_config *config) {
    static __thread struct bits bits;
    if (!load_plain(&bits, payload, size)) return 0;
    const uint32_t profile = u(&bits, 3);
    if (profile > 2) return 0;
    u(&bits, 1);  // still_picture
    const int reduced = u(&bits, 1) != 0;
    uint32_t level = 0, tier = 0;
    if (reduced) {
        level = u(&bits, 5);
    } else {
        int model = 0;
        uint32_t delay_bits = 0;
        if (u(&bits, 1)) {                       // timing_info_present_flag
            skip(&bits, 64);                     // num_units_in_display_tick, time_scale
            if (u(&bits, 1)) (void)ue(&bits);    // equal_picture_interval's num_ticks_per_picture_minus_1
            model = u(&bits, 1) != 0;            // decoder_model_info_present_flag
            if (model) {
                delay_bits = u(&bits, 5) + 1;    // buffer_delay_length_minus_1
                skip(&bits, 32 + 5 + 5);
            }
        }
        const int delays = u(&bits, 1) != 0;     // initial_display_delay_present_flag
        const uint32_t points = u(&bits, 5) + 1;
        for (uint32_t point = 0; point < points; point++) {
            skip(&bits, 12);                     // operating_point_idc
            const uint32_t its_level = u(&bits, 5), its_tier = its_level > 7 ? u(&bits, 1) : 0;
            if (point == 0) level = its_level, tier = its_tier;
            // operating_parameters_info: the decoder's and the encoder's buffer delay, low_delay_mode_flag. A header
            // repeated between key frames may change these alone (7.5), and the stream then stays the same one.
            if (model && u(&bits, 1)) erase(&bits, 2 * delay_bits + 1);
            if (delays && u(&bits, 1)) skip(&bits, 4);
        }
    }
    const uint32_t width_bits = u(&bits, 4) + 1, height_bits = u(&bits, 4) + 1;
    const uint32_t width = u(&bits, width_bits) + 1, height = u(&bits, height_bits) + 1;
    if (!reduced && u(&bits, 1)) skip(&bits, 4 + 3);  // the frame IDs' lengths
    skip(&bits, 3);  // use_128x128_superblock, enable_filter_intra, enable_intra_edge_filter
    if (!reduced) {
        skip(&bits, 4);  // interintra and masked compound, warped motion, dual filter
        const int hint = u(&bits, 1) != 0;
        if (hint) skip(&bits, 2);  // enable_jnt_comp, enable_ref_frame_mvs
        const uint32_t screen = u(&bits, 1) ? 2 : u(&bits, 1);
        if (screen > 0 && u(&bits, 1) == 0) skip(&bits, 1);  // seq_choose_integer_mv, seq_force_integer_mv
        if (hint) skip(&bits, 3);  // order_hint_bits_minus_1
    }
    skip(&bits, 3);  // enable_superres, enable_cdef, enable_restoration
    const uint32_t high = u(&bits, 1), twelve = profile == 2 && high ? u(&bits, 1) : 0;
    const uint32_t gray = profile == 1 ? 0 : u(&bits, 1);
    uint32_t primaries = 2, transfer = 2, matrix = 2, across = 1, down = 1, position = 0;
    if (u(&bits, 1)) primaries = u(&bits, 8), transfer = u(&bits, 8), matrix = u(&bits, 8);
    if (gray) {
        u(&bits, 1);  // color_range
    } else if (primaries == 1 && transfer == 13 && matrix == 0) {
        across = 0, down = 0;
    } else {
        u(&bits, 1);  // color_range
        if (profile == 1) {
            across = 0, down = 0;
        } else if (profile == 2) {
            across = twelve ? u(&bits, 1) : 1;
            down = twelve && across ? u(&bits, 1) : 0;
        }
        if (across && down) position = u(&bits, 2);
    }
    if (bits.failed) return 0;
    memset(config, 0, sizeof *config);
    config->width = width, config->height = height;
    config->record[0] = 0x81;  // marker, version 1
    config->record[1] = (uint8_t)(profile << 5 | level);
    config->record[2] =
        (uint8_t)(tier << 7 | high << 6 | twelve << 5 | gray << 4 | across << 3 | down << 2 | position);
    config->record_size = 4;  // the fourth byte: no initial_presentation_delay
    // The sequence header itself, from which VideoToolbox takes the colors and the range, with its size.
    if (size <= sizeof config->record - 4 - 3) {
        uint8_t *obu = config->record + 4;
        *obu++ = 0x0a;
        if (size >= 0x80) *obu++ = (uint8_t)(size | 0x80);
        *obu++ = (uint8_t)(size >= 0x80 ? size >> 7 : size);
        memcpy(obu, bits.bytes, size);
        config->record_size = (uint32_t)(obu + size - config->record);
    }
    return 1;
}

int minato_av1_config(const uint8_t *unit, size_t size, struct minato_stream_config *config) {
    if (unit == NULL || config == NULL) return 0;
    size_t at = size >= 4 && unit[0] == 0x81 ? 4 : 0;  // av1C's own bytes; no OBU's header has the first bit
    while (at < size) {
        const uint8_t header = unit[at++];
        if ((header & 0x80) != 0) return 0;
        if ((header & 4) != 0) at++;  // the extension
        if (at > size) return 0;
        uint64_t length = size - at;
        if ((header & 2) != 0) length = leb128(unit, size, &at);
        if (length > size - at) return 0;
        if ((header >> 3 & 15) == 1) return av1_sequence(unit + at, (size_t)length, config);
        at += (size_t)length;
    }
    return 0;
}
