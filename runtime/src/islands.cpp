#include "islands.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace apkrt::islands {
namespace {

static_assert(sizeof(apk_island) == 16);

constexpr std::uint32_t jump_table_brk = 0xd420'0300;  // BRK #0x18: a target without a landing pad

/// The registered containers, the newest first. Entries are only ever added.
std::atomic<const Container *> first{nullptr};

/// Writes text and hexadecimal numbers into a fixed buffer, cut at its end, without allocating.
class Writer {
public:
    Writer(char *buffer, std::size_t size) : buffer_(buffer), size_(size) {}

    Writer &text(std::string_view text) {
        for (const char character : text) put(character);
        return *this;
    }

    Writer &hex(std::uint64_t value) {
        char digits[16];
        int count = 0;
        do {
            digits[count++] = "0123456789abcdef"[value & 0xf];
            value >>= 4;
        } while (value != 0);
        text("0x");
        while (count > 0) put(digits[--count]);
        return *this;
    }

    std::size_t length() const { return length_; }

private:
    void put(char character) {
        if (length_ < size_) buffer_[length_++] = character;
    }

    char *buffer_;
    std::size_t size_;
    std::size_t length_ = 0;
};

}  // namespace

void add(const void *header, const apk_container_info &info, std::string_view name) {
    auto *container = new Container{.header = reinterpret_cast<std::uint64_t>(header), .info = &info, .name = {},
                                    .next = nullptr};
    name.copy(container->name, sizeof container->name - 1);
    // Published with a release store; container_at() walks the list with acquire loads.
    const auto *head = first.load(std::memory_order_relaxed);
    do {
        container->next = head;
    } while (!first.compare_exchange_weak(head, container, std::memory_order_release, std::memory_order_relaxed));
}

const Container *containers() { return first.load(std::memory_order_acquire); }

const Container *container_at(std::uint64_t pc) {
    for (const auto *container = first.load(std::memory_order_acquire); container != nullptr;
         container = container->next) {
        if (pc - (container->header + container->info->stubs) < container->info->stubs_size) return container;
    }
    return nullptr;
}

const Container *image_container_at(std::uint64_t address) {
    for (const auto *container = first.load(std::memory_order_acquire); container != nullptr;
         container = container->next) {
        if (address - (container->header + container->info->image_offset) < container->info->image_size) {
            return container;
        }
    }
    return nullptr;
}

const apk_island *island_at(const Container &container, std::uint64_t pc) {
    const auto offset = pc - container.header;
    const auto *table = reinterpret_cast<const apk_island *>(container.header + container.info->islands);
    const auto *end = table + container.info->island_count;
    // The last island that starts at or before `offset`, if `offset` lies within it.
    const auto *after = std::upper_bound(table, end, offset,
                                         [](std::uint64_t at, const apk_island &island) { return at < island.stub; });
    if (after == table) return nullptr;
    const auto &island = *(after - 1);
    return offset - island.stub < 4 * std::uint64_t{island.words} ? &island : nullptr;
}

std::span<const apk_c_range> c_ranges(const Container &container) {
    if (container.info->version < APK_CONTAINER_RANGES_VERSION) return {};  // an older container has no ranges
    return {reinterpret_cast<const apk_c_range *>(container.header + container.info->c_ranges),
            container.info->c_range_count};
}

std::optional<unsigned> c_range_register(std::uint64_t pc) {
    for (const auto *container = first.load(std::memory_order_acquire); container != nullptr;
         container = container->next) {
        const auto ranges = c_ranges(*container);
        if (ranges.empty()) continue;
        const auto offset = pc - container->header;
        if (offset > 0xffff'ffffULL) continue;  // not in this container: its ranges are header-relative uint32s
        // The ranges are sorted by start; take the last one that starts at or before offset and check its end.
        // dyld maps containers into disjoint regions, so at most one container can hold pc (see the header).
        const auto *begin = ranges.data();
        const auto *after = std::upper_bound(
            begin, begin + ranges.size(), offset,
            [](std::uint64_t at, const apk_c_range &range) { return at < range.start; });
        if (after == begin) continue;
        const auto &range = *(after - 1);
        if (offset < range.end) return range.reg;
    }
    return std::nullopt;
}

Settled settle(const apk_island &island, std::uint64_t header, const GuestContext &context,
               std::uint64_t saved_value, std::uint64_t saved_base, std::uint64_t x18, bool resumable) {
    const std::uint64_t word = (context.pc - (header + island.stub)) / 4;
    Settled settled{context, x18};
    std::uint64_t pad_word = 0;  // the word of an entry pad the thread stopped in (ADR-0020 X7)
    bool in_entry_pad = false;
    // x18 is in the value register until the island stores it back to slot 11; read it from the
    // current context before the red-zone restore below gives that register its guest value again.
    // Only a resumable EXCLUSIVE window uses the per-word map; an older container's EXCLUSIVE window is
    // restartable and reads like any other island (the `else` below), as it did before X4h.
    if (island.kind == APK_ISLAND_EXCLUSIVE && resumable) {
        // A relocated window is resumable: the thread returns to the exact guest instruction it was
        // stopped at (ADR-0020 X4h). `commit` is the preamble length, `resume` the window's words.
        const std::uint64_t preamble = island.commit, body = island.resume;
        // A window that writes x18 loads it into the value register in its preamble (loads_x18), so from
        // the first body word (word == preamble, the load-exclusive) the value register holds the guest
        // x18 -- equal to slot 11 on the first pass, and the accumulated x18 on a later pass reached by a
        // back-edge to the load-exclusive, where slot 11 is stale until the store-back tail runs. So x18
        // comes from the value register across the whole [preamble, store] range (ADR-0020 X4h).
        if (word >= preamble && island.store != 0 && word <= island.store) settled.x18 = context.x[island.value];
        const std::uint64_t guest = word < preamble ? 0 : std::min<std::uint64_t>(word - preamble, body);
        settled.context.pc = header + island.site + 4 * guest;
        // The pads behind the tail (ADR-0020 X7), each starting with the word that tells its kind: an exit pad of a window
        // that only reads x18 (the value register's restore and a B to where the leaving branch went), a thread in
        // which continues at that B's target, not after the window; and an entry pad (the island's preamble and a B into
        // the body), in which the thread is at the window word the entry replaced, the registers its own preamble has
        // saved so far. The stub is read-only, so reading its words here is safe.
        const std::uint64_t tail = island.base != APK_ISLAND_NO_REGISTER ? 6 : 2;
        std::uint64_t pad_start = preamble + body + tail;
        if (word >= pad_start && word < island.words) {
            const auto *stub = reinterpret_cast<const std::uint32_t *>(header + island.stub);
            for (;;) {
                // LDUR: an exit pad of a window that only reads x18; MRS: one of a window that writes it, which stores x18
                // back first (mrs, bic, str: 6 words with the restores and the branch); else STUR, an entry pad.
                const bool read_exit = (stub[pad_start] & 0xffe0'0c00) == 0xf840'0000;
                const bool write_exit = (stub[pad_start] & 0xffff'ffe0) == 0xd53b'd060;
                const bool exit_pad = read_exit || write_exit;
                const std::uint64_t length = read_exit ? 2 : write_exit ? 6 : std::uint64_t{preamble} + 1;
                if (word < pad_start + length || pad_start + length >= island.words) {
                    const std::uint64_t at = header + island.stub + 4 * (pad_start + length - 1);  // the pad's B
                    const std::uint32_t branch = stub[pad_start + length - 1];
                    const auto displacement = static_cast<std::int64_t>(static_cast<std::int32_t>(branch << 6) >> 6);
                    const auto target = static_cast<std::uint64_t>(static_cast<std::int64_t>(at) + 4 * displacement);
                    if (write_exit && word < pad_start + 3) settled.x18 = context.x[island.value];  // not stored back yet
                    if (exit_pad && (branch & 0xffff'fc1f) != 0xd61f'0000 && (branch & 0xffff'fc1f) != 0xd65f'0000) {
                        settled.context.pc = target;
                    } else if (exit_pad) {
                        // A register branch (BR xN, RET xN) the exit pad runs as the guest wrote it: the thread goes
                        // where xN says, and xN is a guest register the island never touches.
                        settled.context.pc = context.x[(branch >> 5) & 0x1f];
                    } else {
                        pad_word = word - pad_start;
                        in_entry_pad = true;
                        const std::uint64_t body_word = (target - (header + island.stub)) / 4;  // the island word entered
                        settled.context.pc = header + island.site + 4 * (body_word - preamble);
                    }
                    break;
                }
                pad_start += length;
            }
        }
    } else {
        // Before its commit the island runs again from the site; after it the thread goes on.
        const bool back = island.commit == APK_ISLAND_NO_COMMIT || word <= island.commit;
        if (!back && island.store != 0 && word <= island.store) settled.x18 = context.x[island.value];
        settled.context.pc = header + island.site + (back ? 0 : 4 * std::uint64_t{island.resume});
        // A pair island's destination write-back (ADR-0020 X7 c2): the CASP has run, but x19 has not yet been copied from the
        // scratch's odd register, so the thread's x19 is that register's until the copy's word has run.
        if (island.kind == APK_ISLAND_PAIR && !back && island.store != 0 && word <= std::uint64_t{island.commit} + 1) {
            settled.context.x[19] = context.x[island.base];
        }
    }
    // A no-save island (ADR-0020 C7) runs the use over registers proven dead right after it, so it saves
    // nothing to the red zone; there is nothing to restore, and its value/base registers stay as they are
    // (the guest never reads them again). Every other island saved its scratch and gets it back here.
    if (island.kind != APK_ISLAND_SINGLE_NOSAVE) {
        // An entry pad saves the registers itself, so counts its own words, not the island's.
        const std::uint64_t saved = in_entry_pad ? pad_word : word;
        if (saved >= 1) settled.context.x[island.value] = saved_value;
        if (island.base != APK_ISLAND_NO_REGISTER && saved >= 2) settled.context.x[island.base] = saved_base;
    }
    return settled;
}

bool leave(GuestContext &context, std::uint64_t &x18) {
    const auto *container = container_at(context.pc);
    if (container == nullptr) return false;
    const auto *island = island_at(*container, context.pc);
    if (island == nullptr) return false;
    const std::uint64_t word = (context.pc - (container->header + island->stub)) / 4;
    // A no-save island (ADR-0020 C7) never wrote the red zone, so sp - 128 is unrelated memory (a guard
    // page at worst): do not read it. Every other island's own stores there succeeded, so reading it back
    // cannot fault. The && short-circuits before the load when the island is no-save.
    const bool saved = island->kind != APK_ISLAND_SINGLE_NOSAVE;
    const auto *red_zone = reinterpret_cast<const std::uint64_t *>(context.sp - 128);
    const auto saved_value = (saved && word >= 1) ? red_zone[0] : 0;
    const auto saved_base = (saved && word >= 2 && island->base != APK_ISLAND_NO_REGISTER) ? red_zone[1] : 0;
    const bool resumable = container->info->version >= APK_CONTAINER_RESUMABLE_VERSION;
    const auto settled = settle(*island, container->header, context, saved_value, saved_base, x18, resumable);
    context = settled.context;
    x18 = settled.x18;
    return true;
}

bool reenter(GuestContext &context, std::uint64_t x18) {
    if (context.pc % 4 != 0) return false;  // a window body pc is word-aligned; a misaligned one faults as on Linux
    for (const auto *container = first.load(std::memory_order_acquire); container != nullptr;
         container = container->next) {
        if (container->info->version < APK_CONTAINER_RESUMABLE_VERSION) continue;  // no resumable windows here
        const auto image = container->header + container->info->image_offset;
        if (context.pc - image >= container->info->image_size) continue;  // not this container's guest image
        const auto offset = context.pc - container->header;  // Mach-O-header-relative, like island.site
        const auto *table = reinterpret_cast<const apk_island *>(container->header + container->info->islands);
        for (std::size_t index = 0; index < container->info->island_count; ++index) {
            const auto &island = table[index];
            if (island.kind != APK_ISLAND_EXCLUSIVE) continue;
            const std::uint64_t body_end = std::uint64_t{island.site} + 4 * std::uint64_t{island.resume};
            if (offset <= island.site || offset >= body_end) continue;  // only past the load-exclusive, in the body
            const std::uint64_t word = (offset - island.site) / 4;
            // The island's preamble, which re-entering past it skips, saved the two scratch registers in
            // the red zone and loaded the guest x18 into the value register. Rebuild both: the first
            // signal frame clobbered the red zone, so restore it from the guest scratch the context still
            // carries, then give the value register the guest x18 the body runs on (ADR-0020 X4h).
            auto *red_zone = reinterpret_cast<std::uint64_t *>(context.sp - 128);
            red_zone[0] = context.x[island.value];
            if (island.base != APK_ISLAND_NO_REGISTER) red_zone[1] = context.x[island.base];
            context.x[island.value] = x18;
            context.pc = container->header + island.stub + 4 * (std::uint64_t{island.commit} + word);
            return true;
        }
    }
    return false;
}

std::optional<JumpTableTrap> jump_table_trap(std::uint64_t pc, std::uint64_t x18) {
    const auto *container = container_at(pc);
    if (container == nullptr) return std::nullopt;
    const auto *island = island_at(*container, pc);
    if (island == nullptr || island->kind != APK_ISLAND_JUMP_TABLE) return std::nullopt;
    if (*reinterpret_cast<const std::uint32_t *>(pc) != jump_table_brk) return std::nullopt;
    return JumpTableTrap{container, island, x18};
}

std::size_t describe(const JumpTableTrap &trap, char *buffer, std::size_t size) {
    const auto &info = *trap.container->info;
    const std::string_view name(trap.container->name);
    Writer write(buffer, size);
    write.text("apkrt: br x18 at ").text(name).text("+").hex(trap.island->site - info.image_offset + info.min_vaddr);
    write.text(" jumps to ").hex(trap.target);
    const auto image = trap.container->header + info.image_offset;
    if (trap.target - image < info.image_size) {
        write.text(" (").text(name).text("+").hex(trap.target - image + info.min_vaddr).text(")");
    }
    write.text(", which its jump table does not hold (ADR-0020)\n");
    return write.length();
}

}  // namespace apkrt::islands
