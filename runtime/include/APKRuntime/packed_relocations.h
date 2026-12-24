// Android's packed relocations (APS2): the table that DT_ANDROID_RELA and DT_ANDROID_RELASZ name and a section of type
// SHT_ANDROID_RELA holds, which lld writes for --pack-dyn-relocs=android. Shared by the converter, which checks the
// relocations at import (importer/converter/src/container.cpp) and reads the code pointers among them
// (data_ranges.cpp), and the loader, which applies them (runtime/src/linker.cpp). Written for Minato after the format
// as Android's linker reads it (bionic/linker/linker_reloc_iterators.h and linker_sleb128.h, read only).
//
// The table is "APS2" followed by signed LEB128 numbers: the count of relocations, the offset the first delta is added
// to, then groups. A group is its size and its flags, then, by the flags, the offset delta, the info and the addend
// delta its relocations share; each relocation then reads what the group does not share:
//   1 RELOCATION_GROUPED_BY_INFO      every relocation of the group has the group's r_info
//   2 RELOCATION_GROUPED_BY_OFFSET_DELTA  each r_offset is the last one plus the group's delta
//   4 RELOCATION_GROUPED_BY_ADDEND    with 8: the group's addend delta is added once, for the whole group
//   8 RELOCATION_GROUP_HAS_ADDEND     without 4: each relocation adds its own addend delta
// Without 8 the addend is 0. Offsets and addends are running sums, modulo 2^64, as Android's linker keeps them.
//
// A group that reads nothing per relocation is handed out as one run (its count, the first offset and the delta), so
// that a few header bytes promising millions of relocations cost no time here; the caller bounds the count it accepts.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace apk::packed {

/// `count` relocations at offset, offset + delta, ..., all with the same info and addend. The offsets of a run never
/// wrap around 2^64 (such a run is refused), so they all lie between the first and the last.
struct Run {
    std::uint64_t offset = 0;
    std::uint64_t delta = 0;
    std::uint64_t count = 1;
    std::uint64_t info = 0;    // symbol << 32 | type
    std::uint64_t addend = 0;  // the signed addend's bits
};

/// The offset of the run's last relocation.
inline std::uint64_t last_offset(const Run &run) {
    return run.offset + run.delta * (run.count - 1);
}

/// Hands every run of the table to `on_run` in the table's order, which is the order Android's linker applies them in,
/// and returns nullptr when the table was read to its count, or why it was not: a table that is not APS2, a number cut
/// short or longer than 64 bits, a group of no relocations or one that runs past the count, a count above `limit`
/// (the most relocations the caller accepts), or a run whose offsets wrap around. Runs handed out before a refusal
/// stay handed out; the bytes after the count are not read, as Android's linker does not read them.
template <typename OnRun>
const char *for_each_run(std::span<const std::byte> table, std::uint64_t limit, OnRun &&on_run) {
    if (table.size() < 4 || std::memcmp(table.data(), "APS2", 4) != 0) return "the table does not start with APS2";
    std::size_t at = 4;
    const char *refusal = nullptr;
    const auto number = [&]() -> std::uint64_t {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 70; shift += 7) {
            if (at >= table.size()) {
                refusal = "the table ends inside a number";
                return 0;
            }
            const auto byte = static_cast<std::uint8_t>(table[at++]);
            if (shift < 64) value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) {
                if (shift + 7 < 64 && (byte & 0x40) != 0) value |= ~std::uint64_t{0} << (shift + 7);
                return value;
            }
        }
        refusal = "a number is longer than 64 bits";
        return 0;
    };

    const std::uint64_t count = number();
    std::uint64_t offset = number();
    if (refusal != nullptr) return refusal;
    if (count > limit) return "it holds more relocations than the image has writable words";
    std::uint64_t info = 0, addend = 0;
    for (std::uint64_t done = 0; done < count;) {
        const std::uint64_t size = number();
        const std::uint64_t flags = number();
        if (refusal != nullptr) return refusal;
        if (size == 0) return "a group holds no relocations";
        if (size > count - done) return "a group runs past the count of relocations";
        const bool by_info = (flags & 1) != 0, by_delta = (flags & 2) != 0;
        const bool has_addend = (flags & 8) != 0, by_addend = (flags & 4) != 0;
        std::uint64_t delta = 0;
        if (by_delta) delta = number();
        if (by_info) info = number();
        if (has_addend && by_addend) {
            addend += number();
        } else if (!has_addend || by_addend) {
            addend = 0;  // as Android's linker: a group without its own addends has the addend 0
        }
        if (refusal != nullptr) return refusal;
        const bool each_reads_addend = has_addend && !by_addend;
        if (by_info && by_delta && !each_reads_addend) {
            offset += delta;
            // The run's last offset, as a signed step from the first: it must stay inside [0, 2^64).
            const auto step = static_cast<__int128>(static_cast<std::int64_t>(delta)) * static_cast<__int128>(size - 1);
            const auto last = static_cast<__int128>(offset) + step;
            if (last < 0 || last > static_cast<__int128>(~std::uint64_t{0})) {
                return "the offsets of a group wrap around the address space";
            }
            on_run(Run{offset, delta, size, info, addend});
            offset = static_cast<std::uint64_t>(last);
        } else {
            for (std::uint64_t index = 0; index < size; ++index) {
                offset += by_delta ? delta : number();
                if (!by_info) info = number();
                if (each_reads_addend) addend += number();
                if (refusal != nullptr) return refusal;
                on_run(Run{offset, 0, 1, info, addend});
            }
        }
        done += size;
    }
    return nullptr;
}

}  // namespace apk::packed
