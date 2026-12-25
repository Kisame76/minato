// The guest's video encoders (video_encoders.h, ADR-0060's encoders), kept as video_decoders.cpp keeps the decoders:
// the registry maps the runtime's IDs to encoders under one mutex, which no call into the host holds; each encoder has
// a mutex of its own around every call of its host's functions, so that they come one at a time and a DESTROY waits for
// the call still running on another thread. IDs count up from 1 and are never used again. The limit counts the host's
// encoders: a DESTROY's entry goes at once, and it counts until the host's encoder is gone. The guest's struct is read
// once. A frame's rows are checked with 64-bit products before a byte is read, and its bytes are copied into host
// memory before the host sees them, only once the host has room for them, so that a guest that polls copies nothing.
// A unit goes into the guest's buffer after its description is checked: EFAULT for memory the guest does not have, the
// unit staying for a later DEQUEUE. Memory the runtime cannot get answers -ENOMEM: no exception leaves call(), whose
// caller is the syscall entry's assembly, and a host encoder made before the failure is destroyed.
#include "video_encoders.h"

#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "syscalls.h"

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace apkrt::video_encoders {
namespace {

namespace linux_errno = sys::linux_errno;

static_assert(sizeof(apkrt_video_encoder) == 88);
static_assert(offsetof(apkrt_video_encoder, flags) == 12 && offsetof(apkrt_video_encoder, width) == 16);
static_assert(offsetof(apkrt_video_encoder, data) == 24 && offsetof(apkrt_video_encoder, size) == 32);
static_assert(offsetof(apkrt_video_encoder, time_us) == 40 && offsetof(apkrt_video_encoder, stride) == 48);
static_assert(offsetof(apkrt_video_encoder, bitrate) == 56 && offsetof(apkrt_video_encoder, key_interval_ms) == 64);
static_assert(offsetof(apkrt_video_encoder, real_time) == 76 && offsetof(apkrt_video_encoder, color_standard) == 80);

/// A frame's rows: at most four bytes a pixel of the largest width, more than NV12's 1 needs.
constexpr std::uint64_t max_stride = std::uint64_t{APKRT_VIDEO_ENCODER_MAX_DIMENSION} * 4;

/// An answer of the host's functions as an errno: 0, or -1 to -4095, anything else -EIO.
long host_answer(int answer) {
    return answer == 0 || (answer < 0 && answer >= -4095) ? answer : -linux_errno::eio;
}

struct Encoder {
    apkrt_video_encoders table{};
    std::uint64_t handle = 0;
    std::uint32_t width = 0, height = 0;
    std::mutex mutex;   // around each call of the host's functions, and for the field below
    bool gone = false;  // destroyed: no more calls
};

struct Registry {
    std::mutex mutex;
    std::map<std::uint64_t, std::shared_ptr<Encoder>> encoders;
    std::uint32_t creating = 0;    // CREATEs in the host, counted against the limit
    std::uint32_t destroying = 0;  // DESTROYs whose entry went, until the host's encoder has gone too, counted as well
    std::uint64_t next_id = 1;
    apkrt_video_encoders table{};  // all NULL: none
};

Registry &registry() {
    static auto *one = new Registry;  // as long as the process
    return *one;
}

std::shared_ptr<Encoder> find(std::uint64_t id) {
    auto &all = registry();
    const std::lock_guard hold(all.mutex);
    const auto found = all.encoders.find(id);
    return found == all.encoders.end() ? nullptr : found->second;
}

/// Writes `size` bytes of `value` to the guest's struct at `address` + `offset`; false where the guest cannot write.
bool put(std::uint64_t address, std::size_t offset, const void *value, std::size_t size) {
    return sys::memory::copy_checked(address + offset, reinterpret_cast<std::uint64_t>(value), size);
}

long destroy(std::uint64_t id) {
    std::shared_ptr<Encoder> encoder;
    {
        auto &all = registry();
        const std::lock_guard hold(all.mutex);
        const auto found = all.encoders.find(id);
        if (found == all.encoders.end()) return -linux_errno::ebadf;
        encoder = std::move(found->second);
        all.encoders.erase(found);
        all.destroying++;
    }
    {
        const std::lock_guard hold(encoder->mutex);  // after the call still running on it
        encoder->gone = true;
        encoder->table.destroy(encoder->table.context, encoder->handle);
    }
    auto &all = registry();
    const std::lock_guard hold(all.mutex);
    all.destroying--;
    return 0;
}

bool holds(const apkrt_video_encoder &asked) {
    return asked.type == APKRT_VIDEO_ENCODER_AVC && (asked.flags & ~APKRT_VIDEO_ENCODER_PREPEND_CONFIG) == 0 &&
           asked.width != 0 && asked.height != 0 && asked.width <= APKRT_VIDEO_ENCODER_MAX_DIMENSION &&
           asked.height <= APKRT_VIDEO_ENCODER_MAX_DIMENSION && asked.bitrate != 0 && asked.frame_rate != 0 &&
           asked.profile >= APKRT_VIDEO_ENCODER_PROFILE_BASELINE && asked.profile <= APKRT_VIDEO_ENCODER_PROFILE_HIGH &&
           (asked.mode == APKRT_VIDEO_ENCODER_MODE_VBR || asked.mode == APKRT_VIDEO_ENCODER_MODE_CBR) &&
           asked.real_time <= 1;
}

long create(std::uint64_t argument, const apkrt_video_encoder &asked) {
    if (!holds(asked)) return -linux_errno::einval;
    apkrt_video_encoders table{};
    {
        auto &all = registry();
        const std::lock_guard hold(all.mutex);
        if (all.table.create == nullptr) return -linux_errno::enosys;
        if (all.encoders.size() + all.creating + all.destroying >= APKRT_VIDEO_ENCODER_MAX_ENCODERS) {
            return -linux_errno::ebusy;
        }
        all.creating++;
        table = all.table;
    }
    const apkrt_video_encoder_description description{
        asked.type,       asked.flags,           asked.width,         asked.height,        asked.bitrate,
        asked.frame_rate, asked.key_interval_ms, asked.profile,       asked.mode,          asked.real_time,
        asked.color_standard, asked.color_range, asked.color_transfer};
    std::uint64_t handle = 0;
    const long made = host_answer(table.create(table.context, &description, &handle));
    std::uint64_t id = 0;
    {
        auto &all = registry();
        const std::lock_guard hold(all.mutex);
        if (made == 0) {
            try {
                auto encoder = std::make_shared<Encoder>();
                encoder->table = table;
                encoder->handle = handle;
                encoder->width = asked.width, encoder->height = asked.height;
                all.encoders.emplace(all.next_id, std::move(encoder));
                id = all.next_id++;
            } catch (const std::bad_alloc &) {
                id = 0;  // the host's encoder goes below, counted until it has
            }
        }
        if (made != 0 || id != 0) all.creating--;
    }
    if (made != 0) return made;
    if (id == 0) {
        table.destroy(table.context, handle);
        auto &all = registry();
        const std::lock_guard hold(all.mutex);
        all.creating--;
        return -linux_errno::enomem;
    }
    if (!put(argument, offsetof(apkrt_video_encoder, id), &id, sizeof id)) {
        destroy(id);  // the guest cannot learn of it
        return -linux_errno::efault;
    }
    return 0;
}

/// The bytes of a frame of `width` x `height` in the guest's rows, up to its last sample; 0 for rows that do not hold
/// it: narrower than the picture's chroma, fewer than its height, or past the limits.
std::uint64_t frame_bytes(const Encoder &encoder, const apkrt_video_encoder &asked) {
    const std::uint64_t chroma_width = (std::uint64_t{encoder.width} + 1) / 2 * 2;
    if (asked.stride < chroma_width || asked.stride > max_stride || asked.slice_height < encoder.height ||
        asked.slice_height > APKRT_VIDEO_ENCODER_MAX_DIMENSION) {
        return 0;
    }
    // At most 16384 x (4096 + 2048) bytes: no product here wraps 64 bits.
    const std::uint64_t rows = std::uint64_t{asked.slice_height} + (std::uint64_t{encoder.height} + 1) / 2 - 1;
    return std::uint64_t{asked.stride} * rows + chroma_width;
}

long encode(const apkrt_video_encoder &asked) {
    const auto encoder = find(asked.id);
    if (encoder == nullptr) return -linux_errno::ebadf;
    constexpr std::uint32_t known = APKRT_VIDEO_ENCODER_END_OF_STREAM | APKRT_VIDEO_ENCODER_KEY_FRAME;
    if ((asked.flags & ~known) != 0) return -linux_errno::einval;
    std::uint64_t bytes = 0;
    if (asked.size != 0) {
        bytes = frame_bytes(*encoder, asked);
        if (bytes == 0 || bytes > asked.size || bytes > APKRT_VIDEO_ENCODER_MAX_FRAME) return -linux_errno::einval;
        if (asked.data == 0) return -linux_errno::efault;
    } else if ((asked.flags & APKRT_VIDEO_ENCODER_END_OF_STREAM) == 0) {
        return -linux_errno::einval;
    }
    const std::lock_guard hold(encoder->mutex);
    if (encoder->gone) return -linux_errno::ebadf;
    std::vector<unsigned char> frame;
    if (bytes != 0) {
        const long room = host_answer(encoder->table.room(encoder->table.context, encoder->handle));
        if (room != 0) return room;
        frame.resize(bytes);
        if (!sys::memory::copy_checked(reinterpret_cast<std::uint64_t>(frame.data()), asked.data, bytes)) {
            return -linux_errno::efault;
        }
    }
    const apkrt_video_input input{bytes != 0 ? frame.data() : nullptr, bytes, bytes != 0 ? asked.stride : 0,
                                  bytes != 0 ? asked.slice_height : 0, asked.time_us, asked.flags};
    return host_answer(encoder->table.encode(encoder->table.context, encoder->handle, &input));
}

/// ENCODE_BUFFER: a frame from a hardware buffer, held for the call; its table is the host's to check (apkrt.h).
long encode_buffer(const apkrt_video_encoder &asked) {
    const auto encoder = find(asked.id);
    if (encoder == nullptr) return -linux_errno::ebadf;
    if ((asked.flags & ~std::uint32_t{APKRT_VIDEO_ENCODER_KEY_FRAME}) != 0) return -linux_errno::einval;
    const std::lock_guard hold(encoder->mutex);
    if (encoder->gone) return -linux_errno::ebadf;
    apkrt_video_target source{};
    if (asked.data == 0 || apkrt_hardware_buffer_acquire_handle(asked.data, &source.handle, &source.buffers,
                                                                 &source.description, &source.stride) != 0) {
        return -linux_errno::einval;
    }
    const long answer =
        source.description.layers == 1
            ? host_answer(encoder->table.encode_buffer(encoder->table.context, encoder->handle, &source, asked.time_us,
                                                       asked.flags))
            : -linux_errno::einval;
    apkrt_hardware_buffer_release_handle(asked.data);
    return answer;
}

/// The unit's answers to the guest's struct: its size, time and flags.
bool put_unit(std::uint64_t argument, const apkrt_video_unit &unit) {
    return put(argument, offsetof(apkrt_video_encoder, flags), &unit.flags, sizeof unit.flags) &&
           put(argument, offsetof(apkrt_video_encoder, size), &unit.size, sizeof unit.size) &&
           put(argument, offsetof(apkrt_video_encoder, time_us), &unit.time_us, sizeof unit.time_us);
}

long dequeue(std::uint64_t argument, const apkrt_video_encoder &asked) {
    const auto encoder = find(asked.id);
    if (encoder == nullptr) return -linux_errno::ebadf;
    const std::lock_guard hold(encoder->mutex);
    if (encoder->gone) return -linux_errno::ebadf;
    apkrt_video_unit unit{};
    const long peeked = host_answer(encoder->table.peek(encoder->table.context, encoder->handle, &unit));
    if (peeked != 0) return peeked;
    constexpr std::uint32_t known =
        APKRT_VIDEO_ENCODER_END_OF_STREAM | APKRT_VIDEO_ENCODER_KEY_FRAME | APKRT_VIDEO_ENCODER_CONFIG;
    if ((unit.flags & ~known) != 0 || unit.size > APKRT_VIDEO_ENCODER_MAX_FRAME ||
        (unit.size == 0 ? (unit.flags & APKRT_VIDEO_ENCODER_END_OF_STREAM) == 0 : unit.data == nullptr)) {
        return -linux_errno::eio;  // the host's unit stays its own
    }
    if (asked.size < unit.size) return put_unit(argument, unit) ? -linux_errno::enospc : -linux_errno::efault;
    if (unit.size != 0 &&
        (asked.data == 0 ||
         !sys::memory::copy_checked(asked.data, reinterpret_cast<std::uint64_t>(unit.data), unit.size))) {
        return -linux_errno::efault;
    }
    if (!put_unit(argument, unit)) return -linux_errno::efault;
    encoder->table.pop(encoder->table.context, encoder->handle);
    return 0;
}

long set(const apkrt_video_encoder &asked) {
    const auto encoder = find(asked.id);
    if (encoder == nullptr) return -linux_errno::ebadf;
    if (asked.bitrate == 0) return -linux_errno::einval;
    const std::lock_guard hold(encoder->mutex);
    if (encoder->gone) return -linux_errno::ebadf;
    return host_answer(encoder->table.set_bitrate(encoder->table.context, encoder->handle, asked.bitrate));
}

long flush(std::uint64_t id) {
    const auto encoder = find(id);
    if (encoder == nullptr) return -linux_errno::ebadf;
    const std::lock_guard hold(encoder->mutex);
    if (encoder->gone) return -linux_errno::ebadf;
    return host_answer(encoder->table.flush(encoder->table.context, encoder->handle));
}

}  // namespace

long call(std::uint64_t op, std::uint64_t argument) try {
    switch (op) {
        case APKRT_VIDEO_ENCODER_FLUSH: return flush(argument);
        case APKRT_VIDEO_ENCODER_DESTROY: return destroy(argument);
        case APKRT_VIDEO_ENCODER_CREATE:
        case APKRT_VIDEO_ENCODER_ENCODE:
        case APKRT_VIDEO_ENCODER_DEQUEUE:
        case APKRT_VIDEO_ENCODER_SET:
        case APKRT_VIDEO_ENCODER_ENCODE_BUFFER: break;
        default: return -linux_errno::einval;
    }
    apkrt_video_encoder asked;  // the guest's struct, read once
    if (argument == 0 ||
        !sys::memory::copy_checked(reinterpret_cast<std::uint64_t>(&asked), argument, sizeof asked)) {
        return -linux_errno::efault;
    }
    switch (op) {
        case APKRT_VIDEO_ENCODER_CREATE: return create(argument, asked);
        case APKRT_VIDEO_ENCODER_ENCODE: return encode(asked);
        case APKRT_VIDEO_ENCODER_SET: return set(asked);
        case APKRT_VIDEO_ENCODER_ENCODE_BUFFER: return encode_buffer(asked);
        default: return dequeue(argument, asked);
    }
} catch (const std::bad_alloc &) {
    return -linux_errno::enomem;
}

}  // namespace apkrt::video_encoders

extern "C" int apkrt_set_video_encoders(const apkrt_video_encoders *set) {
    using namespace apkrt::video_encoders;
    if (set != nullptr && (set->create == nullptr || set->room == nullptr || set->encode == nullptr ||
                           set->encode_buffer == nullptr || set->peek == nullptr || set->pop == nullptr ||
                           set->set_bitrate == nullptr || set->flush == nullptr || set->destroy == nullptr)) {
        return -1;
    }
    auto &all = registry();
    const std::lock_guard hold(all.mutex);
    all.table = set != nullptr ? *set : apkrt_video_encoders{};
    return 0;
}
