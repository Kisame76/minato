// The guest's file system (ARCHITECTURE.md 4.5): a table of mounts that puts host directories and
// files under Android paths, and the guest's working directory. Guest paths outside every mount do
// not exist for the guest. The file syscalls (sys_files.cpp) resolve every path through here.
#pragma once

#include <sys/types.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace apkrt::vfs {

/// Linux's PATH_MAX: a guest path of this many bytes or more, with its NUL past them, is ENAMETOOLONG (getname).
constexpr std::size_t path_max = 4096;

/// The normal form of an absolute guest path, as the Linux kernel resolves it without symlinks: no
/// "." or ".." components, no repeated or trailing slashes. ".." of the root is the root.
std::string normalize(std::string_view absolute_path);

/// `path` in normal form; a relative path is taken relative to `base`, an absolute guest path. The guest's links
/// (link_target) are followed where the walk meets them, as Linux's are, the last one only when `follow_last`; a
/// link with "/" or "." after it is not the last.
std::string absolute(std::string_view path, std::string_view base, bool follow_last = true);

/// The text of the link at guest path `guest`, in normal form, or nullopt when it is none.
std::optional<std::string> link_target(std::string_view guest);

/// Guest paths at and below `guest` are the host path `host`, a directory or a file. The deepest
/// mount covering a path wins; mounting the same guest path again replaces the earlier mount.
void mount(std::string_view guest, std::string_view host);

/// Back to the start: only the devices every Linux system has (/dev/null, /dev/zero, /dev/random,
/// /dev/urandom, backed by the host's), the root as the working directory, and no shown identity.
void reset();

/// A live mount of the host directory `host` under the guest path `guest` while the guest runs (ADR-0057):
/// unlike mount() it opens `host` now, following no symlink at its last component, and keeps that folder, so
/// the guest reaches only what lies truly below it (locate's RESOLVE_BENEATH). It gets an id > 0 for
/// unmount(). Refused with a negative errno: -EINVAL for a non-absolute path or the root, -EEXIST when `guest`
/// equals or lies above an existing mount, -EACCES when it does not lie below an existing mounted folder (the
/// app's storage), or the open's errno (-ELOOP for a symlink, -ENOTDIR, -ENOENT, ...). Thread-safe against the
/// path lookups and the other mount calls.
int mount_live(std::string_view guest, std::string_view host);

/// Removes the live mount with `id` (from mount_live) from the guest's view: 0, or -EINVAL for an unknown id.
/// Its folder stays open until reset(), so an fd a guest thread took from a locate() just before cannot be
/// reused under it.
int unmount(int id);

/// The host path of a guest path in normal form, or nullopt when no mount covers it.
std::optional<std::string> host_path(std::string_view guest);

/// host_path without the missing-library hook (set_missing_library_hook): what a mount holds at `guest` now, so that
/// a look at a library's name writes no library file.
std::optional<std::string> present_host_path(std::string_view guest);

/// A host file's device and inode, as the host's stat gives them.
struct Identity {
    dev_t device = 0;
    ino_t inode = 0;
    friend bool operator==(const Identity &, const Identity &) = default;
};

/// Has the guest see the host file `file` as `shown` wherever it sees a device and an inode: stat, fstat, a folder's
/// listing and /proc/self/maps. dl.cpp's library files, which it writes from a library's container when the guest
/// first names one, show the container's, which maps gives the library's lines from the start, so that a line and the
/// file at its name agree as on Android. Kept until reset().
void show_identity(Identity file, Identity shown);

/// The device and inode the guest sees for the host file `file`: those show_identity gave it, else its own.
Identity shown_identity(Identity file);

/// Whether some mount or guest link lies strictly below `guest` (in normal form), so the guest sees `guest` as a
/// directory even though no mount covers it: the parent directories of the app's storage mounts and links, such as
/// /storage/emulated/0 and /storage/self (over the link /storage/self/primary), which Android has as real
/// directories. stat/lstat synthesise a directory for such a path (sys_files.cpp), so a path walk and canonicalization
/// reach the storage below. One of Android's empty folders (is_empty_folder) and its parents count as well.
bool is_implied_directory(std::string_view guest);

/// Whether `guest` (in normal form) is one of the folders of Android 15 that the guest sees as empty folders where no
/// host folder lies: the default namespace's library folders /system/lib64 and /system_ext/lib64, which linker64 gives
/// libcore as java.library.path and which DexPathList keeps only as folders that exist [verified: split-walk-test on
/// the emulator, 2026-12-15]. Unless the mount that covers such a folder has a host entry at its path, locate() finds
/// nothing at or below it but deeper mounts, as below a mount whose host path is not there; stat then synthesises the
/// folder (is_implied_directory), and an open lists only "." and ".." (sys_files.cpp). The libraries Android keeps
/// there are the library directories' files, which the missing-library hook mounts by their paths.
bool is_empty_folder(std::string_view guest);

/// A fresh descriptor (a dup, taken under the mount lock) of some directory mount strictly below `guest`, for a statfs
/// of such a parent directory (its file system is the one the storage below it lives on); nullopt when none below it
/// is a directory. The caller owns it and must close it: it is a dup rather than the mount's own fd so that an unmount
/// or replace closing that fd, and a reuse of its number, cannot make the caller's fstatfs answer for another file
/// system between this call and the read.
std::optional<int> a_mount_folder_below(std::string_view guest);

/// A name the mounts below a folder put directly below it (names_below).
struct NameBelow {
    std::string name;
    bool mounted = false;  // a mount's own path, whose host path is `host`; else the first folder on the way to one
    std::string host;
};

/// The names directly below `guest` (in normal form) that the mounts strictly below it put there, each once, sorted by
/// name: a mount directly below it by its name, a deeper one by the first folder of its path. A listing of a host
/// folder adds those its host folder lacks (sys_files.cpp), as Android 15 lists them: the Java start's code folder
/// holds only lib/ on the host, while base.apk, the split APKs and oat/ are mounts there (GuestStart).
std::vector<NameBelow> names_below(std::string_view guest);

/// Where a guest path lies for a host call (ADR-0052): below `folder`, a descriptor of its mounted folder, which the
/// mount table keeps open; `path` is relative to it, "." for the folder itself. Host calls start at `folder` with
/// Darwin's RESOLVE_BENEATH, so that no link and no ".." leads out of the mount. A mounted file, such as a device, has
/// no folder: `folder` is AT_FDCWD and `path` its host path from the table, which host calls take as it is, since
/// iOS's sandbox lets an app open /dev/urandom but not read /dev. Nothing lies below a file: `below_a_file` then.
struct Location {
    int folder = -1;
    std::string path;
    bool below_a_file = false;
};

/// The Location of a guest path in normal form; nullopt when no mount covers it or its host folder is not there, or
/// when it lies at or below one of Android's empty folders (is_empty_folder) that its mount's host folder lacks.
std::optional<Location> locate(std::string_view guest);

/// The guest path of a host path below a mount, the reverse of host_path, or nullopt.
std::optional<std::string> guest_path(std::string_view host);

/// The mount a guest path in normal form lies in, as Linux compares mounts for rename and link (EXDEV): the guest path
/// of the deepest mounted folder over it, where a mounted file or device lies in its folder's mount; nullopt when no
/// mounted folder covers it. A mount whose host path is not there counts as a folder.
std::optional<std::string> mount_point(std::string_view guest);

/// The guest's working directory, an absolute guest path in normal form; "/" at first.
std::string working_directory();
void set_working_directory(std::string_view guest);

/// The hook for a library file the guest names where no mount holds one: dl.cpp's, which mounts the ELF file of the
/// library's container there (loader::elf_file), as Android has its libraries as files at the paths dl_iterate_phdr,
/// dladdr and /proc/self/maps name. locate() and host_path() call it, with no lock held, for a guest path in normal
/// form that ends in ".so" when no mount is at that very path and no host file lies where a mount covers it; a
/// mount() the hook makes there is what the lookup then finds. One hook for the process; nullptr removes it.
void set_missing_library_hook(void (*hook)(std::string_view guest));

}  // namespace apkrt::vfs
