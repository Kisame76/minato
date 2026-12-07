// The gap scan's reading of an app's APKs and of framework.jar's list, and its lines (gaps.h), on APKs built here:
// a dex file by hand, stored or deflated, in a ZIP or ZIP64 file.
#include "gaps.h"

#include "APKRuntime/apkrt.h"
#include "check.h"
#include "environment.h"
#include "vfs.h"

#include <compression.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using apkrt::gaps::Gap;
using apkrt::gaps::lines;
using apkrt::gaps::missing_types;
using apkrt::gaps::scan;
using apkrt::gaps::Scan;

namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr std::uint32_t no_index = 0xFFFFFFFF;

void put(Bytes &bytes, std::uint64_t value, int size) {
    for (int i = 0; i < size; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

void set(Bytes &bytes, std::size_t at, std::uint64_t value, int size) {
    for (int i = 0; i < size; ++i) {
        bytes[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

void append(Bytes &bytes, std::string_view text) { bytes.insert(bytes.end(), text.begin(), text.end()); }

Bytes text(std::string_view value) { return Bytes(value.begin(), value.end()); }

struct ClassDef {
    std::uint32_t type;
    std::uint32_t super = no_index;
    std::vector<std::uint16_t> interfaces;
};

struct Proto {
    std::uint32_t returns;
    std::vector<std::uint16_t> parameters;
};

struct DexSpec {
    std::vector<std::string> types;                               // the descriptors, which are the strings too
    std::vector<std::uint16_t> methods;                           // each method's class
    std::vector<std::pair<std::uint16_t, std::uint16_t>> fields;  // each field's class and type
    std::vector<Proto> protos;
    std::vector<ClassDef> classes;
};

/// A dex file with the spec's tables after the header, then the type lists and the strings.
Bytes dex(const DexSpec &spec) {
    const std::size_t types = spec.types.size();
    const std::size_t strings_at = 0x70;
    const std::size_t types_at = strings_at + 4 * types;
    const std::size_t protos_at = types_at + 4 * types;
    const std::size_t fields_at = protos_at + 12 * spec.protos.size();
    const std::size_t methods_at = fields_at + 8 * spec.fields.size();
    const std::size_t classes_at = methods_at + 8 * spec.methods.size();
    const std::size_t data_at = classes_at + 32 * spec.classes.size();
    Bytes b(data_at, 0);
    std::memcpy(b.data(), "dex\n035", 8);
    set(b, 0x24, 0x70, 4);
    set(b, 0x28, 0x12345678, 4);
    const std::pair<std::size_t, std::size_t> tables[] = {{types, strings_at},
                                                          {types, types_at},
                                                          {spec.protos.size(), protos_at},
                                                          {spec.fields.size(), fields_at},
                                                          {spec.methods.size(), methods_at},
                                                          {spec.classes.size(), classes_at}};
    for (std::size_t i = 0; i < std::size(tables); ++i) {
        set(b, 0x38 + 8 * i, tables[i].first, 4);
        set(b, 0x3C + 8 * i, tables[i].first == 0 ? 0 : tables[i].second, 4);
    }
    const auto type_list = [&b](const std::vector<std::uint16_t> &list) -> std::size_t {
        if (list.empty()) return 0;
        while (b.size() % 4 != 0) b.push_back(0);
        const std::size_t at = b.size();
        put(b, list.size(), 4);
        for (const std::uint16_t type : list) put(b, type, 2);
        return at;
    };
    for (std::size_t i = 0; i < spec.protos.size(); ++i) {
        set(b, protos_at + 12 * i + 4, spec.protos[i].returns, 4);
        set(b, protos_at + 12 * i + 8, type_list(spec.protos[i].parameters), 4);
    }
    for (std::size_t i = 0; i < spec.fields.size(); ++i) {
        set(b, fields_at + 8 * i, spec.fields[i].first, 2);
        set(b, fields_at + 8 * i + 2, spec.fields[i].second, 2);
    }
    for (std::size_t i = 0; i < spec.methods.size(); ++i) set(b, methods_at + 8 * i, spec.methods[i], 2);
    for (std::size_t i = 0; i < spec.classes.size(); ++i) {
        set(b, classes_at + 32 * i, spec.classes[i].type, 4);
        set(b, classes_at + 32 * i + 4, 1, 4);  // public
        set(b, classes_at + 32 * i + 8, spec.classes[i].super, 4);
        set(b, classes_at + 32 * i + 12, type_list(spec.classes[i].interfaces), 4);
        set(b, classes_at + 32 * i + 16, no_index, 4);  // no source file
    }
    for (std::size_t i = 0; i < types; ++i) {
        set(b, strings_at + 4 * i, b.size(), 4);
        put(b, spec.types[i].size(), 1);  // the UTF-16 length, below 128 here
        append(b, spec.types[i]);
        b.push_back(0);
        set(b, types_at + 4 * i, i, 4);
    }
    set(b, 0x20, b.size(), 4);
    set(b, 0x68, b.size() - data_at, 4);
    set(b, 0x6C, data_at, 4);
    return b;
}

struct ZipEntry {
    std::string name;
    Bytes data;
    bool deflate = false;
    std::vector<std::string> aliases = {};  // more central directory entries, by these names, on the same local header
    std::uint64_t claimed = 0;              // when set, both sizes the headers give, instead of the real ones
};

/// A ZIP file of the entries; with zip64, its central directory gives every size and offset in ZIP64's extra field
/// and its end in a ZIP64 record, as a writer does past 4 GiB.
Bytes zip(const std::vector<ZipEntry> &entries, bool zip64 = false) {
    Bytes out;
    Bytes directory;
    std::size_t records = 0;
    for (const ZipEntry &entry : entries) {
        Bytes packed;
        std::uint16_t method = 0;
        if (entry.deflate) {
            packed.resize(entry.data.size() + 1024);
            const std::size_t size = compression_encode_buffer(packed.data(), packed.size(), entry.data.data(),
                                                               entry.data.size(), nullptr, COMPRESSION_ZLIB);
            CHECK(size > 0);
            packed.resize(size);
            packed.shrink_to_fit();
            method = 8;
        }
        const Bytes &stored = entry.deflate ? packed : entry.data;
        const std::uint64_t stored_size = entry.claimed != 0 ? entry.claimed : stored.size();
        const std::uint64_t data_size = entry.claimed != 0 ? entry.claimed : entry.data.size();
        const std::size_t offset = out.size();
        put(out, 0x04034b50, 4);
        put(out, 20, 2);
        put(out, 0, 2);
        put(out, method, 2);
        put(out, 0, 4);  // time and date
        put(out, 0, 4);  // CRC, which the scan does not check
        put(out, stored_size, 4);
        put(out, data_size, 4);
        put(out, entry.name.size(), 2);
        put(out, 0, 2);
        append(out, entry.name);
        out.insert(out.end(), stored.begin(), stored.end());

        std::vector<std::string> names = {entry.name};
        names.insert(names.end(), entry.aliases.begin(), entry.aliases.end());
        for (const std::string &name : names) {
            ++records;
            put(directory, 0x02014b50, 4);
            put(directory, 20, 2);
            put(directory, 20, 2);
            put(directory, 0, 2);
            put(directory, method, 2);
            put(directory, 0, 4);
            put(directory, 0, 4);
            put(directory, zip64 ? 0xFFFFFFFF : stored_size, 4);
            put(directory, zip64 ? 0xFFFFFFFF : data_size, 4);
            put(directory, name.size(), 2);
            put(directory, zip64 ? 28u : 0u, 2);
            put(directory, 0, 2);
            put(directory, 0, 2);
            put(directory, 0, 2);
            put(directory, 0, 4);
            put(directory, zip64 ? 0xFFFFFFFF : offset, 4);
            append(directory, name);
            if (zip64) {
                put(directory, 0x0001, 2);
                put(directory, 24, 2);
                put(directory, data_size, 8);
                put(directory, stored_size, 8);
                put(directory, offset, 8);
            }
        }
    }
    const std::size_t directory_at = out.size();
    out.insert(out.end(), directory.begin(), directory.end());
    if (zip64) {
        const std::size_t record = out.size();
        put(out, 0x06064b50, 4);
        put(out, 44, 8);
        put(out, 45, 2);
        put(out, 45, 2);
        put(out, 0, 4);
        put(out, 0, 4);
        put(out, records, 8);
        put(out, records, 8);
        put(out, directory.size(), 8);
        put(out, directory_at, 8);
        put(out, 0x07064b50, 4);
        put(out, 0, 4);
        put(out, record, 8);
        put(out, 1, 4);
    }
    put(out, 0x06054b50, 4);
    put(out, 0, 4);
    put(out, zip64 ? 0xFFFF : records, 2);
    put(out, zip64 ? 0xFFFF : records, 2);
    put(out, zip64 ? 0xFFFFFFFF : directory.size(), 4);
    put(out, zip64 ? 0xFFFFFFFF : directory_at, 4);
    put(out, 0, 2);
    return out;
}

/// A folder of the test's files, gone at the end.
struct Scratch {
    std::string folder;
    Scratch() {
        char pattern[] = "/tmp/apkrt-gaps-XXXXXX";
        folder = ::mkdtemp(pattern);
    }
    ~Scratch() { std::filesystem::remove_all(folder); }
    std::string write(const std::string &name, const Bytes &bytes) const {
        const std::string path = folder + "/" + name;
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()),
                                                    static_cast<std::streamsize>(bytes.size()));
        return path;
    }
};

const std::vector<std::string> listed = {
    "Landroid/app/ActivityGroup;", "Landroid/net/sip/SipManager;", "Landroid/nfc/tech/IsoDep;",
    "Landroid/os/FileObserver;",   "Landroid/telecom/Call$Details;", "Landroid/telecom/Call;",
};

/// The base's first dex file: an app class, two listed types it names, one listed type it defines itself, and a type
/// Android lacks as well.
Bytes first_dex() {
    return dex({.types = {"Lcom/example/Main;", "Landroid/net/sip/SipManager;", "Ljava/awt/Color;",
                          "Landroid/app/ActivityGroup;", "Ljava/lang/Object;", "Landroid/telecom/Call;",
                          "Landroid/telecom/Call$Details;"},
                .methods = {1, 1, 0, 2},
                .fields = {{6, 4}},
                .protos = {{.returns = 1, .parameters = {5}}},
                .classes = {{.type = 0, .super = 4}, {.type = 3, .super = 4}}});
}

bool only_listed_names(const Scan &result) {
    return std::ranges::all_of(result.gaps, [](const Gap &gap) {
        std::string descriptor = "L" + gap.name + ";";
        std::ranges::replace(descriptor, '.', '/');
        return std::ranges::find(listed, descriptor) != listed.end();
    });
}

// The hostile APKs below took the scan without its bounds 4 s to 2 min each in an ASan build; with them, far below
// this, also on a loaded Mac.
using Clock = std::chrono::steady_clock;
constexpr auto quick = std::chrono::seconds(2);

/// A dex file of the most types a dex can have, all naming one string, which runs to the end of the file without its
/// NUL: `string_bytes` bytes of it.
Bytes unterminated_dex(std::size_t string_bytes) {
    const std::size_t types = 0x10000;
    const std::size_t strings_at = 0x70;
    const std::size_t types_at = strings_at + 4;
    const std::size_t data_at = types_at + 4 * types;  // the type table is all 0: string 0
    Bytes b(data_at, 0);
    std::memcpy(b.data(), "dex\n035", 8);
    set(b, 0x28, 0x12345678, 4);
    set(b, 0x38, 1, 4);
    set(b, 0x3C, strings_at, 4);
    set(b, 0x40, types, 4);
    set(b, 0x44, types_at, 4);
    set(b, strings_at, data_at, 4);
    b.push_back(0x7F);  // the UTF-16 length
    b.push_back('L');
    b.insert(b.end(), string_bytes, 'a');
    return b;
}

/// A dex file of `classes` class definitions that all name one type list as their interfaces: `list_size` times a
/// listed type.
Bytes shared_list_dex(std::size_t classes, std::size_t list_size) {
    DexSpec spec{.types = {"Lcom/example/Main;", "Landroid/os/FileObserver;"}};
    spec.classes.assign(classes, ClassDef{.type = 0});
    Bytes b = dex(spec);
    while (b.size() % 4 != 0) b.push_back(0);
    const std::size_t list_at = b.size();
    put(b, list_size, 4);
    for (std::size_t i = 0; i < list_size; ++i) put(b, 1, 2);
    const std::size_t classes_at = std::size_t{b[0x64]} | std::size_t{b[0x65]} << 8 | std::size_t{b[0x66]} << 16 |
                                   std::size_t{b[0x67]} << 24;
    for (std::size_t i = 0; i < classes; ++i) set(b, classes_at + 32 * i + 12, list_at, 4);
    return b;
}

}  // namespace

TEST(the_list_is_framework_jars_entry_sorted_and_unique_and_nothing_without_it) {
    const Scratch scratch;
    const Bytes list = text("Landroid/os/B;\nLandroid/os/A;\nnot a type\nLandroid/os/B;\n\nLandroid/os/C;");
    const std::vector<std::string> want = {"Landroid/os/A;", "Landroid/os/B;", "Landroid/os/C;"};
    const auto stored = scratch.write("stored.jar", zip({{"classes.dex", {1, 2, 3}}, {apkrt::gaps::list_entry, list}}));
    CHECK(missing_types(stored) == want);
    CHECK(missing_types(scratch.write("deflated.jar", zip({{apkrt::gaps::list_entry, list, true}}))) == want);
    CHECK(missing_types(scratch.write("old.jar", zip({{"classes.dex", {1, 2, 3}}}))).empty());
    CHECK(missing_types(scratch.folder + "/none.jar").empty());
}

TEST(a_gap_is_a_listed_type_the_apps_dex_files_name_and_do_not_define) {
    const Scratch scratch;
    // classes2.dex, deflated, names IsoDep only as the element of an array type; classes4.dex follows no classes3.dex,
    // so ART never loads it, and neither does the scan.
    const Bytes second = dex({.types = {"Lcom/example/Other;", "[[Landroid/nfc/tech/IsoDep;", "Ljava/lang/Object;"},
                              .fields = {{0, 1}},
                              .classes = {{.type = 0, .super = 2}}});
    const Bytes fourth = dex({.types = {"Landroid/os/FileObserver;"}, .methods = {0}});
    const std::string apk = scratch.write(
        "base.apk", zip({{"AndroidManifest.xml", text("<manifest/>")}, {"classes.dex", first_dex()},
                         {"classes2.dex", second, true}, {"classes4.dex", fourth}, {"lib/classes.dex", fourth}}));
    const Scan result = scan({apk}, listed);
    CHECK(result.dex_files == 2);
    CHECK(result.unreadable == 0);
    // SipManager: two method references and a prototype's return type; Call: a prototype's parameter.
    CHECK(result.gaps.size() == 4);
    if (result.gaps.size() != 4) return;
    CHECK(result.gaps[0].name == "android.net.sip.SipManager" && result.gaps[0].refs == 3);
    CHECK(result.gaps[1].name == "android.nfc.tech.IsoDep" && result.gaps[1].refs == 1);
    CHECK(result.gaps[2].name == "android.telecom.Call" && result.gaps[2].refs == 1);
    CHECK(result.gaps[3].name == "android.telecom.Call$Details" && result.gaps[3].refs == 1);
}

TEST(a_split_counts_with_the_base_and_a_type_a_split_defines_is_no_gap) {
    const Scratch scratch;
    const Bytes base = dex({.types = {"Landroid/app/ActivityGroup;", "Landroid/os/FileObserver;"}, .methods = {0, 1}});
    const Bytes split = dex({.types = {"Landroid/app/ActivityGroup;", "Ljava/lang/Object;"},
                             .classes = {{.type = 0, .super = 1}}});
    const Scan result = scan({scratch.write("base.apk", zip({{"classes.dex", base, true}})),
                              scratch.write("split_feature.apk", zip({{"classes.dex", split}})),
                              scratch.folder + "/split_gone.apk"},
                             listed);
    CHECK(result.dex_files == 2);
    CHECK(result.gaps.size() == 1);
    if (result.gaps.size() == 1) CHECK(result.gaps[0].name == "android.os.FileObserver" && result.gaps[0].refs == 1);
}

TEST(a_zip64_apk_is_read_as_any_other) {
    const Scratch scratch;
    const Scan result = scan({scratch.write("base.apk", zip({{"classes.dex", first_dex(), true}}, true))}, listed);
    CHECK(result.dex_files == 1);
    CHECK(result.gaps.size() == 3);
}

TEST(the_lines_name_the_gaps_most_referenced_first_then_the_summary) {
    const Scan two{.gaps = {{"android.net.sip.SipManager", 3}, {"android.telecom.Call", 1}}, .dex_files = 2};
    const std::vector<std::string> two_lines = {
        "I/apkrt   : gap class android.net.sip.SipManager (refs 3)\n",
        "I/apkrt   : gap class android.telecom.Call (refs 1)\n",
        "I/apkrt   : gap scan: 2 missing Android types in 2 dex files (14 ms)\n",
    };
    CHECK(lines(two, 14) == two_lines);
    const Scan one{.gaps = {{"android.app.TabActivity", 0}}, .dex_files = 1, .unreadable = 1};
    const std::vector<std::string> one_lines = {
        "I/apkrt   : gap class android.app.TabActivity (refs 0)\n",
        "I/apkrt   : gap scan: 1 missing Android type in 1 dex file, 1 unreadable (0 ms)\n",
    };
    CHECK(lines(one, 0) == one_lines);
    const std::vector<std::string> none_lines = {
        "I/apkrt   : gap scan: 0 missing Android types in 0 dex files (5 ms)\n",
    };
    CHECK(lines(Scan{}, 5) == none_lines);
    Scan many{.dex_files = 3};
    for (std::size_t i = 0; i <= apkrt::gaps::max_gap_lines; ++i) {
        many.gaps.push_back({"android.x.T" + std::to_string(i), 1});
    }
    const auto capped = lines(many, 1);
    CHECK(capped.size() == apkrt::gaps::max_gap_lines + 2);
    CHECK(capped[apkrt::gaps::max_gap_lines] == "I/apkrt   : gap scan: 1 more not listed\n");
    CHECK(capped.back() == "I/apkrt   : gap scan: 201 missing Android types in 3 dex files (1 ms)\n");
}

TEST(a_cut_or_damaged_apk_or_dex_file_is_skipped_and_never_read_outside) {
    const Scratch scratch;
    const Bytes whole_dex = first_dex();
    for (std::size_t size = 0; size < whole_dex.size(); ++size) {
        const Bytes cut(whole_dex.begin(), whole_dex.begin() + static_cast<std::ptrdiff_t>(size));
        const Scan result = scan({scratch.write("cut.apk", zip({{"classes.dex", cut}}))}, listed);
        CHECK(result.dex_files + result.unreadable == 1);
        CHECK(only_listed_names(result));
    }
    for (std::size_t at = 0; at < whole_dex.size(); ++at) {
        Bytes damaged = whole_dex;
        damaged[at] = static_cast<std::uint8_t>(~damaged[at]);
        const Scan result = scan({scratch.write("damaged.apk", zip({{"classes.dex", damaged, at % 2 == 0}}))}, listed);
        CHECK(result.dex_files + result.unreadable == 1);
        CHECK(only_listed_names(result));
    }
    for (const bool zip64 : {false, true}) {
        const Bytes whole_zip = zip({{"classes.dex", whole_dex, true}, {"classes2.dex", whole_dex}}, zip64);
        for (std::size_t size = 0; size < whole_zip.size(); ++size) {
            const Bytes cut(whole_zip.begin(), whole_zip.begin() + static_cast<std::ptrdiff_t>(size));
            CHECK(only_listed_names(scan({scratch.write("cut.zip", cut)}, listed)));
        }
        for (std::size_t at = 0; at < whole_zip.size(); ++at) {
            Bytes damaged = whole_zip;
            damaged[at] = static_cast<std::uint8_t>(~damaged[at]);
            CHECK(only_listed_names(scan({scratch.write("damaged.zip", damaged)}, listed)));
        }
    }
}

TEST(a_string_without_its_nul_that_every_type_names_costs_what_a_short_one_does) {
    const Scratch scratch;
    const std::string apk = scratch.write("base.apk", zip({{"classes.dex", unterminated_dex(std::size_t{4} << 20)}}));
    const auto begun = Clock::now();
    const Scan result = scan({apk}, listed);
    CHECK(Clock::now() - begun < quick);
    CHECK(result.dex_files == 1);
    CHECK(result.gaps.empty());
}

TEST(a_dex_whose_classes_all_name_one_long_type_list_is_unreadable) {
    const Scratch scratch;
    const std::string apk = scratch.write("base.apk", zip({{"classes.dex", shared_list_dex(1024, 1 << 20), true}}));
    const auto begun = Clock::now();
    const Scan result = scan({apk}, listed);
    CHECK(Clock::now() - begun < quick);
    CHECK(result.dex_files == 0);
    CHECK(result.unreadable == 1);
    CHECK(result.gaps.empty());
}

TEST(central_directory_entries_on_one_local_header_are_read_once) {
    const Scratch scratch;
    // classes.dex, then classes2.dex to classes1000.dex on its local header: 16 MiB, deflated, each.
    Bytes padded = first_dex();
    padded.resize(std::size_t{16} << 20);
    std::vector<std::string> aliases;
    for (int number = 2; number <= 1000; ++number) aliases.push_back(std::format("classes{}.dex", number));
    const std::string apk = scratch.write("base.apk", zip({{"classes.dex", padded, true, aliases}}));
    const auto begun = Clock::now();
    const Scan result = scan({apk}, listed);
    CHECK(Clock::now() - begun < quick);
    CHECK(result.dex_files == 1);
    CHECK(result.unreadable == 999);
    CHECK(result.gaps.size() == 3);
}

TEST(a_dex_entry_past_its_bound_or_past_the_total_is_not_read) {
    const Scratch scratch;
    // A deflated dex file of max_dex_bytes is read; one byte more, it is not. (One copy of its bytes at a time.)
    std::string at_bound;
    std::string past_bound;
    {
        std::vector<ZipEntry> one(1);
        one[0] = {.name = "classes.dex", .data = first_dex(), .deflate = true};
        one[0].data.reserve(apkrt::gaps::max_dex_bytes + 1);
        one[0].data.resize(apkrt::gaps::max_dex_bytes);
        at_bound = scratch.write("at.apk", zip(one));
        one[0].data.push_back(0);
        past_bound = scratch.write("past.apk", zip(one));
    }
    auto begun = Clock::now();
    const Scan read = scan({at_bound}, listed);
    const Scan not_read = scan({past_bound}, listed);
    CHECK(Clock::now() - begun < quick);
    CHECK(read.dex_files == 1 && read.unreadable == 0);
    CHECK(not_read.dex_files == 0 && not_read.unreadable == 1);
    // Four stored entries whose headers claim an eighth of max_total_dex_bytes (packed and inflated alike: a quarter
    // each) use the total up, though they cannot be read: a small dex file after them, in a split, is past it.
    constexpr std::uint64_t eighth = apkrt::gaps::max_total_dex_bytes / 8;
    static_assert(eighth <= apkrt::gaps::max_dex_bytes);
    const std::string base = scratch.write(
        "base.apk", zip({{"classes.dex", {1}, false, {}, eighth}, {"classes2.dex", {2}, false, {}, eighth},
                         {"classes3.dex", {3}, false, {}, eighth}, {"classes4.dex", {4}, false, {}, eighth}}));
    const std::string split = scratch.write("split.apk", zip({{"classes.dex", first_dex()}}));
    begun = Clock::now();
    const Scan past_total = scan({base, split}, listed);
    CHECK(Clock::now() - begun < quick);
    CHECK(past_total.dex_files == 0);
    CHECK(past_total.unreadable == 5);
    CHECK(scan({split}, listed).dex_files == 1);
}

/// Descriptor 2 goes into a pipe while this lives, as game mode's session log takes it (app/Sources/Session/
/// SessionLogTap.swift), and comes back at restore(): a failed CHECK's line goes to the real one.
class Stderr {
public:
    Stderr() {
        int ends[2] = {-1, -1};
        if (::pipe(ends) != 0) return;
        reading_ = ends[0];
        ::fcntl(reading_, F_SETFD, FD_CLOEXEC);
        saved_ = ::dup(STDERR_FILENO);
        ::dup2(ends[1], STDERR_FILENO);
        ::close(ends[1]);
    }
    ~Stderr() {
        restore();
        if (reading_ >= 0) ::close(reading_);
    }
    Stderr(const Stderr &) = delete;
    Stderr &operator=(const Stderr &) = delete;

    void restore() {
        if (saved_ < 0) return;
        ::dup2(saved_, STDERR_FILENO);
        ::close(saved_);
        saved_ = -1;
    }

    /// What came, until it holds `last` or `wait` passed.
    std::string until(std::string_view last, std::chrono::milliseconds wait) {
        std::string text;
        const auto end = Clock::now() + wait;
        while (reading_ >= 0 && text.find(last) == std::string::npos && Clock::now() < end) {
            pollfd ready{.fd = reading_, .events = POLLIN, .revents = 0};
            if (::poll(&ready, 1, 20) <= 0) continue;
            char buffer[4096];
            const ssize_t got = ::read(reading_, buffer, sizeof buffer);
            if (got > 0) text.append(buffer, static_cast<std::size_t>(got));
        }
        return text;
    }

    /// What came within a moment: a line written before the call returned is in the pipe already.
    std::string now() { return until("\x01none", std::chrono::milliseconds(100)); }

private:
    int reading_ = -1;
    int saved_ = -1;
};

/// The guest paths of an app's start in game mode (importer/APKKit/Sources/APKSession/GuestStart.swift, javaApp):
/// /data and /system folders, base.apk a file mounted on its own in the code path, through apkrt_mount as the app
/// mounts them, and the arguments it starts app_process64 with.
struct GameModeStart {
    static constexpr std::string_view code_path = "/data/app/~~c29tZQ==/com.example.app-c29tZQ==";
    std::vector<std::string> arguments;
    bool mounted = true;

    GameModeStart(const Scratch &scratch, const Bytes &framework_jar, const Bytes &apk) {
        std::filesystem::create_directories(scratch.folder + "/Guest/system/framework");
        std::filesystem::create_directories(scratch.folder + "/data");
        scratch.write("Guest/system/framework/framework.jar", framework_jar);
        const std::string installed = scratch.write("base.apk", apk);
        const std::string base = std::string(code_path) + "/base.apk";
        char error[256] = {};
        mounted = apkrt_mount("/data", (scratch.folder + "/data").c_str(), error, sizeof error) == 0 &&
                  apkrt_mount(base.c_str(), installed.c_str(), error, sizeof error) == 0 &&
                  apkrt_mount("/system", (scratch.folder + "/Guest/system").c_str(), error, sizeof error) == 0;
        arguments = {"/system/bin/app_process64", "--nice-name=com.example.app", "--package", "com.example.app",
                     "--apk", base, "--library-path", std::string(code_path) + "/lib/arm64",
                     "--data-dir", "/data/user/0/com.example.app"};
    }
    ~GameModeStart() { apkrt::vfs::reset(); }
    GameModeStart(const GameModeStart &) = delete;
    GameModeStart &operator=(const GameModeStart &) = delete;
};

/// MINATO_LOADER_LOG as game mode sets it (app/Sources/Session/RuntimeSession.swift), unset again at the end.
struct LoaderLog {
    LoaderLog() { ::setenv("MINATO_LOADER_LOG", "1", 1); }
    ~LoaderLog() { ::unsetenv("MINATO_LOADER_LOG"); }
};

bool has(const std::string &text, std::string_view part) { return text.find(part) != std::string::npos; }

std::string list_text() {
    std::string text;
    for (const std::string &descriptor : listed) text += descriptor + "\n";
    return text;
}

TEST(a_java_apps_start_in_game_mode_writes_the_reading_line_its_gaps_and_the_summary_to_descriptor_2) {
    const Scratch scratch;
    const GameModeStart start(scratch, zip({{apkrt::gaps::list_entry, text(list_text())}}),
                              zip({{"classes.dex", first_dex(), true}}));
    CHECK(start.mounted);
    const LoaderLog loader_log;
    Stderr err;
    // The environment the runtime gives the program (program.cpp launch): init's, BOOTCLASSPATH's framework.jar too.
    apkrt::gaps::start(start.arguments, apkrt::environment::at_start({}));
    const std::string text = err.until("I/apkrt   : gap scan: 3 missing", std::chrono::seconds(10));
    err.restore();
    CHECK(text.starts_with("I/apkrt   : gap scan: reading 1 APK file\n"));
    CHECK(has(text, "I/apkrt   : gap class android.net.sip.SipManager (refs 3)\n"));
    CHECK(has(text, "I/apkrt   : gap scan: 3 missing Android types in 1 dex file ("));
}

TEST(a_java_apps_start_that_cannot_scan_says_why_and_other_starts_stay_silent) {
    const Scratch scratch;
    const Bytes jar = zip({{apkrt::gaps::list_entry, text(list_text())}});
    const GameModeStart start(scratch, jar, zip({{"classes.dex", first_dex()}}));
    CHECK(start.mounted);
    const auto environment = apkrt::environment::at_start({});
    std::vector<std::string> no_apk = start.arguments;
    no_apk[5] = "/data/app/elsewhere/base.apk";  // under /data: a host path, though not the installed APK's
    std::vector<std::string> unmounted = start.arguments;
    unmounted[5] = "/nowhere/base.apk";
    std::vector<std::string> native = start.arguments;
    native[0] = "/system/bin/activity-host";
    std::string without_log;
    std::string not_mounted;
    std::string no_jar;
    std::string not_app_process;
    std::string other_jar;
    {
        ::unsetenv("MINATO_LOADER_LOG");
        Stderr err;
        apkrt::gaps::start(start.arguments, environment);
        without_log = err.now();
    }
    const LoaderLog loader_log;
    {
        Stderr err;
        apkrt::gaps::start(unmounted, environment);
        not_mounted = err.now();
        apkrt::gaps::start(start.arguments, {"BOOTCLASSPATH=/apex/com.android.art/javalib/core-oj.jar"});
        no_jar = err.now();
        apkrt::gaps::start(native, environment);
        not_app_process = err.now();
        apkrt::gaps::start(start.arguments, {"BOOTCLASSPATH=/elsewhere/framework.jar"});
        other_jar = err.now();
    }
    CHECK(without_log.empty());
    CHECK(not_mounted == "I/apkrt   : gap scan: skipped, no --apk or --split on a mount\n");
    CHECK(no_jar == "I/apkrt   : gap scan: skipped, no framework.jar of BOOTCLASSPATH on a mount\n");
    CHECK(not_app_process.empty());
    CHECK(other_jar == "I/apkrt   : gap scan: skipped, no framework.jar of BOOTCLASSPATH on a mount\n");
    // An APK path under a mounted folder is the scan's to read: it reads it and finds no dex file there.
    {
        Stderr err;
        apkrt::gaps::start(no_apk, environment);
        const std::string text = err.until("I/apkrt   : gap scan: 0 missing", std::chrono::seconds(10));
        err.restore();
        CHECK(text.starts_with("I/apkrt   : gap scan: reading 1 APK file\n"));
        CHECK(has(text, "I/apkrt   : gap scan: 0 missing Android types in 0 dex files ("));
    }
}

int main() { return apk::testing::run_all(); }
