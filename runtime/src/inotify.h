// inotify (Linux's fs/notify/inotify): the app's watches on its files and folders, and the events the syscall layer
// raises for the app's own file operations, with the masks and in the order Linux's fsnotify gives them. The events are
// made where the operations are (sys_files.cpp), not taken from kqueue, whose vnode filter names no entry and has no
// open, access or close. What no syscall of this process changes is not seen; on Android no other app may change an
// app's own folders either.
#pragma once

#include "descriptors.h"

#include <sys/stat.h>
#include <sys/uio.h>

#include <cstdint>
#include <optional>
#include <string_view>

namespace apkrt::inotify {

// The bits of include/uapi/linux/inotify.h.
constexpr std::uint32_t in_access = 0x1, in_modify = 0x2, in_attrib = 0x4, in_close_write = 0x8,
                        in_close_nowrite = 0x10, in_open = 0x20, in_moved_from = 0x40, in_moved_to = 0x80,
                        in_create = 0x100, in_delete = 0x200, in_delete_self = 0x400, in_move_self = 0x800,
                        in_q_overflow = 0x4000, in_ignored = 0x8000, in_onlydir = 0x01000000,
                        in_dont_follow = 0x02000000, in_excl_unlink = 0x04000000, in_mask_create = 0x10000000,
                        in_mask_add = 0x20000000, in_isdir = 0x40000000, in_oneshot = 0x80000000;
constexpr std::uint32_t in_all_events = 0xfff;

/// What a watch is on, as Linux's are on an inode: a file's or folder's device and inode number.
struct Node {
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    bool directory = false;
};
Node node_of(const struct stat &status);

/// Whether a watch exists: while none does, this relaxed load is all the hooks cost.
bool active();

/// The event `mask` on `self`'s own watches and, with `name`, on the watches of its folder `parent`, as fsnotify and
/// fsnotify_parent raise it. IN_ISDIR comes with it for a folder.
void notify(std::uint32_t mask, const std::optional<Node> &self, const std::optional<Node> &parent,
            std::string_view name, std::uint32_t cookie = 0);

/// The event of an operation on an open file (read, write, close, ...): on its own watches, and with its name on the
/// watches of the folder it was opened in when it was opened while a watch existed (descriptors.h notify_*). While no
/// watch on either wants it, it costs a few loads: the description keeps a verdict that holds until a watch is made,
/// changed or ended anywhere (descriptors.h notify_verdict); the lock, and an fstat, come only then.
void notify_open_file(std::uint32_t mask, descriptors::Description &file);

/// How many calls of notify_open_file took the lock so far: the tests of its hot path count them.
std::uint64_t locked_calls();

/// A fresh cookie for a rename's IN_MOVED_FROM and IN_MOVED_TO.
std::uint32_t next_cookie();

/// `self` is gone, its last link removed and no description of it open: IN_DELETE_SELF and IN_IGNORED, and its
/// watches end, as when Linux evicts the inode.
void gone(const Node &self);

/// Whether a description of `self` that was opened while a watch existed is open: an unlinked file is gone only
/// at its last close.
bool open_now(const Node &self);

/// A description opened while a watch existed: counted until its last close (descriptors.cpp calls closed).
void opened(descriptors::Description &file, const Node &self, const std::optional<Node> &parent, std::string_view name,
            bool writes);

/// An O_PATH description opened while a watch existed: none of its calls raises an event, its close neither.
void opened_quietly(descriptors::Description &file);

/// The last close of `file`, before its host descriptor goes: IN_CLOSE_WRITE or IN_CLOSE_NOWRITE, and, for a file
/// with no link left and no other description open, IN_DELETE_SELF and IN_IGNORED.
void closed(descriptors::Description &file);

// --- The syscalls. inotify_add_watch's path is resolved by sys_files.cpp between check_add and add_watch. ---

long init1(int flags);
/// inotify_add_watch's checks before the path, in Linux's order: the mask (EINVAL), the descriptor (EBADF, EINVAL).
long check_add(int fd, std::uint32_t mask);
long add_watch(int fd, const Node &target, std::uint32_t mask);
long rm_watch(int fd, int wd);
/// read and readv of an instance: whole events, EINVAL when the first does not fit, EAGAIN or a wait when there is
/// none.
long read(descriptors::Description &instance, const iovec *vectors, int count);
/// FIONREAD: the bytes of the queued events.
long queued_bytes(descriptors::Description &instance);
/// POLLIN: whether an event is queued.
bool readable(descriptors::Description &instance);

}  // namespace apkrt::inotify
