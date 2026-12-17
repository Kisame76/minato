// The files of /proc and /sys that the runtime writes for the guest (ADR-0033, decision 8): what bionic,
// ART and apps read there about the process and the device. Each opens as a regular file that holds what
// Linux would show at that moment; the links of /proc/self/fd name what the guest's descriptors refer to.
// /proc/self/maps and smaps name the main stack, the guest's ELF objects and the files it maps; /proc/self/map_files
// lists those files' mappings as links, the one folder of /proc the runtime lists itself.
// Also /linkerconfig/apex.libraries.config.txt, which linkerconfig writes at boot on Android (ADR-0033 e2b3).
#pragma once

#include <pthread.h>
#include <sys/uio.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace apkrt::descriptors {
class Description;
}

namespace apkrt::proc {

/// The main thread's stack, [low, high), and the stack pointer the program started with:
/// /proc/self/maps names that range [stack], and the startstack field of /proc/self/stat points into
/// it, which is where bionic's pthread_getattr_np looks for the main thread's stack.
void set_main_stack(std::uint64_t low, std::uint64_t high, std::uint64_t start);

/// The guest's umask call set `mask`: /proc/self/status's Umask from then on (the host's umask is the guest's, but
/// Darwin reads it only by setting it).
void set_umask(std::uint32_t mask);

/// The program's main thread, whose name /proc/self/stat shows. Until the thread names itself, its
/// name is `program`, the name of the program's file, as Linux's exec sets it.
void set_main_thread(pthread_t thread, std::string_view program);

/// The program's file, as /proc/self/exe names it: `path`, its start's argv[0], from the working directory when it
/// is relative, as Linux's exec resolves the file it runs.
void set_executable(std::string_view path);

/// A file the guest maps with sys_mmap through its descriptor `fd`, at [begin, end) from file offset `offset`:
/// /proc/self/maps and smaps name that range by the file's guest path, with its device and inode, as Linux shows
/// a file's mapping, until an unmap, a mapping over it or mremap changes the range. A `shared` one (MAP_SHARED)
/// shows "s" where a private one shows "p" (VM_MAYSHARE).
void map_file(std::uint64_t begin, std::uint64_t end, int fd, std::uint64_t offset, bool shared = false);

/// [begin, end) is unmapped, or another mapping replaces it: the names of files there go.
void unmap(std::uint64_t begin, std::uint64_t end);

/// Whether any file mapping map_file recorded overlaps [begin, end): the runtime's own record of what is file-backed,
/// which sys_madvise's MADV_DONTNEED trusts over the host VM's view (a written MAP_PRIVATE file gets an anonymous
/// shadow, so the host reports no pager there).
bool range_is_file_backed(std::uint64_t begin, std::uint64_t end);

/// A file mapping map_file recorded: its range, the file offset at `begin`, the guest path to reopen it by, and the
/// device and inode it had then. What sys_madvise's MADV_DONTNEED needs to re-map a written MAP_PRIVATE file to the
/// file's bytes (Linux drops the copies), and to tell that the reopened path is still the same file.
struct MappedFile {
    std::uint64_t begin = 0, end = 0, offset = 0;
    std::string path;
    std::uint32_t major = 0, minor = 0;
    std::uint64_t inode = 0;
};

/// The file mapping map_file recorded that covers `address`, or nullopt. Records never overlap -- map_file forgets the
/// range before it inserts, and sys_mmap unmaps a range before it records one over it -- so at most one covers an
/// address. Under the proc mutex.
std::optional<MappedFile> file_mapping_at(std::uint64_t address);

/// mremap moved [from, from + old_length) to `to` with `new_length`: the names go with the pages they name, the
/// part past `new_length` loses its names, and what lay at the target before is replaced.
void remap(std::uint64_t from, std::uint64_t old_length, std::uint64_t to, std::uint64_t new_length);

/// openat of `path`, an absolute guest path in normal form: for a file the runtime writes, the guest's
/// new descriptor or -errno; nullopt for every other path. A thread's comm, stat and status (/proc/self/comm,
/// /proc/self/task/<tid>/...) are served for every living guest thread; its comm opens for writing too, but
/// /proc/self/comm only while the process is dumpable (root's 0644 else, as stat_entry has it). The files only the
/// process's ptrace check opens (environ, auxv, mem and the like) answer EACCES while it is not dumpable, as their
/// owner is root; once it is, environ and auxv open with what Linux's environ_read and auxv_read give.
/// /proc/self/map_files opens as a folder listed_entries() lists; one of its links answers EPERM, as following it does
/// on Linux without CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE (ELOOP with O_NOFOLLOW; O_PATH | O_NOFOLLOW, which opens
/// the link itself on Linux, is not served).
/// /dev/__properties__'s files open for reading (properties.h); the folder itself only with O_PATH, as an app may not
/// read it (EACCES; EISDIR for writing). tracefs's trace_marker opens for writing only (EACCES for reading, its mode
/// 0222), and a write answers EBADF, as tracing_mark_write does while the ring buffer is off (atrace.rc writes
/// tracing_on 0 at boot); the folder /sys/kernel/tracing opens only with O_PATH (an app has search, no read).
std::optional<long> open(std::string_view path, int linux_flags);

/// The guest's new descriptor of one of Android's empty folders (vfs.h is_empty_folder) at `path`, a guest path in
/// normal form: it lists "." and ".." as a folder of /proc does (listed_entries), and fstat answers what stat answers
/// for the path (descriptors.h implied_directory); EISDIR for an open with a write mode.
long open_empty_folder(std::string path, int linux_flags);

/// An entry of a folder of /proc that the runtime lists itself, as getdents64 gives it: name, DT_* type and inode.
struct ListedEntry {
    std::string name;
    unsigned char type = 0;
    std::uint64_t inode = 0;
};

/// For a folder of /proc that open() listed itself, at its open (/proc, the process's folder, its task, a thread's
/// task/<tid>, and map_files with the mappings at that moment, as Linux's readdir lists them), or at the first call
/// (fd and fdinfo, with the numbers open then): its entries, "." and ".." first; nullptr for every other description.
/// getdents64 reads them from the description's stream_position (under its stream_mutex), which lseek sets.
const std::vector<ListedEntry> *listed_entries(const descriptors::Description &description);

/// write or writev of `count` pieces to `description`: for a comm file open() opened, Linux's comm_write, which
/// renames the thread (at most 15 bytes of each piece, the whole piece counted), EBADF when it was opened read-only,
/// ESRCH once the thread is gone; nullopt for every other description.
std::optional<long> write_comm(descriptors::Description &description, const iovec *vectors, int count);

/// The access mode (O_RDONLY, O_WRONLY or O_RDWR) the guest opened `description` with when its host descriptor's
/// differs, for F_GETFL and the link in /proc/self/fd: O_WRONLY for tracefs's trace_marker (open), whose host
/// descriptor is read-only so that writes fail as Linux's do; nullopt for every other description.
std::optional<int> guest_access(const descriptors::Description &description);

/// readlinkat of `path`, an absolute guest path in normal form: for a link of /proc, the length of
/// the target written to `buffer`, cut at `size` and not terminated, as readlink writes it, or -errno;
/// nullopt for every other path.
std::optional<long> read_link(std::string_view path, char *buffer, std::size_t size);

/// The descriptor that `path`, an absolute guest path in normal form, names as /proc/self/fd/<n> or /proc/<pid>/fd/<n>;
/// nullopt for every other path.
std::optional<int> descriptor_entry(std::string_view path);

/// The process's dumpable flag, which prctl's PR_GET_DUMPABLE gives and PR_SET_DUMPABLE sets (Linux's get_dumpable
/// of the mm): 0 at the start, as zygote leaves an app's process (SpecializeCommon), 1 once ActivityThread finds the
/// app debuggable or profileable by the shell, as zygote's EnableDebugger and PROFILE_FROM_SHELL set it. It decides
/// who owns the process's entries of /proc (stat_entry, task_dump_owner). set_dumpable takes 0 or 1.
int dumpable();
void set_dumpable(int value);

/// The program's name as bionic's getprogname() gives it, which syslog() takes as its tag when the app named none:
/// the first string of the argument block as it is now (argv[0], which setArgv0 rewrites to the process's name as
/// zygote does; /proc/self/cmdline's first string); empty before the start's stack is known.
std::string program_name();

/// For access() and stat()/lstat(): what Android 15 shows for a path under /proc that the runtime serves (the
/// names open() and read_link() serve) or one of the directories /proc, /proc/self and /proc/self/task -- its
/// file type, permission bits, link count and owner, and what access grants the process. `absent` marks a /proc
/// path the runtime does not serve, which access and stat answer with ENOENT, so those names behave as they do for
/// open(). `follow` is false for lstat and true for stat: /proc/self is a symlink by lstat and the process directory
/// by stat. Nullopt for another path outside /proc, which the host file system answers; also for a followed
/// symlink (exe, cwd, root, fd/<n>), whose target the host resolves and which only lstat names here. `refused` marks
/// a link of /proc/self/map_files followed, which only a process with CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE may
/// follow: EPERM.
///
/// The owner is Linux 6.6's task_dump_owner (fs/proc/base.c) for the process's own entries: the app's uid while the
/// process is dumpable, root's else, but a folder of mode exactly 0555 (the process's folder, task, task/<tid>) is the
/// app's either way. /proc, its files of the system and the link /proc/self are root's always (root.c, self.c).
/// `granted` is what generic_permission gives the app uid on that owner (the owner's bits, else the others'), with
/// the process's exceptions: its threads' task/<tid>/comm reads and writes for it whoever owns it
/// (proc_tid_comm_permission; /proc/<pid>/comm has none), and map_files lets it in (proc_fd_permission). [verified:
/// proc-owner-test on the emulator, 2026-12-09, for a release, a debuggable and a shell-profileable app]
///
/// Outside /proc it names what the runtime serves elsewhere as Android 15 shows it to an app: the folder
/// /dev/__properties__ (0711, root's) and its files (0444, root's, tmpfs's sizes: `tmpfs`), and tracefs's folder
/// /sys/kernel/tracing (0755, root's, group readtracefs), which an app may stat and search, and its trace_marker,
/// which it may write but not stat (`hidden`), as it may not stat logd's write socket /dev/socket/logdw.
struct StatEntry {
    enum class Type { absent, regular, directory, symlink, refused };
    Type type = Type::absent;
    std::uint32_t mode = 0;  // the permission bits; the type bits come from `type`
    std::uint32_t nlink = 1;
    std::int64_t size = 0;      // procfs gives 0, a link of map_files 64
    bool own = false;           // the app's uid and gid own it, else root's
    std::uint32_t granted = 0;  // the R, W and X bits (4, 2, 1) access grants the process
    // SELinux gives an app no getattr on it: stat, lstat and fstat answer EACCES; access still answers by `granted`.
    bool hidden = false;
    bool tmpfs = false;  // on tmpfs: a block size of a page and blocks for its size, not procfs's
    std::uint32_t gid = 0;  // the group of an entry the app does not own: root's, tracefs's readtracefs (3012)
    // Its device in Linux's encoding and its inode, which stat, fstat and the lines of /proc/self/maps that map it give
    // alike: those of /dev/__properties__'s files; 0 for the others.
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
};
std::optional<StatEntry> stat_entry(std::string_view path, bool follow);

/// The guest path a served link of /proc/self (or /proc/<pid>) points to, for a stat or access that follows it:
/// exe -> the executable, cwd -> the working directory, root -> "/". Nullopt for fd/<n> (use descriptor_entry
/// and fstat the descriptor) and for every path that is not one of exe, cwd, root.
std::optional<std::string> symlink_path(std::string_view path);

/// sysinfo(2): Linux's struct sysinfo at `address`, with the memory /proc/meminfo shows. 0, or -EFAULT for NULL.
long sysinfo(std::uint64_t address);

/// Where the file pages of a LOAD segment end that /proc/self/maps names by its library, as Android's linker maps them
/// (linker_phdr.cpp LoadSegments): file_length = p_offset - page_start(p_offset) + p_filesz bytes of the file from the
/// segment's first page `begin`, up to the page they end in. With none (a .bss-only segment starting on its page),
/// `begin`: no file page. `granule`: the page size the library is laid out for.
std::uint64_t segment_file_end(std::uint64_t offset, std::uint64_t file_size, std::uint64_t begin,
                               std::uint64_t granule);

}  // namespace apkrt::proc
