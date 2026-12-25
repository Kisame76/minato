// libmediandk.so's AMediaCodec (ADR-0060 e2b3): the codec core, which the framework's MediaCodec natives run on too.
// Minato's codecs are video decoders on the host's (video_decoder in guest_interface.h): c2.apple.avc.decoder and
// c2.apple.hevc.decoder, and on a device whose VideoToolbox has them c2.apple.vp9.decoder and c2.apple.av1.decoder
// (elsewhere they are not in the list and cannot be made); and the audio decoders (e2f) under Android's names with
// their OMX.google aliases, as Android 15 lists them: c2.android.aac.decoder, c2.android.mp3.decoder,
// c2.android.flac.decoder and c2.android.opus.decoder on the host's (audio_codec), and c2.android.raw.decoder in the
// guest; and two encoders, c2.apple.avc.encoder on the host's (video_encoder) and c2.android.aac.encoder with its
// OMX.google alias, on the host's (audio_codec's encoder ops). Crypto and the other encoders are not here: their calls
// answer AMEDIA_ERROR_UNSUPPORTED, and another encoder or type cannot be made (NULL), as on a device without it.
// - States as Android's: made, configured (configure), started (start: the host's decoder), and back to made at
//   stop, which ends the asynchronous mode too, and at reset, which every state and an error lead to. flush keeps the
//   codec started; in asynchronous mode it is flushed then, without a callback until start [verified:
//   media-codec-flush-test]. A call in the wrong state answers AMEDIA_ERROR_INVALID_OPERATION.
// - Input: four buffers of max-input-size bytes (the format's, else width x height x 3 / 2, at least 1 MiB, with
//   max-width and max-height where those are larger); a queued one is copied at once, so its buffer is free again; the
//   units the host does not take yet wait in order and go at the next call, so that queueInputBuffer never fails for a
//   host that is behind.
// - Output: eight buffers. Each call pumps the host: queued units in, decoded frames out into free output buffers,
//   NV12 (COLOR_FormatYUV420SemiPlanar, 21) with the host's rows. INFO_OUTPUT_FORMAT_CHANGED comes before the first
//   frame and before a frame of another size, which the stream may change to at any key frame (adaptive playback); the
//   output format has the size, stride, slice height, color format and the crop ("crop", a rect,
//   AMEDIAFORMAT_KEY_DISPLAY_CROP). The change rides the buffer it comes with, after every frame of the old size, and
//   a buffer the app holds keeps its own format (AMediaCodec_getBufferFormat) [verified: media-codec-adaptive-test].
//   The end of the stream is an output buffer of size 0 with AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM.
// - A wait (dequeue with a timeout) polls the host every 2 ms, as its decoder calls back on its own threads. A flush,
//   stop, reset or delete on another thread ends it with AMEDIA_ERROR_INVALID_OPERATION, as Android cancels a pending
//   dequeue; the delete frees the codec after the last wait has ended.
// - Asynchronous mode (setAsyncNotifyCallback before configure): a thread of the codec's, from start to stop, pumps
//   and calls the app back: each free input buffer once, the format, each output buffer, outside the codec's lock.
// - Surface output (ADR-0060 e2c): configured with a window of libnativewindow's queue (a SurfaceTexture's, an
//   ImageReader's, an AImageReader's), the host keeps the frames and an output buffer holds a frame's token, with no
//   bytes (getOutputBuffer NULL, as Android's) and the frame's NV12 size as its BufferInfo size; the output format's
//   color format is COLOR_FormatSurface. releaseOutputBuffer with render dequeues a slot of the window in the frame's
//   size, whatever its consumer's default size, as Android's codec does, has the host draw the frame into its buffer
//   and queues it at the frame's time (or releaseOutputBufferAtTime's), else the frame
//   goes undrawn; setOutputSurface changes the window to another queue's. The codec claims the window as its producer
//   from configure to its end (minato_ANativeWindow_claim, as Android's codec connects to its surface): a CPU lock, a
//   writer, an EGL window surface or another codec on it is refused after the claim, so that no other producer holds
//   the slots its render dequeues under the codec's lock.
// - A host window (a SurfaceView's, the activity's; ADR-0060 e2c3) has no slots: the host draws a rendered frame into
//   the window's layer itself (RENDER_WINDOW), presented at once or at releaseOutputBufferAtTime's time, stretched or
//   cropped by setVideoScalingMode's mode. The codec claims it as a queue window, so that a CPU lock, an EGL window
//   surface, a Vulkan surface and another codec are refused on it after the claim, and an EGL window surface or a
//   Vulkan surface made before refuses the claim (AMEDIA_ERROR_UNKNOWN, as Android's connect fails there [verified:
//   media-window-test]). The host does not hold one producer per window: the claim is the guest's. Once the window
//   is gone (the SurfaceView's surface destroyed), the codec releases itself, as Android 15's does [verified:
//   media-window-test]: every call
//   that sets or runs it answers AMEDIA_ERROR_INVALID_OPERATION, its thread joined at the delete.
// - Frames rendered (AMediaCodec_setOnFrameRenderedCallback, MediaCodec's OnFrameRenderedListener): each frame drawn
//   into any surface, reported after its render with its time and the buffer's timestamp, the frame's time in
//   nanoseconds or releaseOutputBufferAtTime's, as Android 15 reports them [verified: media-window-test]; on the
//   thread that released it, outside the codec's lock.
// - Audio (e2f): the AAC decoder decodes each queued unit as an output buffer is free, one unit per buffer at the
//   unit's time, 16-bit PCM interleaved; csd-0's AudioSpecificConfig, or a unit queued with
//   BUFFER_FLAG_CODEC_CONFIG, configures it. Android trims what comes out as CCodec's SkipCutBuffer does [verified:
//   media-codec-audio-test]: the format's encoder-delay frames are skipped from the start, and again after each
//   flush, and encoder-padding frames are held back from buffer to buffer, so that the end of the stream drops them.
//   The output format is C2SoftAacDec's: audio/raw with its rate, channels and channel mask, encoder-delay and
//   encoder-padding as configured, and its fixed DRC and batch keys; configure's has the format's rate and channels
//   with channel mask 0. A format change rides the buffer it comes with: INFO_OUTPUT_FORMAT_CHANGED comes when that
//   buffer would. A flush before the app has seen a decoded format brings configure's again, alone (no buffer with
//   it), and the decoded one after it, as Android 15's resume reports them [verified: media-codec-audio-test and
//   media-codec-decoders-test]. A buffer whose frames the trimming took is given out empty, as Android's are.
// - MP3, FLAC and raw (e2f.2), as Android 15's C2SoftMp3Dec, C2SoftFlacDec and C2SoftRawDec [verified:
//   media-codec-decoders-test]. Their output formats have no channel mask nor AAC's keys; FLAC's and raw's have the PCM
//   encoding, 16-bit or float as configured (raw's also 8-bit, 24-bit packed and 32-bit). The trimming above is theirs
//   too. MP3: a buffer's frames, split by their headers, decode into one output buffer, at the time of the first unit
//   since the start or a flush plus the frames given since; the host's codec is made from the first frame's header, and
//   again from a header of another rate or channels, whose delay the new codec cuts where C2SoftMp3Dec goes on, so that
//   it comes as silence (a named limit: the new codec starts without the bit reservoir); a frame whose side information
//   pvmp3 refuses never goes to the host, and it and a frame the host decodes to nothing give silence, as
//   C2SoftMp3Dec's recoverable errors do; the end of the stream adds the 529 frames of silence that C2SoftMp3Dec adds
//   for the delay it cut from the start. FLAC: csd-0's metadata, or the first unit's, gives STREAMINFO to the host, one
//   frame a unit (after a frame the host cannot decode, none until a flush, as libFLAC under C2SoftFlacDec), its
//   samples shifted to 16 bits or made float as FLACDecoder does. Raw: each unit's bytes come out as they went in, in
//   whole frames. For every audio codec, a unit queued with the end of the stream comes out as its frames and then the
//   end on its own, as CCodec's buffer channel splits it; and a format of another rate or channels than the trimming's
//   (configure's, then the last such change's) trims anew, as CCodecBuffers' updateSkipCutBuffer: the frames held back
//   are dropped, and configure's delay is skipped and its padding held again, each times the new rate over the
//   trimming's, as it scales them.
// - Opus (ADR-0060 e2), as Android 15's C2SoftOpusDec [verified: media-codec-opus-test, media-extractor-ogg-test]:
//   its first three units, from csd-0, csd-1 and csd-2 or queued, flagged as codec config or not, are its
//   configuration: OpusHead (or Android's unified csd-0 with its AOPUSHDR, AOPUSDLY and AOPUSPRL parts), then the
//   codec delay and the seek pre-roll in nanoseconds; a flagged unit after them is ignored. OpusHead goes to the
//   host's decoder (mapping family 0, one or two channels: a named limit, Android decodes up to 8), its output gain
//   is applied here. The codec delay's frames are discarded at time 0 and the seek pre-roll's after a flush; a packet
//   whose frames are all discarded gives no output buffer, as C2SoftOpusDec's empty work. A packet libopus refuses
//   (no frames, more than 120 ms) and a configuration it refuses are the codec's error. Input buffers of 5760 bytes;
//   the output format is the decoder's 48000 Hz and OpusHead's channels, with configure's channel mask.
// - Vorbis, as Android 15's C2SoftVorbisDec [verified: media-extractor-vorbis-test]: c2.android.vorbis.decoder
//   and OMX.google.vorbis.decoder, decoded in the guest by stb_vorbis (vorbis_codec.h): its first two units, from csd-0
//   and csd-1 or queued, flagged or not, are the identification and the setup header; every packet after them ends in
//   the 4 bytes of its page's sample count (OggExtractor's), which cut the frames of the page's last packet; the first
//   packet after a start or a flush gives no frames and so no output buffer. The output format is the stream's rate
//   and channels, with configure's channel mask. Named limit: stb_vorbis decodes streams of up to 16 channels; where
//   Android's libvorbis decodes 8, the same channels come out here.
// - The AAC encoder (c2.android.aac.encoder), as Android 15's C2SoftAacEnc under CCodec: configured with
//   CONFIGURE_FLAG_ENCODE, 16-bit PCM at one of its rates (8000 to 48000 Hz) in one or two channels (a named limit:
//   Android encodes up to six), the format's bit rate (64000 without one, kept to 8000 to 960000) and AAC-LC (a named
//   limit: another profile is encoded as LC, logged once, as C2SoftAacEnc does with one it does not know). The host's
//   encoder is made at configure. The first input brings csd-0 first, the AudioSpecificConfig, as a buffer with
//   BUFFER_FLAG_CODEC_CONFIG at the input's time, with the format change that carries it as csd-0 (CCodec's). Then
//   each unit, raw AAC-LC of 1024 frames, at C2SoftAacEnc's time: the first input's for the first unit, then the
//   time of the frame where the unit before it ends, counted from the input buffer that holds that frame (an input
//   time before the end of the input before it counts from that end). The end of the stream drains the host's
//   encoder, where C2SoftAacEnc drops its last frames: the units after it, the last with END_OF_STREAM when the end
//   came with bytes, else an empty buffer with it at the end's time. The host's delay (AudioToolbox's 2112 frames) is
//   in the units, as FDK's is on Android. flush makes the host's encoder anew and begins the times anew, as
//   C2SoftAacEnc's onFlush_sm; csd-0 does not come again, but its format does where the app does not have it yet
//   [verified: media-codec-encoder-test].
//   Input buffers of 8192 bytes, or the format's max-input-size where larger.
// - The H.264 encoder (c2.apple.avc.encoder), the host's, under CCodec's rules: configured with CONFIGURE_FLAG_ENCODE,
//   an even size of up to 4096 x 4096, a frame rate, a key frame interval and a bit rate (without which CCodec refuses
//   it; constant quality needs a quality instead and is encoded at a bit rate of the size, a named limit: no Apple
//   chip's H.264 encoder has it). The host's encoder is made at configure. Input is YUV 4:2:0 in rows of the picture's
//   size, which an app that ignores the input format's stride and slice height writes as well: NV12 for
//   COLOR_FormatYUV420Flexible and the semiplanar formats, I420 for the planar ones, which goes to the host as NV12.
//   A queued frame is the whole buffer's, whatever its size, as CCodec's graphic buffers are. The first output is the
//   SPS and PPS as a buffer with BUFFER_FLAG_CODEC_CONFIG at the first frame's time, with the format change that
//   carries them as csd-0 and csd-1; then a unit a frame, none reordered, Annex B, at the frame's time. They come again
//   only where they change. The end of the stream is on the last frame's unit when it came with a frame, else on an
//   empty buffer. setParameters takes request-sync (the next frame queued is a key frame) and video-bitrate. After a
//   flush the first unit is a key frame.
// - Its input surface (AMediaCodec_createInputSurface, or a persistent one set by AMediaCodec_setInputSurface, both
//   between configure and start) is a queue of libnativewindow's of the encoder's size, whose frames none drops: the
//   producer waits once every slot is out. A thread of the codec's (the feeder) takes them from start to stop, by the
//   rules of Android's GraphicBufferSource: each at its time in the queue plus time-offset-us, one not later than the
//   frame before it dropped; none while drop-input-frames suspends (from drop-start-time-us on, when given); the
//   latest again, up to ten times, each repeat-previous-frame-after without another. The host reads the frame's buffer
//   during the call, so its slot is free again after it. There are no input buffers then; signalEndOfInputStream ends
//   the stream after the frames queued before it, on an empty buffer. The surface ends with the codec's stop or
//   delete, a persistent one with its window. A capture-rate more than twice the frame rate, or less than half of it,
//   makes slow motion or a time lapse: the frames' times come out times the one over the other. max-fps-to-encoder is
//   not taken (a named limit).
// - After an error has reached the app, stop and flush answer AMEDIA_ERROR_INVALID_OPERATION (Android's error state)
//   [verified: media-codec-opus-test]; the delete still ends the codec.
// Bionic's C library and pthreads alone, as the rest of runtime/android: no C++ library.
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "APKRuntime/buffer_queue.h"
#include "APKRuntime/guest_interface.h"
#include "APKRuntime/media_codec.h"
#include "vorbis_codec.h"

// libm's (its math.h clashes with the NDK's float.h here).
extern "C" double pow(double, double);

namespace {

constexpr int kInputs = 4, kOutputs = 8;
/// The frames an input surface's encoder may hold: with two more for the producer, six slots.
constexpr int32_t kSurfaceFrames = 4;
/// GraphicBufferSource's kRepeatLastFrameCount.
constexpr int kRepeats = 10;
constexpr int kActions = 8;
constexpr int32_t kColorFormatYuv420SemiPlanar = 21, kColorFormatSurface = 0x7f000789;
constexpr int32_t kColorFormatYuv420Flexible = 0x7f420888;

// libnativewindow's private functions (APKRT_PRIVATE) for a surface's queue, looked up once (no C++ runtime, so
// pthread_once rather than a function's static).
struct WindowFunctions {
    decltype(&minato_ANativeWindow_isQueue) is_queue = nullptr;
    decltype(&minato_ANativeWindow_dequeue) dequeue = nullptr;
    decltype(&minato_ANativeWindow_queueWith) queue = nullptr;
    decltype(&minato_ANativeWindow_cancel) cancel = nullptr;
    decltype(&minato_ANativeWindow_claim) claim = nullptr;
    decltype(&minato_ANativeWindow_unclaim) unclaim = nullptr;
    decltype(&minato_ANativeWindow_getInfo) info = nullptr;
};

WindowFunctions found_window_functions;
pthread_once_t window_functions_once = PTHREAD_ONCE_INIT;

void find_window_functions() {
    if (void *library = dlopen("libnativewindow.so", RTLD_NOW)) {
        WindowFunctions &found = found_window_functions;
#define FIND(field, name) found.field = reinterpret_cast<decltype(found.field)>(dlsym(library, #name))
        FIND(is_queue, minato_ANativeWindow_isQueue);
        FIND(dequeue, minato_ANativeWindow_dequeue);
        FIND(queue, minato_ANativeWindow_queueWith);
        FIND(cancel, minato_ANativeWindow_cancel);
        FIND(claim, minato_ANativeWindow_claim);
        FIND(unclaim, minato_ANativeWindow_unclaim);
        FIND(info, minato_ANativeWindow_getInfo);
#undef FIND
    }
}

/// The functions, or NULL while any is missing.
const WindowFunctions *window_functions() {
    pthread_once(&window_functions_once, find_window_functions);
    const WindowFunctions &found = found_window_functions;
    return found.is_queue != nullptr && found.dequeue != nullptr && found.queue != nullptr && found.cancel != nullptr &&
                   found.claim != nullptr && found.unclaim != nullptr && found.info != nullptr
               ? &found
               : nullptr;
}

// Its consumer functions, for an encoder's input surface.
struct QueueFunctions {
    decltype(&minato_BufferQueue_create) create = nullptr;
    decltype(&minato_BufferQueue_setConsumer) consumer = nullptr;
    decltype(&minato_BufferQueue_keepFrames) keep = nullptr;
    decltype(&minato_BufferQueue_setDefaultSize) size = nullptr;
    decltype(&minato_BufferQueue_setDefaultFormat) format = nullptr;
    decltype(&minato_BufferQueue_acquire) acquire = nullptr;
    decltype(&minato_BufferQueue_releaseSlot) release_slot = nullptr;
    decltype(&minato_BufferQueue_hasProducer) has_producer = nullptr;
    decltype(&minato_BufferQueue_release) release = nullptr;
};

QueueFunctions found_queue_functions;
bool found_queue;
pthread_once_t queue_functions_once = PTHREAD_ONCE_INIT;

void find_queue_functions() {
    void *library = dlopen("libnativewindow.so", RTLD_NOW);
    if (library == nullptr) return;
    QueueFunctions &found = found_queue_functions;
#define FIND(field, name) (found.field = reinterpret_cast<decltype(found.field)>(dlsym(library, #name))) != nullptr
    found_queue = FIND(create, minato_BufferQueue_create) && FIND(consumer, minato_BufferQueue_setConsumer) &&
                  FIND(keep, minato_BufferQueue_keepFrames) && FIND(size, minato_BufferQueue_setDefaultSize) &&
                  FIND(format, minato_BufferQueue_setDefaultFormat) && FIND(acquire, minato_BufferQueue_acquire) &&
                  FIND(release_slot, minato_BufferQueue_releaseSlot) &&
                  FIND(has_producer, minato_BufferQueue_hasProducer) && FIND(release, minato_BufferQueue_release);
#undef FIND
}

const QueueFunctions *queue_functions() {
    pthread_once(&queue_functions_once, find_queue_functions);
    return found_queue ? &found_queue_functions : nullptr;
}

/// Whether a surface decoder draws into `window`: a queue's, with `host` 0, or a host window, with `host` its ID.
bool is_surface(ANativeWindow *window, uint64_t *host) {
    const WindowFunctions *functions = window_functions();
    if (functions == nullptr) return false;
    if (functions->is_queue(window) != 0) {
        *host = 0;
        return true;
    }
    minato_window_info info{};
    if (functions->info(window, &info) != 0 || info.id == 0) return false;
    *host = info.id;
    return true;
}

constexpr char kAacType[] = "audio/mp4a-latm", kAacDecoder[] = "c2.android.aac.decoder";
constexpr char kMp3Type[] = "audio/mpeg", kMp3Decoder[] = "c2.android.mp3.decoder";
constexpr char kFlacType[] = "audio/flac", kFlacDecoder[] = "c2.android.flac.decoder";
constexpr char kRawType[] = "audio/raw", kRawDecoder[] = "c2.android.raw.decoder";
constexpr char kOpusType[] = "audio/opus", kOpusDecoder[] = "c2.android.opus.decoder";
constexpr char kVorbisType[] = "audio/vorbis", kVorbisDecoder[] = "c2.android.vorbis.decoder";
constexpr char kAacEncoder[] = "c2.android.aac.encoder";
constexpr char kAvcType[] = "video/avc", kAvcEncoder[] = "c2.apple.avc.encoder";

// Decoders, then encoders, as media_codecs_sw.xml lists them.
const minato_media_codec_info kCodecs[] = {
    {"c2.apple.avc.decoder", "video/avc", 0, 1, "c2.apple.avc.decoder", 1},
    {"c2.apple.hevc.decoder", "video/hevc", 0, 1, "c2.apple.hevc.decoder", 1},
    {"c2.apple.vp9.decoder", "video/x-vnd.on2.vp9", 0, 1, "c2.apple.vp9.decoder", 1},
    {"c2.apple.av1.decoder", "video/av01", 0, 1, "c2.apple.av1.decoder", 1},
    {kAacDecoder, kAacType, 0, 0, kAacDecoder, 0},
    {"OMX.google.aac.decoder", kAacType, 0, 0, kAacDecoder, 0},
    {kMp3Decoder, kMp3Type, 0, 0, kMp3Decoder, 0},
    {"OMX.google.mp3.decoder", kMp3Type, 0, 0, kMp3Decoder, 0},
    {kFlacDecoder, kFlacType, 0, 0, kFlacDecoder, 0},
    {"OMX.google.flac.decoder", kFlacType, 0, 0, kFlacDecoder, 0},
    {kRawDecoder, kRawType, 0, 0, kRawDecoder, 0},
    {"OMX.google.raw.decoder", kRawType, 0, 0, kRawDecoder, 0},
    {kOpusDecoder, kOpusType, 0, 0, kOpusDecoder, 0},
    {"OMX.google.opus.decoder", kOpusType, 0, 0, kOpusDecoder, 0},
    {kVorbisDecoder, kVorbisType, 0, 0, kVorbisDecoder, 0},
    {"OMX.google.vorbis.decoder", kVorbisType, 0, 0, kVorbisDecoder, 0},
    {kAvcEncoder, kAvcType, 1, 1, kAvcEncoder, 1},
    {kAacEncoder, kAacType, 1, 0, kAacEncoder, 0},
    {"OMX.google.aac.encoder", kAacType, 1, 0, kAacEncoder, 0},
};

/// Raw's type of ours, beside the host's audio codec types: its samples are copied in the guest.
constexpr uint32_t kRawCodec = 0x100;
/// Vorbis's too: its packets are decoded in the guest, by stb_vorbis (vorbis_codec.h).
constexpr uint32_t kVorbisCodec = 0x101;
/// android.media.AudioFormat's PCM encodings.
constexpr int32_t kPcm16 = 2, kPcm8 = 3, kPcmFloat = 4, kPcm24Packed = 21, kPcm32 = 22;
/// The frames of C2SoftMp3Dec's decoder delay, which it cuts from the start and adds as silence at the end.
constexpr uint32_t kMp3Delay = 529;

/// A unit's flag of ours: BUFFER_FLAG_CODEC_CONFIG's configuration, not a unit to decode.
constexpr uint32_t kUnitConfig = 1u << 31;
/// Another: the video encoder's frame is to be a key frame.
constexpr uint32_t kUnitKey = 1u << 30;

uint32_t decoder_type(const char *type) {
    if (type == nullptr) return 0;
    if (strcasecmp(type, "video/avc") == 0) return APKRT_VIDEO_DECODER_AVC;
    if (strcasecmp(type, "video/hevc") == 0) return APKRT_VIDEO_DECODER_HEVC;
    if (strcasecmp(type, "video/x-vnd.on2.vp9") == 0) return APKRT_VIDEO_DECODER_VP9;
    if (strcasecmp(type, "video/av01") == 0) return APKRT_VIDEO_DECODER_AV1;
    return 0;
}

/// The audio codec type of a media type (the host's, or kRawCodec), 0 for none.
uint32_t audio_type(const char *type) {
    if (type == nullptr) return 0;
    if (strcasecmp(type, kAacType) == 0) return APKRT_AUDIO_CODEC_AAC;
    if (strcasecmp(type, kMp3Type) == 0) return APKRT_AUDIO_CODEC_MP3;
    if (strcasecmp(type, kFlacType) == 0) return APKRT_AUDIO_CODEC_FLAC;
    if (strcasecmp(type, kOpusType) == 0) return APKRT_AUDIO_CODEC_OPUS;
    if (strcasecmp(type, kVorbisType) == 0) return kVorbisCodec;
    return strcasecmp(type, kRawType) == 0 ? kRawCodec : 0;
}

/// A sample's bytes in a PCM encoding.
size_t sample_bytes(int32_t encoding) {
    return encoding == kPcm8 ? 1 : encoding == kPcm24Packed ? 3 : encoding == kPcmFloat || encoding == kPcm32 ? 4 : 2;
}

/// An MP3 frame's size, rate and channels from its header, as C2SoftMp3Dec's parseMp3Header reads them, Layer III
/// only; 0 for another header.
size_t mp3_frame(const uint8_t *header, int32_t *rate, int32_t *channels) {
    if (header[0] != 0xff || (header[1] & 0xe0) != 0xe0) return 0;
    const unsigned version = header[1] >> 3 & 3u, layer = header[1] >> 1 & 3u;
    const unsigned bitrate = header[2] >> 4, rate_index = header[2] >> 2 & 3u, padding = header[2] >> 1 & 1u;
    if (version == 1 || layer != 1 || bitrate == 0 || bitrate == 15 || rate_index == 3) return 0;
    static constexpr unsigned rates[] = {44100, 48000, 32000};
    static constexpr unsigned v1[] = {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static constexpr unsigned v2[] = {8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    const unsigned hz = rates[rate_index] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    *rate = static_cast<int32_t>(hz);
    *channels = (header[3] >> 6) == 3 ? 1 : 2;
    return (version == 3 ? 144000 * v1[bitrate - 1] : 72000 * v2[bitrate - 1]) / hz + padding;
}

/// Whether pvmp3_get_side_info refuses an MP3 frame of `size` bytes (SIDE_INFO_ERROR): a granule's channel whose
/// window switching has block type 0, or side information past the frame. C2SoftMp3Dec gives the frame as silence.
bool mp3_side_info_refused(const uint8_t *frame, size_t size, int32_t channels) {
    const bool mpeg1 = (frame[1] >> 3 & 3) == 3;
    size_t bit = (frame[1] & 1) == 0 ? 48 : 32;  // the header, and its CRC
    bit += mpeg1 ? 9 + (channels == 1 ? 5 : 3) + 4 * size_t(channels) : 8 + (channels == 1 ? 1 : 2);
    const int granules = mpeg1 ? 2 : 1;
    for (int granule = 0; granule < granules; granule++) {
        for (int channel = 0; channel < channels; channel++) {
            bit += 12 + 9 + 8 + (mpeg1 ? 4 : 9);
            if (bit + 1 + 22 + (mpeg1 ? 3 : 2) > size * 8) return true;
            const bool switching = (frame[bit >> 3] >> (7 - (bit & 7)) & 1) != 0;
            const int block_type = (frame[(bit + 1) >> 3] >> (7 - ((bit + 1) & 7)) & 1) << 1 |
                                   (frame[(bit + 2) >> 3] >> (7 - ((bit + 2) & 7)) & 1);
            if (switching && block_type == 0) return true;
            bit += 1 + 22 + (mpeg1 ? 3 : 2);
        }
    }
    return false;
}

/// STREAMINFO's 34 bytes in FLAC metadata ("fLaC" and its blocks, csd-0's or a config unit's); NULL where there is
/// none.
const uint8_t *flac_info(const uint8_t *data, size_t size) {
    if (data == nullptr || size < 8 || memcmp(data, "fLaC", 4) != 0) return nullptr;
    for (size_t at = 4; at + 4 <= size;) {
        const size_t length = size_t{data[at + 1]} << 16 | size_t{data[at + 2]} << 8 | data[at + 3];
        if ((data[at] & 0x7f) == 0) return length == 34 && at + 4 + length <= size ? data + at + 4 : nullptr;
        if ((data[at] & 0x80) != 0) return nullptr;
        at += 4 + length;
    }
    return nullptr;
}

/// The frames at 48000 Hz of a time in nanoseconds, as C2SoftOpusDec's ns_to_samples.
uint64_t opus_samples(uint64_t ns) {
    return static_cast<uint64_t>(static_cast<double>(ns) * 48000 / 1000000000);
}

/// An Opus decoder's first configuration as OpusHeader.cpp's GetOpusHeaderBuffers finds its parts: OpusHead whole
/// ("OpusHead", 19 to 276 bytes), or Android's unified one, OpusHead, the codec delay and the seek pre-roll after
/// their AOPUSHDR, AOPUSDLY and AOPUSPRL markers, each with its length; false for another.
struct OpusParts {
    const uint8_t *head, *delay, *pre_roll;  // the delay and pre-roll as 8 bytes of nanoseconds, NULL for none
    size_t head_size;
};

bool opus_parts(const uint8_t *data, size_t size, OpusParts *parts) {
    constexpr size_t kHeadLeast = 19, kHeadMost = 19 + 2 + 255, kPart = 8 + 8;
    *parts = OpusParts{};
    if (size < 8) return false;
    if (memcmp(data, "OpusHead", 8) == 0) {
        if (size < kHeadLeast || size > kHeadMost) return false;
        parts->head = data, parts->head_size = size;
        return true;
    }
    if (memcmp(data, "AOPUS", 5) != 0 || size < 3 * kPart + kHeadLeast + 16 || size > 3 * kPart + kHeadMost + 16) {
        return false;
    }
    bool found = false;
    for (size_t at = 0; at <= size - kPart;) {
        uint64_t length;
        memcpy(&length, data + at + 8, sizeof length);
        const bool head = memcmp(data + at, "AOPUSHDR", 8) == 0, delay = memcmp(data + at, "AOPUSDLY", 8) == 0;
        if (!head && !delay && memcmp(data + at, "AOPUSPRL", 8) != 0) {
            at++;
            continue;
        }
        if (head ? length < kHeadLeast || length > kHeadMost : length != 8) return false;
        const uint8_t *part = data + at + kPart;
        at += kPart + length;
        if (at > size) return false;
        if (head) parts->head = part, parts->head_size = length, found = true;
        else if (delay) parts->delay = part;
        else parts->pre_roll = part;
    }
    return found;
}

/// Whether OpusHeader.cpp's ParseOpusHeader takes OpusHead: 1 to 8 channels, at most 2 in mapping family 0, else a
/// stream map that fits them.
bool opus_head(const uint8_t *head, size_t size) {
    if (size < 19 || head[9] < 1 || head[9] > 8) return false;
    const unsigned channels = head[9];
    if (head[18] == 0) return channels <= 2;
    if (size < 21 + channels) return false;
    const unsigned streams = head[19], coupled = head[20];
    if (coupled > streams || streams + coupled != channels) return false;
    for (unsigned i = 0; i < channels; i++) {
        if (head[21 + i] != 255 && head[21 + i] >= channels) return false;
    }
    return true;
}

long host_call(int number, uint64_t op, uintptr_t argument) {
    long result;
    do {
        result = syscall(number, op, argument);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? -errno : result;
}

long video_call(apkrt_video_decoder_op op, uintptr_t argument) {
    return host_call(APKRT_NR_VIDEO_DECODER, op, argument);
}

/// What the host said of its VP9 and its AV1 decoder: 0 while it was not asked, 1 for there, -1 for not.
int asked_types[2];

/// Whether the codec is on this device: all are but the VP9 and the AV1 decoder, for which the host is asked once, by
/// making one.
bool is_here(const minato_media_codec_info &info) {
    const uint32_t type = info.encoder != 0 ? 0 : decoder_type(info.type);
    if (type != APKRT_VIDEO_DECODER_VP9 && type != APKRT_VIDEO_DECODER_AV1) return true;
    int *asked = &asked_types[type == APKRT_VIDEO_DECODER_AV1 ? 1 : 0];
    int known = __atomic_load_n(asked, __ATOMIC_RELAXED);
    if (known == 0) {
        apkrt_video_decoder call{};
        call.type = type, call.width = 320, call.height = 180;
        const long made = video_call(APKRT_VIDEO_DECODER_CREATE, reinterpret_cast<uintptr_t>(&call));
        if (made == 0) video_call(APKRT_VIDEO_DECODER_DESTROY, call.id);
        known = made == 0 ? 1 : -1;
        if (made != -EBUSY) __atomic_store_n(asked, known, __ATOMIC_RELAXED);  // too many decoders now: again later
    }
    return known > 0;
}

long encoder_call(apkrt_video_encoder_op op, uintptr_t argument) {
    return host_call(APKRT_NR_VIDEO_ENCODER, op, argument);
}

long audio_call(uint64_t op, uintptr_t argument) {
    return host_call(APKRT_NR_AUDIO_CODEC, op, argument);
}

/// C2SoftAacDec's channel mask of a channel count, as android.media.AudioFormat's CHANNEL_OUT_* bits.
int32_t channel_mask(uint32_t channels) {
    constexpr int32_t fl = 0x4, fr = 0x8, fc = 0x10, lfe = 0x20, bl = 0x40, br = 0x80, sl = 0x800, sr = 0x1000;
    switch (channels) {
        case 1: return fl;
        case 2: return fl | fr;
        case 4: return fl | fc | bl | br;
        case 5: return fl | fc | fr | bl | br;
        case 6: return fl | fc | fr | bl | br | lfe;
        case 7: return fl | fc | fr | bl | br | sl | sr;
        case 8: return fl | fc | fr | bl | br | sl | sr | lfe;
        default: return 0;
    }
}

int64_t now_us() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
}

/// Bytes of the codec's own, grown as needed.
struct Bytes {
    uint8_t *data;
    size_t size;
};

bool resize(Bytes *bytes, size_t size) {
    if (size <= bytes->size && bytes->data != nullptr) {
        bytes->size = size;
        return true;
    }
    auto *grown = static_cast<uint8_t *>(realloc(bytes->data, size > 0 ? size : 1));
    if (grown == nullptr) return false;
    bytes->data = grown, bytes->size = size;
    return true;
}

struct Unit {
    Bytes bytes;
    int64_t time_us;
    uint32_t flags;
};

struct Output {
    Bytes bytes;
    AMediaCodecBufferInfo info;
    uint64_t token;  // a surface decoder's frame, 0 for none
    int32_t width, height;  // the token's frame's
    enum { kFree, kReady, kHeld } state;
    AMediaFormat *format;  // the format change that comes with the buffer, NULL for none
    AMediaFormat *own;     // a held buffer's format once the codec's is another, NULL while it is the codec's
    bool decoded;          // the format is the decoder's, not configure's again after a flush
    bool format_only;      // no buffer for the app: the format change alone (configure's again after a flush)
};

/// An audio format's rate, channels and channel mask, which decide whether it changed.
struct AudioShape {
    int32_t rate, channels, mask;
    bool operator==(const AudioShape &other) const {
        return rate == other.rate && channels == other.channels && mask == other.mask;
    }
};

struct Lock {
    explicit Lock(pthread_mutex_t *mutex) : mutex(mutex) { pthread_mutex_lock(mutex); }
    ~Lock() { pthread_mutex_unlock(mutex); }
    pthread_mutex_t *mutex;
};

/// An encoder's input buffer as C2SoftAacEnc counts its time: its first PCM byte since the start or a flush, its
/// bytes, and its time (moved to the end of the input before it where it was earlier).
struct InputSpan {
    uint64_t start, bytes;
    int64_t time_us;
};

/// An output the encoder has made and not given yet, followed in `records` by its `length` bytes.
struct EncodedRecord {
    uint32_t length;
    uint32_t flags;  // AMEDIACODEC_BUFFER_FLAG_*
    int64_t time_us;
};


/// An encoder's input surface: the consumer of a queue whose window the app draws into. It lives as long as the queue
/// (the queue's destroy frees it); `available` counts each frame for the feeder that waits.
struct InputSurface {
    pthread_mutex_t lock;
    pthread_cond_t arrived;
    uint64_t arrivals;  // frames queued, and the wakes of a feeder told to end; under the lock
    minato_BufferQueue *queue;
    // A persistent one's, under persistent_lock: its window, which names it and which it holds no reference of, whether
    // an encoder has it, and the next one.
    bool persistent, taken;
    ANativeWindow *window;
    InputSurface *next;
};

pthread_mutex_t persistent_lock = PTHREAD_MUTEX_INITIALIZER;
InputSurface *persistent_surfaces;

void wake(void *context) {
    auto *surface = static_cast<InputSurface *>(context);
    pthread_mutex_lock(&surface->lock);
    surface->arrivals++;
    pthread_cond_signal(&surface->arrived);
    pthread_mutex_unlock(&surface->lock);
}

void free_surface(void *context) {
    auto *surface = static_cast<InputSurface *>(context);
    pthread_cond_destroy(&surface->arrived);
    pthread_mutex_destroy(&surface->lock);
    free(surface);
}

/// A new input surface with its window, whose one reference is the caller's; NULL without memory or a queue.
InputSurface *make_surface(ANativeWindow **window) {
    const QueueFunctions *functions = queue_functions();
    if (functions == nullptr) return nullptr;
    auto *surface = static_cast<InputSurface *>(calloc(1, sizeof(InputSurface)));
    if (surface == nullptr) return nullptr;
    pthread_mutex_init(&surface->lock, nullptr);
    pthread_condattr_t monotonic;
    pthread_condattr_init(&monotonic);
    pthread_condattr_setclock(&monotonic, CLOCK_MONOTONIC);
    pthread_cond_init(&surface->arrived, &monotonic);
    pthread_condattr_destroy(&monotonic);
    if (functions->create(wake, free_surface, surface, window, &surface->queue) != 0) {
        free_surface(surface);
        return nullptr;
    }
    // The host reads the buffers as a GPU does. It serves AHARDWAREBUFFER_USAGE_VIDEO_ENCODE for YUV buffers alone.
    functions->consumer(surface->queue, kSurfaceFrames, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE);
    functions->keep(surface->queue);
    functions->format(surface->queue, 0x22);  // IMPLEMENTATION_DEFINED, GraphicBufferSource's
    return surface;
}

/// Ends the persistent surfaces that no encoder has and whose windows are gone.
void sweep_surfaces() {
    const QueueFunctions *functions = queue_functions();
    if (functions == nullptr) return;
    Lock hold(&persistent_lock);
    for (InputSurface **at = &persistent_surfaces; *at != nullptr;) {
        InputSurface *surface = *at;
        if (surface->taken || functions->has_producer(surface->queue) != 0) {
            at = &surface->next;
            continue;
        }
        *at = surface->next;
        functions->release(surface->queue);  // the last reference: free_surface
    }
}

/// drop-input-frames from a time on: GraphicBufferSource's ActionItem.
struct SurfaceAction {
    int64_t time_us;
    bool suspend;
};

/// The input surface's state in its encoder, under the codec's lock.
struct SurfaceInput {
    InputSurface *surface;  // NULL for none
    pthread_t feeder;
    bool feeding, ending;            // the feeder runs, until it is told to end; a call waits for its end
    bool has_frame, has_latest;      // a frame acquired and not yet taken by the host; the latest, kept to repeat it
    minato_BufferQueue_frame frame, latest;
    bool end_asked, end_sent;        // signalEndOfInputStream called; the end given to the host
    bool told_format;                // a buffer the host does not read logged
    bool suspended;
    int64_t suspended_at;            // the last action's time, -1 for none
    SurfaceAction actions[kActions]; // in the order of their times
    int action_count;
    int64_t offset_us, previous_us;  // time-offset-us; the last frame's time, -1 for none
    double time_scale;               // of slow motion and time lapse, 0 for none
    int64_t repeat_after_us;         // 0 for no repeats
    int64_t repeat_at_us;            // the clock's time of the next repeat, 0 for none
    int repeats_left;
};

}  // namespace

/// A callback thread of a codec, on the thread's own stack.
struct Caller {
    pthread_t thread;
    Caller *next;
};

struct AMediaCodec {
    const minato_media_codec_info *info;
    pthread_mutex_t mutex;
    // kFlushed: asynchronous mode, from flush to start; kReleased: by itself, its window gone (e2c3), or deleted.
    enum { kMade, kConfigured, kStarted, kFlushed, kReleased } state;
    int waiters;           // the calls that let the lock go and take it again: the delete waits for their end
    unsigned waits_ended;  // a count: a wait that began before it changed ends
    uint32_t type;  // the host's video decoder type, or for an audio codec its audio codec type
    bool audio;
    int32_t width, height;
    Bytes codec_data;
    AMediaFormat *input_format, *output_format;
    uint64_t decoder;  // the runtime's ID while started (an audio codec's from its configuration on)
    ANativeWindow *window;  // the surface, with a reference of the codec's; NULL for ByteBuffer output
    uint64_t host_window;   // the window's ID when it is a host window (e2c3), else 0
    uint32_t scaling;       // RENDER_WINDOW's flags, by setVideoScalingMode
    AMediaCodecOnFrameRendered rendered;  // AMediaCodec_setOnFrameRenderedCallback's, and its userdata
    void *rendered_userdata;
    bool told_format;       // a buffer the host cannot draw into logged, once per codec
    Bytes inputs[kInputs];
    bool input_dequeued[kInputs];
    Unit waiting[kInputs];  // queued units the host has not taken yet, from waiting_head
    int waiting_head, waiting_count;
    Output outputs[kOutputs];
    int ready[kOutputs];  // output buffers in order, from ready_head
    int ready_head, ready_count;
    uint32_t frame_width, frame_height, frame_stride, frame_slice;  // of the last format a buffer came with
    bool ended;  // the end of the stream came out
    media_status_t error;
    bool failed;  // an error reached the app: stop and flush answer AMEDIA_ERROR_INVALID_OPERATION from then on
    // An audio codec's.
    AudioShape configured, decoded, attached;  // configure's format; the host's; the last one a buffer came with
    bool told_decoded;                // the app was given a decoder's format since configure
    bool input_ended;                 // the end of the stream queued: no more input until a flush
    int32_t delay, padding;           // encoder-delay and encoder-padding frames, -1 for none in the format
    int32_t encoding;                 // the output's PCM encoding
    int32_t configured_mask;          // configure's channel mask, -1 for none
    uint32_t channels, unit_frames;   // the host's, from its configuration (raw's: configure's channels)
    uint32_t skip;                    // frames still to skip
    uint32_t cut;                     // the frames held back: the padding's, scaled after a change of rate
    int32_t cut_rate, cut_channels;   // the trimming's rate and channels: configure's, then a format change's
    Bytes pcm, held;                  // one buffer's frames; the frames held back, the padding's
    bool first, gapless;              // MP3: no frames since the start or a flush; frames since the end's silence
    bool stuck;                       // FLAC: a frame the host could not decode since the start or a flush
    bool announce;                    // FLAC, Opus: the configuration's format due with the next buffer, frames or not
    int64_t anchor_us;                // MP3: the time of the first unit since the start or a flush
    Bytes later_csd[2];               // Opus: configure's csd-1 and csd-2, queued after csd-0 at the start; Vorbis: csd-1
    uint32_t opus_configs;            // Opus: the configuration units taken since the start, up to 3
    int64_t opus_delay, opus_pre_roll, opus_discard;  // Opus: the frames to discard at time 0, after a flush, now
    int16_t opus_gain;                // Opus: OpusHead's output gain, in 1/256 dB
    uint64_t processed;               // MP3: the frames given since then
    apk_vorbis *vorbis;               // Vorbis: the decoder, from its second configuration unit on
    Bytes vorbis_ident;               // Vorbis: the identification header, kept until the setup header comes
    uint32_t vorbis_configs;          // Vorbis: the configuration units taken since the start, up to 2
    int32_t vorbis_left;              // Vorbis: the frames left on the page of the packet, -1 for none known
    // An encoder's (decoder: the host's ID).
    bool encoder;                     // the info's: PCM or frames in, units out
    // The video encoder's.
    apkrt_video_encoder stream;       // the host's CREATE, as configured, and the input's rows
    bool planar;                      // the input is I420, not NV12
    bool key_asked;                   // request-sync: the next frame queued is a key frame
    SurfaceInput input;               // its input surface's
    // The AAC encoder's (configured: its rate and channels; channels; codec_data: csd-0).
    uint32_t bitrate;                 // the host's bit rate, as configured
    uint8_t partial[4];               // a frame's first bytes, which the next input completes
    size_t partial_size;
    Bytes encoded;                    // ENCODE's out, grown at its -ENOSPC
    Bytes records;                    // the outputs still to give, from records_at to records_used (EncodedRecord)
    size_t records_at, records_used, records_last;  // records_last: the last one's
    bool csd_due;                     // csd-0 still to give, with the first input since the start
    bool format_due;                  // the format with csd-0 still to give, with the next output
    InputSpan *spans;                 // the inputs whose frames may still end a unit, in order
    size_t span_count, span_room;
    uint64_t fed, units_made;         // PCM bytes taken and units made since the start or a flush
    bool has_next, has_last_end;      // C2SoftAacEnc's mNextFrameTimestampUs and mLastFrameEndTimestampUs, set
    int64_t next_us, last_end_us;
    // Asynchronous mode.
    AMediaCodecOnAsyncNotifyCallback callbacks;
    void *userdata;
    bool asynchronous, thread_running, stopping;
    bool thread_joinable;  // a thread made and neither joined nor detached yet
    Caller *callers;  // the callback threads that still run, also one stopped and detached from its callback
    bool deleted;     // from a callback: the last of the callers frees the codec at its end
    bool ending;      // a stop or reset is at work, also while it lets the lock go to join a thread
    unsigned generation;   // start's count, which a thread stopped and started again from its callback is not of
    unsigned callbacks_begun, callbacks_done;  // counts, for a wait until those under way have returned
    pthread_t thread;
};

namespace {

/// Sends the waiting units to the host while it takes them, with the codec's lock held.
void push_units(AMediaCodec *codec) {
    while (codec->waiting_count > 0 && codec->error == AMEDIA_OK) {
        Unit &unit = codec->waiting[codec->waiting_head];
        apkrt_video_decoder call{};
        call.id = codec->decoder;
        call.data = reinterpret_cast<uintptr_t>(unit.bytes.data);
        call.size = unit.bytes.size;
        call.time_us = unit.time_us;
        call.flags = unit.flags;
        const long queued = video_call(APKRT_VIDEO_DECODER_QUEUE, reinterpret_cast<uintptr_t>(&call));
        if (queued == -EAGAIN) return;
        if (queued != 0) {
            codec->error = AMEDIA_ERROR_UNKNOWN;
            return;
        }
        codec->waiting_head = (codec->waiting_head + 1) % kInputs;
        codec->waiting_count--;
    }
}

/// The output format of a frame of this size and rows, with the codec's lock held.
AMediaFormat *frame_format(const AMediaCodec *codec, const apkrt_video_decoder &frame) {
    AMediaFormat *format = AMediaFormat_new();
    if (format == nullptr) return nullptr;
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/raw");
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, static_cast<int32_t>(frame.width));
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, static_cast<int32_t>(frame.height));
    if (codec->window == nullptr) {
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_STRIDE, static_cast<int32_t>(frame.stride));
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_SLICE_HEIGHT, static_cast<int32_t>(frame.slice_height));
    }
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT,
                          codec->window != nullptr ? kColorFormatSurface : kColorFormatYuv420SemiPlanar);
    AMediaFormat_setRect(format, AMEDIAFORMAT_KEY_DISPLAY_CROP, frame.crop_left, frame.crop_top, frame.crop_right,
                         frame.crop_bottom);
    return format;
}

/// Takes the host's decoded frames into free output buffers, with the codec's lock held.
void pull_frames(AMediaCodec *codec) {
    while (!codec->ended && codec->error == AMEDIA_OK) {
        int free_output = -1;
        for (int index = 0; index < kOutputs && free_output < 0; index++) {
            if (codec->outputs[index].state == Output::kFree) free_output = index;
        }
        if (free_output < 0) return;
        Output &output = codec->outputs[free_output];
        apkrt_video_decoder call{};
        call.id = codec->decoder;
        if (codec->window == nullptr) {
            call.data = reinterpret_cast<uintptr_t>(output.bytes.data);
            call.size = output.bytes.data != nullptr ? output.bytes.size : 0;
        }
        long got = video_call(APKRT_VIDEO_DECODER_DEQUEUE, reinterpret_cast<uintptr_t>(&call));
        if (got == -ENOSPC && codec->window == nullptr) {
            if (!resize(&output.bytes, call.size)) {
                codec->error = AMEDIA_ERROR_UNKNOWN;
                return;
            }
            call.data = reinterpret_cast<uintptr_t>(output.bytes.data);
            call.size = output.bytes.size;
            got = video_call(APKRT_VIDEO_DECODER_DEQUEUE, reinterpret_cast<uintptr_t>(&call));
        }
        if (got == -EAGAIN) return;
        if (got != 0) {
            codec->error = AMEDIA_ERROR_UNKNOWN;
            return;
        }
        const bool end = (call.flags & APKRT_VIDEO_DECODER_END_OF_STREAM) != 0;
        if (end && codec->frame_width == 0 && codec->width > 0 && codec->height > 0) {
            // An end without a frame before it: configure's size, which comes with the first buffer, whatever that is
            // [verified: media-codec-vp9-av1-test].
            apkrt_video_decoder size{};
            size.width = size.stride = static_cast<uint32_t>(codec->width);
            size.height = size.slice_height = static_cast<uint32_t>(codec->height);
            size.crop_right = static_cast<uint16_t>(codec->width - 1);
            size.crop_bottom = static_cast<uint16_t>(codec->height - 1);
            output.format = frame_format(codec, size);
            codec->frame_width = size.width, codec->frame_height = size.height;
            codec->frame_stride = size.stride, codec->frame_slice = size.slice_height;
        }
        if (!end && (call.width != codec->frame_width || call.height != codec->frame_height ||
                     call.stride != codec->frame_stride || call.slice_height != codec->frame_slice)) {
            output.format = frame_format(codec, call);
            codec->frame_width = call.width, codec->frame_height = call.height;
            codec->frame_stride = call.stride, codec->frame_slice = call.slice_height;
        }
        output.token = codec->window != nullptr && !end ? call.data : 0;
        output.width = static_cast<int32_t>(call.width), output.height = static_cast<int32_t>(call.height);
        // A surface's frame has no bytes here: its size is its NV12's, as a ByteBuffer frame's would be.
        const uint64_t size = output.token != 0 ? uint64_t{call.width} * call.height * 3 / 2 : call.size;
        output.info = AMediaCodecBufferInfo{0, static_cast<int32_t>(size), call.time_us,
                                            end ? static_cast<uint32_t>(AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) : 0u};
        output.state = Output::kReady;
        codec->ready[(codec->ready_head + codec->ready_count) % kOutputs] = free_output;
        codec->ready_count++;
        if (end) codec->ended = true;
    }
}

/// An audio codec's output format of `shape`, its decoder's keys: C2SoftAacDec's, or the others' fewer.
AMediaFormat *audio_format(const AMediaCodec *codec, const AudioShape &shape) {
    AMediaFormat *format = AMediaFormat_new();
    if (format == nullptr) return nullptr;
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "audio/raw");
    if (shape.rate > 0) AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_SAMPLE_RATE, shape.rate);
    if (shape.channels > 0) AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT, shape.channels);
    const bool aac = codec->type == APKRT_AUDIO_CODEC_AAC;
    if (aac) AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_CHANNEL_MASK, shape.mask);
    // Configure's mask for the others [verified for Opus: media-extractor-ogg-test].
    if (!aac && codec->configured_mask >= 0) {
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_CHANNEL_MASK, codec->configured_mask);
    }
    if (codec->delay >= 0) AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_ENCODER_DELAY, codec->delay);
    if (codec->padding >= 0) AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_ENCODER_PADDING, codec->padding);
    if (codec->type == APKRT_AUDIO_CODEC_FLAC || codec->type == kRawCodec) {
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_PCM_ENCODING, codec->encoding);
    }
    AMediaFormat_setInt32(format, "buffer-batch-max-output-size", 0);
    AMediaFormat_setInt32(format, "buffer-batch-threshold-output-size", 0);
    if (!aac) return format;
    const struct {
        const char *key;
        int32_t value;
    } fixed[] = {
            {"aac-drc-album-mode", 0},       {"aac-drc-boost-level", 127},
            {"aac-drc-cut-level", 127},      {"aac-drc-effect-type", 3},
            {"aac-drc-output-loudness", -1}, {"aac-encoded-target-level", -1},
            {"aac-max-output-channel_count", 8}, {"aac-target-ref-level", 64},
            {"max-output-channel-count", 8},
    };
    for (const auto &entry : fixed) AMediaFormat_setInt32(format, entry.key, entry.value);
    return format;
}

/// The host's audio codec configured by `config` (AAC's AudioSpecificConfig, FLAC's metadata, MP3's frame header),
/// in place of the one before, with the codec's lock held; false where it refuses it.
bool make_audio(AMediaCodec *codec, const uint8_t *config, size_t size) {
    if (codec->type == APKRT_AUDIO_CODEC_FLAC) {
        config = flac_info(config, size);
        size = 34;
        if (config == nullptr) return false;
    }
    apkrt_audio_codec call{};
    call.type = codec->type;
    call.data = reinterpret_cast<uintptr_t>(config);
    call.size = size;
    if (audio_call(APKRT_AUDIO_CODEC_CREATE, reinterpret_cast<uintptr_t>(&call)) != 0) return false;
    // FLAC's samples come as 32 bits, the others' as 16.
    if (!resize(&codec->pcm, size_t{call.frames} * call.channels * 4)) {
        audio_call(APKRT_AUDIO_CODEC_DESTROY, call.id);
        return false;
    }
    if (codec->decoder != 0) audio_call(APKRT_AUDIO_CODEC_DESTROY, codec->decoder);
    codec->decoder = call.id;
    codec->channels = call.channels;
    codec->unit_frames = static_cast<uint32_t>(call.frames);
    codec->decoded = AudioShape{static_cast<int32_t>(call.rate), static_cast<int32_t>(call.channels),
                                codec->type == APKRT_AUDIO_CODEC_AAC ? channel_mask(call.channels) : 0};
    return true;
}

/// An Opus configuration unit, taken as C2SoftOpusDec takes the first three units it is given, with the codec's lock
/// held: first OpusHead or the unified configuration, which makes the host's decoder (with the codec delay and seek
/// pre-roll the unified one holds), then the codec delay, then the seek pre-roll, each as 8 bytes of nanoseconds;
/// false for one it refuses.
bool opus_config(AMediaCodec *codec, const uint8_t *data, size_t size) {
    if (codec->opus_configs == 0) {
        OpusParts parts;
        if (!opus_parts(data, size, &parts) || !opus_head(parts.head, parts.head_size) ||
            !make_audio(codec, parts.head, parts.head_size)) {
            return false;
        }
        codec->opus_gain = static_cast<int16_t>(parts.head[16] | parts.head[17] << 8);
        uint64_t ns;
        if (parts.delay != nullptr) {
            memcpy(&ns, parts.delay, sizeof ns);
            codec->opus_delay = codec->opus_discard = static_cast<int64_t>(opus_samples(ns));
            codec->opus_configs++;
        }
        if (parts.pre_roll != nullptr) {
            memcpy(&ns, parts.pre_roll, sizeof ns);
            codec->opus_pre_roll = static_cast<int64_t>(opus_samples(ns));
            codec->opus_configs++;
        }
    } else {
        if (size < 8) return false;
        int64_t ns;
        memcpy(&ns, data, sizeof ns);
        const auto samples = static_cast<int64_t>(opus_samples(static_cast<uint64_t>(ns)));
        if (codec->opus_configs == 1) codec->opus_delay = codec->opus_discard = samples;
        else codec->opus_pre_roll = samples;
    }
    codec->opus_configs++;
    // The third is C2SoftOpusDec's configuration update, which the next buffer brings, frames or not (the end's too)
    // [verified: media-codec-opus-test].
    if (codec->opus_configs == 3) codec->announce = true;
    return true;
}

/// A Vorbis configuration unit, taken as C2SoftVorbisDec takes the first two units it is given, with the codec's lock
/// held: the identification header, then the setup header, which makes the decoder.
bool vorbis_config(AMediaCodec *codec, const uint8_t *data, size_t size) {
    if (codec->vorbis_configs == 0) {
        if (!resize(&codec->vorbis_ident, size)) return false;
        memcpy(codec->vorbis_ident.data, data, size);
        codec->vorbis_configs = 1;
        return true;
    }
    codec->vorbis = apk_vorbis_open(codec->vorbis_ident.data, codec->vorbis_ident.size, data, size);
    if (codec->vorbis == nullptr) return false;
    codec->vorbis_configs = 2;
    codec->channels = static_cast<uint32_t>(apk_vorbis_channels(codec->vorbis));
    codec->decoded = AudioShape{apk_vorbis_rate(codec->vorbis), static_cast<int32_t>(codec->channels), 0};
    // C2SoftVorbisDec's configuration update, which the next buffer brings, frames or not.
    codec->announce = true;
    return true;
}

/// One Vorbis packet's frames into the codec's pcm, as C2SoftVorbisDec gives them, with the codec's lock held: the
/// packet ends in the 4 bytes of its page's sample count (OggExtractor's numPageSamples, -1 for a packet that is not
/// the first of its page), and the frames after the page's are cut; the first packet after a start or a flush gives
/// none. -1 for a packet the decoder refuses.
long vorbis_unit(AMediaCodec *codec, const Unit &unit) {
    if (codec->vorbis == nullptr || unit.bytes.size < 4) return -1;
    const size_t size = unit.bytes.size - 4;
    int32_t page = 0;
    memcpy(&page, unit.bytes.data + size, 4);
    if (page >= 0) codec->vorbis_left = page;
    constexpr size_t kMostFrames = 8192;
    if (!resize(&codec->pcm, kMostFrames * codec->channels * 2)) return -1;
    int frames = apk_vorbis_decode(codec->vorbis, unit.bytes.data, size, reinterpret_cast<int16_t *>(codec->pcm.data),
                                   kMostFrames);
    if (frames < 0) return -1;
    if (codec->vorbis_left >= 0) {
        if (frames > codec->vorbis_left) frames = codec->vorbis_left;
        codec->vorbis_left -= frames;
    }
    return frames;
}

/// One unit decoded by the host at `at` frames into the codec's pcm, with the codec's lock held: the frames it
/// gave, or -1 for an error.
long decode_unit(AMediaCodec *codec, const uint8_t *data, size_t size, size_t at) {
    const size_t frame_bytes = size_t{codec->channels} * (codec->type == APKRT_AUDIO_CODEC_FLAC ? 4 : 2);
    if (codec->decoder == 0 || !resize(&codec->pcm, (at + codec->unit_frames) * frame_bytes)) return -1;
    apkrt_audio_codec call{};
    call.id = codec->decoder;
    call.data = reinterpret_cast<uintptr_t>(data);
    call.size = size;
    call.out = reinterpret_cast<uintptr_t>(codec->pcm.data + at * frame_bytes);
    call.capacity = codec->unit_frames * frame_bytes;
    if (audio_call(APKRT_AUDIO_CODEC_DECODE, reinterpret_cast<uintptr_t>(&call)) != 0) return -1;
    return static_cast<long>(call.frames);
}

/// `frames` 16-bit frames of silence at `at` frames into the codec's pcm; false without memory.
bool silence(AMediaCodec *codec, size_t at, size_t frames) {
    const size_t frame_bytes = size_t{codec->channels} * 2;
    if (!resize(&codec->pcm, (at + frames) * frame_bytes)) return false;
    memset(codec->pcm.data + at * frame_bytes, 0, frames * frame_bytes);
    return true;
}

/// An MP3 buffer's frames decoded one by one into the codec's pcm, as C2SoftMp3Dec's process: the frames, or -1 for
/// a header it does not take, a buffer without a frame or the host's error. Four bytes or fewer after the last frame
/// are left, as its calculateOutSize leaves them.
long decode_mp3(AMediaCodec *codec, const uint8_t *data, size_t size) {
    size_t out = 0;
    if (size <= 4) return -1;
    for (size_t at = 0; at + 4 < size;) {
        int32_t rate = 0, channels = 0;
        size_t length = mp3_frame(data + at, &rate, &channels);
        if (length == 0) return -1;
        if (length > size - at) length = size - at;
        if (codec->decoder == 0 || rate != codec->decoded.rate || channels != codec->decoded.channels) {
            const bool going = codec->decoder != 0 && !codec->first;
            if (!make_audio(codec, data + at, 4)) return -1;  // C2SoftMp3Dec reconfigures for another rate
            // The new codec cuts its delay, where C2SoftMp3Dec goes on decoding [verified:
            // media-codec-decoders-test].
            if (going && !silence(codec, out, kMp3Delay)) return -1;
            if (going) out += kMp3Delay;
        }
        const bool refused = mp3_side_info_refused(data + at, length, channels);
        const long got = refused ? 0 : decode_unit(codec, data + at, length, out);
        if (got < 0) return -1;
        if (got == 0 && !silence(codec, out, codec->unit_frames)) return -1;  // as C2SoftMp3Dec's recoverable errors
        out += got > 0 ? static_cast<size_t>(got) : codec->unit_frames;
        at += length;
    }
    return static_cast<long>(out);
}

/// FLAC's `frames` 32-bit samples in the codec's pcm as the output's encoding, as FLACDecoder's copyTo16Signed and
/// copyToFloat make them from the top of 32 bits: shifted to 16 bits, or a float of full scale 2^31.
void flac_samples(AMediaCodec *codec, size_t frames) {
    const size_t count = frames * codec->channels;
    const auto *words = reinterpret_cast<const int32_t *>(codec->pcm.data);
    if (codec->encoding == kPcmFloat) {
        auto *floats = reinterpret_cast<float *>(codec->pcm.data);
        for (size_t i = 0; i < count; i++) floats[i] = static_cast<float>(words[i]) * (1.0f / 2147483648.0f);
    } else {
        auto *shorts = reinterpret_cast<int16_t *>(codec->pcm.data);
        for (size_t i = 0; i < count; i++) shorts[i] = static_cast<int16_t>(words[i] >> 16);
    }
}

/// A free output buffer's index, or -1.
int free_output(const AMediaCodec *codec) {
    for (int index = 0; index < kOutputs; index++) {
        if (codec->outputs[index].state == Output::kFree) return index;
    }
    return -1;
}

void make_ready(AMediaCodec *codec, int index) {
    codec->outputs[index].state = Output::kReady;
    codec->ready[(codec->ready_head + codec->ready_count) % kOutputs] = index;
    codec->ready_count++;
}

/// `frames` decoded frames in the codec's pcm, trimmed as SkipCutBuffer trims them, into `output`'s bytes: the frames
/// to skip dropped, the rest after the held ones, and all but the padding's last frames out. False without memory.
bool trim(AMediaCodec *codec, size_t frames, Output &output) {
    const size_t frame_bytes = size_t{codec->channels} * sample_bytes(codec->encoding);
    const size_t skipped = frames < codec->skip ? frames : codec->skip;
    codec->skip -= static_cast<uint32_t>(skipped);
    const size_t kept = (frames - skipped) * frame_bytes, held = codec->held.data != nullptr ? codec->held.size : 0;
    if (!resize(&codec->held, held + kept)) return false;
    if (kept > 0) memcpy(codec->held.data + held, codec->pcm.data + skipped * frame_bytes, kept);
    const size_t cut = size_t{codec->cut} * frame_bytes;
    const size_t out = held + kept > cut ? held + kept - cut : 0;
    if (!resize(&output.bytes, out)) return false;
    if (out > 0) {
        memcpy(output.bytes.data, codec->held.data, out);
        memmove(codec->held.data, codec->held.data + out, held + kept - out);
        codec->held.size = held + kept - out;
    }
    return true;
}

/// An Opus packet's frames into the codec's pcm, as C2SoftOpusDec gives them, with the codec's lock held: decoded at
/// 48000 Hz, OpusHead's output gain applied as libopus applies it (10^(gain / 5120), saturated), and the frames still
/// to discard dropped from the front, the codec delay's at time 0 (a seek to the start) and the seek pre-roll's after
/// a flush; -1 for a packet the host refuses, as libopus refuses it.
long opus_unit(AMediaCodec *codec, const Unit &unit) {
    if (unit.time_us == 0) codec->opus_discard = codec->opus_delay;
    // libopus refuses a packet without frames or of more than 120 ms (OPUS_INVALID_PACKET): C2SoftOpusDec's error.
    static const uint32_t lengths[4] = {480, 960, 1920, 2880};
    const uint8_t toc = unit.bytes.data[0], config = toc >> 3, code = toc & 3;
    const uint32_t length = config < 12   ? lengths[config & 3]
                            : config < 16 ? 480u << (config & 1)
                                          : 120u << (config & 3);
    const uint32_t packed = code == 0 ? 1 : code < 3 ? 2 : unit.bytes.size < 2 ? 0 : unit.bytes.data[1] & 0x3fu;
    if (packed == 0 || length * packed > 5760) return -1;
    const long frames = decode_unit(codec, unit.bytes.data, unit.bytes.size, 0);
    if (frames < 0) return -1;
    auto *samples = reinterpret_cast<int16_t *>(codec->pcm.data);
    const size_t count = static_cast<size_t>(frames) * codec->channels;
    if (codec->opus_gain != 0) {
        const double gain = pow(10.0, codec->opus_gain / 5120.0);
        for (size_t i = 0; i < count; i++) {
            const double value = samples[i] * gain;
            samples[i] = static_cast<int16_t>(value >= 32767 ? 32767 : value <= -32768 ? -32768
                                              : value >= 0 ? value + 0.5 : value - 0.5);
        }
    }
    if (codec->opus_discard <= 0) return frames;
    if (codec->opus_discard > frames) {
        codec->opus_discard -= frames;
        return 0;
    }
    const size_t dropped = static_cast<size_t>(codec->opus_discard), frame_bytes = size_t{codec->channels} * 2;
    codec->opus_discard = 0;
    memmove(codec->pcm.data, codec->pcm.data + dropped * frame_bytes, (static_cast<size_t>(frames) - dropped) *
                                                                          frame_bytes);
    return frames - static_cast<long>(dropped);
}

/// A unit's frames into the codec's pcm, as its decoder gives them, with the codec's lock held: the frames, or -1 for
/// an error. Sets `time_us` to the output's time.
long unit_frames(AMediaCodec *codec, const Unit &unit, int64_t *time_us) {
    const bool end = (unit.flags & APKRT_VIDEO_DECODER_END_OF_STREAM) != 0;
    *time_us = unit.time_us;
    if (codec->type == kRawCodec) {
        const size_t frame_bytes = size_t{codec->channels} * sample_bytes(codec->encoding);
        if (!resize(&codec->pcm, unit.bytes.size)) return -1;
        if (unit.bytes.size > 0) memcpy(codec->pcm.data, unit.bytes.data, unit.bytes.size);
        return static_cast<long>(unit.bytes.size / frame_bytes);
    }
    if (codec->type == APKRT_AUDIO_CODEC_MP3) {
        if (unit.bytes.size == 0 && (!codec->gapless || !end)) return 0;
        const long decoded = unit.bytes.size > 0 ? decode_mp3(codec, unit.bytes.data, unit.bytes.size) : 0;
        if (decoded < 0) return -1;
        size_t frames = static_cast<size_t>(decoded);
        const bool cut = codec->first && unit.bytes.size == 0;  // the silence then is what the start's cut takes
        if (codec->first) {
            codec->first = false;
            codec->gapless = true;
            codec->anchor_us = unit.time_us;
        }
        if (end && !cut) {
            const size_t frame_bytes = size_t{codec->channels} * 2;
            if (!resize(&codec->pcm, (frames + kMp3Delay) * frame_bytes)) return -1;
            memset(codec->pcm.data + frames * frame_bytes, 0, kMp3Delay * frame_bytes);
            frames += kMp3Delay;
            codec->gapless = false;
        }
        if (codec->decoded.rate > 0) {
            *time_us = codec->anchor_us + static_cast<int64_t>(codec->processed * 1000000 /
                                                               static_cast<uint64_t>(codec->decoded.rate));
        }
        codec->processed += frames;
        return static_cast<long>(frames);
    }
    if (unit.bytes.size == 0) return 0;
    if (codec->type == APKRT_AUDIO_CODEC_OPUS) return opus_unit(codec, unit);
    if (codec->type == kVorbisCodec) return vorbis_unit(codec, unit);
    if (codec->type == APKRT_AUDIO_CODEC_FLAC && codec->stuck) return 0;
    const long frames = decode_unit(codec, unit.bytes.data, unit.bytes.size, 0);
    if (codec->type != APKRT_AUDIO_CODEC_FLAC) return frames;
    // libFLAC reads on past a frame it cannot decode, finds C2SoftFlacDec's input at its end and decodes nothing more
    // until a flush [verified: media-codec-decoders-test].
    if (frames == 0) codec->stuck = true;
    if (frames > 0) flac_samples(codec, static_cast<size_t>(frames));
    return frames;
}

/// The trimming made anew for the decoder's format where its rate or channels are not the trimming's, as
/// updateSkipCutBuffer: configure's delay and padding times the new rate over the trimming's, the frames held back
/// dropped. Without a delay or padding in the format there is no trimming to make anew.
void retrim(AMediaCodec *codec) {
    if (codec->delay <= 0 && codec->padding <= 0) return;
    const AudioShape &now = codec->decoded;
    if (now.rate == codec->cut_rate && now.channels == codec->cut_channels) return;
    int64_t delay = codec->delay > 0 ? codec->delay : 0, padding = codec->padding > 0 ? codec->padding : 0;
    if (now.rate != codec->cut_rate && codec->cut_rate > 0) {
        delay = delay * now.rate / codec->cut_rate;
        padding = padding * now.rate / codec->cut_rate;
    }
    codec->cut_rate = now.rate;
    codec->cut_channels = now.channels;
    codec->skip = static_cast<uint32_t>(delay);
    codec->cut = static_cast<uint32_t>(padding);
    codec->held.size = 0;
}

/// Decodes the waiting units into free output buffers, one each, with the codec's lock held.
void push_audio(AMediaCodec *codec) {
    while (codec->waiting_count > 0 && codec->error == AMEDIA_OK && !codec->ended) {
        Unit &unit = codec->waiting[codec->waiting_head];
        const bool vorbis = codec->type == kVorbisCodec;
        const uint32_t taken = vorbis ? codec->vorbis_configs : codec->opus_configs, wanted = vorbis ? 2 : 3;
        if ((codec->type == APKRT_AUDIO_CODEC_OPUS || vorbis) && unit.bytes.size > 0 &&
            (taken < wanted || (unit.flags & kUnitConfig) != 0)) {
            // C2SoftOpusDec takes its first three units as its configuration, C2SoftVorbisDec its first two, flagged
            // or not, and each ignores a flagged one after them.
            if (taken < wanted && !(vorbis ? vorbis_config(codec, unit.bytes.data, unit.bytes.size)
                                           : opus_config(codec, unit.bytes.data, unit.bytes.size))) {
                codec->error = AMEDIA_ERROR_UNKNOWN;
                return;
            }
            if ((unit.flags & APKRT_VIDEO_DECODER_END_OF_STREAM) != 0) {
                unit.bytes.size = 0;  // the end on its own after it
                unit.flags &= ~kUnitConfig;
                continue;
            }
            codec->waiting_head = (codec->waiting_head + 1) % kInputs;
            codec->waiting_count--;
            continue;
        }
        // AAC and FLAC take a configuration; FLAC's first unit is one, flagged or not, as C2SoftFlacDec forces it.
        // MP3's and raw's decoders take a flagged unit as any other.
        const bool takes = codec->type == APKRT_AUDIO_CODEC_AAC || codec->type == APKRT_AUDIO_CODEC_FLAC;
        const bool flac_config = codec->type == APKRT_AUDIO_CODEC_FLAC && codec->decoder == 0 && unit.bytes.size > 0;
        if ((takes && (unit.flags & kUnitConfig) != 0) || flac_config) {
            // The configuration again (an app's, or after a flush) leaves a configured codec as it is.
            if (codec->decoder == 0) {
                if (!make_audio(codec, unit.bytes.data, unit.bytes.size)) {
                    codec->error = AMEDIA_ERROR_UNKNOWN;
                    return;
                }
                // C2SoftFlacDec's STREAMINFO is a configuration update of its own, which the next buffer brings
                // even without frames [verified: media-codec-decoders-test].
                codec->announce = codec->type == APKRT_AUDIO_CODEC_FLAC;
            }
            if ((unit.flags & APKRT_VIDEO_DECODER_END_OF_STREAM) != 0) {
                unit.bytes.size = 0;  // the end on its own after it, as CCodec's buffer channel queues it
                unit.flags &= ~kUnitConfig;
                continue;
            }
        } else {
            const int index = free_output(codec);
            if (index < 0) return;
            Output &output = codec->outputs[index];
            // A unit with the end of the stream is its bytes, then the end on its own at its time, as CCodec's
            // buffer channel queues them.
            const uint32_t flags_then = unit.flags;
            const bool split = (unit.flags & APKRT_VIDEO_DECODER_END_OF_STREAM) != 0 && unit.bytes.size > 0;
            if (split) unit.flags &= ~uint32_t{APKRT_VIDEO_DECODER_END_OF_STREAM};
            int64_t time_us = 0;
            const long frames = unit_frames(codec, unit, &time_us);
            // An Opus or Vorbis packet whose frames were all discarded gives no buffer, as the decoders' empty work.
            if ((codec->type == APKRT_AUDIO_CODEC_OPUS || codec->type == kVorbisCodec) && frames == 0 &&
                (unit.flags & APKRT_VIDEO_DECODER_END_OF_STREAM) == 0) {
                if (split) {
                    unit.bytes.size = 0;
                    unit.flags = flags_then;
                    continue;  // the end, as the next unit
                }
                codec->waiting_head = (codec->waiting_head + 1) % kInputs;
                codec->waiting_count--;
                continue;
            }
            const bool changed = (frames > 0 || codec->announce) && !(codec->decoded == codec->attached);
            if (changed) retrim(codec);
            if (frames < 0 || !trim(codec, static_cast<size_t>(frames), output)) {
                codec->error = AMEDIA_ERROR_UNKNOWN;
                return;
            }
            const bool end = (unit.flags & APKRT_VIDEO_DECODER_END_OF_STREAM) != 0;
            if (changed) {
                output.format = audio_format(codec, codec->decoded);
                output.decoded = true;
                codec->attached = codec->decoded;
            }
            codec->announce = false;
            const uint32_t flags = end ? static_cast<uint32_t>(AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) : 0u;
            output.info = AMediaCodecBufferInfo{0, static_cast<int32_t>(output.bytes.size), time_us, flags};
            make_ready(codec, index);
            if (end) codec->ended = true;  // the padding still held is never given out
            if (split) {
                unit.bytes.size = 0;
                unit.flags = flags_then;
                continue;  // the end, as the next unit
            }
        }
        codec->waiting_head = (codec->waiting_head + 1) % kInputs;
        codec->waiting_count--;
    }
}

/// Whether the next ready buffer comes with a format change; it is then the output format, given to the app. The
/// buffers the app holds keep the one they came with.
bool take_format(AMediaCodec *codec) {
    if (codec->ready_count == 0) return false;
    Output &next = codec->outputs[codec->ready[codec->ready_head]];
    if (next.format == nullptr) return false;
    for (Output &output : codec->outputs) {
        if (output.state != Output::kHeld || output.own != nullptr || codec->output_format == nullptr) continue;
        output.own = AMediaFormat_new();
        if (output.own != nullptr) AMediaFormat_copy(output.own, codec->output_format);
    }
    AMediaFormat_delete(codec->output_format);
    codec->output_format = next.format;
    next.format = nullptr;
    codec->told_decoded = codec->told_decoded || next.decoded;
    if (next.format_only) {  // the change comes alone, as Android's after a flush
        next.format_only = false;
        next.state = Output::kFree;
        codec->ready_head = (codec->ready_head + 1) % kOutputs;
        codec->ready_count--;
    }
    return true;
}

// The AAC encoder.

/// MediaCodecInfo.CodecProfileLevel's AACObjectLC.
constexpr int32_t kAacLc = 2;

/// The encoder's output format: configure's, and with `csd` csd-0's too, as CCodec gives it with the first output.
AMediaFormat *encoder_format(const AMediaCodec *codec, bool csd) {
    AMediaFormat *format = AMediaFormat_new();
    if (format == nullptr) return nullptr;
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, kAacType);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_SAMPLE_RATE, codec->configured.rate);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT, codec->configured.channels);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, static_cast<int32_t>(codec->bitrate));
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_AAC_PROFILE, kAacLc);
    if (csd && codec->codec_data.data != nullptr && codec->codec_data.size > 0) {
        AMediaFormat_setBuffer(format, AMEDIAFORMAT_KEY_CSD_0, codec->codec_data.data, codec->codec_data.size);
    }
    return format;
}

/// Adds an output to give: `length` bytes, its flags and time; false without memory.
bool add_record(AMediaCodec *codec, const uint8_t *data, uint32_t length, uint32_t flags, int64_t time_us) {
    const size_t need = codec->records_used + sizeof(EncodedRecord) + length;
    if (codec->records.data == nullptr || need > codec->records.size) {
        const size_t doubled = codec->records.size * 2;
        if (!resize(&codec->records, need > doubled ? need : doubled)) return false;
    }
    const EncodedRecord record{length, flags, time_us};
    memcpy(codec->records.data + codec->records_used, &record, sizeof record);
    if (length > 0) memcpy(codec->records.data + codec->records_used + sizeof record, data, length);
    codec->records_last = codec->records_used;
    codec->records_used = need;
    return true;
}

/// Counts an input of `size` PCM bytes at `time_us` as C2SoftAacEnc does: the first one's time is the first unit's,
/// and one earlier than the end of the input before it starts at that end. False without memory.
bool add_span(AMediaCodec *codec, uint64_t size, int64_t time_us) {
    if (!codec->has_next) {
        codec->next_us = time_us;
        codec->has_next = true;
    }
    if (codec->has_last_end && time_us < codec->last_end_us) time_us = codec->last_end_us;
    codec->last_end_us =
            time_us + static_cast<int64_t>(size / 2) * 1000000 / codec->channels / codec->configured.rate;
    codec->has_last_end = true;
    if (codec->span_count == codec->span_room) {
        const size_t room = codec->span_room > 0 ? codec->span_room * 2 : 8;
        auto *grown = static_cast<InputSpan *>(realloc(codec->spans, room * sizeof *codec->spans));
        if (grown == nullptr) return false;
        codec->spans = grown, codec->span_room = room;
    }
    codec->spans[codec->span_count++] = InputSpan{codec->fed, size, time_us};
    codec->fed += size;
    return true;
}

/// The time of the PCM byte `at` (since the start or a flush) where a unit ends, as C2SoftAacEnc counts it: the time
/// of the input that holds the byte before it, plus the frames before it in that input (past the last input, from
/// the last one). The inputs before that one go.
int64_t frame_time(AMediaCodec *codec, uint64_t at) {
    const int32_t rate = codec->configured.rate;
    size_t gone = 0;
    while (gone + 1 < codec->span_count && codec->spans[gone].start + codec->spans[gone].bytes < at) gone++;
    if (gone > 0) {
        codec->span_count -= gone;
        memmove(codec->spans, codec->spans + gone, codec->span_count * sizeof *codec->spans);
    }
    if (codec->span_count == 0) return codec->next_us + 1024 * 1000000 / rate;  // no input since then
    const InputSpan &span = codec->spans[0];
    const int64_t samples = at > span.start ? static_cast<int64_t>((at - span.start) / 2) : 0;
    return span.time_us + samples * 1000000 / codec->channels / rate;
}

/// One ENCODE of `size` PCM bytes, or with `end` the ENCODE_END, its out grown at -ENOSPC, its units added to give at
/// their times. False on the host's error or without memory.
bool encode(AMediaCodec *codec, const uint8_t *data, size_t size, bool end) {
    apkrt_audio_encoder call{};
    for (;;) {
        call = apkrt_audio_encoder{};
        call.id = codec->decoder;
        call.data = end ? 0 : reinterpret_cast<uintptr_t>(data);
        call.size = end ? 0 : size;
        call.out = reinterpret_cast<uintptr_t>(codec->encoded.data);
        call.capacity = codec->encoded.data != nullptr ? codec->encoded.size : 0;
        const long result = audio_call(end ? APKRT_AUDIO_CODEC_ENCODE_END : APKRT_AUDIO_CODEC_ENCODE,
                                       reinterpret_cast<uintptr_t>(&call));
        if (result == -ENOSPC && call.produced > call.capacity && call.produced <= (64u << 20)) {
            if (!resize(&codec->encoded, static_cast<size_t>(call.produced))) return false;
            continue;  // the call took nothing
        }
        if (result != 0 || call.produced > call.capacity) return false;
        break;
    }
    const uint64_t unit_bytes = 1024ull * 2 * codec->channels;
    for (uint64_t at = 0; at < call.produced;) {
        uint32_t length = 0;
        if (call.produced - at < sizeof length) return false;
        memcpy(&length, codec->encoded.data + at, sizeof length);
        at += sizeof length;
        if (length > call.produced - at) return false;
        const int64_t time_us = codec->has_next ? codec->next_us : 0;
        codec->units_made++;
        codec->next_us = frame_time(codec, codec->units_made * unit_bytes);
        if (!add_record(codec, codec->encoded.data + at, length, 0, time_us)) return false;
        at += length;
    }
    return true;
}

/// The next waiting input into the host's encoder: csd-0 first with the first input since the start, then its PCM in
/// whole frames (a frame's first bytes wait for the next input), and with the end of the stream the host's last units
/// and the end. False on the host's error or without memory.
bool take_input(AMediaCodec *codec, const Unit &unit) {
    const auto config = static_cast<uint32_t>(AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG);
    const auto end = static_cast<uint32_t>(AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
    if (codec->csd_due) {
        const auto size = static_cast<uint32_t>(codec->codec_data.size);
        if (!add_record(codec, codec->codec_data.data, size, config, unit.time_us)) return false;
        codec->csd_due = false;
    }
    const size_t first = codec->records_used;
    // A unit queued with BUFFER_FLAG_CODEC_CONFIG is PCM as any other, as C2SoftAacEnc takes it.
    const size_t frame = 2u * codec->channels;
    const uint8_t *data = unit.bytes.data;
    size_t size = unit.bytes.size;
    if (size > 0 && !add_span(codec, size, unit.time_us)) return false;
    if (size > 0 && codec->partial_size > 0) {
        const size_t taken = frame - codec->partial_size < size ? frame - codec->partial_size : size;
        memcpy(codec->partial + codec->partial_size, data, taken);
        codec->partial_size += taken, data += taken, size -= taken;
        if (codec->partial_size == frame) {
            codec->partial_size = 0;
            if (!encode(codec, codec->partial, frame, false)) return false;
        }
    }
    const size_t most = APKRT_AUDIO_CODEC_MAX_UNIT / frame * frame;
    while (size >= frame) {
        const size_t whole = size / frame * frame;
        const size_t chunk = whole < most ? whole : most;
        if (!encode(codec, data, chunk, false)) return false;
        data += chunk, size -= chunk;
    }
    if (size > 0) {
        memcpy(codec->partial, data, size);
        codec->partial_size = size;
    }
    if ((unit.flags & APKRT_VIDEO_DECODER_END_OF_STREAM) == 0) return true;
    // The end: a frame's first bytes go, as C2SoftAacEnc's remainder at the end; the host's last units come out.
    codec->partial_size = 0;
    if (!encode(codec, nullptr, 0, true)) return false;
    if (unit.bytes.size > 0 && codec->records_used > first) {
        EncodedRecord last;
        memcpy(&last, codec->records.data + codec->records_last, sizeof last);
        last.flags |= end;
        memcpy(codec->records.data + codec->records_last, &last, sizeof last);
        return true;
    }
    return add_record(codec, nullptr, 0, end, unit.time_us);
}

/// The encoder's work, with the codec's lock held: the outputs made so far into free output buffers in order, and
/// the next waiting input once all of them are given (an app that takes no output stops the input, as Android's
/// codec does), until no output buffer is free or no input waits.
void push_encoder(AMediaCodec *codec) {
    while (codec->error == AMEDIA_OK) {
        while (codec->records_at < codec->records_used) {
            const int index = free_output(codec);
            if (index < 0) return;
            EncodedRecord record;
            memcpy(&record, codec->records.data + codec->records_at, sizeof record);
            Output &output = codec->outputs[index];
            if (!resize(&output.bytes, record.length)) {
                codec->error = AMEDIA_ERROR_UNKNOWN;
                return;
            }
            const uint8_t *bytes = codec->records.data + codec->records_at + sizeof record;
            if (record.length > 0) memcpy(output.bytes.data, bytes, record.length);
            if (codec->format_due) {
                output.format = encoder_format(codec, true);
                output.decoded = true;
                codec->format_due = false;
            }
            const uint32_t flags = record.flags;
            output.info = AMediaCodecBufferInfo{0, static_cast<int32_t>(record.length), record.time_us, flags};
            make_ready(codec, index);
            if ((flags & static_cast<uint32_t>(AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)) != 0) codec->ended = true;
            codec->records_at += sizeof record + record.length;
        }
        codec->records_at = codec->records_used = 0;
        if (codec->ended || codec->waiting_count == 0) return;
        if (!take_input(codec, codec->waiting[codec->waiting_head])) {
            codec->error = AMEDIA_ERROR_UNKNOWN;
            return;
        }
        codec->waiting_head = (codec->waiting_head + 1) % kInputs;
        codec->waiting_count--;
    }
}

// The video encoder.

/// Sends the waiting frames to the host while it takes them, with the codec's lock held.
void push_pictures(AMediaCodec *codec) {
    while (codec->waiting_count > 0 && codec->error == AMEDIA_OK) {
        const Unit &unit = codec->waiting[codec->waiting_head];
        const bool end = (unit.flags & APKRT_VIDEO_DECODER_END_OF_STREAM) != 0;
        apkrt_video_encoder call{};
        call.id = codec->decoder;
        call.data = reinterpret_cast<uintptr_t>(unit.bytes.data);
        call.size = unit.bytes.size;
        call.time_us = unit.time_us;
        call.stride = codec->stream.stride, call.slice_height = codec->stream.slice_height;
        call.flags = (end ? APKRT_VIDEO_ENCODER_END_OF_STREAM : 0) |
                     ((unit.flags & kUnitKey) != 0 ? APKRT_VIDEO_ENCODER_KEY_FRAME : 0);
        // An empty buffer without the end is no frame.
        const long queued = call.size == 0 && !end
                                    ? 0
                                    : encoder_call(APKRT_VIDEO_ENCODER_ENCODE, reinterpret_cast<uintptr_t>(&call));
        if (queued == -EAGAIN) return;
        if (queued != 0) {
            codec->error = AMEDIA_ERROR_UNKNOWN;
            return;
        }
        codec->waiting_head = (codec->waiting_head + 1) % kInputs;
        codec->waiting_count--;
    }
}

/// The time that a frame of `time_us` gets, moved by the offset and scaled; false for one out of range.
bool time_frame(const SurfaceInput &input, int64_t *time_us) {
    if (__builtin_add_overflow(*time_us, input.offset_us, time_us)) return false;
    if (input.time_scale <= 0) return true;
    const double scaled = static_cast<double>(*time_us) * input.time_scale;
    if (!(scaled > -9e18 && scaled < 9e18)) return false;
    *time_us = static_cast<int64_t>(scaled < 0 ? scaled - 0.5 : scaled + 0.5);
    return true;
}

/// Gives a surface's frame of `time_ns` to the host: true when it became a frame; -EAGAIN in `*answer` when the host
/// has no room yet. One not later than the frame before it is dropped.
bool submit_frame(AMediaCodec *codec, const minato_BufferQueue_frame &frame, int64_t time_ns, long *answer) {
    SurfaceInput &input = codec->input;
    int64_t time_us = time_ns / 1000;
    *answer = 0;
    if (!time_frame(input, &time_us) || time_us <= input.previous_us) return false;
    uint64_t buffer = 0;
    if (AHardwareBuffer_getId(frame.buffer, &buffer) != 0) buffer = 0;
    apkrt_video_encoder call{};
    call.id = codec->decoder;
    call.data = buffer;
    call.time_us = time_us;
    call.flags = codec->key_asked ? APKRT_VIDEO_ENCODER_KEY_FRAME : 0;
    *answer = encoder_call(APKRT_VIDEO_ENCODER_ENCODE_BUFFER, reinterpret_cast<uintptr_t>(&call));
    if (*answer == -EINVAL && !input.told_format) {
        AHardwareBuffer_Desc description{};
        AHardwareBuffer_describe(frame.buffer, &description);
        __android_log_print(ANDROID_LOG_WARN, "AMediaCodec", "no frame encoded from a buffer of format %u",
                            description.format);
        input.told_format = true;
    }
    if (*answer == -EINVAL) *answer = 0;
    else if (*answer == 0) {
        input.previous_us = time_us;
        codec->key_asked = false;
        return true;
    }
    if (*answer != 0 && *answer != -EAGAIN) codec->error = AMEDIA_ERROR_UNKNOWN;
    return false;
}

/// Whether drop-input-frames drops a frame of `time_us`: the last action not after it holds from now on.
bool drops_frame(SurfaceInput &input, int64_t time_us) {
    int due = 0;
    while (due < input.action_count && input.actions[due].time_us <= time_us) due++;
    if (due > 0) {
        input.suspended = input.actions[due - 1].suspend;
        input.action_count -= due;
        memmove(input.actions, input.actions + due, static_cast<size_t>(input.action_count) * sizeof *input.actions);
    }
    return input.suspended;
}

void let_latest_go(SurfaceInput &input) {
    if (input.has_latest) queue_functions()->release_slot(input.surface->queue, input.latest.slot);
    input.has_latest = false;
    input.repeat_at_us = 0;
}

/// Sends the input surface's frames, its repeats and its end to the host while it takes them, with the codec's lock
/// held. False while the host has no room for one that waits. After an error and after the end the frames go
/// unencoded, so that their producer never waits.
bool push_surface(AMediaCodec *codec) {
    SurfaceInput &input = codec->input;
    if (input.surface == nullptr) return true;
    const QueueFunctions *functions = queue_functions();
    const auto lost = [codec] { return codec->failed || codec->error != AMEDIA_OK; };
    while (input.has_frame || functions->acquire(input.surface->queue, &input.frame) == 0) {
        input.has_frame = true;
        long answer = 0;
        bool became = false;
        if (!lost() && !input.end_sent && !drops_frame(input, input.frame.timestamp / 1000)) {
            became = submit_frame(codec, input.frame, input.frame.timestamp, &answer);
            if (answer == -EAGAIN) {
                input.repeat_at_us = 0;  // a newer frame waits
                return false;
            }
        }
        input.has_frame = false;
        if (became && input.repeat_after_us > 0) {
            let_latest_go(input);
            input.latest = input.frame;
            input.has_latest = true;
            input.repeats_left = kRepeats;
            input.repeat_at_us = now_us() + input.repeat_after_us;
        } else {
            functions->release_slot(input.surface->queue, input.frame.slot);
        }
    }
    if (lost() || input.end_sent) {
        let_latest_go(input);
        return true;
    }
    if (input.end_asked) {
        apkrt_video_encoder call{};
        call.id = codec->decoder;
        call.flags = APKRT_VIDEO_ENCODER_END_OF_STREAM;
        const long ended = encoder_call(APKRT_VIDEO_ENCODER_ENCODE, reinterpret_cast<uintptr_t>(&call));
        if (ended == -EAGAIN) return false;
        if (ended != 0) codec->error = AMEDIA_ERROR_UNKNOWN;
        input.end_sent = true;
        let_latest_go(input);
        return true;
    }
    if (input.repeat_at_us != 0 && now_us() >= input.repeat_at_us) {
        input.repeat_at_us = 0;
        if (input.suspended) return true;
        long answer = 0;
        int64_t time_ns = 0;
        const bool became = !__builtin_add_overflow(input.latest.timestamp, input.repeat_after_us * 1000, &time_ns) &&
                            submit_frame(codec, input.latest, time_ns, &answer);
        if (answer == -EAGAIN) {
            input.repeat_at_us = now_us();
            return false;
        }
        input.latest.timestamp = time_ns;
        if (became && --input.repeats_left > 0) input.repeat_at_us = now_us() + input.repeat_after_us;
        else let_latest_go(input);
    }
    return true;
}

void set_colors(AMediaFormat *format, const apkrt_video_encoder &stream);

/// The video encoder's output format: configure's, and with `sets` (SPS and PPS, each after its start code) csd-0's
/// and csd-1's too, as CCodec gives it with the first output.
AMediaFormat *picture_format(const AMediaCodec *codec, const uint8_t *sets, size_t size) {
    AMediaFormat *format = AMediaFormat_new();
    if (format == nullptr) return nullptr;
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, kAvcType);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, codec->width);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, codec->height);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, static_cast<int32_t>(codec->stream.bitrate));
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE,
                          static_cast<int32_t>((codec->stream.frame_rate + 500) / 1000));
    set_colors(format, codec->stream);
    if (sets == nullptr || size < 8) return format;
    size_t second = 4;
    static constexpr uint8_t start_code[4] = {0, 0, 0, 1};
    while (second + 4 <= size && memcmp(sets + second, start_code, sizeof start_code) != 0) second++;
    if (second + 4 > size) second = size;
    AMediaFormat_setBuffer(format, AMEDIAFORMAT_KEY_CSD_0, sets, second);
    if (second < size) AMediaFormat_setBuffer(format, AMEDIAFORMAT_KEY_CSD_1, sets + second, size - second);
    return format;
}

/// Takes the host's units into free output buffers, with the codec's lock held.
void pull_pictures(AMediaCodec *codec) {
    while (!codec->ended && codec->error == AMEDIA_OK) {
        const int index = free_output(codec);
        if (index < 0) return;
        Output &output = codec->outputs[index];
        apkrt_video_encoder call{};
        call.id = codec->decoder;
        call.data = reinterpret_cast<uintptr_t>(output.bytes.data);
        call.size = output.bytes.data != nullptr ? output.bytes.size : 0;
        long got = encoder_call(APKRT_VIDEO_ENCODER_DEQUEUE, reinterpret_cast<uintptr_t>(&call));
        if (got == -ENOSPC && resize(&output.bytes, call.size)) {
            call.data = reinterpret_cast<uintptr_t>(output.bytes.data);
            call.size = output.bytes.size;
            got = encoder_call(APKRT_VIDEO_ENCODER_DEQUEUE, reinterpret_cast<uintptr_t>(&call));
        }
        if (got == -EAGAIN) return;
        if (got != 0) {
            codec->error = AMEDIA_ERROR_UNKNOWN;
            return;
        }
        const auto flag = [&call](uint32_t host, int ours) {
            return (call.flags & host) != 0 ? static_cast<uint32_t>(ours) : 0u;
        };
        if ((call.flags & APKRT_VIDEO_ENCODER_CONFIG) != 0) {
            output.format = picture_format(codec, output.bytes.data, call.size);
            output.decoded = true;
        }
        output.info = AMediaCodecBufferInfo{
                0, static_cast<int32_t>(call.size), call.time_us,
                flag(APKRT_VIDEO_ENCODER_CONFIG, AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) |
                        flag(APKRT_VIDEO_ENCODER_KEY_FRAME, AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) |
                        flag(APKRT_VIDEO_ENCODER_END_OF_STREAM, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)};
        make_ready(codec, index);
        codec->ended = (call.flags & APKRT_VIDEO_ENCODER_END_OF_STREAM) != 0;
    }
}

/// The bytes of a frame in the input's rows, the picture's size being even.
size_t picture_bytes(const AMediaCodec *codec) {
    return size_t{codec->stream.stride} * codec->stream.slice_height * 3 / 2;
}

/// An input buffer's frame into `unit` as the host takes it, NV12: an I420 one's chroma interleaved.
bool take_picture(const AMediaCodec *codec, const Bytes &input, Unit &unit) {
    const size_t bytes = picture_bytes(codec), luma = bytes / 3 * 2;
    if (!resize(&unit.bytes, bytes)) return false;
    memcpy(unit.bytes.data, input.data, codec->planar ? luma : bytes);
    if (!codec->planar) return true;
    const uint8_t *cb = input.data + luma, *cr = cb + luma / 4;
    uint8_t *to = unit.bytes.data + luma;
    for (size_t at = 0; at < luma / 4; at++) {
        to[2 * at] = cb[at];
        to[2 * at + 1] = cr[at];
    }
    return true;
}

void pump(AMediaCodec *codec) {
    if (codec->state != AMediaCodec::kStarted) return;
    if (codec->encoder && !codec->audio) {
        push_pictures(codec);
        push_surface(codec);
        pull_pictures(codec);
        push_pictures(codec);
        push_surface(codec);
        return;
    }
    if (codec->encoder) {
        push_encoder(codec);
        return;
    }
    if (codec->audio) {
        push_audio(codec);
        return;
    }
    push_units(codec);
    pull_frames(codec);
    push_units(codec);
}

/// Waits up to `timeout_us` (forever below 0) for `ready`, pumping every 2 ms, with the started codec's lock held:
/// AMEDIA_OK once it is, AMEDIACODEC_INFO_TRY_AGAIN_LATER after the time, the codec's error, or
/// AMEDIA_ERROR_INVALID_OPERATION when a call on another thread ended the wait.
template <typename Ready>
ssize_t wait_for(AMediaCodec *codec, int64_t timeout_us, Ready ready) {
    const int64_t deadline = timeout_us < 0 ? INT64_MAX : now_us() + timeout_us;
    const unsigned waits_ended = codec->waits_ended;
    for (;;) {
        pump(codec);
        if (ready()) return AMEDIA_OK;
        if (codec->error != AMEDIA_OK) return codec->error;
        const int64_t left = deadline - now_us();
        if (left <= 0) return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
        codec->waiters++;
        pthread_mutex_unlock(&codec->mutex);
        usleep(static_cast<useconds_t>(left < 2000 ? left : 2000));
        pthread_mutex_lock(&codec->mutex);
        codec->waiters--;
        if (codec->state != AMediaCodec::kStarted || codec->waits_ended != waits_ended) {
            return AMEDIA_ERROR_INVALID_OPERATION;
        }
    }
}

/// A free input buffer's index, or -1 while every one is out or the host is four units behind.
int free_input(AMediaCodec *codec) {
    if (codec->waiting_count >= kInputs || codec->input_ended || codec->input.surface != nullptr) return -1;
    for (int index = 0; index < kInputs; index++) {
        if (!codec->input_dequeued[index]) return index;
    }
    return -1;
}

int take_ready(AMediaCodec *codec) {
    const int index = codec->ready[codec->ready_head];
    codec->ready_head = (codec->ready_head + 1) % kOutputs;
    codec->ready_count--;
    codec->outputs[index].state = Output::kHeld;
    return index;
}

/// An output buffer the app gave back, free again.
void free_output_buffer(Output &output) {
    output.state = Output::kFree;
    AMediaFormat_delete(output.own);
    output.own = nullptr;
}

/// Drops every unit and frame, with the codec's lock held. A video format the app never saw comes again with the next
/// frame.
void drop_buffers(AMediaCodec *codec) {
    codec->waiting_head = codec->waiting_count = 0;
    codec->ready_head = codec->ready_count = 0;
    for (auto &output : codec->outputs) {
        free_output_buffer(output);
        output.token = 0;  // the runtime ended the tokens
        output.format_only = false;
        if (output.format != nullptr) codec->frame_width = 0;
        AMediaFormat_delete(output.format);
        output.format = nullptr;
    }
    for (bool &dequeued : codec->input_dequeued) dequeued = false;
    codec->ended = false;
    codec->input_ended = false;
}

/// The feeder: takes the input surface's frames as they come, until stop_feeding.
void *feed(void *argument) {
    auto *codec = static_cast<AMediaCodec *>(argument);
    pthread_mutex_lock(&codec->mutex);
    InputSurface *surface = codec->input.surface;
    while (codec->input.feeding) {
        pthread_mutex_lock(&surface->lock);
        const uint64_t seen = surface->arrivals;
        pthread_mutex_unlock(&surface->lock);
        const bool room = push_surface(codec);
        if (!room) pull_pictures(codec);  // the host has room again once its units are taken
        const int64_t until = room ? codec->input.repeat_at_us : now_us() + 2000;
        pthread_mutex_unlock(&codec->mutex);
        pthread_mutex_lock(&surface->lock);
        if (surface->arrivals == seen && until == 0) {
            pthread_cond_wait(&surface->arrived, &surface->lock);
        } else if (surface->arrivals == seen) {
            const timespec at{static_cast<time_t>(until / 1000000), static_cast<long>(until % 1000000 * 1000)};
            pthread_cond_timedwait(&surface->arrived, &surface->lock, &at);
        }
        pthread_mutex_unlock(&surface->lock);
        pthread_mutex_lock(&codec->mutex);
    }
    pthread_mutex_unlock(&codec->mutex);
    return nullptr;
}

/// Ends the feeder, with the codec's lock held, which it lets go while it waits; also for one that another thread's
/// call is ending, which uses the surface until then.
void stop_feeding(AMediaCodec *codec) {
    codec->waiters++;
    while (codec->input.ending) {
        pthread_mutex_unlock(&codec->mutex);
        usleep(1000);
        pthread_mutex_lock(&codec->mutex);
    }
    codec->waiters--;
    if (!codec->input.feeding) return;
    codec->input.feeding = false;
    codec->input.ending = true;
    wake(codec->input.surface);
    const pthread_t feeder = codec->input.feeder;
    codec->waiters++;
    pthread_mutex_unlock(&codec->mutex);
    pthread_join(feeder, nullptr);
    pthread_mutex_lock(&codec->mutex);
    codec->waiters--;
    codec->input.ending = false;
}

/// The codec without its input surface, with the codec's lock held and the feeder ended: the surface ended too, which
/// refuses its producer from then on, or a persistent one free for another encoder, with the frames still queued.
void end_surface(AMediaCodec *codec) {
    SurfaceInput &input = codec->input;
    InputSurface *surface = input.surface;
    if (surface == nullptr) return;
    let_latest_go(input);
    if (input.has_frame) queue_functions()->release_slot(surface->queue, input.frame.slot);
    input = SurfaceInput{};
    if (!surface->persistent) {
        queue_functions()->release(surface->queue);
        return;
    }
    pthread_mutex_lock(&persistent_lock);
    surface->taken = false;
    pthread_mutex_unlock(&persistent_lock);
    sweep_surfaces();
}

bool get_number(AMediaFormat *format, const char *key, double *number);

/// `surface` as the configured encoder's input, with the codec's lock held.
void take_surface(AMediaCodec *codec, InputSurface *surface) {
    end_surface(codec);
    SurfaceInput &input = codec->input;
    input.surface = surface;
    input.previous_us = input.suspended_at = -1;
    int32_t suspended = 0;
    int64_t repeat = 0;
    AMediaFormat_getInt32(codec->input_format, "create-input-buffers-suspended", &suspended);
    input.suspended = suspended != 0;
    if (AMediaFormat_getInt64(codec->input_format, AMEDIAFORMAT_KEY_REPEAT_PREVIOUS_FRAME_AFTER, &repeat) &&
        repeat > 0 && repeat < INT64_MAX / 1000000) {
        input.repeat_after_us = repeat;
    }
    double capture = 0, rate = 0;
    if (get_number(codec->input_format, AMEDIAFORMAT_KEY_CAPTURE_RATE, &capture) &&
        get_number(codec->input_format, AMEDIAFORMAT_KEY_FRAME_RATE, &rate) && capture > 0 && rate > 0 &&
        (rate > 2 * capture || capture > 2 * rate)) {
        input.time_scale = capture / rate;
    }
    queue_functions()->size(surface->queue, codec->width, codec->height);
}

/// setParameters' keys of an input surface, with the codec's lock held.
void set_surface_parameters(SurfaceInput &input, AMediaFormat *asked) {
    int32_t suspend = 0;
    int64_t time_us = 0;
    // GraphicBufferSource::setTimeOffsetUs takes only a negative one; CCodec logs its refusal and goes on.
    if (AMediaFormat_getInt64(asked, "time-offset-us", &time_us) && time_us < 0) input.offset_us = time_us;
    if (!AMediaFormat_getInt32(asked, "drop-input-frames", &suspend)) return;
    if (!AMediaFormat_getInt64(asked, "drop-start-time-us", &time_us) || time_us == -1) {
        input.suspended = suspend != 0;
        return;
    }
    // Not from a time to come, nor before the last one.
    if (time_us > now_us() || time_us < input.suspended_at || input.action_count == kActions) return;
    input.suspended_at = time_us;
    input.actions[input.action_count++] = SurfaceAction{time_us, suspend != 0};
}

/// Joins an asynchronous thread that was stopped, with the codec's lock held, which it lets go while it waits; on
/// the thread itself (a delete from its own callback, which Android does not allow either) it detaches it.
void join_thread(AMediaCodec *codec) {
    if (!codec->thread_joinable) return;
    codec->thread_joinable = false;
    if (pthread_equal(codec->thread, pthread_self())) {
        pthread_detach(codec->thread);
        return;
    }
    codec->waiters++;
    pthread_mutex_unlock(&codec->mutex);
    pthread_join(codec->thread, nullptr);
    pthread_mutex_lock(&codec->mutex);
    codec->waiters--;
}

/// Whether the codec has formats to tell: from configure to stop, but not after an error, as Android's.
bool has_formats(const AMediaCodec *codec) {
    return codec->state != AMediaCodec::kMade && codec->state != AMediaCodec::kReleased && !codec->failed &&
           codec->error == AMEDIA_OK;
}

/// Whether the call comes from one of the codec's callbacks; with its lock held.
bool from_callback(const AMediaCodec *codec) {
    for (const Caller *caller = codec->callers; caller != nullptr; caller = caller->next) {
        if (pthread_equal(caller->thread, pthread_self())) return true;
    }
    return false;
}

/// Waits until another thread's stop or reset is done, as Android's calls wait for the one before them, with the
/// codec's lock held, which it lets go; false in one of the codec's callbacks, which that stop waits for.
bool settled(AMediaCodec *codec) {
    if (!codec->ending) return true;
    if (from_callback(codec)) return false;
    codec->waiters++;
    while (codec->ending) {
        pthread_mutex_unlock(&codec->mutex);
        usleep(200);
        pthread_mutex_lock(&codec->mutex);
    }
    codec->waiters--;
    return true;
}

/// Ends the asynchronous thread, with the codec's lock held. Stopped from its own callback (a stop of the app's) the
/// thread stays joinable, as after the codec released itself (e2c3), and the next start or the delete joins it, so
/// that a delete on another thread never frees the codec while the thread still returns into it.
void stop_thread(AMediaCodec *codec) {
    if (codec->thread_running) {
        codec->stopping = true;
        codec->thread_running = false;
    }
    // Also one that release_itself told to stop, which may still be in a callback.
    if (!pthread_equal(codec->thread, pthread_self())) join_thread(codec);
}

void end_decoder(AMediaCodec *codec) {
    if (codec->decoder != 0 && codec->audio) audio_call(APKRT_AUDIO_CODEC_DESTROY, codec->decoder);
    apk_vorbis_close(codec->vorbis);
    codec->vorbis = nullptr;
    if (codec->decoder != 0 && !codec->audio) {
        if (codec->encoder) encoder_call(APKRT_VIDEO_ENCODER_DESTROY, codec->decoder);
        else video_call(APKRT_VIDEO_DECODER_DESTROY, codec->decoder);
    }
    codec->decoder = 0;
    drop_buffers(codec);
    codec->error = AMEDIA_OK;
}

/// Ends the surface and the codec's claim of it, with the codec's lock held.
void end_window(AMediaCodec *codec) {
    if (codec->window != nullptr) {
        // The size release_frame gave a queue's window, as Android's disconnect does; a host window's is the app's.
        if (codec->host_window == 0) ANativeWindow_setBuffersGeometry(codec->window, 0, 0, 0);
        window_functions()->unclaim(codec->window);
        ANativeWindow_release(codec->window);
    }
    codec->window = nullptr;
    codec->host_window = 0;
}

/// The codec as it was made, for stop and reset, with the codec's lock held: its thread, decoder and surface ended,
/// the waits on other threads too, no error, and as Android's Initialized state clears the callback, no
/// asynchronous mode. While a join lets the lock go, the codec is `ending` and every other call that sets it up waits;
/// its buffers are gone for the rest.
void make_anew(AMediaCodec *codec) {
    codec->ending = true;
    codec->state = AMediaCodec::kMade;
    codec->waits_ended++;
    stop_thread(codec);
    stop_feeding(codec);
    end_surface(codec);  // as Android's, whose consumer goes with the component
    end_decoder(codec);
    end_window(codec);  // a surface is configure's, as Android's
    codec->failed = false;
    codec->callbacks = AMediaCodecOnAsyncNotifyCallback{};
    codec->userdata = nullptr;
    codec->asynchronous = false;
    codec->ending = false;  // the state stays, which a delete in a callback may have set meanwhile
}

/// What release_frame did with a frame.
enum class Released { kDropped, kRendered, kWindowGone };

/// A surface decoder's frame drawn into a slot of the window, in the frame's size, and queued at `timestamp_ns`, or
/// with `render` false dropped, with the codec's lock held. A slot the host cannot draw into goes back free, and the
/// frame with it. Into a host window the host draws and presents it itself, at `timestamp_ns` when `at_time`.
Released release_frame(AMediaCodec *codec, const Output &frame, bool render, int64_t timestamp_ns, bool at_time) {
    apkrt_video_decoder call{};
    call.id = codec->decoder;
    call.data = frame.token;
    if (render && codec->host_window != 0) {
        call.size = codec->host_window;
        call.time_us = at_time && timestamp_ns > 0 ? timestamp_ns / 1000 : 0;
        call.flags = codec->scaling;
        const long rendered = video_call(APKRT_VIDEO_DECODER_RENDER_WINDOW, reinterpret_cast<uintptr_t>(&call));
        return rendered == 0         ? Released::kRendered
               : rendered == -ENODEV ? Released::kWindowGone
                                     : Released::kDropped;  // the background's -EIO among them: no frame shows
    }
    const WindowFunctions *functions = window_functions();
    AHardwareBuffer *buffer = nullptr;
    int32_t slot = -1;
    uint64_t buffer_id = 0;
    if (render) ANativeWindow_setBuffersGeometry(codec->window, frame.width, frame.height, 0);
    if (!render || functions == nullptr || functions->dequeue(codec->window, &buffer, &slot) != 0) {
        video_call(APKRT_VIDEO_DECODER_DISCARD, reinterpret_cast<uintptr_t>(&call));
        return Released::kDropped;
    }
    if (AHardwareBuffer_getId(buffer, &buffer_id) != 0) buffer_id = 0;
    call.size = buffer_id;
    const long rendered = buffer_id != 0 ? video_call(APKRT_VIDEO_DECODER_RENDER, reinterpret_cast<uintptr_t>(&call))
                                         : -EINVAL;
    if (rendered == 0) {
        minato_BufferQueue_settings settings{};
        settings.timestamp = timestamp_ns;
        settings.exact_time = 1;  // a frame at time 0 keeps it, as Android's codec queues its time
        functions->queue(codec->window, slot, &settings);
        return Released::kRendered;
    }
    {
        if (rendered == -EINVAL && buffer_id != 0 && !codec->told_format) {
            // Android configures such a surface too and its consumer never gets an image (an RGB_565 reader).
            AHardwareBuffer_Desc description{};
            AHardwareBuffer_describe(buffer, &description);
            __android_log_print(ANDROID_LOG_WARN, "AMediaCodec", "no frame drawn into a buffer of format %u",
                                description.format);
            codec->told_format = true;
        }
        if (buffer_id == 0) video_call(APKRT_VIDEO_DECODER_DISCARD, reinterpret_cast<uintptr_t>(&call));
        functions->cancel(codec->window, slot);
    }
    return Released::kDropped;
}

/// The codec released by itself, its window gone, with the codec's lock held: no decoder, no surface, no more calls.
/// Its thread is told to stop and never joined here, as the caller is the app's thread of a releaseOutputBuffer, which
/// may hold a lock of the app's that the thread's callback waits for; the delete joins it.
void release_itself(AMediaCodec *codec) {
    codec->stopping = true;
    codec->thread_running = false;
    end_decoder(codec);
    end_window(codec);
    codec->state = AMediaCodec::kReleased;
}

/// releaseOutputBuffer and releaseOutputBufferAtTime: the buffer free again, its frame drawn first when `render`, at
/// `timestamp_ns` (below 0: the frame's time, presented at once); the frame rendered callback after it.
media_status_t release_output(AMediaCodec *codec, size_t index, bool render, int64_t timestamp_ns) {
    if (codec == nullptr || index >= kOutputs) return AMEDIA_ERROR_INVALID_PARAMETER;
    AMediaCodecOnFrameRendered callback = nullptr;
    void *userdata = nullptr;
    int64_t time_us = 0, rendered_ns = 0;
    {
        Lock hold(&codec->mutex);
        Output &output = codec->outputs[index];
        if (codec->state != AMediaCodec::kStarted || output.state != Output::kHeld) {
            return AMEDIA_ERROR_INVALID_OPERATION;
        }
        if (output.token != 0) {
            time_us = output.info.presentationTimeUs;
            rendered_ns = timestamp_ns >= 0 ? timestamp_ns : minato_media_time_ns(time_us);
            const Released released = release_frame(codec, output, render, rendered_ns, timestamp_ns >= 0);
            output.token = 0;
            if (released == Released::kWindowGone) {
                release_itself(codec);
                return AMEDIA_ERROR_INVALID_OPERATION;
            }
            if (released == Released::kRendered) {
                callback = codec->rendered;
                userdata = codec->rendered_userdata;
            }
        }
        free_output_buffer(output);
        pump(codec);
    }
    if (callback != nullptr) callback(codec, userdata, time_us, rendered_ns);
    return AMEDIA_OK;
}

/// The codec's end, called with its lock: waits for the calls and the callback threads that still need it.
void destroy(AMediaCodec *codec) {
    while (codec->waiters > 0 || codec->callers != nullptr) {  // each has left before it lets the lock go for good
        pthread_mutex_unlock(&codec->mutex);
        usleep(500);
        pthread_mutex_lock(&codec->mutex);
    }
    end_surface(codec);
    end_decoder(codec);
    end_window(codec);
    pthread_mutex_unlock(&codec->mutex);
    AMediaFormat_delete(codec->input_format);
    AMediaFormat_delete(codec->output_format);
    apk_vorbis_close(codec->vorbis);
    free(codec->vorbis_ident.data);
    free(codec->codec_data.data);
    for (auto &later : codec->later_csd) free(later.data);
    free(codec->pcm.data);
    free(codec->held.data);
    for (auto &input : codec->inputs) free(input.data);
    for (auto &unit : codec->waiting) free(unit.bytes.data);
    for (auto &output : codec->outputs) free(output.bytes.data);
    free(codec->encoded.data);
    free(codec->records.data);
    free(codec->spans);
    pthread_mutex_destroy(&codec->mutex);
    free(codec);
}

/// destroy, on a thread of its own.
void *destroy_late(void *argument) {
    auto *codec = static_cast<AMediaCodec *>(argument);
    pthread_mutex_lock(&codec->mutex);
    destroy(codec);
    return nullptr;
}

/// Asynchronous mode's thread: pumps and calls the app back, outside the lock, until stop.
void *run_callbacks(void *argument) {
    auto *codec = static_cast<AMediaCodec *>(argument);
    pthread_mutex_lock(&codec->mutex);
    Caller self{pthread_self(), codec->callers};
    codec->callers = &self;
    const unsigned generation = codec->generation;
    const auto running = [&] { return !codec->stopping && codec->generation == generation; };
    const auto calling = [&] { return running() && codec->state == AMediaCodec::kStarted; };
    // One callback, outside the lock, by the table and userdata that were the codec's under it.
    const auto call_out = [&](auto &&call) {
        const AMediaCodecOnAsyncNotifyCallback callbacks = codec->callbacks;
        void *const userdata = codec->userdata;
        codec->callbacks_begun++;
        pthread_mutex_unlock(&codec->mutex);
        call(callbacks, userdata);
        pthread_mutex_lock(&codec->mutex);
        codec->callbacks_done++;
    };
    while (running()) {
        if (!calling()) {  // flushed: nothing to call until start
            pthread_mutex_unlock(&codec->mutex);
            usleep(2000);
            pthread_mutex_lock(&codec->mutex);
            continue;
        }
        pump(codec);
        bool called = false;
        if (codec->error != AMEDIA_OK) {
            const media_status_t error = codec->error;
            codec->error = AMEDIA_OK;
            codec->failed = true;
            call_out([&](const auto &callbacks, void *userdata) {
                if (callbacks.onAsyncError != nullptr) {
                    callbacks.onAsyncError(codec, userdata, error, 0, "decoding failed");
                }
            });
            continue;
        }
        const int input = free_input(codec);
        if (input >= 0) {
            codec->input_dequeued[input] = true;
            call_out([&](const auto &callbacks, void *userdata) {
                if (callbacks.onAsyncInputAvailable != nullptr) {
                    callbacks.onAsyncInputAvailable(codec, userdata, input);
                }
            });
            called = true;
        }
        if (codec->ready_count > 0 && calling()) {
            if (take_format(codec)) {
                AMediaFormat *format = AMediaFormat_new();
                if (format != nullptr) AMediaFormat_copy(format, codec->output_format);
                call_out([&](const auto &callbacks, void *userdata) {
                    if (format != nullptr && callbacks.onAsyncFormatChanged != nullptr) {
                        callbacks.onAsyncFormatChanged(codec, userdata, format);  // the app's from here on
                    } else {
                        AMediaFormat_delete(format);
                    }
                });
            }
            if (codec->ready_count > 0 && calling()) {
                const int index = take_ready(codec);
                AMediaCodecBufferInfo info = codec->outputs[index].info;
                call_out([&](const auto &callbacks, void *userdata) {
                    if (callbacks.onAsyncOutputAvailable != nullptr) {
                        callbacks.onAsyncOutputAvailable(codec, userdata, index, &info);
                    }
                });
            }
            called = true;
        }
        if (!called) {
            pthread_mutex_unlock(&codec->mutex);
            usleep(2000);
            pthread_mutex_lock(&codec->mutex);
        }
    }
    Caller **link = &codec->callers;
    while (*link != &self) link = &(*link)->next;
    *link = self.next;
    const bool last = codec->deleted && codec->callers == nullptr;
    if (last && codec->waiters == 0) {
        destroy(codec);
        return nullptr;
    }
    pthread_mutex_unlock(&codec->mutex);
    // Another thread's stop may wait for this one's end, and the codec for that stop's: it goes on a thread of its own.
    pthread_t destroyer;
    if (last && pthread_create(&destroyer, nullptr, destroy_late, codec) == 0) pthread_detach(destroyer);
    return nullptr;
}

/// C2SoftAacEnc's sample rates, which it takes strictly.
bool encoder_rate(int32_t rate) {
    const int32_t rates[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
    for (const int32_t each : rates) {
        if (each == rate) return true;
    }
    return false;
}

/// The host's encoder of the configured rate, channels and bit rate into the codec's decoder ID, csd-0 into its
/// codec_data; false where it refuses them.
bool make_encoder(AMediaCodec *codec) {
    if (!resize(&codec->codec_data, APKRT_AUDIO_CODEC_MAX_CONFIG)) return false;
    apkrt_audio_encoder call{};
    call.rate = static_cast<uint32_t>(codec->configured.rate);
    call.channels = codec->channels;
    call.bitrate = codec->bitrate;
    call.out = reinterpret_cast<uintptr_t>(codec->codec_data.data);
    call.capacity = codec->codec_data.size;
    if (audio_call(APKRT_AUDIO_CODEC_ENCODER_CREATE, reinterpret_cast<uintptr_t>(&call)) != 0) return false;
    if (call.produced == 0 || call.produced > codec->codec_data.size) {
        audio_call(APKRT_AUDIO_CODEC_DESTROY, call.id);
        return false;
    }
    codec->codec_data.size = static_cast<size_t>(call.produced);
    codec->decoder = call.id;
    return true;
}

/// configure for the AAC encoder, with the codec's lock held: the host's encoder made, as C2SoftAacEnc's params
/// take the format.
media_status_t configure_encoder(AMediaCodec *codec, AMediaFormat *asked) {
    const char *mime = nullptr;
    int32_t rate = 0, channels = 0;
    // CCodec refuses an audio format without its rate or channels.
    if (!AMediaFormat_getString(asked, AMEDIAFORMAT_KEY_MIME, &mime) || audio_type(mime) != codec->type ||
        !AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate) ||
        !AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &channels)) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    // A rate it does not take is none: configure answers OK and the encoder keeps its default, 44100 Hz, as CCodec logs
    // a refused parameter and goes on [verified: media-codec-encoder-test]. Its channels are 1 to 6, ours 1 and 2 (a
    // named limit).
    if (!encoder_rate(rate)) {
        __android_log_print(ANDROID_LOG_WARN, "AMediaCodec", "no AAC encoder at %d Hz: 44100 Hz", rate);
        rate = 44100;
    }
    if (channels < 1 || channels > 2) return AMEDIA_ERROR_UNSUPPORTED;
    // Its bit rate is not strict: kept to 8000 to 960000, 64000 without one.
    int32_t bitrate = 0;
    if (!AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_BIT_RATE, &bitrate)) bitrate = 64000;
    bitrate = bitrate < 8000 ? 8000 : bitrate > 960000 ? 960000 : bitrate;
    // AAC-LC only (a named limit): HE, HE v2, LD and ELD, which C2SoftAacEnc encodes, are encoded as LC here.
    int32_t profile = kAacLc;
    if ((AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_AAC_PROFILE, &profile) && profile != kAacLc) ||
        (AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_PROFILE, &profile) && profile != kAacLc)) {
        __android_log_print(ANDROID_LOG_WARN, "AMediaCodec", "AAC profile %d is encoded as AAC-LC", profile);
    }
    int32_t max_input = 0;
    size_t capacity = AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, &max_input) && max_input > 8192
                              ? static_cast<size_t>(max_input)
                              : 8192;
    if (capacity > APKRT_AUDIO_CODEC_MAX_UNIT) capacity = APKRT_AUDIO_CODEC_MAX_UNIT;
    for (auto &input : codec->inputs) {
        if (!resize(&input, capacity)) return AMEDIA_ERROR_UNKNOWN;
    }
    if (codec->input_format == nullptr) codec->input_format = AMediaFormat_new();
    if (codec->input_format == nullptr) return AMEDIA_ERROR_UNKNOWN;
    AMediaFormat_copy(codec->input_format, asked);
    AMediaFormat_setInt32(codec->input_format, AMEDIAFORMAT_KEY_SAMPLE_RATE, rate);
    codec->configured = AudioShape{rate, channels, channel_mask(static_cast<uint32_t>(channels))};
    codec->channels = static_cast<uint32_t>(channels);
    codec->bitrate = static_cast<uint32_t>(bitrate);
    if (!make_encoder(codec)) return AMEDIA_ERROR_UNKNOWN;
    AMediaFormat_delete(codec->output_format);
    codec->output_format = encoder_format(codec, false);
    codec->told_decoded = false;
    codec->state = AMediaCodec::kConfigured;
    return AMEDIA_OK;
}

/// A number of a format, an integer or a float, as CCodec finds it; false without one.
bool get_number(AMediaFormat *format, const char *key, double *number) {
    int32_t integer = 0;
    float real = 0;
    if (AMediaFormat_getInt32(format, key, &integer)) *number = integer;
    else if (AMediaFormat_getFloat(format, key, &real)) *number = static_cast<double>(real);
    else return false;
    return true;
}

/// The colors of an input surface whose format names none, by the picture's size, as ColorUtils'
/// setDefaultCodecColorAspectsIfNeeded gives them: BT.2020 (KEY_COLOR_STANDARD 6) for 4K, BT.601 for PAL's (2) and
/// NTSC's (4) sizes and less, else BT.709 (1); limited range (2) and an SDR transfer (3) [verified:
/// media-codec-input-surface-test].
void default_colors(apkrt_video_encoder &stream) {
    const uint32_t width = stream.width, height = stream.height;
    if (stream.color_standard == 0) {
        if (width >= 3840 || height >= 3840 || uint64_t{width} * height >= 3840 * 1634) {
            stream.color_standard = 6;
        } else if ((width <= 720 && height > 480 && height <= 576) || (height <= 720 && width > 480 && width <= 576)) {
            stream.color_standard = 2;
        } else if ((width <= 720 && height <= 480) || (height <= 720 && width <= 480)) {
            stream.color_standard = 4;
        } else {
            stream.color_standard = 1;
        }
    }
    if (stream.color_range == 0) stream.color_range = 2;
    if (stream.color_transfer == 0) stream.color_transfer = 3;
}

/// The stream's colors in a format, where it has any.
void set_colors(AMediaFormat *format, const apkrt_video_encoder &stream) {
    if (stream.color_standard != 0) {
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_STANDARD, stream.color_standard);
    }
    if (stream.color_range != 0) AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_RANGE, stream.color_range);
    if (stream.color_transfer != 0) {
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_TRANSFER, stream.color_transfer);
    }
}

/// configure for the video encoder, with the codec's lock held: the host's encoder made.
media_status_t configure_pictures(AMediaCodec *codec, AMediaFormat *asked) {
    const char *mime = nullptr;
    int32_t width = 0, height = 0, value = 0;
    if (!AMediaFormat_getString(asked, AMEDIAFORMAT_KEY_MIME, &mime) || strcasecmp(mime, kAvcType) != 0 ||
        !AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_WIDTH, &width) ||
        !AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_HEIGHT, &height)) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    // BITRATE_MODE_CQ 0, VBR 1, CBR 2 and CBR_FD 3 (EncoderCapabilities).
    int32_t mode = 1;
    AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_BITRATE_MODE, &mode);
    double bitrate = 0, interval = 0, rate = 0;
    const bool has_bitrate = get_number(asked, AMEDIAFORMAT_KEY_BIT_RATE, &bitrate);
    // What CCodec refuses a video encoder's format without.
    if (!(mode == 0 ? AMediaFormat_getInt32(asked, "quality", &value) : has_bitrate) ||
        !get_number(asked, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, &interval) ||
        !get_number(asked, AMEDIAFORMAT_KEY_FRAME_RATE, &rate)) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    constexpr int32_t most = 4096;  // the runtime's APKRT_VIDEO_ENCODER_MAX_DIMENSION
    if (width < 2 || height < 2 || width > most || height > most || width % 2 != 0 || height % 2 != 0) {
        return AMEDIA_ERROR_UNSUPPORTED;
    }
    // COLOR_FormatYUV420Flexible, SemiPlanar and PackedSemiPlanar are NV12 here, Planar and PackedPlanar I420.
    int32_t color = kColorFormatYuv420Flexible;
    AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_COLOR_FORMAT, &color);
    const bool planar = color == 19 || color == 20;
    if (!planar && color != kColorFormatYuv420Flexible && color != kColorFormatYuv420SemiPlanar && color != 39 &&
        color != kColorFormatSurface) {
        return AMEDIA_ERROR_UNSUPPORTED;
    }
    if (!(rate > 0)) rate = 30;
    if (rate > 1000) rate = 1000;
    if (mode == 0) bitrate = 0.1 * width * height * rate;  // no constant quality here: a bit rate of the size
    if (!(bitrate > 4096)) bitrate = 4096;                 // C2SoftAvcEnc's least
    if (bitrate > 240000000) bitrate = 240000000;          // level 5.2's most
    apkrt_video_encoder &stream = codec->stream;
    stream = apkrt_video_encoder{};
    stream.type = APKRT_VIDEO_ENCODER_AVC;
    stream.width = static_cast<uint32_t>(width), stream.height = static_cast<uint32_t>(height);
    stream.stride = stream.width, stream.slice_height = stream.height;
    stream.bitrate = static_cast<uint32_t>(bitrate);
    stream.frame_rate = rate < 0.001 ? 1 : static_cast<uint32_t>(rate * 1000 + 0.5);
    stream.key_interval_ms = interval < 0         ? -1
                             : interval > 2000000 ? 2000000000
                                                  : static_cast<int32_t>(interval * 1000);
    stream.mode = mode == 2 || mode == 3 ? APKRT_VIDEO_ENCODER_MODE_CBR : APKRT_VIDEO_ENCODER_MODE_VBR;
    // CodecProfileLevel's AVCProfileMain 2, High 8 and ConstrainedHigh 0x80000; Constrained Baseline for any other.
    int32_t profile = 0;
    AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_PROFILE, &profile);
    stream.profile = profile == 2                          ? APKRT_VIDEO_ENCODER_PROFILE_MAIN
                     : profile == 8 || profile == 0x80000 ? APKRT_VIDEO_ENCODER_PROFILE_HIGH
                                                           : APKRT_VIDEO_ENCODER_PROFILE_BASELINE;
    if (AMediaFormat_getInt32(asked, "prepend-sps-pps-to-idr-frames", &value) && value != 0) {
        stream.flags |= APKRT_VIDEO_ENCODER_PREPEND_CONFIG;
    }
    if (AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_PRIORITY, &value) && value == 0) stream.real_time = 1;
    const struct {
        const char *key;
        uint8_t *to;
    } colors[] = {{AMEDIAFORMAT_KEY_COLOR_STANDARD, &stream.color_standard},
                  {AMEDIAFORMAT_KEY_COLOR_RANGE, &stream.color_range},
                  {AMEDIAFORMAT_KEY_COLOR_TRANSFER, &stream.color_transfer}};
    for (const auto &each : colors) {
        if (AMediaFormat_getInt32(asked, each.key, &value) && value > 0 && value < 256) {
            *each.to = static_cast<uint8_t>(value);
        }
    }
    if (color == kColorFormatSurface) default_colors(stream);
    codec->width = width, codec->height = height, codec->planar = planar, codec->key_asked = false;
    int32_t max_input = 0;
    size_t capacity = picture_bytes(codec);
    if (AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, &max_input) && max_input > 0 &&
        static_cast<size_t>(max_input) > capacity) {
        capacity = max_input < (32 << 20) ? static_cast<size_t>(max_input) : size_t{32} << 20;
    }
    for (auto &input : codec->inputs) {
        if (!resize(&input, capacity)) return AMEDIA_ERROR_UNKNOWN;
    }
    if (codec->input_format == nullptr) codec->input_format = AMediaFormat_new();
    if (codec->input_format == nullptr) return AMEDIA_ERROR_UNKNOWN;
    AMediaFormat_copy(codec->input_format, asked);
    AMediaFormat_setInt32(codec->input_format, AMEDIAFORMAT_KEY_COLOR_FORMAT, color);
    set_colors(codec->input_format, stream);
    if (color != kColorFormatSurface) {
        AMediaFormat_setInt32(codec->input_format, AMEDIAFORMAT_KEY_STRIDE, width);
        AMediaFormat_setInt32(codec->input_format, AMEDIAFORMAT_KEY_SLICE_HEIGHT, height);
    }
    apkrt_video_encoder call = stream;
    if (encoder_call(APKRT_VIDEO_ENCODER_CREATE, reinterpret_cast<uintptr_t>(&call)) != 0) return AMEDIA_ERROR_UNKNOWN;
    codec->decoder = call.id;
    AMediaFormat_delete(codec->output_format);
    codec->output_format = picture_format(codec, nullptr, 0);
    codec->state = AMediaCodec::kConfigured;
    return AMEDIA_OK;
}

/// start for the AAC encoder, with the codec's lock held: nothing taken and nothing to give, csd-0 due with the first
/// input, and the times anew, as C2SoftAacEnc's onStop resets them.
media_status_t start_encoder(AMediaCodec *codec) {
    codec->partial_size = 0;
    codec->records_at = codec->records_used = codec->records_last = 0;
    codec->span_count = 0;
    codec->fed = codec->units_made = 0;
    codec->csd_due = codec->format_due = true;
    codec->has_next = codec->has_last_end = false;
    return AMEDIA_OK;
}

/// flush for the AAC encoder, with the codec's lock held: the host's encoder made anew and all else as at the start,
/// as C2SoftAacEnc's onFlush_sm sets FDK's AACENC_INIT_ALL and resets its times. csd-0 that was given or dropped does
/// not come again, as CCodec passes on a changed one alone; its format does, where the app does not have it yet.
media_status_t flush_encoder(AMediaCodec *codec) {
    const bool csd_due = codec->csd_due;
    if (codec->decoder != 0) audio_call(APKRT_AUDIO_CODEC_DESTROY, codec->decoder);
    codec->decoder = 0;
    drop_buffers(codec);
    start_encoder(codec);
    codec->csd_due = csd_due;
    codec->format_due = !codec->told_decoded;
    return make_encoder(codec) ? AMEDIA_OK : AMEDIA_ERROR_UNKNOWN;
}

/// configure for an audio codec, with the codec's lock held.
media_status_t configure_audio(AMediaCodec *codec, AMediaFormat *asked) {
    const char *mime = nullptr;
    if (!AMediaFormat_getString(asked, AMEDIAFORMAT_KEY_MIME, &mime) || audio_type(mime) != codec->type) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    codec->codec_data.size = 0;
    void *data = nullptr;
    size_t size = 0;
    // AAC's AudioSpecificConfig goes to the host whole; FLAC's metadata may hold pictures, of which only STREAMINFO
    // goes.
    const size_t most =
            codec->type == APKRT_AUDIO_CODEC_AAC ? APKRT_AUDIO_CODEC_MAX_CONFIG : APKRT_AUDIO_CODEC_MAX_UNIT;
    if (AMediaFormat_getBuffer(asked, AMEDIAFORMAT_KEY_CSD_0, &data, &size) && size > 0) {
        if (size > most || !resize(&codec->codec_data, size)) return AMEDIA_ERROR_INVALID_PARAMETER;
        memcpy(codec->codec_data.data, data, size);
    }
    // Opus's csd-1 and csd-2 go to the decoder after csd-0 as MediaCodec queues them: each while the one before is
    // there.
    for (int n = 0; n < 2; n++) {
        Bytes &later = codec->later_csd[n];
        later.size = 0;
        const bool before = n == 0 ? codec->codec_data.size > 0 : codec->later_csd[0].size > 0;
        if ((codec->type != APKRT_AUDIO_CODEC_OPUS && (codec->type != kVorbisCodec || n != 0)) || !before ||
            !AMediaFormat_getBuffer(asked, n == 0 ? AMEDIAFORMAT_KEY_CSD_1 : AMEDIAFORMAT_KEY_CSD_2, &data, &size) ||
            size == 0) {
            continue;
        }
        if (size > most || !resize(&later, size)) return AMEDIA_ERROR_INVALID_PARAMETER;
        memcpy(later.data, data, size);
    }
    // The decoders' input buffers: C2SoftAacDec's and C2SoftMp3Dec's 8192 bytes, C2SoftFlacDec's 32768,
    // C2SoftRawDec's 65536 and C2SoftOpusDec's 5760, or the format's max-input-size where larger.
    const size_t least = codec->type == APKRT_AUDIO_CODEC_FLAC   ? 32768
                         : codec->type == kRawCodec              ? 65536
                         : codec->type == APKRT_AUDIO_CODEC_OPUS ? 5760  // C2SoftOpusDec's 960 x 6
                                                                 : 8192;
    int32_t max_input = 0;
    size_t capacity = AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, &max_input) &&
                                      static_cast<size_t>(max_input) > least
                              ? static_cast<size_t>(max_input)
                              : least;
    if (capacity > APKRT_AUDIO_CODEC_MAX_UNIT) capacity = APKRT_AUDIO_CODEC_MAX_UNIT;
    for (auto &input : codec->inputs) {
        if (!resize(&input, capacity)) return AMEDIA_ERROR_UNKNOWN;
    }
    if (codec->input_format == nullptr) codec->input_format = AMediaFormat_new();
    if (codec->input_format == nullptr) return AMEDIA_ERROR_UNKNOWN;
    AMediaFormat_copy(codec->input_format, asked);
    // CCodec refuses an audio format without its rate or channels [verified: media-codec-decoders-test]; neither
    // can be 0 or less for the decoders' ranges either.
    int32_t rate = 0, channels = 0;
    if (!AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate) ||
        !AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &channels) || rate <= 0 || channels <= 0) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    if (!AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_ENCODER_DELAY, &codec->delay) || codec->delay < 0) {
        codec->delay = -1;
    }
    if (!AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_ENCODER_PADDING, &codec->padding) || codec->padding < 0) {
        codec->padding = -1;
    }
    // The PCM encodings FLAC's and raw's decoders take; another one is 16-bit here (unverified on Android).
    int32_t encoding = kPcm16;
    if (!AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_PCM_ENCODING, &encoding)) encoding = kPcm16;
    const bool flac_takes = encoding == kPcm16 || encoding == kPcmFloat;
    const bool raw_takes = flac_takes || encoding == kPcm8 || encoding == kPcm24Packed || encoding == kPcm32;
    codec->encoding = (codec->type == APKRT_AUDIO_CODEC_FLAC && flac_takes) || (codec->type == kRawCodec && raw_takes)
                              ? encoding
                              : kPcm16;
    codec->configured = AudioShape{rate, channels, 0};
    // Configure's channel mask, which CCodec carries into the output format of a decoder without its own.
    if (!AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_CHANNEL_MASK, &codec->configured_mask)) {
        codec->configured_mask = -1;
    }
    AMediaFormat_delete(codec->output_format);
    codec->output_format = audio_format(codec, codec->configured);
    codec->told_decoded = false;
    codec->state = AMediaCodec::kConfigured;
    return AMEDIA_OK;
}

/// start for an audio codec, with the codec's lock held: the host's codec now where csd-0 configures it, else at
/// the unit that does.
media_status_t start_audio(AMediaCodec *codec) {
    const bool configures = codec->type == APKRT_AUDIO_CODEC_AAC || codec->type == APKRT_AUDIO_CODEC_FLAC;
    if (configures && codec->codec_data.data != nullptr && codec->codec_data.size > 0 &&
        !make_audio(codec, codec->codec_data.data, codec->codec_data.size)) {
        return AMEDIA_ERROR_UNKNOWN;
    }
    if (codec->type == kRawCodec) {
        codec->channels = static_cast<uint32_t>(codec->configured.channels);
        codec->decoded = codec->configured;
    }
    if (codec->type == kVorbisCodec) {
        apk_vorbis_close(codec->vorbis);
        codec->vorbis = nullptr;
        codec->vorbis_configs = 0;
        codec->vorbis_left = -1;
        codec->announce = false;
        const Bytes *configs[] = {&codec->codec_data, &codec->later_csd[0]};
        for (const Bytes *config : configs) {
            if (config->data == nullptr || config->size == 0) break;
            if (!vorbis_config(codec, config->data, config->size)) {
                codec->error = AMEDIA_ERROR_UNKNOWN;
                break;
            }
        }
    }
    if (codec->type == APKRT_AUDIO_CODEC_OPUS) {
        codec->opus_configs = 0;
        codec->opus_delay = codec->opus_pre_roll = codec->opus_discard = 0;
        codec->opus_gain = 0;
        codec->announce = false;
        // The format's csd buffers are the decoder's first units; one it refuses is an error of the started codec,
        // as Android's decoder fails on its first work.
        const Bytes *configs[] = {&codec->codec_data, &codec->later_csd[0], &codec->later_csd[1]};
        for (const Bytes *config : configs) {
            if (config->data == nullptr || config->size == 0) break;
            if (!opus_config(codec, config->data, config->size)) {
                codec->error = AMEDIA_ERROR_UNKNOWN;
                break;
            }
        }
    }
    codec->skip = codec->delay > 0 ? static_cast<uint32_t>(codec->delay) : 0;
    codec->cut = codec->padding > 0 ? static_cast<uint32_t>(codec->padding) : 0;
    codec->cut_rate = codec->configured.rate;
    codec->cut_channels = codec->configured.channels;
    codec->held.size = 0;
    codec->attached = AudioShape{-1, -1, -1};  // the first frames come with the decoder's format
    codec->first = true;
    codec->gapless = false;
    codec->stuck = false;
    codec->processed = 0;
    return AMEDIA_OK;
}

/// flush for an audio codec, with the codec's lock held. Configure's format comes again on an empty buffer while the
/// app has not been given a decoded one, as Android's resume reports it, and the decoded one with the next frames.
media_status_t flush_audio(AMediaCodec *codec) {
    if (codec->decoder != 0 && audio_call(APKRT_AUDIO_CODEC_FLUSH, codec->decoder) != 0) return AMEDIA_ERROR_UNKNOWN;
    drop_buffers(codec);
    codec->skip = codec->delay > 0 ? static_cast<uint32_t>(codec->delay) : 0;
    codec->held.size = 0;
    codec->first = true;
    codec->stuck = false;
    codec->processed = 0;
    // C2SoftOpusDec's onFlush_sm: the seek pre-roll's frames are discarded after a flush.
    if (codec->type == APKRT_AUDIO_CODEC_OPUS && codec->decoder != 0) codec->opus_discard = codec->opus_pre_roll;
    // C2SoftVorbisDec's onFlush: the decoder restarts, and no page's frames are left.
    if (codec->vorbis != nullptr) apk_vorbis_reset(codec->vorbis);
    codec->vorbis_left = -1;
    if (!codec->told_decoded) {
        Output &output = codec->outputs[0];
        output.format = audio_format(codec, codec->configured);
        output.decoded = false;
        output.format_only = true;
        output.bytes.size = 0;
        output.info = AMediaCodecBufferInfo{0, 0, 0, 0};
        make_ready(codec, 0);
        codec->attached = codec->configured;
    }
    return AMEDIA_OK;
}

/// The end of start: the codec started, and in asynchronous mode its thread, with the codec's lock held.
media_status_t start_running(AMediaCodec *codec) {
    codec->state = AMediaCodec::kStarted;
    if (codec->asynchronous) {
        codec->stopping = false;
        codec->generation++;
        codec->thread_running = pthread_create(&codec->thread, nullptr, run_callbacks, codec) == 0;
        codec->thread_joinable = codec->thread_running;
    }
    return AMEDIA_OK;
}

AMediaCodec *make_codec(const minato_media_codec_info *info) {
    if (info == nullptr) return nullptr;
    auto *codec = static_cast<AMediaCodec *>(calloc(1, sizeof(AMediaCodec)));
    if (codec == nullptr) return nullptr;
    pthread_mutex_init(&codec->mutex, nullptr);
    codec->info = info;
    codec->audio = audio_type(info->type) != 0;
    codec->type = codec->audio ? audio_type(info->type) : decoder_type(info->type);
    codec->encoder = info->encoder != 0;
    codec->state = AMediaCodec::kMade;
    codec->error = AMEDIA_OK;
    return codec;
}

}  // namespace

extern "C" {

size_t minato_media_codec_count(void) {
    size_t count = 0;
    for (const auto &info : kCodecs) count += is_here(info) ? 1 : 0;
    return count;
}

const minato_media_codec_info *minato_media_codec_at(size_t index) {
    for (const auto &info : kCodecs) {
        if (is_here(info) && index-- == 0) return &info;
    }
    return nullptr;
}

AMediaCodec *AMediaCodec_createCodecByName(const char *name) {
    if (name == nullptr) return nullptr;
    for (const auto &info : kCodecs) {
        if (strcmp(info.name, name) == 0) return is_here(info) ? make_codec(&info) : nullptr;
    }
    return nullptr;
}

AMediaCodec *AMediaCodec_createDecoderByType(const char *mime_type) {
    if (mime_type == nullptr) return nullptr;
    for (const auto &info : kCodecs) {
        if (!info.encoder && strcasecmp(info.type, mime_type) == 0) return is_here(info) ? make_codec(&info) : nullptr;
    }
    return nullptr;
}

AMediaCodec *AMediaCodec_createEncoderByType(const char *mime_type) {
    if (mime_type == nullptr) return nullptr;
    for (const auto &info : kCodecs) {
        if (info.encoder && strcasecmp(info.type, mime_type) == 0) return make_codec(&info);
    }
    return nullptr;
}

media_status_t AMediaCodec_delete(AMediaCodec *codec) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_OBJECT;
    pthread_mutex_lock(&codec->mutex);
    settled(codec);
    const bool called_back = from_callback(codec);
    codec->state = AMediaCodec::kReleased;
    codec->waits_ended++;
    stop_thread(codec);
    join_thread(codec);
    stop_feeding(codec);
    if (called_back) {  // its thread needs the codec until the callback has returned
        codec->deleted = true;
        pthread_mutex_unlock(&codec->mutex);
        return AMEDIA_OK;
    }
    destroy(codec);
    return AMEDIA_OK;
}

media_status_t AMediaCodec_getName(AMediaCodec *codec, char **out_name) {
    if (codec == nullptr || out_name == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    *out_name = strdup(codec->info->name);
    return *out_name != nullptr ? AMEDIA_OK : AMEDIA_ERROR_UNKNOWN;
}

void AMediaCodec_releaseName(AMediaCodec *, char *name) {
    free(name);
}

media_status_t AMediaCodec_configure(AMediaCodec *codec, const AMediaFormat *format, ANativeWindow *surface,
                                     AMediaCrypto *crypto, uint32_t flags) {
    if (codec == nullptr || format == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (!settled(codec) || codec->state != AMediaCodec::kMade) return AMEDIA_ERROR_INVALID_OPERATION;
    uint64_t host = 0;
    const bool encode = (flags & AMEDIACODEC_CONFIGURE_FLAG_ENCODE) != 0;
    if (encode != codec->encoder) return AMEDIA_ERROR_UNKNOWN;  // CCodec's; an encoder with the flag, a decoder without
    if ((surface != nullptr && (codec->encoder || !is_surface(surface, &host))) || crypto != nullptr) {
        return AMEDIA_ERROR_UNSUPPORTED;  // no crypto
    }
    auto *asked = const_cast<AMediaFormat *>(format);
    const char *mime = nullptr;
    int32_t width = 0, height = 0, max_input = 0;
    if (codec->encoder) return codec->audio ? configure_encoder(codec, asked) : configure_pictures(codec, asked);
    if (codec->audio) return configure_audio(codec, asked);
    if (!AMediaFormat_getString(asked, AMEDIAFORMAT_KEY_MIME, &mime) || decoder_type(mime) != codec->type ||
        !AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_WIDTH, &width) ||
        !AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_HEIGHT, &height) || width <= 0 || height <= 0 ||
        width > 8192 || height > 8192) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    codec->codec_data.size = 0;
    const char *const keys[] = {AMEDIAFORMAT_KEY_CSD_0, AMEDIAFORMAT_KEY_CSD_1, AMEDIAFORMAT_KEY_CSD_2};
    for (const char *key : keys) {
        void *data = nullptr;
        size_t size = 0;
        if (!AMediaFormat_getBuffer(asked, key, &data, &size) || size == 0) continue;
        const size_t used = codec->codec_data.data != nullptr ? codec->codec_data.size : 0;
        if (used + size > (64u << 10) || !resize(&codec->codec_data, used + size)) {
            return AMEDIA_ERROR_INVALID_PARAMETER;
        }
        memcpy(codec->codec_data.data + used, data, size);
    }
    // The largest frame the stream may change to, where the format names one.
    int32_t max_width = 0, max_height = 0;
    if (!AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_MAX_WIDTH, &max_width) || max_width < width) max_width = width;
    if (!AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_MAX_HEIGHT, &max_height) || max_height < height) {
        max_height = height;
    }
    const size_t frame = static_cast<size_t>(max_width) * static_cast<size_t>(max_height) * 3 / 2;
    size_t capacity = AMediaFormat_getInt32(asked, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, &max_input) && max_input > 0
                          ? static_cast<size_t>(max_input)
                          : (frame > (1u << 20) ? frame : (1u << 20));
    if (capacity > (16u << 20)) capacity = 16u << 20;
    for (auto &input : codec->inputs) {
        if (!resize(&input, capacity)) return AMEDIA_ERROR_UNKNOWN;
    }
    if (codec->input_format == nullptr) codec->input_format = AMediaFormat_new();
    if (codec->input_format == nullptr) return AMEDIA_ERROR_UNKNOWN;
    AMediaFormat_copy(codec->input_format, asked);
    codec->width = width, codec->height = height;
    end_window(codec);
    if (surface != nullptr) {
        if (window_functions()->claim(surface) != 0) return AMEDIA_ERROR_UNKNOWN;  // another producer's
        ANativeWindow_acquire(surface);
        codec->window = surface;
        codec->host_window = host;
    }
    codec->state = AMediaCodec::kConfigured;
    return AMEDIA_OK;
}

media_status_t AMediaCodec_setAsyncNotifyCallback(AMediaCodec *codec, AMediaCodecOnAsyncNotifyCallback callback,
                                                  void *userdata) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (!settled(codec) || (codec->state != AMediaCodec::kMade && codec->state != AMediaCodec::kConfigured)) {
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    codec->callbacks = callback;
    codec->userdata = userdata;
    codec->asynchronous = callback.onAsyncInputAvailable != nullptr || callback.onAsyncOutputAvailable != nullptr;
    return AMEDIA_OK;
}

media_status_t AMediaCodec_start(AMediaCodec *codec) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (!settled(codec)) return AMEDIA_ERROR_INVALID_OPERATION;
    if (codec->state == AMediaCodec::kFlushed) {  // its thread goes on
        codec->state = AMediaCodec::kStarted;
        return AMEDIA_OK;
    }
    if (codec->state != AMediaCodec::kConfigured) return AMEDIA_ERROR_INVALID_OPERATION;  // a running thread stays
    join_thread(codec);  // one stopped from its own callback
    if (codec->state != AMediaCodec::kConfigured) return AMEDIA_ERROR_INVALID_OPERATION;  // the join lets the lock go
    if (codec->audio) {
        const media_status_t started = codec->encoder ? start_encoder(codec) : start_audio(codec);
        if (started != AMEDIA_OK) return started;
        return start_running(codec);
    }
    if (codec->encoder) {  // the host's encoder is configure's
        int32_t color = 0;
        AMediaFormat_getInt32(codec->input_format, AMEDIAFORMAT_KEY_COLOR_FORMAT, &color);
        if (codec->input.surface == nullptr && color == kColorFormatSurface) return AMEDIA_ERROR_UNKNOWN;  // CCodec's
        if (codec->input.surface != nullptr) {
            codec->input.feeding = true;
            if (pthread_create(&codec->input.feeder, nullptr, feed, codec) != 0) {
                codec->input.feeding = false;
                return AMEDIA_ERROR_UNKNOWN;
            }
        }
        return start_running(codec);
    }
    apkrt_video_decoder call{};
    call.type = codec->type;
    call.width = static_cast<uint32_t>(codec->width);
    call.height = static_cast<uint32_t>(codec->height);
    call.data = reinterpret_cast<uintptr_t>(codec->codec_data.data);
    call.size = codec->codec_data.data != nullptr ? codec->codec_data.size : 0;
    call.flags = codec->window != nullptr ? APKRT_VIDEO_DECODER_SURFACE : 0;
    if (video_call(APKRT_VIDEO_DECODER_CREATE, reinterpret_cast<uintptr_t>(&call)) != 0) return AMEDIA_ERROR_UNKNOWN;
    codec->decoder = call.id;
    codec->frame_width = codec->frame_height = codec->frame_stride = codec->frame_slice = 0;
    return start_running(codec);
}

media_status_t AMediaCodec_stop(AMediaCodec *codec) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (!settled(codec)) return AMEDIA_OK;  // the stop at work does it
    if (codec->state == AMediaCodec::kReleased) return AMEDIA_ERROR_INVALID_OPERATION;
    // A codec in Android's error state refuses stop and flush (IllegalStateException), release still ends it
    // [verified: media-codec-opus-test].
    if (codec->state == AMediaCodec::kStarted && (codec->failed || codec->error != AMEDIA_OK)) {
        codec->failed = true;
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    make_anew(codec);
    return AMEDIA_OK;
}

media_status_t AMediaCodec_flush(AMediaCodec *codec) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if ((codec->state != AMediaCodec::kStarted && codec->state != AMediaCodec::kFlushed) || codec->failed ||
        codec->error != AMEDIA_OK) {
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    codec->waits_ended++;
    if (codec->asynchronous) codec->state = AMediaCodec::kFlushed;
    if (codec->encoder && !codec->audio) {
        if (encoder_call(APKRT_VIDEO_ENCODER_FLUSH, codec->decoder) != 0) return AMEDIA_ERROR_UNKNOWN;
        drop_buffers(codec);
        return AMEDIA_OK;
    }
    if (codec->encoder) return flush_encoder(codec);
    if (codec->audio) return flush_audio(codec);
    if (video_call(APKRT_VIDEO_DECODER_FLUSH, codec->decoder) != 0) return AMEDIA_ERROR_UNKNOWN;
    drop_buffers(codec);
    return AMEDIA_OK;
}

ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec *codec, int64_t timeout_us) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (codec->state != AMediaCodec::kStarted || codec->asynchronous || codec->input.surface != nullptr) {
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    int index = -1;
    const ssize_t waited = wait_for(codec, timeout_us, [&] { return (index = free_input(codec)) >= 0; });
    if (waited != AMEDIA_OK) return waited;
    codec->input_dequeued[index] = true;
    return index;
}

uint8_t *AMediaCodec_getInputBuffer(AMediaCodec *codec, size_t index, size_t *out_size) {
    if (codec == nullptr || index >= kInputs) return nullptr;
    Lock hold(&codec->mutex);
    if (codec->state != AMediaCodec::kStarted || !codec->input_dequeued[index]) return nullptr;
    if (out_size != nullptr) *out_size = codec->inputs[index].size;
    return codec->inputs[index].data;
}

media_status_t AMediaCodec_queueInputBuffer(AMediaCodec *codec, size_t index, off_t offset, size_t size,
                                            uint64_t time, uint32_t flags) {
    if (codec == nullptr || index >= kInputs) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (codec->state != AMediaCodec::kStarted || !codec->input_dequeued[index]) return AMEDIA_ERROR_INVALID_OPERATION;
    const Bytes &input = codec->inputs[index];
    if (offset < 0 || static_cast<size_t>(offset) > input.size || size > input.size - static_cast<size_t>(offset)) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    if (codec->input_ended) {
        codec->input_dequeued[index] = false;  // after the end of the stream: ignored, as CCodec's buffer channel does
        return AMEDIA_OK;
    }
    if (codec->waiting_count >= kInputs) return AMEDIA_ERROR_INVALID_OPERATION;  // free_input keeps this from coming
    Unit &unit = codec->waiting[(codec->waiting_head + codec->waiting_count) % kInputs];
    const bool picture = codec->encoder && !codec->audio && size > 0;
    if (picture ? !take_picture(codec, input, unit) : !resize(&unit.bytes, size)) return AMEDIA_ERROR_UNKNOWN;
    if (size > 0 && !picture) memcpy(unit.bytes.data, input.data + offset, size);
    unit.time_us = static_cast<int64_t>(time);
    unit.flags = (flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0 ? APKRT_VIDEO_DECODER_END_OF_STREAM : 0;
    if (codec->audio && (flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0) unit.flags |= kUnitConfig;
    if (picture && codec->key_asked) {
        unit.flags |= kUnitKey;
        codec->key_asked = false;
    }
    // An audio codec and an encoder take no input after the end of the stream until a flush, as CCodec's buffer
    // channel.
    codec->input_ended = (codec->audio || codec->encoder) && (flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    codec->waiting_count++;
    codec->input_dequeued[index] = false;
    pump(codec);
    return AMEDIA_OK;
}

ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec *codec, AMediaCodecBufferInfo *info, int64_t timeout_us) {
    if (codec == nullptr || info == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (codec->state != AMediaCodec::kStarted || codec->asynchronous) return AMEDIA_ERROR_INVALID_OPERATION;
    const ssize_t waited = wait_for(codec, timeout_us, [&] { return codec->ready_count > 0; });
    if (waited != AMEDIA_OK) return waited;
    if (take_format(codec)) return AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED;
    const int index = take_ready(codec);
    *info = codec->outputs[index].info;
    return index;
}

uint8_t *AMediaCodec_getOutputBuffer(AMediaCodec *codec, size_t index, size_t *out_size) {
    if (codec == nullptr || index >= kOutputs) return nullptr;
    Lock hold(&codec->mutex);
    Output &output = codec->outputs[index];
    if (codec->state != AMediaCodec::kStarted || output.state != Output::kHeld || codec->window != nullptr) {
        return nullptr;  // a surface decoder's buffers have no bytes
    }
    // One that never had a byte yet, as the stream's end may be: a buffer of none, as Android's, not null.
    if (output.bytes.data == nullptr && !resize(&output.bytes, 0)) return nullptr;
    if (out_size != nullptr) *out_size = output.bytes.size;
    return output.bytes.data;
}

media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec *codec, size_t index, bool render) {
    return release_output(codec, index, render, -1);
}

media_status_t AMediaCodec_releaseOutputBufferAtTime(AMediaCodec *codec, size_t index, int64_t timestamp_ns) {
    return release_output(codec, index, true, timestamp_ns >= 0 ? timestamp_ns : 0);
}

AMediaFormat *AMediaCodec_getOutputFormat(AMediaCodec *codec) {
    if (codec == nullptr) return nullptr;
    Lock hold(&codec->mutex);
    AMediaFormat *copy = AMediaFormat_new();
    if (copy != nullptr && has_formats(codec) && codec->output_format != nullptr) {
        AMediaFormat_copy(copy, codec->output_format);
    }
    return copy;
}

AMediaFormat *AMediaCodec_getInputFormat(AMediaCodec *codec) {
    if (codec == nullptr) return nullptr;
    Lock hold(&codec->mutex);
    AMediaFormat *copy = AMediaFormat_new();
    if (copy != nullptr && has_formats(codec) && codec->input_format != nullptr) {
        AMediaFormat_copy(copy, codec->input_format);
    }
    return copy;
}

AMediaFormat *AMediaCodec_getBufferFormat(AMediaCodec *codec, size_t index) {
    if (codec == nullptr || index >= kOutputs) return nullptr;
    Lock hold(&codec->mutex);
    const Output &output = codec->outputs[index];
    if (codec->state != AMediaCodec::kStarted || output.state != Output::kHeld) return nullptr;  // not the app's
    AMediaFormat *copy = AMediaFormat_new();
    AMediaFormat *format = output.own != nullptr ? output.own : codec->output_format;
    if (copy != nullptr && format != nullptr) AMediaFormat_copy(copy, format);
    return copy;
}

media_status_t AMediaCodec_createInputSurface(AMediaCodec *codec, ANativeWindow **surface) {
    if (codec == nullptr || surface == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    *surface = nullptr;
    Lock hold(&codec->mutex);
    if (codec->state != AMediaCodec::kConfigured || !codec->encoder || codec->audio) {
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    InputSurface *made = make_surface(surface);
    if (made == nullptr) return AMEDIA_ERROR_UNKNOWN;
    take_surface(codec, made);
    return AMEDIA_OK;
}

media_status_t AMediaCodec_createPersistentInputSurface(ANativeWindow **surface) {
    if (surface == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    *surface = nullptr;
    sweep_surfaces();
    InputSurface *made = make_surface(surface);
    if (made == nullptr) return AMEDIA_ERROR_UNKNOWN;
    Lock hold(&persistent_lock);
    made->persistent = true;
    made->window = *surface;
    made->next = persistent_surfaces;
    persistent_surfaces = made;
    return AMEDIA_OK;
}

media_status_t AMediaCodec_setInputSurface(AMediaCodec *codec, ANativeWindow *window) {
    if (codec == nullptr || window == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    sweep_surfaces();  // so that a gone window's address names no surface
    Lock hold(&codec->mutex);
    if (codec->state != AMediaCodec::kConfigured || !codec->encoder || codec->audio) {
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    InputSurface *found = nullptr;
    {
        Lock list(&persistent_lock);
        for (InputSurface *each = persistent_surfaces; each != nullptr; each = each->next) {
            if (each->window == window) found = each;
        }
        if (found == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
        if (found->taken) return found == codec->input.surface ? AMEDIA_OK : AMEDIA_ERROR_INVALID_OPERATION;
        found->taken = true;
    }
    take_surface(codec, found);
    return AMEDIA_OK;
}

media_status_t AMediaCodec_signalEndOfInputStream(AMediaCodec *codec) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if ((codec->state != AMediaCodec::kStarted && codec->state != AMediaCodec::kFlushed) ||
        codec->input.surface == nullptr || codec->input.end_asked) {
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    codec->input.end_asked = true;
    pump(codec);
    wake(codec->input.surface);  // for what the host had no room for
    return AMEDIA_OK;
}

media_status_t AMediaCodec_setOutputSurface(AMediaCodec *codec, ANativeWindow *surface) {
    if (codec == nullptr || surface == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (codec->window == nullptr || codec->state == AMediaCodec::kMade || codec->state == AMediaCodec::kReleased) {
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    uint64_t host = 0;
    if (!is_surface(surface, &host)) return AMEDIA_ERROR_UNSUPPORTED;
    if (surface == codec->window) return AMEDIA_OK;
    if (window_functions()->claim(surface) != 0) return AMEDIA_ERROR_UNKNOWN;  // another producer's
    ANativeWindow_acquire(surface);
    end_window(codec);
    codec->window = surface;
    codec->host_window = host;
    return AMEDIA_OK;
}

media_status_t AMediaCodec_setOnFrameRenderedCallback(AMediaCodec *codec, AMediaCodecOnFrameRendered callback,
                                                      void *userdata) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (codec->state == AMediaCodec::kReleased) return AMEDIA_ERROR_INVALID_OPERATION;
    codec->rendered = callback;
    codec->rendered_userdata = userdata;
    return AMEDIA_OK;
}

int minato_AMediaCodec_isReleased(AMediaCodec *codec) {
    if (codec == nullptr) return 0;
    Lock hold(&codec->mutex);
    return codec->state == AMediaCodec::kReleased ? 1 : 0;
}

int minato_AMediaCodec_reset(AMediaCodec *codec) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (settled(codec)) make_anew(codec);  // else the stop at work does it
    return AMEDIA_OK;
}

int minato_AMediaCodec_hasFormats(AMediaCodec *codec) {
    if (codec == nullptr) return 0;
    Lock hold(&codec->mutex);
    return has_formats(codec) ? 1 : 0;
}

void minato_AMediaCodec_awaitCallback(AMediaCodec *codec) {
    if (codec == nullptr) return;
    Lock hold(&codec->mutex);
    if (from_callback(codec)) return;
    const unsigned begun = codec->callbacks_begun;
    codec->waiters++;
    while (static_cast<int>(codec->callbacks_done - begun) < 0) {
        pthread_mutex_unlock(&codec->mutex);
        usleep(200);
        pthread_mutex_lock(&codec->mutex);
    }
    codec->waiters--;
}

int minato_AMediaCodec_setVideoScalingMode(AMediaCodec *codec, int mode) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (codec->state == AMediaCodec::kReleased) return AMEDIA_ERROR_INVALID_OPERATION;
    // MediaCodec's VIDEO_SCALING_MODE_SCALE_TO_FIT (1) stretches, SCALE_TO_FIT_WITH_CROPPING (2) crops; another mode
    // is refused, for MediaCodec's IllegalArgumentException.
    if (mode != 1 && mode != 2) return AMEDIA_ERROR_INVALID_PARAMETER;
    codec->scaling = mode == 2 ? APKRT_VIDEO_DECODER_CROP : 0;
    return AMEDIA_OK;
}

media_status_t AMediaCodec_setParameters(AMediaCodec *codec, const AMediaFormat *parameters) {
    if (codec == nullptr) return AMEDIA_ERROR_INVALID_PARAMETER;
    Lock hold(&codec->mutex);
    if (codec->state == AMediaCodec::kReleased) return AMEDIA_ERROR_INVALID_OPERATION;
    // The video encoder's request-sync and video-bitrate, and its input surface's; no other is taken.
    if (parameters == nullptr || !codec->encoder || codec->audio || codec->decoder == 0) return AMEDIA_OK;
    auto *asked = const_cast<AMediaFormat *>(parameters);
    int32_t value = 0;
    if (codec->input.surface != nullptr) set_surface_parameters(codec->input, asked);
    if (AMediaFormat_getInt32(asked, "request-sync", &value)) codec->key_asked = true;
    if (AMediaFormat_getInt32(asked, "video-bitrate", &value)) {
        apkrt_video_encoder call{};
        call.id = codec->decoder;
        call.bitrate = value < 4096 ? 4096 : static_cast<uint32_t>(value);
        if (encoder_call(APKRT_VIDEO_ENCODER_SET, reinterpret_cast<uintptr_t>(&call)) == 0) {
            codec->stream.bitrate = call.bitrate;
        }
    }
    return AMEDIA_OK;
}

}  // extern "C"
