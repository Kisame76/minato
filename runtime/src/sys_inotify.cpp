// inotify (inotify.h): instances, their watches and their queues of events, under one lock. An instance is a
// description of its own (Kind::inotify) whose host descriptor is the read end of a pipe that holds bytes exactly while
// events are queued, as an eventfd's does (sys_events.cpp): one byte per event queued, so that a kqueue filter with
// EV_CLEAR (EPOLLET) sees each, at most `most_held`. The limits are Android 15's emulator's: max_queued_events 16384,
// max_user_instances 128, and max_user_watches, which the kernel sizes by memory, at 8192, the smallest it gives.
#include "inotify.h"

#include "descriptors.h"
#include "signals.h"
#include "syscalls.h"

#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace apkrt::inotify {

namespace linux_errno = sys::linux_errno;
using sys::to_linux_errno;

namespace {

using descriptors::Description;

constexpr std::size_t max_queued_events = 16384;
constexpr int max_instances = 128;
constexpr int max_watches = 8192;
constexpr int most_held = 1024;
constexpr std::size_t event_header = 16;  // struct inotify_event without its name: wd, mask, cookie, len

struct Watch {
    Node node;
    std::uint32_t mask = 0;
};

struct Event {
    std::int32_t wd = 0;
    std::uint32_t mask = 0;
    std::uint32_t cookie = 0;
    std::string name;

    /// Its size in a read: the header and the name with its NUL, padded to a multiple of the header's size
    /// (round_event_name_len).
    std::size_t size() const {
        return event_header + (name.empty() ? 0 : (name.size() + 1 + event_header - 1) / event_header * event_header);
    }
    /// Whether `next` repeats this event, which inotify_merge then drops (event_compare: the cookie does not count,
    /// and an IN_IGNORED is never repeated).
    bool repeated_by(const Event &next) const {
        return (mask & in_ignored) == 0 && wd == next.wd && mask == next.mask && name == next.name;
    }
};

class Instance;

std::mutex table_mutex;
std::vector<Instance *> instances;  // guarded by table_mutex; each removes itself when it goes
std::map<std::pair<std::uint64_t, std::uint64_t>, int> open_files;  // guarded by table_mutex
std::atomic<int> watches_now{0};
std::atomic<std::uint32_t> cookies{0};
// The watches' generation, which every change of a watch (made, its mask changed, ended) moves on, under table_mutex:
// a description's verdict (descriptors.h notify_verdict) holds while the generation is the one it was made for. A
// verdict keeps the events in its low 12 bits and the generation in the 52 above, so the generation wraps, and an old
// verdict could hold again, only after 2^52 changes of watches (a century at a million a second), where 32 bits
// would take an app that adds and removes a watch in a loop an hour.
constexpr int verdict_event_bits = 12;
static_assert(in_all_events < (std::uint32_t{1} << verdict_event_bits));
constexpr std::uint64_t generation_mask = (std::uint64_t{1} << (64 - verdict_event_bits)) - 1;
std::atomic<std::uint64_t> generation{1};
std::atomic<std::uint64_t> locked_call_count{0};

/// A watch was made, changed or ended; the caller holds table_mutex. Never 0, which no verdict was made for.
void watches_changed() {
    const std::uint64_t next = (generation.load(std::memory_order_relaxed) + 1) & generation_mask;
    generation.store(next == 0 ? 1 : next, std::memory_order_release);
}

class Instance final : public Description {
public:
    Instance(int read_end, int write_end, bool nonblocking)
        : Description(read_end, false, false, nonblocking, Kind::inotify), write_end_(write_end) {
        instances.push_back(this);  // the caller holds table_mutex
    }
    ~Instance() override {
        const std::lock_guard lock(table_mutex);
        watches_now.fetch_sub(static_cast<int>(watches_.size()), std::memory_order_relaxed);
        if (!watches_.empty()) watches_changed();
        std::erase(instances, this);
        ::close(write_end_);
    }

    // All below under table_mutex.

    /// A watch's wd for `node`, made or changed as inotify_update_watch and inotify_new_watch do.
    long watch(const Node &node, std::uint32_t mask) {
        const std::uint32_t kept = mask & (in_all_events | in_excl_unlink | in_oneshot | in_onlydir | in_dont_follow);
        for (auto &[wd, watch] : watches_) {
            if (watch.node.device != node.device || watch.node.inode != node.inode) continue;
            if (mask & in_mask_create) return -linux_errno::eexist;
            watch.mask = (mask & in_mask_add) ? (watch.mask | kept) : kept;
            watches_changed();
            return wd;
        }
        if (watches_now.load(std::memory_order_relaxed) >= max_watches) return -linux_errno::enospc;
        // idr_alloc_cyclic from 1: the next number after the last one handed out that is free.
        int wd = last_wd_;
        do {
            wd = wd >= INT32_MAX ? 1 : wd + 1;
        } while (watches_.contains(wd));
        last_wd_ = wd;
        watches_[wd] = {node, kept};
        watches_now.fetch_add(1, std::memory_order_relaxed);
        watches_changed();
        return wd;
    }

    long unwatch(int wd) {
        if (!watches_.erase(wd)) return -linux_errno::einval;
        watches_now.fetch_sub(1, std::memory_order_relaxed);
        watches_changed();
        queue({wd, in_ignored, 0, {}});
        return 0;
    }

    /// Queues the event for each watch on `node` that wants it (`name` empty: the node's own watches), ending a
    /// one-shot watch after its event, as inotify_handle_inode_event does.
    void deliver(const Node &node, std::uint32_t mask, std::string_view name, std::uint32_t cookie) {
        std::vector<int> ended;
        for (auto &[wd, watch] : watches_) {
            if (watch.node.device != node.device || watch.node.inode != node.inode) continue;
            if ((watch.mask & mask & in_all_events) == 0) continue;
            queue({wd, mask, cookie, std::string(name)});
            if (watch.mask & in_oneshot) ended.push_back(wd);
        }
        for (const int wd : ended) static_cast<void>(unwatch(wd));
    }

    /// IN_DELETE_SELF for the watches on `node` that want it, then IN_IGNORED for every watch on it, which ends.
    void lose(const Node &node) {
        std::vector<int> ended;
        for (auto &[wd, watch] : watches_) {
            if (watch.node.device != node.device || watch.node.inode != node.inode) continue;
            if (watch.mask & in_delete_self) queue({wd, in_delete_self | (node.directory ? in_isdir : 0), 0, {}});
            ended.push_back(wd);
        }
        for (const int wd : ended) static_cast<void>(unwatch(wd));
    }

    /// Takes whole events into `out` (`room` bytes): their bytes, or -EINVAL when the first does not fit; 0 with
    /// none queued.
    long take(char *out, std::size_t room) {
        std::size_t moved = 0;
        while (!events_.empty()) {
            const Event &event = events_.front();
            const std::size_t size = event.size();
            if (size > room - moved) {
                if (moved == 0) return -linux_errno::einval;
                break;
            }
            const std::int32_t wd = event.wd;
            const std::uint32_t mask = event.mask, cookie = event.cookie;
            const auto length = static_cast<std::uint32_t>(size - event_header);
            std::memcpy(out + moved, &wd, 4);
            std::memcpy(out + moved + 4, &mask, 4);
            std::memcpy(out + moved + 8, &cookie, 4);
            std::memcpy(out + moved + 12, &length, 4);
            std::memset(out + moved + event_header, 0, length);
            std::memcpy(out + moved + event_header, event.name.data(), event.name.size());
            moved += size;
            bytes_ -= size;
            if (wd == -1 && mask == in_q_overflow) overflow_queued_ = false;
            events_.pop_front();
        }
        if (events_.empty()) empty_the_pipe();
        return static_cast<long>(moved);
    }

    std::size_t bytes() const { return bytes_; }
    bool any() const { return !events_.empty(); }

    /// The events this instance's watches on `self` or on `folder` want.
    std::uint32_t wanted(const Node &self, const std::optional<Node> &folder) const {
        std::uint32_t mask = 0;
        for (const auto &entry : watches_) {
            const Node &node = entry.second.node;
            const bool on_self = node.device == self.device && node.inode == self.inode;
            const bool on_folder = folder && node.device == folder->device && node.inode == folder->inode;
            if (on_self || on_folder) mask |= entry.second.mask;
        }
        return mask & in_all_events;
    }

private:
    /// Queues `event`, unless it equals the last one still unread (inotify_merge); at the limit, IN_Q_OVERFLOW instead,
    /// once while it is unread (fsnotify_add_event checks the limit before the merge).
    void queue(Event event) {
        if (events_.size() >= max_queued_events) {
            if (overflow_queued_) return;
            event = {-1, in_q_overflow, 0, {}};
            overflow_queued_ = true;
        } else if (!events_.empty() && events_.back().repeated_by(event)) {
            return;
        }
        bytes_ += event.size();
        events_.push_back(std::move(event));
        hold_one_more();
    }

    // A non-blocking call on a Darwin pipe can still answer EINTR while it waits for the pipe's lock: it is made again.
    void hold_one_more() {
        char byte = 0;
        ssize_t moved;
        if (held_ >= most_held) {
            do {
                moved = ::read(host(), &byte, 1);
            } while (moved < 0 && errno == EINTR);
            if (moved == 1) --held_;
        }
        do {
            moved = ::write(write_end_, &byte, 1);
        } while (moved < 0 && errno == EINTR);
        if (moved == 1) ++held_;
    }

    void empty_the_pipe() {
        char bytes[most_held];
        while (held_ > 0) {
            const ssize_t got = ::read(host(), bytes, static_cast<std::size_t>(held_));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            held_ -= static_cast<int>(got);
        }
        held_ = 0;
    }

    const int write_end_;
    std::map<int, Watch> watches_;
    int last_wd_ = 0;
    std::deque<Event> events_;
    std::size_t bytes_ = 0;
    bool overflow_queued_ = false;
    int held_ = 0;
};

Instance *instance_of(Description &description) {
    return description.kind() == Description::Kind::inotify ? static_cast<Instance *>(&description) : nullptr;
}

/// Delivers on every instance; the caller holds table_mutex.
void deliver_all(const Node &node, std::uint32_t mask, std::string_view name, std::uint32_t cookie) {
    for (Instance *instance : instances) instance->deliver(node, mask, name, cookie);
}

void lose_all(const Node &node) {
    for (Instance *instance : instances) instance->lose(node);
}

std::pair<std::uint64_t, std::uint64_t> key_of(const Node &node) { return {node.device, node.inode}; }

}  // namespace

Node node_of(const struct stat &status) {
    return {static_cast<std::uint64_t>(status.st_dev), static_cast<std::uint64_t>(status.st_ino),
            S_ISDIR(status.st_mode)};
}

bool active() {
    return watches_now.load(std::memory_order_relaxed) > 0;
}

namespace {

/// Keeps as `file`'s verdict that the watches on its file and folder want `wanted`, for the generation now; the caller
/// holds table_mutex, under which alone the generation moves, so the verdict is exact for it.
void remember(Description &file, std::uint32_t wanted) {
    const std::uint64_t now = generation.load(std::memory_order_relaxed);
    file.notify_verdict.store(now << verdict_event_bits | (wanted & in_all_events), std::memory_order_release);
}

/// The events every instance's watches on `self` or `folder` want; the caller holds table_mutex.
std::uint32_t wanted_locked(const Node &self, const std::optional<Node> &folder) {
    std::uint32_t mask = 0;
    for (const Instance *instance : instances) mask |= instance->wanted(self, folder);
    return mask;
}

/// notify, for a caller that holds table_mutex.
void notify_locked(std::uint32_t mask, const std::optional<Node> &self, const std::optional<Node> &parent,
                   std::string_view name, std::uint32_t cookie) {
    if (self) deliver_all(*self, mask | (self->directory ? in_isdir : 0), {}, cookie);
    if (parent && !name.empty()) {
        const bool directory = self ? self->directory : (mask & in_isdir) != 0;
        deliver_all(*parent, mask | (directory ? in_isdir : 0), name, cookie);
    }
}

}  // namespace

void notify(std::uint32_t mask, const std::optional<Node> &self, const std::optional<Node> &parent,
            std::string_view name, std::uint32_t cookie) {
    if (!active()) return;
    const std::lock_guard lock(table_mutex);
    notify_locked(mask, self, parent, name, cookie);
}

void notify_open_file(std::uint32_t mask, Description &file) {
    if (!active()) return;
    // The hot path, every read and write while a watch exists anywhere (a game streaming its assets while a library
    // watches a folder of its own): the description's verdict still holds and no watch on its file or folder wants
    // this event, so there is none to raise. A watch made or changed on another thread meanwhile is a race Linux has
    // as well; one made before this call began has moved the generation on.
    const std::uint64_t verdict = file.notify_verdict.load(std::memory_order_acquire);
    if (verdict >> verdict_event_bits == generation.load(std::memory_order_acquire) &&
        (verdict & mask & in_all_events) == 0) {
        return;
    }
    {
        // notify_origin is set under the lock (opened), as the number may already be out.
        const std::lock_guard lock(table_mutex);
        locked_call_count.fetch_add(1, std::memory_order_relaxed);
        if (const auto *origin = file.notify_origin.get()) {
            if (origin->quiet) {
                remember(file, 0);
                return;
            }
            const Node self{origin->device, origin->inode, origin->directory};
            std::optional<Node> folder;
            if (origin->has_folder) folder = Node{origin->folder_device, origin->folder_inode, true};
            remember(file, wanted_locked(self, folder));
            notify_locked(mask, self, folder, origin->name, 0);
            return;
        }
        if (file.notify_node_known) {
            const Node self{file.notify_node_device, file.notify_node_inode, file.notify_node_directory};
            remember(file, wanted_locked(self, std::nullopt));
            notify_locked(mask, self, std::nullopt, {}, 0);
            return;
        }
    }
    // A file opened while no watch existed: its node, from its one fstat.
    struct stat status;
    if (::fstat(file.host(), &status) != 0) return;
    const Node self = node_of(status);
    const std::lock_guard lock(table_mutex);
    if (!file.notify_origin) {  // else opened() came in between, and its origin is the one to use from now on
        file.notify_node_known = true;
        file.notify_node_directory = self.directory;
        file.notify_node_device = self.device;
        file.notify_node_inode = self.inode;
        remember(file, wanted_locked(self, std::nullopt));
    }
    notify_locked(mask, self, std::nullopt, {}, 0);
}

std::uint64_t locked_calls() {
    return locked_call_count.load(std::memory_order_relaxed);
}

std::uint32_t next_cookie() {
    return cookies.fetch_add(1, std::memory_order_relaxed) + 1;
}

void gone(const Node &self) {
    const std::lock_guard lock(table_mutex);
    lose_all(self);
}

bool open_now(const Node &self) {
    const std::lock_guard lock(table_mutex);
    return open_files.contains(key_of(self));
}

void opened(Description &file, const Node &self, const std::optional<Node> &parent, std::string_view name,
            bool writes) {
    auto origin = std::make_unique<descriptors::NotifyOrigin>();
    origin->device = self.device;
    origin->inode = self.inode;
    origin->directory = self.directory;
    if (parent) {
        origin->has_folder = true;
        origin->folder_device = parent->device;
        origin->folder_inode = parent->inode;
    }
    origin->name = name;
    origin->writes = writes;
    const std::lock_guard lock(table_mutex);
    ++open_files[key_of(self)];
    file.notify_origin = std::move(origin);
    file.notify_verdict.store(0, std::memory_order_release);  // a verdict without the origin's folder is old
}

void opened_quietly(Description &file) {
    auto origin = std::make_unique<descriptors::NotifyOrigin>();
    origin->quiet = true;
    const std::lock_guard lock(table_mutex);
    file.notify_origin = std::move(origin);
    file.notify_verdict.store(0, std::memory_order_release);
}

void closed(Description &file) {
    if (file.notify_origin && file.notify_origin->quiet) return;  // the last handle: no other thread reads it now
    bool writes = false;
    std::optional<Node> self;
    struct stat status;
    const bool known = ::fstat(file.host(), &status) == 0;
    if (const auto *origin = file.notify_origin.get()) {
        writes = origin->writes;
        self = Node{origin->device, origin->inode, origin->directory};
    } else {
        const int flags = ::fcntl(file.host(), F_GETFL);
        writes = flags >= 0 && (flags & O_ACCMODE) != O_RDONLY;
        if (known) self = node_of(status);
    }
    if (!self) return;
    notify_open_file(writes ? in_close_write : in_close_nowrite, file);
    bool last = true;
    if (file.notify_origin) {
        const std::lock_guard lock(table_mutex);
        const auto counted = open_files.find(key_of(*self));
        if (counted != open_files.end() && --counted->second == 0) open_files.erase(counted);
        else if (counted != open_files.end()) last = false;
    }
    // An unlinked file is evicted at its last close: IN_DELETE_SELF and IN_IGNORED.
    if (last && known && status.st_nlink == 0 && active()) gone(*self);
}

long init1(int flags) {
    constexpr int in_nonblock = 04000, in_cloexec = 02000000;
    if (flags & ~(in_nonblock | in_cloexec)) return -linux_errno::einval;
    int ends[2];
    if (::pipe(ends) != 0) return -to_linux_errno(errno);
    for (const int end : ends) {
        ::fcntl(end, F_SETFD, FD_CLOEXEC);
        ::fcntl(end, F_SETFL, O_NONBLOCK);
    }
    std::shared_ptr<Instance> instance;
    {
        const std::lock_guard lock(table_mutex);
        if (static_cast<int>(instances.size()) >= max_instances) {
            ::close(ends[0]);
            ::close(ends[1]);
            return -linux_errno::emfile;
        }
        instance = std::make_shared<Instance>(ends[0], ends[1], (flags & in_nonblock) != 0);
    }
    return descriptors::add(std::move(instance), (flags & in_cloexec) != 0);
}

long check_add(int fd, std::uint32_t mask) {
    if ((mask & (in_all_events | in_onlydir | in_dont_follow | in_excl_unlink | in_mask_create | in_mask_add |
                 in_oneshot)) == 0) {
        return -linux_errno::einval;
    }
    if ((mask & in_mask_add) && (mask & in_mask_create)) return -linux_errno::einval;
    if ((mask & in_all_events) == 0) return -linux_errno::einval;
    const auto description = descriptors::get(fd);
    if (!description) return -linux_errno::ebadf;
    return instance_of(*description) ? 0 : -linux_errno::einval;
}

long add_watch(int fd, const Node &target, std::uint32_t mask) {
    const auto description = descriptors::get(fd);
    Instance *instance = description ? instance_of(*description) : nullptr;
    if (instance == nullptr) return -linux_errno::einval;
    const std::lock_guard lock(table_mutex);
    return instance->watch(target, mask);
}

long rm_watch(int fd, int wd) {
    const auto description = descriptors::get(fd);
    if (!description) return -linux_errno::ebadf;
    Instance *instance = instance_of(*description);
    if (instance == nullptr) return -linux_errno::einval;
    const std::lock_guard lock(table_mutex);
    return instance->unwatch(wd);
}

long read(Description &description, const iovec *vectors, int count) {
    Instance *instance = instance_of(description);
    if (instance == nullptr) return -linux_errno::einval;
    std::size_t room = 0;
    for (int index = 0; index < count; ++index) room += vectors[index].iov_len;
    // The largest event (a 255-byte name) is 272 bytes, so a cap far above it changes no answer.
    room = std::min<std::size_t>(room, 65536);
    std::vector<char> bytes(room);
    long moved = 0;
    const auto taken = [&] {
        const std::lock_guard lock(table_mutex);
        moved = instance->take(bytes.data(), room);
        return moved != 0;
    };
    if (description.nonblocking()) {
        if (!taken()) return -linux_errno::eagain;
    } else {
        sys::Watched watched{description.host(), EVFILT_READ};
        if (sys::wait_for_descriptors(signals::current(), &watched, 1, taken, sys::no_deadline) != sys::WaitEnd::done) {
            return -linux_errno::eintr;
        }
    }
    if (moved < 0) return moved;
    std::size_t copied = 0;
    for (int index = 0; copied < static_cast<std::size_t>(moved); ++index) {
        const std::size_t part = std::min(vectors[index].iov_len, static_cast<std::size_t>(moved) - copied);
        std::memcpy(vectors[index].iov_base, bytes.data() + copied, part);
        copied += part;
    }
    return moved;
}

long queued_bytes(Description &description) {
    Instance *instance = instance_of(description);
    if (instance == nullptr) return -linux_errno::enotty;
    const std::lock_guard lock(table_mutex);
    return static_cast<long>(instance->bytes());
}

bool readable(Description &description) {
    Instance *instance = instance_of(description);
    if (instance == nullptr) return false;
    const std::lock_guard lock(table_mutex);
    return instance->any();
}

}  // namespace apkrt::inotify
