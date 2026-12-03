// Checks inotify (inotify.h) as Linux has it: the instance's flags, checks and reads, and the events the app's own file
// operations raise, with their masks, names, cookies and order as Linux's fsnotify gives them (fs/notify/inotify, the
// 6.6 kernel of Android 15). Each call goes through the dispatcher with Linux numbers, as a guest's svc veneer
// delivers it.
#include "descriptors.h"
#include "inotify.h"
#include "syscall_frame.h"
#include "vfs.h"
#include "watches.h"

#include "check.h"

#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <initializer_list>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

// Linux AArch64 syscall numbers and constants (asm-generic headers, include/uapi/linux/inotify.h).
constexpr std::uint64_t nr_fcntl = 25, nr_inotify_init1 = 26, nr_inotify_add_watch = 27, nr_inotify_rm_watch = 28,
                        nr_ioctl = 29, nr_mkdirat = 34, nr_unlinkat = 35, nr_fchmodat = 53, nr_openat = 56,
                        nr_close = 57, nr_getdents64 = 61, nr_read = 63, nr_write = 64, nr_ppoll = 73,
                        nr_readlinkat = 78, nr_eventfd2 = 19, nr_renameat2 = 276;
constexpr std::uint64_t at_fdcwd = static_cast<std::uint64_t>(-100), at_removedir = 0x200;
constexpr std::uint64_t o_rdonly = 0, o_wronly = 1, o_creat = 0100, o_trunc = 01000, o_directory = 040000,
                        o_path = 010000000, f_getfd = 1, fionread = 0x541b, rename_exchange = 2;
constexpr std::uint64_t in_nonblock = 04000, in_cloexec = 02000000;
constexpr std::uint32_t in_access = 0x1, in_modify = 0x2, in_attrib = 0x4, in_close_write = 0x8,
                        in_close_nowrite = 0x10, in_open = 0x20, in_moved_from = 0x40, in_moved_to = 0x80,
                        in_create = 0x100, in_delete = 0x200, in_delete_self = 0x400, in_move_self = 0x800,
                        in_all_events = 0xfff, in_q_overflow = 0x4000, in_ignored = 0x8000, in_onlydir = 0x01000000,
                        in_mask_create = 0x10000000, in_mask_add = 0x20000000, in_isdir = 0x40000000,
                        in_oneshot = 0x80000000;
constexpr std::int64_t ebadf = 9, eagain = 11, eacces = 13, eexist = 17, enotdir = 20, einval = 22, enoent = 2,
                       enotty = 25;

std::int64_t call(std::uint64_t number, std::initializer_list<std::uint64_t> arguments) {
    apkrt_syscall_frame frame{};
    std::size_t index = 0;
    for (const auto argument : arguments) frame.x[index++] = argument;
    frame.x[8] = number;
    apkrt_syscall_dispatch(&frame);
    return static_cast<std::int64_t>(frame.x[0]);
}

template <typename T>
std::uint64_t address(T *pointer) {
    return reinterpret_cast<std::uint64_t>(pointer);
}

std::uint64_t unsigned_of(std::int64_t value) {
    return static_cast<std::uint64_t>(value);
}

std::uint64_t path(const char *text) {
    return address(text);
}

/// A fresh descriptor table, and an empty host folder as the guest's /data/local/tmp, which is also the working
/// directory; every watch is gone at the end.
struct Scratch {
    std::string host;

    Scratch() {
        apkrt::descriptors::reset();
        char pattern[] = "/tmp/apkrt-inotify-XXXXXX";
        char resolved[PATH_MAX];
        host = ::realpath(::mkdtemp(pattern), resolved);
        apkrt::vfs::reset();
        apkrt::watches::reset();
        apkrt::vfs::mount("/data/local/tmp", host);
        apkrt::vfs::set_working_directory("/data/local/tmp");
    }
    ~Scratch() {
        apkrt::descriptors::reset();
        const std::string command = "rm -rf '" + host + "'";
        static_cast<void>(std::system(command.c_str()));
        apkrt::vfs::reset();
    }
    Scratch(const Scratch &) = delete;
    Scratch &operator=(const Scratch &) = delete;
};

std::int64_t open_guest(const char *name, std::uint64_t flags, std::uint64_t mode = 0) {
    return call(nr_openat, {at_fdcwd, path(name), flags, mode});
}

std::int64_t add_watch(std::int64_t instance, const char *name, std::uint32_t mask) {
    return call(nr_inotify_add_watch, {unsigned_of(instance), path(name), mask});
}

void close_guest(std::int64_t fd) {
    call(nr_close, {unsigned_of(fd)});
}

/// Writes one byte through a new description of `name` and closes it.
void touch(const char *name) {
    const auto fd = open_guest(name, o_wronly | o_creat, 0600);
    call(nr_write, {unsigned_of(fd), path("x"), 1});
    close_guest(fd);
}

std::string mask_text(std::uint32_t mask) {
    static constexpr std::pair<std::uint32_t, const char *> names[] = {
        {in_access, "ACCESS"},       {in_modify, "MODIFY"},          {in_attrib, "ATTRIB"},
        {in_close_write, "CLOSE_WRITE"}, {in_close_nowrite, "CLOSE_NOWRITE"}, {in_open, "OPEN"},
        {in_moved_from, "MOVED_FROM"}, {in_moved_to, "MOVED_TO"},     {in_create, "CREATE"},
        {in_delete, "DELETE"},       {in_delete_self, "DELETE_SELF"}, {in_move_self, "MOVE_SELF"},
        {in_q_overflow, "Q_OVERFLOW"}, {in_ignored, "IGNORED"},       {in_isdir, "ISDIR"}};
    std::string text;
    for (const auto &[bit, name] : names) {
        if ((mask & bit) == 0) continue;
        if (!text.empty()) text += '|';
        text += name;
    }
    return text;
}

struct Event {
    std::int32_t wd = 0;
    std::uint32_t mask = 0;
    std::uint32_t cookie = 0;
    std::uint32_t length = 0;
    std::string name;
};

/// Every event queued on the non-blocking instance `fd`, read as struct inotify_event.
std::vector<Event> events_of(std::int64_t fd) {
    std::vector<Event> events;
    std::vector<char> buffer(4096);
    while (true) {
        const auto got = call(nr_read, {unsigned_of(fd), address(buffer.data()), buffer.size()});
        if (got <= 0) break;
        for (std::size_t at = 0; at < static_cast<std::size_t>(got);) {
            Event event;
            std::memcpy(&event.wd, &buffer[at], 4);
            std::memcpy(&event.mask, &buffer[at + 4], 4);
            std::memcpy(&event.cookie, &buffer[at + 8], 4);
            std::memcpy(&event.length, &buffer[at + 12], 4);
            event.name = std::string(&buffer[at + 16], ::strnlen(&buffer[at + 16], event.length));
            events.push_back(event);
            at += 16 + event.length;
        }
    }
    return events;
}

/// "wd MASK name" for each event.
std::vector<std::string> lines_of(const std::vector<Event> &events) {
    std::vector<std::string> lines;
    for (const auto &event : events) {
        lines.push_back(std::format("{} {}{}{}", event.wd, mask_text(event.mask), event.name.empty() ? "" : " ",
                                    event.name));
    }
    return lines;
}

void show(const std::vector<std::string> &lines) {
    for (const auto &line : lines) std::fprintf(stderr, "  %s\n", line.c_str());
}

TEST(an_instance_takes_linuxs_flags_and_reads_as_linuxs_does) {
    const Scratch scratch;
    CHECK(call(nr_inotify_init1, {1}) == -einval);
    const auto fd = call(nr_inotify_init1, {in_nonblock | in_cloexec});
    CHECK(fd >= 0);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_getfd}) == 1);
    std::string link(64, '\0');
    const auto proc = std::format("/proc/self/fd/{}", fd);
    const auto length = call(nr_readlinkat, {at_fdcwd, path(proc.c_str()), address(link.data()), link.size()});
    CHECK(length > 0 && link.substr(0, static_cast<std::size_t>(length)) == "anon_inode:inotify");
    char byte = 0;
    CHECK(call(nr_read, {unsigned_of(fd), address(&byte), 1}) == -eagain);
    CHECK(call(nr_write, {unsigned_of(fd), address(&byte), 1}) == -ebadf);  // open for reading only
    int queued = -1;
    CHECK(call(nr_ioctl, {unsigned_of(fd), fionread, address(&queued)}) == 0 && queued == 0);
    // An event of 16 bytes and a 16-byte name: a read needs room for both, and FIONREAD counts them.
    CHECK(call(nr_mkdirat, {at_fdcwd, path("w"), 0700}) == 0);
    CHECK(add_watch(fd, "w", in_create) == 1);
    touch("w/a.txt");
    CHECK(call(nr_ioctl, {unsigned_of(fd), fionread, address(&queued)}) == 0 && queued == 32);
    char small[31];
    CHECK(call(nr_read, {unsigned_of(fd), address(small), sizeof small}) == -einval);
    char room[64];
    CHECK(call(nr_read, {unsigned_of(fd), address(room), sizeof room}) == 32);
    std::uint32_t mask = 0, name_length = 0;
    std::memcpy(&mask, room + 4, 4);
    std::memcpy(&name_length, room + 12, 4);
    CHECK(mask == in_create && name_length == 16 && std::string(room + 16) == "a.txt");
    CHECK(call(nr_read, {unsigned_of(fd), address(room), sizeof room}) == -eagain);
    const auto counter = call(nr_eventfd2, {0, 0});
    CHECK(call(nr_ioctl, {unsigned_of(counter), fionread, address(&queued)}) == -enotty);
    close_guest(counter);
    close_guest(fd);
}

TEST(add_watch_and_rm_watch_check_as_linuxs_do) {
    const Scratch scratch;
    const auto fd = call(nr_inotify_init1, {in_nonblock});
    touch("f");
    CHECK(add_watch(fd, "f", 0) == -einval);
    CHECK(add_watch(fd, "f", in_ignored) == -einval);  // no event in the mask
    CHECK(add_watch(fd, "f", in_modify | in_mask_add | in_mask_create) == -einval);
    CHECK(add_watch(99, "f", in_modify) == -ebadf);
    const auto counter = call(nr_eventfd2, {0, 0});
    CHECK(add_watch(counter, "f", in_modify) == -einval);
    CHECK(add_watch(fd, "missing", in_modify) == -enoent);
    CHECK(add_watch(fd, "f", in_modify | in_onlydir) == -enotdir);
    CHECK(call(nr_fchmodat, {at_fdcwd, path("f"), 0200}) == 0);
    CHECK(add_watch(fd, "f", in_modify) == -eacces);  // read permission on what it watches
    CHECK(call(nr_fchmodat, {at_fdcwd, path("f"), 0600}) == 0);
    const auto wd = add_watch(fd, "f", in_modify);
    CHECK(wd == 1);
    CHECK(add_watch(fd, "./f", in_attrib) == wd);  // one watch for one file
    CHECK(add_watch(fd, "f", in_attrib | in_mask_create) == -eexist);
    CHECK(add_watch(fd, "f", in_modify | in_mask_add) == wd);  // now IN_ATTRIB and IN_MODIFY
    CHECK(call(nr_fchmodat, {at_fdcwd, path("f"), 0640}) == 0);
    touch("f");
    CHECK(call(nr_inotify_rm_watch, {unsigned_of(fd), 7}) == -einval);
    CHECK(call(nr_inotify_rm_watch, {unsigned_of(counter), unsigned_of(wd)}) == -einval);
    CHECK(call(nr_inotify_rm_watch, {99, unsigned_of(wd)}) == -ebadf);
    CHECK(call(nr_inotify_rm_watch, {unsigned_of(fd), unsigned_of(wd)}) == 0);
    CHECK(call(nr_inotify_rm_watch, {unsigned_of(fd), unsigned_of(wd)}) == -einval);
    const std::vector<std::string> expected = {"1 ATTRIB", "1 MODIFY", "1 IGNORED"};
    const auto lines = lines_of(events_of(fd));
    CHECK(lines == expected);
    if (lines != expected) show(lines);
    CHECK(add_watch(fd, "f", in_modify) == 2);  // the next number, not the freed one
    close_guest(counter);
    close_guest(fd);
}

TEST(a_folders_watch_sees_the_apps_own_operations_in_linuxs_order) {
    const Scratch scratch;
    CHECK(call(nr_mkdirat, {at_fdcwd, path("w"), 0700}) == 0);
    const auto fd = call(nr_inotify_init1, {in_nonblock});
    CHECK(add_watch(fd, "w", in_all_events) == 1);
    auto file = open_guest("w/a.txt", o_wronly | o_creat | o_trunc, 0600);
    CHECK(call(nr_write, {unsigned_of(file), path("x"), 1}) == 1);
    close_guest(file);
    file = open_guest("w/a.txt", o_rdonly);
    char byte;
    CHECK(call(nr_read, {unsigned_of(file), address(&byte), 1}) == 1);
    CHECK(call(nr_read, {unsigned_of(file), address(&byte), 1}) == 0);  // nothing read, no IN_ACCESS
    close_guest(file);
    file = open_guest("w/a.txt", o_wronly | o_trunc);  // truncates a file that is there: IN_MODIFY
    close_guest(file);
    CHECK(call(nr_fchmodat, {at_fdcwd, path("w/a.txt"), 0640}) == 0);
    CHECK(call(nr_renameat2, {at_fdcwd, path("w/a.txt"), at_fdcwd, path("w/b.txt"), 0}) == 0);
    const auto named = open_guest("w/b.txt", o_path);  // an O_PATH descriptor raises nothing, its close neither
    CHECK(named >= 0);
    close_guest(named);
    CHECK(call(nr_mkdirat, {at_fdcwd, path("w/d"), 0700}) == 0);
    const auto folder = open_guest("w/d", o_rdonly | o_directory);
    char entries[256];
    CHECK(call(nr_getdents64, {unsigned_of(folder), address(entries), sizeof entries}) > 0);
    close_guest(folder);
    CHECK(call(nr_unlinkat, {at_fdcwd, path("w/d"), at_removedir}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, path("w/b.txt"), 0}) == 0);
    const auto events = events_of(fd);
    const std::vector<std::string> expected = {
        "1 CREATE a.txt",       "1 OPEN a.txt",          "1 MODIFY a.txt",       "1 CLOSE_WRITE a.txt",
        "1 OPEN a.txt",         "1 ACCESS a.txt",        "1 CLOSE_NOWRITE a.txt", "1 MODIFY a.txt",
        "1 OPEN a.txt",         "1 CLOSE_WRITE a.txt",   "1 ATTRIB a.txt",       "1 MOVED_FROM a.txt",
        "1 MOVED_TO b.txt",     "1 CREATE|ISDIR d",      "1 OPEN|ISDIR d",       "1 ACCESS|ISDIR d",
        "1 CLOSE_NOWRITE|ISDIR d", "1 DELETE|ISDIR d",   "1 DELETE b.txt"};
    const auto lines = lines_of(events);
    CHECK(lines == expected);
    if (lines != expected) show(lines);
    // A rename's two events share a cookie that no other event has.
    if (events.size() == expected.size()) {
        CHECK(events[11].cookie != 0 && events[11].cookie == events[12].cookie);
        CHECK(events[10].cookie == 0 && events[13].cookie == 0);
    }
    close_guest(fd);
}

TEST(a_files_own_watch_ends_when_its_last_link_and_last_open_go) {
    const Scratch scratch;
    touch("f");
    touch("g");
    const auto fd = call(nr_inotify_init1, {in_nonblock});
    CHECK(add_watch(fd, "f", in_all_events) == 1);
    CHECK(add_watch(fd, "g", in_all_events) == 2);
    touch("f");
    CHECK(call(nr_unlinkat, {at_fdcwd, path("f"), 0}) == 0);
    const auto still_open = open_guest("g", o_rdonly);  // open when its name goes: it ends at its close
    CHECK(call(nr_unlinkat, {at_fdcwd, path("g"), 0}) == 0);
    std::vector<std::string> expected = {"1 OPEN",   "1 MODIFY",   "1 CLOSE_WRITE", "1 ATTRIB",
                                         "1 DELETE_SELF", "1 IGNORED", "2 OPEN",       "2 ATTRIB"};
    auto lines = lines_of(events_of(fd));
    CHECK(lines == expected);
    if (lines != expected) show(lines);
    close_guest(still_open);
    expected = {"2 CLOSE_NOWRITE", "2 DELETE_SELF", "2 IGNORED"};
    lines = lines_of(events_of(fd));
    CHECK(lines == expected);
    if (lines != expected) show(lines);
    // A watched folder's own events have no name and IN_ISDIR.
    CHECK(call(nr_mkdirat, {at_fdcwd, path("d"), 0700}) == 0);
    CHECK(add_watch(fd, "d", in_all_events | in_oneshot) == 3);
    close_guest(open_guest("d", o_rdonly | o_directory));
    expected = {"3 OPEN|ISDIR", "3 IGNORED"};  // one-shot: its first event ends it
    lines = lines_of(events_of(fd));
    CHECK(lines == expected);
    if (lines != expected) show(lines);
    close_guest(fd);
}

TEST(a_rename_names_both_folders_with_one_cookie_and_ends_a_replaced_file) {
    const Scratch scratch;
    CHECK(call(nr_mkdirat, {at_fdcwd, path("u"), 0700}) == 0);
    CHECK(call(nr_mkdirat, {at_fdcwd, path("v"), 0700}) == 0);
    touch("u/a");
    touch("v/b");
    touch("v/c");
    const auto fd = call(nr_inotify_init1, {in_nonblock});
    CHECK(add_watch(fd, "u", in_moved_from | in_moved_to) == 1);
    CHECK(add_watch(fd, "v", in_moved_from | in_moved_to) == 2);
    CHECK(add_watch(fd, "v/b", in_all_events) == 3);
    CHECK(add_watch(fd, "u/a", in_move_self) == 4);
    CHECK(call(nr_renameat2, {at_fdcwd, path("u/a"), at_fdcwd, path("v/b"), 0}) == 0);
    CHECK(call(nr_renameat2, {at_fdcwd, path("v/b"), at_fdcwd, path("v/c"), rename_exchange}) == 0);
    const auto events = events_of(fd);
    const std::vector<std::string> expected = {"1 MOVED_FROM a", "2 MOVED_TO b",   "3 ATTRIB",       "4 MOVE_SELF",
                                               "3 DELETE_SELF",  "3 IGNORED",      "2 MOVED_FROM b", "2 MOVED_TO c",
                                               "4 MOVE_SELF",    "2 MOVED_FROM c", "2 MOVED_TO b"};
    const auto lines = lines_of(events);
    CHECK(lines == expected);
    if (lines != expected) show(lines);
    if (events.size() == expected.size()) {
        CHECK(events[0].cookie != 0 && events[0].cookie == events[1].cookie);
        CHECK(events[6].cookie == events[7].cookie && events[9].cookie == events[10].cookie);
        CHECK(events[0].cookie != events[6].cookie && events[6].cookie != events[9].cookie);
    }
    close_guest(fd);
}

TEST(repeats_merge_and_a_full_queue_ends_with_one_overflow) {
    const Scratch scratch;
    CHECK(call(nr_mkdirat, {at_fdcwd, path("w"), 0700}) == 0);
    const auto fd = call(nr_inotify_init1, {in_nonblock});
    CHECK(add_watch(fd, "w", in_modify) == 1);
    // Opened while a watch exists, so that their events reach the folder with their names.
    const auto a = open_guest("w/a", o_wronly | o_creat, 0600), b = open_guest("w/b", o_wronly | o_creat, 0600);
    for (int each = 0; each < 3; ++each) call(nr_write, {unsigned_of(a), path("x"), 1});
    call(nr_write, {unsigned_of(b), path("x"), 1});
    call(nr_write, {unsigned_of(a), path("x"), 1});
    const std::vector<std::string> expected = {"1 MODIFY a", "1 MODIFY b", "1 MODIFY a"};
    const auto lines = lines_of(events_of(fd));
    CHECK(lines == expected);
    if (lines != expected) show(lines);
    // 16384 events (max_queued_events), then one IN_Q_OVERFLOW with wd -1 for all that come while it is queued.
    for (int each = 0; each < 16384 + 10; ++each) call(nr_write, {unsigned_of(each % 2 == 0 ? a : b), path("x"), 1});
    int queued = 0;
    CHECK(call(nr_ioctl, {unsigned_of(fd), fionread, address(&queued)}) == 0 && queued == 16384 * 32 + 16);
    const auto events = events_of(fd);
    CHECK(events.size() == 16385);
    if (!events.empty()) CHECK(events.back().wd == -1 && events.back().mask == in_q_overflow);
    close_guest(a);
    close_guest(b);
    close_guest(fd);
}

TEST(a_blocking_read_waits_for_an_event_and_poll_sees_it) {
    const Scratch scratch;
    CHECK(call(nr_mkdirat, {at_fdcwd, path("w"), 0700}) == 0);
    const auto fd = call(nr_inotify_init1, {0});
    CHECK(add_watch(fd, "w", in_create) == 1);
    pollfd watched{static_cast<int>(fd), POLLIN, 0};
    const timespec now{0, 0};
    CHECK(call(nr_ppoll, {address(&watched), 1, address(&now), 0, 8}) == 0);
    std::thread writer([] {
        std::this_thread::sleep_for(50ms);
        touch("w/late");
    });
    char room[64];
    CHECK(call(nr_read, {unsigned_of(fd), address(room), sizeof room}) == 32);
    CHECK(std::string(room + 16) == "late");
    writer.join();
    touch("w/next");
    CHECK(call(nr_ppoll, {address(&watched), 1, address(&now), 0, 8}) == 1 && (watched.revents & POLLIN) != 0);
    close_guest(fd);
}

TEST(reads_and_writes_that_no_watch_wants_take_neither_the_lock_nor_an_fstat) {
    const Scratch scratch;
    constexpr std::uint64_t nr_pread64 = 67, nr_pwrite64 = 68, o_rdwr = 2;
    CHECK(call(nr_mkdirat, {at_fdcwd, path("assets"), 0700}) == 0);
    CHECK(call(nr_mkdirat, {at_fdcwd, path("cache"), 0700}) == 0);
    touch("assets/early.bin");
    const auto early = open_guest("assets/early.bin", o_rdwr);  // opened while no watch existed: no origin
    const auto fd = call(nr_inotify_init1, {in_nonblock});
    CHECK(add_watch(fd, "cache", in_all_events) == 1);  // a library's watch on a folder of its own
    const auto late = open_guest("assets/late.bin", o_rdwr | o_creat, 0600);
    char byte = 'x';
    const auto before = apkrt::inotify::locked_calls();
    for (int round = 0; round < 1000; ++round) {
        for (const auto file : {early, late}) {
            CHECK(call(nr_pwrite64, {unsigned_of(file), address(&byte), 1, 0}) == 1);
            CHECK(call(nr_pread64, {unsigned_of(file), address(&byte), 1, 0}) == 1);
        }
    }
    // One locked call for each, its first, which made its verdict (early.bin's with its one fstat).
    CHECK(apkrt::inotify::locked_calls() - before == 2);
    // A watch on their folder that wants neither: one locked call each again, for the new verdict.
    CHECK(add_watch(fd, "assets", in_create | in_delete) == 2);
    const auto changed = apkrt::inotify::locked_calls();
    for (int round = 0; round < 1000; ++round) {
        for (const auto file : {early, late}) CHECK(call(nr_pread64, {unsigned_of(file), address(&byte), 1, 0}) == 1);
    }
    CHECK(apkrt::inotify::locked_calls() - changed == 2);
    const auto lines = lines_of(events_of(fd));
    CHECK(lines.empty());
    if (!lines.empty()) show(lines);
    close_guest(early);
    close_guest(late);
    close_guest(fd);
}

TEST(a_watch_made_changed_or_ended_after_a_files_first_reads_counts_from_its_next_one) {
    const Scratch scratch;
    constexpr std::uint64_t nr_pread64 = 67, nr_pwrite64 = 68, o_rdwr = 2;
    CHECK(call(nr_mkdirat, {at_fdcwd, path("data"), 0700}) == 0);
    CHECK(call(nr_mkdirat, {at_fdcwd, path("other"), 0700}) == 0);
    touch("data/g");
    const auto g = open_guest("data/g", o_rdwr);  // opened while no watch existed: its own watches only
    const auto fd = call(nr_inotify_init1, {in_nonblock});
    CHECK(add_watch(fd, "other", in_all_events) == 1);
    const auto f = open_guest("data/f", o_rdwr | o_creat, 0600);
    char byte = 'x';
    const auto write_f = [&] { CHECK(call(nr_pwrite64, {unsigned_of(f), address(&byte), 1, 0}) == 1); };
    const auto read_f = [&] { CHECK(call(nr_pread64, {unsigned_of(f), address(&byte), 1, 0}) == 1); };
    write_f();
    read_f();  // no watch on data: nothing
    CHECK(add_watch(fd, "data", in_modify) == 2);
    read_f();   // not wanted
    write_f();  // 2 MODIFY f
    CHECK(add_watch(fd, "data", in_access | in_mask_add) == 2);
    read_f();  // 2 ACCESS f
    CHECK(call(nr_inotify_rm_watch, {unsigned_of(fd), 2}) == 0);  // 2 IGNORED
    read_f();
    write_f();  // nothing
    CHECK(add_watch(fd, "data/f", in_modify) == 3);
    write_f();  // 3 MODIFY
    CHECK(call(nr_pread64, {unsigned_of(g), address(&byte), 1, 0}) == 1);  // nothing yet
    CHECK(add_watch(fd, "data/g", in_access) == 4);
    CHECK(call(nr_pread64, {unsigned_of(g), address(&byte), 1, 0}) == 1);  // 4 ACCESS
    const auto lines = lines_of(events_of(fd));
    const std::vector<std::string> want = {"2 MODIFY f", "2 ACCESS f", "2 IGNORED", "3 MODIFY", "4 ACCESS"};
    CHECK(lines == want);
    if (lines != want) show(lines);
    close_guest(f);
    close_guest(g);
    close_guest(fd);
}

}  // namespace

int main() {
    return apk::testing::run_all();
}
