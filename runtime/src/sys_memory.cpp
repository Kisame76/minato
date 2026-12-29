// Memory syscalls of the Linux syscall layer (ADR-0009, ARCHITECTURE.md 4.5): mmap, mprotect and
// madvise with Linux flags on Darwin's virtual memory. Executable memory is never handed out; a copy of signed guest
// code made executable becomes the signed pages it copies (ADR-0080).
#include "descriptors.h"
#include "heap_window_hold.h"
#include "islands.h"
#include "memfd.h"
#include "proc.h"
#include "process_exit.h"
#include "syscalls.h"
#include "threads.h"
#include "vfs.h"

#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace apkrt::sys {
namespace {

/// Linux's mmap_lock, taken as a writer every time (ADR-0021): mmap, munmap, mremap, mprotect, madvise's DONTNEED and
/// FREE and a thread's deferred unmap change the VM map one at a time, so that mremap's look at the map and its change
/// are one step for the others. Not recursive: none of them calls another. No guest signal handler runs on a thread
/// that holds it, as guest signals wait for the syscall's exit (signals.h).
std::mutex memory_lock;

/// The shared mappings of memfds' writable open files, which Linux counts in i_mmap_writable, each with its memfd:
/// F_SEAL_WRITE waits for none to be left (memfd.h). Apart from one another; under memory_lock.
struct SharedMapping {
    std::uint64_t begin, end;
    std::weak_ptr<memfd::Inode> inode;
};
std::vector<SharedMapping> shared_mappings;

/// The ranges mlock locked, which Linux counts in mm->locked_vm against RLIMIT_MEMLOCK: begin to end, apart from one
/// another; under memory_lock. No host lock goes with them (sys_mlock).
std::map<std::uint64_t, std::uint64_t> locked_ranges;

/// The locked bytes in [begin, end).
std::uint64_t locked_within(std::uint64_t begin, std::uint64_t end) {
    std::uint64_t bytes = 0;
    for (auto at = locked_ranges.upper_bound(begin); at != locked_ranges.begin();) {  // one may start before begin
        --at;
        if (at->second > begin) bytes += std::min(at->second, end) - begin;
        break;
    }
    for (auto at = locked_ranges.upper_bound(begin); at != locked_ranges.end() && at->first < end; ++at) {
        bytes += std::min(at->second, end) - at->first;
    }
    return bytes;
}

std::uint64_t locked_total() {
    std::uint64_t bytes = 0;
    for (const auto &[begin, end] : locked_ranges) bytes += end - begin;
    return bytes;
}

/// [begin, end) is no longer locked: munlock, and every unmap or replacement of the pages (forget_shared).
void forget_locked(std::uint64_t begin, std::uint64_t end) {
    if (begin >= end || locked_ranges.empty()) return;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> kept;
    auto at = locked_ranges.upper_bound(begin);
    if (at != locked_ranges.begin()) --at;
    while (at != locked_ranges.end() && at->first < end) {
        if (at->second <= begin) {
            ++at;
            continue;
        }
        if (at->first < begin) kept.emplace_back(at->first, begin);
        if (at->second > end) kept.emplace_back(end, at->second);
        at = locked_ranges.erase(at);
    }
    for (const auto &[from, to] : kept) locked_ranges[from] = to;
}

/// [begin, end) is locked, joined with the locked ranges it touches.
void add_locked(std::uint64_t begin, std::uint64_t end) {
    forget_locked(begin, end);
    auto after = locked_ranges.find(end);
    if (after != locked_ranges.end()) {
        end = after->second;
        locked_ranges.erase(after);
    }
    auto before = locked_ranges.lower_bound(begin);
    if (before != locked_ranges.begin() && std::prev(before)->second == begin) {
        begin = std::prev(before)->first;
        locked_ranges.erase(std::prev(before));
    }
    locked_ranges[begin] = end;
}

/// The shared mappings' parts in [begin, end) go, as proc::unmap's names do, and so do the pages' locks (Linux's
/// munmap and MAP_FIXED unlock what they take away; a mremap moves the lock, which here goes: never a false ENOMEM).
void forget_shared(std::uint64_t begin, std::uint64_t end) {
    forget_locked(begin, end);
    std::vector<SharedMapping> kept;
    for (auto &mapping : shared_mappings) {
        if (mapping.inode.expired()) continue;
        if (mapping.end <= begin || mapping.begin >= end) {
            kept.push_back(std::move(mapping));
            continue;
        }
        if (mapping.begin < begin) kept.push_back({mapping.begin, begin, mapping.inode});
        if (mapping.end > end) kept.push_back({end, mapping.end, mapping.inode});
    }
    shared_mappings = std::move(kept);
}

void forget_partial(std::uint64_t begin, std::uint64_t end);  // defined below, next to the sub-page unmap tracking

/// mremap moved [from, from + old_length) to `to` with `new_length`: the shared mappings go with their pages, as
/// proc::remap's names do, and both ranges' per-host-page piece tracking is dropped -- the move re-maps those whole
/// host pages, so any sub-page unmap recorded there (partial_pages) is stale.
void move_shared(std::uint64_t from, std::uint64_t old_length, std::uint64_t to, std::uint64_t new_length) {
    const std::uint64_t kept = std::min(old_length, new_length);
    std::vector<SharedMapping> moved;
    for (const auto &mapping : shared_mappings) {
        const auto begin = std::max(mapping.begin, from), end = std::min(mapping.end, from + kept);
        if (begin < end) moved.push_back({to + (begin - from), to + (end - from), mapping.inode});
    }
    forget_shared(from, from + old_length);
    forget_shared(to, to + new_length);
    forget_partial(from, from + old_length);
    forget_partial(to, to + new_length);
    shared_mappings.insert(shared_mappings.end(), moved.begin(), moved.end());
}

/// A file mapping the guest asked for at an offset aligned to 4 KiB but not to the host's 16 KiB page, as a guest that
/// hard-codes 4 KiB alignment maps an uncompressed APK/OBB entry (ADR-0007 change, 2026-11-07). Darwin's mmap refuses
/// such an offset with EINVAL, so engines fall back to reading the whole file into anonymous memory -- a huge blow-up.
/// The runtime maps the 16 KiB-aligned region [host_begin, host_end) at the aligned offset and hands the guest
/// host_begin + delta; this table keeps the real host range so munmap, mprotect, msync, madvise and /proc/self/maps act
/// on whole host pages. Apart from one another; under memory_lock. (Deliberately more permissive than a 16 KiB Android
/// device, which also refuses it, because the apps run on 4 KiB Android.)
struct OffsetMapping {
    std::uint64_t host_begin;  // page-aligned real start of the host mapping
    std::uint64_t host_end;    // page-aligned real end
    std::uint64_t delta;       // guest address = host_begin + delta (0 < delta < page)
};
std::vector<OffsetMapping> offset_mappings;

/// Drops the emulated mappings' parts in [begin, end), as proc::unmap's names go: a head keeps its delta,
/// a tail starts at the page boundary `end` (delta 0). Under memory_lock.
void forget_offset(std::uint64_t begin, std::uint64_t end) {
    std::vector<OffsetMapping> kept;
    for (const auto &mapping : offset_mappings) {
        if (mapping.host_end <= begin || mapping.host_begin >= end) {
            kept.push_back(mapping);
            continue;
        }
        if (mapping.host_begin < begin) kept.push_back({mapping.host_begin, begin, mapping.delta});
        if (mapping.host_end > end) kept.push_back({end, mapping.host_end, 0});
    }
    offset_mappings = std::move(kept);
}

/// The real host range a guest VM op should act on: if [address, address + length) begins inside an emulated file
/// mapping, whole host pages clamped to that mapping's host bounds (so the op covers the delta-front page and never
/// spills into a neighbour); otherwise the range unchanged. Under memory_lock.
struct HostRange {
    std::uint64_t address;
    std::uint64_t length;
};
HostRange to_host_range(std::uint64_t address, std::uint64_t length) {
    const std::uint64_t page = vm_page_size;
    for (const auto &mapping : offset_mappings) {
        if (address >= mapping.host_begin + mapping.delta && address < mapping.host_end) {
            const std::uint64_t begin = address & ~(page - 1);  // the delta is below the page, so begin >= host_begin
            std::uint64_t end;
            if (length == 0) {
                end = begin;
            } else if (length > ~std::uint64_t{0} - address) {
                end = mapping.host_end;  // the length overflows: clamp to the mapping
            } else {
                end = (address + length + page - 1) & ~(page - 1);
            }
            if (end > mapping.host_end) end = mapping.host_end;
            if (end < begin) end = begin;
            return {begin, end - begin};
        }
    }
    return {address, length};
}

/// Guest 4 KiB-granularity munmap on 16 KiB host pages (ADR-0007): a program that hard-codes 4096 (Mono and il2cpp
/// memory pools) unmaps a 4 KiB piece of a larger mapping. Darwin's munmap needs a 16 KiB-aligned address, and a piece
/// below a host page shares that page with neighbours that stay mapped, so it cannot be unmapped on its own. sys_munmap
/// unmaps the whole host pages a range covers, and for a partially-unmapped host page records which 4 KiB sub-pages the
/// guest no longer has; when a host page's last live sub-page goes, the page is unmapped for real, so an allocator that
/// frees in 4 KiB steps does not leak. `unmapped` has one bit per 4 KiB sub-page. Apart from one another; under
/// memory_lock.
constexpr std::uint64_t sub_page_size = 4096;
struct PartialPage {
    std::uint64_t base = 0;      // host-page-aligned
    std::uint32_t unmapped = 0;  // bit i set: the i-th 4 KiB sub-page of the host page is unmapped
};
std::vector<PartialPage> partial_pages;

/// Every 4 KiB sub-page of a host page: the mask that means the whole page is unmapped.
std::uint32_t full_sub_mask() { return (std::uint32_t{1} << (vm_page_size / sub_page_size)) - 1; }

/// The bits for the 4 KiB sub-pages that [lo, hi) touches within the host page at `base` (lo, hi inside the page).
std::uint32_t sub_mask(std::uint64_t base, std::uint64_t lo, std::uint64_t hi) {
    std::uint32_t mask = 0;
    for (std::uint64_t at = lo & ~(sub_page_size - 1); at < hi; at += sub_page_size) {
        mask |= std::uint32_t{1} << ((at - base) / sub_page_size);
    }
    return mask;
}

PartialPage *partial_page_at(std::uint64_t base) {
    for (auto &page : partial_pages) {
        if (page.base == base) return &page;
    }
    return nullptr;
}

/// Drops the partial-page records whose host page lies in [begin, end) (host-page-aligned): those pages are gone.
void forget_partial(std::uint64_t begin, std::uint64_t end) {
    std::erase_if(partial_pages, [&](const PartialPage &page) { return page.base >= begin && page.base < end; });
}

/// A guest 4 KiB-granularity unmap of [lo, hi) inside the single host page `host_page` (never the whole page): the
/// piece's bits are marked unmapped (it is not zeroed on unmap; a re-map of it gives a fresh zero page); when the
/// page's last sub-page goes it is unmapped for real. Defined by the memory helpers below. Returns 0 or -errno. Under
/// memory_lock.
long partial_unmap(std::uint64_t host_page, std::uint64_t lo, std::uint64_t hi);

/// Places an anonymous (guest_fd < 0) or MAP_PRIVATE FILE MAP_FIXED / MAP_FIXED_NOREPLACE whose [address,
/// address+length) is not whole host pages (ADR-0007, the sub-page mmap mirror of partial_unmap). Defined by the memory
/// helpers below. Returns the guest address or -errno. Under memory_lock.
long place_subpage(std::uint64_t address, std::uint64_t length, int protection, bool noreplace, int guest_fd,
                   int host_fd, std::uint64_t file_offset);

/// Writes `line` to the session log once per process (the first caller wins), only when MINATO_LOADER_LOG is set, as
/// the loader's scudo line and session.cpp's trim-footprint line are: a real session (RuntimeSession.swift) sets it, so
/// the line reaches the session log, while the byte-compared fixtures (Mac ctest and the AVD) leave it unset and
/// stay unchanged. In normal context (under memory_lock), so a plain write() is enough; the line is in Minato's liblog
/// form, so the exit path treats it as the runtime's own.
void log_once(std::atomic_flag &written, const char *line, std::size_t length) {
    if (::getenv("MINATO_LOADER_LOG") == nullptr) return;
    if (!written.test_and_set(std::memory_order_relaxed)) static_cast<void>(::write(STDERR_FILENO, line, length));
}
std::atomic_flag offset_emulated_logged = ATOMIC_FLAG_INIT;
std::atomic_flag fixed_offset_refused_logged = ATOMIC_FLAG_INIT;
std::atomic_flag zero_subpage_skipped_logged = ATOMIC_FLAG_INIT;  // a sub-page zero was skipped (executable page)
std::atomic_flag subpage_guard_widened_logged = ATOMIC_FLAG_INIT;  // a sub-page map widened a PROT_NONE neighbour
std::atomic_flag subpage_exec_refused_logged = ATOMIC_FLAG_INIT;    // sub-page map refused into an exec page
std::atomic_flag subpage_shared_refused_logged = ATOMIC_FLAG_INIT;  // sub-page map refused into a shared page
std::atomic_flag subpage_shared_file_refused_logged = ATOMIC_FLAG_INIT;  // a sub-page MAP_SHARED file map refused

// Linux mmap flags (include/uapi/asm-generic/mman*.h) and protections.
namespace linux_map {
constexpr int private_ = 0x02;
constexpr int type_mask = 0x03;  // MAP_SHARED 1, MAP_PRIVATE 2, MAP_SHARED_VALIDATE 3
constexpr int fixed = 0x10;
constexpr int anonymous = 0x20;
constexpr int growsdown = 0x100;
constexpr int denywrite = 0x800;
constexpr int executable = 0x1000;
constexpr int noreserve = 0x4000;
constexpr int populate = 0x8000;
constexpr int nonblock = 0x10000;
constexpr int stack = 0x20000;
constexpr int fixed_noreplace = 0x10'0000;
// Hints only: they change nothing a program can observe, or Linux ignores them itself.
constexpr int hints = growsdown | denywrite | executable | populate | nonblock | stack;
}  // namespace linux_map

constexpr int linux_prot_exec = 0x4;
constexpr int linux_prot_known = 0x1 | 0x2 | linux_prot_exec;

/// Protections: the same bits on both systems. Executable memory never (ADR-0002): only signed code
/// runs, and the guest's own mappings are not signed. Linux answers EACCES when its policy (SELinux
/// execmem) refuses executable memory, so guests handle that answer.
std::optional<long> check_protection(int protection) {
    if (protection & ~linux_prot_known) return -linux_errno::einval;  // PROT_BTI, PROT_MTE: not offered
    if (protection & linux_prot_exec) return -linux_errno::eacces;
    return std::nullopt;
}

/// ADR-0080: mprotect(PROT_READ | PROT_EXEC) of [address, address + length), with `objects` the loaded libraries'
/// code. 0 when the range now holds the signed pages it copied, else -EACCES as for any executable memory (ADR-0002).
/// Defined below, next to inspect(). Under memory_lock.
long executable_copy(std::uint64_t address, std::uint64_t length, const std::vector<memory::CodeObject> &objects);

/// The loaded libraries' code, from the containers' list (islands.h), which needs no lock: a library's constructor,
/// run under dl's lock, may wait for a thread that makes a copy. A container without a table of runs (version 2) has
/// none.
std::vector<memory::CodeObject> code_objects() {
    if (memory::test_code_objects != nullptr) return memory::test_code_objects();
    std::vector<memory::CodeObject> objects;
    for (const auto *container = islands::containers(); container != nullptr; container = container->next) {
        const auto &info = *container->info;
        const std::uint64_t header = container->header;
        memory::CodeObject object{.name = container->name, .code = {}, .stubs_begin = header + info.stubs,
                                  .stubs_end = header + info.stubs + info.stubs_size, .renamed = {}};
        if (info.version >= 3) {
            const auto *runs = as_pointer<const apk_run>(header + info.runs);
            const std::uint64_t image = header + info.image_offset - info.min_vaddr;  // the ELF addresses' bias
            for (std::uint32_t index = 0; index < info.run_count; ++index) {
                if ((runs[index].flags & APK_RUN_WRITABLE) == 0) {
                    object.code.emplace_back(image + runs[index].start, image + runs[index].end);
                }
            }
        }
        for (const auto &range : islands::c_ranges(*container)) {
            object.renamed.emplace_back(header + range.start, header + range.end);
        }
        objects.push_back(std::move(object));
    }
    return objects;
}

// The heap window's place while the runtime holds it (heap_window_hold.h): written before the program starts, then
// only on the thread whose 8 GiB call began the handover; window_held goes false once ART has the place.
std::atomic<bool> window_held{false};
std::atomic<std::uintptr_t> handover_thread{0u};
heap_window_hold::Handover handover;

std::uintptr_t host_map(std::uintptr_t hint, std::size_t length) {
    void *const piece =
        ::mmap(reinterpret_cast<void *>(hint), length, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    return piece == MAP_FAILED ? 0u : reinterpret_cast<std::uintptr_t>(piece);
}

void host_unmap(std::uintptr_t begin, std::size_t length) {
    ::munmap(reinterpret_cast<void *>(begin), length);
}

// Where no upper half can be guarded at the program's start: this process's free pieces of 16 MiB or more, the first
// 16 by address, on stderr, before ART ends with "Could not reserve the heap window".
void log_free_pieces() {
    char line[1024];
    int used = std::snprintf(line, sizeof line, "W/apkrt: no guardable place for ART's heap window at the start; "
                                                "free pieces of 16 MiB or more:");
    vm_address_t address = 0;
    vm_address_t free_from = 0;
    int listed = 0;
    for (;;) {
        vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        const bool found = ::vm_region_64(::mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                                          reinterpret_cast<vm_region_info_t>(&info), &count, &object) == KERN_SUCCESS;
        const vm_address_t free_to = found ? address : free_from;
        if (found && free_from != 0 && free_to - free_from >= (vm_size_t{16} << 20) && listed < 16 && used > 0 &&
            static_cast<std::size_t>(used) < sizeof line) {
            used += std::snprintf(line + used, sizeof line - static_cast<std::size_t>(used), " %#lx+%lu MiB",
                                  static_cast<unsigned long>(free_from),
                                  static_cast<unsigned long>((free_to - free_from) >> 20));
            ++listed;
        }
        if (!found) break;
        free_from = address + size;
        address = free_from;
    }
    // Above the last mapping, where the largest piece lies in S2's shape: free up to the top the process has.
    if (free_from != 0 && listed < 16 && used > 0 && static_cast<std::size_t>(used) < sizeof line) {
        used += std::snprintf(line + used, sizeof line - static_cast<std::size_t>(used), " %#lx up to the top",
                              static_cast<unsigned long>(free_from));
    }
    if (used <= 0) return;
    // A line cut at the buffer's end still goes out, with its end of line.
    std::size_t length = std::min(static_cast<std::size_t>(used), sizeof line - 2);
    line[length++] = '\n';
    static_cast<void>(::write(STDERR_FILENO, line, length));
}

}  // namespace

namespace heap_window_hold {

void reserve(const char *program) {
    if (program == nullptr) return;
    const char *const slash = std::strrchr(program, '/');
    const std::string_view name = slash != nullptr ? slash + 1 : program;
    if (name.find("dalvikvm") == std::string_view::npos && name.find("app_process") == std::string_view::npos &&
        name.find("dex2oat") == std::string_view::npos) {
        return;
    }
    const art::HeapWindowPlace place = Hold(host_map, host_unmap, vm_page_size);
    if (place.base == 0u) {
        // Nothing held: room for 8 GiB (ART takes all 4 GiB itself), or no guardable upper half at all.
        if (const std::uintptr_t room = host_map(0u, 2 * art::kHeapWindowReach); room != 0u) {
            host_unmap(room, 2 * art::kHeapWindowReach);
        } else {
            log_free_pieces();
        }
        return;
    }
    handover = Handover{place, vm_page_size, Handover::Stage::held};
    window_held.store(true, std::memory_order_release);
}

bool answer_map(std::uint64_t address, std::uint64_t length, int protection, int flags, long *result) {
    if (!window_held.load(std::memory_order_acquire)) return false;
    // ART's calls in ReserveHeapWindow: mmap(hint, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE).
    if (protection != PROT_NONE || (flags & linux_map::type_mask) != linux_map::private_ ||
        !(flags & linux_map::anonymous) || !(flags & linux_map::noreserve) ||
        (flags & (linux_map::fixed | linux_map::fixed_noreplace))) {
        return false;
    }
    const auto self = reinterpret_cast<std::uintptr_t>(::pthread_self());
    if (address == 0u && length == 2 * art::kHeapWindowReach) {
        std::uintptr_t none = 0u;
        handover_thread.compare_exchange_strong(none, self);
    }
    if (handover_thread.load() != self) return false;
    std::uintptr_t at = 0u;
    if (!handover.map(address, length, &at)) return false;
    if (handover.stage == Handover::Stage::idle) window_held.store(false);  // ART has the place
    // As sys_mmap notes a reservation refused or made (the stop reason address-space, process_exit.h).
    process::note_anonymous_reservation(length, at == 0u);
    *result = at != 0u ? static_cast<long>(at) : -linux_errno::enomem;
    return true;
}

bool answer_unmap(std::uint64_t address, std::uint64_t length) {
    if (!window_held.load(std::memory_order_acquire)) return false;
    if (handover_thread.load() != reinterpret_cast<std::uintptr_t>(::pthread_self())) return false;
    return handover.unmap(address, length);
}

}  // namespace heap_window_hold

long sys_mmap(std::uint64_t address, std::uint64_t length, int protection, int flags, int fd, std::uint64_t offset) {
    if (auto error = check_protection(protection)) return *error;
    if (long answer = 0; heap_window_hold::answer_map(address, length, protection, flags, &answer)) return answer;
    const int type = flags & linux_map::type_mask;
    const int known = linux_map::type_mask | linux_map::fixed | linux_map::anonymous | linux_map::noreserve |
                      linux_map::fixed_noreplace | linux_map::hints;
    if (type == 0 || (flags & ~known) != 0) return -linux_errno::einval;

    int host_flags = (type == linux_map::private_) ? MAP_PRIVATE : MAP_SHARED;
    if (flags & linux_map::fixed) host_flags |= MAP_FIXED;
    if (flags & linux_map::anonymous) host_flags |= MAP_ANON;
    if (flags & linux_map::noreserve) host_flags |= MAP_NORESERVE;
    // A file mapping maps the host descriptor behind the guest's; the mapping keeps the file itself.
    descriptors::Handle description;
    if (!(flags & linux_map::anonymous)) {
        description = descriptors::get(fd);
        if (!description) return -linux_errno::ebadf;
        // Neither has an mmap on Linux: pipes, sockets and terminals, which can block, eventfds and epolls.
        if (description->kind() != descriptors::Description::Kind::file || description->can_block()) {
            return -linux_errno::enodev;
        }
    }
    const int host_fd = description ? description->host() : -1;
    // A shared mapping of a memfd's writable open file, which Linux 6.6 counts and checks: mmap_region refuses it after
    // F_SEAL_WRITE (mapping_map_writable), shmem_mmap a writable one after F_SEAL_FUTURE_WRITE, and keeps a read-only
    // one from becoming writable (VM_MAYWRITE, so that mprotect answers EACCES).
    memfd::File *const memfd_file = description ? memfd::as_file(*description) : nullptr;
    const bool counted = memfd_file != nullptr && type != linux_map::private_ && memfd_file->writable;

    const std::lock_guard lock(memory_lock);
    bool read_only_at_most = false;
    if (counted) {
        const std::lock_guard seals(memfd_file->inode->mutex);
        if (memfd_file->inode->writes_denied) return -linux_errno::eperm;
        if (memfd_file->inode->seals & memfd::seal_future_write) {
            if (protection & PROT_WRITE) return -linux_errno::eperm;
            read_only_at_most = true;
        }
    }
    // A file offset aligned to 4 KiB but not to the host's 16 KiB page: Darwin refuses it. A fixed address cannot be
    // shifted, so keep Linux's EINVAL there (logged once); otherwise map the 16 KiB-aligned region and hand back the
    // address plus the delta (ADR-0007 change; recorded in offset_mappings below).
    const std::uint64_t page = vm_page_size;
    std::uint64_t delta = 0;
    if (!(flags & linux_map::anonymous) && (offset & (page - 1)) != 0) {
        if (flags & (linux_map::fixed | linux_map::fixed_noreplace)) {
            static const char line[] = "E/apkrt: fixed file mapping at a 4K offset refused\n";
            log_once(fixed_offset_refused_logged, line, sizeof line - 1);
            return -linux_errno::einval;
        }
        delta = offset & (page - 1);
        if (length > ~std::uint64_t{0} - delta) return -linux_errno::enomem;
        offset -= delta;
        length += delta;
    }
    // A MAP_FIXED / MAP_FIXED_NOREPLACE not covering whole host pages (a 4 KiB-granularity guest placing a piece, as
    // Mono/il2cpp pools reuse a freed block): Darwin cannot mmap a sub-page, so place it in the host page a
    // neighbour keeps alive (ADR-0007). Anonymous and MAP_PRIVATE file (copied in) are placed; a MAP_SHARED file is
    // refused (a private copy would silently lose the shared writes).
    if ((flags & (linux_map::fixed | linux_map::fixed_noreplace)) && length != 0 &&
        (((address | (address + length)) & (page - 1)) != 0)) {
        const bool noreplace = (flags & linux_map::fixed_noreplace) && !(flags & linux_map::fixed);
        if (flags & linux_map::anonymous) return place_subpage(address, length, protection, noreplace, -1, -1, 0);
        if (type != linux_map::private_) {
            static const char line[] = "E/apkrt: sub-page MAP_SHARED file mapping refused\n";
            log_once(subpage_shared_file_refused_logged, line, sizeof line - 1);
            return -linux_errno::einval;
        }
        return place_subpage(address, length, protection, noreplace, fd, host_fd, offset);
    }
    void *const wanted = reinterpret_cast<void *>(static_cast<std::uintptr_t>(address));
    void *const result = ::mmap(wanted, length, protection, host_flags, host_fd, static_cast<off_t>(offset));
    if (result == MAP_FAILED) {
        const int error = errno;
        // A large reservation iOS has no room for (Dart's and Hermes' heaps without the increased-memory-limit
        // entitlement), for the stop reason address-space (process_exit.h).
        if ((flags & linux_map::anonymous) && error == ENOMEM) process::note_anonymous_reservation(length, true);
        return -to_linux_errno(error);
    }
    if (read_only_at_most) {
        ::vm_protect(::mach_task_self(), reinterpret_cast<vm_address_t>(result), static_cast<vm_size_t>(length), TRUE,
                     VM_PROT_READ);
    }
    // MAP_FIXED_NOREPLACE: at exactly this address or not at all. Darwin takes the address as a hint
    // and places the mapping elsewhere when something is there already.
    if ((flags & linux_map::fixed_noreplace) && !(flags & linux_map::fixed) && result != wanted) {
        ::munmap(result, length);
        return -linux_errno::eexist;
    }
    if (flags & linux_map::anonymous) process::note_anonymous_reservation(length, false);  // clears earlier refusals
    // /proc/self/maps: what lay there loses its name, and a file's mapping takes the file's (proc.h).
    const auto begin = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(result));
    const auto end = begin + ((length + vm_page_size - 1) & ~std::uint64_t{vm_page_size - 1});
    proc::unmap(begin, end);
    forget_shared(begin, end);
    forget_offset(begin, end);
    forget_partial(begin, end);  // the fresh mapping makes these whole host pages live: drop any stale piece tracking
    if (description) proc::map_file(begin, end, fd, offset, type != linux_map::private_);
    if (counted) shared_mappings.push_back({begin, end, memfd_file->inode});
    if (delta != 0) {
        offset_mappings.push_back({begin, end, delta});
        static const char line[] = "I/apkrt: file mapping at a 4K offset emulated\n";
        log_once(offset_emulated_logged, line, sizeof line - 1);
        return static_cast<long>(begin + delta);
    }
    return static_cast<long>(begin);
}

long sys_munmap(const apkrt_syscall_frame &frame, std::uint64_t address, std::uint64_t length) {
    if (heap_window_hold::answer_unmap(address, length)) return 0;  // ART's probe of the held window: it stays
    const std::lock_guard lock(memory_lock);
    // bionic's detached threads unmap their own stack and exit right after (_exit_with_stack_teardown).
    // The syscall layer runs on that stack, from here up to the guest's stack pointer at the svc.
    const auto low = reinterpret_cast<std::uint64_t>(__builtin_frame_address(0));
    const auto high = reinterpret_cast<std::uint64_t>(&frame + 1) + 16;
    if (auto *thread = threads::current(); thread != nullptr && address < high && address + length > low) {
        thread->deferred_unmap_start = address;
        thread->deferred_unmap_length = length;
        return 0;
    }
    // An emulated 4 KiB-offset file mapping's guest address is not host-page-aligned: act on the real host range.
    const HostRange host = to_host_range(address, length);
    const std::uint64_t page = vm_page_size;
    const std::uint64_t begin = host.address, end = host.address + host.length;
    if (end <= begin) return 0;
    // The whole host pages the range fully contains come off in one munmap (fast for a big free); a partial piece of
    // a host page the range only touches is emulated (partial_unmap: it shares the page with a neighbour that stays).
    const std::uint64_t whole_begin = (begin + page - 1) & ~(page - 1);
    const std::uint64_t whole_end = end & ~(page - 1);
    if ((begin & (page - 1)) != 0) {  // partial head, inside the first host page
        if (const long error = partial_unmap(begin & ~(page - 1), begin, std::min(whole_begin, end)); error != 0) {
            return error;
        }
    }
    if (whole_end > whole_begin) {
        if (::munmap(as_pointer<void>(whole_begin), whole_end - whole_begin) != 0) return -to_linux_errno(errno);
        proc::unmap(whole_begin, whole_end);
        forget_shared(whole_begin, whole_end);
        forget_offset(whole_begin, whole_end);
        forget_partial(whole_begin, whole_end);
    }
    if ((end & (page - 1)) != 0 && whole_end >= whole_begin && end > whole_end) {  // partial tail, its own host page
        if (const long error = partial_unmap(whole_end, whole_end, end); error != 0) return error;
    }
    return 0;
}

namespace memory {

void (*test_pause)() = nullptr;
std::vector<CodeObject> (*test_code_objects)() = nullptr;

void unmap_deferred(std::uint64_t start, std::uint64_t length) {
    const std::lock_guard lock(memory_lock);
    ::munmap(as_pointer<void>(start), length);
    proc::unmap(start, start + length);
    forget_shared(start, start + length);
}

long with_shared_mappings_of(const memfd::Inode &inode, const std::function<long(bool mapped)> &call) {
    const std::lock_guard lock(memory_lock);
    const bool mapped = std::any_of(shared_mappings.begin(), shared_mappings.end(),
                                    [&](const SharedMapping &mapping) { return mapping.inode.lock().get() == &inode; });
    return call(mapped);
}

}  // namespace memory

long sys_mprotect(std::uint64_t address, std::uint64_t length, int protection) {
    if (protection == (0x1 | linux_prot_exec)) {
        // Read and execute: a copy of signed code (ADR-0080), looked up in the loaded containers without dl's lock.
        const auto objects = code_objects();
        const std::lock_guard lock(memory_lock);
        return executable_copy(address, length, objects);
    }
    if (auto error = check_protection(protection)) return *error;
    const std::lock_guard lock(memory_lock);
    const HostRange host = to_host_range(address, length);  // an emulated 4 KiB-offset mapping: the real host range
    return result_or_error(::mprotect(as_pointer<void>(host.address), host.length, protection));
}

namespace {

// mremap flags (include/uapi/linux/mman.h). MREMAP_DONTUNMAP (4, Linux 5.7) is not offered: kernels before it
// refuse it as an unknown flag.
namespace linux_mremap {
constexpr int maymove = 1;
constexpr int fixed = 2;
}  // namespace linux_mremap

/// What Darwin's VM map holds in a range, as Linux's VMAs would show it.
struct Span {
    bool mapped = true;       // every page is mapped
    bool one = true;          // with one protection, kind and tag, which Linux would merge into one VMA
    bool executable = false;  // some page may execute
    bool file = false;        // some page maps a file (an external pager)
    vm_prot_t protection = VM_PROT_NONE;
    unsigned int tag = 0;     // the first entry's user tag
};

/// The VM map's entries in [begin, end), down to the entries inside submaps (the shared region), each with its
/// own protection. Holes make the range unmapped, but every entry in it still counts for `executable`. The user tag
/// keeps the guest's mappings (0, sys_mmap's) apart from neighbouring host memory (malloc's and the like), which is
/// never part of the same mapping.
Span inspect(std::uint64_t begin, std::uint64_t end) {
    Span span;
    bool first = true;
    unsigned int tag = 0;
    std::uint64_t address = begin;
    while (address < end) {
        vm_address_t region = static_cast<vm_address_t>(address);
        vm_size_t size = 0;
        natural_t depth = 0;
        // The short form holds all this needs (protection, pager, tag), at a hundredth of the full form's cost.
        vm_region_submap_short_info_data_64_t info{};
        bool found = false;
        while (true) {
            vm_address_t query = std::max(region, static_cast<vm_address_t>(address));
            mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
            if (::vm_region_recurse_64(::mach_task_self(), &query, &size, &depth,
                                       reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS) {
                found = false;  // inside a submap too: what lies there is unknown, so it counts as unmapped
                break;
            }
            region = query;
            found = true;
            if (!info.is_submap || depth >= 8) break;
            ++depth;
        }
        if (!found || region >= end) {
            span.mapped = false;  // nothing more is mapped in the range
            break;
        }
        if (region > address) span.mapped = false;  // a hole before this entry
        const bool file = info.external_pager != 0;
        span.executable = span.executable || (info.protection & VM_PROT_EXECUTE) != 0;
        if (first) {
            span.protection = info.protection;
            span.file = file;
            tag = info.user_tag;
            span.tag = tag;
            first = false;
        } else if (info.protection != span.protection || file != span.file || info.user_tag != tag) {
            span.one = false;
            span.file = span.file || file;
        }
        if (region + size <= region) break;  // the end of the address space
        address = region + size;
    }
    return span;
}

/// `length` rounded up to the page, as Linux's PAGE_ALIGN; 0 when that overflows, as there.
std::uint64_t page_align(std::uint64_t length, std::uint64_t page) {
    return length > ~(page - 1) ? 0 : (length + page - 1) & ~(page - 1);
}

/// The bytes that must come before the zeros that may end a copy's last page (ADR-0080, decision 2): one trampoline.
/// A page of zeros alone never matches.
constexpr std::uint64_t copy_least_bytes = 16;
/// The libraries whose copy was refused for the converter's changes, each logged once. Under memory_lock.
std::set<std::string> copy_refusals_logged;
/// MINATO_LOADER_LOG, read at the first executable copy's line (a session sets it before the guest runs): -1 unread.
std::atomic<int> copy_log_state{-1};

bool copy_log() {
    int state = copy_log_state.load(std::memory_order_relaxed);
    if (state < 0) {
        state = ::getenv("MINATO_LOADER_LOG") != nullptr ? 1 : 0;
        copy_log_state.store(state, std::memory_order_relaxed);
    }
    return state == 1;
}

void write_line(const char *line, int written, std::size_t size) {
    if (written > 0) {
        static_cast<void>(::write(STDERR_FILENO, line, std::min(static_cast<std::size_t>(written), size - 1)));
    }
}

/// How many of the instructions in [begin, end) are branches (B, BL) into [stubs_begin, stubs_end): those the converter
/// changed, which go astray at any other address. `end` is the end of the bytes an executable copy holds (decision 3),
/// a whole instruction's end, not always a page's.
std::size_t changed_sites(std::uint64_t begin, std::uint64_t end, std::uint64_t stubs_begin, std::uint64_t stubs_end) {
    std::size_t sites = 0;
    for (std::uint64_t at = begin; at < end; at += 4) {
        std::uint32_t word;
        std::memcpy(&word, as_pointer<const void>(at), sizeof word);
        if ((word & 0x7c00'0000u) != 0x1400'0000u) continue;
        const auto offset = std::int64_t{static_cast<std::int32_t>(word << 6) >> 6} * 4;  // imm26, in words
        const std::uint64_t target = at + static_cast<std::uint64_t>(offset);
        if (target >= stubs_begin && target < stubs_end) ++sites;
    }
    return sites;
}

/// The guest's copy back in [address, address + size) after a failed remap: a private anonymous read-write mapping
/// with the source's first `bytes` bytes and zeros after, as the guest had written it.
void restore_copy(std::uint64_t address, std::uint64_t size, std::uint64_t source, std::uint64_t bytes) {
    void *placed = ::mmap(as_pointer<void>(address), size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED,
                          -1, 0);
    if (placed != MAP_FAILED) std::memcpy(placed, as_pointer<const void>(source), bytes);
}

long executable_copy(std::uint64_t address, std::uint64_t length, const std::vector<memory::CodeObject> &objects) {
    constexpr long refused = -linux_errno::eacces;
    const std::uint64_t page = vm_page_size;
    const std::uint64_t size = page_align(length, page);
    // Decision 1: whole host pages of one private anonymous mapping of the guest's (user tag 0, sys_mmap's), readable,
    // not executable, no emulated file mapping, no shared mapping, no page with 4 KiB pieces unmapped.
    if (address % page != 0 || size == 0 || address + size < address) return refused;
    const std::uint64_t end = address + size;
    const auto overlaps = [&](std::uint64_t begin, std::uint64_t finish) { return begin < end && finish > address; };
    for (const auto &mapping : offset_mappings) {
        if (overlaps(mapping.host_begin, mapping.host_end)) return refused;
    }
    for (const auto &mapping : shared_mappings) {
        if (overlaps(mapping.begin, mapping.end)) return refused;
    }
    for (const auto &partial : partial_pages) {
        if (partial.base >= address && partial.base < end) return refused;
    }
    const Span span = inspect(address, end);
    if (!span.mapped || !span.one || span.file || span.executable || span.tag != 0 ||
        (span.protection & VM_PROT_READ) == 0) {
        return refused;
    }
    // Decision 2: the last page may end in zeros, after at least one trampoline; every other page is compared whole and
    // is not zeros alone.
    const auto *copy = as_pointer<const unsigned char>(address);
    const unsigned char *last = copy + size - page;
    std::uint64_t kept = page;
    while (kept > 0 && last[kept - 1] == 0) --kept;
    if (kept < copy_least_bytes) return refused;
    for (std::uint64_t at = 0; at + page < size; at += page) {
        if (std::all_of(copy + at, copy + at + page, [](unsigned char byte) { return byte == 0; })) return refused;
    }
    // Decision 6: the first whole read-execute page of a loaded library that holds the copy's bytes, and the next ones,
    // in runs that are mapped in one piece, readable and executable: the guest may have made its own text unreadable,
    // unmapped it or mapped other memory in its place. The pages in memory only (the guest's copy has just read its
    // source); the others, which a compare would read in from the disk, only when mincore told nothing: it failed, or
    // no run had a page in memory. A JIT's request matches no code, and comes again and again.
    const auto same_at = [&](std::uint64_t at) {
        for (std::uint64_t offset = 0; offset < size; offset += page) {
            const std::uint64_t compared = offset + page == size ? kept : page;
            if (std::memcmp(as_pointer<const void>(at + offset), copy + offset, compared) != 0) return false;
        }
        return true;
    };
    const memory::CodeObject *owner = nullptr;
    std::uint64_t source = 0;
    std::vector<char> resident;
    const auto incore = [](char state) { return (state & MINCORE_INCORE) != 0; };
    bool unknown = false, any_in_memory = false;  // from the first pass's mincore
    for (int pass = 0; pass < 2 && owner == nullptr; ++pass) {
        if (pass == 1 && !unknown && any_in_memory) break;
        for (const auto &object : objects) {
            for (const auto &[run_begin, run_end] : object.code) {
                // The run's whole pages: a page that holds a run's edge may hold bytes of another protection.
                const std::uint64_t begin = (run_begin + page - 1) & ~(page - 1), finish = run_end & ~(page - 1);
                if (finish < begin || finish - begin < size) continue;
                const Span run = inspect(begin, finish);
                if (!run.mapped || !run.one || !run.executable || (run.protection & VM_PROT_READ) == 0) continue;
                resident.assign((finish - begin) / sub_page_size, 0);  // mincore's pages are no smaller
                const bool known = ::mincore(as_pointer<void>(begin), finish - begin, resident.data()) == 0;
                const auto pages = static_cast<std::ptrdiff_t>((finish - begin) / page);
                unknown = unknown || !known;
                if (known && std::any_of(resident.begin(), resident.begin() + pages, incore)) any_in_memory = true;
                for (std::uint64_t at = begin; at + size <= finish; at += page) {
                    const bool in_memory = known && incore(resident[(at - begin) / page]);
                    if (in_memory == (pass == 0) && same_at(at)) {
                        owner = &object;
                        source = at;
                        break;
                    }
                }
                if (owner != nullptr) break;
            }
            if (owner != nullptr) break;
        }
        if (owner != nullptr) break;
    }
    if (owner == nullptr) return refused;
    // Decision 3: source bytes the copy holds that the converter changed would go astray from the copy: a branch into
    // its stub area, or code of a (c)-function R-range, whose x18 lives in another register there. Only the bytes the
    // copy holds count, up to the zeros that end its last page (decision 2), rounded up to whole instructions: behind
    // them the guest's copy was zeros, so none of its code runs what the source holds there.
    const std::uint64_t copied = source + size - page + ((kept + 3) & ~std::uint64_t{3});
    const std::size_t sites = changed_sites(source, copied, owner->stubs_begin, owner->stubs_end);
    const bool renamed = std::any_of(owner->renamed.begin(), owner->renamed.end(), [&](const auto &range) {
        return range.first < copied && range.second > source;
    });
    if (sites != 0 || renamed) {
        if (copy_refusals_logged.insert(owner->name).second && copy_log()) {
            char line[256];
            write_line(line,
                       std::snprintf(line, sizeof line,
                                     "I/apkrt: an executable copy of %s refused: its pages hold %zu instructions the "
                                     "converter changed%s\n",
                                     owner->name.c_str(), sites, renamed ? " and code it renamed x18 in" : ""),
                       sizeof line);
        }
        return refused;
    }
    // Decisions 1 and 5: the signed pages in the copy's place, copy-on-write, read-execute at most from now on. Should
    // that fail, the guest's copy goes back as it was.
    vm_address_t target = static_cast<vm_address_t>(address);
    vm_prot_t current = VM_PROT_NONE, maximum = VM_PROT_NONE;
    const auto task = ::mach_task_self();
    const vm_prot_t read_execute = VM_PROT_READ | VM_PROT_EXECUTE;
    const kern_return_t remapped =
        ::vm_remap(task, &target, static_cast<vm_size_t>(size), 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, task,
                   static_cast<vm_address_t>(source), TRUE, &current, &maximum, VM_INHERIT_COPY);
    if (remapped == KERN_SUCCESS && target != address) {
        static_cast<void>(::vm_deallocate(task, target, static_cast<vm_size_t>(size)));  // never with VM_FLAGS_FIXED
    }
    if (remapped != KERN_SUCCESS || target != address ||
        ::vm_protect(task, target, static_cast<vm_size_t>(size), TRUE, read_execute) != KERN_SUCCESS ||
        ::vm_protect(task, target, static_cast<vm_size_t>(size), FALSE, read_execute) != KERN_SUCCESS) {
        restore_copy(address, size, source, size - page + kept);
        return refused;
    }
#ifndef NDEBUG
    // Decision 7: a Debug session's line per copy, so that a device log shows the path was taken.
    if (copy_log()) {
        char line[256];
        write_line(line,
                   std::snprintf(line, sizeof line, "I/apkrt: executable copy: %llu pages of %s mapped\n",
                                 static_cast<unsigned long long>(size / page), owner->name.c_str()),
                   sizeof line);
    }
#endif
    return 0;
}

bool overlaps(std::uint64_t begin, std::uint64_t end, std::uint64_t other_begin, std::uint64_t other_end) {
    return begin < other_end && other_begin < end;
}

/// Moves the pages of [address, address + old_length) onto `target` with vm_remap without a copy, which replaces
/// what lies there in one step and carries the pages themselves: their contents and protection go along, nothing
/// reads them, and a failed remap changes nothing. Then the rest of [target, target + new_length) is zero pages with
/// `protection`, mapped here unless `rest_mapped`, and the old range goes.
long move_pages(std::uint64_t address, std::uint64_t old_length, std::uint64_t target, std::uint64_t new_length,
                vm_prot_t protection, bool rest_mapped) {
    vm_address_t remapped = static_cast<vm_address_t>(target);
    vm_prot_t current = VM_PROT_NONE, maximum = VM_PROT_NONE;
    // Carry the source's inheritance to the moved region (vm_remap defaults to VM_INHERIT_COPY): a MAP_SHARED mapping
    // stays VM_INHERIT_SHARE so dont_need still keeps it, a private one stays VM_INHERIT_COPY. vm_remap leaves the
    // moved region SM_TRUESHARED regardless, which is why dont_need classifies by inheritance, not share_mode.
    vm_inherit_t inheritance = VM_INHERIT_COPY;
    {
        vm_address_t probe = static_cast<vm_address_t>(address);
        vm_size_t probe_size = 0;
        natural_t depth = 0;
        vm_region_submap_short_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        if (::vm_region_recurse_64(::mach_task_self(), &probe, &probe_size, &depth,
                                   reinterpret_cast<vm_region_recurse_info_t>(&info), &count) == KERN_SUCCESS &&
            probe <= address) {
            inheritance = info.inheritance;
        }
    }
    if (::vm_remap(::mach_task_self(), &remapped, static_cast<vm_size_t>(old_length), 0,
                   VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, ::mach_task_self(), static_cast<vm_address_t>(address), FALSE,
                   &current, &maximum, inheritance) != KERN_SUCCESS) {
        return -linux_errno::enomem;
    }
    if (new_length > old_length) {
        const std::uint64_t rest = target + old_length, rest_length = new_length - old_length;
        if (!rest_mapped && ::mmap(as_pointer<void>(rest), rest_length, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
            // The old range stays the pages' only mapping, as before the call.
            const long error = -to_linux_errno(errno);
            ::munmap(as_pointer<void>(target), old_length);
            return error;
        }
        if (protection != (VM_PROT_READ | VM_PROT_WRITE)) {
            ::vm_protect(::mach_task_self(), static_cast<vm_address_t>(rest), static_cast<vm_size_t>(rest_length),
                         FALSE, protection);
        }
    }
    ::munmap(as_pointer<void>(address), old_length);
    return static_cast<long>(target);
}

}  // namespace

long sys_mremap(const apkrt_syscall_frame &frame, std::uint64_t address, std::uint64_t old_length,
                std::uint64_t new_length, int flags, std::uint64_t new_address) {
    // Linux's order of checks (mm/mremap.c): the flags, the address, the lengths, then the mapping.
    if (flags & ~(linux_mremap::maymove | linux_mremap::fixed)) return -linux_errno::einval;
    if ((flags & linux_mremap::fixed) && !(flags & linux_mremap::maymove)) return -linux_errno::einval;
    const std::uint64_t page = vm_page_size;
    if (address & (page - 1)) return -linux_errno::einval;
    old_length = page_align(old_length, page);
    new_length = page_align(new_length, page);
    if (new_length == 0) return -linux_errno::einval;
    const std::lock_guard lock(memory_lock);
    // An emulated 4 KiB-offset file mapping (offset_mappings) cannot be moved here: its guest address is not on a host
    // page, and its host range carries a delta the remap would lose. Refuse cleanly (EINVAL), as Linux does for a
    // misaligned address; a guest that must grow such a mapping maps anew. The start already fails the alignment check
    // above, but an interior 16 KiB-aligned address inside one would not.
    for (const auto &mapping : offset_mappings) {
        if (address >= mapping.host_begin + mapping.delta && address < mapping.host_end) return -linux_errno::einval;
    }
    if (address > ~std::uint64_t{0} - page || !inspect(address, address + page).mapped) {
        return -linux_errno::efault;  // vma_lookup finds no mapping
    }

    // Where Minato refuses, with Linux's answer for a sealed mapping: signed code stays where the loader put it,
    // and the runtime's frames on the calling thread's stack stay mapped: from the guest's stack pointer at the svc
    // down to this frame, as in sys_munmap, and the page below it for the calls made from here.
    const std::uint64_t old_end = address + std::max(old_length, page);
    if (old_end < address) return -linux_errno::efault;
    const auto low = (reinterpret_cast<std::uint64_t>(__builtin_frame_address(0)) & ~(page - 1)) - page;
    const auto high = reinterpret_cast<std::uint64_t>(&frame + 1) + 16;
    const Span old = inspect(address, old_end);
    if (old.executable || overlaps(address, old_end, low, high)) return -linux_errno::eperm;
    if (memory::test_pause != nullptr) memory::test_pause();

    if (flags & linux_mremap::fixed) {
        // mremap_to: the target is aligned, inside the address space and apart from the old range.
        if ((new_address & (page - 1)) || new_address + new_length < new_address) return -linux_errno::einval;
        if (overlaps(address, address + old_length, new_address, new_address + new_length)) {
            return -linux_errno::einval;
        }
        if (overlaps(new_address, new_address + new_length, low, high)) return -linux_errno::eperm;
        // vma_to_resize, checked before anything changes, where Linux has unmapped the target and the old range's
        // tail by then: a private mapping is not duplicated, and the range moves only within one mapping.
        if (old_length == 0) return -linux_errno::einval;
        const std::uint64_t moved = std::min(old_length, new_length);
        const Span source = inspect(address, address + moved);
        if (!source.mapped || !source.one) return -linux_errno::efault;
        if (new_length > old_length && source.file) return -linux_errno::enomem;
        // The pages move onto the target first, replacing what lies there as MAP_FIXED does, so that a failure
        // changes nothing; then the rest of the target, and the old range's longer tail goes.
        const long result = move_pages(address, moved, new_address, new_length, source.protection, false);
        if (result >= 0 && old_length > new_length) {
            ::munmap(as_pointer<void>(address + new_length), old_length - new_length);
        }
        if (result >= 0) {
            proc::remap(address, old_length, new_address, new_length);
            move_shared(address, old_length, new_address, new_length);
        }
        return result;
    }

    // Shrinking unmaps the tail, whatever lies there, as do_vmi_munmap does; equal lengths change nothing.
    if (old_length >= new_length) {
        if (old_length > new_length && ::munmap(as_pointer<void>(address + new_length), old_length - new_length) != 0) {
            return -to_linux_errno(errno);
        }
        proc::remap(address, old_length, address, new_length);
        move_shared(address, old_length, address, new_length);
        return static_cast<long>(address);
    }

    // Growing (vma_to_resize): a private mapping is not duplicated (an old length of 0), and the old range must be
    // one mapping. A file mapping does not grow here, where Linux would map more of the file.
    if (old_length == 0) return -linux_errno::einval;
    if (!old.mapped || !old.one) return -linux_errno::efault;
    if (old.file) return -linux_errno::enomem;

    // In place when the pages after it are free: vm_allocate at a fixed address never lands on a mapping.
    vm_address_t tail = static_cast<vm_address_t>(address + old_length);
    const auto added = static_cast<vm_size_t>(new_length - old_length);
    if (::vm_allocate(::mach_task_self(), &tail, added, VM_FLAGS_FIXED) == KERN_SUCCESS) {
        if (old.protection != (VM_PROT_READ | VM_PROT_WRITE)) {
            ::vm_protect(::mach_task_self(), tail, added, FALSE, old.protection);
        }
        return static_cast<long>(address);
    }
    if (!(flags & linux_mremap::maymove)) return -linux_errno::enomem;

    // Elsewhere: a new range where the host places sys_mmap's mappings, never on another mapping.
    void *const target = ::mmap(nullptr, new_length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (target == MAP_FAILED) return -linux_errno::enomem;
    const long result =
        move_pages(address, old_length, reinterpret_cast<std::uint64_t>(target), new_length, old.protection, true);
    if (result < 0) ::munmap(target, new_length);
    if (result >= 0) {
        proc::remap(address, old_length, reinterpret_cast<std::uint64_t>(target), new_length);
        move_shared(address, old_length, reinterpret_cast<std::uint64_t>(target), new_length);
    }
    return result;
}

namespace {

// madvise advice (include/uapi/asm-generic/mman-common.h).
namespace linux_madv {
constexpr int normal = 0;
constexpr int willneed = 3;  // 0-3 are the same on Darwin
constexpr int dontneed = 4;
constexpr int free = 8;
constexpr int dontfork = 10;
constexpr int dofork = 11;
constexpr int mergeable = 12;
constexpr int unmergeable = 13;
constexpr int hugepage = 14;
constexpr int nohugepage = 15;
constexpr int dontdump = 16;
constexpr int dodump = 17;
constexpr int wipeonfork = 18;
constexpr int keeponfork = 19;
constexpr int cold = 20;
constexpr int pageout = 21;
constexpr int populate_read = 22;
constexpr int populate_write = 23;
}  // namespace linux_madv

/// Whether a shared mapping the runtime records (a memfd's or ashmem's MAP_SHARED pages) overlaps [begin, end). Under
/// memory_lock.
bool shared_mapping_overlaps(std::uint64_t begin, std::uint64_t end) {
    for (const auto &mapping : shared_mappings) {
        if (mapping.begin < end && mapping.end > begin) return true;
    }
    return false;
}

/// Zeroes the private-anonymous sub-host-page range [at, stop) byte-precisely, as Linux zeroes a 4 KiB sub-range of a
/// 16 KiB page. NOT MADV_ZERO: Darwin's MADV_ZERO rounds to the whole 16 KiB host page and would wipe a live neighbour
/// 4 KiB piece sharing it. memset needs write access, so each host page the range touches is made writable just for the
/// memset and its protection restored after (the range is the guest's own private memory). An executable page cannot
/// get a write window on iOS (W^X, code signing): there the zero is skipped (logged once), never a crash -- an
/// executable private-anon sub-page is pathological and the loader's code is whole-page anyway. Footprint stays (a
/// sub-page range cannot be freed), unlike Linux, but the range is tiny. Under memory_lock.
long zero_anon(std::uint64_t at, std::uint64_t stop) {
    const std::uint64_t page = vm_page_size;
    for (std::uint64_t p = at & ~(page - 1); p < stop; p += page) {
        const std::uint64_t lo = std::max(at, p), hi = std::min(stop, p + page);
        const int prot = inspect(p, p + page).protection & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE);
        const bool temp = (prot & VM_PROT_WRITE) == 0;
        // An executable page gets no write window on iOS (W^X, code signing); if even a plain +WRITE is refused the
        // page cannot be zeroed either. Skip it (logged once), never crash.
        if ((prot & VM_PROT_EXECUTE) ||
            (temp && ::vm_protect(::mach_task_self(), static_cast<vm_address_t>(p), page, FALSE,
                                  prot | VM_PROT_WRITE) != KERN_SUCCESS)) {
            static const char line[] = "E/apkrt: sub-page zero skipped (no write window for this page)\n";
            log_once(zero_subpage_skipped_logged, line, sizeof line - 1);
            continue;
        }
        std::memset(as_pointer<void>(lo), 0, static_cast<std::size_t>(hi - lo));
        if (temp) ::vm_protect(::mach_task_self(), static_cast<vm_address_t>(p), page, FALSE, prot);
    }
    return 0;
}

/// Darwin's MADV_DONTNEED over [at, stop), for the ranges dont_need does not replace -- a file or a shared mapping. It
/// keeps a shared mapping's data (shmem) and a private file's written bytes (never MADV_ZERO, which would zero shared
/// anonymous memory) and frees what clean pages it can. Under memory_lock.
long advise_keep(std::uint64_t at, std::uint64_t stop) {
    if (at >= stop) return 0;
    if (::madvise(as_pointer<void>(at), static_cast<std::size_t>(stop - at), MADV_DONTNEED) != 0) {
        return -to_linux_errno(errno);
    }
    return 0;
}

/// Replaces the whole host pages [at, stop) with a fresh MAP_FIXED | MAP_PRIVATE | MAP_ANON mapping at `protection`, so
/// their physical pages go and phys_footprint falls. Darwin's MAP_FIXED overwrites in place (VM_FLAGS_OVERWRITE), so no
/// window unmaps the range for another thread. The guest's own anonymous mappings carry VM tag 0, so a -1 descriptor
/// keeps the tag; executable is never set (ADR-0002). Under memory_lock.
bool replace_anon(std::uint64_t at, std::uint64_t stop, vm_prot_t protection) {
    const int prot = protection & (VM_PROT_READ | VM_PROT_WRITE);
    void *const got = ::mmap(as_pointer<void>(at), static_cast<std::size_t>(stop - at), prot,
                             MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
    return got != MAP_FAILED;
}

/// Re-maps the whole host pages [begin, stop) of a written private file mapping to the file's bytes, as Linux's
/// MADV_DONTNEED does by dropping the private copies: reopen the file by the guest path proc recorded (file_mapping_at
/// + vfs::locate, read-only, with RESOLVE_BENEATH so no link or ".." leads out of the mount) and map it
/// MAP_FIXED | MAP_PRIVATE at the matching offset, so the next read shows the file and the private copies' footprint
/// falls. Any step that cannot be done -- no record, the record does not cover the range, an unaligned offset, locate
/// or open or mmap fails -- keeps Darwin's MADV_DONTNEED (advise_keep), which keeps the written bytes: safe, never a
/// crash and never a read of another file. [begin, stop) are whole host pages. Under memory_lock.
long remap_private_file(std::uint64_t begin, std::uint64_t stop, vm_prot_t protection) {
    const auto mapping = proc::file_mapping_at(begin);
    if (!mapping || mapping->begin > begin || mapping->end < stop) return advise_keep(begin, stop);
    const std::uint64_t file_offset = mapping->offset + (begin - mapping->begin);
    if ((file_offset & (vm_page_size - 1)) != 0) return advise_keep(begin, stop);
    const auto location = vfs::locate(mapping->path);
    if (!location) return advise_keep(begin, stop);
    const int flags = O_RDONLY | O_CLOEXEC | (location->folder == AT_FDCWD ? 0 : O_RESOLVE_BENEATH);
    const int fd = ::openat(location->folder, location->path.c_str(), flags);
    if (fd < 0) return advise_keep(begin, stop);
    // The path may name a different file now (renamed, replaced, unlinked+recreated since the mmap); Linux keeps
    // showing the mapped inode, so re-map only when the reopened file is still the recorded one, else keep what is
    // written -- never a foreign file's bytes. map_file split the device into Linux's major/minor the same way.
    struct stat status {};
    if (::fstat(fd, &status) != 0) {
        ::close(fd);
        return advise_keep(begin, stop);
    }
    const std::uint32_t major = (static_cast<std::uint32_t>(status.st_dev) >> 24) & 0xff;
    const std::uint32_t minor = static_cast<std::uint32_t>(status.st_dev) & 0xff'ffff;
    const bool same = mapping->major == major && mapping->minor == minor &&
                      mapping->inode == static_cast<std::uint64_t>(status.st_ino);
    if (!same) {
        ::close(fd);
        return advise_keep(begin, stop);
    }
    const int prot = protection & (VM_PROT_READ | VM_PROT_WRITE);
    void *const got = ::mmap(as_pointer<void>(begin), static_cast<std::size_t>(stop - begin), prot,
                             MAP_FIXED | MAP_PRIVATE, fd, static_cast<off_t>(file_offset));
    ::close(fd);
    return got == MAP_FAILED ? advise_keep(begin, stop) : 0;
}

/// A guest 4 KiB-granularity unmap of [lo, hi) inside the single host page `host_page`, never the whole page (forward-
/// declared above). Rounds [lo, hi) up to whole 4 KiB sub-pages (Linux rounds a munmap length up), forgets the
/// runtime's records for the piece, and marks its sub-pages unmapped. It does NOT zero the piece (MADV_ZERO would round
/// to the whole 16 KiB host page and wipe a live neighbour): the piece is gone from the guest's view, and a later
/// re-map of it gives a fresh zero page. When the host page's last live sub-page goes the page is unmapped for real, so
/// an allocator that frees in 4 KiB steps does not leak. Under memory_lock.
long partial_unmap(std::uint64_t host_page, std::uint64_t lo, std::uint64_t hi) {
    const std::uint64_t piece_end = (hi + sub_page_size - 1) & ~(sub_page_size - 1);
    proc::unmap(lo, piece_end);
    forget_shared(lo, piece_end);
    forget_offset(lo, piece_end);
    PartialPage *page = partial_page_at(host_page);
    if (page == nullptr) {
        partial_pages.push_back({.base = host_page, .unmapped = 0});
        page = &partial_pages.back();
    }
    page->unmapped |= sub_mask(host_page, lo, piece_end);
    if (page->unmapped != full_sub_mask()) return 0;  // the page still has a live sub-page: keep it mapped
    const long result = result_or_error(::munmap(as_pointer<void>(host_page), vm_page_size));
    proc::unmap(host_page, host_page + vm_page_size);
    forget_shared(host_page, host_page + vm_page_size);
    forget_offset(host_page, host_page + vm_page_size);
    forget_partial(host_page, host_page + vm_page_size);
    return result;
}

/// MADV_DONTNEED over [begin, end): on Linux the pages are freed -- private anonymous read back as zero (allocators
/// Scudo relies on it), a private file's copies drop, and resident size and footprint fall. On Darwin neither
/// MADV_ZERO nor MADV_DONTNEED frees the physical pages: they stay in phys_footprint (the iOS jetsam metric), so an
/// allocator's releaseToOS or a GC would never shrink the process (ADR-0007 change, 2026-11-07). So for every whole
/// host page that is private and anonymous, replace it with a fresh anonymous mapping: the pages go and the next touch
/// reads zero, as on Linux. A sub-host-page end of such a range (a guest that keeps 4 KiB pages: Linux zeroes a 4 KiB
/// sub-range of a 16 KiB page) is zeroed in place. A written private FILE mapping re-maps the file over its whole pages
/// (remap_private_file), so the next read shows the file's bytes, as Linux's dropping of the private copies does; its
/// sub-page ends and a shared mapping keep Darwin's MADV_DONTNEED, which keeps their data. Classification uses the
/// inheritance and the runtime's own records, NOT share_mode: XNU leaves a private
/// mapping moved by mremap (vm_remap) as SM_TRUESHARED, so share_mode would wrongly keep it. A mapping counts as shared
/// on VM_INHERIT_SHARE (which MAP_SHARED sets and move_pages preserves across a move) or the runtime's own shared
/// record (a memfd's or ashmem's pages); file-backed is the runtime's own map_file record, not the host's pager,
/// because a written MAP_PRIVATE file gets an anonymous shadow that hides the pager. ENOMEM at a hole.
long dont_need(std::uint64_t begin, std::uint64_t end) {
    const std::uint64_t page = vm_page_size;
    for (std::uint64_t at = begin; at < end;) {
        vm_address_t query = static_cast<vm_address_t>(at);
        vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_short_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        if (::vm_region_recurse_64(::mach_task_self(), &query, &size, &depth,
                                   reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS ||
            query > at) {
            return -linux_errno::enomem;  // a hole, as Linux answers for a part that is not mapped
        }
        const std::uint64_t region_end = std::min<std::uint64_t>(end, query + size);
        const bool shared = info.inheritance == VM_INHERIT_SHARE || shared_mapping_overlaps(at, region_end);
        const bool file = proc::range_is_file_backed(at, region_end);
        const bool guest_private = !info.is_submap && info.user_tag == 0 && !shared;
        const bool replaceable = guest_private && !file;         // a private anonymous mapping
        // Not executable: the remap masks to R|W and would drop EXECUTE, so an exec region keeps advise_keep instead.
        const bool remappable_file = guest_private && file && (info.protection & VM_PROT_EXECUTE) == 0;
        const std::uint64_t whole_begin = (at + page - 1) & ~(page - 1);
        const std::uint64_t whole_end = region_end & ~(page - 1);
        if (replaceable && whole_end > whole_begin) {
            if (!replace_anon(whole_begin, whole_end, info.protection)) return -to_linux_errno(errno);
            if (const long error = zero_anon(at, whole_begin); error != 0) return error;        // sub-page head
            if (const long error = zero_anon(whole_end, region_end); error != 0) return error;  // sub-page tail
        } else if (replaceable) {  // a private anonymous region below one whole host page: zero it in place
            if (const long error = zero_anon(at, region_end); error != 0) return error;
        } else if (remappable_file && whole_end > whole_begin) {  // re-map whole pages to the file, keep any sub-page
            if (const long error = remap_private_file(whole_begin, whole_end, info.protection)) return error;
            if (const long error = advise_keep(at, whole_begin); error != 0) return error;        // sub-page head
            if (const long error = advise_keep(whole_end, region_end); error != 0) return error;  // sub-page tail
        } else if (const long error = advise_keep(at, region_end); error != 0) {  // shared, submap, or sub-page file
            return error;
        }
        at = region_end;
    }
    return 0;
}

/// Clears exactly the 4 KiB sub-pages [lo, hi) of host page `host_page` from the piece tracking -- a fresh mapping made
/// them live again. If no forgotten piece is left, the page's record goes. Under memory_lock.
void clear_partial_bits(std::uint64_t host_page, std::uint64_t lo, std::uint64_t hi) {
    PartialPage *page = partial_page_at(host_page);
    if (page == nullptr) return;
    page->unmapped &= ~sub_mask(host_page, lo, hi);
    if (page->unmapped == 0) forget_partial(host_page, host_page + vm_page_size);
}

/// Raises host page `host_page` to include `rw`: a Darwin host page carries one protection, so the page takes the most
/// permissive R/W of its live pieces and a neighbour may end up more permissive than Linux (never less). Logs once when
/// a PROT_NONE neighbour (a guest's 4 KiB guard page) is widened. Returns 0 or -errno. Under memory_lock.
long widen_page_protection(std::uint64_t host_page, int rw) {
    const int current = inspect(host_page, host_page + vm_page_size).protection & (VM_PROT_READ | VM_PROT_WRITE);
    const int wanted = current | (rw & (VM_PROT_READ | VM_PROT_WRITE));
    if (wanted == current) return 0;
    if (current == VM_PROT_NONE) {
        static const char line[] = "I/apkrt: a sub-page map widens a PROT_NONE neighbour sharing its 16K host page\n";
        log_once(subpage_guard_widened_logged, line, sizeof line - 1);
    }
    if (::vm_protect(::mach_task_self(), static_cast<vm_address_t>(host_page), vm_page_size, FALSE, wanted) !=
        KERN_SUCCESS) {
        return -linux_errno::enomem;
    }
    return 0;
}

/// Whether every 4 KiB sub-page in [begin, end) is free from the guest's view (MAP_FIXED_NOREPLACE reads this, not the
/// host): a sub-page is free when its host page is unmapped, or the piece tracking marks it unmapped. A live mapping
/// (host-mapped and not a forgotten piece -- anonymous or file) is occupied. Under memory_lock.
bool subpage_range_free(std::uint64_t begin, std::uint64_t end) {
    const std::uint64_t page = vm_page_size;
    for (std::uint64_t at = begin & ~(sub_page_size - 1); at < end; at += sub_page_size) {
        const std::uint64_t host_page = at & ~(page - 1);
        if (!inspect(host_page, host_page + page).mapped) continue;  // the whole host page is free
        const PartialPage *partial = partial_page_at(host_page);
        if (partial == nullptr || (partial->unmapped & sub_mask(host_page, at, at + sub_page_size)) == 0) return false;
    }
    return true;
}

/// Fills the sub-host-page slice [lo, hi) with host_fd's bytes from `base_offset` (a private copy -- a sub-page file
/// piece cannot point at the pager while a neighbour shares its host page), zero past EOF, byte-precisely under a brief
/// write window per touched host page (as zero_anon does; the slice is the guest's own memory). Under memory_lock.
long copy_file_slice(std::uint64_t lo, std::uint64_t hi, int host_fd, std::uint64_t base_offset) {
    const std::uint64_t page = vm_page_size;
    for (std::uint64_t p = lo & ~(page - 1); p < hi; p += page) {
        const std::uint64_t a = std::max(lo, p), b = std::min(hi, p + page);
        const int prot = inspect(p, p + page).protection & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE);
        const bool temp = (prot & VM_PROT_WRITE) == 0;
        if (temp && ::vm_protect(::mach_task_self(), static_cast<vm_address_t>(p), page, FALSE,
                                 prot | VM_PROT_WRITE) != KERN_SUCCESS) {
            return -linux_errno::enomem;
        }
        std::size_t done = 0;
        while (done < b - a) {
            const ssize_t got = ::pread(host_fd, as_pointer<char>(a) + done, static_cast<std::size_t>(b - a - done),
                                        static_cast<off_t>(base_offset + (a - lo) + done));
            if (got <= 0) break;
            done += static_cast<std::size_t>(got);
        }
        std::memset(as_pointer<char>(a) + done, 0, static_cast<std::size_t>(b - a) - done);  // zero past EOF, as mmap
        if (temp) ::vm_protect(::mach_task_self(), static_cast<vm_address_t>(p), page, FALSE, prot);
    }
    return 0;
}

/// Places an anonymous MAP_FIXED / MAP_FIXED_NOREPLACE (guest_fd < 0) or a MAP_PRIVATE FILE one that does not cover
/// whole host pages. guest_fd / host_fd / file_offset describe the file (the slice is copied in and recorded as a file
/// mapping); for anon they are -1 / -1 / 0. Returns the guest address or -errno. Under memory_lock.
long place_subpage(std::uint64_t address, std::uint64_t length, int protection, bool noreplace, int guest_fd,
                   int host_fd, std::uint64_t file_offset) {
    const std::uint64_t page = vm_page_size;
    if (protection & PROT_EXEC) return -linux_errno::einval;  // W^X (ADR-0002): EXEC is never combined into a host page
    if (length == 0 || address + length < address) return -linux_errno::einval;
    const std::uint64_t end = address + length;
    // Pre-pass before any change (so a refusal leaves the whole range untouched): a partial piece in a LIVE host page
    // is placed by memset in place, which an executable page (the write window would drop a code neighbour's EXECUTE)
    // and a shared page (the memset would write into the file / shared object, not a private copy as Linux gives)
    // cannot take -- refuse both (EINVAL, logged once). A whole-page or free-page slice is a clean fresh mapping.
    for (std::uint64_t p = address & ~(page - 1); p < end; p += page) {
        const std::uint64_t lo = std::max(address, p), hi = std::min(end, p + page);
        if (lo == p && hi == p + page) continue;  // a whole-page slice: a clean MAP_FIXED replace, no neighbour
        vm_address_t query = static_cast<vm_address_t>(p);
        vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_short_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        if (::vm_region_recurse_64(::mach_task_self(), &query, &size, &depth,
                                   reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS ||
            query > p) {
            continue;  // the host page is free: the placement maps it fresh
        }
        if (info.protection & VM_PROT_EXECUTE) {
            static const char line[] = "E/apkrt: sub-page map refused into an executable host page\n";
            log_once(subpage_exec_refused_logged, line, sizeof line - 1);
            return -linux_errno::einval;
        }
        if (info.inheritance == VM_INHERIT_SHARE || shared_mapping_overlaps(p, p + page)) {
            static const char line[] = "E/apkrt: sub-page map refused into a shared host page\n";
            log_once(subpage_shared_refused_logged, line, sizeof line - 1);
            return -linux_errno::einval;
        }
    }
    if (noreplace && !subpage_range_free(address, end)) return -linux_errno::eexist;
    const int rw = protection & (PROT_READ | PROT_WRITE);
    for (std::uint64_t p = address & ~(page - 1); p < end; p += page) {
        const std::uint64_t lo = std::max(address, p), hi = std::min(end, p + page);
        if ((lo == p && hi == p + page) || !inspect(p, p + page).mapped) {  // whole page, or a free page: map it fresh
            if (::mmap(as_pointer<void>(p), page, rw, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED) {
                return -to_linux_errno(errno);
            }
            proc::unmap(p, p + page);
            forget_shared(p, p + page);
            forget_offset(p, p + page);
            forget_partial(p, p + page);
            // A partial piece of a page that was free over-maps the rest of the page: mark that remainder unmapped so
            // the records show only the guest's piece as mapped (NOREPLACE and a later unmap see the rest free).
            if (lo != p || hi != p + page) {
                const std::uint32_t remainder = full_sub_mask() & ~sub_mask(p, lo, hi);
                if (remainder != 0) partial_pages.push_back({.base = p, .unmapped = remainder});
            }
        } else {  // a neighbour keeps the host page alive: place the piece inside it
            if (const long error = widen_page_protection(p, rw); error != 0) return error;
            if (guest_fd < 0) {  // a file piece is filled by copy_file_slice below instead of zeroed
                if (const long error = zero_anon(lo, hi); error != 0) return error;  // byte-precise, keeps neighbours
            }
            proc::unmap(lo, hi);  // clear any old record; the piece becomes the guest's anon (or file, below) mapping
            forget_shared(lo, hi);
            forget_offset(lo, hi);
            clear_partial_bits(p, lo, hi);  // the piece is live again
        }
        if (guest_fd >= 0) {  // a MAP_PRIVATE file piece: copy the file's bytes over the (present) slice, record it
            if (const long error = copy_file_slice(lo, hi, host_fd, file_offset + (lo - address)); error != 0) {
                return error;
            }
            proc::map_file(lo, hi, guest_fd, file_offset + (lo - address), false);
        }
    }
    return static_cast<long>(address);
}

}  // namespace

long sys_msync(std::uint64_t address, std::uint64_t length, int flags) {
    // include/uapi/asm-generic/mman-common.h; Darwin's MS_SYNC is 0x10, its MS_ASYNC and MS_INVALIDATE are Linux's.
    constexpr int linux_async = 1, linux_invalidate = 2, linux_sync = 4;
    if ((flags & ~(linux_async | linux_invalidate | linux_sync)) != 0 ||
        ((flags & linux_async) != 0 && (flags & linux_sync) != 0)) {
        return -linux_errno::einval;
    }
    int host_flags = flags & (linux_async | linux_invalidate);
    if ((flags & linux_sync) != 0) host_flags |= MS_SYNC;
    if ((flags & (linux_async | linux_sync)) == 0) host_flags |= MS_ASYNC;  // Linux accepts neither; Darwin wants one
    if (length == 0) return 0;
    const std::lock_guard lock(memory_lock);
    // An emulated 4 KiB-offset file mapping: act on the real host range, whose start is on a host page. Only a mapping
    // we did not shift must meet Linux's page-alignment rule.
    const HostRange host = to_host_range(address, length);
    if (host.address == address && (address & (static_cast<std::uint64_t>(::getpagesize()) - 1)) != 0) {
        return -linux_errno::einval;
    }
    // Linux answers ENOMEM for a range with a hole, also before it syncs the part that is mapped.
    if (!inspect(host.address, host.address + host.length).mapped) return -linux_errno::enomem;
    return result_or_error(::msync(as_pointer<void>(host.address), host.length, host_flags));
}

// --- Residency and locks (mm/mincore.c, mm/mlock.c) ------------------------------------------------------------

/// mincore on Darwin's, whose byte has MINCORE_INCORE in bit 0 as Linux's has, but which answers 0 for a range not
/// mapped or a start not on a page: those checks are made here first, as msync makes them.
long sys_mincore(std::uint64_t address, std::uint64_t length, std::uint64_t vector) {
    const std::uint64_t page = vm_page_size;
    const std::lock_guard lock(memory_lock);
    const HostRange host = to_host_range(address, length);
    if (host.address == address && (address & (page - 1)) != 0) return -linux_errno::einval;
    if (length > ~std::uint64_t{0} - address) return -linux_errno::enomem;  // access_ok
    if (length == 0) return 0;
    if (!inspect(host.address, host.address + host.length).mapped) return -linux_errno::enomem;
    const std::uint64_t pages = (length + page - 1) / page;
    std::vector<char> host_vector((host.length + page - 1) / page + 1, 0);
    if (::mincore(as_pointer<void>(host.address), host.length, host_vector.data()) != 0) {
        return -to_linux_errno(errno);
    }
    std::vector<unsigned char> resident(pages);
    for (std::uint64_t index = 0; index < pages; ++index) resident[index] = host_vector[index] & 1;
    if (!memory::copy_checked(vector, reinterpret_cast<std::uint64_t>(resident.data()), pages)) {
        return -linux_errno::efault;
    }
    return 0;
}

/// mlock and mlock2 (do_mlock): MLOCK_ONFAULT the only flag; EPERM while RLIMIT_MEMLOCK is 0; the range rounded out
/// to whole pages, and ENOMEM when it is not all mapped or when what would be locked then exceeds RLIMIT_MEMLOCK (an
/// app has no CAP_IPC_LOCK). iOS has no swap, so a page stays resident without a host lock, which would wire memory
/// against the system's limits.
long sys_mlock(std::uint64_t address, std::uint64_t length, int flags) {
    constexpr int mlock_onfault = 1;
    if ((flags & ~mlock_onfault) != 0) return -linux_errno::einval;
    const std::uint64_t limit = memlock_limit();
    if (limit == 0) return -linux_errno::eperm;  // can_do_mlock
    const std::uint64_t page = vm_page_size;
    const std::uint64_t begin = address & ~(page - 1);
    if (length > ~std::uint64_t{0} - address - page) return -linux_errno::enomem;
    const std::uint64_t end = (address + length + page - 1) & ~(page - 1);
    if (end == begin) return 0;
    const std::lock_guard lock(memory_lock);
    if (locked_total() + (end - begin) - locked_within(begin, end) > limit) return -linux_errno::enomem;
    if (!inspect(begin, end).mapped) return -linux_errno::enomem;
    add_locked(begin, end);
    return 0;
}

long sys_munlock(std::uint64_t address, std::uint64_t length) {
    const std::uint64_t page = vm_page_size;
    const std::uint64_t begin = address & ~(page - 1);
    if (length > ~std::uint64_t{0} - address - page) return -linux_errno::enomem;
    const std::uint64_t end = (address + length + page - 1) & ~(page - 1);
    if (end == begin) return 0;
    const std::lock_guard lock(memory_lock);
    if (!inspect(begin, end).mapped) return -linux_errno::enomem;
    forget_locked(begin, end);
    return 0;
}

/// mlockall: MCL_CURRENT locks everything mapped, which for an app always exceeds RLIMIT_MEMLOCK (64 KiB at most: an
/// app cannot raise it), so Linux refuses it with ENOMEM; MCL_FUTURE alone succeeds. Later mappings are not counted
/// as locked here, where Linux would lock and count them.
long sys_mlockall(int flags) {
    constexpr int mcl_current = 1, mcl_future = 2, mcl_onfault = 4;
    if (flags == 0 || (flags & ~(mcl_current | mcl_future | mcl_onfault)) != 0 || flags == mcl_onfault) {
        return -linux_errno::einval;
    }
    if (memlock_limit() == 0) return -linux_errno::eperm;
    return (flags & mcl_current) != 0 ? -linux_errno::enomem : 0;
}

long sys_munlockall() {
    const std::lock_guard lock(memory_lock);
    locked_ranges.clear();
    return 0;
}

long sys_madvise(std::uint64_t address, std::uint64_t length, int advice) {
    // An emulated 4 KiB-offset file mapping: advise the real host range (its guest address is not on a host page). The
    // scoped lock is released before the advice cases take memory_lock of their own.
    {
        const std::lock_guard lock(memory_lock);
        const HostRange host = to_host_range(address, length);
        address = host.address;
        length = host.length;
    }
    void *const start = as_pointer<void>(address);
    switch (advice) {
        case linux_madv::normal:
        case 1:  // MADV_RANDOM
        case 2:  // MADV_SEQUENTIAL
        case linux_madv::willneed:
            return result_or_error(::madvise(start, length, advice));

        case linux_madv::dontneed: {
            // Linux frees the range: private anonymous pages read back as zero (allocators like Scudo rely on it), a
            // private file's copies drop, and the footprint falls. Darwin's MADV_ZERO and MADV_DONTNEED both keep the
            // pages in phys_footprint, so dont_need replaces private anonymous host pages with fresh ones instead.
            const std::lock_guard lock(memory_lock);
            return dont_need(address, address + length);
        }

        case linux_madv::free: {
            // Contents undefined until written again, on both systems.
            const std::lock_guard lock(memory_lock);
            return result_or_error(::madvise(start, length, MADV_FREE));
        }

        case linux_madv::dontfork:
        case linux_madv::dofork:
        case linux_madv::wipeonfork:
        case linux_madv::keeponfork:
            // Only matter for fork, and iOS has no fork (F11).
        case linux_madv::mergeable:
        case linux_madv::unmergeable:
        case linux_madv::hugepage:
        case linux_madv::nohugepage:
        case linux_madv::dontdump:
        case linux_madv::dodump:
        case linux_madv::cold:
        case linux_madv::pageout:
        case linux_madv::populate_read:
        case linux_madv::populate_write:
            // Advice about sharing, huge pages, core dumps and paging: nothing Darwin offers or a
            // program can observe beyond timing.
            return 0;

        default:
            return -linux_errno::einval;  // MADV_REMOVE, MADV_HWPOISON and the like
    }
}

namespace memory {

bool copy_checked(std::uint64_t target, std::uint64_t source, std::uint64_t length) {
    if (length == 0) return true;
    vm_size_t copied = 0;
    return ::vm_read_overwrite(::mach_task_self(), static_cast<vm_address_t>(source), static_cast<vm_size_t>(length),
                               static_cast<vm_address_t>(target), &copied) == KERN_SUCCESS && copied == length;
}

}  // namespace memory

long sys_process_vm_readv(int pid, std::uint64_t local_address, std::uint64_t local_count,
                          std::uint64_t remote_address, std::uint64_t remote_count, std::uint64_t flags) {
    constexpr std::uint64_t iov_max = 1024;  // UIO_MAXIOV
    if (flags != 0 || local_count > iov_max || remote_count > iov_max) return -linux_errno::einval;
    if (pid != ::getpid()) return -linux_errno::esrch;
    // The vectors are read one element at a time: no allocation, little stack, as in a crash handler's unwinder.
    struct Iovec {
        std::uint64_t base = 0, length = 0;
    } local, remote;
    const auto read_element = [](Iovec &element, std::uint64_t vector, std::uint64_t index) {
        return memory::copy_checked(reinterpret_cast<std::uint64_t>(&element), vector + index * sizeof element,
                                    sizeof element);
    };
    std::uint64_t local_index = 0, used = 0, total = 0;
    const auto failed = [&] { return total > 0 ? static_cast<long>(total) : -linux_errno::efault; };
    for (std::uint64_t remote_index = 0; remote_index < remote_count; ++remote_index) {
        if (!read_element(remote, remote_address, remote_index)) return failed();
        std::uint64_t done = 0;
        while (done < remote.length) {
            if (used == local.length) {
                if (local_index == local_count) return static_cast<long>(total + done);  // no room left
                if (!read_element(local, local_address, local_index++)) return failed();
                used = 0;
                continue;
            }
            const std::uint64_t chunk = std::min(remote.length - done, local.length - used);
            if (!memory::copy_checked(local.base + used, remote.base + done, chunk)) return failed();  // never split
            done += chunk;
            used += chunk;
        }
        total += done;
    }
    return static_cast<long>(total);
}

}  // namespace apkrt::sys
