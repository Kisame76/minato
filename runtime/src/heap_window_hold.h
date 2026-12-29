// The place of ART's heap window, held from the start of a program that starts ART until ART reserves the window
// (ADR-0033 decision 3, ADR-0053 decision 3). Without increased-memory-limit an iPhone app has 7.84 GiB of address
// space, the largest piece 6.00 GiB (spike S2), and the window's upper 2 GiB need the first page of their 4 GiB block
// as a no-access guard, since the decode of a reference is unconditional. That page is the largest piece's first, and
// the guest's libc fills the address space first-fit before ART starts: scudo's 128 MiB size-class regions run past
// the smaller pieces into it, so ART found no guardable base and ended at its start. So the runtime takes the place
// first, as ART's own search chooses it in the address space the program starts with, and answers that search from
// the held place when ART makes it (Handover), so the place is never free in between.
#pragma once

#include <cstddef>
#include <cstdint>

// ART's own search for its heap window, header only (runtime/art/overlay), so that the place held is ART's choice.
#include "../art/overlay/art/libartbase/base/heap_window_ranges.h"

namespace apkrt::sys::heap_window_hold {

/// The place to hold through `map(hint, length)` and `unmap(begin, length)`, as art::ReserveHeapWindow takes them:
/// nothing (all 0) where the process has room for 8 GiB in one piece, since ART then cuts all 4 GiB out of them
/// itself, and where no upper half can be guarded; else the guard page [base, base + granularity) and the window
/// [begin, end), both mapped.
template <typename Map, typename Unmap>
art::HeapWindowPlace Hold(Map map, Unmap unmap, std::size_t granularity) {
    if (const std::uintptr_t room = map(0u, 2 * art::kHeapWindowReach); room != 0u) {
        unmap(room, 2 * art::kHeapWindowReach);
        return art::HeapWindowPlace{0u, 0u, 0u, false};
    }
    return art::ReserveHeapWindow(map, unmap, granularity);
}

/// Answers art::ReserveHeapWindow's own calls from a held place, so that nothing is ever given back: a gap would let
/// another thread's first-fit mapping take the guard page, or take room between ART's last probe and its map of the
/// largest piece. Traced through ReserveHeapWindow: its 8 GiB finds no room, its probes find the window's 2 GiB as the
/// largest piece (each probe's unmap keeps it), its map of that piece gets the window, its lowest base is the held
/// base, below that piece, and its hint there gets the held guard page: ART takes exactly the held place, unmapping
/// nothing. Only ART's calls come here (PROT_NONE, anonymous, without a fixed address), from one thread.
struct Handover {
    enum class Stage { idle, held, serving };

    art::HeapWindowPlace place{0u, 0u, 0u, false};
    std::size_t granularity = 0u;  // the held guard page's length
    Stage stage = Stage::idle;

    /// ART's map(hint, length): true when answered, with `*result` the address, 0 for no room.
    bool map(std::uintptr_t hint, std::size_t length, std::uintptr_t *result) {
        if (stage == Stage::held && hint == 0u && length == 2 * art::kHeapWindowReach) {
            stage = Stage::serving;  // ART's first call: no room for 8 GiB, its search of the pieces begins
            *result = 0u;
            return true;
        }
        if (stage != Stage::serving) return false;
        if (hint == 0u) {  // a probe, or the map of the largest piece
            *result = length <= place.end - place.begin ? place.begin : 0u;
            return true;
        }
        if (hint == place.base && length <= granularity) {  // the guard, ART's last call
            stage = Stage::idle;
            *result = place.base;
            return true;
        }
        return false;
    }

    /// ART's unmap(begin, length) of a probe: true when answered, the held window staying mapped.
    bool unmap(std::uintptr_t begin, std::size_t length) const {
        return stage == Stage::serving && begin == place.begin && length <= place.end - place.begin;
    }
};

/// Holds the place for the programs that start ART (dalvikvm, app_process, dex2oat), by the file name of `program`;
/// does nothing for another program or where Hold holds nothing. Where no upper half can be guarded, logs the free
/// pieces of this process to stderr, since ART then ends at its start.
void reserve(const char *program);

/// sys_mmap's and sys_munmap's way in (Linux's flags): true when the call is ART's, answered from the held place on
/// the thread whose 8 GiB call began the handover, with `*result` the address or the negative errno.
bool answer_map(std::uint64_t address, std::uint64_t length, int protection, int flags, long *result);
bool answer_unmap(std::uint64_t address, std::uint64_t length);

}  // namespace apkrt::sys::heap_window_hold
