// Checks the Linux semantics of the syscall layer (ADR-0009): each call goes through the dispatcher
// with Linux numbers, flags and structures, exactly as a guest's svc veneer delivers them. Descriptors
// are guest numbers (ADR-0027); host_of() shows the host descriptor behind one.
#include "descriptors.h"
#include "hwcap.h"
#include "stall_watchdog.h"
#include "proc.h"
#include "properties.h"
#include "sockets.h"
#include "sys_cpu.h"
#include "syscall_frame.h"
#include "syscalls.h"
#include "threads.h"
#include "vfs.h"
#include "watches.h"

#include "APKRuntime/apkrt.h"
#include "check.h"

#include <dirent.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <initializer_list>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <cerrno>
#include <mutex>
#include <thread>
#include <vector>

// ADR-0080: a stub in this program's text, as Dart's FFI callback trampolines are one in an app's code, with a branch
// that stands for one the converter changed (into an island of its stub area).
__asm__(".text\n"
        ".balign 64\n"
        ".private_extern _copy_test_stub_start, _copy_test_answer, _copy_test_island, _copy_test_stub_end\n"
        "_copy_test_stub_start:\n"
        "  nop\n"  // the 8 bytes before a function that UBSan's function check reads
        "  nop\n"
        "_copy_test_answer:\n"
        "  mov w0, #42\n"
        "  ret\n"
        "  b _copy_test_island\n"
        "_copy_test_island:\n"
        "  ret\n"
        "_copy_test_stub_end:\n"
        // A stub past one host page, as a trampoline page of 64 KiB spans several.
        ".balign 64\n"
        ".private_extern _copy_test_long_start, _copy_test_long_first, _copy_test_long_last, _copy_test_long_end\n"
        "_copy_test_long_start:\n"
        "  nop\n"
        "  nop\n"
        "_copy_test_long_first:\n"
        "  mov w0, #7\n"
        "  ret\n"
        "  b _copy_test_long_last\n"  // a branch in its first page, into its last trampoline
        "  .fill 5000, 4, 0xd503201f\n"  // nop
        "_copy_test_long_last:\n"
        "  mov w0, #99\n"
        "  ret\n"
        "_copy_test_long_end:\n");
extern "C" const char copy_test_stub_start[], copy_test_answer[], copy_test_island[], copy_test_stub_end[];
extern "C" const char copy_test_long_start[], copy_test_long_first[], copy_test_long_last[], copy_test_long_end[];

namespace {

// Linux AArch64 syscall numbers and constants (asm-generic headers).
constexpr std::uint64_t nr_munmap = 215;
constexpr std::uint64_t nr_mremap = 216;
constexpr std::uint64_t nr_mmap = 222;
constexpr std::uint64_t nr_mprotect = 226;
constexpr std::uint64_t nr_msync = 227;
constexpr std::uint64_t nr_madvise = 233;
constexpr std::uint64_t nr_rt_sigaction = 134;
constexpr std::uint64_t nr_rt_sigprocmask = 135;
constexpr std::uint64_t nr_getrandom = 278;
constexpr std::uint64_t nr_fcntl = 25;
constexpr std::uint64_t nr_sched_setparam = 118;
constexpr std::uint64_t nr_sched_setscheduler = 119;
constexpr std::uint64_t nr_sched_getscheduler = 120;
constexpr std::uint64_t nr_sched_getparam = 121;
constexpr std::uint64_t nr_sigaltstack = 132;
constexpr std::uint64_t nr_openat = 56;
constexpr std::uint64_t nr_faccessat = 48;
constexpr std::uint64_t nr_faccessat2 = 439;
constexpr std::uint64_t nr_newfstatat = 79;
constexpr std::uint64_t nr_fstat = 80;
constexpr std::uint64_t nr_futex = 98;
constexpr std::uint64_t nr_clock_gettime = 113;
constexpr std::uint64_t nr_sched_getaffinity = 123;
constexpr std::uint64_t nr_prctl = 167;
constexpr std::uint64_t nr_close = 57;
constexpr std::uint64_t nr_pipe2 = 59;

constexpr std::uint64_t prot_read = 1, prot_write = 2, prot_exec = 4;
constexpr std::uint64_t map_private = 0x02, map_fixed = 0x10, map_anonymous = 0x20, map_stack = 0x20000;
constexpr std::uint64_t map_fixed_noreplace = 0x10'0000, map_hugetlb = 0x40000;
constexpr std::uint64_t madv_dontneed = 4, madv_free = 8, madv_wipeonfork = 18, madv_hwpoison = 100;
constexpr std::uint64_t mremap_maymove = 1, mremap_fixed = 2, mremap_dontunmap = 4;
constexpr std::int64_t eperm = 1, ebadf = 9, enomem = 12, eacces = 13, efault = 14, eexist = 17, einval = 22,
                         esrch = 3, enoent = 2, eagain = 11, etimedout = 110;

constexpr std::uint64_t page = 16 * 1024;

/// Room for a Linux struct termios (60 bytes on arm64).
void *buffer_for_termios() {
    static char buffer[64];
    return buffer;
}

std::int64_t call(std::uint64_t number, std::initializer_list<std::uint64_t> arguments) {
    apkrt_syscall_frame frame{};
    std::size_t index = 0;
    for (const auto argument : arguments) frame.x[index++] = argument;
    frame.x[8] = number;
    apkrt_syscall_dispatch(&frame);
    return static_cast<std::int64_t>(frame.x[0]);
}

/// The host descriptor behind the guest's `fd`, or -1.
int host_of(std::int64_t fd) {
    const auto description = apkrt::descriptors::get(static_cast<int>(fd));
    return description ? description->host() : -1;
}

/// A new pipe of the guest's: its read end in [0], its write end in [1].
void guest_pipe(int (&ends)[2]) {
    ends[0] = ends[1] = -1;
    CHECK(call(nr_pipe2, {reinterpret_cast<std::uint64_t>(ends), 0}) == 0);
}

std::uint64_t map_anonymous_pages(std::size_t count) {
    return static_cast<std::uint64_t>(call(nr_mmap, {0, count * page, prot_read | prot_write,
                                                     map_private | map_anonymous, ~std::uint64_t{0}, 0}));
}

TEST(mmap_maps_anonymous_memory_the_linux_way) {
    const auto address = static_cast<std::uint64_t>(
        call(nr_mmap, {0, 2 * page, prot_read | prot_write, map_private | map_anonymous | map_stack, ~0ull, 0}));
    CHECK(address % page == 0 && address > 0x1'0000'0000);  // an address, not -errno
    auto *bytes = reinterpret_cast<volatile std::uint8_t *>(address);
    CHECK(bytes[0] == 0 && bytes[2 * page - 1] == 0);
    bytes[page] = 7;
    CHECK(bytes[page] == 7);
    CHECK(call(nr_mprotect, {address, page, prot_read}) == 0);
    CHECK(call(nr_munmap, {address, 2 * page}) == 0);
}

TEST(mmap_never_hands_out_executable_memory) {
    CHECK(call(nr_mmap, {0, page, prot_read | prot_exec, map_private | map_anonymous, ~0ull, 0}) == -eacces);
    const auto address = map_anonymous_pages(1);
    CHECK(call(nr_mprotect, {address, page, prot_read | prot_exec}) == -eacces);
    CHECK(call(nr_munmap, {address, page}) == 0);
}

/// The pages of this program that hold the stubs, as a loaded library's code (memory::test_code_objects), with
/// [copy_test_stubs[0], copy_test_stubs[1]) as its stub area and [copy_test_renamed[0], copy_test_renamed[1]) as an
/// R-range.
std::uint64_t copy_test_stubs[2] = {0, 0};
std::uint64_t copy_test_renamed[2] = {0, 0};
std::uint64_t page_of(const char *at) { return reinterpret_cast<std::uint64_t>(at) & ~(page - 1); }
std::uint64_t page_end(const char *at) { return (reinterpret_cast<std::uint64_t>(at) + page - 1) & ~(page - 1); }
std::uint64_t copy_test_page() { return page_of(copy_test_stub_start); }
std::vector<apkrt::sys::memory::CodeObject> copy_test_code() {
    return {{.name = "libcopy.so",
             .code = {{copy_test_page(), page_end(copy_test_long_end)}},
             .stubs_begin = copy_test_stubs[0],
             .stubs_end = copy_test_stubs[1],
             .renamed = {{copy_test_renamed[0], copy_test_renamed[1]}}}};
}
std::vector<apkrt::sys::memory::CodeObject> no_code() { return {}; }

/// Read-write anonymous pages of the guest's with the code from `start`'s page up to `end` copied in as Dart copies a
/// stub, the rest zero.
std::uint64_t copy_of(const char *start, const char *end) {
    const auto mapping = map_anonymous_pages((page_end(end) - page_of(start)) / page);
    std::memcpy(reinterpret_cast<void *>(mapping), reinterpret_cast<const void *>(page_of(start)),
                reinterpret_cast<std::uint64_t>(end) - page_of(start));
    return mapping;
}
std::uint64_t copy_of_stub(const char *end) { return copy_of(copy_test_stub_start, end); }
std::uint64_t in_copy(std::uint64_t mapping, const char *start, const char *at) {
    return mapping + (reinterpret_cast<std::uint64_t>(at) - page_of(start));
}
std::uint64_t in_copy(std::uint64_t mapping, const char *at) { return in_copy(mapping, copy_test_stub_start, at); }
/// Runs of the test library before its code: pages that are not its signed code, that it cannot read, or that are not
/// in memory.
std::vector<std::pair<std::uint64_t, std::uint64_t>> copy_test_more;
std::vector<apkrt::sys::memory::CodeObject> copy_test_code_and_more() {
    auto objects = copy_test_code();
    objects[0].code.insert(objects[0].code.begin(), copy_test_more.begin(), copy_test_more.end());
    return objects;
}

TEST(mprotect_maps_the_signed_code_an_executable_copy_holds) {
    // ADR-0080: Dart's copy of a stub up to its end becomes the signed page it copies, read-execute at most.
    apkrt::sys::memory::test_code_objects = copy_test_code;
    copy_test_stubs[0] = copy_test_stubs[1] = 0;
    const auto copy = copy_of_stub(copy_test_stub_end);
    const auto made = call(nr_mprotect, {copy, page, prot_read | prot_exec});
    CHECK(made == 0);
    if (made == 0) {  // a call into the copy that stayed read-write would fault
        CHECK(reinterpret_cast<int (*)()>(in_copy(copy, copy_test_answer))() == 42);
        CHECK(call(nr_mprotect, {copy, page, prot_read | prot_write}) == -eacces);
    }
    CHECK(call(nr_mmap, {copy, page, prot_read | prot_write, map_private | map_anonymous | map_fixed, ~0ull, 0}) ==
          static_cast<std::int64_t>(copy));  // a new mapping in its place is a fresh page
    auto *bytes = reinterpret_cast<volatile unsigned char *>(copy);
    CHECK(bytes[0] == 0);
    bytes[0] = 1;
    CHECK(call(nr_munmap, {copy, page}) == 0);
    // A stub past one host page, its length not rounded: every page but the last compared whole.
    const auto pages = (page_end(copy_test_long_end) - page_of(copy_test_long_start)) / page;
    const auto length = reinterpret_cast<std::uint64_t>(copy_test_long_end) - page_of(copy_test_long_start);
    CHECK(pages > 1);
    const auto long_copy = copy_of(copy_test_long_start, copy_test_long_end);
    const auto long_made = call(nr_mprotect, {long_copy, length, prot_read | prot_exec});
    CHECK(long_made == 0);
    if (long_made == 0) {
        CHECK(reinterpret_cast<int (*)()>(in_copy(long_copy, copy_test_long_start, copy_test_long_first))() == 7);
        CHECK(reinterpret_cast<int (*)()>(in_copy(long_copy, copy_test_long_start, copy_test_long_last))() == 99);
    }
    CHECK(call(nr_munmap, {long_copy, pages * page}) == 0);
    apkrt::sys::memory::test_code_objects = nullptr;
}

TEST(mprotect_refuses_an_executable_copy_that_is_not_the_signed_code) {
    apkrt::sys::memory::test_code_objects = copy_test_code;
    copy_test_stubs[0] = copy_test_stubs[1] = 0;
    // A changed byte (mov w0, #42 becomes #43): EACCES, and the copy stays as it was.
    auto copy = copy_of_stub(copy_test_stub_end);
    auto *bytes = reinterpret_cast<unsigned char *>(copy);
    bytes[in_copy(copy, copy_test_answer) - copy] ^= 0x20;
    CHECK(call(nr_mprotect, {copy, page, prot_read | prot_exec}) == -eacces);
    bytes[page - 1] = 7;  // still writable
    CHECK(call(nr_munmap, {copy, page}) == 0);
    // A long stub with a changed byte in its last page: its first pages equal the source, its last does not.
    const auto pages = (page_end(copy_test_long_end) - page_of(copy_test_long_start)) / page;
    const auto long_copy = copy_of(copy_test_long_start, copy_test_long_end);
    reinterpret_cast<unsigned char *>(in_copy(long_copy, copy_test_long_start, copy_test_long_last))[0] ^= 0x20;
    CHECK(call(nr_mprotect, {long_copy, pages * page, prot_read | prot_exec}) == -eacces);
    CHECK(call(nr_munmap, {long_copy, pages * page}) == 0);
    // Writable and executable, a part of a page, and source code that is no loaded library's.
    copy = copy_of_stub(copy_test_stub_end);
    CHECK(call(nr_mprotect, {copy, page, prot_read | prot_write | prot_exec}) == -eacces);
    CHECK(call(nr_mprotect, {copy + 4096, page - 4096, prot_read | prot_exec}) == -eacces);
    apkrt::sys::memory::test_code_objects = no_code;
    CHECK(call(nr_mprotect, {copy, page, prot_read | prot_exec}) == -eacces);
    apkrt::sys::memory::test_code_objects = copy_test_code;
    CHECK(call(nr_munmap, {copy, page}) == 0);
    // Fewer than 16 bytes before the zeros: a page that is nearly zeros never matches.
    copy = copy_of_stub(reinterpret_cast<const char *>(copy_test_page() + 8));
    CHECK(call(nr_mprotect, {copy, page, prot_read | prot_exec}) == -eacces);
    CHECK(call(nr_munmap, {copy, page}) == 0);
    // A file mapping that holds the same bytes.
    char path[] = "/tmp/apkrt-copy-XXXXXX";
    const int host_fd = ::mkstemp(path);
    CHECK(host_fd >= 0);
    std::vector<char> content(page, 0);
    std::memcpy(content.data(), reinterpret_cast<const void *>(copy_test_page()),
                reinterpret_cast<std::uint64_t>(copy_test_stub_end) - copy_test_page());
    CHECK(::write(host_fd, content.data(), content.size()) == static_cast<ssize_t>(content.size()));
    const auto fd = static_cast<std::uint64_t>(apkrt::descriptors::add(::dup(host_fd), false));
    const auto mapped = call(nr_mmap, {0, page, prot_read | prot_write, map_private, fd, 0});
    CHECK(mapped > 0);
    CHECK(call(nr_mprotect, {static_cast<std::uint64_t>(mapped), page, prot_read | prot_exec}) == -eacces);
    CHECK(call(nr_munmap, {static_cast<std::uint64_t>(mapped), page}) == 0);
    CHECK(call(nr_close, {fd}) == 0);
    ::close(host_fd);
    ::unlink(path);
    // A branch into the stub area, as the converter changes an instruction: EACCES; the same copy maps once that
    // branch is not the converter's.
    copy = copy_of_stub(copy_test_stub_end);
    copy_test_stubs[0] = reinterpret_cast<std::uint64_t>(copy_test_island);
    copy_test_stubs[1] = copy_test_stubs[0] + 4;
    CHECK(call(nr_mprotect, {copy, page, prot_read | prot_exec}) == -eacces);
    copy_test_stubs[0] = copy_test_stubs[1] = 0;
    // Code of an R-range (x18 renamed in place) in the source pages: EACCES too.
    copy_test_renamed[0] = reinterpret_cast<std::uint64_t>(copy_test_answer);
    copy_test_renamed[1] = copy_test_renamed[0] + 8;
    CHECK(call(nr_mprotect, {copy, page, prot_read | prot_exec}) == -eacces);
    copy_test_renamed[0] = copy_test_renamed[1] = 0;
    CHECK(call(nr_mprotect, {copy, page, prot_read | prot_exec}) == 0);
    CHECK(call(nr_munmap, {copy, page}) == 0);
    // A run whose pages the guest replaced with its own memory, holding the copy's bytes: not signed code, so EACCES.
    const auto lookalike = copy_of_stub(copy_test_stub_end);
    copy = copy_of_stub(copy_test_stub_end);
    reinterpret_cast<unsigned char *>(in_copy(lookalike, copy_test_answer))[0] ^= 0x20;
    reinterpret_cast<unsigned char *>(in_copy(copy, copy_test_answer))[0] ^= 0x20;
    copy_test_more = {{lookalike, lookalike + page}};
    apkrt::sys::memory::test_code_objects = copy_test_code_and_more;
    const auto from_lookalike = call(nr_mprotect, {copy, page, prot_read | prot_exec});
    CHECK(from_lookalike == -eacces);
    copy_test_more.clear();
    CHECK(call(nr_munmap, {copy, page}) == 0);
    CHECK(call(nr_munmap, {lookalike, page}) == 0);
    apkrt::sys::memory::test_code_objects = nullptr;
}

TEST(mprotect_counts_only_the_changed_code_an_executable_copy_holds) {
    // ADR-0080, decision 3: a branch into the stub area and an R-range behind the bytes the copy holds (before the
    // zeros that end its last page) map; the same as the copy's last instruction, or in a whole page before its last,
    // stay EACCES.
    apkrt::sys::memory::test_code_objects = copy_test_code;
    const auto island = reinterpret_cast<std::uint64_t>(copy_test_island);
    const char *const before_branch = copy_test_island - 4;  // the copy ends with copy_test_answer's ret
    const auto maps_and_answers = [&](std::uint64_t copy) {
        const auto made = call(nr_mprotect, {copy, page, prot_read | prot_exec});
        CHECK(made == 0);
        if (made == 0) CHECK(reinterpret_cast<int (*)()>(in_copy(copy, copy_test_answer))() == 42);
        CHECK(call(nr_munmap, {copy, page}) == 0);
    };
    const auto refused = [&](std::uint64_t copy, std::uint64_t length) {
        CHECK(call(nr_mprotect, {copy, length, prot_read | prot_exec}) == -eacces);
        CHECK(call(nr_munmap, {copy, (length + page - 1) & ~(page - 1)}) == 0);
    };
    copy_test_stubs[0] = island;
    copy_test_stubs[1] = island + 4;
    maps_and_answers(copy_of_stub(before_branch));
    refused(copy_of_stub(copy_test_island), page);  // the branch is the copy's last instruction
    copy_test_stubs[0] = copy_test_stubs[1] = 0;
    copy_test_renamed[0] = island;
    copy_test_renamed[1] = island + 4;
    maps_and_answers(copy_of_stub(before_branch));
    copy_test_renamed[0] = island - 4;
    copy_test_renamed[1] = island;
    refused(copy_of_stub(copy_test_island), page);
    copy_test_renamed[0] = copy_test_renamed[1] = 0;
    // The long stub: its branch into its last trampoline, and an R-range of its first, in its first page.
    const auto length = reinterpret_cast<std::uint64_t>(copy_test_long_end) - page_of(copy_test_long_start);
    CHECK(length > page);
    copy_test_stubs[0] = reinterpret_cast<std::uint64_t>(copy_test_long_last);
    copy_test_stubs[1] = copy_test_stubs[0] + 8;
    refused(copy_of(copy_test_long_start, copy_test_long_end), length);
    copy_test_stubs[0] = copy_test_stubs[1] = 0;
    copy_test_renamed[0] = reinterpret_cast<std::uint64_t>(copy_test_long_first);
    copy_test_renamed[1] = copy_test_renamed[0] + 8;
    refused(copy_of(copy_test_long_start, copy_test_long_end), length);
    copy_test_renamed[0] = copy_test_renamed[1] = 0;
    apkrt::sys::memory::test_code_objects = nullptr;
}

TEST(mprotect_reads_no_code_in_from_the_disk_while_other_code_is_in_memory) {
    // Read-execute pages never read stand in for a library's code not read in yet, beside its code in memory. A JIT's
    // copy matches no code: only the pages in memory are compared, and the others stay out.
    constexpr std::size_t cold_pages = 4;
    void *const cold = ::mmap(nullptr, cold_pages * page, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(cold != MAP_FAILED);
    if (cold == MAP_FAILED) return;
    const auto cold_in_memory = [&] {
        std::vector<char> states(cold_pages * page / 4096, 0);
        CHECK(::mincore(cold, cold_pages * page, states.data()) == 0);
        return std::count_if(states.begin(), states.end(), [](char state) { return (state & MINCORE_INCORE) != 0; });
    };
    const auto at_start = cold_in_memory();
    CHECK(at_start == 0);
    const auto begin = reinterpret_cast<std::uint64_t>(cold);
    copy_test_more = {{begin, begin + cold_pages * page}};
    apkrt::sys::memory::test_code_objects = copy_test_code_and_more;
    copy_test_stubs[0] = copy_test_stubs[1] = 0;
    const auto copy = copy_of_stub(copy_test_stub_end);
    reinterpret_cast<unsigned char *>(in_copy(copy, copy_test_answer))[0] ^= 0x20;
    CHECK(call(nr_mprotect, {copy, page, prot_read | prot_exec}) == -eacces);
    const auto read_in = cold_in_memory();
    CHECK(read_in == 0);
    CHECK(call(nr_munmap, {copy, page}) == 0);
    ::munmap(cold, cold_pages * page);
    copy_test_more.clear();
    apkrt::sys::memory::test_code_objects = nullptr;
}

TEST(mprotect_passes_over_code_the_guest_made_unreadable_or_unmapped) {
    // Runs before the library's code that the guest made unreadable (its own text, in memory, mprotect PROT_NONE) or
    // unmapped: never read, and the copy maps from the code after them.
    apkrt::sys::memory::test_code_objects = copy_test_code_and_more;
    copy_test_stubs[0] = copy_test_stubs[1] = 0;
    const auto copy = copy_of_stub(copy_test_stub_end);
    const auto hidden = map_anonymous_pages(2);
    reinterpret_cast<volatile unsigned char *>(hidden)[0] = 1;
    reinterpret_cast<volatile unsigned char *>(hidden)[page] = 1;
    CHECK(call(nr_mprotect, {hidden, 2 * page, 0}) == 0);
    const auto gone = map_anonymous_pages(2);
    CHECK(call(nr_munmap, {gone, 2 * page}) == 0);
    copy_test_more = {{hidden, hidden + 2 * page}, {gone, gone + 2 * page}};
    const auto made = call(nr_mprotect, {copy, page, prot_read | prot_exec});
    CHECK(made == 0);
    if (made == 0) CHECK(reinterpret_cast<int (*)()>(in_copy(copy, copy_test_answer))() == 42);
    copy_test_more.clear();
    CHECK(call(nr_munmap, {copy, page}) == 0);
    CHECK(call(nr_munmap, {hidden, 2 * page}) == 0);
    apkrt::sys::memory::test_code_objects = nullptr;
}

TEST(mmap_refuses_flags_it_does_not_know) {
    CHECK(call(nr_mmap, {0, page, prot_read, map_private | map_anonymous | map_hugetlb, ~0ull, 0}) == -einval);
    CHECK(call(nr_mmap, {0, page, prot_read, map_anonymous, ~0ull, 0}) == -einval);  // neither private nor shared
    CHECK(call(nr_mmap, {0, page, prot_read | 0x10 /* PROT_BTI */, map_private | map_anonymous, ~0ull, 0}) == -einval);
}

TEST(mmap_fixed_noreplace_does_not_replace) {
    const auto taken = map_anonymous_pages(1);
    CHECK(call(nr_mmap, {taken, page, prot_read, map_private | map_anonymous | map_fixed_noreplace, ~0ull, 0}) ==
          -eexist);
    CHECK(*reinterpret_cast<volatile std::uint8_t *>(taken) == 0);  // still mapped, still ours
    CHECK(call(nr_munmap, {taken, page}) == 0);

    // A free address is used exactly.
    CHECK(call(nr_mmap, {taken, page, prot_read, map_private | map_anonymous | map_fixed_noreplace, ~0ull, 0}) ==
          static_cast<std::int64_t>(taken));
    CHECK(call(nr_mmap, {taken, page, prot_read | prot_write, map_private | map_anonymous | map_fixed, ~0ull, 0}) ==
          static_cast<std::int64_t>(taken));
    CHECK(call(nr_munmap, {taken, page}) == 0);
}

TEST(subpage_fixed_refuses_an_executable_host_page_and_keeps_execute) {
    // A guest cannot make memory executable (mmap_never_hands_out_executable_memory), but the loader's converted code
    // shares a 16 KiB host page with data (page4k). A sub-page anonymous MAP_FIXED into a freed piece of such a page
    // must be REFUSED, never placed: placing it would widen the one-per-page Darwin protection and drop the code's
    // VM_PROT_EXECUTE, so the next call into it faults. Set an executable host page up at the host level (the guest
    // path refuses PROT_EXEC), forget a 4 KiB piece of it, and try a sub-page anon MAP_FIXED there.
    const auto address = map_anonymous_pages(1);
    CHECK(::vm_protect(::mach_task_self(), static_cast<vm_address_t>(address), page, FALSE,
                       VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS);
    CHECK(call(nr_munmap, {address + 4096, 4096}) == 0);  // forget a 4 KiB piece; the host page stays executable
    CHECK(call(nr_mmap, {address + 4096, 4096, prot_read | prot_write, map_private | map_anonymous | map_fixed,
                         ~0ull, 0}) == -einval);  // refused, not placed
    vm_address_t query = static_cast<vm_address_t>(address);
    vm_size_t size = 0;
    natural_t depth = 0;
    vm_region_submap_short_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    CHECK(::vm_region_recurse_64(::mach_task_self(), &query, &size, &depth,
                                 reinterpret_cast<vm_region_recurse_info_t>(&info), &count) == KERN_SUCCESS);
    CHECK(query <= address && (info.protection & VM_PROT_EXECUTE) != 0);  // the page kept its EXECUTE
    CHECK(call(nr_munmap, {address, page}) == 0);
}

TEST(madvise_dontneed_reads_back_as_zero) {
    // Linux guarantees zero pages after MADV_DONTNEED on private anonymous memory; allocators rely
    // on it. Darwin's MADV_DONTNEED keeps the contents.
    const auto address = map_anonymous_pages(2);
    std::memset(reinterpret_cast<void *>(address), 0x5a, 2 * page);
    CHECK(call(nr_madvise, {address, 2 * page, madv_dontneed}) == 0);
    const auto *bytes = reinterpret_cast<const std::uint8_t *>(address);
    CHECK(bytes[0] == 0 && bytes[page] == 0 && bytes[2 * page - 1] == 0);
    CHECK(call(nr_munmap, {address, 2 * page}) == 0);
}

TEST(msync_follows_linux_flags_and_errors) {
    // dex2oat syncs the vdex it maps (MemMap::Sync). Linux's mm/msync.c: EINVAL for an unknown flag, for MS_ASYNC with
    // MS_SYNC and for an unaligned start, ENOMEM for a range that is not all mapped. Darwin's MS_SYNC is not 4.
    constexpr std::uint64_t ms_async = 1, ms_invalidate = 2, ms_sync = 4;
    const auto address = map_anonymous_pages(2);
    CHECK(call(nr_msync, {address, 2 * page, ms_sync}) == 0);
    CHECK(call(nr_msync, {address, 2 * page, ms_async}) == 0);
    CHECK(call(nr_msync, {address, page, ms_sync | ms_invalidate}) == 0);
    CHECK(call(nr_msync, {address, page, 0}) == 0);
    CHECK(call(nr_msync, {address, page, 8}) == -einval);
    CHECK(call(nr_msync, {address, page, ms_async | ms_sync}) == -einval);
    CHECK(call(nr_msync, {address + 1, page, ms_sync}) == -einval);
    CHECK(call(nr_msync, {address, 0, ms_sync}) == 0);
    CHECK(call(nr_munmap, {address + page, page}) == 0);
    CHECK(call(nr_msync, {address, 2 * page, ms_sync}) == -enomem);  // the second page is gone
    CHECK(call(nr_msync, {address, page, ms_sync}) == 0);
    CHECK(call(nr_munmap, {address, page}) == 0);
}

TEST(madvise_accepts_fork_advice_and_refuses_unknown_advice) {
    const auto address = map_anonymous_pages(1);
    CHECK(call(nr_madvise, {address, page, madv_wipeonfork}) == 0);  // iOS has no fork (F11)
    CHECK(call(nr_madvise, {address, page, madv_hwpoison}) == -einval);
    CHECK(call(nr_munmap, {address, page}) == 0);
}

/// Whether [address, address + length) is free: MAP_FIXED_NOREPLACE maps exactly there only then.
bool is_free(std::uint64_t address, std::uint64_t length) {
    const auto result =
        call(nr_mmap, {address, length, prot_read, map_private | map_anonymous | map_fixed_noreplace, ~0ull, 0});
    if (result != static_cast<std::int64_t>(address)) return false;
    CHECK(call(nr_munmap, {address, length}) == 0);
    return true;
}

/// The host's current protection of the page at `address`, or -1 where nothing is mapped.
int protection_at(std::uint64_t address) {
    vm_address_t region = static_cast<vm_address_t>(address);
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (::vm_region_64(::mach_task_self(), &region, &size, VM_REGION_BASIC_INFO_64,
                       reinterpret_cast<vm_region_info_t>(&info), &count, &object) != KERN_SUCCESS) {
        return -1;
    }
    if (object != MACH_PORT_NULL) ::mach_port_deallocate(::mach_task_self(), object);
    return region <= address ? info.protection : -1;
}

TEST(mremap_grows_a_mapping_where_it_lies) {
    // Three pages, of which the last two are given back: the first grows into them in place.
    const auto address = map_anonymous_pages(3);
    CHECK(call(nr_munmap, {address + page, 2 * page}) == 0);
    std::memset(reinterpret_cast<void *>(address), 0x5a, page);
    CHECK(call(nr_mremap, {address, page, 3 * page, 0, 0}) == static_cast<std::int64_t>(address));
    auto *bytes = reinterpret_cast<volatile std::uint8_t *>(address);
    CHECK(bytes[0] == 0x5a && bytes[page - 1] == 0x5a && bytes[page] == 0 && bytes[3 * page - 1] == 0);
    bytes[2 * page] = 1;  // writable, as the mapping is
    CHECK(protection_at(address + 2 * page) == (VM_PROT_READ | VM_PROT_WRITE));
    CHECK(call(nr_munmap, {address, 3 * page}) == 0);
}

TEST(mremap_moves_a_mapping_that_cannot_grow_where_it_lies) {
    // The first page of a two-page mapping ends inside it, so it cannot grow in place, as on Linux: ENOMEM
    // without MREMAP_MAYMOVE, a move with it. Lengths round up to the page.
    const auto address = map_anonymous_pages(2);
    std::memset(reinterpret_cast<void *>(address), 0x5a, page);
    reinterpret_cast<volatile std::uint8_t *>(address)[page] = 0x77;
    CHECK(call(nr_mremap, {address, page, 2 * page, 0, 0}) == -enomem);
    const auto moved = call(nr_mremap, {address, page - 100, 3 * page - 100, mremap_maymove, 0});
    const auto target = static_cast<std::uint64_t>(moved);
    CHECK(moved > 0 && target != address && target % page == 0);
    const auto *bytes = reinterpret_cast<const volatile std::uint8_t *>(target);
    CHECK(bytes[0] == 0x5a && bytes[page - 1] == 0x5a && bytes[page] == 0 && bytes[3 * page - 1] == 0);
    CHECK(is_free(address, page));  // the old range is gone
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(address)[page] == 0x77);  // the rest of its mapping stays
    // A moved mapping grows again, as bionic's array does at its next doubling.
    const auto again = call(nr_mremap, {target, 3 * page, 6 * page, mremap_maymove, 0});
    CHECK(again > 0 && reinterpret_cast<const volatile std::uint8_t *>(again)[page - 1] == 0x5a);
    // Scudo frees with MADV_DONTNEED and takes zero pages back, after a move too.
    CHECK(call(nr_madvise, {static_cast<std::uint64_t>(again), page, madv_dontneed}) == 0);
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(again)[page - 1] == 0);
    CHECK(call(nr_munmap, {static_cast<std::uint64_t>(again), 6 * page}) == 0);
    CHECK(call(nr_munmap, {address + page, page}) == 0);
}

TEST(madvise_dontneed_keeps_a_shared_anonymous_mapping_after_a_move) {
    // A MAP_SHARED anonymous mapping keeps its data on MADV_DONTNEED (shmem), even after mremap moves it: the move
    // carries VM_INHERIT_SHARE, so dont_need keeps it rather than replacing the pages as it would a private one.
    constexpr std::uint64_t map_shared = 0x01;
    const auto address = static_cast<std::uint64_t>(
        call(nr_mmap, {0, 2 * page, prot_read | prot_write, map_shared | map_anonymous, ~std::uint64_t{0}, 0}));
    CHECK(address > 0);
    reinterpret_cast<volatile std::uint8_t *>(address)[0] = 0x5a;
    const auto moved = call(nr_mremap, {address, 2 * page, 4 * page, mremap_maymove, 0});
    const auto target = static_cast<std::uint64_t>(moved);
    CHECK(moved > 0);
    reinterpret_cast<volatile std::uint8_t *>(target)[page] = 0x77;
    CHECK(call(nr_madvise, {target, 2 * page, madv_dontneed}) == 0);
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(target)[0] == 0x5a);     // shared data survives DONTNEED
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(target)[page] == 0x77);  // a private mapping would read 0
    CHECK(call(nr_munmap, {target, 4 * page}) == 0);
}

TEST(mremap_shrinks_a_mapping_by_unmapping_its_tail) {
    const auto address = map_anonymous_pages(3);
    reinterpret_cast<volatile std::uint8_t *>(address)[0] = 9;
    CHECK(call(nr_mremap, {address, 3 * page, page, 0, 0}) == static_cast<std::int64_t>(address));
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(address)[0] == 9);
    CHECK(is_free(address + page, 2 * page));
    // Equal lengths, after rounding up to the page, change nothing.
    CHECK(call(nr_mremap, {address, page, page - 100, 0, 0}) == static_cast<std::int64_t>(address));
    CHECK(call(nr_mremap, {address, page - 100, page, 0, 0}) == static_cast<std::int64_t>(address));
    CHECK(call(nr_munmap, {address, page}) == 0);
}

TEST(mremap_grows_a_read_only_array_as_bionic_atexit_does) {
    // bionic's __cxa_atexit keeps its handler array read-only and grows it with MREMAP_MAYMOVE; then it makes the
    // page of the next entry writable for a moment.
    const auto address = map_anonymous_pages(1);
    std::memset(reinterpret_cast<void *>(address), 0x5a, page);
    CHECK(call(nr_mprotect, {address, page, prot_read}) == 0);
    const auto grown = call(nr_mremap, {address, page, 2 * page, mremap_maymove, 0});
    const auto base = static_cast<std::uint64_t>(grown);
    CHECK(grown > 0 && base % page == 0);
    CHECK(protection_at(base) == VM_PROT_READ && protection_at(base + page) == VM_PROT_READ);
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(base)[page - 1] == 0x5a);
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(base)[page] == 0);
    CHECK(call(nr_mprotect, {base + page, page, prot_read | prot_write}) == 0);
    reinterpret_cast<volatile std::uint8_t *>(base)[page] = 1;
    CHECK(call(nr_mprotect, {base + page, page, prot_read}) == 0);
    CHECK(call(nr_munmap, {base, 2 * page}) == 0);
}

TEST(mremap_moves_inaccessible_pages_without_reading_them) {
    // PROT_NONE pages move with their contents and their protection; nothing reads them on the way.
    const auto address = map_anonymous_pages(2);
    reinterpret_cast<volatile std::uint8_t *>(address)[0] = 3;
    CHECK(call(nr_mprotect, {address, page, 0}) == 0);
    const auto moved = call(nr_mremap, {address, page, 2 * page, mremap_maymove, 0});
    CHECK(moved > 0 && static_cast<std::uint64_t>(moved) != address);
    const auto target = static_cast<std::uint64_t>(moved);
    CHECK(protection_at(target) == VM_PROT_NONE && protection_at(target + page) == VM_PROT_NONE);
    CHECK(call(nr_mprotect, {target, page, prot_read}) == 0);
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(target)[0] == 3);
    CHECK(call(nr_munmap, {target, 2 * page}) == 0);
    CHECK(call(nr_munmap, {address + page, page}) == 0);
}

TEST(mremap_grows_only_within_one_mapping) {
    // Two pages of different protections are two mappings on Linux: growing across them answers EFAULT.
    const auto address = map_anonymous_pages(2);
    CHECK(call(nr_mprotect, {address + page, page, prot_read}) == 0);
    CHECK(call(nr_mremap, {address, 2 * page, 3 * page, mremap_maymove, 0}) == -efault);
    // Shrinking crosses them freely, as Linux unmaps whatever lies in the tail.
    CHECK(call(nr_mremap, {address, 2 * page, page, 0, 0}) == static_cast<std::int64_t>(address));
    CHECK(is_free(address + page, page));
    // Two neighbours of one protection, mapped one by one, are one mapping, as Linux merges them.
    CHECK(call(nr_mmap, {address + page, page, prot_read | prot_write, map_private | map_anonymous | map_fixed, ~0ull,
                         0}) == static_cast<std::int64_t>(address + page));
    const auto grown = call(nr_mremap, {address, 2 * page, 3 * page, mremap_maymove, 0});
    CHECK(grown > 0);
    CHECK(call(nr_munmap, {static_cast<std::uint64_t>(grown), 3 * page}) == 0);
    // A hole is no mapping either.
    const auto holed = map_anonymous_pages(3);
    CHECK(call(nr_munmap, {holed + page, page}) == 0);
    CHECK(call(nr_mremap, {holed, 3 * page, 4 * page, mremap_maymove, 0}) == -efault);
    CHECK(call(nr_munmap, {holed, 3 * page}) == 0);
}

/// mremap of the page right below the one that the call's runtime frames lie in, made from near the top of a page
/// so that sys_mremap and the calls it makes share that page: only the guard's extra page covers the one below.
[[gnu::noinline]] std::int64_t remap_below_the_calls() {
    std::uint8_t mark = 0;
    const auto here = reinterpret_cast<std::uint64_t>(&mark);
    auto *room = static_cast<volatile std::uint8_t *>(__builtin_alloca((here & (page - 1)) + 512));
    room[0] = mark;
    const auto calls = reinterpret_cast<std::uint64_t>(room) & ~(page - 1);
    return call(nr_mremap, {calls - page, page, 2 * page, mremap_maymove, 0});
}

TEST(mremap_leaves_the_runtime_frames_of_the_calling_thread_mapped) {
    // The syscall layer runs on the guest thread's stack, as in sys_munmap: neither the old range nor a FIXED
    // target may take the pages it runs on (EPERM, as for executable pages).
    std::uint8_t local = 0;
    const auto here = (reinterpret_cast<std::uint64_t>(&local) & ~(page - 1)) - page;
    CHECK(call(nr_mremap, {here, 4 * page, 5 * page, mremap_maymove, 0}) == -eperm);
    const auto spare = map_anonymous_pages(1);
    CHECK(call(nr_mremap, {spare, page, 4 * page, mremap_maymove | mremap_fixed, here}) == -eperm);
    CHECK(call(nr_munmap, {spare, page}) == 0);
    CHECK(local == 0);
    // The page below the calls' own is kept too, for the calls sys_mremap makes.
    CHECK(remap_below_the_calls() == -eperm);
}

TEST(mremap_fixed_moves_onto_its_target) {
    const auto source = map_anonymous_pages(1);
    std::memset(reinterpret_cast<void *>(source), 0x5a, page);
    const auto target = map_anonymous_pages(3);
    std::memset(reinterpret_cast<void *>(target), 0x11, 3 * page);
    CHECK(call(nr_mremap, {source, page, 2 * page, mremap_fixed, target}) == -einval);  // FIXED needs MAYMOVE
    CHECK(call(nr_mremap, {source, page, 2 * page, mremap_maymove | mremap_fixed, target + 1}) == -einval);
    CHECK(call(nr_mremap, {source, page, 2 * page, mremap_maymove | mremap_fixed, source - page}) == -einval);
    CHECK(call(nr_mremap, {source, page, 2 * page, mremap_maymove | mremap_fixed, target}) ==
          static_cast<std::int64_t>(target));
    const auto *bytes = reinterpret_cast<const volatile std::uint8_t *>(target);
    // What lay at the target went: the source's page, then zero; beyond the new length the target's mapping stays.
    CHECK(bytes[0] == 0x5a && bytes[page - 1] == 0x5a && bytes[page] == 0 && bytes[2 * page - 1] == 0);
    CHECK(bytes[2 * page] == 0x11);
    CHECK(is_free(source, page));
    CHECK(call(nr_munmap, {target, 3 * page}) == 0);

    // A shorter FIXED move takes the old range's first pages, and its tail goes.
    const auto longer = map_anonymous_pages(3);
    std::memset(reinterpret_cast<void *>(longer), 0x22, 3 * page);
    const auto place = map_anonymous_pages(1);
    CHECK(call(nr_mremap, {longer, 3 * page, page, mremap_maymove | mremap_fixed, place}) ==
          static_cast<std::int64_t>(place));
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(place)[page - 1] == 0x22);
    CHECK(is_free(longer, 3 * page));
    CHECK(call(nr_munmap, {place, page}) == 0);
}

TEST(mremap_moves_a_file_mapping_but_grows_none) {
    // Growing a file mapping would map more of the file on Linux; here it answers ENOMEM (named). A move keeps a
    // private mapping of the file: its pages show the file, and a write stays in the mapping.
    char path[] = "/tmp/apkrt-mremap-XXXXXX";
    const int host_fd = ::mkstemp(path);
    CHECK(host_fd >= 0);
    const std::vector<char> content(2 * page, 'f');
    CHECK(::write(host_fd, content.data(), content.size()) == static_cast<ssize_t>(content.size()));
    const auto fd = static_cast<std::uint64_t>(apkrt::descriptors::add(::dup(host_fd), false));
    const auto mapped = call(nr_mmap, {0, page, prot_read | prot_write, map_private, fd, 0});
    CHECK(mapped > 0);
    const auto address = static_cast<std::uint64_t>(mapped);
    CHECK(call(nr_mremap, {address, page, 2 * page, mremap_maymove, 0}) == -enomem);
    const auto target = map_anonymous_pages(1);
    CHECK(call(nr_mremap, {address, page, page, mremap_maymove | mremap_fixed, target}) ==
          static_cast<std::int64_t>(target));
    auto *bytes = reinterpret_cast<volatile char *>(target);
    CHECK(bytes[0] == 'f' && bytes[page - 1] == 'f');
    bytes[0] = 'x';
    char first = 0;
    CHECK(::pread(host_fd, &first, 1, 0) == 1 && first == 'f');
    CHECK(call(nr_munmap, {target, page}) == 0);
    CHECK(apkrt::descriptors::close(static_cast<int>(fd)) == 0);
    ::close(host_fd);
    ::unlink(path);
}

TEST(mremap_answers_overflowing_lengths) {
    const auto address = map_anonymous_pages(1);
    // An old range that wraps past the end of the address space: EFAULT, where Linux's munmap of the tail answers
    // EINVAL (named).
    CHECK(call(nr_mremap, {address, ~std::uint64_t{0} - 2 * page + 1, page, 0, 0}) == -efault);
    // A FIXED target that wraps: EINVAL, as on Linux.
    CHECK(call(nr_mremap, {address, page, page, mremap_maymove | mremap_fixed, ~std::uint64_t{0} - page + 1}) ==
          -einval);
    // An old length that rounds up to 0: a duplicate of a private mapping, EINVAL, as on Linux.
    CHECK(call(nr_mremap, {address, ~std::uint64_t{0}, 2 * page, mremap_maymove, 0}) == -einval);
    CHECK(call(nr_munmap, {address, page}) == 0);
}

TEST(mremap_leaves_neighbouring_host_memory_alone) {
    // A guest mapping right below host memory of another tag (malloc's): one range over both is no mapping of
    // Linux's, so growing it answers EFAULT and never moves the host's pages.
    void *const host = ::mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                              VM_MAKE_TAG(VM_MEMORY_MALLOC), 0);
    CHECK(host != MAP_FAILED);
    const auto above = reinterpret_cast<std::uint64_t>(host) + page;
    CHECK(::munmap(host, page) == 0);  // the guest's page goes right below the host's
    const auto below = above - page;
    CHECK(call(nr_mmap, {below, page, prot_read | prot_write, map_private | map_anonymous | map_fixed_noreplace,
                         ~0ull, 0}) == static_cast<std::int64_t>(below));
    reinterpret_cast<volatile std::uint8_t *>(above)[0] = 0x44;
    CHECK(call(nr_mremap, {below, 2 * page, 3 * page, mremap_maymove, 0}) == -efault);
    CHECK(reinterpret_cast<const volatile std::uint8_t *>(above)[0] == 0x44);
    CHECK(call(nr_munmap, {below, page}) == 0);
    CHECK(::munmap(reinterpret_cast<void *>(above), page) == 0);
}

void code_page_marker() {}

TEST(mremap_leaves_executable_pages_where_they_are) {
    // Signed code stays where the loader put it: remapping it answers EPERM, Linux's answer for a sealed mapping,
    // and the code still runs.
    const auto code = reinterpret_cast<std::uint64_t>(&code_page_marker) & ~(page - 1);
    CHECK((protection_at(code) & VM_PROT_EXECUTE) != 0);
    CHECK(call(nr_mremap, {code, page, 2 * page, mremap_maymove, 0}) == -eperm);
    CHECK(call(nr_mremap, {code, 2 * page, page, 0, 0}) == -eperm);
    const auto spare = map_anonymous_pages(1);
    CHECK(call(nr_mremap, {code, page, page, mremap_maymove | mremap_fixed, spare}) == -eperm);
    CHECK(call(nr_munmap, {spare, page}) == 0);
    code_page_marker();
}

TEST(mremap_answers_linux_errors) {
    const auto address = map_anonymous_pages(1);
    CHECK(call(nr_mremap, {address, page, 2 * page, 8, 0}) == -einval);  // an unknown flag
    CHECK(call(nr_mremap, {address + 1, page, 2 * page, mremap_maymove, 0}) == -einval);  // an unaligned address
    CHECK(call(nr_mremap, {address, page, 0, mremap_maymove, 0}) == -einval);  // a new length of 0
    CHECK(call(nr_mremap, {address, 0, page, mremap_maymove, 0}) == -einval);  // duplicating a private mapping
    // MREMAP_DONTUNMAP is not offered, as before Linux 5.7, which refuses it as an unknown flag.
    CHECK(call(nr_mremap, {address, page, page, mremap_maymove | mremap_dontunmap, 0}) == -einval);
    CHECK(call(nr_munmap, {address, page}) == 0);
    CHECK(call(nr_mremap, {address, page, 2 * page, mremap_maymove, 0}) == -efault);  // nothing mapped there
}

/// Linux's mmap_lock: while sys_mremap has looked at the VM map and not yet changed it (memory::test_pause), another
/// thread's memory call waits. `other` is that call; the pause holds the look for up to 200 ms and records whether
/// the call finished meanwhile.
namespace memory_lock_test {
std::uint64_t old_range = 0;
void (*other)() = nullptr;
std::atomic<bool> finished{false};
std::thread thread;
bool waited = false;

void run_the_other_call() {
    apkrt::sys::memory::test_pause = nullptr;  // once
    finished = false;
    thread = std::thread([] {
        other();
        finished = true;
    });
    for (int i = 0; i < 200 && !finished.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    waited = !finished.load();
}

/// An mremap that grows the first page of a two-page mapping to two pages, which moves it, while `call_from_other`
/// changes the second page on another thread.
void check_waits(const char *what, void (*call_from_other)()) {
    old_range = map_anonymous_pages(2);
    other = call_from_other;
    waited = false;
    apkrt::sys::memory::test_pause = run_the_other_call;
    const auto moved = call(nr_mremap, {old_range, page, 2 * page, mremap_maymove, 0});
    apkrt::sys::memory::test_pause = nullptr;
    const bool paused = thread.joinable();
    if (paused) thread.join();
    if (!waited) std::fprintf(stderr, "%s did not wait for mremap\n", what);
    CHECK(paused && waited);
    CHECK(moved > 0);
    CHECK(call(nr_munmap, {static_cast<std::uint64_t>(moved), 2 * page}) == 0);
    call(nr_munmap, {old_range, 2 * page});
}

}  // namespace memory_lock_test

TEST(memory_calls_wait_while_mremap_looks_and_moves) {
    using namespace memory_lock_test;
    // The calls that open a hole in the range mremap is about to grow into, or change what lies there.
    check_waits("munmap", [] { call(nr_munmap, {old_range + page, page}); });
    check_waits("mmap", [] {
        call(nr_mmap, {old_range + page, page, prot_read, map_private | map_anonymous | map_fixed, ~0ull, 0});
    });
    check_waits("mprotect", [] { call(nr_mprotect, {old_range + page, page, prot_read}); });
    check_waits("madvise DONTNEED", [] { call(nr_madvise, {old_range + page, page, madv_dontneed}); });
    check_waits("madvise FREE", [] { call(nr_madvise, {old_range + page, page, madv_free}); });
    // A thread's exit, which unmaps the stack it deferred: threads_test.cpp.
}

TEST(rt_sigprocmask_keeps_real_time_signals_in_the_guest_mask) {
    const std::uint64_t sigusr1 = 1ull << (10 - 1);
    const std::uint64_t sigrtmin_plus_3 = 1ull << (35 - 1);  // one of bionic's own
    const std::uint64_t sigkill = 1ull << (9 - 1);
    std::uint64_t old_mask = 0;
    std::uint64_t mask = sigusr1 | sigrtmin_plus_3 | sigkill;
    CHECK(call(nr_rt_sigprocmask, {0 /* SIG_BLOCK */, reinterpret_cast<std::uint64_t>(&mask),
                                   reinterpret_cast<std::uint64_t>(&old_mask), 8}) == 0);
    std::uint64_t now = 0;
    CHECK(call(nr_rt_sigprocmask, {0, 0, reinterpret_cast<std::uint64_t>(&now), 8}) == 0);
    CHECK((now & sigusr1) != 0);
    CHECK((now & sigrtmin_plus_3) != 0);
    CHECK((now & sigkill) == 0);  // cannot be blocked
    CHECK(call(nr_rt_sigprocmask, {2 /* SIG_SETMASK */, reinterpret_cast<std::uint64_t>(&old_mask), 0, 8}) == 0);
    CHECK(call(nr_rt_sigprocmask, {0, 0, reinterpret_cast<std::uint64_t>(&now), 8}) == 0);
    CHECK(now == old_mask);
    CHECK(call(nr_rt_sigprocmask, {0, 0, reinterpret_cast<std::uint64_t>(&now), 4}) == -einval);
}

TEST(rt_sigaction_records_dispositions_of_signals_darwin_lacks) {
    struct {
        std::uint64_t handler, flags, restorer, mask;
    } ignore{1 /* SIG_IGN */, 0, 0, 0}, previous{};
    CHECK(call(nr_rt_sigaction, {36, reinterpret_cast<std::uint64_t>(&ignore), 0, 8}) == 0);
    CHECK(call(nr_rt_sigaction, {36, 0, reinterpret_cast<std::uint64_t>(&previous), 8}) == 0);
    CHECK(previous.handler == 1);
    CHECK(call(nr_rt_sigaction, {9 /* SIGKILL */, reinterpret_cast<std::uint64_t>(&ignore), 0, 8}) == -einval);
    CHECK(call(nr_rt_sigaction, {65, 0, reinterpret_cast<std::uint64_t>(&previous), 8}) == -einval);
}

TEST(getrandom_fills_the_whole_buffer) {
    std::uint8_t buffer[64] = {};
    CHECK(call(nr_getrandom, {reinterpret_cast<std::uint64_t>(buffer), sizeof buffer, 1 /* GRND_NONBLOCK */}) == 64);
    int zeros = 0;
    for (const auto byte : buffer) zeros += byte == 0;
    CHECK(zeros < 16);
    CHECK(call(nr_getrandom, {reinterpret_cast<std::uint64_t>(buffer), sizeof buffer, 0x80}) == -einval);
}

TEST(fcntl_speaks_linux_flags) {
    int fds[2];
    guest_pipe(fds);
    constexpr std::uint64_t f_dupfd = 0, f_getfd = 1, f_setfd = 2, f_getfl = 3, f_setfl = 4, f_dupfd_cloexec = 1030;
    constexpr std::int64_t linux_o_wronly = 01, linux_o_nonblock = 04000;
    const auto write_end = static_cast<std::uint64_t>(fds[1]);

    CHECK(call(nr_fcntl, {write_end, f_getfl}) == linux_o_wronly);
    CHECK(call(nr_fcntl, {write_end, f_setfl, static_cast<std::uint64_t>(linux_o_nonblock)}) == 0);
    CHECK(call(nr_fcntl, {write_end, f_getfl}) == (linux_o_wronly | linux_o_nonblock));
    CHECK((::fcntl(host_of(fds[1]), F_GETFL) & O_NONBLOCK) != 0);  // really set on the host

    CHECK(call(nr_fcntl, {write_end, f_getfd}) == 0);
    CHECK(call(nr_fcntl, {write_end, f_setfd, 1 /* FD_CLOEXEC */}) == 0);
    CHECK(call(nr_fcntl, {write_end, f_getfd}) == 1);

    const auto copy = call(nr_fcntl, {write_end, f_dupfd_cloexec, 100});
    CHECK(copy >= 100);
    CHECK(call(nr_fcntl, {static_cast<std::uint64_t>(copy), f_getfd}) == 1);
    const auto plain_copy = call(nr_fcntl, {write_end, f_dupfd, 0});
    CHECK(plain_copy >= 0 && call(nr_fcntl, {static_cast<std::uint64_t>(plain_copy), f_getfd}) == 0);

    // bionic's start-up checks stdin, stdout and stderr like this and accepts only EBADF as failure.
    CHECK(call(nr_fcntl, {999, f_getfl}) == -ebadf);

    for (const auto fd : {std::int64_t{fds[0]}, std::int64_t{fds[1]}, copy, plain_copy}) {
        call(nr_close, {static_cast<std::uint64_t>(fd)});
    }
}

TEST(sched_queries_answer_like_an_ordinary_linux_thread) {
    CHECK(call(nr_sched_getscheduler, {0}) == 0);  // SCHED_OTHER
    CHECK(call(nr_sched_getscheduler, {static_cast<std::uint64_t>(::getpid())}) == 0);
    CHECK(call(nr_sched_getscheduler, {999'999}) == -esrch);
    int priority = -1;
    CHECK(call(nr_sched_getparam, {0, reinterpret_cast<std::uint64_t>(&priority)}) == 0);
    CHECK(priority == 0);
}

TEST(sched_setscheduler_and_setparam_answer_like_a_thread_of_an_android_app) {
    // An app's thread may leave SCHED_OTHER only for the other policies without a real-time priority; SCHED_FIFO and
    // SCHED_RR need CAP_SYS_NICE or RLIMIT_RTPRIO, which an app has neither of: EPERM, after the arguments check out.
    // Engines ask at start (SDL's thread priorities, Mono and Unity's worker threads) and carry on with the refusal.
    constexpr std::uint64_t reset_on_fork = 0x40000000;
    int param = 0;
    const auto set = [&](std::uint64_t pid, std::uint64_t policy, int priority) {
        param = priority;
        return call(nr_sched_setscheduler, {pid, policy, reinterpret_cast<std::uint64_t>(&param)});
    };
    CHECK(set(0, 0, 0) == 0);                // SCHED_OTHER
    CHECK(set(0, 3, 0) == 0);                // SCHED_BATCH
    CHECK(set(0, 5, 0) == 0);                // SCHED_IDLE
    CHECK(set(0, 0 | reset_on_fork, 0) == 0);
    CHECK(set(static_cast<std::uint64_t>(::getpid()), 0, 0) == 0);
    CHECK(set(0, 1, 1) == -eperm);           // SCHED_FIFO
    CHECK(set(0, 2, 50) == -eperm);          // SCHED_RR
    CHECK(set(0, 1, 0) == -einval);          // a real-time priority is 1 to 99
    CHECK(set(0, 2, 100) == -einval);
    CHECK(set(0, 0, 5) == -einval);          // the other policies take 0
    CHECK(set(0, 3, 1) == -einval);
    CHECK(set(0, 7, 0) == -einval);          // no such policy
    CHECK(set(0, static_cast<std::uint64_t>(-1), 0) == -einval);
    CHECK(set(0, 6, 0) == -einval);          // SCHED_DEADLINE has sched_setattr
    CHECK(set(999'999, 0, 0) == -esrch);
    CHECK(set(999'999, 7, 0) == -esrch);     // the thread is looked up before the arguments are judged
    CHECK(set(999'999, 1, 0) == -esrch);
    CHECK(set(static_cast<std::uint64_t>(-1), 0, 0) == -einval);
    CHECK(call(nr_sched_setscheduler, {0, 0, 0}) == -einval);  // no sched_param
    CHECK(call(nr_sched_getscheduler, {0}) == 0);              // still SCHED_OTHER as reported
    param = 0;
    CHECK(call(nr_sched_setparam, {0, reinterpret_cast<std::uint64_t>(&param)}) == 0);
    param = 3;
    CHECK(call(nr_sched_setparam, {0, reinterpret_cast<std::uint64_t>(&param)}) == -einval);
    param = 0;
    CHECK(call(nr_sched_setparam, {999'999, reinterpret_cast<std::uint64_t>(&param)}) == -esrch);
    param = 3;
    CHECK(call(nr_sched_setparam, {999'999, reinterpret_cast<std::uint64_t>(&param)}) == -esrch);
    param = 0;
    const auto bad_pid = static_cast<std::uint64_t>(-1);
    CHECK(call(nr_sched_setparam, {bad_pid, reinterpret_cast<std::uint64_t>(&param)}) == -einval);
    CHECK(call(nr_sched_setparam, {0, 0}) == -einval);
}

TEST(sched_queries_answer_for_every_thread_of_the_process) {
    // ART's thread dump asks each thread's policy and priority by its ID (Thread::DumpState's sched_getscheduler and
    // sched_getparam), as Linux answers for any thread of the process; an ID no thread has is ESRCH.
    static apkrt::threads::GuestThread other{};
    other.tid = apkrt::threads::new_tid();
    apkrt::threads::add(other);
    const auto tid = static_cast<std::uint64_t>(other.tid);
    CHECK(call(nr_sched_getscheduler, {tid}) == 0);  // SCHED_OTHER
    int priority = -1;
    CHECK(call(nr_sched_getparam, {tid, reinterpret_cast<std::uint64_t>(&priority)}) == 0);
    CHECK(priority == 0);
    std::uint64_t mask = 0;
    CHECK(call(nr_sched_getaffinity, {tid, sizeof mask, reinterpret_cast<std::uint64_t>(&mask)}) == 8 && mask != 0);
    apkrt::threads::forget(other);
    CHECK(call(nr_sched_getscheduler, {tid}) == -esrch);
    CHECK(call(nr_sched_getparam, {tid, reinterpret_cast<std::uint64_t>(&priority)}) == -esrch);
}

TEST(sigaltstack_keeps_the_guest_stack_in_linux_layout) {
    // Linux arm64 stack_t: ss_sp, ss_flags (int, padded), ss_size. Darwin orders size before flags.
    struct LinuxStack {
        std::uint64_t sp;
        std::int32_t flags;
        std::int32_t padding;
        std::uint64_t size;
    };
    constexpr std::int32_t ss_disable = 2;
    static std::uint8_t area[16 * 1024];

    LinuxStack old{};
    CHECK(call(nr_sigaltstack, {0, reinterpret_cast<std::uint64_t>(&old)}) == 0);
    CHECK(old.flags == ss_disable);  // a new thread has none

    const LinuxStack wanted{reinterpret_cast<std::uint64_t>(area), 0, 0, sizeof area};
    CHECK(call(nr_sigaltstack, {reinterpret_cast<std::uint64_t>(&wanted), 0}) == 0);
    LinuxStack now{};
    CHECK(call(nr_sigaltstack, {0, reinterpret_cast<std::uint64_t>(&now)}) == 0);
    CHECK(now.sp == wanted.sp && now.size == wanted.size && now.flags == 0);

    const LinuxStack too_small{reinterpret_cast<std::uint64_t>(area), 0, 0, 1024};
    CHECK(call(nr_sigaltstack, {reinterpret_cast<std::uint64_t>(&too_small), 0}) == -12);  // ENOMEM

    const LinuxStack off{0, ss_disable, 0, 0};
    CHECK(call(nr_sigaltstack, {reinterpret_cast<std::uint64_t>(&off), 0}) == 0);
    CHECK(call(nr_sigaltstack, {0, reinterpret_cast<std::uint64_t>(&now)}) == 0);
    CHECK(now.flags == ss_disable);
}

/// struct stat as the Linux kernel fills it on arm64 (include/uapi/asm-generic/stat.h), 128 bytes.
struct LinuxStat {
    std::uint64_t dev;
    std::uint64_t ino;
    std::uint32_t mode;
    std::uint32_t nlink;
    std::uint32_t uid;
    std::uint32_t gid;
    std::uint64_t rdev;
    std::uint64_t pad1;
    std::int64_t size;
    std::int32_t blksize;
    std::int32_t pad2;
    std::int64_t blocks;
    std::int64_t atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec;
    std::uint32_t unused4, unused5;
};
static_assert(sizeof(LinuxStat) == 128);

TEST(fstat_fills_the_linux_struct_stat) {
    char path[] = "/tmp/apkrt-fstat-XXXXXX";
    const int host_fd = ::mkstemp(path);
    CHECK(host_fd >= 0);
    CHECK(::write(host_fd, "twelve bytes", 12) == 12);
    const auto fd = apkrt::descriptors::add(::dup(host_fd), false);  // as the runtime takes one in
    LinuxStat linux_stat;
    std::memset(&linux_stat, 0xee, sizeof linux_stat);
    CHECK(call(nr_fstat, {static_cast<std::uint64_t>(fd), reinterpret_cast<std::uint64_t>(&linux_stat)}) == 0);
    struct stat host;
    CHECK(::fstat(host_fd, &host) == 0);
    CHECK(linux_stat.size == 12);
    CHECK((linux_stat.mode & 0170000) == 0100000);  // S_IFREG, same bits on both systems
    CHECK((linux_stat.mode & 0777) == (host.st_mode & 0777));
    CHECK(linux_stat.ino == host.st_ino);
    CHECK(linux_stat.nlink == 1 && linux_stat.uid == 0 && linux_stat.gid == 0);  // outside the guest's paths: root's
    CHECK(linux_stat.blksize > 0);
    CHECK(linux_stat.mtime == host.st_mtimespec.tv_sec && linux_stat.mtime_nsec == host.st_mtimespec.tv_nsec);
    CHECK(linux_stat.pad1 == 0 && linux_stat.pad2 == 0 && linux_stat.unused4 == 0 && linux_stat.unused5 == 0);

    // newfstatat with an empty path and AT_EMPTY_PATH is fstat, too.
    LinuxStat same{};
    CHECK(call(nr_newfstatat, {static_cast<std::uint64_t>(fd), reinterpret_cast<std::uint64_t>(""),
                               reinterpret_cast<std::uint64_t>(&same), 0x1000}) == 0);
    CHECK(same.ino == linux_stat.ino && same.size == 12);

    int fds[2];
    guest_pipe(fds);
    CHECK(call(nr_fstat, {static_cast<std::uint64_t>(fds[1]), reinterpret_cast<std::uint64_t>(&linux_stat)}) == 0);
    CHECK((linux_stat.mode & 0170000) == 0010000);  // S_IFIFO
    CHECK(call(nr_fstat, {999, reinterpret_cast<std::uint64_t>(&linux_stat)}) == -ebadf);
    for (const auto open_fd : {std::int64_t{fds[0]}, std::int64_t{fds[1]}, static_cast<std::int64_t>(fd)}) {
        call(nr_close, {static_cast<std::uint64_t>(open_fd)});
    }
    ::close(host_fd);
    ::unlink(path);
}

TEST(paths_outside_every_mount_do_not_exist) {
    // The guest sees only what the path table puts under Android paths (ARCHITECTURE.md 4.5).
    apkrt::vfs::reset();
    constexpr std::uint64_t at_fdcwd = static_cast<std::uint64_t>(-100);
    LinuxStat buffer{};
    CHECK(call(nr_newfstatat, {at_fdcwd, reinterpret_cast<std::uint64_t>("/etc/hosts"),
                               reinterpret_cast<std::uint64_t>(&buffer), 0}) == -enoent);
    CHECK(call(nr_openat, {at_fdcwd, reinterpret_cast<std::uint64_t>("/etc/hosts"), 0, 0}) == -enoent);
    CHECK(call(nr_openat, {at_fdcwd, reinterpret_cast<std::uint64_t>("/"), 0, 0}) == -enoent);
}

TEST(the_basic_devices_are_there) {
    // /dev/null, /dev/zero and the random devices are always there: bionic's arc4random checks
    // access("/dev/urandom") early and otherwise lives on the 16 bytes of AT_RANDOM alone.
    apkrt::vfs::reset();
    constexpr std::uint64_t at_fdcwd = static_cast<std::uint64_t>(-100);
    constexpr std::uint64_t o_wronly = 1, o_nonblock = 04000, o_cloexec = 02000000;
    const auto path = [](const char *text) { return reinterpret_cast<std::uint64_t>(text); };

    const auto null = static_cast<int>(call(nr_openat, {at_fdcwd, path("/dev/null"), o_wronly | o_cloexec, 0}));
    CHECK(null >= 0);
    if (null >= 0) {
        CHECK(::write(host_of(null), "x", 1) == 1);
        CHECK(call(nr_fcntl, {static_cast<std::uint64_t>(null), 1 /* F_GETFD */}) == 1);  // O_CLOEXEC
        CHECK((::fcntl(host_of(null), F_GETFL) & O_ACCMODE) == O_WRONLY);
        call(nr_close, {static_cast<std::uint64_t>(null)});
    }
    const auto random = static_cast<int>(call(nr_openat, {at_fdcwd, path("/dev/urandom"), o_nonblock, 0}));
    CHECK(random >= 0);
    if (random >= 0) {
        unsigned char bytes[32] = {};
        CHECK(::read(host_of(random), bytes, sizeof bytes) == sizeof bytes);
        CHECK(std::count(std::begin(bytes), std::end(bytes), 0) < 8);
        CHECK(call(nr_fcntl, {static_cast<std::uint64_t>(random), 1 /* F_GETFD */}) == 0);
        CHECK((::fcntl(host_of(random), F_GETFL) & O_NONBLOCK) != 0);
        call(nr_close, {static_cast<std::uint64_t>(random)});
    }
    CHECK(call(nr_faccessat, {at_fdcwd, path("/dev/urandom"), 4 /* R_OK */}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, path("/dev/random"), 0 /* F_OK */}) == 0);
    CHECK(call(nr_faccessat2, {at_fdcwd, path("/dev/null"), 2 /* W_OK */, 0}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, path("/dev/nonsense"), 0}) == -enoent);
    CHECK(call(nr_faccessat, {at_fdcwd, path("/data/local/tmp"), 0}) == -enoent);
    CHECK(call(nr_faccessat, {at_fdcwd, path("dev/null"), 0}) == 0);  // relative to the working directory "/"
}

// --- Files through the path table (ARCHITECTURE.md 4.5) ---------------------------------------------

constexpr std::uint64_t nr_getcwd = 17, nr_dup = 23, nr_dup3 = 24, nr_ioctl = 29, nr_mkdirat = 34, nr_unlinkat = 35,
                        nr_symlinkat = 36, nr_statfs = 43, nr_ftruncate = 46, nr_chdir = 49, nr_fchdir = 50,
                        nr_getdents64 = 61, nr_lseek = 62, nr_read = 63, nr_write = 64,
                        nr_readv = 65, nr_writev = 66, nr_pread64 = 67, nr_pwrite64 = 68, nr_readlinkat = 78,
                        nr_fsync = 82, nr_fdatasync = 83, nr_utimensat = 88, nr_renameat2 = 276;
constexpr std::uint64_t o_rdonly = 0, o_wronly = 1, o_rdwr = 2, o_creat = 0100, o_excl = 0200, o_trunc = 01000,
                        o_append = 02000, o_nonblock = 04000, o_directory = 040000, o_cloexec = 02000000;
constexpr std::uint64_t at_fdcwd = static_cast<std::uint64_t>(-100);
constexpr std::uint64_t at_symlink_nofollow = 0x100, at_removedir = 0x200;
constexpr std::int64_t eisdir = 21, enotdir = 20, enotempty = 39, erange = 34, espipe = 29, enotty = 25;

std::uint64_t address(const void *pointer) {
    return reinterpret_cast<std::uint64_t>(pointer);
}

std::uint64_t unsigned_of(std::int64_t value) {
    return static_cast<std::uint64_t>(value);
}

/// An empty host directory as the guest's /data/local/tmp, which is also the working directory.
struct Scratch {
    std::string host;

    Scratch() {
        char pattern[] = "/tmp/apkrt-files-XXXXXX";
        char resolved[PATH_MAX];
        host = ::realpath(::mkdtemp(pattern), resolved);
        apkrt::vfs::reset();
        apkrt::watches::reset();
        apkrt::vfs::mount("/data/local/tmp", host);
        apkrt::vfs::set_working_directory("/data/local/tmp");
    }
    ~Scratch() {
        const std::string command = "rm -rf '" + host + "'";
        static_cast<void>(std::system(command.c_str()));
        apkrt::vfs::reset();
    }
    Scratch(const Scratch &) = delete;
    Scratch &operator=(const Scratch &) = delete;

    std::string contents(const std::string &name) const {
        std::string result;
        if (FILE *file = std::fopen((host + "/" + name).c_str(), "rb")) {
            char buffer[256];
            std::size_t count;
            while ((count = std::fread(buffer, 1, sizeof buffer, file)) > 0) result.append(buffer, count);
            std::fclose(file);
        }
        return result;
    }
};

std::int64_t open_guest(std::uint64_t directory, const char *path, std::uint64_t flags, std::uint64_t mode = 0) {
    return call(nr_openat, {directory, address(path), flags, mode});
}

std::int64_t write_text(std::int64_t fd, std::string_view text) {
    return call(nr_write, {unsigned_of(fd), address(text.data()), text.size()});
}

std::string read_text(std::int64_t fd, std::size_t size) {
    std::string buffer(size, '\0');
    const auto count = call(nr_read, {unsigned_of(fd), address(buffer.data()), size});
    return count < 0 ? "error " + std::to_string(-count) : buffer.substr(0, static_cast<std::size_t>(count));
}

TEST(sendfile_moves_more_than_one_chunk_and_checks_in_the_kernels_order) {
    // do_sendfile (fs/read_write.c, Android 15's 6.6 kernel), beyond sendfile-test's lines: a count of several
    // chunks moves them all, the input's checks come before the output's, and a negative offset before both.
    constexpr std::uint64_t nr_sendfile = 71;
    const Scratch scratch;
    static char bytes[300000];
    for (std::size_t each = 0; each < sizeof bytes; ++each) bytes[each] = static_cast<char>(each % 253);
    const auto in = open_guest(at_fdcwd, "/data/local/tmp/in", o_creat | o_rdwr | o_trunc, 0600);
    CHECK(call(nr_write, {unsigned_of(in), address(bytes), sizeof bytes}) == sizeof bytes);
    const auto out = open_guest(at_fdcwd, "/data/local/tmp/out", o_creat | o_rdwr | o_trunc, 0600);
    std::int64_t offset = 0;
    CHECK(call(nr_sendfile, {unsigned_of(out), unsigned_of(in), address(&offset), sizeof bytes}) == sizeof bytes);
    CHECK(offset == sizeof bytes);
    static char back[300000];
    CHECK(call(nr_pread64, {unsigned_of(out), address(back), sizeof back, 0}) == sizeof back);
    CHECK(std::memcmp(back, bytes, sizeof back) == 0);
    const auto write_only = open_guest(at_fdcwd, "/data/local/tmp/in", o_wronly);
    const auto appending = open_guest(at_fdcwd, "/data/local/tmp/out", o_wronly | o_append);
    CHECK(call(nr_sendfile, {unsigned_of(appending), unsigned_of(write_only), 0, 10}) == -ebadf);
    offset = -1;
    CHECK(call(nr_sendfile, {unsigned_of(-1), unsigned_of(in), address(&offset), 10}) == -einval);
    for (const auto fd : {in, out, write_only, appending}) call(nr_close, {unsigned_of(fd)});
}

TEST(files_under_a_mount_are_host_files) {
    Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/a.txt", o_creat | o_wronly | o_trunc, 0640);
    CHECK(fd >= 0);
    CHECK(write_text(fd, "hello") == 5);
    CHECK(call(nr_close, {unsigned_of(fd)}) == 0);
    CHECK(scratch.contents("a.txt") == "hello");
    struct stat host;
    CHECK(::stat((scratch.host + "/a.txt").c_str(), &host) == 0 && (host.st_mode & 0777) == 0640);

    const auto again = open_guest(at_fdcwd, "/data/local/tmp/a.txt", o_rdonly);
    CHECK(read_text(again, 16) == "hello");
    CHECK(read_text(again, 16).empty());  // end of file
    CHECK(call(nr_close, {unsigned_of(again)}) == 0);
    CHECK(call(nr_close, {unsigned_of(again)}) == -ebadf);
}

// A stall-watchdog work source backed by the runtime's asset/OBB progress, for one GL surface id (1); 0 for any other
// id, as a Vulkan surface or the decor (no live EGL work) would read.
std::uint64_t asset_work_source(std::uint64_t id) { return id == 1 ? apkrt_stall_asset_work() : 0; }

TEST(reading_a_file_grows_the_stall_asset_work_by_its_highest_offset) {
    // The stall watchdog's asset and OBB progress: a read of a regular file raises its highest offset and so the
    // process-wide total by the growth; a re-read of the same range does not; reading further does. Writes do not
    // count.
    Scratch scratch;
    static char data[4096];
    for (std::size_t i = 0; i < sizeof data; ++i) data[i] = static_cast<char>(i);
    const auto w = open_guest(at_fdcwd, "/data/local/tmp/asset.bin", o_creat | o_rdwr | o_trunc, 0600);
    CHECK(w >= 0);
    CHECK(call(nr_write, {unsigned_of(w), address(data), sizeof data}) == static_cast<std::int64_t>(sizeof data));
    CHECK(call(nr_close, {unsigned_of(w)}) == 0);

    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/asset.bin", o_rdonly);
    CHECK(fd >= 0);
    const std::uint64_t before = apkrt_stall_asset_work();
    CHECK(read_text(fd, 1000).size() == 1000);                 // read [0, 1000)
    CHECK(apkrt_stall_asset_work() - before == 1000);          // grew by the highest offset reached
    const std::uint64_t at1000 = apkrt_stall_asset_work();

    CHECK(call(nr_lseek, {unsigned_of(fd), 0, 0 /* SEEK_SET */}) == 0);
    CHECK(read_text(fd, 1000).size() == 1000);                 // re-read [0, 1000)
    CHECK(apkrt_stall_asset_work() == at1000);                 // a re-read does not grow it

    CHECK(call(nr_lseek, {unsigned_of(fd), 1000, 0}) == 1000);
    CHECK(read_text(fd, 500).size() == 500);                   // read [1000, 1500): further
    CHECK(apkrt_stall_asset_work() - at1000 == 500);           // grew by the new 500
    CHECK(call(nr_close, {unsigned_of(fd)}) == 0);
}

TEST(a_pipe_read_does_not_grow_the_stall_asset_work) {
    // Only regular files count: a pipe can block, so it is not a file for this measure and socket/pipe traffic is
    // never read as a load.
    int fds[2];
    CHECK(::pipe(fds) == 0);
    const auto rd = apkrt::descriptors::add(fds[0], false);
    const auto wr = apkrt::descriptors::add(fds[1], false);
    CHECK(rd >= 0 && wr >= 0);
    static const char msg[] = "payload";
    CHECK(call(nr_write, {unsigned_of(wr), address(msg), sizeof msg}) == static_cast<std::int64_t>(sizeof msg));
    const std::uint64_t before = apkrt_stall_asset_work();
    CHECK(read_text(rd, sizeof msg).size() == sizeof msg);
    CHECK(apkrt_stall_asset_work() == before);                 // a pipe is not a file: no growth
    call(nr_close, {unsigned_of(rd)});
    call(nr_close, {unsigned_of(wr)});
}

TEST(every_file_read_grows_the_return_work_re_reads_included) {
    // The stall watchdog's return work (apkrt_stall_asset_read_cumulative): unlike the asset work, a re-read counts, as
    // a reload after a return re-reads the same assets; stream reads and positional reads both count, a pipe does not.
    Scratch scratch;
    static char data[4096];
    for (std::size_t i = 0; i < sizeof data; ++i) data[i] = static_cast<char>(i);
    const auto w = open_guest(at_fdcwd, "/data/local/tmp/reload.bin", o_creat | o_rdwr | o_trunc, 0600);
    CHECK(w >= 0);
    CHECK(call(nr_write, {unsigned_of(w), address(data), sizeof data}) == static_cast<std::int64_t>(sizeof data));
    CHECK(call(nr_close, {unsigned_of(w)}) == 0);

    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/reload.bin", o_rdonly);
    CHECK(fd >= 0);
    const std::uint64_t before = apkrt_stall_asset_read_cumulative();
    CHECK(read_text(fd, 1000).size() == 1000);                       // read [0, 1000)
    CHECK(apkrt_stall_asset_read_cumulative() - before == 1000);
    CHECK(call(nr_lseek, {unsigned_of(fd), 0, 0 /* SEEK_SET */}) == 0);
    CHECK(read_text(fd, 1000).size() == 1000);                       // re-read [0, 1000): counts again
    CHECK(apkrt_stall_asset_read_cumulative() - before == 2000);
    static char back[300];
    CHECK(call(nr_pread64, {unsigned_of(fd), address(back), sizeof back, 100}) ==
          static_cast<std::int64_t>(sizeof back));                   // pread [100, 400): counts again
    CHECK(apkrt_stall_asset_read_cumulative() - before == 2300);
    CHECK(call(nr_close, {unsigned_of(fd)}) == 0);

    int fds[2];
    CHECK(::pipe(fds) == 0);
    const auto rd = apkrt::descriptors::add(fds[0], false);
    const auto wr = apkrt::descriptors::add(fds[1], false);
    CHECK(rd >= 0 && wr >= 0);
    static const char msg[] = "payload";
    CHECK(call(nr_write, {unsigned_of(wr), address(msg), sizeof msg}) == static_cast<std::int64_t>(sizeof msg));
    const std::uint64_t at_pipe = apkrt_stall_asset_read_cumulative();
    CHECK(read_text(rd, sizeof msg).size() == sizeof msg);
    CHECK(apkrt_stall_asset_read_cumulative() == at_pipe);           // a pipe is not a file: no growth
    call(nr_close, {unsigned_of(rd)});
    call(nr_close, {unsigned_of(wr)});
}

TEST(a_surface_reading_assets_is_not_reported_before_the_cap) {
    // A surface whose load really reads assets keeps the watchdog's work growing, so it is not reported before the
    // hard cap, even past the soft no-first-frame timeout.
    Scratch scratch;
    static char data[8192];
    const auto w = open_guest(at_fdcwd, "/data/local/tmp/load.bin", o_creat | o_rdwr | o_trunc, 0600);
    CHECK(w >= 0);
    CHECK(call(nr_write, {unsigned_of(w), address(data), sizeof data}) == static_cast<std::int64_t>(sizeof data));
    CHECK(call(nr_close, {unsigned_of(w)}) == 0);
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/load.bin", o_rdonly);
    CHECK(fd >= 0);

    apkrt::stall::reset_for_test();
    apkrt::stall::set_timeout_ns(100);
    apkrt::stall::set_max_first_frame_ns(1'000'000);           // a high cap: the soft (progress) deadline governs here
    apkrt::stall::set_work_source(asset_work_source);
    apkrt::stall::resumed(1'000);
    apkrt::stall::surface_created(1, 1'000);                   // the GL surface, fed by asset reads
    std::uint64_t now = 1'000;
    for (int i = 0; i < 5; ++i) {
        CHECK(read_text(fd, 1000).size() == 1000);             // a real asset read -> work grows
        now += 90;                                             // < the 100 ns soft timeout since that growth
        CHECK(apkrt::stall::tick(now).empty());                // kept sliding by the reads: not reported
    }
    apkrt::stall::set_work_source(nullptr);                    // leave no dangling source for later tests
    CHECK(call(nr_close, {unsigned_of(fd)}) == 0);
}

TEST(a_surface_with_no_asset_reads_is_reported_unchanged) {
    // A Vulkan surface or the decor reports 0 work (source id != 1): it is reported at the created-time deadline,
    // exactly as without a work source.
    apkrt::stall::reset_for_test();
    apkrt::stall::set_timeout_ns(100);
    apkrt::stall::set_work_source(asset_work_source);
    apkrt::stall::resumed(1'000);
    apkrt::stall::surface_created(2, 1'000);                   // id 2 -> source returns 0
    CHECK(apkrt::stall::tick(1'050).empty());
    CHECK(apkrt::stall::tick(1'200).find("no first frame") != std::string::npos);
    apkrt::stall::set_work_source(nullptr);
}

TEST(the_runtime_installs_the_asset_work_source_so_a_loading_surface_is_not_falsely_reported) {
    // The runtime wires the stall watchdog's work source itself (install_asset_work_source, from start_thread), so a
    // surface whose first load reads assets slides its no-first-frame deadline without any host or graphics call --
    // the Ren'Py 10-41 s first frame. Before this wiring the source was null (reset_for_test's default) and such a
    // surface fired at the soft timeout. A surface that then stops growing is still reported, so a genuine stall is
    // not masked.
    Scratch scratch;
    static char data[8192];
    const auto w = open_guest(at_fdcwd, "/data/local/tmp/install-load.bin", o_creat | o_rdwr | o_trunc, 0600);
    CHECK(w >= 0);
    CHECK(call(nr_write, {unsigned_of(w), address(data), sizeof data}) == static_cast<std::int64_t>(sizeof data));
    CHECK(call(nr_close, {unsigned_of(w)}) == 0);
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/install-load.bin", o_rdonly);
    CHECK(fd >= 0);

    apkrt::stall::reset_for_test();                   // the production default: no source registered
    apkrt::stall::set_timeout_ns(100);
    apkrt::stall::set_max_first_frame_ns(1'000'000);  // a high cap: the soft (progress) deadline governs here
    apkrt::stall::install_asset_work_source();        // the runtime's own wiring -- not the host, not graphics
    apkrt::stall::resumed(1'000);
    apkrt::stall::surface_created(1, 1'000);
    std::uint64_t now = 1'000;
    for (int i = 0; i < 5; ++i) {
        CHECK(read_text(fd, 1000).size() == 1000);    // a real asset read -> the installed source's value grows
        now += 90;                                    // < the 100 ns soft timeout since that growth
        CHECK(apkrt::stall::tick(now).empty());        // the installed source slides the deadline: not reported
    }
    now += 200;                                       // no more reads: past the soft timeout since the last growth
    CHECK(!apkrt::stall::tick(now).empty());          // the genuine no-first-frame stall is still reported
    apkrt::stall::set_work_source(nullptr);
    CHECK(call(nr_close, {unsigned_of(fd)}) == 0);
}

// ADR-0039 decision 3: every app runs as one app uid, 10100 (u0_a100), with the same number as its gid.
TEST(the_program_runs_as_the_app_uid) {
    constexpr std::uint64_t nr_getresuid = 148, nr_getresgid = 150, nr_getuid = 174, nr_geteuid = 175,
                            nr_getgid = 176, nr_getegid = 177;
    for (const auto number : {nr_getuid, nr_geteuid, nr_getgid, nr_getegid}) CHECK(call(number, {}) == 10100);
    for (const auto number : {nr_getresuid, nr_getresgid}) {
        std::uint32_t ids[3] = {1, 1, 1};
        CHECK(call(number, {address(&ids[0]), address(&ids[1]), address(&ids[2])}) == 0);
        CHECK(ids[0] == 10100 && ids[1] == 10100 && ids[2] == 10100);
    }
}

// ADR-0039 decision 3, with the owners Android 15 gives an app's files (the emulator, 2026-10-01): its code
// folder under /data/app is system's (1000), the rest of /data is the app's, external storage the app's with
// the group ext_data_rw (1078), a pipe the process's, and the rest root's.
TEST(files_belong_to_whom_android_15_gives_them) {
    Scratch scratch;
    for (const char *folder : {"code", "data", "storage", "system"}) {
        CHECK(::mkdir((scratch.host + "/" + folder).c_str(), 0755) == 0);
    }
    apkrt::vfs::mount("/data/app/~~AAAA/io.example-BBBB", scratch.host + "/code");
    apkrt::vfs::mount("/data/user/0/io.example", scratch.host + "/data");
    apkrt::vfs::mount("/storage/emulated/0/Android/data/io.example", scratch.host + "/storage");
    apkrt::vfs::mount("/system", scratch.host + "/system");
    const auto owner = [](const char *path) {  // "uid:gid"
        LinuxStat status{};
        CHECK(call(nr_newfstatat, {at_fdcwd, address(path), address(&status), 0}) == 0);
        return std::to_string(status.uid) + ":" + std::to_string(status.gid);
    };
    CHECK(owner("/data/app/~~AAAA/io.example-BBBB") == "1000:1000");
    CHECK(owner("/data/user/0/io.example") == "10100:10100");
    CHECK(owner("/data/local/tmp") == "10100:10100");
    CHECK(owner("/storage/emulated/0/Android/data/io.example") == "10100:1078");
    CHECK(owner("/system") == "0:0");
    CHECK(owner("/dev/null") == "0:0");

    // fstat finds the owner by the descriptor's file; a pipe belongs to the process, the files of /proc/self as
    // task_dump_owner gives them: root's while the process is not dumpable (an app's start), the process's after.
    const auto fd = open_guest(at_fdcwd, "/data/user/0/io.example/new", o_creat | o_wronly, 0600);
    LinuxStat status{};
    CHECK(call(nr_fstat, {unsigned_of(fd), address(&status)}) == 0 && status.uid == 10100 && status.gid == 10100);
    call(nr_close, {unsigned_of(fd)});
    const auto code = open_guest(at_fdcwd, "/data/app/~~AAAA/io.example-BBBB", o_rdonly | o_directory);
    CHECK(call(nr_fstat, {unsigned_of(code), address(&status)}) == 0 && status.uid == 1000 && status.gid == 1000);
    call(nr_close, {unsigned_of(code)});
    int ends[2];
    guest_pipe(ends);
    CHECK(call(nr_fstat, {unsigned_of(ends[0]), address(&status)}) == 0 && status.uid == 10100 &&
          status.gid == 10100);
    for (const int end : ends) call(nr_close, {unsigned_of(end)});
    const auto proc = open_guest(at_fdcwd, "/proc/self/stat", o_rdonly);
    CHECK(call(nr_fstat, {unsigned_of(proc), address(&status)}) == 0 && status.uid == 0 && status.gid == 0);
    CHECK(call(nr_prctl, {4, 1, 0, 0, 0}) == 0);  // PR_SET_DUMPABLE 1
    CHECK(call(nr_fstat, {unsigned_of(proc), address(&status)}) == 0 && status.uid == 10100 && status.gid == 10100);
    CHECK(call(nr_prctl, {4, 0, 0, 0, 0}) == 0);
    call(nr_close, {unsigned_of(proc)});
}

// ADR-0039 decision 3: access() checks reading, writing and executing for the app uid and gid against the mode
// bits of the owner and group that stat reports, as Linux's generic_permission does; AT_EACCESS answers the same,
// since the effective ids are the real ones. So an app's base.apk, system's with 0644 on Android 15 (the
// emulator, 2026-10-01), is not writable to the app, which ART asks before it opens the app's dex.
TEST(access_checks_the_mode_bits_of_the_owner_stat_reports) {
    Scratch scratch;
    for (const char *folder : {"code", "data", "system"}) {
        CHECK(::mkdir((scratch.host + "/" + folder).c_str(), 0755) == 0);
    }
    for (const auto &[name, mode] : {std::pair{"code/base.apk", 0644}, std::pair{"data/own", 0600},
                                     std::pair{"system/tool", 0755}, std::pair{"system/shared", 0666}}) {
        const auto file = scratch.host + "/" + name;
        CHECK(::close(::open(file.c_str(), O_CREAT | O_WRONLY, 0600)) == 0 &&
              ::chmod(file.c_str(), static_cast<mode_t>(mode)) == 0);
    }
    apkrt::vfs::mount("/data/app/~~AAAA/io.example-BBBB", scratch.host + "/code");
    apkrt::vfs::mount("/data/user/0/io.example", scratch.host + "/data");
    apkrt::vfs::mount("/mnt", scratch.host + "/system");  // root's, off the read-only partitions
    constexpr std::uint64_t r_ok = 4, w_ok = 2, x_ok = 1, at_eaccess = 0x200;
    const auto access = [](const char *path, std::uint64_t mode, std::uint64_t flags = 0) {
        return call(nr_faccessat2, {at_fdcwd, address(path), mode, flags});
    };
    // System's code: the others' bits.
    CHECK(access("/data/app/~~AAAA/io.example-BBBB/base.apk", 0 /* F_OK */) == 0);
    CHECK(access("/data/app/~~AAAA/io.example-BBBB/base.apk", r_ok) == 0);
    CHECK(access("/data/app/~~AAAA/io.example-BBBB/base.apk", w_ok) == -eacces);
    CHECK(access("/data/app/~~AAAA/io.example-BBBB/base.apk", w_ok, at_eaccess) == -eacces);
    CHECK(call(nr_faccessat, {at_fdcwd, address("/data/app/~~AAAA/io.example-BBBB/base.apk"), w_ok}) == -eacces);
    CHECK(access("/data/app/~~AAAA/io.example-BBBB", r_ok | x_ok) == 0);
    CHECK(access("/data/app/~~AAAA/io.example-BBBB", w_ok) == -eacces);
    // The app's own files: the owner's bits.
    CHECK(access("/data/user/0/io.example", r_ok | w_ok | x_ok) == 0);
    CHECK(access("/data/user/0/io.example/own", r_ok | w_ok) == 0);
    CHECK(access("/data/user/0/io.example/own", x_ok) == -eacces);
    // Root's: the others' bits.
    CHECK(access("/mnt/tool", r_ok | x_ok) == 0);
    CHECK(access("/mnt/tool", w_ok) == -eacces);
    CHECK(access("/mnt/shared", r_ok | w_ok) == 0);
    CHECK(access("/mnt/missing", 0) == -enoent);
    // A path relative to a directory descriptor has the owner stat reports for it as well.
    const auto code = open_guest(at_fdcwd, "/data/app/~~AAAA/io.example-BBBB", o_rdonly | o_directory);
    CHECK(call(nr_faccessat, {unsigned_of(code), address("base.apk"), r_ok}) == 0);
    CHECK(call(nr_faccessat, {unsigned_of(code), address("base.apk"), w_ok}) == -eacces);
    call(nr_close, {unsigned_of(code)});
}

// ADR-0039 decision 3, the calls that change a file or a folder's entries: the host's files all belong to the app's
// process, so the owners stat reports decide before the host, with Android 15's answers to an app (owner-rules-test
// on the emulator, 2026-10-05). The app's code, system's, refuses every change with EACCES; a hard link is EACCES, and
// EXDEV between mounts, as a rename is; the app's own folders take every other change.
constexpr std::uint64_t nr_linkat = 37, nr_truncate = 45, nr_fchmod = 52, nr_fchmodat = 53, nr_fchownat = 54,
                        nr_fchown = 55;
constexpr std::int64_t exdev = 18;
constexpr std::uint64_t unchanged_id = 0xffff'ffff;

/// The app's code with base.apk 0644 in a 0755 folder, as on Android 15, its data folder and its external files folder
/// in a scratch folder, each mounted on its own, as GuestStart mounts them. The host's own checks would let the app's
/// process write base.apk: only the owner rules refuse it (c5's 0444 aside).
struct Install : Scratch {
    const std::string code = "/data/app/~~AAAA/io.example-BBBB", apk = code + "/base.apk",
                      data = "/data/user/0/io.example", external = "/storage/emulated/0/Android/data/io.example";

    Install() {
        for (const char *folder : {"code", "data", "external"}) {
            CHECK(::mkdir((host + "/" + folder).c_str(), 0755) == 0);
        }
        CHECK(::close(::open((host + "/code/base.apk").c_str(), O_CREAT | O_WRONLY, 0644)) == 0);
        apkrt::vfs::mount(code, host + "/code");
        apkrt::vfs::mount(data, host + "/data");
        apkrt::vfs::mount(external, host + "/external");
    }

    /// Whether the scratch folder holds `name`, a path below it.
    bool has(const std::string &name) const {
        struct stat status;
        return ::lstat((host + "/" + name).c_str(), &status) == 0;
    }
};

std::uint64_t at(const std::string &path) {
    return address(path.c_str());
}

TEST(the_apps_code_refuses_every_change_as_on_android_15) {
    Install install;
    const auto &code = install.code, &apk = install.apk;
    const struct {
        std::int64_t seconds, nanoseconds;
    } times[2] = {{1'000'000'000, 0}, {1'000'000'000, 0}};
    CHECK(call(nr_fchmodat, {at_fdcwd, at(apk), 0644}) == -eacces);
    CHECK(call(nr_fchmodat, {at_fdcwd, at(code), 0775}) == -eacces);
    CHECK(call(nr_fchownat, {at_fdcwd, at(apk), 10100, 10100, 0}) == -eacces);
    CHECK(call(nr_utimensat, {at_fdcwd, at(apk), address(times), 0}) == -eacces);
    CHECK(call(nr_utimensat, {at_fdcwd, at(apk), 0, 0}) == -eacces);  // the current time: no write permission either
    CHECK(open_guest(at_fdcwd, apk.c_str(), o_wronly) == -eacces);
    CHECK(open_guest(at_fdcwd, apk.c_str(), o_rdonly | o_trunc) == -eacces);
    CHECK(call(nr_truncate, {at(apk), 0}) == -eacces);
    CHECK(open_guest(at_fdcwd, (code + "/new").c_str(), o_creat | o_wronly, 0600) == -eacces);
    CHECK(call(nr_mkdirat, {at_fdcwd, at(code + "/folder"), 0700}) == -eacces);
    CHECK(call(nr_symlinkat, {at(apk), at_fdcwd, at(code + "/symlink")}) == -eacces);
    CHECK(call(nr_renameat2, {at_fdcwd, at(apk), at_fdcwd, at(code + "/moved.apk"), 0}) == -eacces);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(apk), 0}) == -eacces);
    CHECK(call(nr_linkat, {at_fdcwd, at(apk), at_fdcwd, at(code + "/linked.apk"), 0}) == -eacces);
    // Out of the code's mount, EXDEV comes before any permission.
    CHECK(call(nr_renameat2, {at_fdcwd, at(apk), at_fdcwd, at(install.data + "/moved.apk"), 0}) == -exdev);
    CHECK(call(nr_linkat, {at_fdcwd, at(apk), at_fdcwd, at(install.data + "/linked.apk"), 0}) == -exdev);
    // Through a descriptor as well.
    const auto fd = open_guest(at_fdcwd, apk.c_str(), o_rdonly);
    CHECK(fd >= 0);
    CHECK(call(nr_fchmod, {unsigned_of(fd), 0644}) == -eacces);
    CHECK(call(nr_fchown, {unsigned_of(fd), 10100, 10100}) == -eacces);
    CHECK(call(nr_utimensat, {unsigned_of(fd), 0, 0, 0}) == -eacces);
    call(nr_close, {unsigned_of(fd)});
    // Linux's lookups answer first: ENOENT for a missing file, EEXIST for a present one.
    CHECK(call(nr_unlinkat, {at_fdcwd, at(code + "/missing"), 0}) == -enoent);
    CHECK(call(nr_fchmodat, {at_fdcwd, at(code + "/missing"), 0644}) == -enoent);
    CHECK(call(nr_mkdirat, {at_fdcwd, at(apk), 0700}) == -eexist);
    CHECK(call(nr_linkat, {at_fdcwd, at(code + "/missing"), at_fdcwd, at(code + "/x"), 0}) == -enoent);
    CHECK(call(nr_linkat, {at_fdcwd, at(apk), at_fdcwd, at(apk), 0}) == -eexist);
    // The host's file is as it was, and nothing came into the code folder or went out of it.
    struct stat status;
    CHECK(::stat((install.host + "/code/base.apk").c_str(), &status) == 0 && (status.st_mode & 07777) == 0644);
    for (const char *name : {"code/new", "code/folder", "code/symlink", "code/moved.apk", "code/linked.apk",
                             "data/moved.apk", "data/linked.apk"}) {
        CHECK(!install.has(name));
    }
}

TEST(the_apps_own_folders_take_every_change_but_a_hard_link) {
    Install install;
    const auto &data = install.data, &external = install.external;
    const auto own = data + "/own.txt";
    const struct {
        std::int64_t seconds, nanoseconds;
    } times[2] = {{1'000'000'000, 0}, {1'000'000'000, 0}};
    const auto fd = open_guest(at_fdcwd, own.c_str(), o_creat | o_rdwr, 0600);
    CHECK(fd >= 0);
    CHECK(call(nr_fchmod, {unsigned_of(fd), 0600}) == 0);
    call(nr_close, {unsigned_of(fd)});
    CHECK(call(nr_fchmodat, {at_fdcwd, at(own), 0640}) == 0);
    struct stat status;
    CHECK(::stat((install.host + "/data/own.txt").c_str(), &status) == 0 && (status.st_mode & 07777) == 0640);
    // chown: its own ids, which change nothing; another owner or group needs a capability the app lacks.
    CHECK(call(nr_fchownat, {at_fdcwd, at(own), 10100, 10100, 0}) == 0);
    CHECK(call(nr_fchownat, {at_fdcwd, at(own), unchanged_id, unchanged_id, 0}) == 0);
    CHECK(call(nr_fchownat, {at_fdcwd, at(own), 0, unchanged_id, 0}) == -eperm);
    CHECK(call(nr_fchownat, {at_fdcwd, at(own), unchanged_id, 1078, 0}) == -eperm);
    CHECK(call(nr_utimensat, {at_fdcwd, at(own), address(times), 0}) == 0);
    CHECK(::stat((install.host + "/data/own.txt").c_str(), &status) == 0 && status.st_mtime == 1'000'000'000);
    const auto again = open_guest(at_fdcwd, own.c_str(), o_wronly | o_trunc);
    CHECK(again >= 0);
    call(nr_close, {unsigned_of(again)});
    CHECK(call(nr_truncate, {at(own), 0}) == 0);
    CHECK(call(nr_symlinkat, {at(own), at_fdcwd, at(data + "/symlink")}) == 0);
    CHECK(call(nr_mkdirat, {at_fdcwd, at(data + "/folder"), 0700}) == 0);
    CHECK(call(nr_renameat2, {at_fdcwd, at(own), at_fdcwd, at(data + "/moved.txt"), 0}) == 0);
    // A hard link: EACCES within the folder, EXDEV to another mount, as for a rename.
    CHECK(call(nr_linkat, {at_fdcwd, at(data + "/moved.txt"), at_fdcwd, at(data + "/linked.txt"), 0}) == -eacces);
    CHECK(call(nr_linkat, {at_fdcwd, at(data + "/moved.txt"), at_fdcwd, at(external + "/linked.txt"), 0}) == -exdev);
    CHECK(call(nr_renameat2, {at_fdcwd, at(data + "/moved.txt"), at_fdcwd, at(external + "/moved.txt"), 0}) == -exdev);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(data + "/moved.txt"), 0}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(data + "/symlink"), 0}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(data + "/folder"), at_removedir}) == 0);
    CHECK(!install.has("data/linked.txt") && !install.has("external/linked.txt") && !install.has("data/moved.txt"));
    // The external files folder, the app's with the group ext_data_rw.
    const auto outside = external + "/own.txt";
    const auto created = open_guest(at_fdcwd, outside.c_str(), o_creat | o_wronly, 0660);
    CHECK(created >= 0);
    call(nr_close, {unsigned_of(created)});
    CHECK(call(nr_fchmodat, {at_fdcwd, at(outside), 0600}) == 0);
    CHECK(call(nr_renameat2, {at_fdcwd, at(outside), at_fdcwd, at(external + "/moved.txt"), 0}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(external + "/moved.txt"), 0}) == 0);
}

// On a host whose file system ignores case (the Mac's, so the Simulator's), /data/APP/... below a mount of /data is
// the same file as /data/app/...: the owners go by the folders without regard to case, so it is system's as well.
TEST(the_apps_mounted_folders_themselves_refuse_a_rename_or_a_removal) {
    // Linux's rename and rmdir check the write permission of the folder that holds the name (may_delete) before a
    // mount point's EBUSY, and rename's EXDEV compares those folders' mounts. The folders that hold an app's mounted
    // ones are system's (/data/data, /data/user_de/0, /data/app/~~<a>, Android/data), so Android 15 answers EACCES
    // (the contexts-test probe), where the runtime answered EXDEV and EINVAL.
    Install install;
    // The folders that hold them, as GuestStart's /data and the external storage's own mount give them.
    for (const char *folder : {"root", "root/data", "root/data/data", "root/data/app", "root/data/app/~~AAAA",
                               "storage", "storage/Android", "storage/Android/data"}) {
        CHECK(::mkdir((install.host + "/" + folder).c_str(), 0755) == 0);
    }
    apkrt::vfs::mount("/data", install.host + "/root/data");
    apkrt::vfs::mount("/storage/emulated/0", install.host + "/storage");
    for (const std::string &folder : {install.data, std::string("/data/data/io.example"), install.code,
                                      install.external}) {
        CHECK(call(nr_unlinkat, {at_fdcwd, at(folder), at_removedir}) == -eacces);
        CHECK(call(nr_renameat2, {at_fdcwd, at(folder), at_fdcwd, at(folder + "-moved"), 0}) == -eacces);
    }
    CHECK(call(nr_unlinkat, {at_fdcwd, at(install.apk), 0}) == -eacces);  // a mounted file's too, as before
    // A name moved onto one of them: the same check of the folder that holds it.
    CHECK(::close(::open((install.host + "/root/data/data/x").c_str(), O_CREAT | O_WRONLY, 0600)) == 0);
    CHECK(call(nr_renameat2, {at_fdcwd, at("/data/data/x"), at_fdcwd, at("/data/data/io.example"), 0}) == -eacces);
    CHECK(install.has("data") && install.has("code/base.apk") && install.has("external"));
    // The names inside still move and go as before.
    CHECK(::close(::open((install.host + "/data/a").c_str(), O_CREAT | O_WRONLY, 0600)) == 0);
    CHECK(call(nr_renameat2, {at_fdcwd, at(install.data + "/a"), at_fdcwd, at(install.data + "/b"), 0}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(install.data + "/b"), 0}) == 0);
}

TEST(the_apps_code_is_systems_in_any_case) {
    Scratch scratch;
    const auto code = scratch.host + "/data/app/~~AAAA/io.example-BBBB";
    CHECK(std::system(("mkdir -p '" + code + "'").c_str()) == 0);
    CHECK(::close(::open((code + "/base.apk").c_str(), O_CREAT | O_WRONLY, 0644)) == 0);
    apkrt::vfs::mount("/data", scratch.host + "/data");  // as apk-run's harness mounts /data
    const bool ignores_case = ::pathconf(scratch.host.c_str(), _PC_CASE_SENSITIVE) == 0;
    const auto other_case = std::string("/data/APP/~~AAAA/io.example-BBBB/base.apk");
    CHECK(call(nr_fchmodat, {at_fdcwd, at(other_case), 0666}) == (ignores_case ? -eacces : -enoent));
    LinuxStat status{};
    if (ignores_case) {
        CHECK(call(nr_newfstatat, {at_fdcwd, at(other_case), address(&status), 0}) == 0 && status.uid == 1000);
    }
    struct stat host{};
    CHECK(::stat((code + "/base.apk").c_str(), &host) == 0 && (host.st_mode & 07777) == 0644);
}

// /data/resource-cache, where Android 15's SystemUI and idmap2 leave Monet's overlays (ADR-0043 f), is system's: the
// folder 0771 and its files 0644, so the app reads and stats them and makes, removes, renames and writes nothing
// there, with Android's EACCES. Its mount comes after /data's, as the Mac's harness has it.
TEST(the_resource_cache_is_systems) {
    Scratch scratch;
    const auto cache = scratch.host + "/resource-cache";
    CHECK(std::system(("mkdir -p '" + cache + "' '" + scratch.host + "/data'").c_str()) == 0);
    const int made = ::open((cache + "/overlay.frro").c_str(), O_CREAT | O_WRONLY, 0644);
    CHECK(made >= 0 && ::write(made, "FRRO", 4) == 4);
    ::close(made);
    apkrt::vfs::mount("/data", scratch.host + "/data");
    apkrt::vfs::mount("/data/resource-cache", cache);
    const std::string folder = "/data/resource-cache", overlay = folder + "/overlay.frro";
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, at(folder), address(&status), 0}) == 0);
    CHECK(status.uid == 1000 && status.gid == 1000 && (status.mode & 07777) == 0771);
    CHECK(call(nr_newfstatat, {at_fdcwd, at(overlay), address(&status), 0}) == 0);
    CHECK(status.uid == 1000 && status.gid == 1000 && (status.mode & 07777) == 0644);
    const auto file = open_guest(at_fdcwd, overlay.c_str(), o_rdonly);
    CHECK(file >= 0 && read_text(file, 8) == "FRRO");
    call(nr_close, {unsigned_of(file)});
    CHECK(open_guest(at_fdcwd, overlay.c_str(), o_wronly) == -eacces);
    CHECK(open_guest(at_fdcwd, (folder + "/new.frro").c_str(), o_creat | o_wronly, 0600) == -eacces);
    CHECK(call(nr_mkdirat, {at_fdcwd, at(folder + "/new"), 0700}) == -eacces);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(overlay), 0}) == -eacces);
    CHECK(call(nr_renameat2, {at_fdcwd, at(overlay), at_fdcwd, at(folder + "/moved.frro"), 0}) == -eacces);
    CHECK(call(nr_fchmodat, {at_fdcwd, at(overlay), 0666}) == -eacces);
    struct stat host{};
    CHECK(::stat((cache + "/overlay.frro").c_str(), &host) == 0 && (host.st_mode & 07777) == 0644 && host.st_size == 4);
    CHECK(::access((cache + "/new.frro").c_str(), F_OK) != 0 && ::access((cache + "/new").c_str(), F_OK) != 0);
}

// ADR-0052: a guest's symlinks stay inside the guest's file system. Every host call starts at its mount's host folder
// with Darwin's RESOLVE_BENEATH, so a link or ".." that would leave the mount answers EACCES, whatever the host has
// there; a link inside its mount still works.
TEST(a_link_out_of_its_mount_leads_nowhere) {
    Install install;
    const auto &data = install.data;
    // A relative text, which the host would follow from the data folder's host folder into the code's.
    CHECK(call(nr_symlinkat, {at("../code"), at_fdcwd, at(data + "/escape")}) == 0);
    CHECK(call(nr_fchmodat, {at_fdcwd, at(data + "/escape/base.apk"), 0666}) == -eacces);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(data + "/escape/base.apk"), 0}) == -eacces);
    CHECK(open_guest(at_fdcwd, (data + "/escape/base.apk").c_str(), o_rdonly) == -eacces);
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, at(data + "/escape/base.apk"), address(&status), 0}) == -eacces);
    CHECK(call(nr_faccessat, {at_fdcwd, at(data + "/escape/base.apk"), 0}) == -eacces);
    // An absolute text, which the host would read as a host path.
    CHECK(call(nr_symlinkat, {at("/etc"), at_fdcwd, at(data + "/host-etc")}) == 0);
    CHECK(open_guest(at_fdcwd, (data + "/host-etc/hosts").c_str(), o_rdonly) == -eacces);
    // A directory descriptor leads no further: ".." out of the mount is a guest path no mount covers.
    const auto folder = open_guest(at_fdcwd, data.c_str(), o_rdonly | o_directory);
    CHECK(folder >= 0);
    CHECK(open_guest(unsigned_of(folder), "../code/base.apk", o_rdonly) == -enoent);
    CHECK(open_guest(unsigned_of(folder), "escape/base.apk", o_rdonly) == -eacces);
    call(nr_close, {unsigned_of(folder)});
    // A rename, the times and a new folder through it: refused as well.
    const auto own = open_guest(at_fdcwd, (data + "/own.txt").c_str(), o_creat | o_wronly, 0600);
    CHECK(own >= 0);
    call(nr_close, {unsigned_of(own)});
    CHECK(call(nr_renameat2, {at_fdcwd, at(data + "/own.txt"), at_fdcwd, at(data + "/escape/planted"), 0}) == -eacces);
    CHECK(call(nr_utimensat, {at_fdcwd, at(data + "/escape/base.apk"), 0, 0}) == -eacces);
    // Into another of the app's own mounts, where Linux would follow the link (ADR-0052's part 2): EACCES all the same.
    CHECK(call(nr_symlinkat, {at("../external"), at_fdcwd, at(data + "/to-external")}) == 0);
    CHECK(call(nr_mkdirat, {at_fdcwd, at(data + "/to-external/folder"), 0700}) == -eacces);
    CHECK(!install.has("code/planted") && !install.has("external/folder"));
    // The links themselves: their text, lstat, and unlink.
    char text[64] = {};
    CHECK(call(nr_readlinkat, {at_fdcwd, at(data + "/escape"), address(text), sizeof text}) == 7);
    CHECK(call(nr_newfstatat, {at_fdcwd, at(data + "/escape"), address(&status), at_symlink_nofollow}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(data + "/escape"), 0}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(data + "/host-etc"), 0}) == 0);
    // A link inside its mount.
    CHECK(call(nr_mkdirat, {at_fdcwd, at(data + "/folder"), 0700}) == 0);
    const auto file = open_guest(at_fdcwd, (data + "/folder/file").c_str(), o_creat | o_wronly, 0600);
    CHECK(file >= 0 && write_text(file, "inside") == 6);
    call(nr_close, {unsigned_of(file)});
    CHECK(call(nr_symlinkat, {at("folder/file"), at_fdcwd, at(data + "/inside")}) == 0);
    const auto again = open_guest(at_fdcwd, (data + "/inside").c_str(), o_rdonly);
    CHECK(again >= 0 && read_text(again, 16) == "inside");
    call(nr_close, {unsigned_of(again)});
    struct stat host{};
    CHECK(::stat((install.host + "/code/base.apk").c_str(), &host) == 0 && (host.st_mode & 07777) == 0644);
}

/// /data as one mount, as GuestStart's guest /data and apk-run's harness have it: the code folder with a JNI library,
/// /data/local/tmp, ART's dalvik-cache, and the app's data folder, which is a mount of its own.
struct WholeData : Scratch {
    const std::string code = "/data/app/~~AAAA/io.example-BBBB", data = "/data/user/0/io.example";

    WholeData() {
        CHECK(std::system(("cd '" + host + "' && mkdir -p data/app/~~AAAA/io.example-BBBB/lib/arm64 data/local/tmp "
                           "data/dalvik-cache/arm64 data/data data/user/0/io.example && touch "
                           "data/app/~~AAAA/io.example-BBBB/base.apk "
                           "data/app/~~AAAA/io.example-BBBB/lib/arm64/libfoo.so")
                              .c_str()) == 0);
        apkrt::vfs::reset();
        apkrt::vfs::mount("/data", host + "/data");
        apkrt::vfs::mount(data, host + "/data/user/0/io.example");
    }
};

// Review: inside one mount, a link planted where the app may write and pointing into the code folder
// must not let the app change the code. /data's own folders are system's, as on Android 15, so nothing is planted
// there, and the owner checks look at the folder or file the host call will touch, not at the path as written.
TEST(a_link_inside_one_mount_does_not_open_the_code) {
    WholeData whole;
    const auto &code = whole.code;
    // /data's own folders: system's, so no entry is made, renamed or removed there.
    CHECK(call(nr_symlinkat, {at("app/~~AAAA/io.example-BBBB/lib/arm64"), at_fdcwd, at("/data/evil")}) == -eacces);
    CHECK(call(nr_renameat2, {at_fdcwd, at("/data/app"), at_fdcwd, at("/data/appx"), 0}) == -eacces);
    CHECK(call(nr_mkdirat, {at_fdcwd, at("/data/user/0/other"), 0700}) == -eacces);
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, at("/data"), address(&status), 0}) == 0 && status.uid == 1000);
    // A link in a folder the app may write, into the code folder.
    const std::string evil = "/data/local/tmp/evil";
    CHECK(call(nr_symlinkat, {at("../../app/~~AAAA/io.example-BBBB/lib/arm64"), at_fdcwd, at(evil)}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, at(evil + "/libfoo.so"), 0}) == -eacces);
    CHECK(call(nr_renameat2, {at_fdcwd, at(evil + "/libfoo.so"), at_fdcwd, at("/data/local/tmp/moved.so"), 0}) ==
          -eacces);
    CHECK(open_guest(at_fdcwd, (evil + "/new.so").c_str(), o_creat | o_wronly, 0600) == -eacces);
    CHECK(call(nr_mkdirat, {at_fdcwd, at(evil + "/folder"), 0700}) == -eacces);
    CHECK(call(nr_fchmodat, {at_fdcwd, at(evil + "/libfoo.so"), 0666}) == -eacces);
    CHECK(open_guest(at_fdcwd, (evil + "/libfoo.so").c_str(), o_wronly) == -eacces);
    // The link itself is the app's to remove.
    CHECK(call(nr_unlinkat, {at_fdcwd, at(evil), 0}) == 0);
    struct stat host{};
    CHECK(::stat((whole.host + "/data" + code.substr(5) + "/lib/arm64/libfoo.so").c_str(), &host) == 0);
}

// The native libraries PackageManager extracts and their folders lib and lib/<abi>: system's with 0755, as
// NativeLibraryHelper makes them (elf-self-parse-test's library line on the emulator, 2026-12-13), whatever the host's
// modes; the code folder's other files keep theirs, and the app writes none of them.
TEST(an_apps_extracted_libraries_are_systems_with_0755) {
    WholeData whole;
    const std::string code = whole.code, host = whole.host + "/data" + whole.code.substr(5);
    CHECK(std::system(("chmod 0444 '" + host + "/lib/arm64/libfoo.so' && chmod 0644 '" + host + "/base.apk' && " +
                       "chmod 0700 '" + host + "/lib/arm64' '" + host + "/lib'")
                          .c_str()) == 0);
    for (const std::string &path : {code + "/lib", code + "/lib/arm64", code + "/lib/arm64/libfoo.so"}) {
        LinuxStat status{};
        CHECK(call(nr_newfstatat, {at_fdcwd, at(path), address(&status), 0}) == 0);
        CHECK(status.uid == 1000 && status.gid == 1000 && (status.mode & 07777) == 0755);
    }
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, at(code + "/base.apk"), address(&status), 0}) == 0);
    CHECK(status.uid == 1000 && status.gid == 1000 && (status.mode & 07777) == 0644);
    CHECK(open_guest(at_fdcwd, (code + "/lib/arm64/libfoo.so").c_str(), o_wronly) == -eacces);
}

// The APKs in an app's code folder, base.apk and a set's split APKs: system's with 0644, as PackageInstallerSession
// writes them (env-probe-test's base.apk line on the emulator, 2026-12-17), also where each is a mount of its own over
// a read-only host file, as an app's start mounts the imported APKs; stat and fstat alike.
TEST(an_apps_apks_are_systems_with_0644) {
    WholeData whole;
    const std::string code = whole.code, imported = whole.host + "/imported";
    CHECK(std::system(("mkdir -p '" + imported + "' && touch '" + imported + "/base.apk' '" + imported +
                       "/split_config.xxhdpi.apk' && chmod 0444 '" + imported + "/base.apk' && chmod 0400 '" +
                       imported + "/split_config.xxhdpi.apk'")
                          .c_str()) == 0);
    apkrt::vfs::mount(code + "/base.apk", imported + "/base.apk");
    apkrt::vfs::mount(code + "/split_config.xxhdpi.apk", imported + "/split_config.xxhdpi.apk");
    for (const std::string &path : {code + "/base.apk", code + "/split_config.xxhdpi.apk"}) {
        LinuxStat status{};
        CHECK(call(nr_newfstatat, {at_fdcwd, at(path), address(&status), 0}) == 0);
        CHECK(status.uid == 1000 && status.gid == 1000 && status.mode == 0100644);
    }
    const auto fd = open_guest(at_fdcwd, (code + "/base.apk").c_str(), o_rdonly);
    CHECK(fd >= 0);
    LinuxStat status{};
    CHECK(call(nr_fstat, {unsigned_of(fd), address(&status)}) == 0 && status.mode == 0100644);
    call(nr_close, {unsigned_of(fd)});
}

// An app's device protected data, which ContextImpl's createDeviceProtectedStorageContext names: Android 15's zygote
// mounts a tmpfs on /data/user_de, root's with 0751, and makes /data/user_de/0 the same (app data isolation,
// com_android_internal_os_Zygote.cpp), so that the app sees its own folder there, a mount of its own as GuestStart
// mounts it, and makes nothing beside it, with Android's EACCES.
TEST(the_device_protected_data_lies_in_roots_folders) {
    WholeData whole;
    const std::string own = "/data/user_de/0/io.example";
    CHECK(std::system(("mkdir -p '" + whole.host + "/data" + own.substr(5) + "'").c_str()) == 0);
    apkrt::vfs::mount(own, whole.host + "/data" + own.substr(5));
    LinuxStat status{};
    for (const char *folder : {"/data/user_de", "/data/user_de/0"}) {
        CHECK(call(nr_newfstatat, {at_fdcwd, at(folder), address(&status), 0}) == 0);
        CHECK(status.uid == 0 && status.gid == 0 && (status.mode & 07777) == 0751);
    }
    CHECK(call(nr_mkdirat, {at_fdcwd, at("/data/user_de/0/other"), 0700}) == -eacces);
    CHECK(call(nr_mkdirat, {at_fdcwd, at("/data/user_de/1"), 0700}) == -eacces);
    // The app's own folder is the app's, and takes what it makes.
    CHECK(call(nr_newfstatat, {at_fdcwd, at(own), address(&status), 0}) == 0);
    CHECK(status.uid == 10100 && status.gid == 10100);
    CHECK(call(nr_mkdirat, {at_fdcwd, at(own + "/shared_prefs"), 0771}) == 0);
}

// ADR-0052's change: iOS's sandbox lets an app open /dev/urandom but not read /dev (the iPhone's device suite,
// 2026-10-06), so a mounted file, a device or base.apk, is reached by its host path from the mount table, with no
// folder held open and no guest text after it: nothing lies below a file (ENOTDIR), and its folder is not the app's
// to change. A folder of mode 0100, which the app may search but not read, stands for /dev; mounted itself, it stays
// shut, as a mounted folder needs its descriptor for RESOLVE_BENEATH.
TEST(a_mounted_file_needs_no_folder_the_app_may_read) {
    Scratch scratch;
    const std::string sealed = scratch.host + "/sealed";
    CHECK(::mkdir(sealed.c_str(), 0700) == 0);
    const int device = ::open((sealed + "/device").c_str(), O_CREAT | O_WRONLY, 0644);
    CHECK(device >= 0 && ::write(device, "random", 6) == 6 && ::close(device) == 0);
    CHECK(::chmod(sealed.c_str(), 0100) == 0);
    apkrt::vfs::mount("/dev/sealed", sealed + "/device");
    apkrt::vfs::mount("/sealed", sealed);
    // What bionic's arc4random and an app do with a device.
    CHECK(call(nr_faccessat, {at_fdcwd, at("/dev/sealed"), 4 /* R_OK */}) == 0);
    const auto fd = open_guest(at_fdcwd, "/dev/sealed", o_rdonly);
    CHECK(fd >= 0 && read_text(fd, 16) == "random");
    call(nr_close, {unsigned_of(fd)});
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, at("/dev/sealed"), address(&status), 0}) == 0 && status.size == 6);
    std::int64_t file_system[15] = {};  // Linux's struct statfs
    CHECK(call(nr_statfs, {at("/dev/sealed"), address(file_system)}) == 0);
    // Nothing lies below it, and neither it nor its folder is the app's to change.
    CHECK(open_guest(at_fdcwd, "/dev/sealed/x", o_rdonly) == -enotdir);
    CHECK(call(nr_faccessat, {at_fdcwd, at("/dev/sealed/"), 0}) == -enotdir);
    CHECK(call(nr_mkdirat, {at_fdcwd, at("/dev/sealed/x"), 0700}) == -enotdir);
    CHECK(call(nr_chdir, {at("/dev/sealed")}) == -enotdir);
    CHECK(call(nr_mkdirat, {at_fdcwd, at("/dev/sealed"), 0700}) == -eexist);
    char text[16] = {};
    CHECK(call(nr_readlinkat, {at_fdcwd, at("/dev/sealed"), address(text), sizeof text}) == -einval);
    CHECK(call(nr_fchmodat, {at_fdcwd, at("/dev/sealed"), 0666}) == -eacces);
    CHECK(call(nr_unlinkat, {at_fdcwd, at("/dev/sealed"), 0}) == -eacces);
    CHECK(call(nr_renameat2, {at_fdcwd, at("/data/local/tmp/missing"), at_fdcwd, at("/dev/sealed"), 0}) == -enoent);
    // The folder mount stays shut.
    CHECK(call(nr_faccessat, {at_fdcwd, at("/sealed/device"), 0}) == -enoent);
    CHECK(::chmod(sealed.c_str(), 0700) == 0);
}

// ADR-0052's later step: Android 15 mounts the system's partitions read-only, so every change there answers EROFS, in
// Linux's order: after EEXIST for a name that is there, after EXDEV across mounts and after EISDIR for a folder opened
// for writing; before ENOENT where Linux checks the mount before the last name (unlink, rmdir, rename); before any
// permission (owner-rules-test's system and apex lines on the emulator, 2026-10-06).
struct System : Install {
    const std::string file = "/system/etc/public.libraries.txt", apex_file = "/apex/com.android.art/javalib/core-oj.jar";

    System() {
        CHECK(std::system(("mkdir -p '" + host + "/system/etc' '" + host + "/apex/com.android.art/javalib'").c_str()) ==
              0);
        for (const char *name : {"/system/etc/public.libraries.txt", "/apex/com.android.art/javalib/core-oj.jar"}) {
            CHECK(::close(::open((host + name).c_str(), O_CREAT | O_WRONLY, 0644)) == 0);
        }
        apkrt::vfs::mount("/system", host + "/system");
        apkrt::vfs::mount("/apex", host + "/apex");
    }
};

TEST(the_systems_partitions_answer_erofs_as_on_android_15) {
    constexpr std::int64_t erofs = 30;
    constexpr std::uint64_t w_ok = 2, r_ok = 4, utime_omit = (1UL << 30) - 2;
    System system;
    const struct {
        std::int64_t seconds, nanoseconds;
    } times[2] = {{1'000'000'000, 0}, {1'000'000'000, 0}},
      omitted[2] = {{0, static_cast<std::int64_t>(utime_omit)}, {0, static_cast<std::int64_t>(utime_omit)}};
    for (const auto &[folder, file] : {std::pair<std::string, std::string>{"/system/etc", system.file},
                                       std::pair<std::string, std::string>{"/apex/com.android.art/javalib",
                                                                           system.apex_file}}) {
        CHECK(open_guest(at_fdcwd, file.c_str(), o_wronly) == -erofs);
        CHECK(open_guest(at_fdcwd, file.c_str(), o_rdonly | o_trunc) == -erofs);
        CHECK(open_guest(at_fdcwd, (folder + "/new").c_str(), o_creat | o_wronly, 0600) == -erofs);
        CHECK(open_guest(at_fdcwd, file.c_str(), o_creat | o_excl | o_wronly, 0600) == -eexist);
        CHECK(open_guest(at_fdcwd, folder.c_str(), o_wronly) == -eisdir);
        CHECK(open_guest(at_fdcwd, (folder + "/missing/new").c_str(), o_creat | o_wronly, 0600) == -enoent);
        const auto created = open_guest(at_fdcwd, file.c_str(), o_creat | o_rdonly, 0600);  // reads only: no write
        CHECK(created >= 0);
        call(nr_close, {unsigned_of(created)});
        CHECK(call(nr_faccessat, {at_fdcwd, at(file), w_ok, 0}) == -erofs);
        CHECK(call(nr_faccessat, {at_fdcwd, at(file), r_ok, 0}) == 0);
        CHECK(call(nr_fchmodat, {at_fdcwd, at(file), 0644}) == -erofs);
        CHECK(call(nr_fchmodat, {at_fdcwd, at(folder + "/missing"), 0644}) == -enoent);
        CHECK(call(nr_fchownat, {at_fdcwd, at(file), 10100, 10100, 0}) == -erofs);
        CHECK(call(nr_utimensat, {at_fdcwd, at(file), address(times), 0}) == -erofs);
        CHECK(call(nr_utimensat, {at_fdcwd, at(file), address(omitted), 0}) == 0);  // nothing to change
        CHECK(call(nr_truncate, {at(file), 0}) == -erofs);
        CHECK(call(nr_truncate, {at(folder), 0}) == -eisdir);
        CHECK(call(nr_mkdirat, {at_fdcwd, at(folder + "/new"), 0700}) == -erofs);
        CHECK(call(nr_mkdirat, {at_fdcwd, at(folder), 0700}) == -eexist);
        CHECK(call(nr_mkdirat, {at_fdcwd, at(folder + "/missing/new"), 0700}) == -enoent);
        CHECK(call(nr_symlinkat, {at(file), at_fdcwd, at(folder + "/symlink")}) == -erofs);
        CHECK(call(nr_symlinkat, {at(file), at_fdcwd, at(file)}) == -eexist);
        CHECK(call(nr_linkat, {at_fdcwd, at(file), at_fdcwd, at(folder + "/link"), 0}) == -erofs);
        CHECK(call(nr_linkat, {at_fdcwd, at(file), at_fdcwd, at(system.data + "/link"), 0}) == -exdev);
        CHECK(call(nr_linkat, {at_fdcwd, at(folder + "/missing"), at_fdcwd, at(folder + "/link"), 0}) == -enoent);
        CHECK(call(nr_renameat2, {at_fdcwd, at(folder + "/missing"), at_fdcwd, at(folder + "/moved"), 0}) == -erofs);
        CHECK(call(nr_renameat2, {at_fdcwd, at(file), at_fdcwd, at(system.data + "/moved"), 0}) == -exdev);
        CHECK(call(nr_unlinkat, {at_fdcwd, at(folder + "/missing"), 0}) == -erofs);
        CHECK(call(nr_unlinkat, {at_fdcwd, at(file), 0}) == -erofs);
        CHECK(call(nr_unlinkat, {at_fdcwd, at(folder), at_removedir}) == -erofs);
        // Through a descriptor as well.
        const auto fd = open_guest(at_fdcwd, file.c_str(), o_rdonly);
        CHECK(fd >= 0);
        CHECK(call(nr_fchmod, {unsigned_of(fd), 0644}) == -erofs);
        CHECK(call(nr_fchown, {unsigned_of(fd), 10100, 10100}) == -erofs);
        CHECK(call(nr_utimensat, {unsigned_of(fd), 0, 0, 0}) == -erofs);
        call(nr_close, {unsigned_of(fd)});
        // statfs says so, as Linux's ST_RDONLY.
        struct {
            std::int64_t type, block_size, blocks, free, available, files, free_files;
            std::int32_t fsid[2];
            std::int64_t name_length, fragment_size, flags, spare[4];
        } linux_statfs{};
        CHECK(call(nr_statfs, {at(folder), address(&linux_statfs)}) == 0 && (linux_statfs.flags & 1) != 0);
        constexpr std::uint64_t nr_fstatfs = 44;
        linux_statfs.flags = 0;
        const auto opened = open_guest(at_fdcwd, folder.c_str(), o_rdonly | o_directory);
        CHECK(call(nr_fstatfs, {unsigned_of(opened), address(&linux_statfs)}) == 0 && (linux_statfs.flags & 1) != 0);
        call(nr_close, {unsigned_of(opened)});
    }
    // Between two partitions, as fs/namei.c orders it: link takes the new folder's mount before EXDEV (filename_create),
    // rename checks EXDEV first (do_renameat2).
    CHECK(call(nr_linkat, {at_fdcwd, at(system.file), at_fdcwd, at("/apex/com.android.art/javalib/link"), 0}) == -erofs);
    CHECK(call(nr_renameat2, {at_fdcwd, at(system.file), at_fdcwd, at("/apex/com.android.art/javalib/moved"), 0}) ==
          -exdev);
    // /apex itself is not an APEX: root's folder refuses with EACCES. /data stays writable.
    CHECK(call(nr_mkdirat, {at_fdcwd, at("/apex/new"), 0700}) == -eacces);
    struct {
        std::int64_t type, block_size, blocks, free, available, files, free_files;
        std::int32_t fsid[2];
        std::int64_t name_length, fragment_size, flags, spare[4];
    } data_statfs{};
    CHECK(call(nr_statfs, {at(system.data), address(&data_statfs)}) == 0 && (data_statfs.flags & 1) == 0);
    // Nothing came into the partitions, and their files are as they were.
    for (const char *name : {"system/etc/new", "system/etc/symlink", "system/etc/link", "system/etc/moved",
                             "apex/com.android.art/javalib/new", "apex/new", "data/link", "data/moved"}) {
        CHECK(!system.has(name));
    }
    struct stat status;
    CHECK(::stat((system.host + "/system/etc/public.libraries.txt").c_str(), &status) == 0 &&
          (status.st_mode & 07777) == 0644 && status.st_mtime != 1'000'000'000);
}

// An APEX's owners as soong's buildCannedFsConfig gives its image, which Android 15 mounts at /apex/<name>
// (elf-self-parse-test's library lines on the emulator, 2026-12-13): the image's root system's with 0755, its files
// system's with 0644, its folders and what lies below bin root's with the group shell and 0755, a file of /apex
// itself root's; whatever the host's modes, for stat, for fstat and for the permission checks.
TEST(an_apexs_files_are_systems_and_its_folders_roots_as_soong_makes_them) {
    constexpr std::uint64_t x_ok = 1;
    System system;
    const std::string image = system.host + "/apex/com.android.art", list = system.host + "/apex/apex-info-list.xml";
    CHECK(std::system(("mkdir -p '" + image + "/lib64' '" + image + "/bin' && touch '" + image + "/lib64/libart.so' '" +
                       image + "/bin/dalvikvm' '" + list + "' && chmod 0444 '" + image + "/lib64/libart.so' && " +
                       "chmod 0700 '" + image + "/bin/dalvikvm' '" + image + "/lib64' && chmod 0640 '" + list + "'")
                          .c_str()) == 0);
    const struct {
        const char *path;
        std::uint32_t uid, gid, mode;
    } expected[] = {
        {"/apex/com.android.art", 1000, 1000, 040755},
        {"/apex/com.android.art/lib64", 0, 2000, 040755},
        {"/apex/com.android.art/lib64/libart.so", 1000, 1000, 0100644},
        {"/apex/com.android.art/javalib/core-oj.jar", 1000, 1000, 0100644},
        {"/apex/com.android.art/bin", 0, 2000, 040755},
        {"/apex/com.android.art/bin/dalvikvm", 0, 2000, 0100755},
        {"/apex/apex-info-list.xml", 0, 0, 0100640},
    };
    for (const auto &entry : expected) {
        LinuxStat status{};
        CHECK(call(nr_newfstatat, {at_fdcwd, at(entry.path), address(&status), 0}) == 0);
        CHECK(status.uid == entry.uid && status.gid == entry.gid && status.mode == entry.mode);
    }
    const auto fd = open_guest(at_fdcwd, "/apex/com.android.art/lib64/libart.so", o_rdonly);
    CHECK(fd >= 0);
    LinuxStat status{};
    CHECK(call(nr_fstat, {unsigned_of(fd), address(&status)}) == 0 && status.uid == 1000 && status.mode == 0100644);
    call(nr_close, {unsigned_of(fd)});
    CHECK(call(nr_faccessat, {at_fdcwd, at("/apex/com.android.art/bin/dalvikvm"), x_ok, 0}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, at("/apex/com.android.art/lib64/libart.so"), x_ok, 0}) == -eacces);
}

TEST(relative_paths_start_at_the_working_directory_or_a_directory_fd) {
    Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "b.txt", o_creat | o_rdwr, 0600);
    CHECK(fd >= 0 && write_text(fd, "b") == 1);
    CHECK(scratch.contents("b.txt") == "b");
    CHECK(call(nr_mkdirat, {at_fdcwd, address("sub"), 0755}) == 0);
    const auto directory = open_guest(at_fdcwd, "./sub/../sub", o_rdonly | o_directory);
    CHECK(directory >= 0);
    const auto inner = open_guest(unsigned_of(directory), "c.txt", o_creat | o_wronly, 0600);
    CHECK(inner >= 0 && write_text(inner, "c") == 1);
    CHECK(scratch.contents("sub/c.txt") == "c");
    for (const auto open_fd : {fd, directory, inner}) call(nr_close, {unsigned_of(open_fd)});
}

TEST(open_reports_linux_errors) {
    Scratch scratch;
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "file", o_creat | o_wronly, 0600))});
    call(nr_mkdirat, {at_fdcwd, address("directory"), 0700});
    CHECK(open_guest(at_fdcwd, "missing", o_rdonly) == -enoent);
    CHECK(open_guest(at_fdcwd, "file", o_creat | o_excl | o_wronly, 0600) == -eexist);
    CHECK(open_guest(at_fdcwd, "file", o_rdonly | o_directory) == -enotdir);
    CHECK(open_guest(at_fdcwd, "file/below", o_rdonly) == -enotdir);
    CHECK(open_guest(at_fdcwd, "directory", o_wronly) == -eisdir);
    CHECK(open_guest(at_fdcwd, "/data/local/elsewhere", o_rdonly) == -enoent);
    CHECK(call(nr_mkdirat, {at_fdcwd, address("directory"), 0700}) == -eexist);
}

TEST(open_translates_the_linux_flags) {
    Scratch scratch;
    const auto first = open_guest(at_fdcwd, "log", o_creat | o_wronly, 0600);
    CHECK(write_text(first, "ab") == 2);
    const auto appending = open_guest(at_fdcwd, "log", o_wronly | o_append | o_cloexec);
    CHECK(write_text(first, "") == 0);
    CHECK(call(nr_lseek, {unsigned_of(appending), 0, 0}) == 0);
    CHECK(write_text(appending, "cd") == 2);  // at the end all the same
    CHECK(scratch.contents("log") == "abcd");
    CHECK(call(nr_fcntl, {unsigned_of(appending), 1 /* F_GETFD */}) == 1);
    CHECK(call(nr_fcntl, {unsigned_of(first), 1 /* F_GETFD */}) == 0);
    // With O_LARGEFILE (0400000), which a 64-bit kernel's openat adds.
    CHECK(call(nr_fcntl, {unsigned_of(appending), 3 /* F_GETFL */}) ==
          static_cast<std::int64_t>(o_wronly | o_append | 0400000));
    const auto truncating = open_guest(at_fdcwd, "log", o_wronly | o_trunc);
    CHECK(scratch.contents("log").empty());
    for (const auto fd : {first, appending, truncating}) call(nr_close, {unsigned_of(fd)});
}

TEST(offsets_and_vectors_work_like_linux) {
    Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "digits", o_creat | o_rdwr, 0600);
    CHECK(write_text(fd, "0123456789") == 10);
    CHECK(call(nr_lseek, {unsigned_of(fd), 3, 0 /* SEEK_SET */}) == 3);
    CHECK(read_text(fd, 2) == "34");
    CHECK(call(nr_lseek, {unsigned_of(fd), 0, 1 /* SEEK_CUR */}) == 5);
    CHECK(call(nr_lseek, {unsigned_of(fd), unsigned_of(-1), 2 /* SEEK_END */}) == 9);
    CHECK(call(nr_lseek, {unsigned_of(fd), unsigned_of(-20), 1}) == -einval);
    CHECK(call(nr_lseek, {unsigned_of(fd), 0, 3 /* SEEK_DATA */}) == 0);
    CHECK(call(nr_lseek, {unsigned_of(fd), 0, 4 /* SEEK_HOLE */}) == 10);

    char three[3];
    CHECK(call(nr_pread64, {unsigned_of(fd), address(three), 3, 7}) == 3 && std::memcmp(three, "789", 3) == 0);
    CHECK(call(nr_lseek, {unsigned_of(fd), 0, 1}) == 10);  // pread leaves the offset where SEEK_HOLE put it
    CHECK(call(nr_pwrite64, {unsigned_of(fd), address("xy"), 2, 0}) == 2);
    CHECK(scratch.contents("digits") == "xy23456789");

    char first[4] = {}, second[6] = {};
    const iovec parts[] = {{first, sizeof first}, {second, sizeof second}};
    CHECK(call(nr_lseek, {unsigned_of(fd), 0, 0}) == 0);
    CHECK(call(nr_readv, {unsigned_of(fd), address(parts), 2}) == 10);
    CHECK(std::memcmp(first, "xy23", 4) == 0 && std::memcmp(second, "456789", 6) == 0);
    const iovec out[] = {{const_cast<char *>("A"), 1}, {const_cast<char *>("BC"), 2}};
    CHECK(call(nr_writev, {unsigned_of(fd), address(out), 2}) == 3);
    CHECK(scratch.contents("digits") == "xy23456789ABC");

    int fds[2];
    guest_pipe(fds);
    CHECK(call(nr_lseek, {static_cast<std::uint64_t>(fds[0]), 0, 0}) == -espipe);
    call(nr_close, {static_cast<std::uint64_t>(fds[0])});
    call(nr_close, {static_cast<std::uint64_t>(fds[1])});
    call(nr_close, {unsigned_of(fd)});
}

TEST(size_changes_and_syncs_show_in_stat) {
    Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "sized", o_creat | o_rdwr, 0644);
    CHECK(call(nr_ftruncate, {unsigned_of(fd), 100}) == 0);
    CHECK(call(nr_fsync, {unsigned_of(fd)}) == 0);
    CHECK(call(nr_fdatasync, {unsigned_of(fd)}) == 0);
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address("sized"), address(&status), 0}) == 0);
    CHECK(status.size == 100 && (status.mode & 0170777) == 0100644);
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/data/local/tmp"), address(&status), 0}) == 0);
    CHECK((status.mode & 0170000) == 0040000);  // S_IFDIR
    CHECK(call(nr_newfstatat, {at_fdcwd, address("nothing"), address(&status), 0}) == -enoent);
    call(nr_close, {unsigned_of(fd)});
}

struct DirectoryEntry {
    std::string name;
    unsigned type;
};

/// The entries getdents64 fills into `buffer`: struct linux_dirent64, 8-byte aligned records.
std::vector<DirectoryEntry> entries_of(const char *buffer, std::int64_t size) {
    std::vector<DirectoryEntry> entries;
    for (std::int64_t offset = 0; offset < size;) {
        std::uint16_t length;
        std::memcpy(&length, buffer + offset + 16, sizeof length);
        CHECK(length % 8 == 0 && length >= 24);
        entries.push_back({buffer + offset + 19, static_cast<unsigned char>(buffer[offset + 18])});
        offset += length;
    }
    return entries;
}

TEST(directories_list_their_entries) {
    Scratch scratch;
    call(nr_mkdirat, {at_fdcwd, address("d"), 0755});
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "d/x", o_creat | o_wronly, 0600))});
    call(nr_mkdirat, {at_fdcwd, address("d/y"), 0755});
    const auto fd = open_guest(at_fdcwd, "d", o_rdonly | o_directory | o_cloexec);
    CHECK(fd >= 0);

    alignas(8) char buffer[4096];
    const auto size = call(nr_getdents64, {unsigned_of(fd), address(buffer), sizeof buffer});
    CHECK(size > 0);
    std::set<std::string> names;
    for (const auto &entry : entries_of(buffer, size)) {
        names.insert(entry.name);
        if (entry.name == "x") CHECK(entry.type == 8);  // DT_REG
        if (entry.name == "y" || entry.name == "." || entry.name == "..") CHECK(entry.type == 4);  // DT_DIR
    }
    CHECK((names == std::set<std::string>{".", "..", "x", "y"}));
    CHECK(call(nr_getdents64, {unsigned_of(fd), address(buffer), sizeof buffer}) == 0);  // the end

    // Back to the start, then one entry at a time: a buffer for one record gets one record.
    CHECK(call(nr_lseek, {unsigned_of(fd), 0, 0}) == 0);
    std::set<std::string> again;
    for (int round = 0; round < 10; ++round) {
        const auto one = call(nr_getdents64, {unsigned_of(fd), address(buffer), 24});
        if (one <= 0) break;
        const auto list = entries_of(buffer, one);
        CHECK(list.size() == 1);
        again.insert(list.front().name);
    }
    CHECK(again == names);
    CHECK(call(nr_lseek, {unsigned_of(fd), 0, 0}) == 0);
    CHECK(call(nr_getdents64, {unsigned_of(fd), address(buffer), 8}) == -einval);  // too small for any record
    CHECK(call(nr_getdents64, {unsigned_of(open_guest(at_fdcwd, "d/x", o_rdonly)), address(buffer), 4096}) == -enotdir);
    call(nr_close, {unsigned_of(fd)});
}

// java.library.path's folders on Android 15 (vfs.h is_empty_folder), which DexPathList keeps only when stat finds
// folders: /system's host folder has no lib64, as the guest system in the app's bundle has none, and nothing mounts
// /system_ext. Each is root's with fs_config's 0755 on a read-only partition and lists only "." and "..".
TEST(androids_empty_library_folders_are_folders_that_list_nothing) {
    constexpr std::int64_t erofs = 30;
    constexpr std::uint64_t r_ok_x_ok = 5, w_ok = 2;
    const System system;
    for (const char *folder : {"/system/lib64", "/system_ext/lib64"}) {
        LinuxStat status{};
        CHECK(call(nr_newfstatat, {at_fdcwd, address(folder), address(&status), 0}) == 0);
        CHECK(status.mode == 040755 && status.uid == 0 && status.gid == 0);
        CHECK(call(nr_faccessat, {at_fdcwd, address(folder), r_ok_x_ok}) == 0);
        CHECK(call(nr_faccessat, {at_fdcwd, address(folder), w_ok}) == -erofs);
        const auto fd = open_guest(at_fdcwd, folder, o_rdonly | o_directory | o_cloexec);
        CHECK(fd >= 0);
        alignas(8) char buffer[4096];
        const auto size = call(nr_getdents64, {unsigned_of(fd), address(buffer), sizeof buffer});
        std::set<std::string> names;
        for (const auto &entry : entries_of(buffer, size)) names.insert(entry.name);
        CHECK((names == std::set<std::string>{".", ".."}));
        CHECK(call(nr_getdents64, {unsigned_of(fd), address(buffer), sizeof buffer}) == 0);  // the end
        LinuxStat opened{};
        CHECK(call(nr_fstat, {unsigned_of(fd), address(&opened)}) == 0 && opened.mode == 040755);
        call(nr_close, {unsigned_of(fd)});
        CHECK(open_guest(at_fdcwd, folder, o_wronly) == -eisdir);
        CHECK(open_guest(at_fdcwd, folder, o_rdonly | o_creat, 0644) == -eisdir);
        CHECK(open_guest(at_fdcwd, folder, o_rdonly | o_creat | o_excl, 0644) == -eexist);
        CHECK(open_guest(at_fdcwd, (std::string(folder) + "/libnone.so").c_str(), o_rdonly) == -enoent);
    }
    LinuxStat parent{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/system_ext"), address(&parent), 0}) == 0);
    CHECK(parent.mode == 040755);
    // A host folder at the path wins: the mount's own files there, as before.
    CHECK(::mkdir((system.host + "/system/lib64").c_str(), 0700) == 0);
    LinuxStat host{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/system/lib64"), address(&host), 0}) == 0);
    CHECK((host.mode & 07777) == 0700);
}

TEST(unlink_rmdir_and_rename_answer_like_linux) {
    Scratch scratch;
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "one", o_creat | o_wronly, 0600))});
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "two", o_creat | o_wronly, 0600))});
    call(nr_mkdirat, {at_fdcwd, address("full"), 0755});
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "full/inside", o_creat | o_wronly, 0600))});
    call(nr_mkdirat, {at_fdcwd, address("empty"), 0755});

    CHECK(call(nr_unlinkat, {at_fdcwd, address("empty"), 0}) == -eisdir);
    CHECK(call(nr_unlinkat, {at_fdcwd, address("full"), at_removedir}) == -enotempty);
    CHECK(call(nr_unlinkat, {at_fdcwd, address("one"), at_removedir}) == -enotdir);
    CHECK(call(nr_unlinkat, {at_fdcwd, address("empty"), at_removedir}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, address("missing"), 0}) == -enoent);

    CHECK(call(nr_renameat2, {at_fdcwd, address("one"), at_fdcwd, address("three"), 0}) == 0);
    CHECK(open_guest(at_fdcwd, "one", o_rdonly) == -enoent);
    CHECK(call(nr_renameat2, {at_fdcwd, address("three"), at_fdcwd, address("two"), 1 /* RENAME_NOREPLACE */}) == -eexist);
    CHECK(call(nr_renameat2, {at_fdcwd, address("three"), at_fdcwd, address("two"), 0}) == 0);  // replaces
    CHECK(call(nr_unlinkat, {at_fdcwd, address("two"), 0}) == 0);
    CHECK(call(nr_unlinkat, {at_fdcwd, address("three"), 0}) == -enoent);
}

TEST(the_working_directory_follows_chdir) {
    Scratch scratch;
    char buffer[256];
    CHECK(call(nr_getcwd, {address(buffer), sizeof buffer}) == 16);  // with the terminating NUL
    CHECK(std::string(buffer) == "/data/local/tmp");
    CHECK(call(nr_getcwd, {address(buffer), 10}) == -erange);
    call(nr_mkdirat, {at_fdcwd, address("sub"), 0755});
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "plain", o_creat | o_wronly, 0600))});

    CHECK(call(nr_chdir, {address("sub")}) == 0);
    CHECK(call(nr_getcwd, {address(buffer), sizeof buffer}) > 0 && std::string(buffer) == "/data/local/tmp/sub");
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "here", o_creat | o_wronly, 0600))});
    CHECK(scratch.contents("sub/here").empty() && ::access((scratch.host + "/sub/here").c_str(), F_OK) == 0);
    CHECK(call(nr_chdir, {address("..")}) == 0);
    CHECK(call(nr_getcwd, {address(buffer), sizeof buffer}) > 0 && std::string(buffer) == "/data/local/tmp");
    CHECK(call(nr_chdir, {address("plain")}) == -enotdir);
    CHECK(call(nr_chdir, {address("nowhere")}) == -enoent);

    const auto fd = open_guest(at_fdcwd, "sub", o_rdonly | o_directory);
    CHECK(call(nr_fchdir, {unsigned_of(fd)}) == 0);
    CHECK(call(nr_getcwd, {address(buffer), sizeof buffer}) > 0 && std::string(buffer) == "/data/local/tmp/sub");
    call(nr_close, {unsigned_of(fd)});
}

TEST(descriptors_duplicate_and_pipes_connect) {
    Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "dup", o_creat | o_rdwr, 0600);
    const auto copy = call(nr_dup, {unsigned_of(fd)});
    CHECK(copy >= 0 && copy != fd);
    CHECK(write_text(copy, "via copy") == 8);
    CHECK(call(nr_dup3, {unsigned_of(fd), 60, o_cloexec}) == 60);
    CHECK(call(nr_fcntl, {60, 1 /* F_GETFD */}) == 1);
    CHECK(call(nr_dup3, {unsigned_of(fd), unsigned_of(fd), 0}) == -einval);
    for (const auto open_fd : {fd, copy, std::int64_t{60}}) call(nr_close, {unsigned_of(open_fd)});

    int fds[2] = {-1, -1};
    CHECK(call(nr_pipe2, {address(fds), o_cloexec | o_nonblock}) == 0);
    CHECK(call(nr_fcntl, {static_cast<std::uint64_t>(fds[0]), 1 /* F_GETFD */}) == 1);
    CHECK((call(nr_fcntl, {static_cast<std::uint64_t>(fds[1]), 3 /* F_GETFL */}) & static_cast<std::int64_t>(o_nonblock)) != 0);
    CHECK(read_text(fds[0], 4) == "error 11");  // EAGAIN on an empty non-blocking pipe
    CHECK(write_text(fds[1], "abc") == 3);
    int available = -1;
    CHECK(call(nr_ioctl, {static_cast<std::uint64_t>(fds[0]), 0x541b /* FIONREAD */, address(&available)}) == 0);
    CHECK(available == 3);
    CHECK(read_text(fds[0], 4) == "abc");
    CHECK(call(nr_ioctl, {static_cast<std::uint64_t>(fds[0]), 0x5401 /* TCGETS */, address(buffer_for_termios())}) ==
          -enotty);
    call(nr_close, {static_cast<std::uint64_t>(fds[0])});
    call(nr_close, {static_cast<std::uint64_t>(fds[1])});
}

TEST(symlinks_keep_their_text_and_access_checks_modes) {
    Scratch scratch;
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "target", o_creat | o_wronly, 0400))});
    CHECK(call(nr_symlinkat, {address("target"), at_fdcwd, address("link")}) == 0);
    char text[64] = {};
    CHECK(call(nr_readlinkat, {at_fdcwd, address("link"), address(text), sizeof text}) == 6);
    CHECK(std::string(text) == "target");
    CHECK(call(nr_readlinkat, {at_fdcwd, address("target"), address(text), sizeof text}) == -einval);
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address("link"), address(&status), at_symlink_nofollow}) == 0);
    CHECK((status.mode & 0170000) == 0120000);  // S_IFLNK
    CHECK(call(nr_newfstatat, {at_fdcwd, address("link"), address(&status), 0}) == 0);
    CHECK((status.mode & 0170000) == 0100000);  // followed to the file
    CHECK(call(nr_faccessat, {at_fdcwd, address("link"), 0 /* F_OK */}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, address("target"), 4 /* R_OK */}) == 0);
    if (::geteuid() != 0) CHECK(call(nr_faccessat, {at_fdcwd, address("target"), 2 /* W_OK */}) == -eacces);
}

TEST(file_times_follow_utimensat) {
    Scratch scratch;
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "timed", o_creat | o_wronly, 0600))});
    const struct {
        std::int64_t seconds, nanoseconds;
    } times[2] = {{1'000'000'000, 5000}, {1'100'000'000, 7000}};
    CHECK(call(nr_utimensat, {at_fdcwd, address("timed"), address(times), 0}) == 0);
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address("timed"), address(&status), 0}) == 0);
    CHECK(status.atime == 1'000'000'000 && status.atime_nsec == 5000);
    CHECK(status.mtime == 1'100'000'000 && status.mtime_nsec == 7000);
    // UTIME_OMIT leaves a time alone, UTIME_NOW sets it to now (Linux values).
    const struct {
        std::int64_t seconds, nanoseconds;
    } special[2] = {{0, (1 << 30) - 2}, {0, (1 << 30) - 1}};
    CHECK(call(nr_utimensat, {at_fdcwd, address("timed"), address(special), 0}) == 0);
    CHECK(call(nr_newfstatat, {at_fdcwd, address("timed"), address(&status), 0}) == 0);
    CHECK(status.atime == 1'000'000'000 && status.mtime > 1'700'000'000);
}

TEST(umask_masks_the_mode_of_new_files) {
    Scratch scratch;
    constexpr std::uint64_t nr_umask = 166;
    const auto previous = call(nr_umask, {077});
    CHECK(previous >= 0 && previous <= 0777);
    CHECK(call(nr_umask, {0022 | 0170000}) == 077);  // only the permission bits count
    call(nr_close, {unsigned_of(open_guest(at_fdcwd, "masked", o_creat | o_wronly, 0666))});
    struct stat host;
    CHECK(::stat((scratch.host + "/masked").c_str(), &host) == 0 && (host.st_mode & 0777) == 0644);
    call(nr_umask, {static_cast<std::uint64_t>(previous)});
}

TEST(statfs_describes_the_file_system) {
    Scratch scratch;
    struct {
        std::int64_t type, block_size, blocks, free, available, files, free_files;
        std::int32_t fsid[2];
        std::int64_t name_length, fragment_size, flags, spare[4];
    } linux_statfs{};
    static_assert(sizeof linux_statfs == 120);
    CHECK(call(nr_statfs, {address("/data/local/tmp"), address(&linux_statfs)}) == 0);
    CHECK(linux_statfs.block_size > 0 && linux_statfs.blocks > 0 && linux_statfs.name_length == 255);
    CHECK(call(nr_statfs, {address("/nowhere"), address(&linux_statfs)}) == -enoent);
}

TEST(statfs_names_the_kernel_file_systems_of_proc_and_sys) {
    // A program may check that /proc is procfs before it trusts what it reads there, and bionic's own tests
    // (tests/sys_vfs_test.cpp) ask statfs and fstatfs of /proc for the page as the block size, nothing free and
    // NAME_MAX. The runtime's files there lie in host files, whose file system must not show through. procfs's fsid is
    // 0 0, sysfs's its own, the same for each of its files (Android 15 on the emulator).
    constexpr std::uint64_t nr_fstatfs = 44;
    constexpr std::int64_t proc_super_magic = 0x9fa0, sysfs_magic = 0x62656572;
    constexpr std::int64_t st_valid = 0x20, st_relatime = 0x1000;
    struct LinuxStatfs {
        std::int64_t type, block_size, blocks, free, available, files, free_files;
        std::int32_t fsid[2];
        std::int64_t name_length, fragment_size, flags, spare[4];
    };
    const auto is_kernels = [](const LinuxStatfs &found, std::int64_t magic) {
        const bool no_fsid = found.fsid[0] == 0 && found.fsid[1] == 0;
        return found.type == magic && found.block_size == ::getpagesize() && found.fragment_size == found.block_size &&
               found.blocks == 0 && found.free == 0 && found.available == 0 && found.files == 0 &&
               found.free_files == 0 && no_fsid == (magic == proc_super_magic) && found.name_length == 255 &&
               found.flags == (st_valid | st_relatime);
    };
    LinuxStatfs found{};
    for (const char *path : {"/proc", "/proc/self", "/proc/self/maps"}) {
        found = {};
        CHECK(call(nr_statfs, {address(path), address(&found)}) == 0 && is_kernels(found, proc_super_magic));
    }
    CHECK(call(nr_statfs, {address("/proc/self/nowhere"), address(&found)}) == -enoent);
    for (const char *path : {"/proc", "/proc/self/maps", "/proc/self/status"}) {
        const auto fd = open_guest(at_fdcwd, path, o_rdonly | o_cloexec);
        CHECK(fd >= 0);
        found = {};
        CHECK(call(nr_fstatfs, {unsigned_of(fd), address(&found)}) == 0 && is_kernels(found, proc_super_magic));
        call(nr_close, {unsigned_of(fd)});
    }
    found = {};
    CHECK(call(nr_statfs, {address("/sys/devices/system/cpu"), address(&found)}) == 0 &&
          is_kernels(found, sysfs_magic));
    const std::int32_t sysfs_fsid[2] = {found.fsid[0], found.fsid[1]};
    const auto cpus = open_guest(at_fdcwd, "/sys/devices/system/cpu/possible", o_rdonly | o_cloexec);
    CHECK(cpus >= 0);
    found = {};
    CHECK(call(nr_fstatfs, {unsigned_of(cpus), address(&found)}) == 0 && is_kernels(found, sysfs_magic));
    CHECK(found.fsid[0] == sysfs_fsid[0] && found.fsid[1] == sysfs_fsid[1]);
    call(nr_close, {unsigned_of(cpus)});
}

TEST(clock_gettime_maps_the_linux_clocks) {
    struct {
        std::int64_t seconds, nanoseconds;
    } linux_time{};
    const auto nanoseconds = [&] { return linux_time.seconds * 1'000'000'000 + linux_time.nanoseconds; };
    const auto host = [](clockid_t clock) { return static_cast<std::int64_t>(clock_gettime_nsec_np(clock)); };

    // F10: Linux CLOCK_MONOTONIC stops during sleep like Darwin's CLOCK_UPTIME_RAW, CLOCK_BOOTTIME goes on
    // like Darwin's CLOCK_MONOTONIC.
    const struct {
        std::uint64_t linux_clock;
        clockid_t darwin_clock;
    } pairs[] = {{0, CLOCK_REALTIME}, {1, CLOCK_UPTIME_RAW}, {4, CLOCK_UPTIME_RAW}, {5, CLOCK_REALTIME},
                 {6, CLOCK_UPTIME_RAW}, {7, CLOCK_MONOTONIC}};
    for (const auto &pair : pairs) {
        const auto before = host(pair.darwin_clock);
        CHECK(call(nr_clock_gettime, {pair.linux_clock, reinterpret_cast<std::uint64_t>(&linux_time)}) == 0);
        const auto after = host(pair.darwin_clock);
        if (!(before <= nanoseconds() && nanoseconds() <= after)) {
            std::fprintf(stderr, "Linux clock %llu is not Darwin clock %d\n",
                         static_cast<unsigned long long>(pair.linux_clock), pair.darwin_clock);
            CHECK(false);
        }
        CHECK(linux_time.nanoseconds >= 0 && linux_time.nanoseconds < 1'000'000'000);
    }
    CHECK(call(nr_clock_gettime, {2, reinterpret_cast<std::uint64_t>(&linux_time)}) == 0);  // process CPU time
    CHECK(nanoseconds() > 0);
    CHECK(call(nr_clock_gettime, {10, reinterpret_cast<std::uint64_t>(&linux_time)}) == -einval);  // no clock 10
}

TEST(gettimeofday_fills_the_linux_timeval) {
    constexpr std::uint64_t nr_gettimeofday = 169;
    struct {
        std::int64_t seconds, microseconds;  // both 64-bit on Linux; Darwin's tv_usec is 32-bit
    } value{-1, -1};
    struct {
        std::int32_t minutes_west, dst_time;
    } zone{7, 7};
    CHECK(call(nr_gettimeofday, {address(&value), address(&zone)}) == 0);
    const auto now = static_cast<std::int64_t>(::time(nullptr));
    CHECK(value.seconds >= now - 1 && value.seconds <= now + 1);
    CHECK(value.microseconds >= 0 && value.microseconds < 1'000'000);
    CHECK(zone.minutes_west == 0 && zone.dst_time == 0);
    CHECK(call(nr_gettimeofday, {0, 0}) == 0);
}

std::int64_t monotonic_nanoseconds() {
    return static_cast<std::int64_t>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

TEST(nanosleep_sleeps_at_least_as_long_as_asked) {
    constexpr std::uint64_t nr_nanosleep = 101;
    const struct {
        std::int64_t seconds, nanoseconds;
    } ten_ms{0, 10'000'000}, invalid{0, 1'000'000'000};
    const auto before = monotonic_nanoseconds();
    CHECK(call(nr_nanosleep, {address(&ten_ms), 0}) == 0);
    CHECK(monotonic_nanoseconds() - before >= 10'000'000);
    CHECK(call(nr_nanosleep, {address(&invalid), 0}) == -einval);
}

TEST(clock_nanosleep_sleeps_relative_or_until_a_time) {
    constexpr std::uint64_t nr_clock_nanosleep = 115, clock_monotonic = 1, timer_abstime = 1;
    struct Time {
        std::int64_t seconds, nanoseconds;
    };
    const Time ten_ms{0, 10'000'000};
    auto before = monotonic_nanoseconds();
    CHECK(call(nr_clock_nanosleep, {clock_monotonic, 0, address(&ten_ms), 0}) == 0);
    CHECK(monotonic_nanoseconds() - before >= 10'000'000);

    Time now{};
    CHECK(call(nr_clock_gettime, {clock_monotonic, address(&now)}) == 0);
    Time until{now.seconds, now.nanoseconds + 10'000'000};
    if (until.nanoseconds >= 1'000'000'000) {
        until.seconds += 1;
        until.nanoseconds -= 1'000'000'000;
    }
    before = monotonic_nanoseconds();
    CHECK(call(nr_clock_nanosleep, {clock_monotonic, timer_abstime, address(&until), 0}) == 0);
    CHECK(monotonic_nanoseconds() - before >= 9'000'000);  // the clock read above came a little earlier
    CHECK(call(nr_clock_nanosleep, {clock_monotonic, timer_abstime, address(&now), 0}) == 0);  // in the past
    CHECK(call(nr_clock_nanosleep, {1234, 0, address(&ten_ms), 0}) == -einval);
}

TEST(sched_getaffinity_reports_every_active_cpu) {
    int cpus = 0;
    std::size_t size = sizeof cpus;
    CHECK(::sysctlbyname("hw.activecpu", &cpus, &size, nullptr, 0) == 0);
    std::uint64_t mask[2] = {~0ull, ~0ull};
    CHECK(call(nr_sched_getaffinity, {0, sizeof mask, reinterpret_cast<std::uint64_t>(mask)}) == 8);
    CHECK(mask[0] == (cpus >= 64 ? ~0ull : (1ull << cpus) - 1));
    CHECK(mask[1] == ~0ull);  // beyond the 8 bytes Linux reports, nothing is touched
    CHECK(call(nr_sched_getaffinity, {0, 4, reinterpret_cast<std::uint64_t>(mask)}) == -einval);
}

TEST(futex_waits_and_wakes_like_linux) {
    constexpr std::uint64_t futex_wait = 0, futex_wake = 1, futex_private = 128;
    alignas(4) static std::atomic<std::uint32_t> word{7};
    const auto address = reinterpret_cast<std::uint64_t>(&word);

    CHECK(call(nr_futex, {address, futex_wake | futex_private, 1}) == 0);  // nobody waits
    CHECK(call(nr_futex, {address, futex_wait | futex_private, 8, 0}) == -eagain);  // value differs

    struct {
        std::int64_t seconds, nanoseconds;
    } timeout{0, 20'000'000};
    CHECK(call(nr_futex, {address, futex_wait | futex_private, 7, reinterpret_cast<std::uint64_t>(&timeout)}) ==
          -etimedout);

    // One waiter on another thread, woken from here.
    static std::atomic<std::int64_t> waited{-1};
    pthread_t thread;
    CHECK(::pthread_create(
              &thread, nullptr,
              [](void *argument) -> void * {
                  waited = call(nr_futex, {reinterpret_cast<std::uint64_t>(argument), 0 | 128, 7, 0});
                  return nullptr;
              },
              &word) == 0);
    std::int64_t woken = 0;
    for (int attempt = 0; attempt < 2000 && woken == 0; ++attempt) {
        ::usleep(1000);
        woken = call(nr_futex, {address, futex_wake | futex_private, 1});
    }
    CHECK(woken == 1);
    CHECK(::pthread_join(thread, nullptr) == 0);
    CHECK(waited == 0);
}

constexpr std::uint64_t futex_wait = 0, futex_wake = 1, futex_requeue = 3, futex_private = 128;
constexpr std::uint64_t everyone = 0x7fff'ffff;

/// Moves waiters of `from` to `to` with FUTEX_REQUEUE, one per call, until `count` have moved: so they
/// all wait, on `to`, when it returns. False when they do not come within a second.
bool requeue_when_waiting(std::uint64_t from, std::uint64_t to, int count) {
    int moved = 0;
    for (int attempt = 0; attempt < 1000 && moved < count; ++attempt) {
        const auto result = call(nr_futex, {from, futex_requeue | futex_private, 0, 1, to});
        if (result < 0) return false;
        moved += static_cast<int>(result);
        if (moved < count) ::usleep(1000);
    }
    return moved == count;
}

TEST(futex_requeue_moves_waiters_to_another_word_like_linux) {
    // ART's condition variables move their waiters onto the mutex's word (FUTEX_REQUEUE_PRIVATE) in
    // Signal and Broadcast, so that the mutex's unlock wakes them (ADR-0033, decision 8). As Linux's
    // futex_requeue, it wakes `value` waiters, moves up to the count in the timeout argument, and returns
    // how many it woke and moved together.
    alignas(4) static std::atomic<std::uint32_t> condition{0}, mutex{0};
    const auto from = reinterpret_cast<std::uint64_t>(&condition);
    const auto to = reinterpret_cast<std::uint64_t>(&mutex);
    CHECK(call(nr_futex, {from, futex_requeue | futex_private, 1, 1, to}) == 0);  // nobody waits

    static std::atomic<std::int64_t> results[2] = {-1, -1};
    pthread_t threads[2];
    for (int index = 0; index < 2; ++index) {
        CHECK(::pthread_create(
                  &threads[index], nullptr,
                  [](void *result) -> void * {
                      *static_cast<std::atomic<std::int64_t> *>(result) = call(
                          nr_futex, {reinterpret_cast<std::uint64_t>(&condition), futex_wait | futex_private, 0, 0});
                      return nullptr;
                  },
                  &results[index]) == 0);
    }
    // Both wait on the mutex's word now; a wake of the condition's word finds nobody.
    CHECK(requeue_when_waiting(from, to, 2));
    CHECK(call(nr_futex, {from, futex_wake | futex_private, everyone}) == 0);
    // One call moves both, as ART's Broadcast moves every waiter of a condition variable at once (ADR-0033 c2: a
    // requeue that moved only one would show in no other test, as later wakes end the waits it left).
    CHECK(call(nr_futex, {to, futex_requeue | futex_private, 0, everyone, from}) == 2);
    CHECK(call(nr_futex, {from, futex_requeue | futex_private, 0, everyone, to}) == 2);
    // Back again: one woken and one moved is 2.
    CHECK(call(nr_futex, {to, futex_requeue | futex_private, 1, everyone, from}) == 2);
    CHECK(call(nr_futex, {to, futex_wake | futex_private, everyone}) == 0);
    CHECK(call(nr_futex, {from, futex_wake | futex_private, everyone}) == 1);
    // Whatever failed above, no thread waits on: one that comes late finds another value.
    condition = 1;
    mutex = 1;
    call(nr_futex, {from, futex_wake | futex_private, everyone});
    call(nr_futex, {to, futex_wake | futex_private, everyone});
    for (const auto thread : threads) CHECK(::pthread_join(thread, nullptr) == 0);
    CHECK(results[0] == 0 && results[1] == 0);

    // The second word must be aligned, and both counts are ints that may not be negative.
    CHECK(call(nr_futex, {from, futex_requeue | futex_private, 0, 1, to + 1}) == -einval);
    CHECK(call(nr_futex, {from, futex_requeue | futex_private, 0xffff'ffff, 1, to}) == -einval);
    CHECK(call(nr_futex, {from, futex_requeue | futex_private, 0, 0x8000'0000, to}) == -einval);
}

TEST(a_requeued_futex_wait_that_times_out_leaves_the_new_word_s_queue) {
    // A waiter whose wait ends by itself after a requeue, by its time as here or by a signal, takes itself
    // off the queue it is in by then: the new word's.
    alignas(4) static std::atomic<std::uint32_t> condition{0}, mutex{0};
    const auto from = reinterpret_cast<std::uint64_t>(&condition);
    const auto to = reinterpret_cast<std::uint64_t>(&mutex);
    static std::atomic<std::int64_t> result{-1};
    pthread_t thread;
    CHECK(::pthread_create(
              &thread, nullptr,
              [](void *) -> void * {
                  const struct {
                      std::int64_t seconds, nanoseconds;
                  } timeout{1, 0};
                  result = call(nr_futex, {reinterpret_cast<std::uint64_t>(&condition), futex_wait | futex_private, 0,
                                           reinterpret_cast<std::uint64_t>(&timeout)});
                  return nullptr;
              },
              nullptr) == 0);
    CHECK(requeue_when_waiting(from, to, 1));
    CHECK(::pthread_join(thread, nullptr) == 0);
    CHECK(result == -etimedout);
    CHECK(call(nr_futex, {to, futex_wake | futex_private, everyone}) == 0);
    CHECK(call(nr_futex, {from, futex_wake | futex_private, everyone}) == 0);
}

TEST(prctl_names_anonymous_memory_like_an_android_kernel) {
    // PR_SET_VMA, PR_SET_VMA_ANON_NAME: Android's kernels have CONFIG_ANON_VMA_NAME, and bionic names
    // every thread stack with it. Failing it would leave EINVAL in errno of every new thread.
    const auto memory = map_anonymous_pages(1);
    CHECK(call(nr_prctl, {0x5356'4d41, 0, memory, page, reinterpret_cast<std::uint64_t>("stack")}) == 0);
    CHECK(call(nr_prctl, {0x5356'4d41, 1, memory, page, 0}) == -einval);  // no other PR_SET_VMA options
    call(nr_munmap, {memory, page});
}

TEST(prctl_offers_no_tagged_address_abi) {
    // PR_SET_TAGGED_ADDR_CTRL: with it, bionic would tag heap pointers in the top byte.
    CHECK(call(nr_prctl, {55, 1, 0, 0, 0}) == -einval);
    CHECK(call(nr_prctl, {56, 0, 0, 0, 0}) == -einval);
}

// --- Resource limits (ADR-0035) ---------------------------------------------------------------------

constexpr std::uint64_t nr_getrlimit = 163, nr_setrlimit = 164, nr_prlimit64 = 261;
constexpr std::uint64_t rlimit_stack = 3, rlimit_nofile = 7, rlimit_as = 9;
constexpr std::uint64_t rlim_infinity = ~std::uint64_t{0};
constexpr std::uint64_t mib = 1 << 20;
constexpr std::int64_t enosys = 38;

/// Runs `body` in a child process and returns whether its checks passed there, as descriptors_test.cpp
/// does: for changes the process cannot take back. It runs on a thread of its own there, with a signal
/// state of its own.
template <typename Body>
bool in_child(Body body) {
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child == 0) {
        apk::testing::failures = 0;  // the child's checks alone, not the parent's failures from before the fork
        std::thread(body).join();
        std::fflush(nullptr);
        ::_exit(apk::testing::failures == 0 ? 0 : 1);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

TEST(the_stack_limit_is_androids_and_changes_by_linuxs_rules) {
    // bionic's pthread_getattr_np takes the main thread's stack size from RLIMIT_STACK, and ART asks
    // pthread_getattr_np for every thread it attaches. A hard limit never rises again, so in a child.
    CHECK(in_child([] {
        struct Limits {
            std::uint64_t soft, hard;
        } limits{};
        CHECK(call(nr_getrlimit, {rlimit_stack, address(&limits)}) == 0);
        CHECK(limits.soft == 8 * mib && limits.hard == rlim_infinity);
        limits = {};
        CHECK(call(nr_prlimit64, {0, rlimit_stack, 0, address(&limits)}) == 0);
        CHECK(limits.soft == 8 * mib && limits.hard == rlim_infinity);

        // A lower soft limit is read back; prlimit64 hands out the limits from before the change.
        const Limits lower{1 * mib, rlim_infinity};
        limits = {};
        CHECK(call(nr_prlimit64, {unsigned_of(::getpid()), rlimit_stack, address(&lower), address(&limits)}) == 0);
        CHECK(limits.soft == 8 * mib && limits.hard == rlim_infinity);
        CHECK(call(nr_getrlimit, {rlimit_stack, address(&limits)}) == 0);
        CHECK(limits.soft == 1 * mib && limits.hard == rlim_infinity);

        // The soft limit stays at or below the hard one, and the hard one can fall but not rise.
        const Limits inverted{16 * mib, 8 * mib};
        CHECK(call(nr_setrlimit, {rlimit_stack, address(&inverted)}) == -einval);
        const Limits equal{16 * mib, 16 * mib};
        CHECK(call(nr_setrlimit, {rlimit_stack, address(&equal)}) == 0);
        const Limits higher{16 * mib, 32 * mib};
        CHECK(call(nr_setrlimit, {rlimit_stack, address(&higher)}) == -eperm);
        const Limits both{64 * mib, 32 * mib};  // Linux checks the soft limit first
        CHECK(call(nr_setrlimit, {rlimit_stack, address(&both)}) == -einval);
        // A change that fails hands out nothing.
        const Limits unlimited{rlim_infinity, rlim_infinity};
        limits = {};
        CHECK(call(nr_prlimit64, {0, rlimit_stack, address(&unlimited), address(&limits)}) == -eperm);
        CHECK(limits.soft == 0 && limits.hard == 0);
        CHECK(call(nr_getrlimit, {rlimit_stack, address(&limits)}) == 0);
        CHECK(limits.soft == 16 * mib && limits.hard == 16 * mib);

        // RLIMIT_NOFILE stays the descriptor table's, and other resources are not supported yet.
        CHECK(call(nr_getrlimit, {rlimit_nofile, address(&limits)}) == 0);
        CHECK(limits.soft == 32768 && limits.hard == 32768);
        CHECK(call(nr_getrlimit, {rlimit_as, address(&limits)}) == -enosys);
    }));
}

// In a real session (MINATO_LOADER_LOG) the first open of maps says in one line which identity its library lines
// give, counts only; a second open says nothing. Without loaded libraries the counts are 0 and there is no [vdso].
TEST(the_first_read_of_maps_is_logged_once_in_a_real_session) {
    CHECK(in_child([] {
        int err[2];
        CHECK(::pipe(err) == 0);
        const int saved_err = ::dup(STDERR_FILENO);
        ::dup2(err[1], STDERR_FILENO);
        ::setenv("MINATO_LOADER_LOG", "1", 1);
        for (int read = 0; read < 2; ++read) {
            const auto fd = open_guest(at_fdcwd, "/proc/self/maps", o_rdonly);
            CHECK(fd >= 0);
            call(nr_close, {unsigned_of(fd)});
        }
        ::unsetenv("MINATO_LOADER_LOG");
        ::dup2(saved_err, STDERR_FILENO);
        ::close(err[1]);
        std::string written;
        char buffer[256];
        for (ssize_t count; (count = ::read(err[0], buffer, sizeof buffer)) > 0;) {
            written.append(buffer, static_cast<std::size_t>(count));
        }
        CHECK(written == "I/apkrt   : maps read: 0 libraries by path, 0 with a file at it, [vdso] absent\n");
    }));
}

TEST(the_process_limit_is_androids_and_changes_by_linuxs_rules) {
    // RLIMIT_NPROC: Android 15's emulator gives an app the kernel's max_threads / 2 as both limits, the figure
    // /proc/self/status shows in SigQ. A hard limit never rises again, so in a child.
    CHECK(in_child([] {
        constexpr std::uint64_t rlimit_nproc = 6, tasks = 9802;
        struct Limits {
            std::uint64_t soft, hard;
        } limits{};
        CHECK(call(nr_getrlimit, {rlimit_nproc, address(&limits)}) == 0);
        CHECK(limits.soft == tasks && limits.hard == tasks);

        // A lower soft limit is read back; the soft limit stays at or below the hard one, which can fall but not rise.
        const Limits one{1, tasks};
        CHECK(call(nr_setrlimit, {rlimit_nproc, address(&one)}) == 0);
        limits = {};
        CHECK(call(nr_prlimit64, {0, rlimit_nproc, 0, address(&limits)}) == 0);
        CHECK(limits.soft == 1 && limits.hard == tasks);
        const Limits inverted{tasks, 1};
        CHECK(call(nr_setrlimit, {rlimit_nproc, address(&inverted)}) == -einval);
        const Limits higher{1, tasks + 1};
        CHECK(call(nr_setrlimit, {rlimit_nproc, address(&higher)}) == -eperm);
        const Limits lower{1, 1};
        CHECK(call(nr_setrlimit, {rlimit_nproc, address(&lower)}) == 0);
        CHECK(call(nr_setrlimit, {rlimit_nproc, address(&one)}) == -eperm);
    }));
}

// --- Sockets (ADR-0035) -----------------------------------------------------------------------------

constexpr std::uint64_t nr_socket = 198;
constexpr std::uint64_t af_unix = 1, sock_stream = 1, sock_dgram = 2, sock_nonblock = 04000,
                        sock_cloexec = 02000000;
constexpr std::int64_t eafnosupport = 97;

/// What the runtime writes to the process's stderr while `body` runs.
template <typename Body>
std::string stderr_of(Body body) {
    char path[] = "/tmp/apkrt-stderr-XXXXXX";
    const int file = ::mkstemp(path);
    const int saved = ::dup(STDERR_FILENO);
    ::dup2(file, STDERR_FILENO);
    body();
    ::dup2(saved, STDERR_FILENO);
    ::close(saved);
    std::string text(4096, '\0');
    const auto length = ::pread(file, text.data(), text.size(), 0);
    ::close(file);
    ::unlink(path);
    text.resize(length > 0 ? static_cast<std::size_t>(length) : 0);
    return text;
}

TEST(bionics_log_socket_is_logds_and_its_packets_are_log_lines) {
    // bionic's async_safe_log opens logd's socket before every message, sends it one packet and closes it; it writes to
    // stderr only when the connect fails. The runtime serves /dev/socket/logdw (ADR-0054 step d, which replaces step
    // b's ENOENT): the connect succeeds without a report, getpeername names logd's socket, and each text packet is the
    // line liblog writes, on the runtime's stderr, never the guest's fd 2. In a child, since a report comes once per
    // process.
    CHECK(in_child([] {
        constexpr std::uint64_t nr_connect = 203, nr_getpeername = 205;
        constexpr std::int64_t eprototype = 91;
        std::int64_t fd = 0, connected = 0, again = 0, sent = 0;
        struct {
            std::uint16_t family = af_unix;
            char path[108] = "/dev/socket/logdw";
        } logd;
        const std::uint64_t logd_length = 2 + sizeof "/dev/socket/logdw";
        // async_safe_write_log's packet: the log id, the thread, the real time, the priority, the tag, the message.
        unsigned char header[11] = {0, 0x34, 0x12};
        unsigned char priority = 5;  // ANDROID_LOG_WARN
        char tag[] = "libc", message[] = "Access denied finding property \"ro.vendor.secret\"";
        const iovec packet[] = {{header, 1}, {header + 1, 2}, {header + 3, 8}, {&priority, 1}, {tag, sizeof tag},
                                {message, sizeof message}};
        const auto text = stderr_of([&] {
            fd = call(nr_socket, {af_unix, sock_dgram | sock_cloexec | sock_nonblock, 0});
            connected = call(nr_connect, {unsigned_of(fd), address(&logd), logd_length});
            sent = call(nr_writev, {unsigned_of(fd), address(packet), 6});
            // liblog's reconnect after a failed write keeps the socket logd's.
            again = call(nr_connect, {unsigned_of(fd), address(&logd), logd_length});
            call(nr_write, {unsigned_of(fd), address(header), 11});  // no priority and tag: no line
        });
        CHECK(fd >= 0 && connected == 0 && again == 0);
        CHECK(sent == static_cast<std::int64_t>(11 + 1 + sizeof tag + sizeof message));
        CHECK(text == "W/libc    : Access denied finding property \"ro.vendor.secret\"\n");
        struct {
            std::uint16_t family = 0;
            char path[108] = {};
        } peer;
        std::uint32_t peer_length = sizeof peer;
        CHECK(call(nr_getpeername, {unsigned_of(fd), address(&peer), address(&peer_length)}) == 0);
        CHECK(peer.family == af_unix && std::string(peer.path) == "/dev/socket/logdw");
        call(nr_close, {unsigned_of(fd)});
        // logd's socket is a datagram socket: a stream finds none (unix_find_bsd).
        const auto stream = call(nr_socket, {af_unix, sock_stream | sock_cloexec, 0});
        CHECK(call(nr_connect, {unsigned_of(stream), address(&logd), logd_length}) == -eprototype);
        call(nr_close, {unsigned_of(stream)});
        // Linux takes the three as int: the upper halves of the registers do not count.
        fd = call(nr_socket, {af_unix | 0xdead'0000'0000, sock_dgram | sock_cloexec | sock_nonblock | 0xbeef'0000'0000,
                              0x1'0000'0000});
        CHECK(fd >= 0);
        call(nr_close, {unsigned_of(fd)});
        CHECK(call(nr_socket, {12345, sock_stream, 0}) == -eafnosupport);
    }));
}

// --- What ART's start asks of the kernel (ADR-0033, decision 8) -------------------------------------

constexpr std::uint64_t nr_eventfd2 = 19, nr_epoll_create1 = 20, nr_capget = 90, nr_capset = 91,
                        nr_sched_setaffinity = 122, nr_setpriority = 140, nr_uname = 160, nr_userfaultfd = 282,
                        nr_membarrier = 283;

TEST(userfaultfd_and_membarrier_are_refused_quietly) {
    // ART asks for both at every start: userfaultfd for its CMC collector, which our build leaves out (decision
    // 5), and membarrier for its fault handler, which then only warns. Both are refused as by a kernel built
    // without them, and without the report, which would reach the process's stderr past the guest's own: ART's
    // run-tests compare stderr (ADR-0033 test 3). In a child, since a report comes once per process.
    CHECK(in_child([] {
        constexpr std::uint64_t o_cloexec = 02000000, uffd_user_mode_only = 1, membarrier_cmd_query = 0,
                                membarrier_cmd_register_private_expedited = 16;
        std::int64_t result = 0;
        CHECK(stderr_of([&] { result = call(nr_userfaultfd, {o_cloexec | uffd_user_mode_only}); }).empty());
        CHECK(result == -enosys);
        CHECK(stderr_of([&] { result = call(nr_membarrier, {membarrier_cmd_query, 0, 0}); }).empty());
        CHECK(result == -enosys);
        CHECK(stderr_of([&] {
                  result = call(nr_membarrier, {membarrier_cmd_register_private_expedited, 0, 0});
              }).empty());
        CHECK(result == -enosys);
    }));
}

TEST(getpriority_answers_the_nice_value_that_setpriority_kept) {
    // ART's thread dumps ask for it (ADR-0033 test 3), Process.getThreadPriority too. setpriority keeps a thread's
    // nice value, clamped to -20..19, as Linux keeps one per thread; the raw getpriority answers 20 - nice, so that no
    // answer is negative (bionic turns it back). A host thread answers as the first thread, which the process ID names.
    constexpr std::uint64_t nr_getpriority = 141, prio_pgrp = 1, prio_user = 2;
    const auto pid = unsigned_of(::getpid());
    CHECK(call(nr_getpriority, {0, 0}) == 20);  // PRIO_PROCESS, the calling thread
    CHECK(call(nr_setpriority, {0, 0, 10}) == 0);
    CHECK(call(nr_getpriority, {0, pid}) == 10);
    CHECK(call(nr_setpriority, {0, pid, static_cast<std::uint64_t>(-16)}) == 0);  // THREAD_PRIORITY_URGENT_AUDIO
    CHECK(call(nr_getpriority, {0, 0}) == 36);
    CHECK(call(nr_setpriority, {0, 0, 100}) == 0);
    CHECK(call(nr_getpriority, {0, 0}) == 1);  // clamped to 19
    CHECK(call(nr_setpriority, {0, 0, static_cast<std::uint64_t>(-100)}) == 0);
    CHECK(call(nr_getpriority, {0, 0}) == 40);  // clamped to -20
    CHECK(call(nr_setpriority, {prio_user, 0, 5}) == 0);  // every thread of the app's uid, all of this process
    CHECK(call(nr_getpriority, {prio_user, 10100}) == 15);
    CHECK(call(nr_getpriority, {prio_pgrp, 0}) == 15);
    CHECK(call(nr_getpriority, {prio_user, 4242}) == -esrch);  // no process of that uid
    CHECK(call(nr_setpriority, {0, 999'999, 0}) == -esrch);    // no such thread
    CHECK(call(nr_getpriority, {3, 0}) == -einval);  // which is PRIO_PROCESS, PRIO_PGRP or PRIO_USER
    CHECK(call(nr_setpriority, {0, 0, 0}) == 0);     // back to 0 for the tests after
}

TEST(getsockopt_finds_no_socket) {
    // libcore's FileDescriptor.isSocket asks for SO_DOMAIN, for example when a file is closed (ADR-0033 test 3). The
    // guest has no sockets: an open descriptor is none, as Linux answers for a file, and a closed one is bad.
    constexpr std::uint64_t nr_getsockopt = 209, sol_socket = 1, so_domain = 39;
    constexpr std::int64_t enotsock = 88;
    const auto fd = static_cast<std::uint64_t>(call(nr_eventfd2, {0, 0}));
    std::int32_t domain = 0;
    std::uint32_t length = sizeof domain;
    CHECK(call(nr_getsockopt, {fd, sol_socket, so_domain, address(&domain), address(&length)}) == -enotsock);
    CHECK(call(nr_close, {fd}) == 0);
    CHECK(call(nr_getsockopt, {fd, sol_socket, so_domain, address(&domain), address(&length)}) == -ebadf);
}

TEST(process_vm_readv_reads_the_process_s_own_memory_without_faulting) {
    // libunwindstack reads memory through it, so that an unwinder never faults on a bad address: ART's thread dumps
    // and the call stacks of crashes (ADR-0033 test 3). The guest can name only its own process. A transfer ends at
    // the first remote element that cannot be read whole, and an element is never split.
    constexpr std::uint64_t nr_process_vm_readv = 270;
    struct Iovec {
        std::uint64_t base, length;
    };
    const auto self = unsigned_of(::getpid());
    static const char source[] = "unwind me";
    char target[16] = {};
    Iovec local[2] = {{address(target), 3}, {address(target + 3), sizeof target - 3}};
    Iovec remote[2] = {{address(source), 6}, {address(source + 7), 2}};
    CHECK(call(nr_process_vm_readv, {self, address(local), 2, address(remote), 2, 0}) == 8);
    CHECK(std::memcmp(target, "unwindme", 8) == 0);
    remote[1] = {0x1000, 8};  // never mapped: what came before is read
    CHECK(call(nr_process_vm_readv, {self, address(local), 2, address(remote), 2, 0}) == 6);
    CHECK(call(nr_process_vm_readv, {self, address(local), 2, address(remote + 1), 1, 0}) == -efault);
    Iovec read_only = {address(source), 4};  // a destination that cannot be written
    CHECK(call(nr_process_vm_readv, {self, address(&read_only), 1, address(remote), 1, 0}) == -efault);
    CHECK(call(nr_process_vm_readv, {0, 0, 0, 0, 0, 0}) == -esrch);  // no process of the guest's
    CHECK(call(nr_process_vm_readv, {self, address(local), 2, address(remote), 1, 1}) == -einval);  // flags
}

TEST(uname_answers_as_android_15_s_kernel_in_the_emulator) {
    // The kernel of the SDK's Android 15 image (kernel-ranchu of android-35): a release of 5.13 or newer,
    // which ART's read-barrier build checks and apps read. Its release ends in -4k, for its pages; the
    // guest's are 16 KB, as getpagesize says, and so the release ends in -16k.
    struct {
        char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65];
    } names;
    std::memset(&names, 'x', sizeof names);
    CHECK(call(nr_uname, {address(&names)}) == 0);
    const auto text = [](const char (&field)[65]) { return std::string(field, ::strnlen(field, sizeof field)); };
    CHECK(text(names.sysname) == "Linux");
    CHECK(text(names.nodename) == "localhost");
    CHECK(text(names.release) == "6.6.30-android15-8-gdd9c02ccfe27-ab11987101-16k");
    CHECK(text(names.version) == "#1 SMP PREEMPT Tue Jun 18 20:50:32 UTC 2024");
    CHECK(text(names.machine) == "aarch64");
    CHECK(text(names.domainname) == "(none)");
}

TEST(priorities_affinity_and_capabilities_succeed_without_effect) {
    // Unity sets thread priorities and cores; libcap asks for capabilities. Accepted, and nothing on the host
    // changes: a nice value is only kept (getpriority), cores are kept nowhere, and an app has no capabilities.
    CHECK(call(nr_setpriority, {0, 0, 10}) == 0);  // PRIO_PROCESS, this process, nice 10
    CHECK(call(nr_setpriority, {0, unsigned_of(::getpid()), 0}) == 0);
    CHECK(call(nr_setpriority, {3, 0, 0}) == -einval);  // which is PRIO_PROCESS, PRIO_PGRP or PRIO_USER
    std::uint64_t mask = 1;                              // CPU 0
    CHECK(call(nr_sched_setaffinity, {0, sizeof mask, address(&mask)}) == 0);
    mask = 0;
    CHECK(call(nr_sched_setaffinity, {0, sizeof mask, address(&mask)}) == -einval);  // no CPU at all
    std::uint64_t all = 0;
    CHECK(call(nr_sched_getaffinity, {0, sizeof all, address(&all)}) == 8 && (all & 1) != 0 && all != 1);

    constexpr std::uint32_t version_3 = 0x2008'0522;  // _LINUX_CAPABILITY_VERSION_3: two sets of 32 bits
    struct {
        std::uint32_t version;
        std::int32_t pid;
    } header{version_3, 0};
    struct {
        std::uint32_t effective, permitted, inheritable;
    } sets[2];
    std::memset(sets, 0xff, sizeof sets);
    CHECK(call(nr_capget, {address(&header), address(sets)}) == 0);
    CHECK(std::all_of(reinterpret_cast<const std::uint8_t *>(sets), reinterpret_cast<const std::uint8_t *>(sets + 2),
                      [](std::uint8_t byte) { return byte == 0; }));
    CHECK(call(nr_capget, {address(&header), 0}) == 0);  // libcap's cap_init asks for the version this way
    header.version = 0x1234'5678;
    CHECK(call(nr_capget, {address(&header), address(sets)}) == -einval);
    CHECK(header.version == version_3);  // the kernel's version, for the next try
    CHECK(call(nr_capset, {address(&header), address(sets)}) == 0);  // nothing, which is what there is
    sets[0].effective = 1;                                            // CAP_CHOWN
    CHECK(call(nr_capset, {address(&header), address(sets)}) == -eperm);
}

/// The whole guest file `path`, read through the guest's syscalls; "error <n>" when it does not open.
std::string read_guest_file(const char *path) {
    const auto fd = open_guest(at_fdcwd, path, o_rdonly | o_cloexec);
    if (fd < 0) return "error " + std::to_string(-fd);
    std::string text;
    for (std::string part; !(part = read_text(fd, 1000)).empty() && !part.starts_with("error ");) text += part;
    call(nr_close, {unsigned_of(fd)});
    return text;
}

std::vector<std::string> lines_of(const std::string &text) {
    std::vector<std::string> lines;
    for (std::size_t start = 0, end; start < text.size(); start = end + 1) {
        end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        lines.push_back(text.substr(start, end - start));
    }
    return lines;
}

int cpu_count(const char *name) {
    int cpus = 0;
    std::size_t size = sizeof cpus;
    return ::sysctlbyname(name, &cpus, &size, nullptr, 0) == 0 ? cpus : -1;
}

TEST(the_cpu_files_count_the_device_s_cpus) {
    // bionic's sysconf(_SC_NPROCESSORS_CONF) and (_SC_NPROCESSORS_ONLN) read them, and count 1 without
    // them. "online" agrees with sched_getaffinity.
    CHECK(read_guest_file("/sys/devices/system/cpu/possible") == std::format("0-{}\n", cpu_count("hw.ncpu") - 1));
    CHECK(read_guest_file("/sys/devices/system/cpu/online") == std::format("0-{}\n", cpu_count("hw.activecpu") - 1));
    CHECK(read_guest_file("/sys/devices/system/cpu/present") == std::format("0-{}\n", cpu_count("hw.ncpu") - 1));
    CHECK(open_guest(at_fdcwd, "/sys/devices/system/cpu/online", o_wronly) == -eacces);
}

TEST(the_cores_are_numbered_little_first_and_the_big_ones_have_the_higher_clock_and_capacity) {
    // Unity reads cpuN/cpufreq/cpuinfo_max_freq and cpu_capacity to split big from little cores (a Pixel: cpu0-3
    // little, the rest big). The host's performance level 0 is the big cores, level 1 the little ones.
    const int total = cpu_count("hw.ncpu"), big = cpu_count("hw.perflevel0.physicalcpu"),
              little = std::max(0, cpu_count("hw.perflevel1.physicalcpu"));
    CHECK(total > 0 && big > 0);
    const int little_cores = big + little == total ? little : 0;
    for (int core = 0; core < total; ++core) {
        const std::string base = std::format("/sys/devices/system/cpu/cpu{}", core);
        const bool is_little = core < little_cores;
        CHECK(read_guest_file((base + "/cpufreq/cpuinfo_max_freq").c_str()) == (is_little ? "2110000\n" : "3780000\n"));
        CHECK(read_guest_file((base + "/cpu_capacity").c_str()) == (is_little ? "571\n" : "1024\n"));
    }
    CHECK(read_guest_file(std::format("/sys/devices/system/cpu/cpu{}/cpu_capacity", total).c_str()) == "error 2");
    CHECK(open_guest(at_fdcwd, "/sys/devices/system/cpu/cpu0/cpu_capacity", o_wronly) == -eacces);
}

TEST(the_cpu_folder_lists_the_cores_and_masks_as_android_15_does) {
    // Engines enumerate the cores by listing /sys/devices/system/cpu (Android 15's emulator: cpu0-3, cpufreq, cpuidle,
    // possible, present, online, offline, kernel_max, ...). Each cpuN links its cpufreq to the policy of its cluster.
    const int total = cpu_count("hw.ncpu");
    const auto fd = open_guest(at_fdcwd, "/sys/devices/system/cpu", o_rdonly | o_directory | o_cloexec);
    CHECK(fd >= 0);
    alignas(8) char buffer[4096];
    const auto size = call(nr_getdents64, {unsigned_of(fd), address(buffer), sizeof buffer});
    CHECK(size > 0);
    std::set<std::string> names;
    for (const auto &entry : entries_of(buffer, size)) names.insert(entry.name);
    std::set<std::string> wanted{".", "..", "cpufreq", "possible", "present", "online", "offline", "kernel_max"};
    for (int core = 0; core < total; ++core) wanted.insert(std::format("cpu{}", core));
    CHECK(names == wanted);
    CHECK(read_guest_file("/sys/devices/system/cpu/offline") == "\n");
    CHECK(read_guest_file("/sys/devices/system/cpu/kernel_max") == "31\n");
    CHECK(read_guest_file("/sys/devices/system/cpu/cpu0/online") == "1\n");
    CHECK(read_guest_file("/sys/devices/system/cpu/cpu0/topology/core_id") == "0\n");
    // the policy of cpu0's cluster names its cores
    const std::string related = read_guest_file("/sys/devices/system/cpu/cpu0/cpufreq/related_cpus");
    CHECK(related.starts_with("0") && related.ends_with("\n"));
    CHECK(read_guest_file("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq") ==
          read_guest_file("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq"));
}

TEST(the_cpu_folder_is_empty_not_thrown_when_it_cannot_be_made_and_is_read_only_when_it_is) {
    // A guest start must not terminate when the temporary folder cannot be written: the folder is then just not there.
    CHECK(apkrt::sys_cpu::make_in("/dev/null/nowhere").empty());
    Scratch scratch;
    const std::string made = apkrt::sys_cpu::make_in(scratch.host);
    CHECK(!made.empty());
    CHECK(::access((made + "/cpu0/cpu_capacity").c_str(), R_OK) == 0);
    struct stat status{};
    CHECK(::stat(made.c_str(), &status) == 0 && (status.st_mode & 0777) == 0555);  // no files created in its /sys
    CHECK(::stat((made + "/cpu0").c_str(), &status) == 0 && (status.st_mode & 0777) == 0555);
    // a folder of a process that is gone is swept
    const std::string gone = scratch.host + "/minato-sys-cpu-2147483646";
    CHECK(::mkdir(gone.c_str(), 0555) == 0);
    CHECK(!apkrt::sys_cpu::make_in(scratch.host).empty());
    CHECK(::access(gone.c_str(), F_OK) != 0);
    // the scratch folder is removed with rm -rf, which does not enter a read-only folder
    static_cast<void>(std::system(("chmod -R u+w '" + scratch.host + "'").c_str()));
}

TEST(a_leftover_the_sweep_cannot_walk_never_costs_a_process_its_cpu_folder) {
    // Every run leaves its folder (process::exit ends with _exit), so every start sweeps. When two start at once, one
    // removes a leftover while the other walks it, and the walk threw ("attempting recursion into .../cpu2: No such
    // file or directory"): the second process had no /sys/devices/system/cpu at all. A leftover nested deeper than
    // PATH_MAX fails the walk the same way (ENAMETOOLONG), every time.
    Scratch scratch;
    const std::string gone = scratch.host + "/minato-sys-cpu-2147483646";
    CHECK(::mkdir(gone.c_str(), 0755) == 0);
    int level = ::open(gone.c_str(), O_RDONLY | O_DIRECTORY);
    for (int depth = 0; level >= 0 && depth < 120; ++depth) {
        const int inner =
            ::mkdirat(level, "nnnnnnnnnn", 0755) == 0 ? ::openat(level, "nnnnnnnnnn", O_RDONLY | O_DIRECTORY) : -1;
        ::close(level);
        level = inner;
    }
    CHECK(level >= 0);
    if (level >= 0) ::close(level);
    CHECK(!apkrt::sys_cpu::make_in(scratch.host).empty());
    CHECK(::access(gone.c_str(), F_OK) != 0);  // and the leftover is still swept
    static_cast<void>(std::system(("chmod -R u+w '" + scratch.host + "'").c_str()));
}

TEST(a_forked_childs_exit_leaves_its_parents_cpu_folder) {
    // The exit handler that removes the folder is inherited by a forked child: its exit() removed the folder of the
    // parent, which still runs and reads its /sys through it.
    const std::string &made = apkrt::sys_cpu::folder();
    CHECK(!made.empty());
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child == 0) std::exit(0);  // exit, not _exit: the exit handlers run
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child);
    CHECK(::access(made.c_str(), F_OK) == 0);
}

TEST(linkerconfig_gives_libnativeloader_the_apexes_libraries) {
    // libnativeloader links an app's class loader namespace to an APEX's namespace for the public libraries this file
    // gives it, and to the system's for the rest (ADR-0033 e2b3). linkerconfig writes it on Android 15, the runtime
    // here, from its namespace table: the libraries of /system/etc/public.libraries.txt that com_android_art serves,
    // ICU's among them (ADR-0040 decision 2), and Conscrypt's JNI library.
    constexpr const char *path = "/linkerconfig/apex.libraries.config.txt";
    Scratch scratch;
    CHECK(read_guest_file(path) == "jni com_android_conscrypt libjavacrypto.so\n");  // no public list
    CHECK(::mkdir((scratch.host + "/system").c_str(), 0755) == 0);
    CHECK(::mkdir((scratch.host + "/system/etc").c_str(), 0755) == 0);
    if (FILE *file = std::fopen((scratch.host + "/system/etc/public.libraries.txt").c_str(), "w")) {
        std::fputs("# a comment\nlibc.so\nlibicu.so\nlibnativehelper.so 64\nlibz.so\n", file);
        std::fclose(file);
    }
    apkrt::vfs::mount("/system", scratch.host + "/system");
    CHECK(read_guest_file(path) ==
          "public com_android_art libnativehelper.so:libicu.so\njni com_android_conscrypt libjavacrypto.so\n");
    CHECK(open_guest(at_fdcwd, path, o_wronly) == -eacces);
}

TEST(proc_cpuinfo_names_the_features_the_guest_is_told_as_linux_writes_them) {
    // ADR-0047 c): one block for each online CPU, in the format of Linux's c_show (arch/arm64/kernel/cpuinfo.c): the
    // Features line names the bits of AT_HWCAP and AT_HWCAP2, BogoMIPS comes from the counter's frequency as Linux
    // derives it with Android's HZ of 250, and the MIDR fields are those Android 15 shows on Apple's hypervisor.
    std::uint64_t frequency = 0;
    std::size_t size = sizeof frequency;
    CHECK(::sysctlbyname("hw.tbfrequency", &frequency, &size, nullptr, 0) == 0);
    const std::uint64_t jiffy = frequency / 250;  // loops_per_jiffy
    const std::string features = apkrt::hwcap::features(apkrt::hwcap::guest());
    std::string wanted;
    for (int cpu = 0; cpu < cpu_count("hw.activecpu"); ++cpu) {
        wanted += std::format("processor\t: {}\nBogoMIPS\t: {}.{:02}\nFeatures\t: {}\nCPU implementer\t: 0x61\n"
                              "CPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0x000\nCPU revision\t: 0\n\n",
                              cpu, jiffy / 2000, jiffy / 20 % 100, features);
    }
    CHECK(read_guest_file("/proc/cpuinfo") == wanted);
    CHECK(wanted.find("BogoMIPS\t: 48.00\n") != std::string::npos);  // the 24 MHz counter of Apple's CPUs
    CHECK(open_guest(at_fdcwd, "/proc/cpuinfo", o_wronly) == -eacces);
}

/// A main stack for the files of /proc, as program.cpp gives one: 8 MiB.
struct MainStack {
    std::uint64_t low = 0, high = 0, start = 0;

    MainStack() {
        constexpr std::size_t size = 8 << 20;
        void *const memory = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        low = reinterpret_cast<std::uint64_t>(memory);
        high = low + size;
        start = high - 4096;
        apkrt::proc::set_main_stack(low, high, start);
        apkrt::proc::set_main_thread(::pthread_self(), "a-name-longer-than-fifteen");
    }
    ~MainStack() { ::munmap(reinterpret_cast<void *>(low), high - low); }
    MainStack(const MainStack &) = delete;
    MainStack &operator=(const MainStack &) = delete;
};

TEST(proc_self_stat_reads_as_linux_writes_it) {
    // bionic's pthread_getattr_np takes the main thread's stack from field 28 (startstack) and
    // /proc/self/maps; it aborts without them. The line has Linux's 52 fields (fs/proc/array.c).
    const MainStack stack;
    ::pthread_setname_np("");  // a thread that has not named itself has the program's name
    const std::string text = read_guest_file("/proc/self/stat");
    CHECK(text.ends_with('\n') && lines_of(text).size() == 1);
    const auto comm_begin = text.find(" ("), comm_end = text.rfind(") ");
    CHECK(comm_begin != std::string::npos && comm_end != std::string::npos);
    CHECK(text.substr(0, comm_begin) == std::to_string(::getpid()));
    // TASK_COMM_LEN: 15 characters and the NUL.
    CHECK(text.substr(comm_begin + 2, comm_end - comm_begin - 2) == "a-name-longer-t");
    std::vector<std::string> fields{std::to_string(::getpid()), "comm"};
    std::istringstream rest(text.substr(comm_end + 2));
    for (std::string field; rest >> field;) fields.push_back(field);
    CHECK(fields.size() == 52);
    CHECK(fields.size() >= 52 && fields[2] == "R" && fields[3] == std::to_string(::getppid()));
    CHECK(fields.size() >= 52 && fields[27] == std::to_string(stack.start));
    CHECK(fields.size() >= 52 && fields[24] == "18446744073709551615");  // rsslim: RLIM_INFINITY
    // The process's own number can stand for self, and the name follows the main thread's.
    ::pthread_setname_np("renamed");
    const std::string again = read_guest_file(std::format("/proc/{}/stat", ::getpid()).c_str());
    CHECK(again.find(" (renamed) R ") != std::string::npos);
    CHECK(read_guest_file("/proc/1/stat") == "error 2");  // other processes are not there
}

// Android's ProcessList gives an app process inet (3003) while it holds INTERNET, the user's everybody gid (9997) and
// the app's cache (20100) and shared (50100) gids. getgroups gives them as Linux does (a size of 0 asks for the count,
// a smaller one is EINVAL), and /proc/self/status's Groups line names the same list.
TEST(the_program_has_the_groups_android_gives_an_app) {
    constexpr std::uint64_t nr_getgroups = 158;
    const auto groups_line = [] {
        const std::string text = read_guest_file("/proc/self/status");
        const auto begin = text.find("\nGroups:\t");
        if (begin == std::string::npos) return std::string("none");
        const auto start = begin + 9;
        return text.substr(start, text.find('\n', start) - start);
    };
    std::uint32_t list[8] = {};
    CHECK(call(nr_getgroups, {0, 0}) == 4);
    CHECK(call(nr_getgroups, {3, address(&list[0])}) == -einval);
    CHECK(call(nr_getgroups, {~0ull, address(&list[0])}) == -einval);  // -1 as the int it is
    CHECK(call(nr_getgroups, {8, 0}) == -efault);
    CHECK(call(nr_getgroups, {8, address(&list[0])}) == 4);
    CHECK(list[0] == 3003 && list[1] == 9997 && list[2] == 20100 && list[3] == 50100 && list[4] == 0);
    CHECK(groups_line() == "3003 9997 20100 50100 ");
    apkrt::sockets::set_internet(false);  // an app without INTERNET has no inet
    CHECK(call(nr_getgroups, {8, address(&list[0])}) == 3);
    CHECK(list[0] == 9997 && list[1] == 20100 && list[2] == 50100);
    CHECK(groups_line() == "9997 20100 50100 ");
    apkrt::sockets::set_internet(true);
}

// ADR-0039 decision 3: /proc/self/cmdline reads the arguments where the program's start put them, as they are
// now, as Linux 6.6's get_mm_cmdline does. So app_process can rename the process as AndroidRuntime::setArgv0
// does, over the whole block; and a program that writes past the arguments' last NUL into the environment
// (setproctitle) shows its first string.
TEST(proc_self_cmdline_reads_the_arguments_as_they_are_now) {
    const MainStack stack;
    // As Linux's exec lays the start out: the strings of argv, then those of envp, at the top of the stack.
    const std::string arguments = std::string("/system/bin/app_process64\0--nice-name=io.example\0--x\0", 53);
    const std::string environment = std::string("A=1\0B=2\0", 8);
    char *const strings = reinterpret_cast<char *>(stack.high) - 128;
    std::memcpy(strings, (arguments + environment).data(), arguments.size() + environment.size());
    auto *const words = reinterpret_cast<std::uint64_t *>(stack.start);
    const std::size_t argument_starts[] = {0, 26, 49}, environment_starts[] = {53, 57};
    words[0] = 3;  // argc
    for (std::size_t index = 0; index < 3; ++index) words[1 + index] = address(strings + argument_starts[index]);
    words[4] = 0;
    for (std::size_t index = 0; index < 2; ++index) words[5 + index] = address(strings + environment_starts[index]);
    words[7] = 0;
    apkrt::proc::set_main_stack(stack.low, stack.high, stack.start);
    CHECK(read_guest_file("/proc/self/cmdline") == arguments);
    CHECK(read_guest_file(std::format("/proc/{}/cmdline", ::getpid()).c_str()) == arguments);
    CHECK(apkrt::proc::program_name() == "/system/bin/app_process64");  // getprogname(), syslog's default tag

    // setArgv0: the block cleared, the name at its start; the NULs up to the old end stay part of the file.
    std::memset(strings, 0, arguments.size());
    std::memcpy(strings, "io.example", 10);
    CHECK(read_guest_file("/proc/self/cmdline") == "io.example" + std::string(arguments.size() - 10, '\0'));
    CHECK(apkrt::proc::program_name() == "io.example");

    // setproctitle: the last byte of the arguments is no NUL now, so the file is the first string with its NUL,
    // which may reach into the environment, but not past its end.
    const std::string title = "a title of 56 characters, past the arguments' last byte";
    CHECK(title.size() > arguments.size() && title.size() < arguments.size() + environment.size());
    std::memcpy(strings, title.c_str(), title.size() + 1);
    CHECK(read_guest_file("/proc/self/cmdline") == title + std::string(1, '\0'));
    const std::string longer(arguments.size() + environment.size() + 5, 't');
    std::memcpy(strings, longer.c_str(), longer.size() + 1);
    CHECK(read_guest_file("/proc/self/cmdline") == longer.substr(0, arguments.size() + environment.size()));
}

// A library's LOAD segment is named in /proc/self/maps over the file pages Android's linker maps for it
// (linker_phdr.cpp LoadSegments): from its first page, p_offset - page_start(p_offset) + p_filesz bytes. lld's
// .bss-only LOAD after the RELRO one in the NDK's default layout (p_offset 0x23e8, p_filesz 0) starts inside a page,
// so Android maps that page from the file and names it; a .bss-only LOAD on its own page maps no file page.
TEST(a_bss_only_load_segment_that_starts_inside_a_page_is_named_over_that_page) {
    using apkrt::proc::segment_file_end;
    CHECK(segment_file_end(0x23e8, 0, 0xc000, 0x4000) == 0x10000);    // vaddr 0xe3e8 on 16 KiB pages
    CHECK(segment_file_end(0x23e8, 0, 0xe000, 0x1000) == 0xf000);     // the same on 4 KiB pages
    CHECK(segment_file_end(0xc000, 0, 0xc000, 0x4000) == 0xc000);     // on its own page: none
    CHECK(segment_file_end(0x2110, 0x2d8, 0x8000, 0x4000) == 0xc000);  // with file bytes: up to their last page
    CHECK(segment_file_end(0, 0xe10, 0, 0x4000) == 0x4000);
}

TEST(proc_self_maps_shows_the_main_stack_and_no_host_path) {
    // Every mapping in Linux's format (show_map_vma), byte for byte: the name, where there is one, after
    // spaces up to column 73. The main stack is [stack]; whatever only the host maps (its libraries, its
    // own code) is anonymous, so that no host path reaches the guest. The guest's own objects come in the
    // fixture kernel-test, which has some.
    const MainStack stack;
    const auto lines = lines_of(read_guest_file("/proc/self/maps"));
    CHECK(lines.size() > 10);
    const std::regex format("([0-9a-f]{8,})-([0-9a-f]{8,}) [r-][w-][x-][ps] ([0-9a-f]{8,}) [0-9a-f]{2,}:[0-9a-f]{2,} "
                            "[0-9]+ ");
    std::uint64_t previous_end = 0;
    int stacks = 0;
    bool code_found = false;
    const auto code = reinterpret_cast<std::uint64_t>(&read_guest_file);
    for (const auto &line : lines) {
        std::smatch match;
        const bool prefix = std::regex_search(line, match, format, std::regex_constants::match_continuous);
        CHECK(prefix);
        if (!prefix) continue;
        const auto begin = std::stoull(match[1].str(), nullptr, 16), end = std::stoull(match[2].str(), nullptr, 16);
        CHECK(begin < end && begin >= previous_end);
        previous_end = end;
        const auto prefix_length = static_cast<std::size_t>(match.length());
        const std::string name = line.substr(prefix_length);
        if (name.empty()) {
            if (begin <= code && code < end) code_found = true;
            continue;
        }
        CHECK(line.size() > 73 && line[72] == ' ' && line[73] != ' ');
        CHECK(prefix_length + name.find_first_not_of(' ') == 73);
        CHECK(line.substr(73) == "[stack]");
        if (line.substr(73) == "[stack]") {
            ++stacks;
            CHECK(begin == stack.low && end == stack.high);
        }
    }
    CHECK(stacks == 1);
    CHECK(code_found);  // the test's own code is in an anonymous mapping
}

// ART's run-test 071-dexfile-map-clean (ADR-0033 c1) reads /proc/self/smaps: a file the guest maps is named in maps
// and smaps by its guest path, with its offset, and smaps follows each line with Linux 6.6's sizes, as Android 15's
// emulator writes them. A page read through a private mapping of a written-back file stays clean and one written
// there is dirty; one never touched counts while the file's page is cached, as Linux's fault-around maps it. An unmap
// forgets the name, also where the host maps next, and mremap moves it with the pages it moves, at their offsets.
TEST(proc_self_smaps_names_a_files_mapping_and_counts_its_dirty_pages) {
    const Scratch scratch;
    const auto file = open_guest(at_fdcwd, "./mapped", o_rdwr | o_creat | o_cloexec, 0600);
    CHECK(file >= 0);
    CHECK(write_text(file, std::string(4 * page, 'm')) == static_cast<long>(4 * page));
    CHECK(call(nr_fsync, {unsigned_of(file)}) == 0);  // written back, as the run-test's sync does
    const auto mapped = static_cast<std::uint64_t>(
        call(nr_mmap, {0, 3 * page, prot_read | prot_write, map_private, unsigned_of(file), page}));
    CHECK(mapped % page == 0);
    CHECK(*reinterpret_cast<volatile char *>(mapped) == 'm');        // read: clean
    *reinterpret_cast<volatile char *>(mapped + page) = 'w';         // written: a private copy, dirty
    const auto header = std::format("{:08x}-{:08x} rw-p {:08x} ", mapped, mapped + 3 * page, page);
    const auto find = [&](const std::vector<std::string> &lines, const std::string &start) {
        return std::find_if(lines.begin(), lines.end(), [&](const std::string &line) { return line.starts_with(start); });
    };
    const auto maps = lines_of(read_guest_file("/proc/self/maps"));
    const auto line = find(maps, header);
    CHECK(line != maps.end() && line->ends_with(" /data/local/tmp/mapped") && line->size() > 73 &&
          line->substr(73) == "/data/local/tmp/mapped");
    const auto smaps = lines_of(read_guest_file("/proc/self/smaps"));
    auto at = find(smaps, header);
    CHECK(at != smaps.end());
    const char *const names[] = {"Size", "KernelPageSize", "MMUPageSize", "Rss", "Pss", "Pss_Dirty", "Shared_Clean",
                                 "Shared_Dirty", "Private_Clean", "Private_Dirty", "Referenced", "Anonymous", "KSM",
                                 "LazyFree", "AnonHugePages", "ShmemPmdMapped", "FilePmdMapped", "Shared_Hugetlb",
                                 "Private_Hugetlb", "Swap", "SwapPss", "Locked"};
    std::map<std::string, std::uint64_t> sizes;
    for (const char *name : names) {
        if (at == smaps.end() || ++at == smaps.end()) break;
        // The name, then the number in kB, right-aligned to column 24, as SEQ_PUT_DEC writes it.
        CHECK(at->starts_with(std::string(name) + ":") && at->size() == 27 && at->ends_with(" kB") &&
              (*at)[23] != ' ');
        sizes[name] = std::stoull(at->substr(std::string(name).size() + 1, 23 - std::string(name).size()));
    }
    CHECK(at != smaps.end() && ++at != smaps.end() && *at == "THPeligible:           0");
    CHECK(at != smaps.end() && ++at != smaps.end() && *at == "VmFlags: rd wr mr mw me ac ");
    const std::uint64_t kb = page / 1024;
    CHECK(sizes["Size"] == 3 * kb && sizes["KernelPageSize"] == kb && sizes["MMUPageSize"] == kb);
    CHECK(sizes["Rss"] >= 2 * kb && sizes["Rss"] <= 3 * kb && sizes["Pss"] == sizes["Rss"]);
    CHECK(sizes["Private_Clean"] == sizes["Rss"] - kb && sizes["Private_Dirty"] == kb && sizes["Pss_Dirty"] == kb);
    CHECK(sizes["Shared_Clean"] == 0 && sizes["Shared_Dirty"] == 0 && sizes["Swap"] == 0);
    const auto named = [&](std::uint64_t begin, std::uint64_t end, std::uint64_t offset) {
        const auto lines = lines_of(read_guest_file("/proc/self/maps"));
        const auto found = find(lines, std::format("{:08x}-{:08x} rw-p {:08x} ", begin, end, offset));
        return found != lines.end() && found->ends_with(" /data/local/tmp/mapped");
    };
    // mremap moves the name with the pages: all three, then the last one alone, at its own offset.
    const auto target = static_cast<std::uint64_t>(
        call(nr_mmap, {0, 3 * page, prot_read, map_private | map_anonymous, ~std::uint64_t{0}, 0}));
    const auto last = static_cast<std::uint64_t>(
        call(nr_mmap, {0, page, prot_read, map_private | map_anonymous, ~std::uint64_t{0}, 0}));
    CHECK(call(nr_mremap, {mapped, 3 * page, 3 * page, mremap_maymove | mremap_fixed, target}) ==
          static_cast<long>(target));
    CHECK(read_guest_file("/proc/self/maps").find(header) == std::string::npos);
    CHECK(named(target, target + 3 * page, page));
    CHECK(call(nr_mremap, {target + 2 * page, page, page, mremap_maymove | mremap_fixed, last}) ==
          static_cast<long>(last));
    CHECK(named(target, target + 2 * page, page) && named(last, last + page, 3 * page));
    // An unmap forgets it: of the first page, the rest keeps the name at the file's next offset; then all of it, so
    // that what the host maps there next, as the runtime's own memory, is no file of the guest's.
    CHECK(call(nr_munmap, {target, page}) == 0);
    CHECK(named(target + page, target + 2 * page, 2 * page));
    CHECK(call(nr_munmap, {last, page}) == 0);
    CHECK(call(nr_munmap, {target + page, page}) == 0);
    void *const host = ::mmap(reinterpret_cast<void *>(target), 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                              -1, 0);  // a hint, which Darwin keeps while the range is free
    CHECK(host == reinterpret_cast<void *>(target));
    CHECK(read_guest_file("/proc/self/maps").find("/data/local/tmp/mapped") == std::string::npos);
    ::munmap(host, 2 * page);
    call(nr_close, {unsigned_of(file)});
}

// A region the host shares with another task, here a child after fork, holds shared pages in smaps, as Linux counts a
// page that more than one process maps. Its line says "p" like every line, so its VmFlags are a private mapping's.
TEST(proc_self_smaps_counts_the_pages_another_task_shares) {
    const Scratch scratch;
    auto *const region = static_cast<char *>(
        ::mmap(nullptr, 4 * page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0));
    CHECK(region != MAP_FAILED);
    CHECK(::mprotect(region, page, PROT_NONE) == 0 && ::mprotect(region + 3 * page, page, PROT_NONE) == 0);
    region[page] = 1;
    region[2 * page] = 1;
    int ends[2];
    CHECK(::pipe(ends) == 0);
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(ends[1]);
        char byte;
        ::_exit(static_cast<int>(::read(ends[0], &byte, 1)));  // shares the region until the parent closes the pipe
    }
    CHECK(child > 0);
    const auto begin = reinterpret_cast<std::uint64_t>(region + page);
    const auto smaps = lines_of(read_guest_file("/proc/self/smaps"));
    ::close(ends[1]);
    ::close(ends[0]);
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    ::munmap(region, 4 * page);
    const auto at = std::find_if(smaps.begin(), smaps.end(), [&](const std::string &line) {
        return line.starts_with(std::format("{:08x}-{:08x} rw-p ", begin, begin + 2 * page));
    });
    CHECK(at != smaps.end());
    std::map<std::string, std::uint64_t> sizes;
    std::string flags;
    for (auto line = at == smaps.end() ? at : std::next(at); line != smaps.end(); ++line) {
        if (line->starts_with("VmFlags:")) {
            flags = *line;
            break;
        }
        if (const auto colon = line->find(':'); colon != std::string::npos && line->ends_with(" kB")) {
            sizes[line->substr(0, colon)] = std::stoull(line->substr(colon + 1));
        }
    }
    const std::uint64_t kb = page / 1024;
    CHECK(sizes["Rss"] == 2 * kb && sizes["Shared_Dirty"] == 2 * kb);
    CHECK(sizes["Shared_Clean"] == 0 && sizes["Private_Clean"] == 0 && sizes["Private_Dirty"] == 0);
    CHECK(flags == "VmFlags: rd wr mr mw me ac ");
}

TEST(androids_links_show_as_links_and_name_their_targets) {
    // getCanonicalPath of an app's files folder is /data/data/<package>/files on Android 15 (the pad-test
    // probe): bionic's realpath reads /proc/self/fd of an O_PATH descriptor, which names the file after the link.
    const Scratch scratch;
    CHECK(::mkdir((scratch.host + "/app").c_str(), 0700) == 0);
    apkrt::vfs::mount("/data/user/0/io.example", scratch.host + "/app");  // as GuestStart mounts it
    const auto file = open_guest(at_fdcwd, "/data/user/0/io.example/a", o_creat | o_wronly, 0600);
    CHECK(file >= 0);
    char text[64] = {};
    const auto fd_path = std::format("/proc/self/fd/{}", file);
    const auto length = call(nr_readlinkat, {at_fdcwd, address(fd_path.c_str()), address(text), sizeof text});
    CHECK(length > 0 && std::string(text, static_cast<std::size_t>(length)) == "/data/data/io.example/a");
    call(nr_close, {unsigned_of(file)});
    const auto target = [&](const char *link) {
        const auto got = call(nr_readlinkat, {at_fdcwd, address(link), address(text), sizeof text});
        return got < 0 ? std::string("error") : std::string(text, static_cast<std::size_t>(got));
    };
    CHECK(target("/data/user/0") == "/data/data");
    CHECK(target("/sdcard") == "/storage/self/primary");
    CHECK(target("/storage/self/primary") == "/storage/emulated/0");
    // Conscrypt's CA certificates (ADR-0046 decision 4): a folder on Android 15, a link to its APEX folder here.
    CHECK(target("/system/etc/security/cacerts") == "/apex/com.android.conscrypt/cacerts");
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/sdcard"), address(&status), at_symlink_nofollow}) == 0);
    CHECK((status.mode & 0170000) == 0120000 && status.size == 21);
    CHECK(::mkdir((scratch.host + "/external").c_str(), 0700) == 0);
    apkrt::vfs::mount("/storage/emulated/0", scratch.host + "/external");
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/sdcard"), address(&status), 0}) == 0);
    CHECK((status.mode & 0170000) == 0040000);  // stat follows both links to the folder
    CHECK(call(nr_readlinkat, {at_fdcwd, address("/sdcard"), address(text), 4}) == 4 && std::string(text, 4) == "/sto");
    // readlinkat's size is an int: the bits above it are not part of it.
    CHECK(call(nr_readlinkat, {at_fdcwd, address("/sdcard"), address(text), 0x1'0000'0004}) == 4);
    // A trailing "/" or "." follows the link, which lstat and readlink then do not see (EINVAL: a folder).
    for (const char *folder : {"/sdcard/", "/sdcard/."}) {
        CHECK(call(nr_newfstatat, {at_fdcwd, address(folder), address(&status), at_symlink_nofollow}) == 0);
        CHECK((status.mode & 0170000) == 0040000);
        CHECK(call(nr_readlinkat, {at_fdcwd, address(folder), address(text), sizeof text}) == -einval);
    }
}

TEST(a_path_descriptor_through_androids_links_names_the_target_in_proc_self_fd) {
    // File.getCanonicalPath is libcore's canonicalize over bionic's realpath, which opens the path with O_PATH and
    // reads /proc/self/fd/<n>: on Android 15's emulator "/sdcard" and "/storage/self/primary" come out as
    // /storage/emulated/0, also below them (apk-runner-35: system-services-test's canonical lines).
    constexpr std::uint64_t o_path = 010000000;
    const Scratch scratch;
    CHECK(::mkdir((scratch.host + "/files").c_str(), 0700) == 0);
    CHECK(::mkdir((scratch.host + "/app").c_str(), 0700) == 0);
    apkrt::vfs::mount("/storage/emulated/0/Android/data/io.example", scratch.host + "/files");
    apkrt::vfs::mount("/data/user/0/io.example", scratch.host + "/app");  // as GuestStart mounts them
    const auto canonical = [&](const char *path) {
        const auto fd = open_guest(at_fdcwd, path, o_path | o_cloexec);
        if (fd < 0) return std::format("error {}", fd);
        char text[256] = {};
        const auto fd_path = std::format("/proc/self/fd/{}", fd);
        const auto length = call(nr_readlinkat, {at_fdcwd, address(fd_path.c_str()), address(text), sizeof text});
        call(nr_close, {unsigned_of(fd)});
        return length < 0 ? std::format("readlink error {}", length)
                          : std::string(text, static_cast<std::size_t>(length));
    };
    CHECK(canonical("/storage/emulated/0/Android/data/io.example") == "/storage/emulated/0/Android/data/io.example");
    CHECK(canonical("/sdcard/Android/data/io.example") == "/storage/emulated/0/Android/data/io.example");
    CHECK(canonical("/storage/self/primary/Android/data/io.example") ==
          "/storage/emulated/0/Android/data/io.example");
    CHECK(canonical("/sdcard/Android/data") == "/storage/emulated/0/Android/data");
    CHECK(canonical("/sdcard/Android") == "/storage/emulated/0/Android");
    CHECK(canonical("/sdcard") == "/storage/emulated/0");
    CHECK(canonical("/storage/self/primary") == "/storage/emulated/0");
    CHECK(canonical("/sdcard/Android/../Android/data") == "/storage/emulated/0/Android/data");
    CHECK(canonical("/data/user/0") == "/data/data");
}

TEST(a_path_of_path_max_bytes_is_too_long) {
    // getname: PATH_MAX (4096) bytes with the NUL; one byte fewer is a path, here of folders that are not there.
    constexpr std::int64_t enametoolong = 36;
    const Scratch scratch;
    std::string path;
    while (path.size() < 4095) path += "/x";
    path.resize(4095);
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address(path.c_str()), address(&status), 0}) == -enoent);
    path += 'x';
    CHECK(call(nr_newfstatat, {at_fdcwd, address(path.c_str()), address(&status), 0}) == -enametoolong);
    CHECK(open_guest(at_fdcwd, path.c_str(), o_rdonly) == -enametoolong);
    char text[16];
    CHECK(call(nr_readlinkat, {at_fdcwd, address(path.c_str()), address(text), sizeof text}) == -enametoolong);
    std::string proc = "/proc/self/stat";  // a file the runtime writes itself, then slashes past PATH_MAX
    proc.resize(4096, '/');
    CHECK(open_guest(at_fdcwd, proc.c_str(), o_rdonly) == -enametoolong);
}

// --- Memory (ActivityManager.getMemoryInfo, sysconf, engines) -------------------------------------------------------

/// Android 15's /proc/meminfo on the emulator (kernel 6.6, arm64): these lines in this order, each name with its colon
/// padded to 16 characters, the value right-aligned in 8 or more, then " kB" [verified: cat on the emulator,
/// 2026-10-07].
constexpr const char *meminfo_names[] = {
    "MemTotal", "MemFree", "MemAvailable", "Buffers", "Cached", "SwapCached", "Active", "Inactive", "Active(anon)",
    "Inactive(anon)", "Active(file)", "Inactive(file)", "Unevictable", "Mlocked", "SwapTotal", "SwapFree", "Dirty",
    "Writeback", "AnonPages", "Mapped", "Shmem", "KReclaimable", "Slab", "SReclaimable", "SUnreclaim", "KernelStack",
    "ShadowCallStack", "PageTables", "SecPageTables", "NFS_Unstable", "Bounce", "WritebackTmp", "CommitLimit",
    "Committed_AS", "VmallocTotal", "VmallocUsed", "VmallocChunk", "Percpu", "AnonHugePages", "ShmemHugePages",
    "ShmemPmdMapped", "FileHugePages", "FilePmdMapped", "CmaTotal", "CmaFree"};

std::uint64_t host_memory() {
    std::uint64_t bytes = 0;
    std::size_t size = sizeof bytes;
    return ::sysctlbyname("hw.memsize", &bytes, &size, nullptr, 0) == 0 ? bytes : 0;
}

TEST(proc_meminfo_has_android_15s_lines_with_the_hosts_memory) {
    // ActivityManager's MemInfoReader takes MemTotal, MemFree and Cached (availMem is free plus cached), Unity and
    // others MemAvailable: the host's memory, with free <= available <= total.
    const auto lines = lines_of(read_guest_file("/proc/meminfo"));
    CHECK(lines.size() == std::size(meminfo_names));
    std::map<std::string, std::uint64_t> values;
    for (std::size_t index = 0; index < lines.size() && index < std::size(meminfo_names); ++index) {
        const std::string &line = lines[index];
        const std::string name = std::string(meminfo_names[index]) + ":";
        // The value's field: spaces, then digits, at least 8 characters from column 16 to " kB".
        const std::string field = line.size() > 19 ? line.substr(16, line.size() - 19) : std::string();
        const auto digits = field.find_first_not_of(' ');
        CHECK(line.starts_with(name) && line.find_first_not_of(' ', name.size()) >= 16 && line.ends_with(" kB") &&
              field.size() >= 8 && digits != std::string::npos &&
              field.find_first_not_of("0123456789", digits) == std::string::npos);
        values[meminfo_names[index]] = std::strtoull(line.c_str() + 16, nullptr, 10);
    }
    CHECK(values["MemTotal"] == host_memory() / 1024);
    CHECK(values["MemFree"] > 0 && values["MemFree"] <= values["MemAvailable"]);
    CHECK(values["MemAvailable"] <= values["MemTotal"]);
    CHECK(values["Cached"] == values["MemAvailable"] - values["MemFree"]);
    CHECK(values["Buffers"] == 0 && values["SwapTotal"] == 0 && values["SwapFree"] == 0);
    CHECK(values["VmallocTotal"] == 257687552);  // arm64's with 48-bit addresses
    CHECK(open_guest(at_fdcwd, "/proc/meminfo", o_wronly) == -eacces);  // 0444, also for root
}

TEST(sysinfo_gives_linuxs_struct_with_the_memory_of_proc_meminfo) {
    // bionic's sysconf(_SC_PHYS_PAGES) and (_SC_AVPHYS_PAGES) read sysinfo. On 64 bits Linux gives bytes: mem_unit 1.
    struct LinuxSysinfo {
        std::int64_t uptime;
        std::uint64_t loads[3];
        std::uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
        std::uint16_t procs, pad;
        std::uint64_t totalhigh, freehigh;
        std::uint32_t mem_unit;
        char rest[4];
    };
    static_assert(sizeof(LinuxSysinfo) == 112 && offsetof(LinuxSysinfo, totalhigh) == 88 &&
                  offsetof(LinuxSysinfo, mem_unit) == 104);
    constexpr std::uint64_t nr_sysinfo = 179;
    LinuxSysinfo info;
    std::memset(&info, 0xff, sizeof info);
    CHECK(call(nr_sysinfo, {address(&info)}) == 0);
    CHECK(info.mem_unit == 1 && info.totalram == host_memory());
    CHECK(info.freeram > 0 && info.freeram <= info.totalram);
    CHECK(info.uptime > 0 && info.procs >= 1);
    CHECK(info.sharedram == 0 && info.bufferram == 0 && info.totalswap == 0 && info.freeswap == 0);
    CHECK(info.totalhigh == 0 && info.freehigh == 0);
    CHECK(call(nr_sysinfo, {0}) == -efault);
}

TEST(proc_self_fd_links_name_what_the_descriptors_refer_to) {
    // bionic's realpath opens the path and asks readlink of /proc/self/fd/<n>; the guest sees its own
    // paths there, and for what has none Linux's names.
    const Scratch scratch;
    const auto file = open_guest(at_fdcwd, "./named", o_rdwr | o_creat | o_cloexec, 0600);
    CHECK(file >= 0);
    const auto link = [](const std::string &path, std::size_t size = 256) {
        std::string buffer(size, '\0');
        const auto length = call(nr_readlinkat, {at_fdcwd, address(path.c_str()), address(buffer.data()), size});
        return length < 0 ? "error " + std::to_string(-length) : buffer.substr(0, static_cast<std::size_t>(length));
    };
    CHECK(link(std::format("/proc/self/fd/{}", file)) == "/data/local/tmp/named");
    CHECK(link(std::format("/proc/{}/fd/{}", ::getpid(), file)) == "/data/local/tmp/named");
    CHECK(link(std::format("/proc/self/fd/{}", file), 9) == "/data/loc");  // cut, as readlink does
    int ends[2];
    guest_pipe(ends);
    CHECK(std::regex_match(link(std::format("/proc/self/fd/{}", ends[0])), std::regex("pipe:\\[[0-9]+\\]")));
    const auto counter = call(nr_eventfd2, {0, 0});
    CHECK(link(std::format("/proc/self/fd/{}", counter)) == "anon_inode:[eventfd]");
    const auto epoll = call(nr_epoll_create1, {0});
    CHECK(link(std::format("/proc/self/fd/{}", epoll)) == "anon_inode:[eventpoll]");
    const auto stat = open_guest(at_fdcwd, "/proc/self/stat", o_rdonly);
    CHECK(link(std::format("/proc/self/fd/{}", stat)) == std::format("/proc/{}/stat", ::getpid()));
    CHECK(link("/proc/self/fd/999") == "error 2");
    for (const auto fd : {file, std::int64_t{ends[0]}, std::int64_t{ends[1]}, counter, epoll, stat}) {
        call(nr_close, {unsigned_of(fd)});
    }
}

TEST(proc_self_exe_cwd_and_root_name_the_program_and_its_folders) {
    // The Unity test APK probe: Unity and FMOD read /proc/self/exe and /proc/self/cwd. Linux names the file the program's
    // exec ran, /system/bin/app_process64 for an app, the working directory and the root.
    const Scratch scratch;
    const auto link = [](const std::string &path, std::size_t size = 256) {
        std::string buffer(size, '\0');
        const auto length = call(nr_readlinkat, {at_fdcwd, address(path.c_str()), address(buffer.data()), size});
        return length < 0 ? "error " + std::to_string(-length) : buffer.substr(0, static_cast<std::size_t>(length));
    };
    apkrt::proc::set_executable("/system/bin/app_process64");
    CHECK(link("/proc/self/exe") == "/system/bin/app_process64");
    CHECK(link(std::format("/proc/{}/exe", ::getpid())) == "/system/bin/app_process64");
    CHECK(link("/proc/self/exe", 7) == "/system");  // cut, as readlink does
    CHECK(link("/proc/self/cwd") == "/data/local/tmp");
    apkrt::vfs::set_working_directory("/");
    CHECK(link("/proc/self/cwd") == "/");
    CHECK(link("/proc/self/root") == "/");
    // A relative start resolves from the working directory then, as exec's file does.
    apkrt::vfs::set_working_directory("/data/local/tmp");
    apkrt::proc::set_executable("./kernel-test");
    apkrt::vfs::set_working_directory("/");
    CHECK(link("/proc/self/exe") == "/data/local/tmp/kernel-test");
    CHECK(link("/proc/self/nothing") == std::format("error {}", enoent));
}

// --- Record locks (fcntl F_GETLK, F_SETLK and F_SETLKW) ---------------------------------------------------------
// SQLite's unix VFS locks a database's bytes with them (os_unix.c), FileChannel.lock waits with F_SETLKW. A process's
// own locks never conflict, as on Linux, so a host child process holds or looks at the other side here.

constexpr std::uint64_t f_getlk = 5, f_setlk = 6, f_setlkw = 7;
constexpr std::int16_t f_rdlck = 0, f_wrlck = 1, f_unlck = 2;

/// Linux's struct flock on arm64 (include/uapi/asm-generic/fcntl.h).
struct LinuxFlock {
    std::int16_t type = 0;
    std::int16_t whence = 0;
    std::int64_t start = 0;
    std::int64_t length = 0;
    std::int32_t pid = 0;
};
static_assert(sizeof(LinuxFlock) == 32 && offsetof(LinuxFlock, start) == 8 && offsetof(LinuxFlock, pid) == 24);

LinuxFlock flock_of(std::int16_t type, std::int64_t start, std::int64_t length, std::int16_t whence = 0) {
    LinuxFlock lock;
    lock.type = type;
    lock.whence = whence;
    lock.start = start;
    lock.length = length;
    return lock;
}

/// What a host child process's F_GETLK sees for an exclusive lock on `length` bytes at `start` of the host file
/// `path`: Darwin's struct flock, which names the lock in the way.
struct flock seen_from_outside(const std::string &path, off_t start, off_t length) {
    int answer[2];
    CHECK(::pipe(answer) == 0);
    const pid_t child = ::fork();
    if (child == 0) {
        struct flock lock{};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        lock.l_start = start;
        lock.l_len = length;
        const int fd = ::open(path.c_str(), O_RDWR);
        if (fd < 0 || ::fcntl(fd, F_GETLK, &lock) != 0) lock.l_type = -1;
        static_cast<void>(::write(answer[1], &lock, sizeof lock));
        ::_exit(0);
    }
    struct flock lock{};
    CHECK(::read(answer[0], &lock, sizeof lock) == static_cast<ssize_t>(sizeof lock));
    int status = 0;
    ::waitpid(child, &status, 0);
    ::close(answer[0]);
    ::close(answer[1]);
    return lock;
}

/// A host child process that holds an exclusive lock on `length` bytes at `start` of the host file `path` until
/// release().
class Holder {
public:
    Holder(const std::string &path, off_t start, off_t length) {
        int ready[2];
        CHECK(::pipe(ready) == 0 && ::pipe(control_) == 0);
        pid_ = ::fork();
        if (pid_ == 0) {
            struct flock lock{};
            lock.l_type = F_WRLCK;
            lock.l_whence = SEEK_SET;
            lock.l_start = start;
            lock.l_len = length;
            const int fd = ::open(path.c_str(), O_RDWR);
            const char held = fd >= 0 && ::fcntl(fd, F_SETLK, &lock) == 0 ? 'y' : 'n';
            static_cast<void>(::write(ready[1], &held, 1));
            char byte;
            static_cast<void>(::read(control_[0], &byte, 1));
            ::_exit(0);
        }
        char held = 0;
        CHECK(::read(ready[0], &held, 1) == 1 && held == 'y');
        ::close(ready[0]);
        ::close(ready[1]);
    }
    ~Holder() {
        release();
        ::close(control_[0]);
        ::close(control_[1]);
    }
    Holder(const Holder &) = delete;
    Holder &operator=(const Holder &) = delete;

    pid_t pid() const { return pid_; }

    void release() {
        if (pid_ <= 0) return;
        static_cast<void>(::write(control_[1], "x", 1));
        int status = 0;
        ::waitpid(pid_, &status, 0);
        pid_ = -1;
    }

private:
    pid_t pid_ = -1;
    int control_[2] = {-1, -1};
};

TEST(record_locks_take_linuxs_struct_flock) {
    // SQLite's pending byte at 1 GiB, its reserved byte and its shared range: other processes see the guest's locks
    // where it put them, and the guest's own never get in its way.
    const Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/database", o_creat | o_rdwr, 0600);
    auto pending = flock_of(f_wrlck, 0x40000000, 1);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_setlk, address(&pending)}) == 0);
    auto shared = flock_of(f_rdlck, 2, 510, 1 /* SEEK_CUR */);  // at offset 0, so bytes 2 to 511
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_setlk, address(&shared)}) == 0);
    auto own = flock_of(f_wrlck, 0, 0);  // the whole file: only the process's own locks are there
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_getlk, address(&own)}) == 0);
    CHECK(own.type == f_unlck && own.start == 0 && own.length == 0);
    const std::string path = scratch.host + "/database";
    const auto exclusive = seen_from_outside(path, 0x40000000, 1);
    CHECK(exclusive.l_type == F_WRLCK && exclusive.l_start == 0x40000000 && exclusive.l_len == 1 &&
          exclusive.l_pid == ::getpid());
    const auto read_lock = seen_from_outside(path, 0, 100);
    CHECK(read_lock.l_type == F_RDLCK && read_lock.l_start == 2 && read_lock.l_len == 510);
    auto unlock = flock_of(f_unlck, 0, 0);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_setlk, address(&unlock)}) == 0);
    CHECK(seen_from_outside(path, 0, 0).l_type == F_UNLCK);
    call(nr_close, {unsigned_of(fd)});
}

TEST(another_processs_record_lock_answers_as_on_linux) {
    // F_GETLK names it in Linux's struct flock; F_SETLK in its way fails with EAGAIN.
    const Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/shm", o_creat | o_rdwr, 0600);
    Holder holder(scratch.host + "/shm", 120, 8);
    auto probe = flock_of(f_rdlck, 0, 0);
    probe.pid = -1;
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_getlk, address(&probe)}) == 0);
    CHECK(probe.type == f_wrlck && probe.whence == 0 && probe.start == 120 && probe.length == 8 &&
          probe.pid == holder.pid());
    auto taken = flock_of(f_rdlck, 127, 1);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_setlk, address(&taken)}) == -eagain);
    auto beside = flock_of(f_wrlck, 128, 1);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_setlk, address(&beside)}) == 0);
    call(nr_close, {unsigned_of(fd)});
}

TEST(f_setlkw_waits_until_the_lock_is_let_go) {
    const Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/channel", o_creat | o_rdwr, 0600);
    Holder holder(scratch.host + "/channel", 0, 1);
    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        holder.release();
    });
    const auto started = std::chrono::steady_clock::now();
    auto lock = flock_of(f_wrlck, 0, 1);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_setlkw, address(&lock)}) == 0);
    CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(90));
    releaser.join();
    CHECK(seen_from_outside(scratch.host + "/channel", 0, 1).l_type == F_WRLCK);
    call(nr_close, {unsigned_of(fd)});
}

TEST(record_locks_check_their_arguments_as_linux) {
    // flock_to_posix_lock and fcntl_getlk: a type or whence Linux does not have is EINVAL, as is F_GETLK of F_UNLCK;
    // a read lock needs a descriptor open for reading, a write lock one open for writing (EBADF).
    const Scratch scratch;
    const auto writer = open_guest(at_fdcwd, "/data/local/tmp/locked", o_creat | o_wronly, 0600);
    const auto reader = open_guest(at_fdcwd, "/data/local/tmp/locked", o_rdonly);
    auto odd_type = flock_of(3, 0, 1);
    CHECK(call(nr_fcntl, {unsigned_of(writer), f_setlk, address(&odd_type)}) == -einval);
    auto odd_whence = flock_of(f_wrlck, 0, 1, 3);
    CHECK(call(nr_fcntl, {unsigned_of(writer), f_setlk, address(&odd_whence)}) == -einval);
    CHECK(call(nr_fcntl, {unsigned_of(reader), f_setlk, address(&odd_whence)}) == -einval);  // before EBADF
    auto unlocked = flock_of(f_unlck, 0, 1);
    CHECK(call(nr_fcntl, {unsigned_of(writer), f_getlk, address(&unlocked)}) == -einval);
    auto reading = flock_of(f_rdlck, 0, 1);
    CHECK(call(nr_fcntl, {unsigned_of(writer), f_setlk, address(&reading)}) == -ebadf);
    auto writing = flock_of(f_wrlck, 0, 1);
    CHECK(call(nr_fcntl, {unsigned_of(reader), f_setlk, address(&writing)}) == -ebadf);
    CHECK(call(nr_fcntl, {unsigned_of(writer), f_setlk, 0}) == -efault);
    for (const auto fd : {writer, reader}) call(nr_close, {unsigned_of(fd)});
}

TEST(f2fs_ioctls_answer_enotty_without_a_report) {
    // SQLite asks a database's file for F2FS's atomic writes (F2FS_IOC_GET_FEATURES, SQLITE_ENABLE_BATCH_ATOMIC_WRITE)
    // and takes any error as none. Linux answers ENOTTY for a file on another file system, as for ext4's /data.
    const Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/journal", o_creat | o_rdwr, 0600);
    std::uint32_t features = 0;
    std::int64_t result = 0;
    CHECK(stderr_of([&] { result = call(nr_ioctl, {unsigned_of(fd), 0x8004f50c, address(&features)}); }).empty());
    CHECK(result == -enotty);
    call(nr_close, {unsigned_of(fd)});
}

// --- Sockets (ADR-0054 step a) ------------------------------------------------------------------------------
// fixtures/suite/socket-test compares the rest with Android 15. Names in the file system are an app's, which the
// shell that runs the fixtures on Android may not make (SELinux), so they are checked here.

constexpr std::uint64_t nr_socketpair = 199, nr_bind = 200, nr_listen = 201, nr_connect = 203, nr_getsockname = 204,
                        nr_getpeername = 205, nr_sendto = 206, nr_recvfrom = 207, nr_accept4 = 242;
constexpr std::int64_t eaddrinuse = 98, econnrefused = 111;

/// Linux's struct sockaddr_un: a 16-bit family, then 108 bytes of path.
struct LinuxUnixName {
    std::uint16_t family = af_unix;
    char path[108] = {};
};

/// A name in the file system and its length as bind takes it, the path's NUL included.
std::pair<LinuxUnixName, std::uint64_t> unix_name(std::string_view path) {
    LinuxUnixName name;
    std::memcpy(name.path, path.data(), path.size());
    return {name, 2 + path.size() + 1};
}

/// getsockname or getpeername of `fd` as bytes.
std::string name_of(std::uint64_t number, std::int64_t fd) {
    LinuxUnixName name;
    std::uint32_t length = sizeof name;
    if (call(number, {unsigned_of(fd), address(&name), address(&length)}) != 0) return "error";
    return std::string(reinterpret_cast<const char *>(&name), length);
}

std::string bytes_of(const std::pair<LinuxUnixName, std::uint64_t> &name) {
    return std::string(reinterpret_cast<const char *>(&name.first), name.second);
}

/// A server bound to `path` and listening, a client connected to it, and the server's side of the connection;
/// checks each step, also the names.
void unix_round(const std::string &path, const std::string &host) {
    const auto name = unix_name(path);
    const auto server = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(server >= 0 && call(nr_bind, {unsigned_of(server), address(&name.first), name.second}) == 0);
    struct stat status{};
    CHECK(::stat(host.c_str(), &status) == 0 && S_ISSOCK(status.st_mode));  // the socket is where the guest put it
    struct LinuxStat {
        std::uint64_t device, inode;
        std::uint32_t mode, links;
        char rest[112];
    } guest{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address(path.c_str()), address(&guest), 0}) == 0 &&
          (guest.mode & 0170000) == 0140000);
    const auto other = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_bind, {unsigned_of(other), address(&name.first), name.second}) == -eaddrinuse);
    call(nr_close, {unsigned_of(other)});
    CHECK(call(nr_listen, {unsigned_of(server), 4}) == 0);
    CHECK(name_of(nr_getsockname, server) == bytes_of(name));
    const auto client = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_connect, {unsigned_of(client), address(&name.first), name.second}) == 0);
    CHECK(name_of(nr_getpeername, client) == bytes_of(name));
    CHECK(name_of(nr_getsockname, client) == std::string("\1\0", 2));  // unnamed: the family alone
    LinuxUnixName peer;
    std::uint32_t peer_length = sizeof peer;
    const auto accepted = call(nr_accept4, {unsigned_of(server), address(&peer), address(&peer_length), 0});
    CHECK(accepted >= 0 && peer_length == 2);
    CHECK(name_of(nr_getsockname, accepted) == bytes_of(name));  // an accepted socket has its listener's name
    CHECK(write_text(client, "unix") == 4 && read_text(accepted, 16) == "unix");
    for (const auto fd : {accepted, client, server}) call(nr_close, {unsigned_of(fd)});
    const auto late = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_connect, {unsigned_of(late), address(&name.first), name.second}) == -econnrefused);
    call(nr_close, {unsigned_of(late)});
    CHECK(call(nr_unlinkat, {at_fdcwd, address(path.c_str()), 0}) == 0);
}

TEST(an_af_unix_name_in_the_file_system_is_the_guests_path) {
    const Scratch scratch;
    unix_round("/data/local/tmp/server.sock", scratch.host + "/server.sock");
    unix_round("relative.sock", scratch.host + "/relative.sock");  // the working directory's, as bound
}

TEST(an_af_unix_name_longer_than_darwins_works) {
    // 107 bytes, the most Linux's sun_path holds with its NUL; on the host far more than Darwin's 104.
    const Scratch scratch;
    const std::string folder = "/data/local/tmp/a-folder-with-a-long-name-for-a-socket";
    CHECK(call(nr_mkdirat, {at_fdcwd, address(folder.c_str()), 0700}) == 0);
    std::string path = folder + "/";
    path += std::string(107 - path.size() - 5, 'n') + ".sock";
    CHECK(path.size() == 107);
    const std::string host = scratch.host + path.substr(std::string("/data/local/tmp").size());
    CHECK(host.size() > 104);
    unix_round(path, host);
}

TEST(af_unix_names_in_the_file_system_answer_as_linux) {
    const Scratch scratch;
    const auto fd = call(nr_socket, {af_unix, sock_stream, 0});
    const auto missing = unix_name("/data/local/tmp/no-folder/x.sock");
    CHECK(call(nr_bind, {unsigned_of(fd), address(&missing.first), missing.second}) == -enoent);
    CHECK(call(nr_connect, {unsigned_of(fd), address(&missing.first), missing.second}) == -enoent);
    const auto file = open_guest(at_fdcwd, "/data/local/tmp/plain", o_creat | o_wronly, 0600);
    call(nr_close, {unsigned_of(file)});
    const auto plain = unix_name("/data/local/tmp/plain");
    CHECK(call(nr_connect, {unsigned_of(fd), address(&plain.first), plain.second}) == -econnrefused);
    CHECK(call(nr_bind, {unsigned_of(fd), address(&plain.first), plain.second}) == -eaddrinuse);
    const auto first = unix_name("/data/local/tmp/first.sock");
    CHECK(call(nr_bind, {unsigned_of(fd), address(&first.first), first.second}) == 0);
    const auto second = unix_name("/data/local/tmp/second.sock");
    CHECK(call(nr_bind, {unsigned_of(fd), address(&second.first), second.second}) == -einval);  // bound already
    call(nr_close, {unsigned_of(fd)});
}

TEST(a_datagram_names_its_sender_by_the_guests_path) {
    const Scratch scratch;
    const auto a = unix_name("/data/local/tmp/a.sock"), b = unix_name("b.sock");
    const auto sender = call(nr_socket, {af_unix, sock_dgram, 0}), receiver = call(nr_socket, {af_unix, sock_dgram, 0});
    CHECK(call(nr_bind, {unsigned_of(sender), address(&a.first), a.second}) == 0);
    CHECK(call(nr_bind, {unsigned_of(receiver), address(&b.first), b.second}) == 0);
    CHECK(call(nr_sendto, {unsigned_of(sender), address("dgram"), 5, 0, address(&b.first), b.second}) == 5);
    char buffer[16];
    LinuxUnixName from;
    std::uint32_t length = sizeof from;
    CHECK(call(nr_recvfrom, {unsigned_of(receiver), address(buffer), sizeof buffer, 0, address(&from), address(&length)}) ==
          5);
    CHECK(std::string(reinterpret_cast<const char *>(&from), length) == bytes_of(a));
    call(nr_close, {unsigned_of(sender)});
    call(nr_close, {unsigned_of(receiver)});
}

TEST(a_connection_closed_before_its_accept_is_accepted) {
    // Linux keeps the connection with its data: accept gives it, then read the data and the end. (Darwin refuses
    // setsockopt on a socket that can neither send nor receive any more, which such a connection is at its accept.)
    const Scratch scratch;
    const auto name = unix_name("/data/local/tmp/early.sock");
    const auto server = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_bind, {unsigned_of(server), address(&name.first), name.second}) == 0);
    CHECK(call(nr_listen, {unsigned_of(server), 4}) == 0);
    const auto client = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_connect, {unsigned_of(client), address(&name.first), name.second}) == 0);
    CHECK(call(nr_write, {unsigned_of(client), address("early"), 5}) == 5);
    call(nr_close, {unsigned_of(client)});
    const auto accepted = call(nr_accept4, {unsigned_of(server), 0, 0, 0});
    CHECK(accepted >= 0);
    char buffer[8];
    CHECK(call(nr_read, {unsigned_of(accepted), address(buffer), sizeof buffer}) == 5);
    CHECK(call(nr_read, {unsigned_of(accepted), address(buffer), sizeof buffer}) == 0);
    call(nr_close, {unsigned_of(accepted)});
    call(nr_close, {unsigned_of(server)});
}

TEST(the_guests_dnsproxyd_is_the_runtimes_resolver) {
    // ADR-0054 step b: libnetd_client's dns_open_proxy connects to /dev/socket/dnsproxyd, which a runtime thread
    // serves with DnsProxyListener's bytes; getpeername names it. Nothing else is there to bind.
    const Scratch scratch;
    CHECK(::mkdir((scratch.host + "/etc").c_str(), 0755) == 0);
    std::FILE *hosts = std::fopen((scratch.host + "/etc/hosts").c_str(), "w");
    CHECK(hosts != nullptr && std::fputs("127.0.0.1 localhost\n", hosts) >= 0 && std::fclose(hosts) == 0);
    apkrt::vfs::mount("/system", scratch.host);
    const auto name = unix_name("/dev/socket/dnsproxyd");
    const auto client = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_connect, {unsigned_of(client), address(&name.first), name.second}) == 0);
    CHECK(name_of(nr_getpeername, client) == bytes_of(name));
    const std::string command("getaddrinfo localhost ^ 0 0 1 0 0", 34);  // with its NUL
    CHECK(call(nr_write, {unsigned_of(client), address(command.data()), command.size()}) ==
          static_cast<std::int64_t>(command.size()));
    std::string reply;
    char buffer[64];
    while (reply.size() < 52) {  // "222", one entry of 16 bytes of address, the end
        const auto got = call(nr_read, {unsigned_of(client), address(buffer), sizeof buffer});
        if (got <= 0) break;
        reply.append(buffer, static_cast<std::size_t>(got));
    }
    CHECK(reply.size() == 52 && reply.starts_with(std::string("222", 4)) &&
          reply.substr(32, 4) == std::string("\x7f\0\0\x01", 4));
    call(nr_close, {unsigned_of(client)});
    const auto walked = unix_name("/dev//socket/./dnsproxyd");  // the same socket by the path walk
    const auto again = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_connect, {unsigned_of(again), address(&walked.first), walked.second}) == 0);
    call(nr_close, {unsigned_of(again)});
    const auto other = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_bind, {unsigned_of(other), address(&name.first), name.second}) == -enoent);
    call(nr_close, {unsigned_of(other)});
}


// --- A link swapped in after place_of's check (ADR-0054 a3, step b) ---------------------------------
// The host's connect and sendto follow a final link, which a guest thread could put in a socket's place after
// place_of looked at it, and whose text, a guest path, the host would take as a host path. The host's call goes through
// a pin of the socket's node instead; a link found in its place is followed by its guest text, as Linux does.

/// A host AF_UNIX socket outside every mount, as any host socket the process could reach: bound under `name` in a
/// folder of its own, listening for a stream; non-blocking.
struct Outside {
    std::string folder, path;
    int fd = -1;

    explicit Outside(int type, const std::string &name = "s") {
        char pattern[] = "/tmp/apkrt-outside-XXXXXX";
        folder = ::mkdtemp(pattern);
        path = folder + "/" + name;
        fd = ::socket(AF_UNIX, type, 0);
        sockaddr_un host{};
        host.sun_family = AF_UNIX;
        std::snprintf(host.sun_path, sizeof host.sun_path, "%s", path.c_str());
        CHECK(::bind(fd, reinterpret_cast<const sockaddr *>(&host), sizeof host) == 0);
        if (type == SOCK_STREAM) CHECK(::listen(fd, 4) == 0);
        ::fcntl(fd, F_SETFL, O_NONBLOCK);
    }
    ~Outside() {
        ::close(fd);
        static_cast<void>(std::system(("rm -rf '" + folder + "'").c_str()));
    }

    /// Whether nothing came to the socket: no datagram, or for a stream no connection with data.
    bool untouched() const {
        char byte;
        const int foreign = ::accept(fd, nullptr, nullptr);
        if (foreign < 0) return errno == EAGAIN || (errno == EOPNOTSUPP && ::recv(fd, &byte, 1, MSG_DONTWAIT) < 0);
        const bool empty = ::recv(foreign, &byte, 1, 0) == 0;  // a connection closed at once, with nothing sent
        ::close(foreign);
        return empty && ::accept(fd, nullptr, nullptr) < 0;
    }
};

/// The host path the swap puts in the socket's place; the swap happens once.
std::string swapped_to;

void swap_name_for_link(int folder, const std::string &name) {
    apkrt::sockets::place_checked = nullptr;
    ::unlinkat(folder, name.c_str(), 0);
    ::symlinkat(swapped_to.c_str(), folder, name.c_str());
}

/// The swap of the socket's folder: renamed away, and a link to `swapped_to`, a folder, in its place.
void swap_folder_for_link(int folder, const std::string &) {
    apkrt::sockets::place_checked = nullptr;
    char path[MAXPATHLEN];
    if (::fcntl(folder, F_GETPATH, path) != 0) return;
    ::rename(path, (std::string(path) + "-away").c_str());
    ::symlink(swapped_to.c_str(), path);
}

TEST(a_stream_connect_reaches_no_host_socket_through_a_swapped_link) {
    const Scratch scratch;
    const Outside outside(SOCK_STREAM);
    const auto inside = unix_name("/data/local/tmp/inside.sock");
    const auto server = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_bind, {unsigned_of(server), address(&inside.first), inside.second}) == 0);
    CHECK(call(nr_listen, {unsigned_of(server), 4}) == 0);
    swapped_to = outside.path;
    apkrt::sockets::place_checked = swap_name_for_link;
    const auto client = call(nr_socket, {af_unix, sock_stream, 0});
    // The link's text, the outside socket's host path, is a guest path that is not there.
    CHECK(call(nr_connect, {unsigned_of(client), address(&inside.first), inside.second}) == -enoent);
    apkrt::sockets::place_checked = nullptr;
    CHECK(outside.untouched());
    for (const auto fd : {server, client}) call(nr_close, {unsigned_of(fd)});
}

TEST(a_datagram_reaches_no_host_socket_through_a_swapped_link) {
    const Scratch scratch;
    const Outside outside(SOCK_DGRAM);
    const auto receiver = call(nr_socket, {af_unix, sock_dgram, 0});
    const auto sender = call(nr_socket, {af_unix, sock_dgram, 0});
    for (const char *path : {"/data/local/tmp/sent.dgram", "/data/local/tmp/connected.dgram"}) {
        const auto inside = unix_name(path);
        const auto bound = call(nr_socket, {af_unix, sock_dgram, 0});
        CHECK(call(nr_bind, {unsigned_of(bound), address(&inside.first), inside.second}) == 0);
        swapped_to = outside.path;
        apkrt::sockets::place_checked = swap_name_for_link;
        if (std::string_view(path).ends_with("sent.dgram")) {
            CHECK(call(nr_sendto,
                       {unsigned_of(sender), address("leak"), 4, 0, address(&inside.first), inside.second}) == -enoent);
        } else {
            CHECK(call(nr_connect, {unsigned_of(sender), address(&inside.first), inside.second}) == -enoent);
        }
        apkrt::sockets::place_checked = nullptr;
        CHECK(outside.untouched());
        call(nr_close, {unsigned_of(bound)});
    }
    for (const auto fd : {receiver, sender}) call(nr_close, {unsigned_of(fd)});
}

TEST(a_folder_swapped_for_a_link_leads_no_connect_outside) {
    // The host's connect starts at the folder place_of holds open, so a link put in the folder's place is not on its
    // way: it reaches the socket in the folder that moved, still the guest's.
    const Scratch scratch;
    const Outside outside(SOCK_STREAM, "inside.sock");
    CHECK(call(nr_mkdirat, {at_fdcwd, address("/data/local/tmp/room"), 0700}) == 0);
    const auto inside = unix_name("/data/local/tmp/room/inside.sock");
    const auto server = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_bind, {unsigned_of(server), address(&inside.first), inside.second}) == 0);
    CHECK(call(nr_listen, {unsigned_of(server), 4}) == 0);
    swapped_to = outside.folder;
    apkrt::sockets::place_checked = swap_folder_for_link;
    const auto client = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_connect, {unsigned_of(client), address(&inside.first), inside.second}) == 0);
    CHECK(apkrt::sockets::place_checked == nullptr);  // the folder was swapped
    apkrt::sockets::place_checked = nullptr;
    CHECK(outside.untouched());
    for (const auto fd : {server, client}) call(nr_close, {unsigned_of(fd)});
}

TEST(a_connect_or_send_after_an_old_error_reaches_nothing_outside) {
    // Darwin keeps ECONNRESET on a datagram socket whose peer closed, for its next call: a connect or a send through a
    // swapped link reaches nothing outside all the same.
    const Scratch scratch;
    const Outside outside(SOCK_DGRAM);
    for (const bool sending : {false, true}) {
        const std::string end = sending ? "-sent.dgram" : "-connected.dgram";
        const auto first = unix_name("/data/local/tmp/first" + end), inside = unix_name("/data/local/tmp/inside" + end);
        const auto gone = call(nr_socket, {af_unix, sock_dgram, 0});
        CHECK(call(nr_bind, {unsigned_of(gone), address(&first.first), first.second}) == 0);
        const auto sender = call(nr_socket, {af_unix, sock_dgram, 0});
        CHECK(call(nr_connect, {unsigned_of(sender), address(&first.first), first.second}) == 0);
        call(nr_close, {unsigned_of(gone)});
        const auto bound = call(nr_socket, {af_unix, sock_dgram, 0});
        CHECK(call(nr_bind, {unsigned_of(bound), address(&inside.first), inside.second}) == 0);
        swapped_to = outside.path;
        apkrt::sockets::place_checked = swap_name_for_link;
        if (sending) {
            CHECK(call(nr_sendto,
                       {unsigned_of(sender), address("leak"), 4, 0, address(&inside.first), inside.second}) == -enoent);
        } else {
            CHECK(call(nr_connect, {unsigned_of(sender), address(&inside.first), inside.second}) == -enoent);
            call(nr_sendto, {unsigned_of(sender), address("leak"), 4, 0, 0, 0});
        }
        apkrt::sockets::place_checked = nullptr;
        CHECK(outside.untouched());
        for (const auto fd : {sender, bound}) call(nr_close, {unsigned_of(fd)});
    }
}

TEST(a_socket_in_the_guests_file_system_is_reached_whoever_bound_it) {
    // As on Linux: the pin is the node at the guest's path, whatever socket that is.
    const Scratch scratch;
    for (const int type : {SOCK_STREAM, SOCK_DGRAM}) {
        const std::string name = type == SOCK_STREAM ? "alien.sock" : "alien.dgram";
        const int alien = ::socket(AF_UNIX, type, 0);
        sockaddr_un host{};
        host.sun_family = AF_UNIX;
        std::snprintf(host.sun_path, sizeof host.sun_path, "%s/%s", scratch.host.c_str(), name.c_str());
        CHECK(::bind(alien, reinterpret_cast<const sockaddr *>(&host), sizeof host) == 0);
        if (type == SOCK_STREAM) CHECK(::listen(alien, 4) == 0);
        ::fcntl(alien, F_SETFL, O_NONBLOCK);
        const auto guest = unix_name("/data/local/tmp/" + name);
        const auto fd = call(nr_socket, {af_unix, type == SOCK_STREAM ? sock_stream : sock_dgram, 0});
        if (type == SOCK_STREAM) {
            CHECK(call(nr_connect, {unsigned_of(fd), address(&guest.first), guest.second}) == 0);
            const int accepted = ::accept(alien, nullptr, nullptr);
            CHECK(accepted >= 0);
            ::close(accepted);
        } else {
            char byte;
            CHECK(call(nr_sendto, {unsigned_of(fd), address("x"), 1, 0, address(&guest.first), guest.second}) == 1);
            CHECK(::recv(alien, &byte, 1, MSG_DONTWAIT) == 1);
        }
        call(nr_close, {unsigned_of(fd)});
        ::close(alien);
    }
}

TEST(a_send_by_path_leaves_the_socket_as_it_was) {
    // Each send by path reaches its own receiver: Darwin joins the receiver for that send alone.
    const Scratch scratch;
    constexpr std::uint64_t msg_dontwait = 0x40;
    const auto a = unix_name("/data/local/tmp/one.dgram"), b = unix_name("/data/local/tmp/two.dgram");
    const auto one = call(nr_socket, {af_unix, sock_dgram, 0}), two = call(nr_socket, {af_unix, sock_dgram, 0});
    CHECK(call(nr_bind, {unsigned_of(one), address(&a.first), a.second}) == 0);
    CHECK(call(nr_bind, {unsigned_of(two), address(&b.first), b.second}) == 0);
    const auto sender = call(nr_socket, {af_unix, sock_dgram, 0});
    CHECK(call(nr_sendto, {unsigned_of(sender), address("1"), 1, 0, address(&a.first), a.second}) == 1);
    CHECK(call(nr_sendto, {unsigned_of(sender), address("2"), 1, 0, address(&b.first), b.second}) == 1);
    char byte = 0;
    CHECK(call(nr_recvfrom, {unsigned_of(one), address(&byte), 1, msg_dontwait, 0, 0}) == 1 && byte == '1');
    CHECK(call(nr_recvfrom, {unsigned_of(two), address(&byte), 1, msg_dontwait, 0, 0}) == 1 && byte == '2');
    for (const auto fd : {sender, one, two}) call(nr_close, {unsigned_of(fd)});
}

TEST(a_send_by_path_on_a_connected_datagram_socket_keeps_its_peer) {
    // Darwin refuses a send by name on a connected datagram socket, and the association stays (Linux sends to the
    // name).
    const Scratch scratch;
    constexpr std::uint64_t msg_dontwait = 0x40;
    constexpr std::int64_t eisconn = 106;
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_dgram, 0, address(ends)}) == 0);
    const auto other = unix_name("/data/local/tmp/other.dgram");
    const auto bound = call(nr_socket, {af_unix, sock_dgram, 0});
    CHECK(call(nr_bind, {unsigned_of(bound), address(&other.first), other.second}) == 0);
    CHECK(call(nr_sendto, {unsigned_of(ends[0]), address("named"), 5, 0, address(&other.first), other.second}) ==
          -eisconn);
    CHECK(call(nr_sendto, {unsigned_of(ends[0]), address("pair"), 4, 0, 0, 0}) == 4);
    char buffer[8];
    CHECK(call(nr_recvfrom, {unsigned_of(ends[1]), address(buffer), sizeof buffer, msg_dontwait, 0, 0}) == 4);
    CHECK(call(nr_recvfrom, {unsigned_of(bound), address(buffer), sizeof buffer, msg_dontwait, 0, 0}) == -eagain);
    call(nr_close, {unsigned_of(ends[0])});
    call(nr_close, {unsigned_of(ends[1])});
    call(nr_close, {unsigned_of(bound)});
}

TEST(a_stream_socketpair_takes_50000_bytes_before_a_read) {
    // Linux's AF_UNIX stream socket has wmem_default and rmem_default, 229376 bytes, so a writer with no reader yet
    // gets 50,000 bytes in at once (sendfile-test on Android 15), where Darwin's 8 KiB would stop it after 8192.
    constexpr std::uint64_t msg_dontwait = 0x40;
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_stream, 0, address(ends)}) == 0);
    static char bytes[50000];
    for (std::size_t each = 0; each < sizeof bytes; ++each) bytes[each] = static_cast<char>(each % 251);
    CHECK(call(nr_sendto, {unsigned_of(ends[0]), address(bytes), sizeof bytes, msg_dontwait, 0, 0}) == 50000);
    static char back[50000];
    std::size_t total = 0;
    while (total < sizeof back) {
        const auto got = call(nr_recvfrom, {unsigned_of(ends[1]), address(back + total), sizeof back - total,
                                            msg_dontwait, 0, 0});
        if (got <= 0) break;
        total += static_cast<std::size_t>(got);
    }
    CHECK(total == sizeof back && std::memcmp(back, bytes, sizeof back) == 0);
    call(nr_close, {unsigned_of(ends[0])});
    call(nr_close, {unsigned_of(ends[1])});
}

/// The swap of swap_name_for_link once the socket is pinned.
void swap_pinned_name_for_link(int folder, const std::string &name) {
    apkrt::sockets::place_pinned = nullptr;
    ::unlinkat(folder, name.c_str(), 0);
    ::symlinkat(swapped_to.c_str(), folder, name.c_str());
}

TEST(a_link_put_in_the_place_after_the_pin_is_not_on_the_way) {
    // The host's call goes through the pin, the socket's node, not through the place, which may hold a link by then.
    const Scratch scratch;
    constexpr std::uint64_t msg_dontwait = 0x40;
    for (const int type : {SOCK_STREAM, SOCK_DGRAM}) {
        const Outside outside(type);
        const auto inside = unix_name(type == SOCK_STREAM ? "/data/local/tmp/held.sock" : "/data/local/tmp/held.dgram");
        const auto linux_type = type == SOCK_STREAM ? sock_stream : sock_dgram;
        const auto server = call(nr_socket, {af_unix, linux_type, 0});
        const auto client = call(nr_socket, {af_unix, linux_type, 0});
        CHECK(call(nr_bind, {unsigned_of(server), address(&inside.first), inside.second}) == 0);
        swapped_to = outside.path;
        apkrt::sockets::place_pinned = swap_pinned_name_for_link;
        if (type == SOCK_STREAM) {
            CHECK(call(nr_listen, {unsigned_of(server), 4}) == 0);
            CHECK(call(nr_connect, {unsigned_of(client), address(&inside.first), inside.second}) == 0);
        } else {
            CHECK(call(nr_sendto, {unsigned_of(client), address("in"), 2, 0, address(&inside.first), inside.second}) ==
                  2);
            char buffer[4];
            CHECK(call(nr_recvfrom, {unsigned_of(server), address(buffer), sizeof buffer, msg_dontwait, 0, 0}) == 2);
        }
        CHECK(apkrt::sockets::place_pinned == nullptr);  // the place was swapped
        apkrt::sockets::place_pinned = nullptr;
        CHECK(outside.untouched());
        for (const auto fd : {server, client}) call(nr_close, {unsigned_of(fd)});
    }
}

/// Puts a plain file in the socket's place, once.
void swap_name_for_file(int folder, const std::string &name) {
    apkrt::sockets::place_checked = nullptr;
    ::unlinkat(folder, name.c_str(), 0);
    ::close(::openat(folder, name.c_str(), O_CREAT | O_WRONLY, 0600));
}

TEST(only_the_folders_of_gone_runtimes_are_swept) {
    // A link planted under a gone runtime's name, a folder that a living runtime holds, and one named after a living
    // process stay; a gone runtime's folder goes with its files (macOS's process IDs end below 100000).
    char pattern[] = "/tmp/apkrt-sweep-XXXXXX";
    const std::string parent_path = ::mkdtemp(pattern);
    const int parent = ::open(parent_path.c_str(), O_RDONLY | O_DIRECTORY);
    const std::string victim = parent_path + "/victim", living = "apkrt-unix-" + std::to_string(::getppid());
    CHECK(::mkdir(victim.c_str(), 0700) == 0);
    ::close(::open((victim + "/kept").c_str(), O_CREAT | O_WRONLY, 0600));
    CHECK(::symlinkat(victim.c_str(), parent, "apkrt-unix-999999") == 0);
    for (const char *name : {"apkrt-unix-999998", "apkrt-unix-999997", living.c_str()}) {
        CHECK(::mkdirat(parent, name, 0700) == 0);
        ::close(::openat(parent, (std::string(name) + "/p1-pin").c_str(), O_CREAT | O_WRONLY, 0600));
    }
    const int held = ::openat(parent, "apkrt-unix-999997", O_RDONLY | O_DIRECTORY);
    CHECK(::flock(held, LOCK_EX) == 0);  // as a living runtime holds its own
    apkrt::sockets::sweep_folders(parent);
    struct stat status{};
    CHECK(::lstat((victim + "/kept").c_str(), &status) == 0);
    CHECK(::fstatat(parent, "apkrt-unix-999999", &status, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(status.st_mode));
    CHECK(::fstatat(parent, "apkrt-unix-999998", &status, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT);
    CHECK(::fstatat(parent, "apkrt-unix-999997/p1-pin", &status, 0) == 0);
    CHECK(::fstatat(parent, (living + "/p1-pin").c_str(), &status, 0) == 0);
    ::close(held);
    ::close(parent);
    static_cast<void>(std::system(("rm -rf '" + parent_path + "'").c_str()));
}

/// Puts a folder in the socket's place, once.
void swap_name_for_folder(int folder, const std::string &name) {
    apkrt::sockets::place_checked = nullptr;
    ::unlinkat(folder, name.c_str(), 0);
    ::mkdirat(folder, name.c_str(), 0700);
}

TEST(a_place_that_cannot_be_pinned_is_refused_as_linux_refuses_it) {
    // linkat refuses a folder (EPERM), which Linux's connect never answers: ECONNREFUSED, as for anything that is no
    // socket, whatever keeps the runtime from pinning.
    const Scratch scratch;
    const auto name = unix_name("/data/local/tmp/folded.sock");
    const auto server = call(nr_socket, {af_unix, sock_stream, 0}), client = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_bind, {unsigned_of(server), address(&name.first), name.second}) == 0);
    apkrt::sockets::place_checked = swap_name_for_folder;
    CHECK(call(nr_connect, {unsigned_of(client), address(&name.first), name.second}) == -econnrefused);
    CHECK(apkrt::sockets::place_checked == nullptr);
    apkrt::sockets::place_checked = nullptr;
    for (const auto fd : {server, client}) call(nr_close, {unsigned_of(fd)});
}

/// Takes the socket's name away, once; the socket stays open.
void take_name_away(int folder, const std::string &name) {
    apkrt::sockets::place_checked = nullptr;
    ::unlinkat(folder, name.c_str(), 0);
}

TEST(a_place_that_holds_a_file_or_nothing_after_the_look_answers_as_linux) {
    // ECONNREFUSED for a file in the socket's place, ENOENT for none, also where a pin of the socket was kept.
    const Scratch scratch;
    const auto name = unix_name("/data/local/tmp/kept.dgram");
    const auto receiver = call(nr_socket, {af_unix, sock_dgram, 0}), sender = call(nr_socket, {af_unix, sock_dgram, 0});
    CHECK(call(nr_bind, {unsigned_of(receiver), address(&name.first), name.second}) == 0);
    CHECK(call(nr_sendto, {unsigned_of(sender), address("x"), 1, 0, address(&name.first), name.second}) == 1);
    apkrt::sockets::place_checked = take_name_away;
    CHECK(call(nr_sendto, {unsigned_of(sender), address("x"), 1, 0, address(&name.first), name.second}) == -enoent);
    CHECK(apkrt::sockets::place_checked == nullptr);  // the name went in between
    const auto other = call(nr_socket, {af_unix, sock_dgram, 0});
    CHECK(call(nr_bind, {unsigned_of(other), address(&name.first), name.second}) == 0);
    apkrt::sockets::place_checked = swap_name_for_file;
    CHECK(call(nr_sendto, {unsigned_of(sender), address("x"), 1, 0, address(&name.first), name.second}) ==
          -econnrefused);
    CHECK(apkrt::sockets::place_checked == nullptr);
    apkrt::sockets::place_checked = nullptr;
    for (const auto fd : {receiver, sender, other}) call(nr_close, {unsigned_of(fd)});
}

/// Puts a link to "inside2.sock" in each place that place_of finds, so that the place changes after each look.
void swap_each_for_link(int folder, const std::string &name) {
    ::unlinkat(folder, name.c_str(), 0);
    ::symlinkat("inside2.sock", folder, name.c_str());
}

TEST(a_place_that_changes_after_each_look_is_refused) {
    const Scratch scratch;
    std::vector<std::int64_t> fds;
    for (const char *path : {"/data/local/tmp/inside.sock", "/data/local/tmp/inside2.sock"}) {
        const auto name = unix_name(path);
        fds.push_back(call(nr_socket, {af_unix, sock_stream, 0}));
        CHECK(call(nr_bind, {unsigned_of(fds.back()), address(&name.first), name.second}) == 0);
    }
    apkrt::sockets::place_checked = swap_each_for_link;
    const auto inside = unix_name("/data/local/tmp/inside.sock");
    fds.push_back(call(nr_socket, {af_unix, sock_stream, 0}));
    CHECK(call(nr_connect, {unsigned_of(fds.back()), address(&inside.first), inside.second}) == -econnrefused);
    apkrt::sockets::place_checked = nullptr;
    for (const auto fd : fds) call(nr_close, {unsigned_of(fd)});
}

TEST(a_send_by_path_reaches_the_socket_that_is_there_now) {
    // A pin kept from an earlier send serves only while the path holds its node: a path that is gone answers ENOENT,
    // and a socket bound there anew is reached, not the earlier one, which is still open.
    const Scratch scratch;
    constexpr std::uint64_t msg_dontwait = 0x40;
    const auto name = unix_name("/data/local/tmp/again.dgram");
    const auto sender = call(nr_socket, {af_unix, sock_dgram, 0}), first = call(nr_socket, {af_unix, sock_dgram, 0});
    CHECK(call(nr_bind, {unsigned_of(first), address(&name.first), name.second}) == 0);
    CHECK(call(nr_sendto, {unsigned_of(sender), address("1"), 1, 0, address(&name.first), name.second}) == 1);
    CHECK(call(nr_unlinkat, {at_fdcwd, address("/data/local/tmp/again.dgram"), 0}) == 0);
    CHECK(call(nr_sendto, {unsigned_of(sender), address("2"), 1, 0, address(&name.first), name.second}) == -enoent);
    const auto second = call(nr_socket, {af_unix, sock_dgram, 0});
    CHECK(call(nr_bind, {unsigned_of(second), address(&name.first), name.second}) == 0);
    CHECK(call(nr_sendto, {unsigned_of(sender), address("3"), 1, 0, address(&name.first), name.second}) == 1);
    char byte = 0;
    CHECK(call(nr_recvfrom, {unsigned_of(first), address(&byte), 1, msg_dontwait, 0, 0}) == 1 && byte == '1');
    CHECK(call(nr_recvfrom, {unsigned_of(first), address(&byte), 1, msg_dontwait, 0, 0}) == -eagain);
    CHECK(call(nr_recvfrom, {unsigned_of(second), address(&byte), 1, msg_dontwait, 0, 0}) == 1 && byte == '3');
    for (const auto fd : {sender, first, second}) call(nr_close, {unsigned_of(fd)});
}

TEST(at_most_sixteen_pins_are_kept) {
    // A pin is a second link of the socket's node, so a kept one shows as st_nlink 2; beyond 16, the oldest goes.
    const Scratch scratch;
    std::vector<std::int64_t> fds;
    const auto sender = call(nr_socket, {af_unix, sock_dgram, 0});
    for (int index = 0; index < 20; ++index) {
        const auto name = unix_name(std::format("/data/local/tmp/r{}.dgram", index));
        fds.push_back(call(nr_socket, {af_unix, sock_dgram, 0}));
        CHECK(call(nr_bind, {unsigned_of(fds.back()), address(&name.first), name.second}) == 0);
        CHECK(call(nr_sendto, {unsigned_of(sender), address("x"), 1, 0, address(&name.first), name.second}) == 1);
    }
    for (int index = 0; index < 20; ++index) {
        struct stat node{};
        CHECK(::lstat(std::format("{}/r{}.dgram", scratch.host, index).c_str(), &node) == 0);
        CHECK(node.st_nlink == (index < 4 ? 1 : 2));
    }
    fds.push_back(sender);
    for (const auto fd : fds) call(nr_close, {unsigned_of(fd)});
}

TEST(an_af_unix_datagram_may_be_as_long_as_on_linux) {
    // Linux takes a datagram of up to its default send buffer less 32 bytes (212960), Darwin one of 2048.
    const Scratch scratch;
    constexpr std::uint64_t msg_dontwait = 0x40;  // so that a datagram that did not go fails instead of waiting
    const std::vector<char> sent(200'000, 'd');
    std::vector<char> received(sent.size() + 1);
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_dgram, 0, address(ends)}) == 0);
    CHECK(call(nr_sendto, {unsigned_of(ends[0]), address(sent.data()), sent.size(), 0, 0, 0}) == 200'000);
    CHECK(call(nr_recvfrom, {unsigned_of(ends[1]), address(received.data()), received.size(), msg_dontwait, 0, 0}) ==
          200'000);
    call(nr_close, {unsigned_of(ends[0])});
    call(nr_close, {unsigned_of(ends[1])});
    const auto b = unix_name("b.sock");
    const auto sender = call(nr_socket, {af_unix, sock_dgram, 0}), receiver = call(nr_socket, {af_unix, sock_dgram, 0});
    CHECK(call(nr_bind, {unsigned_of(receiver), address(&b.first), b.second}) == 0);
    CHECK(call(nr_sendto, {unsigned_of(sender), address(sent.data()), sent.size(), 0, address(&b.first), b.second}) ==
          200'000);
    CHECK(call(nr_recvfrom, {unsigned_of(receiver), address(received.data()), received.size(), msg_dontwait, 0, 0}) ==
          200'000);
    call(nr_close, {unsigned_of(sender)});
    call(nr_close, {unsigned_of(receiver)});
}

TEST(af_unix_datagrams_are_limited_by_the_senders_buffer_alone) {
    // unix_dgram_sendmsg: EMSGSIZE above the sender's sk_sndbuf less 32 bytes, sk_sndbuf being 229376 at first and
    // twice what SO_SNDBUF set, at most twice 262144 (Android 15, socket-test); the receiver's SO_RCVBUF does not count.
    const Scratch scratch;
    constexpr std::uint64_t nr_setsockopt = 208, sol_socket = 1, so_sndbuf = 7, so_rcvbuf = 8, msg_dontwait = 0x40;
    constexpr std::int64_t emsgsize = 90;
    const std::vector<char> sent(524'257, 'd');
    std::vector<char> received(sent.size() + 1);
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_dgram, 0, address(ends)}) == 0);
    const auto passes = [&](std::uint64_t length) {
        const auto result = call(nr_sendto, {unsigned_of(ends[0]), address(sent.data()), length, 0, 0, 0});
        if (result < 0) return result;
        return call(nr_recvfrom, {unsigned_of(ends[1]), address(received.data()), received.size(), msg_dontwait, 0, 0});
    };
    CHECK(passes(229'344) == 229'344);
    CHECK(passes(229'345) == -emsgsize);
    const std::int32_t small = 1024, eight_k = 8192, most = 1 << 30;
    CHECK(call(nr_setsockopt, {unsigned_of(ends[1]), sol_socket, so_rcvbuf, address(&small), sizeof small}) == 0);
    CHECK(call(nr_setsockopt, {unsigned_of(ends[0]), sol_socket, so_sndbuf, address(&eight_k), sizeof eight_k}) == 0);
    CHECK(passes(16'352) == 16'352);
    CHECK(passes(16'353) == -emsgsize);
    CHECK(call(nr_setsockopt, {unsigned_of(ends[0]), sol_socket, so_sndbuf, address(&most), sizeof most}) == 0);
    CHECK(passes(524'256) == 524'256);
    CHECK(passes(524'257) == -emsgsize);
    call(nr_close, {unsigned_of(ends[0])});
    call(nr_close, {unsigned_of(ends[1])});
}

TEST(a_full_af_unix_datagram_socket_answers_eagain_or_waits_for_room) {
    // unix_dgram_sendmsg, for datagrams and seqpackets alike: EAGAIN to a sender that does not wait once there is no
    // room (logdw-test, Android 15: "full queue: EAGAIN after some"; Darwin answers ENOBUFS), and a sender that waits
    // sleeps until the receiver has taken some, or until SO_SNDTIMEO ends, with EAGAIN.
    constexpr std::uint64_t nr_setsockopt = 208, sol_socket = 1, so_sndtimeo = 21, msg_dontwait = 0x40;
    constexpr std::uint64_t sock_seqpacket = 5;
    const std::vector<char> message(1000, 'q');
    std::vector<char> received(message.size());
    for (const std::uint64_t type : {sock_dgram, sock_seqpacket}) {
        std::int32_t ends[2] = {-1, -1};
        CHECK(call(nr_socketpair, {af_unix, type, 0, address(ends)}) == 0);
        const auto send = [&](std::uint64_t flags) {
            return call(nr_sendto, {unsigned_of(ends[0]), address(message.data()), message.size(), flags, 0, 0});
        };
        const auto wait_at_most = [&](std::int64_t seconds, std::int64_t microseconds) {
            const struct {
                std::int64_t seconds, microseconds;
            } timeout{seconds, microseconds};
            return call(nr_setsockopt,
                        {unsigned_of(ends[0]), sol_socket, so_sndtimeo, address(&timeout), sizeof timeout});
        };
        int sent = 0;
        while (sent < 100'000 && send(msg_dontwait) == 1000) ++sent;
        CHECK(sent > 0 && sent < 100'000);
        CHECK(send(msg_dontwait) == -eagain);
        CHECK(wait_at_most(0, 100'000) == 0);
        const auto started = std::chrono::steady_clock::now();
        CHECK(send(0) == -eagain);
        CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(90));
        CHECK(wait_at_most(5, 0) == 0);  // ends a send that waits on regardless, so that it fails instead of hanging
        std::thread reader([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            call(nr_recvfrom, {unsigned_of(ends[1]), address(received.data()), received.size(), msg_dontwait, 0, 0});
        });
        CHECK(send(0) == 1000);
        reader.join();
        call(nr_close, {unsigned_of(ends[0])});
        call(nr_close, {unsigned_of(ends[1])});
    }
}

// SOCK_SEQPACKET socketpairs (ADR-0054 step a2): socket-test compares the most with Android 15; these are the cases
// it does not show, from Linux 6.6's af_unix.c and datagram.c.
constexpr std::uint64_t sock_seqpacket = 5, msg_dontwait = 0x40;
constexpr std::int64_t econnreset = 104, epipe = 32;

TEST(a_seqpacket_reset_comes_before_the_messages_left) {
    // A close that left messages unread sets the peer's sk_err, which __skb_try_recv_datagram answers before the
    // queue, and unix_seqpacket_sendmsg before a send: ECONNRESET once, then the messages, then the end.
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_seqpacket, 0, address(ends)}) == 0);
    CHECK(write_text(ends[0], "left") == 4);
    CHECK(write_text(ends[1], "unread") == 6);
    call(nr_close, {unsigned_of(ends[0])});
    char buffer[8];
    CHECK(call(nr_recvfrom, {unsigned_of(ends[1]), address(buffer), sizeof buffer, msg_dontwait, 0, 0}) == -econnreset);
    CHECK(read_text(ends[1], 8) == "left");
    CHECK(call(nr_recvfrom, {unsigned_of(ends[1]), address(buffer), sizeof buffer, msg_dontwait, 0, 0}) == 0);
    call(nr_close, {unsigned_of(ends[1])});
    CHECK(call(nr_socketpair, {af_unix, sock_seqpacket, 0, address(ends)}) == 0);
    CHECK(write_text(ends[1], "unread") == 6);
    call(nr_close, {unsigned_of(ends[0])});
    CHECK(call(nr_sendto, {unsigned_of(ends[1]), address("x"), 1, 0x4000 /* MSG_NOSIGNAL */, 0, 0}) == -econnreset);
    CHECK(call(nr_sendto, {unsigned_of(ends[1]), address("x"), 1, 0x4000, 0, 0}) == -epipe);
    call(nr_close, {unsigned_of(ends[1])});
}

TEST(a_seqpacket_peers_close_ends_a_receive_that_waits) {
    // Darwin wakes the waiting end when its datagram peer closes; Linux's end of the messages follows.
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_seqpacket, 0, address(ends)}) == 0);
    std::thread closer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        call(nr_close, {unsigned_of(ends[0])});
    });
    char buffer[8];
    CHECK(call(nr_recvfrom, {unsigned_of(ends[1]), address(buffer), sizeof buffer, 0, 0, 0}) == 0);
    closer.join();
    call(nr_close, {unsigned_of(ends[1])});
}

TEST(a_seqpacket_shut_rd_ends_its_receives_and_the_peers_sends) {
    // unix_shutdown gives the peer SEND_SHUTDOWN for this end's RCV_SHUTDOWN: its sends get EPIPE, and this end's
    // receives the end once nothing is left.
    constexpr std::uint64_t nr_shutdown = 210, shut_rd = 0;
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_seqpacket, 0, address(ends)}) == 0);
    CHECK(write_text(ends[1], "kept") == 4);
    CHECK(call(nr_shutdown, {unsigned_of(ends[0]), shut_rd}) == 0);
    CHECK(read_text(ends[0], 8) == "kept");
    char buffer[8];
    CHECK(call(nr_recvfrom, {unsigned_of(ends[0]), address(buffer), sizeof buffer, msg_dontwait, 0, 0}) == 0);
    CHECK(call(nr_sendto, {unsigned_of(ends[1]), address("x"), 1, 0x4000 /* MSG_NOSIGNAL */, 0, 0}) == -epipe);
    CHECK(write_text(ends[0], "back") == 4);  // the other direction stays open
    CHECK(read_text(ends[1], 8) == "back");
    call(nr_close, {unsigned_of(ends[0])});
    call(nr_close, {unsigned_of(ends[1])});
}

TEST(a_seqpacket_send_ignores_a_name) {
    // unix_seqpacket_sendmsg drops msg_name: the message goes to the peer.
    const Scratch scratch;
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_seqpacket, 0, address(ends)}) == 0);
    const auto nowhere = unix_name("/data/local/tmp/nowhere.sock");
    CHECK(call(nr_sendto, {unsigned_of(ends[0]), address("named"), 5, 0, address(&nowhere.first), nowhere.second}) == 5);
    char buffer[8];
    CHECK(call(nr_recvfrom, {unsigned_of(ends[1]), address(buffer), sizeof buffer, msg_dontwait, 0, 0}) == 5);
    call(nr_close, {unsigned_of(ends[0])});
    call(nr_close, {unsigned_of(ends[1])});
}

/// How long a receive on `waiting` waits until `end` ends it, done 200 ms in by another thread; a close of `rescue`
/// 2 s in ends it otherwise, so that a receive that `end` does not wake fails rather than hangs.
template <typename End>
std::chrono::milliseconds seqpacket_wait(std::int64_t waiting, std::int64_t rescue, End end) {
    std::thread other([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        end();
        std::this_thread::sleep_for(std::chrono::seconds(2));
        call(nr_close, {unsigned_of(rescue)});
    });
    char buffer[8];
    const auto started = std::chrono::steady_clock::now();
    CHECK(call(nr_recvfrom, {unsigned_of(waiting), address(buffer), sizeof buffer, 0, 0, 0}) == 0);
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    other.join();
    return waited;
}

TEST(a_seqpacket_shutdown_ends_a_receive_that_waits) {
    // Linux wakes the receive at once, for the other's SHUT_WR as for this end's own SHUT_RD; Darwin wakes nothing
    // for a datagram, the runtime's mark does.
    constexpr std::uint64_t nr_shutdown = 210, shut_rd = 0, shut_wr = 1;
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_seqpacket, 0, address(ends)}) == 0);
    CHECK(seqpacket_wait(ends[1], ends[0], [&] { call(nr_shutdown, {unsigned_of(ends[0]), shut_wr}); }) <
          std::chrono::milliseconds(1500));
    call(nr_close, {unsigned_of(ends[1])});
    CHECK(call(nr_socketpair, {af_unix, sock_seqpacket, 0, address(ends)}) == 0);
    CHECK(seqpacket_wait(ends[0], ends[1], [&] { call(nr_shutdown, {unsigned_of(ends[0]), shut_rd}); }) <
          std::chrono::milliseconds(1500));
    call(nr_close, {unsigned_of(ends[0])});
}

TEST(two_receives_on_an_ended_seqpacket_never_get_the_mark) {
    // The runtime's mark stays queued behind the messages of an end that receives no more: two threads that receive
    // at once get the message and the end, never the mark (unix_dgram_recvmsg receives under u->iolock).
    constexpr std::uint64_t nr_shutdown = 210, shut_wr = 1;
    int wrong = 0;
    for (int round = 0; round < 300; ++round) {
        std::int32_t ends[2] = {-1, -1};
        CHECK(call(nr_socketpair, {af_unix, sock_seqpacket, 0, address(ends)}) == 0);
        CHECK(write_text(ends[0], "data!") == 5);
        CHECK(call(nr_shutdown, {unsigned_of(ends[0]), shut_wr}) == 0);
        std::atomic<int> ready{0};
        std::int64_t results[2] = {-1, -1};
        const auto receive = [&](int which) {
            char buffer[32];
            ++ready;
            while (ready.load() < 2) {
            }
            results[which] = call(nr_recvfrom, {unsigned_of(ends[1]), address(buffer), sizeof buffer, msg_dontwait, 0, 0});
        };
        std::thread other(receive, 1);
        receive(0);
        other.join();
        wrong += !((results[0] == 5 && results[1] == 0) || (results[0] == 0 && results[1] == 5));
        call(nr_close, {unsigned_of(ends[0])});
        call(nr_close, {unsigned_of(ends[1])});
    }
    CHECK(wrong == 0);
}

TEST(getsockopt_without_a_buffer_is_efault) {
    // sk_getsockopt copies the value to the guest's buffer: none is EFAULT, as setsockopt's.
    constexpr std::uint64_t nr_getsockopt = 209, sol_socket = 1, so_type = 3;
    CHECK(in_child([] {
        const auto fd = call(nr_socket, {af_unix, sock_stream, 0});
        std::uint32_t length = 4;
        CHECK(call(nr_getsockopt, {unsigned_of(fd), sol_socket, so_type, 0, address(&length)}) == -efault);
        call(nr_close, {unsigned_of(fd)});
    }));
}

/// Linux's struct msghdr and struct iovec on arm64.
struct TestMsghdr {
    std::uint64_t name = 0;
    std::uint32_t name_length = 0, pad = 0;
    std::uint64_t vectors = 0, vector_count = 0, control = 0, control_length = 0;
    std::int32_t flags = 0, pad2 = 0;
};
struct TestIovec {
    std::uint64_t base, length;
};
constexpr std::uint64_t nr_sendmsg = 211, nr_recvmsg = 212;

/// Sends a byte on `fd` with `fds` in SCM_RIGHTS.
std::int64_t send_rights(std::int64_t fd, std::initializer_list<std::int32_t> fds) {
    char data = 'r';
    TestIovec vector{address(&data), 1};
    alignas(8) unsigned char control[64] = {};
    const std::uint64_t length = 16 + fds.size() * sizeof(std::int32_t);
    const std::int32_t sol_socket = 1, scm_rights = 1;
    std::memcpy(control, &length, sizeof length);
    std::memcpy(control + 8, &sol_socket, sizeof sol_socket);
    std::memcpy(control + 12, &scm_rights, sizeof scm_rights);
    std::memcpy(control + 16, fds.begin(), fds.size() * sizeof(std::int32_t));
    TestMsghdr message;
    message.vectors = address(&vector);
    message.vector_count = 1;
    message.control = address(control);
    message.control_length = (length + 7) & ~std::uint64_t{7};
    return call(nr_sendmsg, {unsigned_of(fd), address(&message), 0});
}

/// A byte received on `fd` with `flags`: the call's result, the control's length, the flags and the descriptors.
struct ReceivedRights {
    std::int64_t result;
    std::uint64_t control_length;
    std::int32_t flags;
    std::vector<std::int32_t> fds;
};

ReceivedRights receive_rights(std::int64_t fd, std::uint64_t flags = 0) {
    char data = 0;
    TestIovec vector{address(&data), 1};
    alignas(8) unsigned char control[64] = {};
    TestMsghdr message;
    message.vectors = address(&vector);
    message.vector_count = 1;
    message.control = address(control);
    message.control_length = sizeof control;
    ReceivedRights out{call(nr_recvmsg, {unsigned_of(fd), address(&message), flags}), message.control_length,
                       message.flags, {}};
    std::uint64_t length = 0;
    if (out.control_length >= 16) std::memcpy(&length, control, sizeof length);
    for (std::uint64_t at = 16; at + sizeof(std::int32_t) <= length && at + sizeof(std::int32_t) <= sizeof control;
         at += sizeof(std::int32_t)) {
        std::int32_t got;
        std::memcpy(&got, control + at, sizeof got);
        out.fds.push_back(got);
    }
    return out;
}

TEST(a_peek_leaves_the_descriptors_of_scm_rights_in_flight) {
    // Darwin's MSG_PEEK gives a message's descriptors as zeros: the runtime passes none on a peek, and the receive
    // after it gets them. (Linux gives copies on a peek, unix_peek_fds: a departure, ADR-0054 step a.)
    CHECK(in_child([] {
        constexpr std::uint64_t msg_peek = 2;
        std::int32_t ends[2] = {-1, -1};
        CHECK(call(nr_socketpair, {af_unix, sock_stream, 0, address(ends)}) == 0);
        int pipe_ends[2];
        guest_pipe(pipe_ends);
        CHECK(write_text(pipe_ends[1], "peek") == 4);
        CHECK(send_rights(ends[0], {pipe_ends[0], pipe_ends[1]}) == 1);
        call(nr_close, {unsigned_of(pipe_ends[0])});
        call(nr_close, {unsigned_of(pipe_ends[1])});
        const auto peeked = receive_rights(ends[1], msg_peek);
        CHECK(peeked.result == 1 && peeked.control_length == 0 && peeked.fds.empty());
        CHECK(::fcntl(0, F_GETFD) != -1);  // the host's descriptor 0 is nobody's to take
        const auto received = receive_rights(ends[1]);
        CHECK(received.result == 1 && received.fds.size() == 2);
        if (received.fds.size() == 2) {
            CHECK(read_text(received.fds[0], 8) == "peek");
            for (const auto fd : received.fds) call(nr_close, {unsigned_of(fd)});
        }
        call(nr_close, {unsigned_of(ends[0])});
        call(nr_close, {unsigned_of(ends[1])});
        CHECK(::fcntl(0, F_GETFD) != -1);
    }));
}

TEST(descriptors_in_flight_arrive_as_sent_also_two_of_one_file) {
    // Two open descriptions of one file, each sent on a socketpair of its own and received in the other order:
    // each arrives as the one sent, with its own offset, as Linux passes the open file itself.
    const Scratch scratch;
    if (FILE *file = std::fopen((scratch.host + "/flight").c_str(), "wb")) {
        std::fputs("0123456789", file);
        std::fclose(file);
    }
    const auto first = open_guest(at_fdcwd, "flight", o_rdonly), second = open_guest(at_fdcwd, "flight", o_rdonly);
    CHECK(call(nr_lseek, {unsigned_of(second), 5, 0 /* SEEK_SET */}) == 5);
    std::int32_t a[2] = {-1, -1}, b[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_stream, 0, address(a)}) == 0);
    CHECK(call(nr_socketpair, {af_unix, sock_stream, 0, address(b)}) == 0);
    CHECK(send_rights(a[0], {static_cast<std::int32_t>(first)}) == 1);
    CHECK(send_rights(b[0], {static_cast<std::int32_t>(second)}) == 1);
    const auto from_b = receive_rights(b[1]), from_a = receive_rights(a[1]);
    CHECK(from_b.fds.size() == 1 && from_a.fds.size() == 1);
    if (from_b.fds.size() == 1 && from_a.fds.size() == 1) {
        CHECK(read_text(from_b.fds[0], 1) == "5");
        CHECK(read_text(from_a.fds[0], 1) == "0");
        call(nr_close, {unsigned_of(from_b.fds[0])});
        call(nr_close, {unsigned_of(from_a.fds[0])});
    }
    for (const auto fd : {first, second, std::int64_t{a[0]}, std::int64_t{a[1]}, std::int64_t{b[0]}, std::int64_t{b[1]}}) {
        call(nr_close, {unsigned_of(fd)});
    }
}

TEST(a_bind_goes_through_no_link_that_the_guest_plants) {
    // The runtime binds a socket under a name of its own before it gives it the guest's: a link that the guest
    // plants there, as at every name of the form it might guess, must not take the socket out of its tree.
    const Scratch scratch;
    char pattern[] = "/tmp/apkrt-outside-XXXXXX";
    const std::string outside = ::mkdtemp(pattern);
    for (int number = 0; number < 512; ++number) {
        const std::string planted = scratch.host + "/.apkrt-" + std::to_string(::getpid()) + "-" + std::to_string(number);
        static_cast<void>(::symlink((outside + "/escaped-" + std::to_string(number)).c_str(), planted.c_str()));
    }
    static_cast<void>(::symlink((outside + "/escaped-zeros").c_str(), (scratch.host + "/.apkrt-" + std::string(32, '0')).c_str()));
    const auto name = unix_name("/data/local/tmp/planted.sock");
    const auto fd = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_bind, {unsigned_of(fd), address(&name.first), name.second}) == 0);
    struct stat status{};
    CHECK(::lstat((scratch.host + "/planted.sock").c_str(), &status) == 0 && S_ISSOCK(status.st_mode));
    int escaped = 0;
    if (DIR *directory = ::opendir(outside.c_str())) {
        while (const dirent *entry = ::readdir(directory)) escaped += entry->d_name[0] != '.';
        ::closedir(directory);
    }
    CHECK(escaped == 0);
    call(nr_close, {unsigned_of(fd)});
    static_cast<void>(std::system(("rm -rf '" + outside + "'").c_str()));
}

TEST(so_rcvtimeo_ends_a_read_of_a_socket_too) {
    // sock_read_iter receives as recvmsg does, so the timeout ends a read with EAGAIN.
    constexpr std::uint64_t nr_setsockopt = 208, sol_socket = 1, so_rcvtimeo = 20;
    const struct {
        std::int64_t seconds, microseconds;
    } timeout{0, 150'000};
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_stream, 0, address(ends)}) == 0);
    CHECK(call(nr_setsockopt, {unsigned_of(ends[0]), sol_socket, so_rcvtimeo, address(&timeout), sizeof timeout}) == 0);
    std::thread late([&] {  // ends a read that waits on regardless, so that it fails instead of hanging
        std::this_thread::sleep_for(std::chrono::seconds(1));
        write_text(ends[1], "late");
    });
    char buffer[8];
    const auto started = std::chrono::steady_clock::now();
    CHECK(call(nr_read, {unsigned_of(ends[0]), address(buffer), sizeof buffer}) == -eagain);
    CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(140));
    late.join();
    call(nr_close, {unsigned_of(ends[0])});
    call(nr_close, {unsigned_of(ends[1])});
}

TEST(an_interest_in_epollrdhup_alone_sees_the_peers_shutdown) {
    // ep_poll reports what unix_poll sets within the interest: EPOLLRDHUP once the peer sends no more.
    constexpr std::uint64_t nr_epoll_ctl = 21, nr_epoll_pwait = 22, nr_shutdown = 210, epoll_ctl_add = 1, shut_wr = 1;
    constexpr std::uint32_t epollrdhup = 0x2000;
    struct LinuxEpollEvent {
        std::uint32_t events;
        std::uint64_t data;  // aligned: Linux packs the struct only on x86-64
    };
    std::int32_t ends[2] = {-1, -1};
    CHECK(call(nr_socketpair, {af_unix, sock_stream, 0, address(ends)}) == 0);
    const auto epoll = call(nr_epoll_create1, {0});
    LinuxEpollEvent interest{epollrdhup, 7};
    CHECK(call(nr_epoll_ctl, {unsigned_of(epoll), epoll_ctl_add, unsigned_of(ends[0]), address(&interest)}) == 0);
    LinuxEpollEvent ready[2] = {};
    CHECK(call(nr_epoll_pwait, {unsigned_of(epoll), address(ready), 2, 0, 0, 8}) == 0);
    CHECK(call(nr_shutdown, {unsigned_of(ends[1]), shut_wr}) == 0);
    CHECK(call(nr_epoll_pwait, {unsigned_of(epoll), address(ready), 2, 1000, 0, 8}) == 1);
    CHECK(ready[0].events == epollrdhup && ready[0].data == 7);
    for (const auto fd : {epoll, std::int64_t{ends[0]}, std::int64_t{ends[1]}}) call(nr_close, {unsigned_of(fd)});
}

TEST(a_bind_of_the_family_alone_gives_an_abstract_name_of_five_hex_digits) {
    // unix_autobind: the family, a NUL and "%05x", 8 bytes.
    const Scratch scratch;
    const auto fd = call(nr_socket, {af_unix, sock_dgram, 0});
    const std::uint16_t family = af_unix;
    CHECK(call(nr_bind, {unsigned_of(fd), address(&family), sizeof family}) == 0);
    const auto name = name_of(nr_getsockname, fd);
    CHECK(name.size() == 8 && name[2] == '\0' && std::all_of(name.begin() + 3, name.end(), [](char digit) {
              return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
          }));
    call(nr_close, {unsigned_of(fd)});
}

TEST(so_acceptconn_tells_a_listening_socket) {
    const Scratch scratch;
    constexpr std::uint64_t nr_getsockopt = 209, sol_socket = 1, so_acceptconn = 30;
    const auto name = unix_name("listening.sock");
    const auto fd = call(nr_socket, {af_unix, sock_stream, 0});
    const auto accepting = [&] {
        std::int32_t value = -1;
        std::uint32_t length = sizeof value;
        CHECK(call(nr_getsockopt, {unsigned_of(fd), sol_socket, so_acceptconn, address(&value), address(&length)}) == 0);
        return value;
    };
    CHECK(call(nr_bind, {unsigned_of(fd), address(&name.first), name.second}) == 0);
    CHECK(accepting() == 0);
    CHECK(call(nr_listen, {unsigned_of(fd), 4}) == 0);
    CHECK(accepting() == 1);
    call(nr_close, {unsigned_of(fd)});
}

TEST(msg_trunc_tells_the_length_of_a_datagram_that_came_during_the_wait) {
    // Darwin's loopback hands a UDP datagram over after sendto returned, so a recv right after it waits; MSG_TRUNC
    // then tells the length of the datagram that came, not of none.
    constexpr std::uint64_t af_inet = 2, msg_trunc = 0x20;
    struct LinuxInetName {
        std::uint16_t family = af_inet;
        std::uint16_t port = 0;
        std::uint8_t address[4] = {127, 0, 0, 1};
        std::uint8_t zero[8] = {};
    } receiver_name;
    const auto receiver = call(nr_socket, {af_inet, sock_dgram, 0}), sender = call(nr_socket, {af_inet, sock_dgram, 0});
    CHECK(call(nr_bind, {unsigned_of(receiver), address(&receiver_name), sizeof receiver_name}) == 0);
    std::uint32_t length = sizeof receiver_name;
    CHECK(call(nr_getsockname, {unsigned_of(receiver), address(&receiver_name), address(&length)}) == 0);
    const std::string sent(100, 'u');
    for (int round = 0; round < 20; ++round) {
        CHECK(call(nr_sendto, {unsigned_of(sender), address(sent.data()), sent.size(), 0, address(&receiver_name),
                               sizeof receiver_name}) == 100);
        char buffer[10];
        CHECK(call(nr_recvfrom, {unsigned_of(receiver), address(buffer), sizeof buffer, msg_trunc, 0, 0}) == 100);
    }
    call(nr_close, {unsigned_of(sender)});
    call(nr_close, {unsigned_of(receiver)});
}

TEST(an_abstract_name_goes_with_its_socket) {
    const Scratch scratch;
    LinuxUnixName name;
    std::memcpy(name.path, "\0abstract-test", 14);
    const std::uint64_t length = 2 + 14;
    for (int round = 0; round < 2; ++round) {  // the name is free again once its socket is closed
        const auto fd = call(nr_socket, {af_unix, sock_stream, 0});
        CHECK(call(nr_bind, {unsigned_of(fd), address(&name), length}) == 0);
        CHECK(name_of(nr_getsockname, fd) == std::string(reinterpret_cast<const char *>(&name), length));
        call(nr_close, {unsigned_of(fd)});
    }
    const auto pair_check = [&] {
        std::int32_t ends[2] = {-1, -1};
        CHECK(call(nr_socketpair, {af_unix, sock_stream, 0, address(ends)}) == 0);
        CHECK(write_text(ends[0], "pair") == 4 && read_text(ends[1], 8) == "pair");
        call(nr_close, {unsigned_of(ends[0])});
        call(nr_close, {unsigned_of(ends[1])});
    };
    pair_check();
}

// --- memfd (memfd_create, F_ADD_SEALS and F_GET_SEALS) ---------------------------------------------------------------

constexpr std::uint64_t nr_memfd_create = 279, nr_fallocate = 47;
constexpr std::uint64_t mfd_allow_sealing = 2;
constexpr std::uint64_t f_add_seals = 1033, f_get_seals = 1034;
constexpr std::uint64_t f_seal_shrink = 2, f_seal_grow = 4, f_seal_write = 8;
constexpr std::uint64_t map_shared = 0x01;
constexpr std::uint64_t falloc_keep_size = 1, falloc_punch_hole = 2, falloc_zero_range = 0x10;
constexpr std::int64_t ebusy = 16, enodev = 19, eopnotsupp = 95;

/// The memfds' files in the runtime's own folder, apkrt-unix-<pid> in the user's temporary folder.
std::set<std::string> memfd_files() {
    char temporary[MAXPATHLEN] = "";
    ::confstr(_CS_DARWIN_USER_TEMP_DIR, temporary, sizeof temporary);
    std::set<std::string> names;
    if (DIR *directory = ::opendir((std::string(temporary) + "apkrt-unix-" + std::to_string(::getpid())).c_str())) {
        while (const dirent *entry = ::readdir(directory)) {
            if (std::string_view(entry->d_name).starts_with("memfd-")) names.insert(entry->d_name);
        }
        ::closedir(directory);
    }
    return names;
}

std::string link_of(std::int64_t fd) {
    return "/proc/self/fd/" + std::to_string(fd);
}

TEST(a_memfds_seals_and_size_are_shared_by_its_dups_and_reopens) {
    // The seals live in Linux's shmem inode: every open file of the memfd has them, a dup the same open file, a reopen
    // through /proc/self/fd another one with its own offset.
    const Scratch scratch;
    const auto fd = call(nr_memfd_create, {address("shared"), mfd_allow_sealing});
    CHECK(fd >= 0);
    const auto duplicate = call(nr_dup, {unsigned_of(fd)});
    const auto reopened = open_guest(at_fdcwd, link_of(fd).c_str(), o_rdwr);
    CHECK(duplicate >= 0 && reopened >= 0 && host_of(reopened) != host_of(fd));
    CHECK(call(nr_fcntl, {unsigned_of(reopened), f_add_seals, f_seal_grow}) == 0);
    for (const auto each : {fd, duplicate, reopened}) {
        CHECK(call(nr_fcntl, {unsigned_of(each), f_get_seals}) == static_cast<std::int64_t>(f_seal_grow));
    }
    CHECK(write_text(fd, "abc") == -eperm);  // past the end, which F_SEAL_GROW keeps where it is
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_add_seals, 0}) == 0);
    CHECK(call(nr_ftruncate, {unsigned_of(duplicate), 0}) == 0);
    for (const auto each : {fd, duplicate, reopened}) call(nr_close, {unsigned_of(each)});

    const auto second = call(nr_memfd_create, {address("offsets"), 0});
    CHECK(write_text(second, "abc") == 3);
    const auto again = open_guest(at_fdcwd, link_of(second).c_str(), o_rdonly);
    const auto copy = call(nr_dup, {unsigned_of(second)});
    CHECK(call(nr_lseek, {unsigned_of(again), 0, 1}) == 0 && call(nr_lseek, {unsigned_of(copy), 0, 1}) == 3);
    CHECK(read_text(again, 8) == "abc");
    for (const auto each : {second, again, copy}) call(nr_close, {unsigned_of(each)});
}

TEST(a_memfds_file_goes_with_its_last_open_file) {
    const Scratch scratch;
    const auto before = memfd_files();
    const auto fd = call(nr_memfd_create, {address("kept"), 0});
    CHECK(fd >= 0 && memfd_files().size() == before.size() + 1);
    CHECK(call(nr_ftruncate, {unsigned_of(fd), page}) == 0);
    const auto reopened = open_guest(at_fdcwd, link_of(fd).c_str(), o_rdonly);
    CHECK(reopened >= 0);
    const auto mapped = static_cast<std::uint64_t>(
        call(nr_mmap, {0, page, prot_read | prot_write, map_shared, unsigned_of(fd), 0}));
    call(nr_close, {unsigned_of(fd)});
    CHECK(memfd_files().size() == before.size() + 1);  // the reopen still has it
    call(nr_close, {unsigned_of(reopened)});
    CHECK(memfd_files() == before);
    // A mapping outlives every open file of it, as on Linux.
    auto *bytes = reinterpret_cast<volatile char *>(mapped);
    bytes[7] = 'm';
    CHECK(bytes[7] == 'm');
    CHECK(call(nr_munmap, {mapped, page}) == 0);
}

TEST(a_reopen_through_proc_self_fd_takes_linuxs_open_flags) {
    const Scratch scratch;
    const auto fd = call(nr_memfd_create, {address("flags"), mfd_allow_sealing});
    CHECK(write_text(fd, "abc") == 3);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_add_seals, f_seal_shrink}) == 0);
    CHECK(open_guest(at_fdcwd, link_of(fd).c_str(), o_rdwr | o_trunc) == -eperm);  // do_truncate under F_SEAL_SHRINK
    CHECK(open_guest(at_fdcwd, link_of(fd).c_str(), o_rdonly | o_directory) == -enotdir);
    CHECK(open_guest(at_fdcwd, link_of(fd).c_str(), o_rdwr | o_creat | o_excl, 0600) == -eexist);
    const auto appending = open_guest(at_fdcwd, link_of(fd).c_str(), o_wronly | o_append | o_cloexec);
    CHECK(appending >= 0 && write_text(appending, "d") == 1);
    CHECK(call(nr_fcntl, {unsigned_of(appending), 1 /* F_GETFD */}) == 1);
    char text[8] = {};
    CHECK(call(nr_pread64, {unsigned_of(fd), address(text), sizeof text, 0}) == 4 && std::string(text) == "abcd");
    for (const auto each : {fd, appending}) call(nr_close, {unsigned_of(each)});
}

TEST(f_seal_write_waits_for_every_part_of_a_shared_mapping) {
    // Linux counts the shared mappings of a writable open file (i_mmap_writable): F_SEAL_WRITE is EBUSY while any part
    // of one stays mapped, wherever mremap moved it, and a mapping that MAP_FIXED replaced counts no more.
    const Scratch scratch;
    const auto fd = call(nr_memfd_create, {address("busy"), mfd_allow_sealing});
    CHECK(call(nr_ftruncate, {unsigned_of(fd), 4 * page}) == 0);
    const auto mapped =
        static_cast<std::uint64_t>(call(nr_mmap, {0, 4 * page, prot_read, map_shared, unsigned_of(fd), 0}));
    CHECK(mapped % page == 0);
    CHECK(call(nr_munmap, {mapped, 2 * page}) == 0);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_add_seals, f_seal_write}) == -ebusy);
    const auto target = map_anonymous_pages(2);
    CHECK(call(nr_mremap, {mapped + 2 * page, 2 * page, 2 * page, mremap_maymove | mremap_fixed, target}) ==
          static_cast<std::int64_t>(target));
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_add_seals, f_seal_write}) == -ebusy);
    CHECK(call(nr_munmap, {target, page}) == 0);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_add_seals, f_seal_write}) == -ebusy);
    CHECK(call(nr_munmap, {target + page, page}) == 0);
    CHECK(call(nr_fcntl, {unsigned_of(fd), f_add_seals, f_seal_write}) == 0);
    call(nr_close, {unsigned_of(fd)});

    const auto other = call(nr_memfd_create, {address("replaced"), mfd_allow_sealing});
    CHECK(call(nr_ftruncate, {unsigned_of(other), page}) == 0);
    const auto shared = static_cast<std::uint64_t>(
        call(nr_mmap, {0, page, prot_read | prot_write, map_shared, unsigned_of(other), 0}));
    CHECK(call(nr_fcntl, {unsigned_of(other), f_add_seals, f_seal_write}) == -ebusy);
    CHECK(call(nr_mmap, {shared, page, prot_read | prot_write, map_private | map_anonymous | map_fixed, ~0ull, 0}) ==
          static_cast<std::int64_t>(shared));
    CHECK(call(nr_fcntl, {unsigned_of(other), f_add_seals, f_seal_write}) == 0);
    CHECK(call(nr_munmap, {shared, page}) == 0);
    call(nr_close, {unsigned_of(other)});
}

TEST(a_memfds_mode_and_owner_are_set_by_nobody) {
    // SELinux refuses setattr on a memfd's label, appdomain_tmpfs [verified: the emulator, 2026-10-08]; fstat
    // shows the app's ids, the mode memfd_create gave and no link.
    const Scratch scratch;
    const auto fd = call(nr_memfd_create, {address("attributes"), 0});
    CHECK(call(nr_fchmod, {unsigned_of(fd), 0600}) == -eacces);
    CHECK(call(nr_fchown, {unsigned_of(fd), 10100, 10100}) == -eacces);
    LinuxStat status{};
    CHECK(call(nr_fstat, {unsigned_of(fd), address(&status)}) == 0);
    CHECK((status.mode & 0170000) == 0100000 && (status.mode & 07777) == 0777 && status.nlink == 0);
    CHECK(status.uid == 10100 && status.gid == 10100);
    call(nr_close, {unsigned_of(fd)});
}

TEST(fcntl_looks_at_the_number_before_the_command) {
    CHECK(call(nr_fcntl, {999, f_get_seals}) == -ebadf);
    CHECK(call(nr_fcntl, {999, 9999}) == -ebadf);
}

TEST(fallocate_answers_as_linux_for_files_and_for_what_is_none) {
    // vfs_fallocate's checks, then the file's: an allocation that grows the file, one that keeps its size, and a hole,
    // which reads as zeros. ZERO_RANGE, COLLAPSE_RANGE and INSERT_RANGE are EOPNOTSUPP, as on tmpfs.
    const Scratch scratch;
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/sized", o_creat | o_rdwr, 0600);
    CHECK(write_text(fd, "0123456789") == 10);
    LinuxStat status{};
    const auto size = [&] {
        call(nr_fstat, {unsigned_of(fd), address(&status)});
        return status.size;
    };
    CHECK(call(nr_fallocate, {unsigned_of(fd), 0, 0, 100}) == 0 && size() == 100);
    CHECK(call(nr_fallocate, {unsigned_of(fd), falloc_keep_size, 0, 200}) == 0 && size() == 100);
    CHECK(call(nr_fallocate, {unsigned_of(fd), falloc_punch_hole | falloc_keep_size, 2, 3}) == 0 && size() == 100);
    CHECK(scratch.contents("sized").substr(0, 10) == std::string("01\0\0\0" "56789", 10));
    CHECK(call(nr_fallocate, {unsigned_of(fd), falloc_punch_hole, 0, 1}) == -eopnotsupp);  // without KEEP_SIZE
    CHECK(call(nr_fallocate, {unsigned_of(fd), falloc_zero_range, 0, 1}) == -eopnotsupp);
    CHECK(call(nr_fallocate, {unsigned_of(fd), 0x100, 0, 1}) == -eopnotsupp);
    CHECK(call(nr_fallocate, {unsigned_of(fd), 0, unsigned_of(-1), 1}) == -einval);
    CHECK(call(nr_fallocate, {unsigned_of(fd), 0, 0, 0}) == -einval);
    const auto reader = open_guest(at_fdcwd, "/data/local/tmp/sized", o_rdonly);
    CHECK(call(nr_fallocate, {unsigned_of(reader), 0, 0, 1}) == -ebadf);
    int ends[2];
    guest_pipe(ends);
    CHECK(call(nr_fallocate, {unsigned_of(ends[1]), 0, 0, 1}) == -espipe);
    const auto socket = call(nr_socket, {af_unix, sock_stream, 0});
    CHECK(call(nr_fallocate, {unsigned_of(socket), 0, 0, 1}) == -enodev);
    CHECK(call(nr_fallocate, {999, 0, 0, 1}) == -ebadf);
    for (const auto each : {fd, reader, std::int64_t{ends[0]}, std::int64_t{ends[1]}, socket}) {
        call(nr_close, {unsigned_of(each)});
    }
}

// --- Netlink and the interfaces (ADR-0054 step c) --------------------------------------------------------------------
// netlink_test checks the names and the kernel's bytes, fixtures/suite/ifaddrs-test bionic's getifaddrs and the ioctls
// against Android 15. Here: the socket around them, and what SELinux refuses an app, which the shell that runs the
// fixtures on Android may do.

constexpr std::uint64_t nr_setsockopt = 208, nr_getsockopt = 209, nr_shutdown = 210;
constexpr std::uint64_t af_inet = 2, af_inet6 = 10, af_netlink = 16, sock_raw = 3;
constexpr std::uint64_t sol_socket = 1, so_type = 3, so_protocol = 38, so_domain = 39, sol_netlink = 270;
constexpr std::uint64_t netlink_add_membership = 1, netlink_drop_membership = 2, netlink_listen_all_nsid = 8,
                        netlink_list_memberships = 9, netlink_ext_ack = 11;
constexpr std::uint64_t msg_peek = 2, msg_trunc = 0x20;
constexpr std::uint64_t siocgifname = 0x8910, siocgifconf = 0x8912, siocgifflags = 0x8913, siocgifaddr = 0x8915,
                        siocgifdstaddr = 0x8917, siocgifbrdaddr = 0x8919, siocgifnetmask = 0x891b,
                        siocgifmtu = 0x8921, siocgifhwaddr = 0x8927, siocgifindex = 0x8933;
constexpr std::uint64_t fionread = 0x541b, fionbio = 0x5421;
constexpr std::int64_t enoprotoopt = 92, esocktnosupport = 94;

/// Linux's sockaddr_nl.
struct LinuxNetlinkName {
    std::uint16_t family = af_netlink, pad = 0;
    std::uint32_t port = 0, groups = 0;
};
static_assert(sizeof(LinuxNetlinkName) == 12);

/// RTM_GETADDR's dump as bionic's NetlinkConnection asks for it (or `type` with its flags).
struct NetlinkRequest {
    std::uint32_t length = 20;
    std::uint16_t type = 22, flags = 0x301;  // NLM_F_REQUEST | NLM_F_DUMP
    std::uint32_t sequence = 1, port = 0;
    unsigned char family = 0, pad[3] = {};
};
static_assert(sizeof(NetlinkRequest) == 20);

/// Linux's sockaddr_in.
struct LinuxInetName {
    std::uint16_t family, port;
    std::uint32_t address;
    unsigned char zero[8];
};

/// Linux's struct ifreq on arm64: the name, then a union of 24 bytes.
struct LinuxIfreq {
    char name[16] = {};
    union {
        LinuxInetName in;
        std::int16_t flags;
        std::int32_t value;  // ifr_ifindex, ifr_mtu
        unsigned char raw[24];
    };
};
static_assert(sizeof(LinuxIfreq) == 40);

LinuxIfreq ifreq_of(const char *name) {
    LinuxIfreq request{};
    std::memset(request.raw, 0, sizeof request.raw);
    std::strncpy(request.name, name, sizeof request.name - 1);
    return request;
}

std::int64_t netlink_socket(std::uint64_t type = sock_raw) {
    return call(nr_socket, {af_netlink, type | sock_cloexec, 0});
}

std::uint32_t port_of(std::int64_t fd) {
    LinuxNetlinkName name;
    std::uint32_t length = sizeof name;
    CHECK(call(nr_getsockname, {unsigned_of(fd), address(&name), address(&length)}) == 0);
    CHECK(length == 12 && name.family == af_netlink && name.groups == 0);
    return name.port;
}

std::int64_t send_request(std::int64_t fd, const NetlinkRequest &request) {
    return call(nr_sendto, {unsigned_of(fd), address(&request), sizeof request, 0, 0, 0});
}

/// The messages of the datagrams that answer a dump, up to NLMSG_DONE, which must be there already.
std::vector<std::string> dump_messages(std::int64_t fd, std::uint32_t sequence) {
    std::vector<std::string> messages;
    for (int datagram = 0; datagram < 64; ++datagram) {
        std::string buffer(16384, '\0');
        LinuxNetlinkName from;
        from.family = 0;
        std::uint32_t from_length = sizeof from;
        const auto got = call(nr_recvfrom, {unsigned_of(fd), address(buffer.data()), buffer.size(), msg_dontwait,
                                            address(&from), address(&from_length)});
        CHECK(got > 0);
        if (got <= 0) return messages;
        CHECK(from_length == 12 && from.family == af_netlink && from.port == 0 && from.groups == 0);  // the kernel
        std::size_t at = 0;
        while (at + 16 <= static_cast<std::size_t>(got)) {
            std::uint32_t length, seq, pid;
            std::uint16_t type;
            std::memcpy(&length, buffer.data() + at, 4);
            std::memcpy(&type, buffer.data() + at + 4, 2);
            std::memcpy(&seq, buffer.data() + at + 8, 4);
            std::memcpy(&pid, buffer.data() + at + 12, 4);
            CHECK(length >= 16 && at + length <= static_cast<std::size_t>(got) && seq == sequence);
            CHECK(pid == port_of(fd));
            if (length < 16 || at + length > static_cast<std::size_t>(got)) return messages;
            if (type == 3) return messages;  // NLMSG_DONE
            messages.push_back(buffer.substr(at, length));
            at += (length + 3) & ~3u;
        }
    }
    CHECK(false);  // no NLMSG_DONE
    return messages;
}

/// An RTM_NEWADDR message's family, prefix, scope and index, and its attributes by type.
struct NewAddress {
    int family = 0, prefix = 0, scope = 0;
    std::uint32_t index = 0;
    std::map<int, std::string> attributes;
};

NewAddress parse_new_address(const std::string &message) {
    NewAddress result;
    std::uint16_t type;
    std::memcpy(&type, message.data() + 4, 2);
    CHECK(type == 20 && message.size() >= 24);
    if (type != 20 || message.size() < 24) return result;
    result.family = static_cast<unsigned char>(message[16]);
    result.prefix = static_cast<unsigned char>(message[17]);
    result.scope = static_cast<unsigned char>(message[19]);
    std::memcpy(&result.index, message.data() + 20, 4);
    for (std::size_t at = 24; at + 4 <= message.size();) {
        std::uint16_t length, kind;
        std::memcpy(&length, message.data() + at, 2);
        std::memcpy(&kind, message.data() + at + 2, 2);
        if (length < 4 || at + length > message.size()) break;
        result.attributes[kind] = message.substr(at + 4, length - 4);
        at += (length + 3u) & ~3u;
    }
    return result;
}

TEST(an_app_may_open_netlink_route_alone) {
    CHECK(stderr_of([] {
              for (const std::uint64_t type : {sock_raw, sock_dgram, sock_dgram | sock_nonblock}) {
                  const auto fd = netlink_socket(type);
                  CHECK(fd >= 0);
                  call(nr_close, {unsigned_of(fd)});
              }
              CHECK(call(nr_socket, {af_netlink, sock_stream, 0}) == -esocktnosupport);
              CHECK(call(nr_socket, {af_netlink, sock_seqpacket, 0}) == -esocktnosupport);
              // SELinux lets an app create no other netlink socket (app_neverallows.te), before the kernel's checks.
              for (const std::uint64_t protocol : {4ull, 7ull, 9ull, 15ull, 16ull, 31ull, 99ull}) {
                  CHECK(call(nr_socket, {af_netlink, sock_dgram, protocol}) == -eacces);
              }
              CHECK(call(nr_socket, {af_netlink, sock_stream, 15}) == -eacces);
              CHECK(call(nr_socketpair, {af_netlink, sock_raw, 0, address(nullptr)}) == -eopnotsupp);
              CHECK(call(nr_socketpair, {af_netlink, sock_stream, 0, address(nullptr)}) == -esocktnosupport);
              CHECK(call(nr_socketpair, {af_netlink, sock_raw, 15, address(nullptr)}) == -eacces);
          }).empty());
}

// socketpair of AF_INET or AF_INET6: Linux's sock_create runs inet_create's checks of the type and the protocol first,
// then the protocol's socketpair refuses (ADR-0054 step c2a).
TEST(an_inet_socketpair_is_checked_as_a_socket_before_it_is_refused) {
    constexpr std::int64_t eprotonosupport = 93, esocktnosupport_ = 94, eopnotsupp_ = 95;
    CHECK(call(nr_socketpair, {af_inet, 1, 0, address(nullptr)}) == -eopnotsupp_);   // SOCK_STREAM
    CHECK(call(nr_socketpair, {af_inet6, 2, 0, address(nullptr)}) == -eopnotsupp_);  // SOCK_DGRAM
    CHECK(call(nr_socketpair, {af_inet, 1, 17, address(nullptr)}) == -eprotonosupport);  // SOCK_STREAM, IPPROTO_UDP
    CHECK(call(nr_socketpair, {af_inet6, sock_raw, 0, address(nullptr)}) == -eperm);     // CAP_NET_RAW
    CHECK(call(nr_socketpair, {af_inet, 5, 0, address(nullptr)}) == -esocktnosupport_);  // SOCK_SEQPACKET
}

// Socket options set after the connection has closed (net-option-late): the peer closed and this end did SHUT_WR, so
// the socket neither sends nor receives. Linux keeps TCP_NODELAY, SO_KEEPALIVE and SO_LINGER on it and reads them back;
// Darwin refuses setsockopt on such a socket (EINVAL), so the runtime remembers them and answers from its own record.
TEST(socket_options_set_after_the_connection_closed_are_kept_as_on_linux) {
    constexpr std::uint64_t ipproto_tcp = 6, tcp_nodelay = 1, so_keepalive = 9, so_linger = 13, shut_wr = 1;
    const auto server = call(nr_socket, {af_inet, sock_stream, 0});
    CHECK(server >= 0);
    LinuxInetName name{static_cast<std::uint16_t>(af_inet), 0, 0x0100'007f, {}};  // 127.0.0.1, an ephemeral port
    CHECK(call(nr_bind, {unsigned_of(server), address(&name), sizeof name}) == 0);
    std::uint32_t length = sizeof name;
    CHECK(call(nr_getsockname, {unsigned_of(server), address(&name), address(&length)}) == 0);
    CHECK(call(nr_listen, {unsigned_of(server), 1}) == 0);
    const auto client = call(nr_socket, {af_inet, sock_stream, 0});
    CHECK(call(nr_connect, {unsigned_of(client), address(&name), sizeof name}) == 0);
    const auto accepted = call(nr_accept4, {unsigned_of(server), 0, 0, 0});
    CHECK(accepted >= 0);
    call(nr_close, {unsigned_of(accepted)});  // the peer closes its end; this end reads the end of the stream next
    char byte = 0;
    CHECK(call(nr_read, {unsigned_of(client), address(&byte), 1}) == 0);
    CHECK(call(nr_shutdown, {unsigned_of(client), shut_wr}) == 0);  // and shuts its own sending side down too

    const int one = 1;
    const struct { int on, seconds; } linger{1, 3};  // Linux struct linger: l_onoff, l_linger
    CHECK(call(nr_setsockopt, {unsigned_of(client), ipproto_tcp, tcp_nodelay, address(&one), sizeof one}) == 0);
    CHECK(call(nr_setsockopt, {unsigned_of(client), sol_socket, so_keepalive, address(&one), sizeof one}) == 0);
    CHECK(call(nr_setsockopt, {unsigned_of(client), sol_socket, so_linger, address(&linger), sizeof linger}) == 0);

    int nodelay = -1, keepalive = -1;
    struct { int on, seconds; } back{-1, -1};
    std::uint32_t room = sizeof nodelay;
    CHECK(call(nr_getsockopt, {unsigned_of(client), ipproto_tcp, tcp_nodelay, address(&nodelay), address(&room)}) == 0);
    room = sizeof keepalive;
    CHECK(call(nr_getsockopt,
               {unsigned_of(client), sol_socket, so_keepalive, address(&keepalive), address(&room)}) == 0);
    room = sizeof back;
    CHECK(call(nr_getsockopt, {unsigned_of(client), sol_socket, so_linger, address(&back), address(&room)}) == 0);
    CHECK(nodelay == 1);  // all three read back as Linux keeps them, not Darwin's refused defaults
    CHECK(keepalive == 1);
    CHECK(back.on == 1 && back.seconds == 3);

    call(nr_close, {unsigned_of(client)});
    call(nr_close, {unsigned_of(server)});
}

// A loopback UDP datagram longer than Darwin's net.inet.udp.maxdgram, 9,216 bytes, the host socket's send buffer:
// Linux takes up to 65,507 bytes over IPv4 and 65,527 over IPv6 whatever SO_SNDBUF says, and queues one into an empty
// receive queue whatever SO_RCVBUF says (ADR-0054 step c2).
TEST(a_loopback_udp_datagram_is_as_long_as_on_linux_whatever_the_buffers_say) {
    constexpr std::uint64_t so_sndbuf = 7, so_rcvbuf = 8, so_rcvtimeo = 20;
    constexpr std::int64_t edestaddrreq = 89, emsgsize = 90;
    struct LinuxInet6Name {
        std::uint16_t family, port;
        std::uint32_t flow;
        unsigned char address[16];
        std::uint32_t scope;
    };
    for (const bool six : {false, true}) {
        const auto fd = call(nr_socket, {six ? af_inet6 : af_inet, sock_dgram, 0});
        CHECK(fd >= 0);
        const struct {
            std::int64_t seconds, microseconds;
        } timeout{2, 0};
        CHECK(call(nr_setsockopt, {unsigned_of(fd), sol_socket, so_rcvtimeo, address(&timeout), sizeof timeout}) == 0);
        LinuxInetName four{static_cast<std::uint16_t>(af_inet), 0, 0x0100'007f, {}};  // 127.0.0.1
        LinuxInet6Name six_name{static_cast<std::uint16_t>(af_inet6), 0, 0, {}, 0};
        six_name.address[15] = 1;
        void *name = six ? static_cast<void *>(&six_name) : static_cast<void *>(&four);
        std::uint32_t length = six ? sizeof six_name : sizeof four;
        CHECK(call(nr_bind, {unsigned_of(fd), address(name), length}) == 0);
        CHECK(call(nr_getsockname, {unsigned_of(fd), address(name), address(&length)}) == 0);
        const std::uint64_t most = six ? 65'527 : 65'507;
        const std::vector<char> sent(most + 1, 'u');
        std::vector<char> received(most + 2);
        const auto passes = [&](std::uint64_t size) {
            const auto result =
                call(nr_sendto, {unsigned_of(fd), address(sent.data()), size, 0, address(name), length});
            if (result < 0) return result;
            return call(nr_recvfrom, {unsigned_of(fd), address(received.data()), received.size(), 0, 0, 0});
        };
        CHECK(passes(20'000) == 20'000);
        CHECK(passes(most) == static_cast<std::int64_t>(most));
        CHECK(passes(most + 1) == -emsgsize);
        // A vector longer than SSIZE_MAX is EINVAL before the protocol looks (copy_iovec_from_user).
        TestIovec huge{address(sent.data()), std::uint64_t{1} << 63};
        TestMsghdr message;
        message.name = address(name);
        message.name_length = length;
        message.vectors = address(&huge);
        message.vector_count = 1;
        CHECK(call(nr_sendmsg, {unsigned_of(fd), address(&message), 0}) == -einval);
        // Small buffers. Over IPv6 a datagram that lo fragments (above some 65,488 bytes) would get ENOBUFS beyond
        // twice sk_sndbuf on Linux (__ip6_append_data), which the runtime does not give (a named departure).
        const std::int32_t small = 1024;
        CHECK(call(nr_setsockopt, {unsigned_of(fd), sol_socket, so_sndbuf, address(&small), sizeof small}) == 0);
        CHECK(call(nr_setsockopt, {unsigned_of(fd), sol_socket, so_rcvbuf, address(&small), sizeof small}) == 0);
        const std::uint64_t unfragmented = six ? 60'000 : most;
        CHECK(passes(unfragmented) == static_cast<std::int64_t>(unfragmented));
        // Without a name: a connected socket's peer gets the same answer; an unconnected socket has none first.
        const auto unconnected = call(nr_socket, {six ? af_inet6 : af_inet, sock_dgram, 0});
        CHECK(call(nr_sendto, {unsigned_of(unconnected), address(sent.data()), most + 1, 0, 0, 0}) == -edestaddrreq);
        CHECK(call(nr_connect, {unsigned_of(fd), address(name), length}) == 0);
        CHECK(call(nr_sendto, {unsigned_of(fd), address(sent.data()), most + 1, 0, 0, 0}) == -emsgsize);
        CHECK(call(nr_sendto, {unsigned_of(fd), address(sent.data()), most, 0, 0, 0}) ==
              static_cast<std::int64_t>(most));
        call(nr_close, {unsigned_of(unconnected)});
        call(nr_close, {unsigned_of(fd)});
    }
    // An IPv4-mapped name on an IPv6 socket takes IPv4's path (udp_sendmsg) and its longest, 65,507 bytes.
    const auto six = call(nr_socket, {af_inet6, sock_dgram, 0});
    LinuxInet6Name mapped{static_cast<std::uint16_t>(af_inet6), 0x0900, 0, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1},
             0};  // ::ffff:127.0.0.1, port 9
    const std::vector<char> data(65'508, 'm');
    CHECK(call(nr_sendto, {unsigned_of(six), address(data.data()), data.size(), 0, address(&mapped), sizeof mapped}) ==
          -90);  // EMSGSIZE
    call(nr_close, {unsigned_of(six)});
}

// connect with AF_UNSPEC ends a UDP socket's association. The runtime keeps Darwin's answer as a named departure
// (ADR-0054 step c2): the port stays and the address goes to the wildcard, where Linux's __udp_disconnect keeps an
// address that bind named and drops a port it did not. This pins the departure, so that a change to it is noticed.
TEST(a_udp_disconnect_keeps_the_port_and_resets_the_address_as_darwin_does) {
    for (const bool six : {false, true}) {
        const auto fd = call(nr_socket, {six ? af_inet6 : af_inet, sock_dgram, 0});
        CHECK(fd >= 0);
        unsigned char bound[28] = {}, after[28] = {};
        bound[0] = static_cast<unsigned char>(six ? af_inet6 : af_inet);
        if (six) {
            bound[23] = 1;  // ::1
        } else {
            bound[4] = 127, bound[7] = 1;  // 127.0.0.1
        }
        std::uint32_t length = six ? 28 : 16;
        CHECK(call(nr_bind, {unsigned_of(fd), address(bound), length}) == 0);
        CHECK(call(nr_getsockname, {unsigned_of(fd), address(bound), address(&length)}) == 0);
        CHECK(call(nr_connect, {unsigned_of(fd), address(bound), length}) == 0);
        const std::uint16_t unspecified = 0;
        CHECK(call(nr_connect, {unsigned_of(fd), address(&unspecified), sizeof unspecified}) == 0);
        std::uint32_t after_length = sizeof after;
        CHECK(call(nr_getsockname, {unsigned_of(fd), address(after), address(&after_length)}) == 0);
        CHECK(after_length == length && std::memcmp(after, bound, 4) == 0);  // the family and the port
        const unsigned char wildcard[16] = {};
        CHECK(std::memcmp(after + (six ? 8 : 4), wildcard, six ? 16 : 4) == 0);
        CHECK(call(nr_getpeername, {unsigned_of(fd), address(after), address(&after_length)}) == -107);  // ENOTCONN
        call(nr_close, {unsigned_of(fd)});
    }
}

TEST(netlink_bind_is_refused_and_the_port_comes_with_the_first_send) {
    CHECK(in_child([] {
        const auto fd = netlink_socket();
        CHECK(port_of(fd) == 0);
        LinuxNetlinkName name;
        CHECK(call(nr_bind, {unsigned_of(fd), address(&name), sizeof name}) == -eacces);  // SELinux: no bind for apps
        name.groups = 1;
        CHECK(call(nr_bind, {unsigned_of(fd), address(&name), sizeof name}) == -eacces);
        CHECK(call(nr_bind, {unsigned_of(fd), address(&name), 4}) == -eacces);
        CHECK(send_request(fd, NetlinkRequest{}) == 20);
        CHECK(port_of(fd) == static_cast<std::uint32_t>(::getpid()));  // netlink_autobind: the process's ID first
        LinuxNetlinkName peer;
        peer.family = 0;
        std::uint32_t length = sizeof peer;
        CHECK(call(nr_getpeername, {unsigned_of(fd), address(&peer), address(&length)}) == 0);
        CHECK(length == 12 && peer.family == af_netlink && peer.port == 0);
        const auto second = netlink_socket();
        CHECK(send_request(second, NetlinkRequest{}) == 20);
        CHECK(static_cast<std::int32_t>(port_of(second)) <= -4097);  // then a random negative one
        for (const auto each : {fd, second}) call(nr_close, {unsigned_of(each)});
        // The process's ID is free again once its socket is gone.
        const auto third = netlink_socket();
        CHECK(send_request(third, NetlinkRequest{}) == 20 && port_of(third) == static_cast<std::uint32_t>(::getpid()));
        call(nr_close, {unsigned_of(third)});
    }));
}

TEST(an_address_dump_answers_los_two_addresses_through_recv) {
    const auto fd = netlink_socket();
    NetlinkRequest request;
    request.sequence = 42;
    const LinuxNetlinkName kernel;
    CHECK(call(nr_sendto, {unsigned_of(fd), address(&request), sizeof request, 0, address(&kernel), sizeof kernel}) ==
          20);
    bool inet = false, inet6 = false;
    for (const auto &message : dump_messages(fd, 42)) {
        const auto parsed = parse_new_address(message);
        if (parsed.index != 1) continue;
        if (parsed.family == af_inet) {
            CHECK(!inet && parsed.prefix == 8 && parsed.scope == 254);
            CHECK(parsed.attributes.at(2) == std::string("\x7f\0\0\x01", 4));  // IFA_LOCAL
            CHECK(parsed.attributes.at(3) == std::string("lo\0", 3));  // IFA_LABEL
            inet = true;
        } else if (parsed.family == af_inet6) {
            CHECK(!inet6 && parsed.prefix == 128 && parsed.scope == 254);
            CHECK(parsed.attributes.at(1) == std::string(15, '\0') + '\x01');
            inet6 = true;
        }
    }
    CHECK(inet && inet6);
    std::string rest(64, '\0');
    CHECK(call(nr_recvfrom, {unsigned_of(fd), address(rest.data()), rest.size(), msg_dontwait, 0, 0}) == -eagain);
    call(nr_close, {unsigned_of(fd)});
}

TEST(a_netlink_datagram_is_read_whole_or_cut_as_linux_cuts_it) {
    const auto fd = netlink_socket(sock_raw | sock_nonblock);  // a read that finds nothing fails at once
    const NetlinkRequest request;
    CHECK(write_text(fd, std::string(reinterpret_cast<const char *>(&request), 20)) == 20);  // write is send
    char small[16];
    const auto whole =
        call(nr_recvfrom, {unsigned_of(fd), address(small), sizeof small, msg_peek | msg_trunc | msg_dontwait, 0, 0});
    CHECK(whole > 16);
    iovec vector{small, sizeof small};
    struct {
        std::uint64_t name = 0;
        std::uint32_t name_length = 0, pad = 0;
        std::uint64_t vectors, vector_count = 1, control = 0, control_length = 0;
        std::int32_t flags = 0;
        std::uint32_t pad2 = 0;
    } header;
    header.vectors = address(&vector);
    CHECK(call(nr_recvmsg, {unsigned_of(fd), address(&header), msg_dontwait}) == 16);
    CHECK((header.flags & 0x20) != 0);  // MSG_TRUNC
    std::string next(16384, '\0');
    const auto read = call(nr_read, {unsigned_of(fd), address(next.data()), next.size()});  // read is recv
    CHECK(read > 0 && read != whole);
    call(nr_close, {unsigned_of(fd)});
}

TEST(selinux_refuses_an_app_the_link_dump_on_its_socket) {
    const auto fd = netlink_socket();
    NetlinkRequest request;
    request.type = 18;  // RTM_GETLINK
    CHECK(send_request(fd, request) == -eacces);
    char buffer[64];
    CHECK(call(nr_recvfrom, {unsigned_of(fd), address(buffer), sizeof buffer, msg_dontwait, 0, 0}) == -eagain);
    call(nr_close, {unsigned_of(fd)});
}

TEST(netlink_connect_and_sendto_take_the_kernel_alone) {
    const auto fd = netlink_socket();
    LinuxNetlinkName name;
    CHECK(call(nr_connect, {unsigned_of(fd), address(&name), sizeof name}) == 0);
    CHECK(port_of(fd) != 0);  // a connect binds, as a send does
    name.port = 1234;
    CHECK(call(nr_connect, {unsigned_of(fd), address(&name), sizeof name}) == -eperm);  // no NL_CFG_F_NONROOT_SEND
    name.port = 0;
    name.groups = 1;
    CHECK(call(nr_connect, {unsigned_of(fd), address(&name), sizeof name}) == -eperm);
    CHECK(call(nr_connect, {unsigned_of(fd), address(&name), 4}) == -einval);
    const std::uint16_t unspecified = 0;
    CHECK(call(nr_connect, {unsigned_of(fd), address(&unspecified), sizeof unspecified}) == 0);
    const std::uint16_t inet_family = af_inet;
    CHECK(call(nr_connect, {unsigned_of(fd), address(&inet_family), sizeof inet_family}) == -einval);
    const NetlinkRequest request;
    name.groups = 0;
    name.port = 5;
    CHECK(call(nr_sendto, {unsigned_of(fd), address(&request), sizeof request, 0, address(&name), sizeof name}) ==
          -eperm);
    name.port = 0;
    CHECK(call(nr_sendto, {unsigned_of(fd), address(&request), sizeof request, 0, address(&name), 8}) == -einval);
    name.family = af_inet;
    CHECK(call(nr_sendto, {unsigned_of(fd), address(&request), sizeof request, 0, address(&name), sizeof name}) ==
          -einval);
    call(nr_close, {unsigned_of(fd)});
}

TEST(netlink_options_are_linuxs) {
    const auto fd = netlink_socket();
    std::int32_t value = 0;
    std::uint32_t length = sizeof value;
    const auto get = [&](std::uint64_t level, std::uint64_t name) {
        value = -1;
        length = sizeof value;
        return call(nr_getsockopt, {unsigned_of(fd), level, name, address(&value), address(&length)});
    };
    const auto set = [&](std::uint64_t level, std::uint64_t name, std::int32_t to) {
        return call(nr_setsockopt, {unsigned_of(fd), level, name, address(&to), sizeof to});
    };
    CHECK(get(sol_socket, so_type) == 0 && value == sock_raw);
    CHECK(get(sol_socket, so_protocol) == 0 && value == 0);  // NETLINK_ROUTE
    CHECK(get(sol_socket, so_domain) == 0 && value == af_netlink);
    CHECK(set(sol_netlink, netlink_add_membership, 5) == 0);  // RTNLGRP_IPV4_IFADDR
    CHECK(set(sol_netlink, netlink_add_membership, 0) == -einval);
    CHECK(set(sol_netlink, netlink_add_membership, 37) == -einval);  // past RTNLGRP_MAX
    CHECK(set(sol_netlink, netlink_add_membership, 30) == -eperm);  // RTNLGRP_IPV4_MROUTE_R needs CAP_NET_ADMIN
    std::uint32_t groups[2] = {};
    std::uint32_t groups_length = sizeof groups;
    CHECK(call(nr_getsockopt, {unsigned_of(fd), sol_netlink, netlink_list_memberships, address(groups),
                               address(&groups_length)}) == 0);
    CHECK(groups_length == 8 && groups[0] == 1u << 4 && groups[1] == 0);  // 36 groups in two words
    CHECK(set(sol_netlink, netlink_drop_membership, 5) == 0);
    CHECK(call(nr_getsockopt, {unsigned_of(fd), sol_netlink, netlink_list_memberships, address(groups),
                               address(&groups_length)}) == 0 && groups[0] == 0);
    CHECK(set(sol_netlink, netlink_ext_ack, 1) == 0 && get(sol_netlink, netlink_ext_ack) == 0 && value == 1);
    CHECK(set(sol_netlink, netlink_listen_all_nsid, 1) == -eperm);
    CHECK(set(sol_netlink, 99, 1) == -enoprotoopt);
    CHECK(set(0 /* IPPROTO_IP */, 1, 1) == -enoprotoopt);
    CHECK(get(0, 1) == -enoprotoopt);
    call(nr_close, {unsigned_of(fd)});
}

TEST(netlink_sockets_refuse_ioctls_listen_accept_and_shutdown) {
    const auto fd = netlink_socket();
    auto lo = ifreq_of("lo");
    CHECK(stderr_of([&] {
              CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifindex, address(&lo)}) == -eacces);  // no ioctl for apps
              std::int32_t available = 0;
              CHECK(call(nr_ioctl, {unsigned_of(fd), fionread, address(&available)}) == -enotty);
              std::int32_t on = 1;
              CHECK(call(nr_ioctl, {unsigned_of(fd), fionbio, address(&on)}) == 0);
          }).empty());
    CHECK(call(nr_listen, {unsigned_of(fd), 1}) == -eopnotsupp);
    CHECK(call(nr_accept4, {unsigned_of(fd), 0, 0, 0}) == -eopnotsupp);
    CHECK(call(nr_shutdown, {unsigned_of(fd), 2}) == -eopnotsupp);
    call(nr_close, {unsigned_of(fd)});
}

TEST(ifreq_ioctls_answer_for_lo_on_an_inet_socket) {
    const auto fd = call(nr_socket, {af_inet, sock_dgram | sock_cloexec, 0});
    CHECK(stderr_of([&] {
              auto request = ifreq_of("lo");
              CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifindex, address(&request)}) == 0 && request.value == 1);
              request = ifreq_of("");
              request.value = 1;
              CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifname, address(&request)}) == 0 &&
                    std::string(request.name) == "lo");
              request = ifreq_of("lo");
              CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifflags, address(&request)}) == 0 && request.flags == 0x49);
              request = ifreq_of("lo");
              CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifmtu, address(&request)}) == 0 && request.value == 65536);
              const std::pair<std::uint64_t, std::uint32_t> addresses[] = {
                  {siocgifaddr, 0x0100007f}, {siocgifnetmask, 0x000000ff}, {siocgifbrdaddr, 0},
                  {siocgifdstaddr, 0x0100007f}};
              for (const auto &[number, expected] : addresses) {
                  request = ifreq_of("lo");
                  CHECK(call(nr_ioctl, {unsigned_of(fd), number, address(&request)}) == 0);
                  CHECK(request.in.family == af_inet && request.in.address == expected);
              }
              for (const char *none : {"minato0", "lo0", "en0"}) {  // the host's names are none of the guest's
                  for (const auto number : {siocgifindex, siocgifflags, siocgifmtu, siocgifaddr}) {
                      request = ifreq_of(none);
                      CHECK(call(nr_ioctl, {unsigned_of(fd), number, address(&request)}) == -enodev);
                  }
              }
              // An alias's label: dev_ioctl looks up what comes before the colon, devinet_ioctl the whole label.
              request = ifreq_of("lo:9");
              CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifindex, address(&request)}) == 0 && request.value == 1);
              request = ifreq_of("lo:9");
              CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifaddr, address(&request)}) == -99);  // EADDRNOTAVAIL
              request = ifreq_of("");
              request.value = 999;
              CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifname, address(&request)}) == -enodev);
              request = ifreq_of("lo");
              CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifhwaddr, address(&request)}) == -eacces);  // SELinux
          }).empty());
    call(nr_close, {unsigned_of(fd)});
}

TEST(siocgifconf_lists_the_ipv4_addresses_lo_first) {
    const auto fd = call(nr_socket, {af_inet6, sock_dgram | sock_cloexec, 0});
    struct {
        std::int32_t length, pad;
        std::uint64_t buffer;
    } conf{0, 0, 0};
    CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifconf, address(&conf)}) == 0);
    const std::int32_t needed = conf.length;  // the size it needs: one ifreq per address
    std::vector<LinuxIfreq> all(64);
    conf.length = static_cast<std::int32_t>(all.size() * sizeof(LinuxIfreq));
    conf.buffer = address(all.data());
    CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifconf, address(&conf)}) == 0);
    CHECK(needed >= 40 && conf.length == needed);
    LinuxIfreq first[2];
    conf.length = 40;
    conf.buffer = address(first);
    CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifconf, address(&conf)}) == 0);
    CHECK(conf.length == 40 && std::string(first[0].name) == "lo" && first[0].in.family == af_inet &&
          first[0].in.address == 0x0100007f);
    auto request = ifreq_of("lo");
    CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifindex, address(&request)}) == 0 && request.value == 1);
    request = ifreq_of("lo");
    CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifaddr, address(&request)}) == -enotty);  // AF_INET's alone
    call(nr_close, {unsigned_of(fd)});
}

TEST(ifreq_ioctls_on_an_af_unix_socket_are_refused) {
    const auto fd = call(nr_socket, {af_unix, sock_dgram | sock_cloexec, 0});
    auto request = ifreq_of("lo");
    CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifindex, address(&request)}) == -eacces);
    struct {
        std::int32_t length, pad;
        std::uint64_t buffer;
    } conf{0, 0, 0};
    CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifconf, address(&conf)}) == -eacces);
    call(nr_close, {unsigned_of(fd)});
}

// The c1 cases.

constexpr std::int64_t emsgsize = 90;

/// Two pages of the guest's, the second unmapped: an address `before` bytes ahead of the hole.
std::uint64_t ahead_of_a_hole(std::uint64_t before) {
    const auto start = map_anonymous_pages(2);
    CHECK(call(nr_munmap, {start + page, page}) == 0);
    return start + page - before;
}

TEST(a_netlink_send_checks_its_length_before_reading_and_faults_for_what_it_cannot_read) {
    // In a child, so that a read into the hole ends there.
    CHECK(in_child([] {
        const auto fd = netlink_socket();
        const auto edge = ahead_of_a_hole(64);
        const NetlinkRequest request;
        std::memcpy(reinterpret_cast<void *>(edge), &request, sizeof request);
        // Longer than the send buffer: EMSGSIZE before a byte is read, the hole included; SIZE_MAX is cut to
        // MAX_RW_COUNT.
        CHECK(call(nr_sendto, {unsigned_of(fd), edge, 1 << 20, 0, 0, 0}) == -emsgsize);
        CHECK(call(nr_sendto, {unsigned_of(fd), edge, ~std::uint64_t{0}, 0, 0, 0}) == -emsgsize);
        CHECK(call(nr_write, {unsigned_of(fd), edge, ~std::uint64_t{0}}) == -emsgsize);
        // Within it, but into the hole: EFAULT, and nothing answered.
        CHECK(call(nr_sendto, {unsigned_of(fd), edge, 100, 0, 0, 0}) == -efault);
        char nothing[64];
        CHECK(call(nr_recvfrom, {unsigned_of(fd), address(nothing), sizeof nothing, msg_dontwait, 0, 0}) == -eagain);
        // A name in the hole: EFAULT.
        CHECK(call(nr_sendto, {unsigned_of(fd), edge, 20, 0, edge + 60, 12}) == -efault);
        // The request whole before the hole is answered.
        CHECK(call(nr_sendto, {unsigned_of(fd), edge, 20, 0, 0, 0}) == 20);
        call(nr_close, {unsigned_of(fd)});
    }));
}

TEST(a_netlink_receive_buffer_is_linuxs_number_and_the_dump_comes_whole) {
    const auto fd = netlink_socket();
    const std::int32_t small = 256;
    CHECK(call(nr_setsockopt, {unsigned_of(fd), sol_socket, 8 /* SO_RCVBUF */, address(&small), sizeof small}) == 0);
    std::int32_t kept = 0;
    std::uint32_t length = sizeof kept;
    CHECK(call(nr_getsockopt, {unsigned_of(fd), sol_socket, 8, address(&kept), address(&length)}) == 0 && kept == 2304);
    NetlinkRequest request;
    request.sequence = 9;
    CHECK(send_request(fd, request) == 20);
    bool lo = false;
    for (const auto &message : dump_messages(fd, 9)) lo = lo || parse_new_address(message).index == 1;
    CHECK(lo);
    call(nr_close, {unsigned_of(fd)});
}

/// Requests that fill `fd`'s queue unread, then what its receives give until EAGAIN: the number of ENOBUFS answers
/// and the dumps' ends that came.
std::pair<int, int> flood(std::int64_t fd) {
    NetlinkRequest request;
    for (int each = 0; each < 5000; ++each) {
        request.sequence = static_cast<std::uint32_t>(each);
        if (send_request(fd, request) != 20) break;
    }
    int nobufs = 0, ends = 0;
    std::string buffer(16384, '\0');
    while (true) {
        const auto got =
            call(nr_recvfrom, {unsigned_of(fd), address(buffer.data()), buffer.size(), msg_dontwait, 0, 0});
        if (got == -105) {  // ENOBUFS
            if (++nobufs > 3) break;  // never more than once in a row
            continue;
        }
        if (got <= 0) break;
        for (std::size_t at = 0; at + 16 <= static_cast<std::size_t>(got);) {
            std::uint32_t message_length;
            std::uint16_t type;
            std::memcpy(&message_length, buffer.data() + at, 4);
            std::memcpy(&type, buffer.data() + at + 4, 2);
            if (type == 3) ++ends;
            if (message_length < 16) break;
            at += (message_length + 3) & ~3u;
        }
    }
    return {nobufs, ends};
}

TEST(answers_that_no_longer_fit_give_enobufs_once_as_an_overrun_does) {
    const auto fd = netlink_socket();
    const auto [nobufs, ends] = flood(fd);
    CHECK(nobufs == 1 && ends > 0 && ends < 5000);  // the queue filled: the rest went, and the next receive said so
    call(nr_close, {unsigned_of(fd)});
    // NETLINK_NO_ENOBUFS: the answers still go, quietly.
    const auto quiet = netlink_socket();
    const std::int32_t on = 1;
    CHECK(call(nr_setsockopt, {unsigned_of(quiet), sol_netlink, 5 /* NETLINK_NO_ENOBUFS */, address(&on), sizeof on}) ==
          0);
    const auto [quiet_nobufs, quiet_ends] = flood(quiet);
    CHECK(quiet_nobufs == 0 && quiet_ends > 0 && quiet_ends < 5000);
    call(nr_close, {unsigned_of(quiet)});
}

TEST(memberships_with_no_buffer_fault_as_linux_does) {
    const auto fd = netlink_socket();
    std::uint32_t length = 8;
    CHECK(call(nr_getsockopt, {unsigned_of(fd), sol_netlink, netlink_list_memberships, 0, address(&length)}) ==
          -efault);
    length = 0;
    CHECK(call(nr_getsockopt, {unsigned_of(fd), sol_netlink, netlink_list_memberships, 0, address(&length)}) == 0);
    call(nr_close, {unsigned_of(fd)});
}

TEST(ifreq_ioctls_fault_for_memory_the_guest_does_not_have) {
    CHECK(in_child([] {  // a read or write into the hole ends there
        const auto fd = call(nr_socket, {af_inet, sock_dgram | sock_cloexec, 0});
        for (const auto number : {siocgifindex, siocgifname, siocgifflags, siocgifmtu, siocgifaddr, siocgifconf}) {
            CHECK(call(nr_ioctl, {unsigned_of(fd), number, 0}) == -efault);
        }
        // An ifreq that runs into the hole.
        const auto edge = ahead_of_a_hole(20);
        std::memcpy(reinterpret_cast<void *>(edge), "lo", 3);
        CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifindex, edge}) == -efault);
        // An ifreq the guest can read but not write: the answer cannot go back.
        const auto read_only = map_anonymous_pages(1);
        std::memcpy(reinterpret_cast<void *>(read_only), "lo", 3);
        CHECK(call(nr_mprotect, {read_only, page, prot_read}) == 0);
        CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifindex, read_only}) == -efault);
        // SIOCGIFCONF's entries into the hole, and a negative length.
        struct {
            std::int32_t length, pad;
            std::uint64_t buffer;
        } conf{40, 0, ahead_of_a_hole(20)};
        CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifconf, address(&conf)}) == -efault);
        LinuxIfreq one[1];
        conf = {-5, 0, address(one)};
        CHECK(call(nr_ioctl, {unsigned_of(fd), siocgifconf, address(&conf)}) == 0 && conf.length == 0);
        call(nr_close, {unsigned_of(fd)});
    }));
}

// ---- apkrt_watch_writes (ADR-0057, write-back): the host hears when the guest has finished writing a file ----------

struct WriteCloses {
    std::mutex lock;
    std::vector<std::string> paths;
    int count() {
        const std::lock_guard<std::mutex> hold(lock);
        return static_cast<int>(paths.size());
    }
};

void on_write_close(void *context, const char *path) {
    auto *closes = static_cast<WriteCloses *>(context);
    const std::lock_guard<std::mutex> hold(closes->lock);
    closes->paths.push_back(path);
}

TEST(a_watched_file_reports_the_close_of_its_last_writing_descriptor_once) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    WriteCloses closes;
    const int id = apkrt_watch_writes("/data/local/tmp/f", on_write_close, &closes);
    CHECK(id > 0);
    const auto first = open_guest(at_fdcwd, "/data/local/tmp/f", 01);                 // O_WRONLY
    const auto second = open_guest(at_fdcwd, "/data/local/tmp/f", 02);                // O_RDWR
    const auto copy = call(nr_dup, {unsigned_of(first)});
    const auto reader = open_guest(at_fdcwd, "/data/local/tmp/f", 0);
    CHECK(first >= 0 && second >= 0 && copy >= 0 && reader >= 0);
    call(nr_close, {unsigned_of(reader)});
    call(nr_close, {unsigned_of(first)});                                              // the copy keeps the description
    call(nr_close, {unsigned_of(copy)});                                               // the O_RDWR one still writes
    CHECK(closes.count() == 0);
    call(nr_close, {unsigned_of(second)});
    CHECK(closes.count() == 1 && closes.paths[0] == "/data/local/tmp/f");
    const auto again = open_guest(at_fdcwd, "/data/local/tmp/f", 01 | 01000);        // O_WRONLY | O_TRUNC
    call(nr_close, {unsigned_of(again)});
    CHECK(closes.count() == 2);                                                        // every finish is reported
    const auto only_read = open_guest(at_fdcwd, "/data/local/tmp/f", 0);
    call(nr_close, {unsigned_of(only_read)});
    CHECK(closes.count() == 2);
    CHECK(apkrt_unwatch_writes(id) == 0);
    const auto after = open_guest(at_fdcwd, "/data/local/tmp/f", 01);
    call(nr_close, {unsigned_of(after)});
    CHECK(closes.count() == 2);                                                        // unwatched: nothing more
    CHECK(apkrt_unwatch_writes(id) == -EINVAL);
}

TEST(a_watch_counts_its_open_writers_for_the_host) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    WriteCloses closes;
    const int id = apkrt_watch_writes("/data/local/tmp/f", on_write_close, &closes);
    CHECK(id > 0 && apkrt_watch_writers(id) == 0);
    const auto first = open_guest(at_fdcwd, "/data/local/tmp/f", 01);
    CHECK(apkrt_watch_writers(id) == 1);
    const auto second = open_guest(at_fdcwd, "/data/local/tmp/f", 02);
    const auto copy = call(nr_dup, {unsigned_of(first)});
    const auto reader = open_guest(at_fdcwd, "/data/local/tmp/f", 0);
    CHECK(apkrt_watch_writers(id) == 2);                                   // a duplicate and a reader are no writers
    call(nr_close, {unsigned_of(reader)});
    call(nr_close, {unsigned_of(first)});
    CHECK(apkrt_watch_writers(id) == 2);                                   // the copy keeps the description open
    call(nr_close, {unsigned_of(copy)});
    CHECK(apkrt_watch_writers(id) == 1);
    call(nr_close, {unsigned_of(second)});
    CHECK(apkrt_watch_writers(id) == 0 && closes.count() == 1);
    CHECK(apkrt_watch_writers(0) == -1 && apkrt_watch_writers(-3) == -1 && apkrt_watch_writers(id + 1000) == -1);
    CHECK(apkrt_unwatch_writes(id) == 0 && apkrt_watch_writers(id) == -1);
}

int g_writers_in_callback = -2;
int g_writers_watch = 0;

void count_in_callback(void *, const char *) { g_writers_in_callback = apkrt_watch_writers(g_writers_watch); }

TEST(the_count_is_zero_inside_the_close_callback_and_asking_there_does_not_block) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    g_writers_watch = apkrt_watch_writes("/data/local/tmp/f", count_in_callback, nullptr);
    CHECK(g_writers_watch > 0);
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/f", 01);
    call(nr_close, {unsigned_of(fd)});
    CHECK(g_writers_in_callback == 0);
    apkrt_unwatch_writes(g_writers_watch);
}

TEST(asking_for_the_count_while_the_watch_ends_gives_a_count_or_minus_one) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    WriteCloses closes;
    const int id = apkrt_watch_writes("/data/local/tmp/f", on_write_close, &closes);
    CHECK(id > 0);
    const auto held = open_guest(at_fdcwd, "/data/local/tmp/f", 01);
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::thread asker([&] {
        while (!stop) {
            const int n = apkrt_watch_writers(id);
            if (n != 1 && n != -1) ++bad;
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(apkrt_unwatch_writes(id) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop = true;
    asker.join();
    CHECK(bad == 0 && apkrt_watch_writers(id) == -1);
    call(nr_close, {unsigned_of(held)});
}

TEST(a_watch_follows_the_file_not_its_name) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    WriteCloses closes;
    CHECK(apkrt_watch_writes("/data/local/tmp/f", on_write_close, &closes) > 0);
    CHECK(::rename((scratch.host + "/f").c_str(), (scratch.host + "/moved").c_str()) == 0);
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));         // another file under the old name
    const auto other = open_guest(at_fdcwd, "/data/local/tmp/f", 01);
    call(nr_close, {unsigned_of(other)});
    CHECK(closes.count() == 0);
    const auto moved = open_guest(at_fdcwd, "/data/local/tmp/moved", 01);
    call(nr_close, {unsigned_of(moved)});
    CHECK(closes.count() == 1 && closes.paths[0] == "/data/local/tmp/f");             // the name it was watched by
    // A write-close of the file after the guest unlinked it (its descriptor stayed open) is still its own.
    const auto held = open_guest(at_fdcwd, "/data/local/tmp/moved", 01);
    ::unlink((scratch.host + "/moved").c_str());
    call(nr_close, {unsigned_of(held)});
    CHECK(closes.count() == 2);
}

TEST(a_watch_is_refused_for_what_is_not_a_regular_file_below_a_mount) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    ::mkdir((scratch.host + "/dir").c_str(), 0700);
    ::symlink((scratch.host + "/f").c_str(), (scratch.host + "/link").c_str());
    WriteCloses closes;
    CHECK(apkrt_watch_writes("/data/local/tmp/missing", on_write_close, &closes) == -ENOENT);
    CHECK(apkrt_watch_writes("/data/local/tmp/link", on_write_close, &closes) == -ELOOP);
    CHECK(apkrt_watch_writes("/data/local/tmp/dir", on_write_close, &closes) == -EINVAL);
    CHECK(apkrt_watch_writes("data/local/tmp/f", on_write_close, &closes) == -EINVAL);
    CHECK(apkrt_watch_writes(nullptr, on_write_close, &closes) == -EINVAL);
    CHECK(apkrt_watch_writes("/data/local/tmp/f", nullptr, &closes) == -EINVAL);
    CHECK(apkrt_watch_writes("/nowhere/f", on_write_close, &closes) == -ENOENT);
    CHECK(apkrt_unwatch_writes(0) == -EINVAL && apkrt_unwatch_writes(-3) == -EINVAL);
}

TEST(at_most_a_thousand_and_twenty_four_files_are_watched) {
    Scratch scratch;
    WriteCloses closes;
    std::vector<int> ids;
    for (int i = 0; i < 1024; ++i) {
        const std::string name = scratch.host + "/w" + std::to_string(i);
        ::close(::open(name.c_str(), O_CREAT | O_WRONLY, 0600));
        const int id = apkrt_watch_writes(("/data/local/tmp/w" + std::to_string(i)).c_str(), on_write_close, &closes);
        CHECK(id > 0);
        ids.push_back(id);
    }
    ::close(::open((scratch.host + "/extra").c_str(), O_CREAT | O_WRONLY, 0600));
    CHECK(apkrt_watch_writes("/data/local/tmp/extra", on_write_close, &closes) == -EMFILE);
    CHECK(apkrt_unwatch_writes(ids[5]) == 0);
    CHECK(apkrt_watch_writes("/data/local/tmp/extra", on_write_close, &closes) > 0);   // a place is free again
    for (const int id : ids) apkrt_unwatch_writes(id);
}

int g_watch_id = 0;
void unwatching(void *context, const char *path) {
    on_write_close(context, path);
    CHECK(apkrt_unwatch_writes(g_watch_id) == 0);                    // the host may call back from inside the callback
}

TEST(the_callback_runs_without_a_runtime_lock_and_may_unwatch) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    WriteCloses closes;
    g_watch_id = apkrt_watch_writes("/data/local/tmp/f", unwatching, &closes);
    CHECK(g_watch_id > 0);
    for (int i = 0; i < 2; ++i) call(nr_close, {unsigned_of(open_guest(at_fdcwd, "/data/local/tmp/f", 01))});
    CHECK(closes.count() == 1);                                      // the second finish came after the unwatch
}

std::atomic<bool> g_callback_started{false}, g_callback_may_end{false}, g_callback_ended{false};
void slow_callback(void *, const char *) {
    g_callback_started = true;
    while (!g_callback_may_end) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    g_callback_ended = true;
}

TEST(unwatch_from_another_thread_waits_for_a_running_callback) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    g_callback_started = g_callback_may_end = g_callback_ended = false;
    const int id = apkrt_watch_writes("/data/local/tmp/f", slow_callback, nullptr);
    CHECK(id > 0);
    const auto fd = open_guest(at_fdcwd, "/data/local/tmp/f", 01);
    std::thread guest([fd] { call(nr_close, {unsigned_of(fd)}); });                    // runs the callback
    while (!g_callback_started) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::atomic<bool> unwatched{false};
    std::thread host([id, &unwatched] {
        CHECK(apkrt_unwatch_writes(id) == 0);
        CHECK(g_callback_ended);                                                       // it came back after the callback
        unwatched = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(!unwatched);                                                                 // still waiting for the callback
    g_callback_may_end = true;
    guest.join();
    host.join();
    CHECK(unwatched && apkrt_unwatch_writes(id) == -EINVAL);
}

TEST(a_file_that_is_written_while_a_second_open_is_still_running_reports_only_the_last_close) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    WriteCloses closes;
    const int id = apkrt_watch_writes("/data/local/tmp/f", on_write_close, &closes);
    CHECK(id > 0);
    const auto held = open_guest(at_fdcwd, "/data/local/tmp/f", 01);
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; ++t) {
        threads.emplace_back([&stop] {
            while (!stop) call(nr_close, {unsigned_of(open_guest(at_fdcwd, "/data/local/tmp/f", 01))});
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    stop = true;
    for (auto &thread : threads) thread.join();
    CHECK(closes.count() == 0);                                                        // one writer stayed open all along
    call(nr_close, {unsigned_of(held)});
    CHECK(closes.count() == 1);
    apkrt_unwatch_writes(id);
}

TEST(finishes_on_many_threads_are_all_reported) {
    Scratch scratch;
    ::close(::open((scratch.host + "/f").c_str(), O_CREAT | O_WRONLY, 0600));
    WriteCloses closes;
    const int id = apkrt_watch_writes("/data/local/tmp/f", on_write_close, &closes);
    CHECK(id > 0);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([] {
            for (int i = 0; i < 50; ++i) call(nr_close, {unsigned_of(open_guest(at_fdcwd, "/data/local/tmp/f", 01))});
        });
    }
    for (auto &thread : threads) thread.join();
    // Writers overlapped, so there are fewer reports than finishes, at least one, and none while one was still open.
    CHECK(closes.count() >= 1 && closes.count() <= 200);
    const auto last = open_guest(at_fdcwd, "/data/local/tmp/f", 01);
    const int before = closes.count();
    call(nr_close, {unsigned_of(last)});
    CHECK(closes.count() == before + 1);
    apkrt_unwatch_writes(id);
}

TEST(a_missing_path_under_proc_sys_or_dev_leaves_one_masked_line_in_a_real_session) {
    // In a real session (MINATO_LOADER_LOG), the first ENOENT for a path under /proc, /sys or /dev leaves one line,
    // whichever of open, access, stat and readlink met it: the process's own /proc directory as self, each number as
    // <n>. A path elsewhere, or outside a session, leaves none; the calls answer as before.
    const std::string own = std::format("/proc/{}/minato-missing-test", ::getpid());
    const std::string task = "/proc/self/task/4242/minato-missing-test";
    char link[64];
    std::uint8_t status[256];
    ::setenv("MINATO_LOADER_LOG", "1", 1);
    const std::string text = stderr_of([&] {
        CHECK(open_guest(at_fdcwd, "/sys/minato-missing-test/a", o_rdonly) == -enoent);
        CHECK(open_guest(at_fdcwd, "/sys/minato-missing-test/a", o_rdonly) == -enoent);
        CHECK(call(nr_readlinkat, {at_fdcwd, address("/sys/minato-missing-test/a"), address(link), sizeof link}) ==
              -enoent);
        CHECK(call(nr_faccessat, {at_fdcwd, address(own.c_str()), 0}) == -enoent);
        CHECK(call(nr_newfstatat, {at_fdcwd, address("/dev/minato-missing-test"), address(status), 0}) == -enoent);
        CHECK(call(nr_readlinkat, {at_fdcwd, address(task.c_str()), address(link), sizeof link}) == -enoent);
        CHECK(open_guest(at_fdcwd, "/system/minato-missing-test", o_rdonly) == -enoent);
        CHECK(open_guest(at_fdcwd, "/sysfs/minato-missing-test", o_rdonly) == -enoent);
    });
    ::unsetenv("MINATO_LOADER_LOG");
    CHECK(text == "I/apkrt   : missing /sys/minato-missing-test/a (open)\n"
                  "I/apkrt   : missing /proc/self/minato-missing-test (access)\n"
                  "I/apkrt   : missing /dev/minato-missing-test (stat)\n"
                  "I/apkrt   : missing /proc/self/task/<n>/minato-missing-test (readlink)\n");
    CHECK(stderr_of([] {
              CHECK(open_guest(at_fdcwd, "/sys/minato-missing-test/b", o_rdonly) == -enoent);
          }).empty());
}

TEST(proc_self_map_files_names_each_file_mapping_and_gives_its_path_by_readlink_but_not_by_following) {
    // Linux 6.6's /proc/<pid>/map_files (fs/proc/base.c), as an app on Android 15 sees its own (map-files-test): a
    // folder 0500 with two links, root's (an app is not dumpable: task_dump_owner), that reads as EISDIR, with a
    // link per mapping of a file, named "start-end" in hex without padding (dname_to_vma_addr refuses a leading
    // zero), 0400 for a read-only file and 0600 for one opened for writing, size 64; readlink gives the file's path,
    // while following a link (stat, open) needs CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE: EPERM. An anonymous mapping
    // has none, and an unmapped range is gone.
    const Scratch scratch;
    const auto file = open_guest(at_fdcwd, "./mapped", o_rdwr | o_creat | o_cloexec, 0600);
    CHECK(file >= 0);
    CHECK(write_text(file, std::string(2 * page, 'm')) == static_cast<long>(2 * page));
    const auto reading = open_guest(at_fdcwd, "./mapped", o_rdonly | o_cloexec);  // the link's mode: the file's open
    CHECK(reading >= 0);
    const auto mapped =
        static_cast<std::uint64_t>(call(nr_mmap, {0, 2 * page, prot_read, map_private, unsigned_of(reading), 0}));
    const auto shared = static_cast<std::uint64_t>(
        call(nr_mmap, {0, page, prot_read | prot_write, map_shared, unsigned_of(file), page}));
    const auto anonymous = static_cast<std::uint64_t>(
        call(nr_mmap, {0, page, prot_read, map_private | map_anonymous, ~std::uint64_t{0}, 0}));
    const std::string name = std::format("{:x}-{:x}", mapped, mapped + 2 * page);
    const std::string entry = "/proc/self/map_files/" + name;
    const std::string written = std::format("/proc/self/map_files/{:x}-{:x}", shared, shared + page);
    LinuxStat status{};
    const auto lstat = [&](const std::string &path) {
        return call(nr_newfstatat, {at_fdcwd, address(path.c_str()), address(&status), at_symlink_nofollow});
    };
    CHECK(lstat("/proc/self/map_files") == 0 && status.mode == (S_IFDIR | 0500) && status.nlink == 2);
    CHECK(status.uid == 0 && status.gid == 0);  // root's: an app is not dumpable (task_dump_owner)
    CHECK(call(nr_faccessat, {at_fdcwd, address("/proc/self/map_files"), 05}) == 0);
    const auto folder = open_guest(at_fdcwd, "/proc/self/map_files", o_rdonly | o_directory | o_cloexec);
    CHECK(folder >= 0);
    const auto list = [&] {
        std::map<std::string, unsigned> listed;
        alignas(8) static char buffer[64 * 1024];
        for (long size; (size = call(nr_getdents64, {unsigned_of(folder), address(buffer), sizeof buffer})) > 0;) {
            for (const auto &one : entries_of(buffer, size)) listed[one.name] = one.type;
        }
        return listed;
    };
    auto listed = list();
    CHECK(listed["."] == DT_DIR && listed[".."] == DT_DIR);
    CHECK(listed.contains(name) && listed[name] == DT_LNK);
    CHECK(listed.contains(written.substr(21)));
    CHECK(!listed.contains(std::format("{:x}-{:x}", anonymous, anonymous + page)));
    CHECK(call(nr_lseek, {unsigned_of(folder), 0, SEEK_SET}) == 0 && list() == listed);  // a rewind lists again
    CHECK(call(nr_fstat, {unsigned_of(folder), address(&status)}) == 0 && status.mode == (S_IFDIR | 0500));
    char byte = 0;  // a folder reads as none: generic_read_dir
    CHECK(call(nr_read, {unsigned_of(folder), address(&byte), 1}) == -eisdir);
    CHECK(call(nr_pread64, {unsigned_of(folder), address(&byte), 1, 0}) == -eisdir);
    CHECK(lstat(entry) == 0 && status.mode == (S_IFLNK | 0400) && status.size == 64 && status.nlink == 1);
    CHECK(status.uid == 0);
    CHECK(lstat(written) == 0 && status.mode == (S_IFLNK | 0600));
    char target[64] = {};
    CHECK(call(nr_readlinkat, {at_fdcwd, address(entry.c_str()), address(target), sizeof target}) == 22 &&
          std::string_view(target) == "/data/local/tmp/mapped");
    CHECK(call(nr_newfstatat, {at_fdcwd, address(entry.c_str()), address(&status), 0}) == -eperm);
    CHECK(open_guest(at_fdcwd, entry.c_str(), o_rdonly) == -eperm);
    CHECK(lstat("/proc/self/map_files/0" + name) == -enoent);  // a leading zero
    CHECK(lstat("/proc/self/map_files/1-2") == -enoent);
    CHECK(lstat(std::format("/proc/self/map_files/{:x}-{:x}", anonymous, anonymous + page)) == -enoent);
    CHECK(call(nr_munmap, {mapped, 2 * page}) == 0 && lstat(entry) == -enoent);
    CHECK(call(nr_munmap, {shared, page}) == 0 && call(nr_munmap, {anonymous, page}) == 0);
    call(nr_close, {unsigned_of(folder)});
    call(nr_close, {unsigned_of(reading)});
    call(nr_close, {unsigned_of(file)});
}

TEST(prctl_dumpable_starts_at_0_and_takes_only_0_or_1) {
    // kernel/sys.c: PR_GET_DUMPABLE (3) gives the mm's flag, PR_SET_DUMPABLE (4) takes SUID_DUMP_DISABLE (0) or
    // SUID_DUMP_USER (1) and answers EINVAL to anything else. An app's process starts at 0, as zygote's
    // SpecializeCommon leaves it for an app uid; a debuggable or shell-profileable app is at 1 when its code runs
    // [verified: proc-owner-test on the emulator, 2026-12-09].
    constexpr std::uint64_t pr_get_dumpable = 3, pr_set_dumpable = 4;
    CHECK(call(nr_prctl, {pr_get_dumpable, 0, 0, 0, 0}) == 0);
    CHECK(call(nr_prctl, {pr_set_dumpable, 1, 0, 0, 0}) == 0);
    CHECK(call(nr_prctl, {pr_get_dumpable, 0, 0, 0, 0}) == 1);
    CHECK(call(nr_prctl, {pr_set_dumpable, 2, 0, 0, 0}) == -einval);  // SUID_DUMP_ROOT is the sysctl's alone
    CHECK(call(nr_prctl, {pr_get_dumpable, 0, 0, 0, 0}) == 1);
    CHECK(call(nr_prctl, {pr_set_dumpable, 0, 0, 0, 0}) == 0);
    CHECK(call(nr_prctl, {pr_get_dumpable, 0, 0, 0, 0}) == 0);
}

TEST(the_process_s_proc_entries_are_root_s_until_it_is_dumpable_but_its_0555_folders_are_its_own) {
    // Linux 6.6's task_dump_owner (fs/proc/base.c), as proc-owner-test shows it on the emulator for a release app
    // (dumpable 0) and a debuggable or shell-profileable one (1), 2026-12-09: an entry of the process's folder is the
    // app's while the process is dumpable, root's else, but a folder of mode exactly 0555 (the process's, task,
    // task/<tid>) is the app's either way; /proc, its system files and the link /proc/self are root's always. Access
    // and open go by that owner's bits, with the process's exceptions: its threads' task/<tid>/comm reads and writes
    // for it whoever owns it (proc_tid_comm_permission, which pthread_setname_np of another thread uses), and
    // map_files lets it in (proc_fd_permission); /proc/<pid>/comm has no such op. The files that are the owner's alone
    // (environ, auxv, mem, ...) are root's and refused while the process is not dumpable; once it is, the runtime
    // serves environ and auxv and has none of the others.
    constexpr std::uint64_t pr_set_dumpable = 4, r = 4, w = 2, x = 1;
    const Scratch scratch;
    const MainStack stack;  // a start's stack, which environ and auxv read
    static apkrt::threads::GuestThread main_thread{}, other{};
    const auto pid = static_cast<std::int32_t>(::getpid());
    const bool add_main = !apkrt::threads::comm(pid);
    if (add_main) {
        main_thread.tid = pid;
        apkrt::threads::add(main_thread);
        CHECK(apkrt::threads::set_comm(pid, "proc-owner"));
    }
    other.tid = apkrt::threads::new_tid();
    apkrt::threads::add(other);
    CHECK(apkrt::threads::set_comm(other.tid, "worker"));
    const std::string task = std::format("/proc/self/task/{}", other.tid);
    LinuxStat status{};
    const auto owner = [&status](const std::string &path, bool follow = false) {  // "uid:gid mode"
        const auto result = call(nr_newfstatat, {at_fdcwd, address(path.c_str()), address(&status),
                                                 follow ? 0 : at_symlink_nofollow});
        if (result != 0) return "error " + std::to_string(-result);
        return std::format("{}:{} {:o}", status.uid, status.gid, status.mode & 07777);
    };
    const auto access = [](const std::string &path, std::uint64_t mode) {
        return call(nr_faccessat, {at_fdcwd, address(path.c_str()), mode});
    };
    const auto opened = [](const std::string &path, std::uint64_t flags) {  // 0 or -errno
        const auto fd = open_guest(at_fdcwd, path.c_str(), flags | o_cloexec);
        if (fd >= 0) call(nr_close, {unsigned_of(fd)});
        return fd >= 0 ? std::int64_t{0} : fd;
    };
    const std::vector<std::string> files = {"/proc/self/stat",   "/proc/self/maps", "/proc/self/smaps",
                                            "/proc/self/cmdline", "/proc/self/status", task + "/stat",
                                            task + "/status"};
    const std::vector<std::string> owners_alone = {"environ", "auxv", "personality", "syscall",
                                                   "stack",   "pagemap", "io",       "mountstats"};
    for (const std::uint64_t dumpable : {std::uint64_t{0}, std::uint64_t{1}}) {
        CHECK(call(nr_prctl, {pr_set_dumpable, dumpable, 0, 0, 0}) == 0);
        const std::string own = dumpable == 1 ? "10100:10100" : "0:0";
        CHECK(owner("/proc") == "0:0 555");
        CHECK(owner("/proc/cpuinfo") == "0:0 444" && owner("/proc/meminfo") == "0:0 444");
        CHECK(owner("/proc/self") == "0:0 777");
        CHECK(owner("/proc/self", true) == "10100:10100 555");
        CHECK(owner(std::format("/proc/{}", pid), true) == "10100:10100 555");
        CHECK(owner("/proc/self/task") == "10100:10100 555" && owner(task) == "10100:10100 555");
        CHECK(access("/proc/self/task", r | x) == 0 && access(task, r | x) == 0);
        for (const auto &file : files) {
            CHECK(owner(file) == own + " 444");
            CHECK(access(file, r) == 0 && access(file, w) == -eacces && opened(file, o_rdonly) == 0);
        }
        CHECK(owner("/proc/self/comm") == own + " 644" && owner(task + "/comm") == own + " 644");
        for (const char *link : {"/proc/self/exe", "/proc/self/cwd", "/proc/self/root"}) {
            CHECK(owner(link) == own + " 777");
        }
        CHECK(owner("/proc/self/map_files") == own + " 500" && access("/proc/self/map_files", r | x) == 0);
        // /proc/<pid>/comm by its owner's bits alone; task/<tid>/comm reads and writes for the process's threads.
        CHECK(access("/proc/self/comm", r) == 0 && opened("/proc/self/comm", o_rdonly) == 0);
        CHECK(access("/proc/self/comm", w) == (dumpable == 1 ? 0 : -eacces));
        CHECK(opened("/proc/self/comm", o_wronly) == (dumpable == 1 ? 0 : -eacces));
        CHECK(access(task + "/comm", r | w) == 0);
        const auto comm = open_guest(at_fdcwd, (task + "/comm").c_str(), o_wronly | o_cloexec);
        const std::string name = "renamed-" + std::to_string(dumpable);
        CHECK(comm >= 0 && write_text(comm, name) == static_cast<std::int64_t>(name.size()));
        call(nr_close, {unsigned_of(comm)});
        CHECK(apkrt::threads::comm(other.tid) == name);
        for (const auto &entry : owners_alone) {
            const std::string path = "/proc/self/" + entry;
            if (dumpable == 0) {
                CHECK(owner(path) == "0:0 400" && access(path, r) == -eacces && opened(path, o_rdonly) == -eacces);
            } else if (entry == "environ" || entry == "auxv") {
                CHECK(owner(path) == "10100:10100 400" && access(path, r) == 0 && opened(path, o_rdonly) == 0);
                CHECK(opened(path, o_wronly) == -eacces);
            } else {
                CHECK(owner(path) == "error 2" && opened(path, o_rdonly) == -enoent);
            }
        }
        CHECK(owner("/proc/self/mem") == (dumpable == 1 ? "error 2" : "0:0 600"));
        if (dumpable == 0) CHECK(opened("/proc/self/mem", o_rdwr) == -eacces);
    }
    CHECK(call(nr_prctl, {pr_set_dumpable, 0, 0, 0, 0}) == 0);
    apkrt::threads::forget(other);
    if (add_main) apkrt::threads::forget(main_thread);
}

TEST(proc_self_environ_and_auxv_read_the_start_s_once_the_process_is_dumpable) {
    // Linux 6.6 (fs/proc/base.c): environ reads the environment's strings as they are now, env_start to env_end
    // (environ_read); auxv the vector the program started with, its pairs up to and with AT_NULL's (auxv_read). An
    // app that is not dumpable gets EACCES for both (root's 0400 files).
    constexpr std::uint64_t pr_set_dumpable = 4;
    const MainStack stack;
    // As Linux's exec lays the start out: argc, argv, envp and the auxiliary vector at the start's stack pointer.
    const std::string strings_text = std::string("prog\0A=1\0B=2\0", 13);
    char *const strings = reinterpret_cast<char *>(stack.high) - 128;
    std::memcpy(strings, strings_text.data(), strings_text.size());
    auto *const words = reinterpret_cast<std::uint64_t *>(stack.start);
    words[0] = 1;  // argc
    words[1] = address(strings);
    words[2] = 0;
    words[3] = address(strings + 5);
    words[4] = address(strings + 9);
    words[5] = 0;
    const std::uint64_t vector[] = {6, page, 51, 4224, 0, 0};  // AT_PAGESZ, AT_MINSIGSTKSZ, AT_NULL
    std::memcpy(words + 6, vector, sizeof vector);
    words[12] = 0xdead;  // past AT_NULL: not the file's
    apkrt::proc::set_main_stack(stack.low, stack.high, stack.start);
    CHECK(read_guest_file("/proc/self/environ") == "error 13");
    CHECK(read_guest_file("/proc/self/auxv") == "error 13");
    CHECK(call(nr_prctl, {pr_set_dumpable, 1, 0, 0, 0}) == 0);
    CHECK(read_guest_file("/proc/self/environ") == std::string("A=1\0B=2\0", 8));
    CHECK(read_guest_file("/proc/self/auxv") == std::string(reinterpret_cast<const char *>(vector), sizeof vector));
    strings[5] = 'C';  // as the environment is now
    CHECK(read_guest_file("/proc/self/environ") == std::string("C=1\0B=2\0", 8));
    CHECK(call(nr_prctl, {pr_set_dumpable, 0, 0, 0, 0}) == 0);
}

TEST(a_link_of_proc_self_fd_shows_how_its_file_is_open) {
    // tid_fd_update_inode (fs/proc/fd.c): r-x for a file open for reading, -wx for writing, rwx for both, owned as
    // the process's entries are (task_dump_owner with mode 0: root's while it is not dumpable). A pipe's ends go by
    // their direction; eventfd, epoll and sockets are open for both [verified for a read-only file: proc-owner-test
    // on the emulator, 2026-12-09].
    const Scratch scratch;
    LinuxStat status{};
    const auto mode = [&status](std::int64_t fd) {
        const std::string link = std::format("/proc/self/fd/{}", fd);
        if (call(nr_newfstatat, {at_fdcwd, address(link.c_str()), address(&status), at_symlink_nofollow}) != 0) {
            return 0u;
        }
        return status.mode & 07777;
    };
    const auto reading = open_guest(at_fdcwd, "./file", o_rdonly | o_creat | o_cloexec, 0600);
    const auto writing = open_guest(at_fdcwd, "./file", o_wronly | o_cloexec);
    const auto both = open_guest(at_fdcwd, "./file", o_rdwr | o_cloexec);
    const auto proc = open_guest(at_fdcwd, "/proc/self/stat", o_rdonly | o_cloexec);
    int ends[2];
    guest_pipe(ends);
    const auto counter = call(nr_eventfd2, {0, 0});
    CHECK(mode(reading) == 0500 && mode(writing) == 0300 && mode(both) == 0700 && mode(proc) == 0500);
    CHECK(mode(ends[0]) == 0500 && mode(ends[1]) == 0300 && mode(counter) == 0700);
    CHECK(status.uid == 0);  // root's while the process is not dumpable
    for (const auto fd : {reading, writing, both, proc, std::int64_t{ends[0]}, std::int64_t{ends[1]}, counter}) {
        call(nr_close, {unsigned_of(fd)});
    }
}

TEST(the_folders_of_proc_open_and_list_what_the_runtime_serves_in_them) {
    // opendir of /proc, the process's folder, its task and a thread's task/<tid>, which an app opens as Android 15's
    // kernel lets it (proc-owner-test: "opened ok" with O_DIRECTORY for each). readdir lists "." and "..", then the
    // entries: /proc its files and then self and the process, task a folder per thread, a thread's folder its comm,
    // stat and status; a write mode is EISDIR, as for every folder.
    const Scratch scratch;
    static apkrt::threads::GuestThread main_thread{}, other{};
    const auto pid = static_cast<std::int32_t>(::getpid());
    const bool add_main = !apkrt::threads::comm(pid);
    if (add_main) {
        main_thread.tid = pid;
        apkrt::threads::add(main_thread);
    }
    other.tid = apkrt::threads::new_tid();
    apkrt::threads::add(other);
    const auto list = [](const std::string &path) {  // name -> type, or {"error": errno}
        std::map<std::string, unsigned> listed;
        const auto folder = open_guest(at_fdcwd, path.c_str(), o_rdonly | o_directory | o_cloexec);
        if (folder < 0) return std::map<std::string, unsigned>{{"error", static_cast<unsigned>(-folder)}};
        alignas(8) static char buffer[16 * 1024];
        for (long size; (size = call(nr_getdents64, {unsigned_of(folder), address(buffer), sizeof buffer})) > 0;) {
            for (const auto &one : entries_of(buffer, size)) listed[one.name] = one.type;
        }
        call(nr_close, {unsigned_of(folder)});
        return listed;
    };
    const auto self = std::to_string(pid);
    auto proc = list("/proc");
    CHECK(proc["."] == DT_DIR && proc[".."] == DT_DIR && proc["self"] == DT_LNK && proc[self] == DT_DIR);
    CHECK(proc["cpuinfo"] == DT_REG && proc["meminfo"] == DT_REG);
    for (const std::string &folder : {std::string("/proc/self"), "/proc/" + self}) {
        auto own = list(folder);
        CHECK(own["."] == DT_DIR && own["task"] == DT_DIR && own["map_files"] == DT_DIR);
        CHECK(own["stat"] == DT_REG && own["status"] == DT_REG && own["comm"] == DT_REG && own["exe"] == DT_LNK);
        CHECK(!own.contains("error") && own["fd"] == DT_DIR && own["fdinfo"] == DT_DIR);
    }
    auto task = list("/proc/self/task");
    CHECK(task[std::to_string(other.tid)] == DT_DIR && task[self] == DT_DIR && task.size() >= 4);
    auto thread = list(std::format("/proc/self/task/{}", other.tid));
    CHECK(thread.size() == 5 && thread["comm"] == DT_REG && thread["stat"] == DT_REG && thread["status"] == DT_REG);
    CHECK(list("/proc/self/task/999999") == (std::map<std::string, unsigned>{{"error", enoent}}));
    CHECK(open_guest(at_fdcwd, "/proc/self/task", o_wronly | o_cloexec) == -eisdir);
    const auto folder = open_guest(at_fdcwd, "/proc/self", o_rdonly | o_directory | o_cloexec);
    LinuxStat status{};
    CHECK(call(nr_fstat, {unsigned_of(folder), address(&status)}) == 0 && status.mode == (S_IFDIR | 0555));
    char byte = 0;
    CHECK(call(nr_read, {unsigned_of(folder), address(&byte), 1}) == -eisdir);
    call(nr_close, {unsigned_of(folder)});
    apkrt::threads::forget(other);
    if (add_main) apkrt::threads::forget(main_thread);
}

TEST(the_descriptor_folders_of_proc_list_the_open_numbers_at_their_first_read) {
    // /proc/self/fd and /proc/self/fdinfo, which fd-closing loops, crash reporters and Mono open with opendir: a link
    // (fd) or a file (fdinfo) per open number in order, as Linux's proc_readfd_common walks the table at readdir, so
    // the folder's own number is listed and one closed between the open and the read is not. fd is 0500 and root's
    // while the process is not dumpable, which proc_fd_permission lets in anyway, with its open count as its size;
    // fdinfo 0555 and the app's, each file of it 0444: the position, the status flags with O_CLOEXEC, the mount and
    // the inode (seq_show). F_GETFL shows O_LARGEFILE for a file openat opened, as a 64-bit kernel adds it.
    constexpr std::uint64_t f_getfd = 1, f_getfl = 3, o_largefile = 0400000, x_ok = 1, r_ok = 4;
    const Scratch scratch;
    int ends[2] = {-1, -1};
    CHECK(call(nr_pipe2, {address(ends), o_cloexec}) == 0);
    const auto held = open_guest(at_fdcwd, "held", o_creat | o_rdwr | o_append | o_cloexec, 0600);
    CHECK(held >= 0 && call(nr_write, {unsigned_of(held), address("01234"), 5}) == 5);
    CHECK(call(nr_fcntl, {unsigned_of(held), f_getfl}) == static_cast<std::int64_t>(o_rdwr | o_append | o_largefile));
    CHECK(call(nr_fcntl, {unsigned_of(ends[1]), f_getfl}) == static_cast<std::int64_t>(o_wronly));
    const auto open_numbers = [] {
        std::vector<std::string> numbers;
        for (int fd = 0; fd < 1024; ++fd) {
            if (call(nr_fcntl, {static_cast<std::uint64_t>(fd), f_getfd}) >= 0) numbers.push_back(std::to_string(fd));
        }
        return numbers;
    };
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/proc/self/fd"), address(&status), 0}) == 0);
    CHECK(status.mode == (S_IFDIR | 0500) && status.uid == 0 && status.nlink == 2);
    CHECK(status.size == static_cast<std::int64_t>(open_numbers().size()));
    CHECK(call(nr_faccessat, {at_fdcwd, address("/proc/self/fd"), r_ok | x_ok}) == 0);
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/proc/self/fdinfo"), address(&status), 0}) == 0);
    CHECK(status.mode == (S_IFDIR | 0555) && status.uid != 0 && status.nlink == 2);
    const auto info = std::format("/proc/self/fdinfo/{}", held);
    CHECK(call(nr_newfstatat, {at_fdcwd, address(info.c_str()), address(&status), 0}) == 0);
    CHECK(status.mode == (S_IFREG | 0444) && status.uid == 0 && status.size == 0);
    for (const std::string folder : {"/proc/self/fd", "/proc/self/fdinfo"}) {
        const unsigned type = folder.ends_with("fdinfo") ? DT_REG : DT_LNK;
        const auto listing = open_guest(at_fdcwd, folder.c_str(), o_rdonly | o_directory | o_cloexec);
        CHECK(listing >= 0);
        const auto gone = open_guest(at_fdcwd, "held", o_rdonly | o_cloexec);  // closed before the first read
        call(nr_close, {unsigned_of(gone)});
        alignas(8) static char buffer[16 * 1024];
        std::vector<std::string> names;
        bool typed = true;
        for (int pass = 0; pass < 2; ++pass) {  // the second after a rewind: the same entries
            CHECK(call(nr_lseek, {unsigned_of(listing), 0, 0 /* SEEK_SET */}) == 0);
            std::vector<std::string> seen;
            for (long size; (size = call(nr_getdents64, {unsigned_of(listing), address(buffer), sizeof buffer})) > 0;) {
                for (const auto &one : entries_of(buffer, size)) {
                    seen.push_back(one.name);
                    typed = typed && one.type == (seen.size() <= 2 ? DT_DIR : type);
                }
            }
            CHECK(pass == 0 || seen == names);
            names = seen;
        }
        CHECK(typed && names.size() >= 2 && names[0] == "." && names[1] == "..");
        if (names.size() >= 2) names.erase(names.begin(), names.begin() + 2);
        CHECK(names == open_numbers());  // in order, the listing's own number among them, the gone one not
        CHECK(std::ranges::find(names, std::to_string(listing)) != names.end());
        CHECK(std::ranges::find(names, std::to_string(gone)) == names.end());
        call(nr_close, {unsigned_of(listing)});
    }
    LinuxStat pipe_status{};
    CHECK(call(nr_fstat, {unsigned_of(ends[1]), address(&pipe_status)}) == 0);
    const auto pipe_info = read_guest_file(std::format("/proc/self/fdinfo/{}", ends[1]).c_str());
    CHECK(pipe_info.starts_with("pos:\t0\nflags:\t02000001\nmnt_id:\t"));
    CHECK(pipe_info.ends_with(std::format("\nino:\t{}\n", pipe_status.ino)) && lines_of(pipe_info).size() == 4);
    CHECK(read_guest_file(info.c_str()).starts_with("pos:\t5\nflags:\t02402002\nmnt_id:\t"));
    CHECK(open_guest(at_fdcwd, info.c_str(), o_wronly | o_cloexec) == -eacces);
    CHECK(open_guest(at_fdcwd, "/proc/self/fdinfo/999", o_rdonly | o_cloexec) == -enoent);
    CHECK(open_guest(at_fdcwd, std::format("/proc/self/fdinfo/0{}", held).c_str(), o_rdonly | o_cloexec) == -enoent);
    CHECK(open_guest(at_fdcwd, "/proc/self/fd", o_wronly | o_cloexec) == -eisdir);
    for (const auto fd : {held, std::int64_t{ends[0]}, std::int64_t{ends[1]}}) call(nr_close, {unsigned_of(fd)});
}

// --- What the runtime serves outside /proc (proc.h stat_entry): the property folder and tracefs -------------------

TEST(the_property_folder_is_inits_root_s_with_read_only_files) {
    // Android 15's /dev/__properties__ (properties.h): the folder 0711 and root's, which an app may search and stat
    // but not list; property_info, properties_serial and an area per context in it, 0444 and root's, on tmpfs.
    apkrt::vfs::reset();
    const std::int64_t page_bytes = ::getpagesize();
    LinuxStat folder{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/dev/__properties__"), address(&folder), 0}) == 0);
    CHECK(folder.mode == (0040000 | 0711) && folder.uid == 0 && folder.gid == 0 && folder.nlink == 2);
    CHECK(call(nr_faccessat, {at_fdcwd, address("/dev/__properties__"), 0}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, address("/dev/__properties__"), 1 /* X_OK */}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, address("/dev/__properties__"), 4 /* R_OK */}) == -eacces);
    CHECK(open_guest(at_fdcwd, "/dev/__properties__", o_rdonly | o_directory | o_cloexec) == -eacces);
    CHECK(open_guest(at_fdcwd, "/dev/__properties__", o_rdonly | o_cloexec) == -eacces);  // no longer one area
    CHECK(open_guest(at_fdcwd, "/dev/__properties__", o_wronly | o_cloexec) == -eisdir);
    const auto path_only = open_guest(at_fdcwd, "/dev/__properties__", 010000000 /* O_PATH */ | o_cloexec);
    CHECK(path_only >= 0);
    if (path_only >= 0) {
        LinuxStat same{};
        CHECK(call(nr_fstat, {unsigned_of(path_only), address(&same)}) == 0 && same.mode == folder.mode);
        call(nr_close, {unsigned_of(path_only)});
    }
    const auto names = apkrt::properties::files();
    CHECK(names.size() >= 3 && names[0] == "property_info" && names[1] == "properties_serial");
    for (const auto &name : names) {
        const std::string path = std::string(apkrt::properties::path) + "/" + name;
        const auto contents = apkrt::properties::file(name);
        CHECK(contents.has_value());
        if (!contents) continue;
        LinuxStat file{};
        CHECK(call(nr_newfstatat, {at_fdcwd, address(path.c_str()), address(&file), 0}) == 0);
        CHECK(file.mode == (0100000 | 0444) && file.uid == 0 && file.gid == 0 && file.nlink == 1);
        CHECK(file.size == static_cast<std::int64_t>(contents->size()));
        CHECK(file.blksize == page_bytes);
        CHECK(file.blocks == (file.size + page_bytes - 1) / page_bytes * (page_bytes / 512));  // shmem_getattr
        CHECK(call(nr_faccessat, {at_fdcwd, address(path.c_str()), 4}) == 0);
        CHECK(call(nr_faccessat, {at_fdcwd, address(path.c_str()), 2}) == -eacces);
        CHECK(open_guest(at_fdcwd, path.c_str(), o_rdwr | o_cloexec) == -eacces);
        const auto fd = open_guest(at_fdcwd, path.c_str(), o_rdonly | o_cloexec);
        CHECK(fd >= 0);
        if (fd < 0) continue;
        LinuxStat opened{};
        CHECK(call(nr_fstat, {unsigned_of(fd), address(&opened)}) == 0);
        CHECK(opened.mode == file.mode && opened.uid == 0 && opened.gid == 0 && opened.size == file.size);
        CHECK(read_text(fd, contents->size() + 1) == *contents);
        call(nr_close, {unsigned_of(fd)});
    }
    LinuxStat none{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/dev/__properties__/nonsense"), address(&none), 0}) == -enoent);
    CHECK(open_guest(at_fdcwd, "/dev/__properties__/nonsense", o_rdonly | o_cloexec) == -enoent);
    CHECK(open_guest(at_fdcwd, "/dev/__properties__/nonsense", o_wronly | o_creat | o_cloexec, 0644) == -eacces);
}

// logd's write socket: an app connects to it (bionics_log_socket_is_logds_and_its_packets_are_log_lines) but SELinux
// gives it no getattr there, so stat and lstat answer EACCES, as logdw-test's stat line shows on the emulator.
TEST(logds_socket_refuses_the_apps_stat_and_open) {
    // logd.rc makes /dev/socket/logdw 0222; SELinux lets an app connect and send, not get its attributes or open it
    // (logdw-test, Android 15: stat EACCES, access F ok W ok R EACCES, open for writing EACCES).
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, at("/dev/socket/logdw"), address(&status), 0}) == -eacces);
    CHECK(call(nr_newfstatat, {at_fdcwd, at("/dev/socket/logdw"), address(&status), at_symlink_nofollow}) == -eacces);
    CHECK(call(nr_faccessat, {at_fdcwd, at("/dev/socket/logdw"), 0}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, at("/dev/socket/logdw"), 2 /* W_OK */}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, at("/dev/socket/logdw"), 4 /* R_OK */}) == -eacces);
    CHECK(call(nr_openat, {at_fdcwd, at("/dev/socket/logdw"), 1 /* O_WRONLY */, 0}) == -eacces);
    CHECK(call(nr_openat, {at_fdcwd, at("/dev/socket/logdw"), 0 /* O_RDONLY */, 0}) == -eacces);
}

TEST(tracefs_trace_marker_opens_for_writing_and_takes_nothing) {
    // libcutils' atrace opens /sys/kernel/tracing/trace_marker O_WRONLY at an app's first trace call (trace-dev.cpp).
    // Android 15 lets every app search tracefs and write the marker (private/domain.te), not read either (EACCES),
    // and stat the folder (fs_type:dir getattr; root's, 0755, group readtracefs from init.rc's mount) but not the
    // marker; with the ring buffer off, as atrace.rc leaves it, a write answers EBADF (tracing_mark_write). A user
    // build mounts no debugfs, so the old place is not there.
    apkrt::vfs::reset();
    constexpr const char *marker = "/sys/kernel/tracing/trace_marker";
    LinuxStat status{};
    CHECK(call(nr_newfstatat, {at_fdcwd, address(marker), address(&status), 0}) == -eacces);
    CHECK(call(nr_newfstatat, {at_fdcwd, address("/sys/kernel/tracing"), address(&status), 0}) == 0);
    CHECK((status.mode & 0170000) == 0040000 && (status.mode & 07777) == 0755);  // S_IFDIR
    CHECK(status.uid == 0 && status.gid == 3012);                                 // AID_READTRACEFS
    const auto folder = open_guest(at_fdcwd, "/sys/kernel/tracing", 010000000 /* O_PATH */ | o_cloexec);
    CHECK(folder >= 0);
    if (folder >= 0) {
        LinuxStat opened{};
        CHECK(call(nr_fstat, {unsigned_of(folder), address(&opened)}) == 0 && opened.gid == 3012);
        call(nr_close, {unsigned_of(folder)});
    }
    CHECK(call(nr_faccessat, {at_fdcwd, address(marker), 0}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, address(marker), 2 /* W_OK */}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, address(marker), 4 /* R_OK */}) == -eacces);
    CHECK(call(nr_faccessat, {at_fdcwd, address("/sys/kernel/tracing"), 1 /* X_OK */}) == 0);
    CHECK(call(nr_faccessat, {at_fdcwd, address("/sys/kernel/tracing"), 4}) == -eacces);
    CHECK(open_guest(at_fdcwd, "/sys/kernel/tracing", o_rdonly | o_directory | o_cloexec) == -eacces);
    CHECK(open_guest(at_fdcwd, marker, o_rdonly | o_cloexec) == -eacces);
    CHECK(open_guest(at_fdcwd, marker, o_rdwr | o_cloexec) == -eacces);
    const auto fd = open_guest(at_fdcwd, marker, o_wronly | o_cloexec);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(write_text(fd, "B|1|start") == -ebadf);
        char piece[] = "E|1";
        const iovec vector{piece, 3};
        CHECK(call(nr_writev, {unsigned_of(fd), address(&vector), 1}) == -ebadf);
        CHECK(call(nr_pwrite64, {unsigned_of(fd), address(piece), 3, 0}) == -ebadf);
        CHECK(read_text(fd, 8) == "error 9");  // vfs_read's EBADF: opened for writing only
        CHECK((call(nr_fcntl, {unsigned_of(fd), 3 /* F_GETFL */}) & 03) == 01);
        CHECK(call(nr_fstat, {unsigned_of(fd), address(&status)}) == -eacces);
        char target[64] = {};
        const auto link = std::format("/proc/self/fd/{}", fd);
        CHECK(call(nr_readlinkat, {at_fdcwd, address(link.c_str()), address(target), sizeof target - 1}) ==
              static_cast<std::int64_t>(std::strlen(marker)));
        CHECK(std::string_view(target) == marker);
        call(nr_close, {unsigned_of(fd)});
    }
    CHECK(open_guest(at_fdcwd, "/sys/kernel/debug/tracing/trace_marker", o_wronly | o_cloexec) == -enoent);
}

}  // namespace

int main() {
    return apk::testing::run_all();
}
