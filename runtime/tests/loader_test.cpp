// Checks the parts of the loader that work on plain memory: relocations and the Linux start stack
// (ADR-0019); and on small containers the converter makes, the version check and the island table
// (ADR-0020 X4). Programs are loaded and run end to end by the fixture tests.
#include "hwcap.h"
#include "islands.h"
#include "loader.h"

#include "apkconv/codesign.h"
#include "apkconv/container.h"
#include "check.h"
#include "elf_builder.h"

#include <mach-o/loader.h>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using apkrt::loader::Range;

std::filesystem::path scratch;

// Linux auxv types (include/uapi/linux/auxvec.h).
constexpr std::uint64_t at_null = 0;
constexpr std::uint64_t at_phdr = 3;
constexpr std::uint64_t at_phent = 4;
constexpr std::uint64_t at_phnum = 5;
constexpr std::uint64_t at_pagesz = 6;
constexpr std::uint64_t at_base = 7;
constexpr std::uint64_t at_entry = 9;
constexpr std::uint64_t at_uid = 11;
constexpr std::uint64_t at_euid = 12;
constexpr std::uint64_t at_gid = 13;
constexpr std::uint64_t at_egid = 14;
constexpr std::uint64_t at_platform = 15;
constexpr std::uint64_t at_hwcap = 16;
constexpr std::uint64_t at_secure = 23;
constexpr std::uint64_t at_random = 25;
constexpr std::uint64_t at_hwcap2 = 26;
constexpr std::uint64_t at_execfn = 31;
constexpr std::uint64_t at_sysinfo_ehdr = 33;

constexpr std::uint32_t pt_load = 1;
constexpr std::uint32_t pt_note = 4;
constexpr std::uint32_t pt_phdr = 6;

struct ProgramHeader {
    std::uint32_t type;
    std::uint32_t flags;
    std::uint64_t offset;
    std::uint64_t vaddr;
    std::uint64_t paddr;
    std::uint64_t file_size;
    std::uint64_t memory_size;
    std::uint64_t alignment;
};
static_assert(sizeof(ProgramHeader) == 56);

TEST(relr_relocates_addresses_and_bitmaps) {
    // 128 words of "image" at ELF address 0x1000; the bias is the host address of ELF address 0.
    std::vector<std::uint64_t> memory(128);
    for (std::size_t index = 0; index < memory.size(); ++index) memory[index] = 0x100 * index;
    const auto bias = reinterpret_cast<std::uint64_t>(memory.data()) - 0x1000;

    // An address entry (0x1008), then a bitmap for the 63 words after it: bits 1 and 3 set, so
    // 0x1010 and 0x1020; then a second bitmap for the next 63 words: bit 1, so 0x1010 + 63 * 8.
    const std::uint64_t table[] = {0x1008, (0b101 << 1) | 1, (0b1 << 1) | 1};
    apkrt::loader::apply_relr(table, bias, Range{0x1000, 0x1400});

    CHECK(memory[0] == 0);                      // untouched
    CHECK(memory[1] == 0x100 + bias);           // 0x1008
    CHECK(memory[2] == 0x200 + bias);           // 0x1010
    CHECK(memory[3] == 0x300);                  // not in the bitmap
    CHECK(memory[4] == 0x400 + bias);           // 0x1020
    CHECK(memory[2 + 63] == 0x100 * 65 + bias);  // 0x1010 + 63 * 8
    CHECK(memory[3 + 63] == 0x100 * 66);
}

TEST(relr_refuses_addresses_outside_the_writable_range) {
    std::vector<std::uint64_t> memory(16);
    const auto bias = reinterpret_cast<std::uint64_t>(memory.data()) - 0x1000;
    const std::uint64_t outside[] = {0x0ff8};
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::apply_relr(outside, bias, Range{0x1000, 0x1080}),
                 "outside the writable");
    const std::uint64_t at_end[] = {0x1080};
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::apply_relr(at_end, bias, Range{0x1000, 0x1080}),
                 "outside the writable");
}

TEST(rela_applies_relative_relocations_only) {
    std::vector<std::uint64_t> memory(4, 0xdead);
    const auto bias = reinterpret_cast<std::uint64_t>(memory.data()) - 0x2000;
    const apkrt::loader::Rela relative[] = {{0x2008, 1027 /* R_AARCH64_RELATIVE */, 0x40}, {0x2010, 0, 0}};
    apkrt::loader::apply_rela(relative, bias, Range{0x2000, 0x2020});
    CHECK(memory[0] == 0xdead);
    CHECK(memory[1] == bias + 0x40);
    CHECK(memory[2] == 0xdead);  // R_AARCH64_NONE

    const apkrt::loader::Rela symbolic[] = {{0x2008, (1ull << 32) | 1025 /* R_AARCH64_GLOB_DAT */, 0}};
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::apply_rela(symbolic, bias, Range{0x2000, 0x2020}),
                 "1025");
}

TEST(rela_resolves_symbols_through_the_resolver) {
    std::vector<std::uint64_t> memory(6, 0xdead);
    const auto bias = reinterpret_cast<std::uint64_t>(memory.data()) - 0x3000;
    // Symbol 1 resolves to 0x5000, symbol 2 is an undefined weak one (0); nothing else exists.
    const auto resolve = [](std::uint32_t symbol) -> std::uint64_t {
        if (symbol == 1) return 0x5000;
        if (symbol == 2) return 0;
        throw apkrt::loader::LoadError("no such symbol");
    };
    const apkrt::loader::Rela entries[] = {
        {0x3000, (1ull << 32) | 257 /* R_AARCH64_ABS64 */, 0x10},
        {0x3008, (1ull << 32) | 1025 /* R_AARCH64_GLOB_DAT */, 0x8},
        {0x3010, (1ull << 32) | 1026 /* R_AARCH64_JUMP_SLOT */, 0},
        {0x3018, (2ull << 32) | 1025 /* R_AARCH64_GLOB_DAT */, 0},
        {0x3020, 1027 /* R_AARCH64_RELATIVE */, 0x40},
    };
    apkrt::loader::apply_rela(entries, bias, Range{0x3000, 0x3030}, resolve);
    CHECK(memory[0] == 0x5010);  // S + A
    CHECK(memory[1] == 0x5008);
    CHECK(memory[2] == 0x5000);
    CHECK(memory[3] == 0);       // undefined weak
    CHECK(memory[4] == bias + 0x40);
    CHECK(memory[5] == 0xdead);

    // Android's linker refuses copy relocations, and so do we; unknown types name themselves.
    const apkrt::loader::Rela copy[] = {{0x3000, (1ull << 32) | 1024 /* R_AARCH64_COPY */, 0}};
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::apply_rela(copy, bias, Range{0x3000, 0x3030}, resolve),
                 "R_AARCH64_COPY");
    const apkrt::loader::Rela unknown[] = {{0x3000, (1ull << 32) | 999, 0}};
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::apply_rela(unknown, bias, Range{0x3000, 0x3030}, resolve),
                 "999");
    // A symbolic relocation outside the writable part is refused before the symbol is looked up.
    const apkrt::loader::Rela outside[] = {{0x2ff8, (3ull << 32) | 257, 0}};
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::apply_rela(outside, bias, Range{0x3000, 0x3030}, resolve),
                 "outside");
}

/// An APS2 table (Android's packed relocations) from its numbers, each written as a signed LEB128.
std::vector<std::byte> aps2(std::initializer_list<std::int64_t> numbers) {
    std::vector<std::byte> table{std::byte{'A'}, std::byte{'P'}, std::byte{'S'}, std::byte{'2'}};
    for (auto value : numbers) {
        for (bool more = true; more;) {
            auto byte = static_cast<std::uint8_t>(value & 0x7f);
            value >>= 7;
            more = !((value == 0 && (byte & 0x40) == 0) || (value == -1 && (byte & 0x40) != 0));
            table.push_back(static_cast<std::byte>(more ? byte | 0x80 : byte));
        }
    }
    return table;
}

constexpr std::int64_t by_info = 1, by_delta = 2, by_addend = 4, has_addend = 8;

TEST(a_packed_table_applies_as_its_rela_twin) {
    // Symbol 1 resolves to 0x5000, symbol 2 is an undefined weak one; IRELATIVE goes to `other`.
    const auto resolve = [](std::uint32_t symbol) -> std::uint64_t { return symbol == 1 ? 0x5000 : 0; };
    const auto other = [](const apkrt::loader::Rela &entry, std::uint64_t *target) {
        if (static_cast<std::uint32_t>(entry.info) != 1032 /* R_AARCH64_IRELATIVE */) return false;
        *target = 0x1234;
        return true;
    };
    const apkrt::loader::Rela plain[] = {
        {0x3000, (1ull << 32) | 257 /* R_AARCH64_ABS64 */, 0x10},
        {0x3008, (1ull << 32) | 1025 /* R_AARCH64_GLOB_DAT */, 0x8},
        {0x3010, (1ull << 32) | 1026 /* R_AARCH64_JUMP_SLOT */, 0},
        {0x3018, (2ull << 32) | 1025, 0},
        {0x3020, 1027 /* R_AARCH64_RELATIVE */, 0x40}, {0x3028, 1027, 0x40}, {0x3030, 1027, 0x40}, {0x3038, 1027, 0x40},
        {0x3040, 1027, 0x48}, {0x3050, 1027, 0x50},
        {0x3058, 1032, 0},
    };
    // The same eleven relocations packed as lld packs them: a group whose relocations read their info and addend, one
    // that shares everything (one run), one that shares its info, and one that shares nothing.
    const auto packed = aps2({11, 0x2ff8,
                              4, has_addend | by_delta, 8,
                              (1ll << 32) | 257, 0x10, (1ll << 32) | 1025, -8, (1ll << 32) | 1026, -8,
                              (2ll << 32) | 1025, 0,
                              4, has_addend | by_addend | by_delta | by_info, 8, 1027, 0x40,
                              2, has_addend | by_info, 1027, 8, 8, 0x10, 8,
                              1, 0, 8, 1032});
    std::vector<std::uint64_t> from_rela(12, 0xdead), from_packed(12, 0xdead);
    const auto rela_bias = reinterpret_cast<std::uint64_t>(from_rela.data()) - 0x3000;
    const auto packed_bias = reinterpret_cast<std::uint64_t>(from_packed.data()) - 0x3000;
    apkrt::loader::apply_rela(plain, rela_bias, Range{0x3000, 0x3060}, resolve, other);
    apkrt::loader::apply_packed(packed, packed_bias, Range{0x3000, 0x3060}, resolve, other);
    for (std::size_t word = 0; word < 12; ++word) {
        const auto relative = [&](std::uint64_t value, std::uint64_t bias) { return value - bias; };
        const bool biased = word >= 4 && word <= 10 && word != 9;  // the RELATIVE words hold bias + addend
        CHECK((biased ? relative(from_packed[word], packed_bias) : from_packed[word]) ==
              (biased ? relative(from_rela[word], rela_bias) : from_rela[word]));
    }
    CHECK(from_packed[0] == 0x5010);
    CHECK(from_packed[3] == 0);
    CHECK(from_packed[7] == packed_bias + 0x40);
    CHECK(from_packed[8] == packed_bias + 0x48);
    CHECK(from_packed[9] == 0xdead);  // 0x3048: no relocation
    CHECK(from_packed[10] == packed_bias + 0x50);
    CHECK(from_packed[11] == 0x1234);

    // Every relocation as one RELA entry, in the table's order.
    std::vector<apkrt::loader::Rela> seen;
    apkrt::loader::for_each_packed(packed, Range{0x3000, 0x3060}, [&](const apkrt::loader::Rela &entry) {
        seen.push_back(entry);
    });
    CHECK(seen.size() == std::size(plain));
    for (std::size_t index = 0; index < seen.size() && index < std::size(plain); ++index) {
        CHECK(seen[index].offset == plain[index].offset && seen[index].info == plain[index].info &&
              seen[index].addend == plain[index].addend);
    }
}

TEST(a_packed_table_keeps_android_s_addends_and_offsets) {
    std::vector<std::uint64_t> memory(4, 0xdead);
    const auto bias = reinterpret_cast<std::uint64_t>(memory.data()) - 0x1000;
    // A relocation with its own addend (0x30); a group that shares an addend without having one (Android's linker
    // starts it at 0) and steps back, as lld's non-relative relocations do after the relative ones; a group without
    // addends (0).
    const auto packed = aps2({3, 0x1010,
                              1, has_addend | by_info, 1027, 8, 0x30,
                              1, by_addend | by_delta | by_info, -0x18, 1027,
                              1, by_info, 1027, 8});
    apkrt::loader::apply_packed(packed, bias, Range{0x1000, 0x1020});
    CHECK(memory[3] == bias + 0x30);
    CHECK(memory[0] == bias);
    CHECK(memory[1] == bias);
    CHECK(memory[2] == 0xdead);
    // No table, nothing to do.
    apkrt::loader::apply_packed({}, bias, Range{0x1000, 0x1020});
}

TEST(a_packed_table_that_cannot_be_read_is_refused) {
    std::vector<std::uint64_t> memory(4, 0xdead);
    const auto bias = reinterpret_cast<std::uint64_t>(memory.data()) - 0x1000;
    const Range writable{0x1000, 0x1020};  // four words
    const auto apply = [&](const std::vector<std::byte> &table) { apkrt::loader::apply_packed(table, bias, writable); };
    auto wrong_magic = aps2({1, 0x0ff8, 1, by_delta | by_info, 8, 1027});
    wrong_magic[3] = std::byte{'1'};
    CHECK_THROWS(apkrt::loader::LoadError, apply(wrong_magic), "does not start with APS2");
    CHECK_THROWS(apkrt::loader::LoadError, apply(aps2({2, 0x0ff8, 1})), "ends inside a number");
    auto eleven_bytes = aps2({});
    for (int index = 0; index < 10; ++index) eleven_bytes.push_back(std::byte{0x80});
    eleven_bytes.push_back(std::byte{0});
    CHECK_THROWS(apkrt::loader::LoadError, apply(eleven_bytes), "longer than 64 bits");
    CHECK_THROWS(apkrt::loader::LoadError, apply(aps2({1, 0x0ff8, 0, 0})), "a group holds no relocations");
    CHECK_THROWS(apkrt::loader::LoadError, apply(aps2({1, 0x0ff8, 2, by_delta | by_info, 8, 1027})),
                 "runs past the count");
    // Millions promised in a few bytes: refused before any of them is walked.
    CHECK_THROWS(apkrt::loader::LoadError,
                 apply(aps2({5'000'000, 0x0ff8, 5'000'000, by_delta | by_info, 8, 1027})),
                 "more relocations than the image has writable words");
    // Offsets that wrap around 2^64 inside one group.
    CHECK_THROWS(apkrt::loader::LoadError, apply(aps2({2, -16, 2, by_delta | by_info, 8, 1027})),
                 "wrap around");
    // A relocation outside the writable part, as for RELA.
    CHECK_THROWS(apkrt::loader::LoadError, apply(aps2({1, 0x1100, 1, by_delta | by_info, 8, 1027})), "outside");
    CHECK(memory[0] == 0xdead && memory[1] == 0xdead && memory[2] == 0xdead && memory[3] == 0xdead);
}

/// What a Linux program sees at its entry: argc at sp, then argv, envp and auxv.
struct StartView {
    std::uint64_t argc;
    std::vector<std::string> argv;
    std::vector<std::string> envp;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> auxv;

    std::uint64_t aux(std::uint64_t type) const {
        for (const auto &[key, value] : auxv) {
            if (key == type) return value;
        }
        return ~std::uint64_t{0};
    }
};

StartView read_start_stack(std::uint64_t stack_pointer) {
    const auto *words = reinterpret_cast<const std::uint64_t *>(stack_pointer);
    StartView view;
    view.argc = *words++;
    for (std::uint64_t index = 0; index < view.argc; ++index) view.argv.emplace_back(reinterpret_cast<const char *>(*words++));
    CHECK(*words++ == 0);
    while (*words != 0) view.envp.emplace_back(reinterpret_cast<const char *>(*words++));
    ++words;
    for (;;) {
        const auto type = *words++;
        const auto value = *words++;
        view.auxv.emplace_back(type, value);
        if (type == at_null) break;
    }
    return view;
}

TEST(the_start_stack_looks_like_linux_built_it) {
    ProgramHeader headers[] = {
        {pt_phdr, 4, 0x40, 0x40, 0x40, 3 * 56, 3 * 56, 8},
        {pt_load, 5, 0, 0, 0, 0x300, 0x300, 0x4000},
        {pt_note, 4, 0x270, 0x270, 0x270, 0x20, 0x20, 4},
    };
    std::vector<std::byte> stack(64 * 1024);
    const auto bias = std::uint64_t{0x7'0000'0000};
    const apkrt::loader::StartInfo start{
        .arguments = {"/data/app/hello", "--flag"},
        .environment = {"ANDROID_ROOT=/system", "LANG=en_US.UTF-8"},
        .program_headers = std::span(reinterpret_cast<const std::byte *>(headers), sizeof headers),
        .program_header_count = 3,
        .bias = bias,
        .entry = bias + 0x200,
        .static_program = true,
    };
    const auto stack_pointer = apkrt::loader::build_start_stack(start, stack);

    CHECK(stack_pointer % 16 == 0);
    const auto stack_begin = reinterpret_cast<std::uint64_t>(stack.data());
    CHECK(stack_pointer >= stack_begin && stack_pointer < stack_begin + stack.size());

    const auto view = read_start_stack(stack_pointer);
    CHECK(view.argc == 2);
    CHECK(view.argv == (std::vector<std::string>{"/data/app/hello", "--flag"}));
    CHECK(view.envp == (std::vector<std::string>{"ANDROID_ROOT=/system", "LANG=en_US.UTF-8"}));
    CHECK(view.aux(at_pagesz) == 16384);  // ADR-0007
    CHECK(view.aux(at_entry) == bias + 0x200);
    CHECK(view.aux(at_base) == 0);
    CHECK(view.aux(at_phent) == 56);
    // linker64's base, which the runtime knows once ld-android.so is loaded: only AT_BASE changes.
    apkrt::loader::set_interpreter_base(stack_pointer, 0x7'1234'0000);
    CHECK(read_start_stack(stack_pointer).aux(at_base) == 0x7'1234'0000);
    CHECK(read_start_stack(stack_pointer).aux(at_entry) == bias + 0x200 && read_start_stack(stack_pointer).argc == 2);
    apkrt::loader::set_interpreter_base(stack_pointer, 0);
    // The vDSO's header: first in the vector, as arm64's ARCH_DLINFO puts it, 0 until the runtime loaded the vDSO.
    CHECK(view.aux(at_sysinfo_ehdr) == 0);
    CHECK(view.auxv.front().first == at_sysinfo_ehdr);
    apkrt::loader::set_vdso(stack_pointer, 0x7'5678'0000);
    CHECK(read_start_stack(stack_pointer).aux(at_sysinfo_ehdr) == 0x7'5678'0000);
    CHECK(read_start_stack(stack_pointer).aux(at_base) == 0);
    apkrt::loader::set_vdso(stack_pointer, 0);
    CHECK(view.aux(at_phnum) == 3);
    CHECK(view.aux(at_secure) == 0);
    // ADR-0039 decision 3: the app uid, also as the gid.
    CHECK(view.aux(at_uid) == 10100 && view.aux(at_euid) == 10100);
    CHECK(view.aux(at_gid) == 10100 && view.aux(at_egid) == 10100);
    // The device's CPU features under ADR-0047 (runtime.hwcap checks the table), never CPUID, SVE or SME.
    CHECK(view.aux(at_hwcap) == apkrt::hwcap::guest().hwcap && view.aux(at_hwcap2) == apkrt::hwcap::guest().hwcap2);
    CHECK((view.aux(at_hwcap) & 0b11) == 0b11 && (view.aux(at_hwcap) & (1u << 11 | 1u << 22)) == 0);
    CHECK(std::string(reinterpret_cast<const char *>(view.aux(at_platform))) == "aarch64");
    CHECK(std::string(reinterpret_cast<const char *>(view.aux(at_execfn))) == "/data/app/hello");

    // Sixteen random bytes that are not all zero.
    const auto *random = reinterpret_cast<const std::uint8_t *>(view.aux(at_random));
    bool any = false;
    for (int index = 0; index < 16; ++index) any = any || random[index] != 0;
    CHECK(any);

    // A static program gets its program headers at absolute addresses, because the static libc
    // assumes a load bias of 0 (it reads PT_NOTE and PT_TLS at p_vaddr). PT_PHDR points at the copy.
    const auto phdr = view.aux(at_phdr);
    CHECK(phdr % 8 == 0);
    ProgramHeader seen[3];
    std::memcpy(seen, reinterpret_cast<const void *>(phdr), sizeof seen);
    CHECK(seen[0].type == pt_phdr && seen[0].vaddr == phdr && seen[0].paddr == phdr);
    CHECK(seen[1].type == pt_load && seen[1].vaddr == bias && seen[1].offset == 0);
    CHECK(seen[2].type == pt_note && seen[2].vaddr == bias + 0x270 && seen[2].memory_size == 0x20);
}

// The strings lie in order, as Linux's exec copies them (fs/exec.c): argv's from argv[0] on, envp's right after
// them, then AT_EXECFN's. AndroidRuntime::setArgv0 clears the arguments as one block, from argv[0] to the end of
// the last one, and /proc/self/cmdline reads that block.
TEST(the_start_strings_lie_in_order_as_linux_copies_them) {
    std::vector<std::byte> stack(64 * 1024);
    const apkrt::loader::StartInfo start{
        .arguments = {"/system/bin/app_process64", "-Xzygote", "/system/bin", "--application"},
        .environment = {"ANDROID_ROOT=/system", "ANDROID_DATA=/data"},
        .program_headers = {},
        .program_header_count = 0,
        .bias = 0,
        .entry = 0,
        .static_program = false,
    };
    const auto stack_pointer = apkrt::loader::build_start_stack(start, stack);
    const auto *words = reinterpret_cast<const std::uint64_t *>(stack_pointer);
    CHECK(words[0] == 4 && words[5] == 0 && words[8] == 0);
    const std::uint64_t strings[] = {words[1], words[2], words[3], words[4], words[6], words[7],
                                     read_start_stack(stack_pointer).aux(at_execfn)};
    for (std::size_t index = 1; index < std::size(strings); ++index) {
        // Each string starts where the one before it ends.
        const auto *before = reinterpret_cast<const char *>(strings[index - 1]);
        CHECK(strings[index] == strings[index - 1] + std::strlen(before) + 1);
    }
}

TEST(a_start_stack_that_does_not_fit_is_refused) {
    std::vector<std::byte> stack(256);
    const apkrt::loader::StartInfo start{
        .arguments = {std::string(1000, 'a')},
        .environment = {},
        .program_headers = {},
        .program_header_count = 0,
        .bias = 0,
        .entry = 0,
        .static_program = false,
    };
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::build_start_stack(start, stack), "start stack");
}

/// A static program with a thread pointer read, two uses of x18 and a syscall between them, with its section headers
/// at the end of the file as linkers put them. Its container's stub area holds a thread pointer island, an x18
/// island, a syscall veneer and another x18 island, in this order.
std::vector<std::byte> x18_program_elf() {
    namespace elf = apk::testing;
    constexpr std::uint32_t code[] = {
        0xd53b'd040,  // 0x200 mrs x0, TPIDR_EL0
        0x9100'0640,  // 0x204 add x0, x18, #1
        0xd400'0001,  // 0x208 svc #0
        0xaa13'03f2,  // 0x20c mov x18, x19
        0xd65f'03c0,  // 0x210 ret
    };
    elf::ElfBuilder builder;
    builder.put<std::uint64_t>(24, 0x200);  // e_entry
    builder.segments({{elf::pt_load, elf::r | elf::x, 0, 0, 0x214, 0x214, 0x4000}});
    std::memcpy(builder.bytes.data() + 0x200, code, sizeof code);
    builder.sections({{".text", elf::sht_progbits, elf::shf_alloc | elf::shf_execinstr, 0x200, 0x200, sizeof code}});
    return builder.bytes;
}

/// x18_program_elf converted into a container. Unsigned.
std::vector<std::byte> x18_program_container() {
    return apk::container::convert(x18_program_elf(), {.install_name = "@rpath/program.dylib"}).bytes;
}

/// Signs `container` ad hoc and writes it as <name>.dylib into the scratch directory.
std::string write_signed(const std::string &name, std::vector<std::byte> container) {
    apk::codesign::sign(container, {.identifier = name});
    const auto path = scratch / (name + ".dylib");
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char *>(container.data()), static_cast<std::streamsize>(container.size()));
    return path.string();
}

/// x18_program_container with `version` in its __apk_info.
std::vector<std::byte> container_of_version(std::uint32_t version) {
    auto container = x18_program_container();
    const std::string_view magic(APK_CONTAINER_MAGIC, sizeof APK_CONTAINER_MAGIC);  // with its zero
    const auto at = std::string_view(reinterpret_cast<const char *>(container.data()), container.size()).find(magic);
    CHECK(at != std::string_view::npos);
    if (at != std::string_view::npos) {
        std::memcpy(container.data() + at + offsetof(apk_container_info, version), &version, sizeof version);
    }
    return container;
}

/// `container` with its __apk_info section cut to `size` bytes: version 2's by default, which ends before the runs.
std::vector<std::byte> shorten_info(std::vector<std::byte> container,
                                    std::size_t size = offsetof(apk_container_info, runs)) {
    mach_header_64 header;
    std::memcpy(&header, container.data(), sizeof header);
    std::size_t at = sizeof header;
    for (std::uint32_t index = 0; index < header.ncmds; ++index) {
        load_command command;
        std::memcpy(&command, container.data() + at, sizeof command);
        if (command.cmd == LC_SEGMENT_64) {
            segment_command_64 segment;
            std::memcpy(&segment, container.data() + at, sizeof segment);
            for (std::uint32_t number = 0; number < segment.nsects; ++number) {
                const auto where = at + sizeof segment + number * sizeof(section_64);
                section_64 section;
                std::memcpy(&section, container.data() + where, sizeof section);
                if (std::strncmp(section.sectname, APK_CONTAINER_SECTION, sizeof section.sectname) == 0) {
                    section.size = size;
                    std::memcpy(container.data() + where, &section, sizeof section);
                }
            }
        }
        at += command.cmdsize;
    }
    return container;
}

TEST(a_container_of_another_version_is_refused) {
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::load(write_signed("version-1", container_of_version(1))),
                 "container version 1, this runtime reads versions 2 to 9");
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::load(write_signed("version-10", container_of_version(10))),
                 "container version 10, this runtime reads versions 2 to 9");
    // Version 9 (the current version, ADR-0020 X7's monitor flag) and version 8 (ADR-0072's entry hooks) load; an older
    // runtime would refuse a version 9 and reconvert on tap (X4h LaunchDecision). A version 7 or 6 container ends before
    // the entry hooks and loads without them.
    CHECK(apkrt::loader::load(write_signed("version-9", container_of_version(9))).info->version == 9);
    CHECK(apkrt::loader::load(write_signed("version-8", container_of_version(8))).info->version == 8);
    CHECK(apkrt::loader::load(write_signed("version-7", shorten_info(container_of_version(7),
                                                                    offsetof(apk_container_info, entry_hooks))))
              .info->version == 7);
    CHECK(apkrt::loader::load(write_signed("version-6", shorten_info(container_of_version(6),
                                                                    offsetof(apk_container_info, entry_hooks))))
              .info->version == 6);
    // A version 8 container must hold the entry-hook fields.
    const auto short_version_8 = shorten_info(container_of_version(8), offsetof(apk_container_info, entry_hooks));
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::load(write_signed("version-8-short", short_version_8)),
                 "container version 8, this runtime reads versions 2 to 9");
    // An older container still loads, read as having no (c) ranges: the app keeps it.
    CHECK(apkrt::loader::load(write_signed("version-5", container_of_version(5))).info->version == 5);
    // Containers converted before the runs (ADR-0008 amendment) still load: the app keeps them. Their __apk_info
    // ends before the runs; from version 3 the runs are part of it, so a short version 3 or 4 is refused for its
    // size (writable_part would read run_count and runs past the section).
    CHECK(apkrt::loader::load(write_signed("version-2", shorten_info(container_of_version(2)))).info->version == 2);
    CHECK_THROWS(apkrt::loader::LoadError,
                 apkrt::loader::load(write_signed("version-3-short", shorten_info(container_of_version(3)))),
                 "container version 3, this runtime reads versions 2 to 9");
    CHECK_THROWS(apkrt::loader::LoadError,
                 apkrt::loader::load(write_signed("version-4-short", shorten_info(container_of_version(4)))),
                 "container version 4, this runtime reads versions 2 to 9");
}

/// A container in four runs (ADR-0008 amendment): r-x with the program headers and the RELR table, rw- with the
/// dynamic table, r-x, rw-. Its RELR table's one address is `relocated` in the container, which the converter
/// checks, and `patched` in the copy the loader gets, which only the loader's own check can refuse. Unsigned.
std::vector<std::byte> runs_container(const std::string &name, std::uint64_t patched,
                                      std::uint64_t run_patch_offset = 0, std::uint64_t run_patch = 0) {
    namespace elf = apk::testing;
    constexpr std::uint64_t relocated = 0xc300;
    elf::ElfBuilder builder;
    builder.bytes.resize(0x400);
    builder.put<std::uint64_t>(24, 0x8200);  // e_entry
    builder
        .segments({
            {elf::pt_phdr, elf::r, 0x40, 0x40, 6 * 56, 6 * 56, 8},
            {elf::pt_load, elf::r | elf::x, 0, 0, 0x2c0, 0x2c0, 0x4000},
            {elf::pt_load, elf::r | elf::w, 0x2c0, 0x42c0, 0x40, 0x40, 0x4000},
            {elf::pt_load, elf::r | elf::x, 0x200, 0x8200, 0x20, 0x20, 0x4000},
            {elf::pt_load, elf::r | elf::w, 0x300, 0xc300, 0x10, 0x10, 0x4000},
            {2 /* PT_DYNAMIC */, elf::r | elf::w, 0x2c0, 0x42c0, 0x40, 0x40, 8},
        })
        .put<std::uint64_t>(0x1a0, relocated)
        .dynamic(0x2c0, {{36 /* DT_RELR */, 0x1a0}, {35 /* DT_RELRSZ */, 8}, {0, 0}});
    for (std::size_t at = 0x200; at < 0x220; at += 4) builder.put<std::uint32_t>(at, 0xd503'201f);  // nop
    builder.sections({
        {".text", elf::sht_progbits, elf::shf_alloc | elf::shf_execinstr, 0x8200, 0x200, 0x20},
        {".dynamic", 6 /* SHT_DYNAMIC */, elf::shf_alloc | elf::shf_write, 0x42c0, 0x2c0, 0x40},
        {".data", elf::sht_progbits, elf::shf_alloc | elf::shf_write, 0xc300, 0x300, 0x10},
    });
    auto container = apk::container::convert(builder.bytes, {.install_name = "@rpath/" + name + ".dylib"}).bytes;
    const std::string_view magic(APK_CONTAINER_MAGIC, sizeof APK_CONTAINER_MAGIC);  // with its zero
    const auto at = std::string_view(reinterpret_cast<const char *>(container.data()), container.size()).find(magic);
    CHECK(at != std::string_view::npos);
    if (at != std::string_view::npos) {
        apk_container_info info;
        std::memcpy(&info, container.data() + at, sizeof info);
        std::memcpy(container.data() + info.image_offset + 0x1a0, &patched, sizeof patched);
        if (run_patch_offset != 0) {
            std::memcpy(container.data() + info.runs + run_patch_offset, &run_patch, sizeof run_patch);
        }
    }
    return container;
}

TEST(relocations_go_only_into_writable_runs) {
    // A version 3 container's relocations may write only its writable runs, not the code between them, which
    // writable_start and writable_end span (ADR-0008 amendment, step 3).
    const auto image = apkrt::loader::load(write_signed("runs", runs_container("runs", 0xc300)));
    CHECK(image.info->run_count == 4);
    auto *const word = reinterpret_cast<std::uint64_t *>(image.bias + 0xc300);
    const auto before = *word;
    apkrt::loader::relocate(image);
    CHECK(*word == before + image.bias);

    const auto into_code =
        apkrt::loader::load(write_signed("runs-into-code", runs_container("runs-into-code", 0x8200)));
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::relocate(into_code),
                 "relocation at 0x8200 lies outside the writable part [0x4000, 0x8000) [0xc000, 0x10000)");

    // A table of runs that does not cover the image from min_vaddr on, in order and without gaps, is refused: the
    // second run's end beyond the third's start, the last run's end beyond the image.
    const auto overlapping = apkrt::loader::load(
        write_signed("runs-overlapping", runs_container("runs-overlapping", 0xc300, sizeof(apk_run) + 8, 0x9000)));
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::relocate(overlapping), "the runs do not cover the image");
    const auto beyond = apkrt::loader::load(
        write_signed("runs-beyond", runs_container("runs-beyond", 0xc300, 3 * sizeof(apk_run) + 8, 0x20000)));
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::relocate(beyond), "the runs do not cover the image");
}

// ADR-0020 X4: the loader registers the island table of every container it loads, so that a
// signal handler can tell from a pc whether the thread stopped inside an x18 island, and in which.
TEST(the_islands_of_a_loaded_container_are_found_by_pc) {
    const auto image = apkrt::loader::load(write_signed("islands", x18_program_container()));
    const auto header = reinterpret_cast<std::uint64_t>(image.header);
    const auto &info = *image.info;
    CHECK(info.island_count == 2);
    if (info.island_count != 2) return;
    const auto *table = reinterpret_cast<const apk_island *>(header + info.islands);
    const auto *container = apkrt::islands::container_at(header + table[0].stub);
    CHECK(container != nullptr);
    if (container == nullptr) return;
    CHECK(std::string_view(container->name) == "islands");
    for (std::uint32_t index = 0; index < info.island_count; ++index) {
        const auto first = header + table[index].stub, last = first + 4 * (table[index].words - 1u);
        CHECK(apkrt::islands::container_at(first) == container && apkrt::islands::container_at(last) == container);
        CHECK(apkrt::islands::island_at(*container, first) == &table[index]);
        CHECK(apkrt::islands::island_at(*container, last) == &table[index]);
    }
    // The thread pointer island in front and the veneer between the x18 islands are stubs, but no
    // x18 islands. The last x18 island ends the stub area, and the image is no stub.
    CHECK(apkrt::islands::container_at(header + info.stubs) == container);
    CHECK(apkrt::islands::island_at(*container, header + info.stubs) == nullptr);
    CHECK(apkrt::islands::island_at(*container, header + table[0].stub + 4 * table[0].words) == nullptr);
    CHECK(apkrt::islands::container_at(header + info.stubs + info.stubs_size) == nullptr);
    CHECK(apkrt::islands::container_at(header + info.image_offset) == nullptr);
}

// An app reads its libraries' files at the paths dl_iterate_phdr and /proc/self/maps name, as crash reporters and
// in-memory resolvers do: Android maps each LOAD segment from the file, so the file's segment bytes are the mapped
// bytes. A container's ELF file holds its image's bytes as the container loads them, before relocation.
TEST(a_container_gives_the_elf_file_its_image_was_loaded_from) {
    const auto original = x18_program_elf();
    const auto path = write_signed(
        "elf-file", apk::container::convert(original, {.install_name = "@rpath/elf-file.dylib"}).bytes);
    const auto file = apkrt::loader::elf_file(path);
    const auto image = apkrt::loader::load(path);
    // The one LOAD segment, file offset 0 and address 0, of 0x214 bytes: the ELF header and program headers as
    // linked, the code as converted (its thread pointer read, x18 uses and syscall).
    CHECK(file.bytes.size() == 0x214);
    if (file.bytes.size() != 0x214) return;
    CHECK(std::memcmp(file.bytes.data(), reinterpret_cast<const void *>(image.bias), 0x214) == 0);
    CHECK(std::memcmp(file.bytes.data(), original.data(), 0x200) == 0);
    CHECK(std::memcmp(file.bytes.data() + 0x200, original.data() + 0x200, 0x14) != 0);
    // The file runs on to the end of the section header table, as the original does.
    CHECK(file.size == original.size());

    // Several LOAD segments, each at its file offset with the bytes at its address; data unrelocated.
    const auto runs = write_signed("elf-file-runs", runs_container("elf-file-runs", 0xc300));
    const auto runs_file = apkrt::loader::elf_file(runs);
    const auto runs_image = apkrt::loader::load(runs);
    CHECK(runs_file.bytes.size() == 0x310);
    if (runs_file.bytes.size() != 0x310) return;
    struct Load {
        std::size_t offset;
        std::uint64_t address;
        std::size_t size;
    };
    for (const auto &load : {Load{0x2c0, 0x42c0, 0x40}, Load{0x300, 0xc300, 0x10}, Load{0x200, 0x8200, 0x20},
                             Load{0, 0, 0x200}}) {
        CHECK(std::memcmp(runs_file.bytes.data() + load.offset,
                          reinterpret_cast<const void *>(runs_image.bias + load.address), load.size) == 0);
    }
    std::uint64_t unrelocated = 0;
    std::memcpy(&unrelocated, runs_file.bytes.data() + 0x1a0, sizeof unrelocated);
    CHECK(unrelocated == 0xc300);

    // A file that is no container is refused: the ELF original itself.
    const auto elf_path = scratch / "elf-file-original.so";
    std::ofstream(elf_path, std::ios::binary)
        .write(reinterpret_cast<const char *>(original.data()), static_cast<std::streamsize>(original.size()));
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::elf_file(elf_path.string()), "not a container dylib");
    CHECK_THROWS(apkrt::loader::LoadError, apkrt::loader::elf_file((scratch / "elf-file-absent.so").string()),
                 "cannot read it");
}

}  // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: loader_test <scratch-directory>\n");
        return 2;
    }
    // dyld records the canonical path of a loaded image, and the loader looks images up by path.
    std::filesystem::create_directories(argv[1]);
    scratch = std::filesystem::canonical(argv[1]);
    return apk::testing::run_all();
}
