// The loader for container dylibs (ADR-0008, ADR-0019): finds a container dyld has loaded,
// applies its relocations and builds the Linux start stack of its program. Libraries and symbols
// are the linker's part (linker.h, ADR-0021).
#pragma once

#include "APKRuntime/container_format.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <string>
#include <utility>
#include <vector>

namespace apkrt::loader {

class LoadError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/// Throws LoadError for the container `name` when its `flags` say its islands' accesses lie inside a guest's LL/SC
/// (APK_CONTAINER_MONITOR_INSIDE, ADR-0020 X7 c2) and this core clears the exclusive monitor for such an access
/// (monitor_probe.h): the loop would never end, so the library is refused with its own reason instead.
void require_monitor_kept(std::uint32_t flags, std::string_view name);

/// ELF addresses [start, end).
struct Range {
    std::uint64_t start;
    std::uint64_t end;
};

/// Where relocations may write, in ELF addresses: a version 2 container's one writable range, a version 3 one's
/// writable runs (ADR-0008 amendment), not the code between them.
struct Writable {
    std::vector<Range> ranges;

    Writable(Range range) : ranges{range} {}
    explicit Writable(std::vector<Range> parts) : ranges(std::move(parts)) {}

    /// Whether [address, address + size) lies in one of the ranges.
    bool contains(std::uint64_t address, std::uint64_t size) const;
};

/// Elf64_Rela.
struct Rela {
    std::uint64_t offset;
    std::uint64_t info;  // symbol << 32 | type
    std::int64_t addend;
};

/// Applies a RELR table: every address it lists gets `bias` added. Relocation targets must lie in
/// `writable`, because the code around them is signed (ADR-0010). Checked before each write.
void apply_relr(std::span<const std::uint64_t> table, std::uint64_t bias, const Writable &writable);

/// The host address of the symbol with the given number, for a relocation that names one.
using SymbolResolver = std::function<std::uint64_t(std::uint32_t symbol)>;

/// For the relocation types apply_rela does not know: returns whether it handled the entry. The
/// target has been checked to lie in the writable part already.
using OtherRelocation = std::function<bool(const Rela &entry, std::uint64_t *target)>;

/// Applies RELA entries: R_AARCH64_RELATIVE and _NONE, and with a resolver R_AARCH64_ABS64,
/// _GLOB_DAT and _JUMP_SLOT (S + A). Without one, a relocation with a symbol throws. So do
/// R_AARCH64_COPY, which Android's linker refuses as well, and types neither `other` nor this
/// function handles.
void apply_rela(std::span<const Rela> table, std::uint64_t bias, const Writable &writable,
                const SymbolResolver &resolve = {}, const OtherRelocation &other = {});

/// Hands every relocation of a packed table (APS2, DT_ANDROID_RELA; APKRuntime/packed_relocations.h) to `each` as a
/// RELA entry, in the table's order. An empty table has none. Throws LoadError for a table that cannot be read to its
/// count, or that promises more relocations than `writable` has words: each relocation writes a word of its own.
void for_each_packed(std::span<const std::byte> table, const Writable &writable,
                     const std::function<void(const Rela &)> &each);

/// Applies a packed table as apply_rela applies its entries: every type apply_rela takes, the same way.
void apply_packed(std::span<const std::byte> table, std::uint64_t bias, const Writable &writable,
                  const SymbolResolver &resolve = {}, const OtherRelocation &other = {});

/// What goes onto the start stack.
struct StartInfo {
    std::vector<std::string> arguments;    // argv; the first is also AT_EXECFN
    std::vector<std::string> environment;  // envp
    std::span<const std::byte> program_headers;  // the program's own, as mapped
    std::uint32_t program_header_count;
    std::uint64_t bias;   // host address of ELF address 0
    std::uint64_t entry;  // host address of e_entry
    /// A static program gets a copy of its program headers with absolute addresses: the static
    /// libc of the NDK assumes a load bias of 0 and reads PT_NOTE, PT_TLS and PT_GNU_RELRO at their
    /// p_vaddr, which works for us only if p_vaddr already is the address in memory.
    bool static_program;
};

/// Lays out the start stack in `stack` the way Linux does for an executable: strings, 16 random
/// bytes and the program headers at the top, then auxv, envp, argv and argc from the returned stack
/// pointer (16-byte aligned) upwards. Throws LoadError when it does not fit.
std::uint64_t build_start_stack(const StartInfo &start, std::span<std::byte> stack);

/// Sets AT_BASE in the auxiliary vector of the start stack at `stack_pointer` (build_start_stack's) to `base`,
/// where the program's interpreter is, as Linux's exec gives it (load_elf_binary: interp_load_addr). It is known
/// once the libraries are loaded; the program's libc reads it later, at its start.
void set_interpreter_base(std::uint64_t stack_pointer, std::uint64_t base);

/// Sets AT_SYSINFO_EHDR in the same vector to `header`, the vDSO's ELF header, as arm64's ARCH_DLINFO gives it; known
/// once the runtime has loaded its stand-in (dl::vdso_header).
void set_vdso(std::uint64_t stack_pointer, std::uint64_t header);

/// A container dyld has loaded, with its runtime slots filled in.
struct Image {
    const void *header;               // the Mach-O header
    const apk_container_info *info;   // __TEXT,__apk_info
    std::uint64_t bias;               // host address = bias + ELF address
};

/// The address of the original stub of the entry hook named `name` in `image`'s container (ADR-0072 decision 3 b): the
/// function's displaced first instruction and the branch to its second word, which an override's wrapper calls in place
/// of the function (whose first instruction is the branch to the hook). 0 when the container hooks no such name.
std::uint64_t entry_hook_original(const Image &image, std::string_view name);

/// Where `image`'s relocations may write: its writable runs, or a version 2 container's writable range. Throws
/// LoadError when the table of runs does not lie in __TEXT before the image.
Writable writable_part(const Image &image);

/// dlopen()s the signed container at `path` (never unloaded, ADR-0003), checks its metadata and
/// points its syscall slot at the syscall entry.
Image load(const std::string &path);

/// Applies the relocations the program's PT_DYNAMIC lists.
void relocate(const Image &image);

/// The ELF file that a container stands for, as an app reads it when it opens the library's path (elf_file).
struct ElfFile {
    std::string bytes;       // from offset 0 to the end of the last LOAD segment's file bytes
    std::uint64_t size = 0;  // the file's size: `bytes`, then zeros to the end of the section header table
};

/// The ELF file that the container at `path` stands for: every LOAD segment's file bytes at its p_offset, as the
/// container holds them (the code as converted, the data unrelocated), so the file agrees with the loaded image as
/// Android's file agrees with its mapping, and zeros elsewhere: the sections no segment loads (the section headers,
/// .symtab, debug data) are not in a container. The file ends at the last segment's bytes, or at the end of the section
/// header table the ELF header names when that lies further (zeros, so a reader sees SHT_NULL sections rather than a
/// cut file). Reads the file, not a loaded image; throws LoadError when it is no container or its image does not hold
/// the program headers.
ElfFile elf_file(const std::string &path);

}  // namespace apkrt::loader
