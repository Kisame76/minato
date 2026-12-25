// Checks the guest's video encoders (ADR-0060): video_encoder's operations through the syscall dispatcher against a
// fake table of host encoders: the IDs the runtime keeps, the limits and checks that keep the host sound against
// hostile values, what reaches the host and what comes back, and a DESTROY that waits for an ENCODE still in the host.
// graphics/host's encoders on VideoToolbox have their own test, the guest's codec the fixture
// media-codec-video-encoder-test against Android 15.
#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "syscall_frame.h"

#include "check.h"

#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace {

constexpr std::int64_t eio = 5, ebadf = 9, eagain = 11, efault = 14, ebusy = 16, einval = 22, enospc = 28, enosys = 38;
constexpr std::uint32_t end = APKRT_VIDEO_ENCODER_END_OF_STREAM, key = APKRT_VIDEO_ENCODER_KEY_FRAME;

std::int64_t call(std::uint64_t op, std::uint64_t argument) {
    apkrt_syscall_frame frame{};
    frame.x[0] = op;
    frame.x[1] = argument;
    frame.x[8] = APKRT_NR_VIDEO_ENCODER;
    apkrt_syscall_dispatch(&frame);
    return static_cast<std::int64_t>(frame.x[0]);
}

std::int64_t call(std::uint64_t op, apkrt_video_encoder &encoder) {
    return call(op, reinterpret_cast<std::uint64_t>(&encoder));
}

struct Unit {
    std::vector<unsigned char> bytes;
    std::int64_t time_us;
    std::uint32_t flags;
};

struct Fake {
    struct Encoder {
        apkrt_video_encoder_description description{};
        std::vector<apkrt_video_input> inputs;
        std::vector<std::vector<unsigned char>> frames;
        std::vector<Unit> units;  // peek gives the first
        std::vector<apkrt_video_target> buffers;  // encode_buffer's, each with its time and flags in `inputs`
        std::uint32_t bitrate = 0;
        int flushes = 0;
        bool destroyed = false;
    };
    std::mutex mutex;
    std::map<std::uint64_t, Encoder> encoders;
    std::uint64_t next = 500;
    int creates = 0, refuse_create = 0, room = 0, encode_answer = 0;
    bool null_data = false;  // peek's unit has a size and no bytes
    bool hold_encode = false, encode_entered = false, destroyed_inside = false;
    std::condition_variable changed;
};
Fake *fake;

int fake_create(void *, const apkrt_video_encoder_description *description, std::uint64_t *handle) {
    const std::lock_guard hold(fake->mutex);
    fake->creates++;
    if (fake->refuse_create != 0) return fake->refuse_create;
    *handle = fake->next++;
    fake->encoders[*handle].description = *description;
    return 0;
}
int fake_room(void *, std::uint64_t) {
    return fake->room;
}
int fake_encode(void *, std::uint64_t handle, const apkrt_video_input *input) {
    std::unique_lock hold(fake->mutex);
    auto &encoder = fake->encoders.at(handle);
    encoder.inputs.push_back(*input);
    const auto *bytes = static_cast<const unsigned char *>(input->data);
    encoder.frames.emplace_back(bytes, bytes + input->size);
    fake->encode_entered = true;
    fake->changed.notify_all();
    fake->changed.wait(hold, [] { return !fake->hold_encode; });
    if (encoder.destroyed) fake->destroyed_inside = true;
    return fake->encode_answer;
}
int fake_encode_buffer(void *, std::uint64_t handle, const apkrt_video_target *source, std::int64_t time_us,
                       std::uint32_t flags) {
    const std::lock_guard hold(fake->mutex);
    auto &encoder = fake->encoders.at(handle);
    encoder.buffers.push_back(*source);
    encoder.inputs.push_back({nullptr, 0, 0, 0, time_us, flags});
    return fake->encode_answer;
}
int fake_peek(void *, std::uint64_t handle, apkrt_video_unit *unit) {
    const std::lock_guard hold(fake->mutex);
    const auto &units = fake->encoders.at(handle).units;
    if (units.empty()) return -static_cast<int>(eagain);
    *unit = {fake->null_data || units[0].bytes.empty() ? nullptr : units[0].bytes.data(), units[0].bytes.size(),
             units[0].time_us, units[0].flags};
    return 0;
}
void fake_pop(void *, std::uint64_t handle) {
    const std::lock_guard hold(fake->mutex);
    auto &units = fake->encoders.at(handle).units;
    units.erase(units.begin());
}
int fake_set_bitrate(void *, std::uint64_t handle, std::uint32_t bitrate) {
    const std::lock_guard hold(fake->mutex);
    fake->encoders.at(handle).bitrate = bitrate;
    return 0;
}
int fake_flush(void *, std::uint64_t handle) {
    const std::lock_guard hold(fake->mutex);
    fake->encoders.at(handle).flushes++;
    return 0;
}
void fake_destroy(void *, std::uint64_t handle) {
    const std::lock_guard hold(fake->mutex);
    fake->encoders.at(handle).destroyed = true;
}

constexpr apkrt_video_encoders fake_table{fake_create, fake_room,        fake_encode, fake_encode_buffer, fake_peek,
                                          fake_pop,    fake_set_bitrate, fake_flush,  fake_destroy,       nullptr};

/// A fake table of hardware buffers: handles from 900, the frees counted.
int buffer_frees;
int buffers_supported(void *, const apkrt_hardware_buffer_description *) {
    return 1;
}
int buffers_allocate(void *, const apkrt_hardware_buffer_description *description, std::uint64_t *handle,
                     std::uint32_t *stride) {
    static std::uint64_t next = 900;
    *handle = next++;
    *stride = description->width;
    return 0;
}
int buffers_lock(void *, std::uint64_t, std::uint64_t, void **, std::uint32_t *, std::uint32_t *) {
    return -static_cast<int>(einval);
}
int buffers_unlock(void *, std::uint64_t) {
    return 0;
}
void buffers_free(void *, std::uint64_t) {
    buffer_frees++;
}
int buffers_context;
constexpr apkrt_hardware_buffers buffers_table{buffers_supported, buffers_allocate, buffers_lock,
                                               buffers_unlock,    buffers_free,     &buffers_context};

/// The guest's hardware_buffer call.
long buffer_call(std::uint64_t op, std::uint64_t argument) {
    apkrt_syscall_frame frame{};
    frame.x[0] = op, frame.x[1] = argument, frame.x[8] = APKRT_NR_HARDWARE_BUFFER;
    apkrt_syscall_dispatch(&frame);
    return static_cast<long>(frame.x[0]);
}

/// A hardware buffer of the guest's, RGBA_8888: its ID.
std::uint64_t guest_buffer(std::uint32_t layers = 1) {
    CHECK(apkrt_set_hardware_buffers(&buffers_table) == 0);
    apkrt_hardware_buffer buffer{};
    buffer.width = 16, buffer.height = 8, buffer.layers = layers, buffer.format = 1, buffer.usage = 0x300;
    CHECK(buffer_call(APKRT_HARDWARE_BUFFER_ALLOCATE, reinterpret_cast<std::uint64_t>(&buffer)) == 0);
    CHECK(buffer.id != 0);
    return buffer.id;
}

void use_fake() {
    fake = new Fake;  // never freed: a table stays with its encoders
    CHECK(apkrt_set_video_encoders(&fake_table) == 0);
}

apkrt_video_encoder stream(std::uint32_t width = 16, std::uint32_t height = 8) {
    apkrt_video_encoder asked{};
    asked.type = APKRT_VIDEO_ENCODER_AVC;
    asked.width = width, asked.height = height;
    asked.bitrate = 500000, asked.frame_rate = 30000, asked.key_interval_ms = 1000;
    asked.profile = APKRT_VIDEO_ENCODER_PROFILE_BASELINE, asked.mode = APKRT_VIDEO_ENCODER_MODE_VBR;
    return asked;
}

std::uint64_t made(apkrt_video_encoder asked = stream()) {
    CHECK(call(APKRT_VIDEO_ENCODER_CREATE, asked) == 0);
    return asked.id;
}

/// A frame of 16 x 8 in rows of 20 bytes, 10 rows of Y: 13 rows of 20 and the last one's 16.
apkrt_video_encoder frame_of(std::uint64_t id, const std::vector<unsigned char> &bytes) {
    apkrt_video_encoder asked{};
    asked.id = id;
    asked.data = reinterpret_cast<std::uint64_t>(bytes.data()), asked.size = bytes.size();
    asked.stride = 20, asked.slice_height = 10;
    return asked;
}
constexpr std::size_t frame_size = 20 * 13 + 16;

std::vector<unsigned char> pattern(std::size_t size) {
    std::vector<unsigned char> bytes(size);
    for (std::size_t at = 0; at < size; at++) bytes[at] = static_cast<unsigned char>(at * 7 + 3);
    return bytes;
}

TEST(without_host_encoders_nothing_is_made) {
    CHECK(apkrt_set_video_encoders(nullptr) == 0);
    auto asked = stream();
    CHECK(call(APKRT_VIDEO_ENCODER_CREATE, asked) == -enosys);
    auto table = fake_table;
    table.room = nullptr;
    CHECK(apkrt_set_video_encoders(&table) == -1);
}

TEST(create_gives_ids_never_reused_and_the_host_gets_the_description) {
    use_fake();
    auto asked = stream(640, 360);
    asked.flags = APKRT_VIDEO_ENCODER_PREPEND_CONFIG, asked.real_time = 1;
    asked.key_interval_ms = -1, asked.profile = APKRT_VIDEO_ENCODER_PROFILE_HIGH;
    asked.mode = APKRT_VIDEO_ENCODER_MODE_CBR;
    asked.color_standard = 1, asked.color_range = 2, asked.color_transfer = 3;
    const auto first = made(asked);
    CHECK(first != 0);
    const auto &got = fake->encoders.at(500).description;
    CHECK(got.type == 1 && got.flags == 8 && got.width == 640 && got.height == 360 && got.bitrate == 500000);
    CHECK(got.frame_rate == 30000 && got.key_interval_ms == -1 && got.profile == 3 && got.mode == 2);
    CHECK(got.real_time == 1 && got.color_standard == 1 && got.color_range == 2 && got.color_transfer == 3);
    CHECK(call(APKRT_VIDEO_ENCODER_DESTROY, first) == 0);
    CHECK(fake->encoders.at(500).destroyed);
    CHECK(call(APKRT_VIDEO_ENCODER_DESTROY, first) == -ebadf);
    CHECK(made() > first);
}

TEST(hostile_descriptions_never_reach_the_host) {
    use_fake();
    using Change = void (*)(apkrt_video_encoder &);
    const Change changes[] = {
        [](auto &a) { a.type = 0; },          [](auto &a) { a.type = 2; },
        [](auto &a) { a.flags = 1; },         [](auto &a) { a.width = 0; },
        [](auto &a) { a.height = 0; },        [](auto &a) { a.width = APKRT_VIDEO_ENCODER_MAX_DIMENSION + 1; },
        [](auto &a) { a.height = ~0u; },      [](auto &a) { a.bitrate = 0; },
        [](auto &a) { a.frame_rate = 0; },    [](auto &a) { a.profile = 0; },
        [](auto &a) { a.profile = 4; },       [](auto &a) { a.mode = 0; },
        [](auto &a) { a.mode = 3; },          [](auto &a) { a.real_time = 2; },
    };
    for (const auto change : changes) {
        auto asked = stream();
        change(asked);
        CHECK(call(APKRT_VIDEO_ENCODER_CREATE, asked) == -einval);
    }
    CHECK(call(APKRT_VIDEO_ENCODER_CREATE, std::uint64_t{0}) == -efault);
    CHECK(call(APKRT_VIDEO_ENCODER_CREATE, std::uint64_t{0x10}) == -efault);
    CHECK(call(0, std::uint64_t{0}) == -einval);
    CHECK(call(8, std::uint64_t{0}) == -einval);
    CHECK(fake->creates == 0);
}

TEST(a_process_has_at_most_its_encoders_at_once) {
    use_fake();
    std::vector<std::uint64_t> ids;
    auto asked = stream();
    while (call(APKRT_VIDEO_ENCODER_CREATE, asked) == 0) {
        ids.push_back(asked.id);
        if (ids.size() > APKRT_VIDEO_ENCODER_MAX_ENCODERS) break;
    }
    CHECK(call(APKRT_VIDEO_ENCODER_CREATE, asked) == -ebusy);
    CHECK(!ids.empty() && ids.size() <= APKRT_VIDEO_ENCODER_MAX_ENCODERS);
    CHECK(call(APKRT_VIDEO_ENCODER_DESTROY, ids.back()) == 0);
    ids.back() = made();
    for (const auto id : ids) CHECK(call(APKRT_VIDEO_ENCODER_DESTROY, id) == 0);
    fake->refuse_create = -static_cast<int>(einval);
    CHECK(call(APKRT_VIDEO_ENCODER_CREATE, asked) == -einval);
    fake->refuse_create = 7;
    CHECK(call(APKRT_VIDEO_ENCODER_CREATE, asked) == -eio);
}

TEST(encode_copies_the_guests_frame_to_the_host) {
    use_fake();
    const auto id = made();
    const auto bytes = pattern(frame_size + 40);  // more than the picture needs: the host gets the picture's
    auto asked = frame_of(id, bytes);
    asked.time_us = 33333, asked.flags = key;
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE, asked) == 0);
    auto last = frame_of(id, bytes);
    last.data = 0, last.size = 0, last.time_us = 66666, last.flags = end;
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE, last) == 0);
    const auto &encoder = fake->encoders.at(500);
    CHECK(encoder.inputs.size() == std::size_t{2});
    CHECK(encoder.inputs[0].stride == 20 && encoder.inputs[0].slice_height == 10 && encoder.inputs[0].flags == key);
    CHECK(encoder.inputs[0].time_us == 33333 && encoder.inputs[0].size == frame_size);
    CHECK(encoder.frames[0] == std::vector<unsigned char>(bytes.begin(), bytes.begin() + frame_size));
    CHECK(encoder.inputs[1].size == 0 && encoder.inputs[1].data == nullptr && encoder.inputs[1].flags == end);
    CHECK(encoder.inputs[1].time_us == std::int64_t{66666});
    auto set = frame_of(id, bytes);
    set.bitrate = 250000;
    CHECK(call(APKRT_VIDEO_ENCODER_SET, set) == 0);
    CHECK(encoder.bitrate == 250000u);
    set.bitrate = 0;
    CHECK(call(APKRT_VIDEO_ENCODER_SET, set) == -einval);
    CHECK(call(APKRT_VIDEO_ENCODER_FLUSH, id) == 0);
    CHECK(encoder.flushes == 1);
    CHECK(call(APKRT_VIDEO_ENCODER_DESTROY, id) == 0);
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE, asked) == -ebadf);
    CHECK(call(APKRT_VIDEO_ENCODER_SET, set) == -ebadf);
    CHECK(call(APKRT_VIDEO_ENCODER_FLUSH, id) == -ebadf);
}

TEST(hostile_frames_never_reach_the_host) {
    use_fake();
    const auto id = made();
    const auto bytes = pattern(frame_size);
    using Change = void (*)(apkrt_video_encoder &);
    const Change refused[] = {
        [](auto &a) { a.size--; },
        [](auto &a) { a.size = 0; },
        [](auto &a) { a.flags = APKRT_VIDEO_ENCODER_CONFIG; },
        [](auto &a) { a.stride = 15; },
        [](auto &a) { a.stride = 0; },
        [](auto &a) { a.slice_height = 7; },
        [](auto &a) { a.stride = ~0u, a.size = ~std::uint64_t{0}; },
        [](auto &a) { a.slice_height = ~0u, a.size = ~std::uint64_t{0}; },
        [](auto &a) { a.stride = 16384, a.slice_height = 4096, a.size = ~std::uint64_t{0}; },
    };
    for (const auto change : refused) {
        auto asked = frame_of(id, bytes);
        change(asked);
        CHECK(call(APKRT_VIDEO_ENCODER_ENCODE, asked) == -einval);
    }
    auto missing = frame_of(id, bytes);
    missing.data = 0;
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE, missing) == -efault);
    // A frame whose end lies in a page the guest does not have.
    const auto page = static_cast<std::size_t>(getpagesize());
    auto *pages = static_cast<unsigned char *>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
                                                    -1, 0));
    CHECK(pages != MAP_FAILED);
    CHECK(munmap(pages + page, page) == 0);
    missing.data = reinterpret_cast<std::uint64_t>(pages + page - frame_size + 1);
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE, missing) == -efault);
    // Without room no byte of the frame is read, not even where there is none.
    fake->room = -static_cast<int>(eagain);
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE, missing) == -eagain);
    CHECK(munmap(pages, page) == 0);
    CHECK(fake->encoders.at(500).inputs.empty());
    CHECK(call(APKRT_VIDEO_ENCODER_DESTROY, id) == 0);
}

TEST(encode_buffer_gives_the_host_a_buffer_held_for_the_call) {
    use_fake();
    const auto id = made(), buffer = guest_buffer(), layered = guest_buffer(2);
    apkrt_video_encoder asked{};
    asked.id = id, asked.data = buffer, asked.time_us = 33333, asked.flags = key;
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE_BUFFER, asked) == 0);
    const auto &encoder = fake->encoders.at(500);
    CHECK(encoder.buffers.size() == 1 && encoder.buffers[0].handle >= 900 && encoder.buffers[0].stride == 16);
    CHECK(encoder.buffers[0].buffers == &buffers_context && encoder.buffers[0].description.format == 1);
    CHECK(encoder.inputs[0].time_us == 33333 && encoder.inputs[0].flags == key);
    fake->encode_answer = -static_cast<int>(eagain);
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE_BUFFER, asked) == -eagain);
    fake->encode_answer = 0;
    using Change = void (*)(apkrt_video_encoder &);
    const Change refused[] = {
        [](auto &a) { a.data = 0; },
        [](auto &a) { a.data = 987654; },
        [](auto &a) { a.flags = end; },
        [](auto &a) { a.flags = APKRT_VIDEO_ENCODER_CONFIG; },
    };
    for (const auto change : refused) {
        auto hostile = asked;
        change(hostile);
        CHECK(call(APKRT_VIDEO_ENCODER_ENCODE_BUFFER, hostile) == -einval);
    }
    auto layers = asked;
    layers.data = layered;
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE_BUFFER, layers) == -einval);
    CHECK(encoder.buffers.size() == 2);
    // The calls hold no reference: the guest's own is the last.
    const int before = buffer_frees;
    CHECK(buffer_call(APKRT_HARDWARE_BUFFER_RELEASE, buffer) == 0);
    CHECK(buffer_call(APKRT_HARDWARE_BUFFER_RELEASE, layered) == 0);
    CHECK(buffer_frees == before + 2);
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE_BUFFER, asked) == -einval);
    CHECK(call(APKRT_VIDEO_ENCODER_DESTROY, id) == 0);
    CHECK(call(APKRT_VIDEO_ENCODER_ENCODE_BUFFER, asked) == -ebadf);
}

TEST(dequeue_gives_the_oldest_unit_and_keeps_one_the_guest_cannot_take) {
    use_fake();
    const auto id = made();
    std::vector<unsigned char> buffer(64, 0xee);
    apkrt_video_encoder asked{};
    asked.id = id, asked.data = reinterpret_cast<std::uint64_t>(buffer.data()), asked.size = buffer.size();
    auto again = asked;
    CHECK(call(APKRT_VIDEO_ENCODER_DEQUEUE, again) == -eagain);
    auto &units = fake->encoders.at(500).units;
    units = {{pattern(30), 100, APKRT_VIDEO_ENCODER_CONFIG}, {pattern(50), 100, key}, {{}, 200, end}};
    again = asked, again.size = 29;
    CHECK(call(APKRT_VIDEO_ENCODER_DEQUEUE, again) == -enospc);
    CHECK(again.size == 30 && again.flags == APKRT_VIDEO_ENCODER_CONFIG && units.size() == 3 && buffer[0] == 0xee);
    again = asked, again.data = 0x10;
    CHECK(call(APKRT_VIDEO_ENCODER_DEQUEUE, again) == -efault);
    CHECK(units.size() == std::size_t{3});
    again = asked;
    CHECK(call(APKRT_VIDEO_ENCODER_DEQUEUE, again) == 0);
    CHECK(again.size == 30 && again.time_us == 100 && again.flags == APKRT_VIDEO_ENCODER_CONFIG);
    CHECK(std::vector<unsigned char>(buffer.begin(), buffer.begin() + 30) == pattern(30) && buffer[30] == 0xee);
    again = asked;
    CHECK(call(APKRT_VIDEO_ENCODER_DEQUEUE, again) == 0);
    CHECK(again.size == 50 && again.flags == key);
    again = asked, again.data = 0, again.size = 0;  // the end alone needs no buffer
    CHECK(call(APKRT_VIDEO_ENCODER_DEQUEUE, again) == 0);
    CHECK(again.size == 0 && again.time_us == 200 && again.flags == end && units.empty());
    // Units the host describes wrongly: no bytes, an unknown flag, empty without the end.
    units = {{pattern(4), 0, 0}};
    fake->null_data = true;
    again = asked;
    CHECK(call(APKRT_VIDEO_ENCODER_DEQUEUE, again) == -eio);
    fake->null_data = false;
    units[0].flags = 16;
    CHECK(call(APKRT_VIDEO_ENCODER_DEQUEUE, again) == -eio);
    units = {{{}, 0, key}};
    CHECK(call(APKRT_VIDEO_ENCODER_DEQUEUE, again) == -eio);
    CHECK(call(APKRT_VIDEO_ENCODER_DESTROY, id) == 0);
}

TEST(destroy_waits_for_an_encode_still_in_the_host) {
    use_fake();
    const auto id = made();
    const auto bytes = pattern(frame_size);
    fake->hold_encode = true;
    std::int64_t encoded = 1, destroyed = 1;
    std::thread encoding([&] {
        auto asked = frame_of(id, bytes);
        encoded = call(APKRT_VIDEO_ENCODER_ENCODE, asked);
    });
    {
        std::unique_lock hold(fake->mutex);
        fake->changed.wait(hold, [] { return fake->encode_entered; });
    }
    std::thread destroying([&] { destroyed = call(APKRT_VIDEO_ENCODER_DESTROY, id); });
    // The entry goes at once; the host's encoder only after the encode.
    auto gone = frame_of(id, bytes);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    std::int64_t answer = 0;
    while (answer != -ebadf && std::chrono::steady_clock::now() < until) {
        gone.flags = 16;  // refused before the encoder's lock while the ID is there
        answer = call(APKRT_VIDEO_ENCODER_ENCODE, gone);
    }
    CHECK(answer == -ebadf);
    {
        const std::lock_guard hold(fake->mutex);
        CHECK(!fake->encoders.at(500).destroyed);
        fake->hold_encode = false;
    }
    fake->changed.notify_all();
    encoding.join();
    destroying.join();
    CHECK(encoded == 0 && destroyed == 0 && fake->encoders.at(500).destroyed && !fake->destroyed_inside);
}

}  // namespace

int main() {
    return apk::testing::run_all();
}
