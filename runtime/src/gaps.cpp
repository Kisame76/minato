// The gap scan (gaps.h). The APKs are the app's: every size, offset and index in them is checked before it is used,
// and a file or table that does not hold up is skipped, so a broken or hostile APK costs a line's count, never the
// session.
#include "gaps.h"

#include "signals_blocked.h"
#include "vfs.h"

#include <compression.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/qos.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

namespace apkrt::gaps {
namespace {

using Bytes = std::vector<std::uint8_t>;

/// A central directory larger than this is not read; an entry larger than max_dex_bytes (gaps.h) neither.
constexpr std::uint64_t max_directory = std::uint64_t{64} << 20;
/// The dex format's type indices are 16 bits wide.
constexpr std::uint64_t max_types = 0x10000;
/// A type descriptor names an array of at most 255 dimensions.
constexpr std::size_t max_array_dimensions = 255;

std::uint16_t u16(const std::uint8_t *p) {
    return static_cast<std::uint16_t>(static_cast<unsigned>(p[0]) | static_cast<unsigned>(p[1]) << 8);
}

std::uint32_t u32(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
           static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}

std::uint64_t u64(const std::uint8_t *p) { return std::uint64_t{u32(p)} | std::uint64_t{u32(p + 4)} << 32; }

/// A host file read with pread, so the scan never moves an offset anyone else sees.
class File {
public:
    explicit File(const std::string &path) : descriptor_(::open(path.c_str(), O_RDONLY | O_CLOEXEC)) {
        struct stat status {};
        if (descriptor_ >= 0 && ::fstat(descriptor_, &status) == 0 && S_ISREG(status.st_mode) && status.st_size > 0) {
            size_ = static_cast<std::uint64_t>(status.st_size);
        }
    }
    ~File() {
        if (descriptor_ >= 0) ::close(descriptor_);
    }
    File(const File &) = delete;
    File &operator=(const File &) = delete;

    std::uint64_t size() const { return size_; }

    /// `count` bytes at `offset` into `out`; false when they are not all in the file.
    bool read(std::uint64_t offset, std::uint64_t count, Bytes &out) const {
        if (descriptor_ < 0 || offset > size_ || count > size_ - offset) return false;
        out.resize(static_cast<std::size_t>(count));
        std::uint64_t done = 0;
        while (done < count) {
            const ssize_t got = ::pread(descriptor_, out.data() + done, static_cast<std::size_t>(count - done),
                                        static_cast<off_t>(offset + done));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            done += static_cast<std::uint64_t>(got);
        }
        return true;
    }

private:
    int descriptor_;
    std::uint64_t size_ = 0;
};

struct Entry {
    std::string name;
    std::uint16_t method = 0;
    std::uint64_t compressed = 0;
    std::uint64_t size = 0;
    std::uint64_t local_header = 0;
};

/// The ZIP file's entries from its central directory (ZIP64 included); nothing when it has none that holds up.
std::vector<Entry> entries(const File &file) {
    const std::uint64_t size = file.size();
    if (size < 22) return {};
    const std::uint64_t tail_size = std::min<std::uint64_t>(size, 22 + 0xFFFF);
    Bytes tail;
    if (!file.read(size - tail_size, tail_size, tail)) return {};
    // The end of central directory record: the last signature whose record and comment fit in the file.
    std::optional<std::uint64_t> end;
    for (std::uint64_t at = tail_size - 22 + 1; at-- > 0;) {
        const std::uint8_t *p = tail.data() + at;
        if (u32(p) == 0x06054b50 && at + 22 + u16(p + 20) <= tail_size) {
            end = at;
            break;
        }
    }
    if (!end) return {};
    const std::uint8_t *record = tail.data() + *end;
    std::uint64_t directory_size = u32(record + 12);
    std::uint64_t directory_offset = u32(record + 16);
    const std::uint64_t end_offset = size - tail_size + *end;
    // ZIP64: a locator right before the record names the ZIP64 record with the real size and offset.
    Bytes locator;
    Bytes zip64;
    if (end_offset >= 20 && file.read(end_offset - 20, 20, locator) && u32(locator.data()) == 0x07064b50) {
        if (!file.read(u64(locator.data() + 8), 56, zip64) || u32(zip64.data()) != 0x06064b50) return {};
        directory_size = u64(zip64.data() + 40);
        directory_offset = u64(zip64.data() + 48);
    }
    if (directory_size > max_directory || directory_offset > size || directory_size > size - directory_offset) {
        return {};
    }
    Bytes directory;
    if (!file.read(directory_offset, directory_size, directory)) return {};

    std::vector<Entry> result;
    std::uint64_t at = 0;
    while (directory_size - at >= 46) {
        const std::uint8_t *p = directory.data() + at;
        if (u32(p) != 0x02014b50) break;
        const std::uint64_t name_size = u16(p + 28);
        const std::uint64_t extra_size = u16(p + 30);
        const std::uint64_t comment_size = u16(p + 32);
        if (46 + name_size + extra_size + comment_size > directory_size - at) break;
        Entry entry{std::string(reinterpret_cast<const char *>(p + 46), static_cast<std::size_t>(name_size)),
                    u16(p + 10), u32(p + 20), u32(p + 24), u32(p + 42)};
        // ZIP64's extra field (0x0001) holds those of the uncompressed size, the compressed size and the local header's
        // offset that are 0xFFFFFFFF above, in this order.
        const std::uint8_t *extra = p + 46 + name_size;
        for (std::uint64_t x = 0; extra_size - x >= 4;) {
            const std::uint16_t id = u16(extra + x);
            const std::uint64_t length = u16(extra + x + 2);
            if (length > extra_size - x - 4) break;
            if (id == 0x0001) {
                std::uint64_t field = x + 4;
                const std::uint64_t field_end = field + length;
                for (std::uint64_t *value : {&entry.size, &entry.compressed, &entry.local_header}) {
                    if (*value != 0xFFFFFFFF) continue;
                    if (field_end - field < 8) break;
                    *value = u64(extra + field);
                    field += 8;
                }
            }
            x += 4 + length;
        }
        result.push_back(std::move(entry));
        at += 46 + name_size + extra_size + comment_size;
    }
    return result;
}

/// The entry's bytes, inflated: only stored and deflated entries up to max_dex_bytes.
std::optional<Bytes> contents(const File &file, const Entry &entry) {
    if (entry.size > max_dex_bytes || entry.compressed > max_dex_bytes || (entry.method != 0 && entry.method != 8)) {
        return {};
    }
    Bytes header;
    if (!file.read(entry.local_header, 30, header) || u32(header.data()) != 0x04034b50) return {};
    const std::uint64_t data = entry.local_header + 30 + u16(header.data() + 26) + u16(header.data() + 28);
    Bytes bytes;
    if (entry.method == 0) {
        if (entry.compressed != entry.size || !file.read(data, entry.size, bytes)) return {};
        return bytes;
    }
    Bytes packed;
    if (!file.read(data, entry.compressed, packed)) return {};
    bytes.resize(static_cast<std::size_t>(entry.size));
    if (bytes.empty()) return bytes;
    // COMPRESSION_ZLIB is raw deflate, ZIP's method 8.
    const std::size_t written =
        compression_decode_buffer(bytes.data(), bytes.size(), packed.data(), packed.size(), nullptr, COMPRESSION_ZLIB);
    if (written != bytes.size()) return {};
    return bytes;
}

/// A dex file's tables, each checked to lie inside it; valid() is false for anything else.
class Dex {
public:
    explicit Dex(std::span<const std::uint8_t> bytes) : bytes_(bytes) {
        // "dex\n" and a three-digit version ending in NUL, little-endian.
        if (bytes.size() < 0x70 || std::memcmp(bytes.data(), "dex\n", 4) != 0 || bytes[7] != 0) return;
        if (u32(bytes.data() + 0x28) != 0x12345678) return;
        if (!table(0x38, 4, strings_) || !table(0x40, 4, types_) || !table(0x48, 12, protos_) ||
            !table(0x50, 8, fields_) || !table(0x58, 8, methods_) || !table(0x60, 32, classes_)) {
            return;
        }
        valid_ = types_.count <= max_types && reference_count() <= max_references;
    }

    bool valid() const { return valid_; }
    std::uint64_t type_count() const { return types_.count; }

    /// The descriptor of type `type`, its MUTF-8 bytes; empty when it does not hold up or is longer than `longest`
    /// bytes, so that a string without its NUL, which every type may name, costs `longest` bytes a type, not the file.
    std::string_view descriptor(std::uint64_t type, std::size_t longest) const {
        if (type >= types_.count) return {};
        const std::uint64_t string = u32(item(types_, 4, type));
        if (string >= strings_.count) return {};
        std::uint64_t data = u32(item(strings_, 4, string));
        // The length in UTF-16 units (ULEB128, at most 5 bytes), then the bytes up to a NUL.
        for (int length_bytes = 0;; ++length_bytes) {
            if (data >= bytes_.size() || length_bytes == 5) return {};
            if (bytes_[data++] < 0x80) break;
        }
        const auto *start = bytes_.data() + data;
        const std::size_t room = static_cast<std::size_t>(std::min<std::uint64_t>(bytes_.size() - data, longest + 1));
        const auto *end = static_cast<const std::uint8_t *>(std::memchr(start, 0, room));
        if (end == nullptr) return {};
        return {reinterpret_cast<const char *>(start), static_cast<std::size_t>(end - start)};
    }

    /// Calls `each` with every type index the method, field, prototype and class tables name, and `defines` with each
    /// class definition's type.
    template <typename Each, typename Defines>
    void references(Each &&each, Defines &&defines) const {
        for (std::uint64_t i = 0; i < methods_.count; ++i) each(u16(item(methods_, 8, i)));
        for (std::uint64_t i = 0; i < fields_.count; ++i) {
            const std::uint8_t *field = item(fields_, 8, i);
            each(u16(field));
            each(u16(field + 2));
        }
        for (std::uint64_t i = 0; i < protos_.count; ++i) {
            const std::uint8_t *proto = item(protos_, 12, i);
            each(u32(proto + 4));
            type_list(u32(proto + 8), each);
        }
        for (std::uint64_t i = 0; i < classes_.count; ++i) {
            const std::uint8_t *definition = item(classes_, 32, i);
            defines(u32(definition));
            each(u32(definition + 8));  // the superclass, NO_INDEX (0xFFFFFFFF) when there is none
            type_list(u32(definition + 12), each);
        }
    }

private:
    struct Table {
        std::uint64_t offset = 0;
        std::uint64_t count = 0;
    };

    bool table(std::size_t field, std::uint64_t item_size, Table &out) const {
        out.count = u32(bytes_.data() + field);
        out.offset = u32(bytes_.data() + field + 4);
        if (out.count == 0) return true;
        return out.offset <= bytes_.size() && out.count * item_size <= bytes_.size() - out.offset;
    }

    const std::uint8_t *item(const Table &table, std::uint64_t item_size, std::uint64_t index) const {
        return bytes_.data() + table.offset + item_size * index;
    }

    /// The number of entries of the type_list (a count, then 16-bit type indices) at `offset`; 0 for none (offset 0)
    /// and for one that does not fit in the file.
    std::uint64_t type_list_size(std::uint64_t offset) const {
        if (offset == 0 || offset > bytes_.size() || bytes_.size() - offset < 4) return 0;
        const std::uint64_t count = u32(bytes_.data() + offset);
        return count > (bytes_.size() - offset - 4) / 2 ? 0 : count;
    }

    template <typename Each>
    void type_list(std::uint64_t offset, Each &&each) const {
        const std::uint64_t count = type_list_size(offset);
        for (std::uint64_t i = 0; i < count; ++i) each(u16(bytes_.data() + offset + 4 + 2 * i));
    }

    /// The calls references() makes of `each`, from the tables and the type lists' counts alone: every class and
    /// prototype may name the same long list, so the calls can be far more than the file's bytes.
    std::uint64_t reference_count() const {
        std::uint64_t count = methods_.count + 2 * fields_.count;
        for (std::uint64_t i = 0; i < protos_.count; ++i) count += 1 + type_list_size(u32(item(protos_, 12, i) + 8));
        for (std::uint64_t i = 0; i < classes_.count; ++i) {
            count += 1 + type_list_size(u32(item(classes_, 32, i) + 12));
        }
        return count;
    }

    std::span<const std::uint8_t> bytes_;
    Table strings_, types_, protos_, fields_, methods_, classes_;
    bool valid_ = false;
};

/// What the app's dex files say of one type of the list.
struct Tally {
    bool named = false;
    bool defined = false;
    std::uint64_t refs = 0;
};

/// `longest`: the longest descriptor that can match the list, an array of its longest type.
void tally(const Dex &dex, const std::vector<std::string> &missing, std::size_t longest, std::vector<Tally> &tallies) {
    // The dex's type indices that are on the list, and where.
    std::vector<std::int64_t> listed(static_cast<std::size_t>(dex.type_count()), -1);
    bool any = false;
    for (std::uint64_t type = 0; type < dex.type_count(); ++type) {
        std::string_view descriptor = dex.descriptor(type, longest);
        while (descriptor.starts_with('[')) descriptor.remove_prefix(1);  // an array names its element type
        if (!descriptor.starts_with('L')) continue;
        const auto found = std::lower_bound(missing.begin(), missing.end(), descriptor,
                                            [](const std::string &a, std::string_view b) { return a < b; });
        if (found == missing.end() || *found != descriptor) continue;
        const auto index = found - missing.begin();
        listed[static_cast<std::size_t>(type)] = index;
        tallies[static_cast<std::size_t>(index)].named = true;
        any = true;
    }
    if (!any) return;
    const auto on_list = [&](std::uint64_t type) -> Tally * {
        if (type >= listed.size() || listed[static_cast<std::size_t>(type)] < 0) return nullptr;
        return &tallies[static_cast<std::size_t>(listed[static_cast<std::size_t>(type)])];
    };
    dex.references(
        [&](std::uint64_t type) {
            if (Tally *t = on_list(type)) ++t->refs;
        },
        [&](std::uint64_t type) {
            if (Tally *t = on_list(type)) t->defined = true;
        });
}

/// "Landroid/app/Dialog$Foo;" as "android.app.Dialog$Foo".
std::string binary_name(std::string_view descriptor) {
    std::string name(descriptor.substr(1, descriptor.size() - 2));
    std::ranges::replace(name, '/', '.');
    return name;
}

/// One line in one write, as the runtime's other lines go; a literal takes no allocation (the out-of-memory line).
void write_line(std::string_view line) { static_cast<void>(::write(STDERR_FILENO, line.data(), line.size())); }

}  // namespace

std::vector<std::string> missing_types(const std::string &framework_jar) {
    const File file(framework_jar);
    for (const Entry &entry : entries(file)) {
        if (entry.name != list_entry) continue;
        const auto bytes = contents(file, entry);
        if (!bytes) return {};
        std::vector<std::string> list;
        std::string_view text(reinterpret_cast<const char *>(bytes->data()), bytes->size());
        while (!text.empty()) {
            const auto end = text.find('\n');
            const std::string_view line = text.substr(0, end);
            if (line.size() > 2 && line.front() == 'L' && line.back() == ';') list.emplace_back(line);
            text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        }
        std::ranges::sort(list);
        list.erase(std::unique(list.begin(), list.end()), list.end());
        return list;
    }
    return {};
}

Scan scan(const std::vector<std::string> &apks, const std::vector<std::string> &missing) {
    Scan result;
    std::vector<Tally> tallies(missing.size());
    std::size_t longest = 0;
    for (const std::string &descriptor : missing) longest = std::max(longest, descriptor.size());
    longest += max_array_dimensions;
    std::uint64_t total = 0;  // the bytes read and inflated for dex entries so far (max_total_dex_bytes)
    for (const std::string &apk : apks) {
        const File file(apk);
        const std::vector<Entry> all = entries(file);
        std::map<std::string, const Entry *, std::less<>> dex_entries;
        for (const Entry &entry : all) {
            if (entry.name.starts_with("classes") && entry.name.ends_with(".dex")) {
                dex_entries.emplace(entry.name, &entry);
            }
        }
        // Each local header is read once: entries of the central directory that share one would inflate it again.
        std::set<std::uint64_t> headers;
        // ART's order: classes.dex, then classes2.dex, classes3.dex, ... up to the first one missing.
        for (std::size_t number = 1;; ++number) {
            const std::string name = number == 1 ? std::string("classes.dex") : std::format("classes{}.dex", number);
            const auto found = dex_entries.find(name);
            if (found == dex_entries.end()) break;
            const Entry &entry = *found->second;
            const bool fits = entry.size <= max_dex_bytes && entry.compressed <= max_dex_bytes;
            const std::uint64_t cost = fits ? entry.size + entry.compressed : 0;
            if (!fits || cost > max_total_dex_bytes - total || !headers.insert(entry.local_header).second) {
                ++result.unreadable;
                continue;
            }
            total += cost;
            const std::optional<Bytes> bytes = contents(file, entry);
            const Dex dex(bytes ? std::span<const std::uint8_t>(*bytes) : std::span<const std::uint8_t>());
            if (!dex.valid()) {
                ++result.unreadable;
                continue;
            }
            ++result.dex_files;
            tally(dex, missing, longest, tallies);
        }
    }
    for (std::size_t i = 0; i < missing.size(); ++i) {
        if (tallies[i].named && !tallies[i].defined) result.gaps.push_back({binary_name(missing[i]), tallies[i].refs});
    }
    std::ranges::sort(result.gaps, [](const Gap &a, const Gap &b) {
        return a.refs != b.refs ? a.refs > b.refs : a.name < b.name;
    });
    return result;
}

std::vector<std::string> lines(const Scan &scan, std::uint64_t milliseconds) {
    std::vector<std::string> result;
    const std::size_t shown = std::min(scan.gaps.size(), max_gap_lines);
    for (std::size_t i = 0; i < shown; ++i) {
        result.push_back(std::format("I/apkrt   : gap class {} (refs {})\n", scan.gaps[i].name, scan.gaps[i].refs));
    }
    if (scan.gaps.size() > shown) {
        result.push_back(std::format("I/apkrt   : gap scan: {} more not listed\n", scan.gaps.size() - shown));
    }
    const std::size_t count = scan.gaps.size();
    std::string summary = std::format("I/apkrt   : gap scan: {} missing Android type{} in {} dex file{}", count,
                                      count == 1 ? "" : "s", scan.dex_files, scan.dex_files == 1 ? "" : "s");
    if (scan.unreadable > 0) summary += std::format(", {} unreadable", scan.unreadable);
    summary += std::format(" ({} ms)\n", milliseconds);
    result.push_back(std::move(summary));
    return result;
}

void start(const std::vector<std::string> &arguments, const std::vector<std::string> &environment) {
    if (::getenv("MINATO_LOADER_LOG") == nullptr || arguments.empty()) return;
    // Only an app process has dex files to scan: a NativeActivity's or a tool's start stays without a line.
    const std::string_view program = arguments[0];
    if (!program.substr(program.rfind('/') + 1).starts_with("app_process")) return;
    try {
        const auto begun = std::chrono::steady_clock::now();
        std::vector<std::string> apks;
        for (std::size_t i = 1; i + 1 < arguments.size(); ++i) {
            if (arguments[i] != "--apk" && arguments[i] != "--split") continue;
            if (auto host = vfs::host_path(arguments[i + 1])) apks.push_back(std::move(*host));
            ++i;
        }
        std::string jar;
        for (const std::string &entry : environment) {
            if (!entry.starts_with("BOOTCLASSPATH=")) continue;
            std::string_view path_list = std::string_view(entry).substr(std::strlen("BOOTCLASSPATH="));
            while (!path_list.empty()) {
                const auto colon = path_list.find(':');
                const std::string_view path = path_list.substr(0, colon);
                if (path.ends_with("/framework.jar")) {
                    if (auto host = vfs::host_path(path)) jar = std::move(*host);
                }
                path_list.remove_prefix(colon == std::string_view::npos ? path_list.size() : colon + 1);
            }
        }
        if (apks.empty()) {
            write_line("I/apkrt   : gap scan: skipped, no --apk or --split on a mount\n");
            return;
        }
        if (jar.empty()) {
            write_line("I/apkrt   : gap scan: skipped, no framework.jar of BOOTCLASSPATH on a mount\n");
            return;
        }
        // Before the thread exists: a session that ends before the scan does still shows that it began.
        write_line(
            std::format("I/apkrt   : gap scan: reading {} APK file{}\n", apks.size(), apks.size() == 1 ? "" : "s"));
        // A runtime helper thread takes no signal meant for a guest thread: it is born with them all blocked.
        const SignalsBlocked blocked;
        std::thread([apks = std::move(apks), jar = std::move(jar), begun] {
            // It gives way to the app's own start.
            static_cast<void>(::pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0));
            try {
                const std::vector<std::string> missing = missing_types(jar);
                if (missing.empty()) {
                    write_line("I/apkrt   : gap scan: framework.jar has no list\n");
                    return;
                }
                const Scan result = scan(apks, missing);
                const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - begun);
                for (const std::string &line : lines(result, static_cast<std::uint64_t>(took.count()))) {
                    write_line(line);
                }
            } catch (...) {
                // Out of memory on the way: the scan is information, the app goes on without it.
                write_line("I/apkrt   : gap scan: stopped, out of memory\n");
            }
        }).detach();
    } catch (...) {
        // No thread or no memory for the paths: the app starts without the scan.
        write_line("I/apkrt   : gap scan: skipped, no memory or no thread\n");
    }
}

}  // namespace apkrt::gaps
