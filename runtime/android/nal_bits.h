// The bits of an H.265 parameter set, as libmediandk's MP4 parser and writer read them.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace minato::mp4 {

// NALBitReader's reading of a NAL unit's RBSP, ABitReader's semantics and all: an emulation prevention byte (a 3
// after two zeros) skipped, up to 4 bytes taken into the reservoir at a time, a read past the end failing after it
// took what was left (`over` set, as overRead), a read of more than 32 bits failing at once.
struct NalBits {
    const uint8_t* data;
    size_t size;
    uint32_t reservoir = 0;
    size_t left = 0;  // bits in the reservoir
    int zeros = 0;
    bool over = false;

    bool fill() {
        if (size == 0) {
            over = true;
            return false;
        }
        reservoir = 0;
        size_t count = 0;
        while (size > 0 && count < 4) {
            const bool prevention = zeros >= 2 && *data == 3;
            zeros = *data == 0 ? zeros + 1 : 0;
            if (!prevention) {
                reservoir = reservoir << 8 | *data;
                count++;
            }
            data++;
            size--;
        }
        left = 8 * count;
        reservoir = left == 0 ? 0 : reservoir << (32 - left);
        return true;
    }
    bool get(size_t count, uint32_t* out) {
        if (count > 32) return false;
        uint64_t result = 0;
        while (count > 0) {
            if (left == 0 && !fill()) return false;
            const size_t part = count < left ? count : left;
            if (part == 0) continue;  // a fill of an emulation prevention byte alone (ABitReader takes 0 bits)
            result = result << part | reservoir >> (32 - part);
            reservoir = part == 32 ? 0 : reservoir << part;
            left -= part;
            count -= part;
        }
        *out = static_cast<uint32_t>(result);
        return true;
    }
    uint32_t get_or(size_t count, uint32_t fallback) {
        uint32_t value = fallback;
        get(count, &value);
        return value;
    }
    void skip(size_t count) {
        uint32_t ignored = 0;
        for (; count > 32; count -= 32) {
            if (!get(32, &ignored)) return;
        }
        if (count > 0) get(count, &ignored);
    }
    // parseUEWithFallback, whose skipUE and skipSE read the same bits.
    uint32_t ue(uint32_t fallback) {
        uint32_t zero_bits = 0;
        while (get_or(1, 1) == 0) zero_bits++;
        if (zero_bits >= 32) {
            skip(zero_bits);
            return fallback;
        }
        uint32_t value = 0;
        return get(zero_bits, &value) ? value + (1u << zero_bits) - 1 : fallback;
    }
};

}  // namespace minato::mp4
