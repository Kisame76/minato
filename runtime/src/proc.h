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
/// /proc/self/task/<tid>/...) are served for every living guest thread; its comm opens for writing too.
/// /proc/self/map_files opens as a folder listed_entries() lists; one of its links answers EPERM, as following it does
/// on Linux without CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE (ELOOP with O_NOFOLLOW; O_PATH | O_NOFOLLOW, which opens
/// the link itself on Linux, is not served).
std::optional<long> open(std::string_view path, int linux_flags);

/// An entry of a folder of /proc that the runtime lists itself, as getdents64 gives it: name, DT_* type and inode.
struct ListedEntry {
    std::string name;
    unsigned char type = 0;
    std::uint64_t inode = 0;
};

/// For a folder of /proc that open() listed itself, at its open (/proc, the process's folder, its task, a thread's
/// task/<tid>, and map_files with the mappings at that moment, as Linux's readdir lists them): its entries, "." and
/// ".." first; nullptr for every other description. getdents64 reads
/// them from the description's stream_position (under its stream_mutex), which lseek sets.
const std::vector<ListedEntry> *listed_entries(const descriptors::Description &description);

/// write or writev of `count` pieces to `description`: for a comm file open() opened, Linux's comm_write, which
/// renames the thread (at most 15 bytes of each piece, the whole piece counted), EBADF when it was opened read-only,
/// ESRCH once the thread is gone; nullopt for every other description.
std::optional<long> write_comm(descriptors::Description &description, const iovec *vectors, int count);

/// readlinkat of `path`, an absolute guest path in normal form: for a link of /proc, the length of
/// the target written to `buffer`, cut at `size` and not terminated, as readlink writes it, or -errno;
/// nullopt for every other path.
std::optional<long> read_link(std::string_view path, char *buffer, std::size_t size);

/// The descriptor that `path`, an absolute guest path in normal form, names as /proc/self/fd/<n> or /proc/<pid>/fd/<n>;
/// nullopt for every other path.
std::optional<int> descriptor_entry(std::string_view path);

/// For access() and stat()/lstat(): what Android 15 shows for a path under /proc that the runtime serves (the
/// names open() and read_link() serve) or one of the directories /proc, /proc/self and /proc/self/task -- its
/// file type, permission bits and link count. `absent` marks a /proc path the runtime does not serve, which
/// access and stat answer with ENOENT, so those names behave as they do for open(). `follow` is false for lstat
/// and true for stat: /proc/self is a symlink by lstat and the process directory by stat. Nullopt for a path
/// that is not under /proc, which the host file system answers; also for a followed symlink (exe, cwd, root,
/// fd/<n>), whose target the host resolves and which only lstat names here. `refused` marks a link of
/// /proc/self/map_files followed, which only a process with CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE may follow:
/// EPERM.
struct StatEntry {
    enum class Type { absent, regular, directory, symlink, refused };
    Type type = Type::absent;
    std::uint32_t mode = 0;  // the permission bits; the type bits come from `type`
    std::uint32_t nlink = 1;
    std::int64_t size = 0;  // procfs gives 0, a link of map_files 64
    // root's rather than the process's (map_files and its links, as Android shows them to an app that is not
    // debuggable: task_dump_owner); the other entries keep ADR-0039's owner, the process
    bool root_owned = false;
};
std::optional<StatEntry> stat_entry(std::string_view path, bool follow);

/// The guest path a served link of /proc/self (or /proc/<pid>) points to, for a stat or access that follows it:
/// exe -> the executable, cwd -> the working directory, root -> "/". Nullopt for fd/<n> (use descriptor_entry
/// and fstat the descriptor) and for every path that is not one of exe, cwd, root.
std::optional<std::string> symlink_path(std::string_view path);

/// sysinfo(2): Linux's struct sysinfo at `address`, with the memory /proc/meminfo shows. 0, or -EFAULT for NULL.
long sysinfo(std::uint64_t address);

}  // namespace apkrt::proc
