#include "apkconv/rewrite.h"

#include "apkconv/a64.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace apk::rewrite {
namespace {

// Patterns, with the register field (bits 4:0) cleared (Arm ARM, C6.2: MRS, MSR, SVC).
constexpr std::uint32_t register_mask = 0xffff'ffe0;
constexpr std::uint32_t mrs_tpidr_el0 = 0xd53b'd040;
constexpr std::uint32_t msr_tpidr_el0 = 0xd51b'd040;
constexpr std::uint32_t mrs_tpidrro_el0_pattern = 0xd53b'd060;  // MRS Xt, TPIDRRO_EL0, register field cleared
constexpr std::uint32_t mrs_ctr_el0 = 0xd53b'0020;             // MRS Xt, CTR_EL0, register field cleared
constexpr std::uint32_t svc_mask = 0xffe0'001f;  // keeps the 16-bit immediate out
constexpr std::uint32_t svc = 0xd400'0001;

constexpr std::uint32_t nop = 0xd503'201f;
constexpr unsigned zero_register = 31;  // xzr as a data register, sp as a base register
constexpr unsigned sp = 31;
constexpr unsigned x16 = 16;
constexpr unsigned x17 = 17;
constexpr unsigned x30 = 30;

// Sizes of the stubs, in instructions.
constexpr std::size_t read_island_words = 4;   // mrs, bic, ldr, b
constexpr std::size_t write_island_words = 6;  // str, mrs, bic, str, ldr, b
constexpr std::size_t syscall_veneer_words = 6;  // stp, adrp, ldr, blr, ldp, b
constexpr std::size_t branch_island_words = 9;   // save, mrs, bic, ldr, branch, restore+b (twice)
constexpr std::size_t indirect_branch_island_words = 5;  // save x16, mrs, bic, ldr, br x16 (BR x18)
constexpr std::size_t indirect_call_island_words = 8;    // + save x30, adrp+add x30 for the return (BLR x18)
// The island of a word that sets sp from x18 (see emit()): save 2, load x18 (3), the word, copy 3, add sp, restore 2,
// b.
constexpr std::size_t sp_from_x18_island_words = 13;
constexpr std::size_t sp_from_x18_commit = 9;  // the word that writes sp: the island's commit
constexpr std::size_t cache_type_read_island_words = 3;  // movz, movk, b

// The CTR_EL0 the cache_type_read island loads, in place of the read XNU traps at EL0 (ADR-0072). 128-byte
// lines (IminLine = DminLine = 5), from the host's hw.cachelinesize of 128 on Apple silicon; L1Ip = PIPT (3);
// IDC and DIC set (bits 28, 29) so that compiler-rt's __clear_cache does only dsb+isb, skipping the dc cvau /
// ic ivau loops that XNU also traps. Setting IDC/DIC is honest: Minato never executes guest-generated code
// (ADR-0001, ADR-0071) and Apple's caches are coherent, so no instruction/data cache maintenance is needed.
constexpr std::uint32_t ctr_el0_value = 0xb445'c005;

/// CBZ, CBNZ (bits 30:25 = 011010) and TBZ, TBNZ (011011): a conditional branch that tests one
/// register (Rt, bits 4:0) and has a taken and a not-taken exit. The rest of the branch group
/// takes no register (B, B.cond) or one only the two-way island can follow (CMPBR), or none a plain
/// island can (BR, BLR, RET).
constexpr bool is_conditional_branch(std::uint32_t instruction) {
    const auto kind = (instruction >> 25) & 0x3f;
    return kind == 0b011010 || kind == 0b011011;
}

/// CB<cc>, CBB<cc>, CBH<cc> (FEAT_CMPBR): compare two registers, or one with a 6-bit immediate, and
/// branch to a PC-relative label. Both forms carry the label as imm9 at bits 13:5 (Arm ARM, C4.1).
constexpr bool is_cmpbr(std::uint32_t instruction) {
    return ((instruction >> 25) & 0x3f) == 0b111010;
}

/// A branch with a register operand and two exits that the two-way island runs: the one-register
/// CBZ/CBNZ/TBZ/TBNZ and the two-register compare-and-branch CMPBR.
constexpr bool is_two_way_branch(std::uint32_t instruction) {
    return is_conditional_branch(instruction) || is_cmpbr(instruction);
}

/// BR x18 or BLR x18 exactly: an unconditional indirect branch or call through x18, without pointer
/// authentication. These run in an indirect island (ADR-0020e); RET, the authenticated branches
/// (BRAA, BLRAA, ...) and x18 used only as the modifier of one do not, and stay refused.
constexpr bool is_indirect_branch_on_x18(std::uint32_t instruction) {
    return instruction == 0xd61f'0240u || instruction == 0xd63f'0240u;  // br x18, blr x18
}

constexpr bool is_test_bit_branch(std::uint32_t instruction) {
    return ((instruction >> 25) & 0x3f) == 0b011011;  // TBZ, TBNZ: a 14-bit displacement, not 19
}

/// The byte displacement a conditional branch encodes, sign-extended (imm19 or imm14, times 4).
std::int64_t conditional_branch_displacement(std::uint32_t instruction) {
    if (is_test_bit_branch(instruction)) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(instruction << 13) >> 18) * 4;
    }
    return static_cast<std::int64_t>(static_cast<std::int32_t>(instruction << 8) >> 13) * 4;
}

/// A branch of any kind (B, BL, B.cond, CBZ, CBNZ, TBZ, TBNZ, CMPBR) with its displacement set to
/// `delta`. Throws when `delta` is not a multiple of 4 or does not fit the branch's field, so a
/// target the island cannot reach is caught here, as b() and adrp() catch theirs, not truncated to
/// a word inside the island (step C C1b).
std::uint32_t with_any_branch_displacement(std::uint32_t word, std::int64_t delta) {
    if (delta % 4 != 0) {
        throw RewriteError(std::format("a branch displacement of {:#x} is not a multiple of 4", delta));
    }
    const auto encoded = delta / 4;
    const auto field = [&](unsigned bits) -> std::uint32_t {
        const std::int64_t limit = std::int64_t{1} << (bits - 1);
        if (encoded < -limit || encoded >= limit) {
            throw RewriteError(std::format("a branch displacement of {:#x} is out of range for a {}-bit field",
                                           delta, bits));
        }
        return static_cast<std::uint32_t>(encoded) & ((1u << bits) - 1);
    };
    if ((word & 0x7c00'0000) == 0x1400'0000) return (word & 0xfc00'0000) | field(26);        // B, BL (imm26)
    if (((word >> 24) & 0xff) == 0x54) return (word & ~(0x7ffffu << 5)) | (field(19) << 5);  // B.cond (imm19)
    if (is_cmpbr(word)) return (word & ~(0x1ffu << 5)) | (field(9) << 5);                     // CMPBR (imm9)
    if (is_test_bit_branch(word)) return (word & ~(0x3fffu << 5)) | (field(14) << 5);         // TBZ, TBNZ (imm14)
    return (word & ~(0x7ffffu << 5)) | (field(19) << 5);                                      // CBZ, CBNZ (imm19)
}

/// Words an island needs to compute a PC-relative instruction's address for its own place: ADRP
/// (1), ADR as ADRP and ADD (2), a load from a literal as ADRP, ADD and the load (3). ADR and the
/// literal loads reach only 1 MiB, and the islands lie before the image. 0 for anything else.
constexpr std::size_t pc_relative_words(std::uint32_t instruction) {
    if ((instruction & 0x9f00'0000) == 0x9000'0000) return 1;  // ADRP
    if ((instruction & 0x9f00'0000) == 0x1000'0000) return 2;  // ADR
    // LDR W, LDR X, LDRSW (literal) by opc, bits 31:30; opc 11 is PRFM, which names no register
    if ((instruction & 0x3f00'0000) == 0x1800'0000 && (instruction >> 30) != 0b11) return 3;
    return 0;
}

/// The address a PC-relative instruction at `at` computes: the page for ADRP, the byte for ADR,
/// the literal for a load.
std::uint64_t pc_relative_target(std::uint32_t instruction, std::uint64_t at) {
    if (pc_relative_words(instruction) == 3) {
        const auto imm19 = static_cast<std::int32_t>(instruction << 8) >> 13;  // bits 23:5
        return at + static_cast<std::uint64_t>(static_cast<std::int64_t>(imm19) * 4);
    }
    const auto imm21 = (((instruction >> 5) & 0x7'ffff) << 2) | ((instruction >> 29) & 0x3);  // immhi:immlo
    const auto imm = static_cast<std::int64_t>(static_cast<std::int32_t>(imm21 << 11) >> 11);
    if (pc_relative_words(instruction) == 1) return (at & ~std::uint64_t{0xfff}) + static_cast<std::uint64_t>(imm * 4096);
    return at + static_cast<std::uint64_t>(imm);
}

// An x18 island: save the value scratch, optionally the base scratch, read x18 from the TSD when
// the instruction reads it, run it, write x18 back when it writes it, restore the scratch, branch.
// A PC-relative instruction becomes one to three words; a conditional branch gets a two-way island
// instead (see emit).
/// Words of an indirect island: BLR x18 also saves x30 and recomputes the guest return address.
std::size_t indirect_island_words(std::uint32_t instruction) {
    return instruction == 0xd63f'0240u ? indirect_call_island_words : indirect_branch_island_words;  // blr vs br x18
}

// --- A compare-and-swap pair (CASP) with x18 in a register pair (ADR-0020) ----------------
//
// CASP{A}{L} Rs, Rs+1, Rt, Rt+1, [Rn] names its registers in even pairs, so x18 appears as the pair (x18, x19) and no single
// scratch register stands in for it. The island takes an even scratch pair (E, E+1) in their place: it loads E with the
// guest x18 and E+1 with x19, runs the CASP on them, and when the pair was the compare-and-swap's destination (Rs) copies E+1
// back to x19 and stores E to slot 11. Its accesses lie inside any LL/SC the guest has around it, as c2 allows.

constexpr bool is_casp(std::uint32_t word) {
    return ((word >> 23) & 0x7f) == 0x10 && ((word >> 31) & 1) == 0 && ((word >> 21) & 1) == 1 &&
           ((word >> 10) & 0x1f) == 0x1f;
}
constexpr unsigned casp_rs(std::uint32_t word) { return (word >> 16) & 0x1f; }
constexpr unsigned casp_rt(std::uint32_t word) { return word & 0x1f; }

/// The island's even scratch register E of a CASP with x18 in a pair, E and E + 1 both free of the instruction's registers;
/// nothing when its address is x18 or no pair is free.
std::optional<unsigned> casp_scratch(std::uint32_t word) {
    const unsigned rs = casp_rs(word), rt = casp_rt(word), rn = (word >> 5) & 0x1f;
    if (rs != 18 && rt != 18) return std::nullopt;
    if (rn == 18) return std::nullopt;
    const std::uint32_t taken = (1u << rs) | (1u << (rs + 1)) | (1u << rt) | (1u << (rt + 1)) | (1u << rn);
    for (unsigned even = 0; even <= 26; even += 2) {
        if ((taken & ((1u << even) | (1u << (even + 1)))) == 0) return even;
    }
    return std::nullopt;
}

/// Whether the CASP's destination pair is (x18, x19): the island then writes both registers back.
constexpr bool casp_writes_x18(std::uint32_t word) { return casp_rs(word) == 18; }

/// The words of the island of a CASP: save E and E + 1, load E (mrs, bic, ldr), copy x19, the CASP, and for a destination
/// pair the write-back (mov x19; mrs, bic, str), the restores and the branch.
constexpr std::size_t casp_island_words(std::uint32_t word) { return 2 + 3 + 1 + 1 + (casp_writes_x18(word) ? 4u : 0u) + 2 + 1; }

bool is_sp_from_x18(std::uint32_t word);

std::size_t x18_island_words(std::uint32_t instruction) {
    if (is_sp_from_x18(instruction)) return sp_from_x18_island_words;
    if (is_casp(instruction)) return casp_island_words(instruction);
    if (is_two_way_branch(instruction)) return branch_island_words;
    if (is_indirect_branch_on_x18(instruction)) return indirect_island_words(instruction);
    const auto use = a64::register_use(instruction);
    const bool reads = (use.reads & (1u << 18)) != 0, writes = (use.writes & (1u << 18)) != 0;
    const auto body = std::max<std::size_t>(pc_relative_words(instruction), 1);
    std::size_t words = 1 /* save value */ + body + 1 /* restore value */ + 1 /* branch */;
    if (reads) words += 3;   // mrs, bic, ldr
    if (writes) words += 5;  // save base, mrs, bic, str, restore base
    return words;
}

// --- Encoders (Arm ARM, C6.2), for exactly the forms the stubs use -------------------------------

std::uint32_t reg(unsigned number, unsigned shift) {
    return static_cast<std::uint32_t>(number & 0x1f) << shift;
}

/// B: PC-relative, ±128 MiB.
std::uint32_t b(std::uint64_t from, std::uint64_t to) {
    const auto delta = static_cast<std::int64_t>(to - from);
    if (delta < -(std::int64_t{1} << 27) || delta >= (std::int64_t{1} << 27)) {
        throw RewriteError(std::format("a branch from {:#x} to {:#x} is beyond 128 MiB", from, to));
    }
    return 0x1400'0000 | (static_cast<std::uint32_t>(delta >> 2) & 0x03ff'ffff);
}

/// ADRP: the 4 KiB page of `to`, relative to the 4 KiB page of `from`, ±4 GiB. (The unit is 4 KiB
/// on every system, whatever its page size.)
std::uint32_t adrp(unsigned rd, std::uint64_t from, std::uint64_t to) {
    const auto delta = static_cast<std::int64_t>((to & ~std::uint64_t{0xfff}) - (from & ~std::uint64_t{0xfff})) >> 12;
    if (delta < -(std::int64_t{1} << 20) || delta >= (std::int64_t{1} << 20)) {
        throw RewriteError(std::format("the page of {:#x} is beyond 4 GiB of {:#x}", to, from));
    }
    const auto immediate = static_cast<std::uint32_t>(delta) & 0x1f'ffff;
    return 0x9000'0000 | ((immediate & 0x3) << 29) | ((immediate >> 2) << 5) | reg(rd, 0);
}

/// ADD Xd, Xn, #imm12, for the offset within the page that ADRP leaves out.
std::uint32_t add_immediate(unsigned rd, unsigned rn, std::uint64_t imm12) {
    return 0x9100'0000 | (static_cast<std::uint32_t>(imm12 & 0xfff) << 10) | reg(rn, 5) | reg(rd, 0);
}

/// LDR/STR Xt, [Xn, #offset], unsigned offset scaled by 8.
std::uint32_t load_store_unsigned(std::uint32_t opcode, unsigned rt, unsigned rn, std::uint64_t offset) {
    if (offset % 8 != 0 || offset / 8 > 0xfff) {
        throw RewriteError(std::format("offset {:#x} is not an 8-byte multiple below 32 KiB", offset));
    }
    return opcode | (static_cast<std::uint32_t>(offset / 8) << 10) | reg(rn, 5) | reg(rt, 0);
}

std::uint32_t ldr_unsigned(unsigned rt, unsigned rn, std::uint64_t offset) {
    return load_store_unsigned(0xf940'0000, rt, rn, offset);
}

std::uint32_t str_unsigned(unsigned rt, unsigned rn, std::uint64_t offset) {
    return load_store_unsigned(0xf900'0000, rt, rn, offset);
}

/// STR Xt, [Xn, #offset]! and LDR Xt, [Xn], #offset: 9-bit signed byte offset.
std::uint32_t str_pre_index(unsigned rt, unsigned rn, std::int32_t offset) {
    return 0xf800'0c00 | ((static_cast<std::uint32_t>(offset) & 0x1ff) << 12) | reg(rn, 5) | reg(rt, 0);
}

std::uint32_t ldr_post_index(unsigned rt, unsigned rn, std::int32_t offset) {
    return 0xf840'0400 | ((static_cast<std::uint32_t>(offset) & 0x1ff) << 12) | reg(rn, 5) | reg(rt, 0);
}

/// STP Xt1, Xt2, [Xn, #offset]! and LDP Xt1, Xt2, [Xn], #offset: 7-bit signed offset scaled by 8.
std::uint32_t stp_pre_index(unsigned rt, unsigned rt2, unsigned rn, std::int32_t offset) {
    return 0xa980'0000 | ((static_cast<std::uint32_t>(offset / 8) & 0x7f) << 15) | reg(rt2, 10) | reg(rn, 5) |
           reg(rt, 0);
}

std::uint32_t ldp_post_index(unsigned rt, unsigned rt2, unsigned rn, std::int32_t offset) {
    return 0xa8c0'0000 | ((static_cast<std::uint32_t>(offset / 8) & 0x7f) << 15) | reg(rt2, 10) | reg(rn, 5) |
           reg(rt, 0);
}

std::uint32_t blr(unsigned rn) {
    return 0xd63f'0000 | reg(rn, 5);
}

/// STUR/LDUR Xt, [Xn, #imm9]: unscaled signed offset, no writeback, so sp does not move.
std::uint32_t stur(unsigned rt, unsigned rn, std::int32_t offset) {
    return 0xf800'0000 | ((static_cast<std::uint32_t>(offset) & 0x1ff) << 12) | reg(rn, 5) | reg(rt, 0);
}

std::uint32_t ldur(unsigned rt, unsigned rn, std::int32_t offset) {
    return 0xf840'0000 | ((static_cast<std::uint32_t>(offset) & 0x1ff) << 12) | reg(rn, 5) | reg(rt, 0);
}

std::uint32_t mrs_tpidrro_el0(unsigned rt) {
    return mrs_tpidrro_el0_pattern | reg(rt, 0);
}

/// MOVZ Xd, #imm16, LSL #(16 * shift): sets that 16-bit field and zeros the rest of the 64-bit register.
std::uint32_t movz(unsigned rd, std::uint16_t value, unsigned shift) {
    return 0xd280'0000 | (shift << 21) | (static_cast<std::uint32_t>(value) << 5) | reg(rd, 0);
}

/// MOVK Xd, #imm16, LSL #(16 * shift): sets that 16-bit field and keeps the rest.
std::uint32_t movk(unsigned rd, std::uint16_t value, unsigned shift) {
    return 0xf280'0000 | (shift << 21) | (static_cast<std::uint32_t>(value) << 5) | reg(rd, 0);
}

/// SUB Xd, Xn, Xm.
std::uint32_t sub_register(unsigned rd, unsigned rn, unsigned rm) {
    return 0xcb00'0000 | reg(rm, 16) | reg(rn, 5) | reg(rd, 0);
}

/// ADD Xd, Xn, Xm, LSL #shift.
std::uint32_t add_shifted(unsigned rd, unsigned rn, unsigned rm, unsigned shift) {
    return 0x8b00'0000 | reg(rm, 16) | ((shift & 0x3f) << 10) | reg(rn, 5) | reg(rd, 0);
}

/// AND Xd, Xn, #mask, the mask with bits 0, 1 and `bits` to 63 set: nonzero exactly for an offset
/// that is negative, at least 2^bits or not a multiple of 4. Its ones form one run that wraps from
/// bit 63 to bit 0, 66 - bits of them, rotated right by 64 - bits (logical immediate with N = 1).
std::uint32_t and_outside_span(unsigned rd, unsigned rn, unsigned bits) {
    return 0x9240'0000 | ((64 - bits) << 16) | ((65 - bits) << 10) | reg(rn, 5) | reg(rd, 0);
}

/// The byte distance from `from` to `to` for a branch or ADR that reaches ±1 MiB.
std::int64_t near_distance(std::uint64_t from, std::uint64_t to) {
    const auto delta = static_cast<std::int64_t>(to - from);
    if (delta < -(std::int64_t{1} << 20) || delta >= (std::int64_t{1} << 20)) {
        throw RewriteError(std::format("{:#x} is beyond 1 MiB of {:#x}", to, from));
    }
    return delta;
}

/// CBNZ Xt: PC-relative, ±1 MiB.
std::uint32_t cbnz(unsigned rt, std::uint64_t from, std::uint64_t to) {
    return 0xb500'0000 | ((static_cast<std::uint32_t>(near_distance(from, to) >> 2) & 0x7'ffff) << 5) | reg(rt, 0);
}

/// ADR Xd: PC-relative, ±1 MiB.
std::uint32_t adr(unsigned rd, std::uint64_t from, std::uint64_t to) {
    const auto immediate = static_cast<std::uint32_t>(near_distance(from, to)) & 0x1f'ffff;
    return 0x1000'0000 | ((immediate & 0x3) << 29) | ((immediate >> 2) << 5) | reg(rd, 0);
}

std::uint32_t br(unsigned rn) {
    return 0xd61f'0000 | reg(rn, 5);
}

/// BIC Xd, Xn, #7, which is AND Xd, Xn, #~7: the low bits of TPIDRRO_EL0 are not part of the TSD
/// base, libsyscall masks them the same way. Logical immediate N=1, immr=61, imms=60.
std::uint32_t bic_7(unsigned rd, unsigned rn) {
    return 0x9240'0000 | (61u << 16) | (60u << 10) | reg(rn, 5) | reg(rd, 0);
}

/// Appends instructions to a stub and checks it ends up exactly as large as stub_size() says.
class StubWriter {
public:
    StubWriter(std::span<std::byte> stub, std::uint64_t address) : stub_(stub), address_(address) {}

    std::uint64_t next_address() const { return address_ + 4 * count_; }

    void operator()(std::uint32_t instruction) {
        if (4 * (count_ + 1) > stub_.size()) throw RewriteError("the stub buffer is too small");
        std::memcpy(stub_.data() + 4 * count_, &instruction, sizeof instruction);
        ++count_;
    }

    void finish() const {
        if (4 * count_ != stub_.size()) throw RewriteError("the stub buffer has the wrong size");
    }

private:
    std::span<std::byte> stub_;
    std::uint64_t address_;
    std::size_t count_ = 0;
};

constexpr unsigned guest_x18 = 18;
constexpr std::uint32_t x18_bit = 1u << guest_x18;
// The two scratch slots in the red zone: 128 bytes below sp, which XNU keeps free on a signal
// (C_64_REDZONE_LEN) and Linux code never uses (ADR-0020).
constexpr std::int32_t scratch_slot_0 = -128;
constexpr std::int32_t scratch_slot_1 = -120;

std::uint32_t word_at(std::span<const std::byte> code, std::size_t offset) {
    std::uint32_t word;
    std::memcpy(&word, code.data() + offset, sizeof word);
    return word;
}

/// STP Xt, Xt+1, [Xn|SP, #8 * imm7] (signed offset), for the register dumps below.
std::uint32_t stp_pair(unsigned first, unsigned base, std::int32_t imm7) {
    return 0xa900'0000 | ((static_cast<std::uint32_t>(imm7) & 0x7f) << 15) | reg(first + 1, 10) | reg(base, 5) |
           reg(first, 0);
}

/// The two registers of an x18 island: `value` stands in for x18, `base` holds the TSD base when
/// the new value is stored. Both are the lowest of x0 to x28 the instruction does not use; the
/// frame pointer and the link register stay out, unwinders read them. No instruction names so many
/// registers that two are not free, so `found` is only a guard.
struct Scratch {
    unsigned value = 0;
    unsigned base = 0;
    bool found = false;
};

Scratch scratch_registers(std::uint32_t instruction) {
    const auto use = a64::register_use(instruction);
    const std::uint32_t taken = use.reads | use.writes | x18_bit;
    Scratch scratch;
    unsigned count = 0;
    for (unsigned candidate = 0; candidate < 29 && count < 2; ++candidate) {
        if ((taken & (1u << candidate)) == 0) (count++ == 0 ? scratch.value : scratch.base) = candidate;
    }
    scratch.found = count == 2;
    return scratch;
}

// --- Forms of x18 use that an island cannot run (ADR-0020), by encoding (Arm ARM, C4.1) ---------

constexpr bool bit(std::uint32_t word, unsigned number) {
    return ((word >> number) & 1) != 0;
}

constexpr unsigned rd_field(std::uint32_t word) { return word & 0x1f; }
constexpr unsigned rn_field(std::uint32_t word) { return (word >> 5) & 0x1f; }

/// Loads and stores (op1 = x1x0). Their base register is Rn, where 31 always means sp.
constexpr bool is_load_store(std::uint32_t word) {
    return (word & 0x0a00'0000) == 0x0800'0000;
}

/// The group op1 = 101x without the system instructions (bits 31:24 = 0xd5): of the rest, only
/// CBZ, CBNZ, TBZ, TBNZ, CB<cc> and the branches to a register can use x18.
constexpr bool is_branch(std::uint32_t word) {
    return (word & 0x1c00'0000) == 0x1400'0000 && (word >> 24) != 0xd5;
}

/// LDXR, STXR and their acquire, release and pair forms (bits 29:23 = 0010000, where o1 set with
/// bit 31 clear is CASP instead), and LDTXR, STTXR (LSUI, bits 29:23 = 0010010).
constexpr bool is_exclusive(std::uint32_t word) {
    if ((word & 0x3f80'0000) == 0x0800'0000) return !bit(word, 21) || bit(word, 31);
    return (word & 0x3f80'0000) == 0x0900'0000;
}

constexpr bool is_load_exclusive(std::uint32_t word) {
    return is_exclusive(word) && bit(word, 22);
}

/// CLREX #imm: gives up the exclusive monitor, and with it the LL/SC sequence.
constexpr bool is_clrex(std::uint32_t word) {
    return (word & 0xffff'f0ff) == 0xd503'305f;
}

/// Whether a load or store writes its base register back (pre- and post-index forms). The decoder
/// knows every such form but leaves register 31 out, so the base is renamed to a free one first.
bool writes_back_base(std::uint32_t word) {
    const auto use = a64::register_use(word);
    unsigned spare = 0;
    while (((use.reads | use.writes) & (1u << spare)) != 0) ++spare;
    const auto renamed = a64::register_use((word & ~(0x1fu << 5)) | (spare << 5));
    return (renamed.writes & (1u << spare)) != 0;
}

/// Whether `word` moves sp. Register 31 is sp in some forms and xzr in others (Arm ARM C6.2), and
/// the decoder leaves it out. sp is written by these forms with Rd = 31: ADD and SUB (immediate,
/// extended register) without S, ADDG, SUBG, AND, ORR, EOR (immediate), IRG, ADDPT, SUBPT; and by
/// the loads and stores that write back to sp as their base.
bool writes_stack_pointer(std::uint32_t word) {
    if (is_load_store(word)) return rn_field(word) == sp && writes_back_base(word);
    if (rd_field(word) != sp) return false;
    if ((word & 0x1f00'0000) == 0x1100'0000) {  // ADD, SUB (immediate), ADDG, SUBG; not SMAX and the like (CSSC)
        return !bit(word, 29) && (word & 0x00c0'0000) != 0x00c0'0000;
    }
    if ((word & 0x1f20'0000) == 0x0b20'0000) return !bit(word, 29);                   // ADD, SUB (extended register)
    if ((word & 0x1f80'0000) == 0x1200'0000) return (word & 0x6000'0000) != 0x6000'0000;  // not ANDS
    return (word & 0xffe0'fc00) == 0x9ac0'1000 || (word & 0xbfe0'e000) == 0x9a00'2000;  // IRG; ADDPT, SUBPT
}

/// Whether a load or store with base sp reaches below it, without writeback: the forms with a
/// signed offset, when it is negative. There the island keeps its registers; Linux code never goes
/// there, it has no red zone.
bool reaches_below_stack_pointer(std::uint32_t word) {
    if (!is_load_store(word) || rn_field(word) != sp) return false;
    if ((word & 0x3b20'0400) == 0x3800'0000) return bit(word, 20);  // STUR, LDUR, STTR, LDTR and the like (imm9)
    if ((word & 0x3b20'0400) == 0x3820'0400) return bit(word, 22);  // LDRAA, LDRAB (S:imm9)
    if ((word & 0x3880'0000) == 0x2800'0000) return bit(word, 21);  // STP, LDP, STNP, LDNP, STGP (imm7)
    if ((word & 0x3f20'0c00) == 0x1900'0000) return bit(word, 20);  // STLUR, LDAPUR (imm9)
    if ((word & 0xff20'0000) == 0xd920'0000) return bit(word, 20);  // STG, LDG and the other tag forms (imm9)
    return false;
}

/// Whether `word` sets the stack pointer from x18 with an immediate: ADD or SUB (immediate, without S; also
/// `mov sp, x18`) and AND, ORR, EOR (immediate), all with Rd = sp and Rn = x18. Builds with clang 8 or older use x18
/// as an ordinary register and may write them (alloca, realignment, frame restore); they run in a 13-word island
/// (ADR-0020). A reserved logical immediate is no instruction: the decoder reports no x18 use in it, so none gets here.
bool is_sp_from_x18(std::uint32_t word) {
    if (rd_field(word) != sp || rn_field(word) != guest_x18) return false;
    const bool add_sub = (word & 0x1f80'0000) == 0x1100'0000 && !bit(word, 29);    // not ADDS, SUBS
    const bool logical = (word & 0x1f80'0000) == 0x1200'0000 && (word & 0x6000'0000) != 0x6000'0000;  // not ANDS
    return (add_sub || logical) && bit(word, 31);  // the 64-bit forms
}

constexpr const char *inside_exclusive_sequence =
    "it lies between a load- and a store-exclusive, where the island's memory accesses could break the sequence";

// Why an exclusive window with x18 inside is not relocated as one island (ADR-0020c), each x18 use in it
// refused with the cause, so that one refusal names every cause at once.
constexpr const char *window_unclosed = "it lies in an exclusive window that does not close within 64 words";
// Step E sizing (ADR-0020 step D guard ii): an unclosed window whose monitor reaches a register branch
// stays refused, but these name whether every such branch is a jump table in read-only data the rewriter
// could follow with landing pads (step E could convert the window) or not (the C7-C9 closed ABI). Counts
// only: the uses stay refused either way, so a re-import's per-reason counts size step E.
constexpr const char *window_unclosed_jump_table =
    "it lies in an exclusive window that does not close within 64 words and reaches a jump table in "
    "read-only data (step E could follow it)";
constexpr const char *window_unclosed_register_branch =
    "it lies in an exclusive window that does not close within 64 words and reaches a register branch "
    "the rewriter cannot follow";
constexpr const char *window_nested =
    "it lies in an exclusive window that opens another load-exclusive before it closes";
constexpr const char *window_stack = "it lies in an exclusive window that moves the stack pointer";
constexpr const char *window_below_stack =
    "it lies in an exclusive window that reaches below the stack pointer, where the island keeps its registers";
constexpr const char *window_no_register = "it lies in an exclusive window that leaves no register free";
constexpr const char *window_registers =
    "it lies in an exclusive window that writes x18 and leaves fewer than two registers free";
constexpr const char *window_field = "it lies in an exclusive window in which x18 has no register field of its own";

/// Why an x18 instruction cannot run in an island, or nullptr when it can. The island saves two
/// scratch registers in the red zone, loads the guest x18 from the TSD, runs the instruction with
/// the value register in place of x18, stores the value back and branches to the next instruction;
/// a two-way branch (CBZ/CBNZ/TBZ/TBNZ and CMPBR) leaves by two exits, a PC-relative form is computed
/// for the island's place. That leaves out: the thread pointer moved through x18, register branches,
/// exclusives (scan() adds what lies between them), sp moved or addressed below, and x18 without a
/// register field of its own.
const char *unsupported_reason(std::uint32_t instruction, bool exclusive_ok = false) {
    const auto system_register = instruction & register_mask;
    if (system_register == mrs_tpidr_el0 || system_register == msr_tpidr_el0) {
        return "it moves the thread pointer through x18";
    }
    if (is_branch(instruction) && !is_two_way_branch(instruction) && !is_indirect_branch_on_x18(instruction)) {
        return "it is a register branch the indirect island cannot follow: a return, a pointer-authenticated "
               "branch, or x18 only as the modifier of one";
    }
    // A compare-and-swap pair names x18 in the pair (x18, x19): an even scratch pair stands in for it (ADR-0020).
    if (is_casp(instruction) && ((casp_rs(instruction) == 18 || casp_rt(instruction) == 18) || (instruction >> 5 & 0x1f) == 18)) {
        if (casp_scratch(instruction)) return nullptr;
        return (instruction >> 5 & 0x1f) == 18
                   ? "x18 is the address of a pair compare-and-swap: it has no register field of its own that an island could "
                     "stand in for"
                   : "it leaves no free even register pair for a pair compare-and-swap";
    }
    // A load-exclusive that pairs with no store-exclusive (lone_load_exclusive) runs in an island like
    // any other use: there is no LL/SC sequence an island's memory access could break (step C C3).
    if (is_exclusive(instruction) && !exclusive_ok) {
        return "it is an exclusive access, and the island's memory accesses could break its LL/SC sequence";
    }
    // Its own island (see emit()), but not inside an exclusive window: the island's four stores would run between the
    // load- and the store-exclusive. The recheck of such a word (exclusive_ok) falls through to the reason below.
    if (is_sp_from_x18(instruction) && !exclusive_ok) return nullptr;
    if (writes_stack_pointer(instruction)) {
        return "it moves the stack pointer, below which the island keeps its registers";
    }
    if (reaches_below_stack_pointer(instruction)) {
        return "it reaches below the stack pointer, where the island keeps its registers";
    }
    const auto scratch = scratch_registers(instruction);
    if (!scratch.found) return "it leaves no free scratch register";
    if (!a64::substitute(instruction, guest_x18, scratch.value)) return "x18 has no register field of its own in it";
    return nullptr;
}

/// Whether the word at `offset` stores x18 as part of a dump of the whole register file:
/// stp x18, x19 with stp x16, x17 at 16 bytes below and stp x20, x21 at 16 bytes above as its
/// neighbours, in either order. libunwind's unw_getcontext and hwasan's error path do this. The
/// value only ever goes back into x18 (unw_resume) or into a report; the store runs in an island
/// like any other use and is only counted apart.
bool is_register_dump(std::span<const std::byte> code, std::size_t offset) {
    if (offset < 4 || offset + 8 > code.size()) return false;
    const auto word = word_at(code, offset);
    if ((word & 0xffc0'7c1f) != 0xa900'4c12) return false;  // stp x18, x19, [Xn|SP, #imm]
    const auto base = (word >> 5) & 0x1f;
    const auto imm7 = static_cast<std::int32_t>(word << 10) >> 25;
    if (imm7 < -62 || imm7 > 61) return false;  // the neighbours must not wrap around
    const auto below = stp_pair(16, base, imm7 - 2), above = stp_pair(20, base, imm7 + 2);
    const auto before = word_at(code, offset - 4), after = word_at(code, offset + 4);
    return (before == below && after == above) || (before == above && after == below);
}

/// The instructions of FEAT_LSUI (Armv9.6, unprivileged atomics and pairs): CAST, CASPT, SWPT, LDTADD, LDTCLR, LDTSET,
/// LDTXR and STTXR with their acquire and release forms, and LDTP, STTP, LDTNP and STTNP. A CPU without the feature
/// (every Apple core and every Android core of today) raises SIGILL on them before they write anything. The masks leave
/// the register fields free; they were taken from the assembler's own decoding of the whole load/store space, with the
/// feature on and off, and they match exactly the words that differ.
constexpr bool is_feat_lsui(std::uint32_t word) {
    const auto atomic_op = (word >> 12) & 7;
    return (word & 0xffa0'0000) == 0xc980'0000 ||  // CAST, CASAT, CASLT, CASALT
           (word & 0xffa1'0000) == 0x4980'0000 ||  // CASPT, CASPAT, CASPLT, CASPALT
           (word & 0xbf20'fc00) == 0x1920'8400 ||  // SWPT and its forms
           ((word & 0xbf20'cc00) == 0x1920'0400 &&
            (atomic_op == 0 || atomic_op == 1 || atomic_op == 3)) ||  // LDTADD, LDTCLR, LDTSET and their forms
           (word & 0xbfa0'0000) == 0x8900'0000 ||  // LDTXR, LDATXR, STTXR, STLTXR
           (word & 0xfa00'0000) == 0xe800'0000;    // LDTP, STTP, LDTNP, STTNP
}

constexpr bool is_store_exclusive(std::uint32_t word) {
    return is_exclusive(word) && !is_load_exclusive(word);
}

/// The unconditional branch-register group (Arm ARM C4.1.7), told apart by bits 31:25 and 23:16 (bit
/// 24 and the register fields 20:16/9:5 ignored). A safe return ends a path where compiler code pairs
/// no LL/SC: RET x30 (the frame return) and RETAA, RETAB (which authenticate x30). A register branch is
/// an indirect jump whose target the rewriter cannot follow: BR and its forms BRAA, BRAB, BRAAZ, BRABZ,
/// and also RET xN with N != 30, which hand-written code uses as an indirect branch, not a return. A
/// register call (BLR and its forms) returns to the next instruction (ADR-0020 C6).
constexpr bool is_register_return(std::uint32_t word) {
    return word == 0xd65f'03c0 || word == 0xd65f'0bff || word == 0xd65f'0fff;  // RET x30, RETAA, RETAB
}
constexpr bool is_register_call(std::uint32_t word) { return (word & 0xfeff'0000) == 0xd63f'0000; }
constexpr bool is_register_branch(std::uint32_t word) {
    if ((word & 0xfeff'0000) == 0xd61f'0000) return true;                     // BR and its authenticated forms
    return (word & 0xfeff'0000) == 0xd65f'0000 && !is_register_return(word);  // RET xN with N != 30: an indirect jump
}

/// The signed byte displacement of any PC-relative branch, or nullopt when `word` is none: B, BL
/// (imm26), B.cond, BC.cond (imm19), the conditional branches CBZ, CBNZ, TBZ, TBNZ, and the
/// compare-and-branch CB<cc>, CBB<cc>, CBH<cc> (CMPBR, imm9 at bits 13:5).
std::optional<std::int64_t> branch_displacement(std::uint32_t word) {
    if ((word & 0x7c00'0000) == 0x1400'0000) {  // B, BL
        return static_cast<std::int64_t>(static_cast<std::int32_t>(word << 6) >> 6) * 4;
    }
    if (((word >> 24) & 0xff) == 0x54) {  // B.cond, BC.cond
        return static_cast<std::int64_t>(static_cast<std::int32_t>(word << 8) >> 13) * 4;
    }
    if (is_conditional_branch(word)) return conditional_branch_displacement(word);
    if (is_cmpbr(word)) return static_cast<std::int64_t>(static_cast<std::int32_t>(word << 18) >> 23) * 4;
    return std::nullopt;
}

/// Whether `word` ends the straight-line path from a load-exclusive, so a store-exclusive physically
/// beyond it belongs to other code, not this window: a return, a register or indirect branch (BR, `ret
/// xN`), or an unconditional direct branch (B). A call (BL, BLR) returns to the next word and a
/// conditional branch falls through, so neither ends the path. exclusive_window_end() and
/// unclosed_window() stop here rather than scan linearly into the next function (ADR-0020 step D): a
/// later function's store-exclusive must not be read as this load-exclusive's close.
constexpr bool ends_straight_line(std::uint32_t word) {
    return is_register_return(word) || is_register_branch(word) || (word & 0xfc00'0000) == 0x1400'0000;
}

/// How far after its load-exclusive a window may close, in bytes.
constexpr std::size_t window_cap = 64 * 4;

/// The end offset (inclusive) of the exclusive window that opens at `open` (a load-exclusive): the
/// first store-exclusive, plus a CLREX right behind it, or the first CLREX. Nullopt when the window
/// nests another load-exclusive or finds no close within a small cap.
std::optional<std::size_t> exclusive_window_end(std::span<const std::byte> code, std::size_t open) {
    // The close is the first store-exclusive or CLREX, and it counts only when a path from the load-exclusive reaches it
    // (ADR-0020): a word that ends the straight line (a return, a register branch, an unconditional B) is passed only
    // by a branch of the window that is itself reachable from the load-exclusive and jumps over it. A branch that lies
    // after such a word, say in the next function, does not make it skipped, or that function's store-exclusive would
    // close this window.
    for (std::size_t j = open + 4; j < code.size() && j - open <= window_cap; j += 4) {
        const auto word = word_at(code, j);
        if (is_load_exclusive(word)) return std::nullopt;
        if (!is_store_exclusive(word) && !is_clrex(word)) continue;
        const bool clrex_behind = is_store_exclusive(word) && j + 4 < code.size() && is_clrex(word_at(code, j + 4));
        const std::size_t close = clrex_behind ? j + 4 : j;
        // The words of [open, close] reachable from the load-exclusive: forward in address order, a word passes on to the
        // next unless it ends the straight line, and a direct branch reaches its target when that lies ahead.
        std::vector<bool> reached((close - open) / 4 + 1, false);
        reached[0] = true;
        for (std::size_t k = 0; k < reached.size(); ++k) {
            if (!reached[k]) continue;
            const auto at = word_at(code, open + 4 * k);
            if (!ends_straight_line(at) && k + 1 < reached.size()) reached[k + 1] = true;
            if (const auto displacement = branch_displacement(at)) {
                const auto target = static_cast<std::int64_t>(4 * k) + *displacement;
                if (target > static_cast<std::int64_t>(4 * k) && target / 4 < static_cast<std::int64_t>(reached.size())) {
                    reached[static_cast<std::size_t>(target / 4)] = true;
                }
            }
        }
        return reached.back() ? std::optional<std::size_t>(close) : std::nullopt;
    }
    return std::nullopt;
}

/// For a window that exclusive_window_end() finds no close for: the offset of its last word as scan() follows the
/// sequence (the store-exclusive or CLREX that ends it, the word before the next load-exclusive, or the last word of
/// the code), and why it is not relocated.
std::pair<std::size_t, const char *> unclosed_window(std::span<const std::byte> code, std::size_t open) {
    for (std::size_t j = open + 4; j < code.size(); j += 4) {
        const auto word = word_at(code, j);
        if (is_load_exclusive(word)) return {j - 4, j - open <= window_cap ? window_nested : window_unclosed};
        if (is_exclusive(word) || is_clrex(word)) return {j, window_unclosed};
    }
    return {code.size() - 4, window_unclosed};
}

/// Whether the load-exclusive at `open` pairs with no store-exclusive (step C C3, class 1), so it is
/// not an LL/SC window and its x18 uses run in ordinary islands. Sound only when no store-exclusive is
/// reachable while its monitor is live. The monitor is live from `open` until the first CLREX, nested
/// load-exclusive or the end of the code (the run `[open, end)`); it holds iff (1) that run has no
/// store-exclusive, and (2) no branch can carry control out of the run — every direct branch in it
/// stays inside it, and it has no register or indirect branch, whose target the rewriter cannot see.
/// Then control keeps the monitor live only over a store-exclusive-free run, so nothing pairs. A
/// store-exclusive reached by a back-edge, a branch out, or straight-line ahead (ADR-0020 C3b), and a
/// nested load-exclusive (class 5), make it not lone and stay refused.
bool lone_load_exclusive(std::span<const std::byte> code, std::size_t open) {
    std::size_t end = code.size();  // the run is [open, end): to the first CLREX, nested ldxr or code end
    for (std::size_t j = open + 4; j + 4 <= code.size(); j += 4) {
        const auto word = word_at(code, j);
        if (is_store_exclusive(word)) return false;  // a pair ahead in straight line: C3b (far store)
        // A nested load-exclusive (step C C4, class 5) re-arms the monitor before any store-exclusive,
        // so nothing pairs with this one; like a CLREX it ends the run. The nested one is scanned as
        // its own window. A CLREX likewise drops the monitor and ends the run.
        if (is_load_exclusive(word) || is_clrex(word)) { end = j; break; }
    }
    // A branch to `end` itself is sound when `end` is a nested load-exclusive or CLREX (not the code's
    // end): control there re-tags or clears the monitor, so nothing pairs with this load (step C C6).
    const bool end_closes = end != code.size();
    for (std::size_t j = open + 4; j < end; j += 4) {
        const auto word = word_at(code, j);
        if (!is_branch(word)) continue;
        const auto displacement = branch_displacement(word);
        if (!displacement) return false;  // a register or indirect branch: its target may leave the run
        const auto target = static_cast<std::int64_t>(j) + *displacement;
        if (target < static_cast<std::int64_t>(open) || target > static_cast<std::int64_t>(end) ||
            (target == static_cast<std::int64_t>(end) && !end_closes)) {
            return false;  // a branch out of the run could reach a store-exclusive with the monitor live
        }
    }
    return true;
}

/// The register branches the monitor-live closure of the load-exclusive at `open` reaches (fall-through
/// and direct branches, until a store-exclusive, CLREX, nested load-exclusive, call or return ends the
/// pairing) — each a BR or `ret xN` with N != 30, whose target the rewriter cannot follow (ADR-0020
/// step D guard ii). A window that does not close keeps its blanket refusal when its closure reaches any,
/// because a use at the branch's unseen target could sit inside a live LL/SC (a jump-table retry loop),
/// and C6 never follows a register branch to find it. The offsets let the caller name, for step-E sizing,
/// whether each is a jump table in read-only data it could follow; empty means the closure reaches none.
std::vector<std::size_t> reached_register_branches(std::span<const std::byte> code, std::size_t open,
                                                   const std::function<bool(std::size_t)> &ends_hull) {
    std::unordered_set<std::size_t> visited;
    std::vector<std::size_t> work{open + 4};
    std::vector<std::size_t> found;
    while (!work.empty()) {
        const auto p = work.back();
        work.pop_back();
        if (p + 4 > code.size() || !visited.insert(p).second) continue;
        const auto word = word_at(code, p);
        if (is_register_branch(word)) {
            // Its target is unseen, so do not fall through past it. One that is no recognized jump table ends the
            // monitor hull of its path like a return or a call does (ADR-0020): compilers pair no LL/SC
            // across it (Arm ARM B2.9), so it is not a reach the window's x18 uses must fear.
            if (!ends_hull(p)) found.push_back(p);
            continue;
        }
        // A boundary ends the monitor-live run here: a store-exclusive, CLREX or nested load (the
        // monitor), or a call or return (the C6 named compiler-convention limit).
        if (is_store_exclusive(word) || is_clrex(word) || is_load_exclusive(word) || is_register_return(word) ||
            is_register_call(word) || (word & 0xfc00'0000) == 0x9400'0000) {
            continue;
        }
        const auto displacement = branch_displacement(word);
        if (displacement) {
            const auto target = static_cast<std::int64_t>(p) + *displacement;
            if (target >= 0 && target + 4 <= static_cast<std::int64_t>(code.size())) {
                work.push_back(static_cast<std::size_t>(target));
            }
        }
        if ((word & 0xfc00'0000) != 0x1400'0000) work.push_back(p + 4);  // fall through unless an unconditional B
    }
    return found;
}

/// Word offsets a non-lone load-exclusive's monitor can still reach (ADR-0020 step C C6). A branch can
/// carry the monitor past the store-exclusive that would close the load, so this follows control
/// forward from every non-lone load — fall-through and every direct branch, transitively — marking
/// each offset reached while the monitor stays live, i.e. until a store-exclusive, CLREX or a nested
/// load-exclusive consumes, clears or re-arms the one local monitor. One shared traversal gives the
/// union over all loads, because any such instruction is a boundary for whichever load's monitor is
/// live. Reaching an offset is necessary but not sufficient to refuse its x18 use: monitor_escapes()
/// then keeps only those from which a store-exclusive or register branch is still reachable. A call
/// (BL, BLR) and a direct branch leaving the scanned code are not followed to a target; a register
/// branch's target the rewriter cannot follow, the one residual (a named limit, closed for the uses
/// before the branch, which count as reached through it).
std::unordered_set<std::size_t> branch_reached_sequence(std::span<const std::byte> code) {
    // Byte offsets, held sparsely: a section with no non-lone load allocates nothing (ADR-0020 C6).
    std::unordered_set<std::size_t> reached, visited;
    std::vector<std::size_t> work;
    for (std::size_t open = 0; open + 4 <= code.size(); open += 4) {
        if (is_load_exclusive(word_at(code, open)) && !lone_load_exclusive(code, open)) {
            work.push_back(open + 4);  // the first instruction a non-lone load's monitor covers
        }
    }
    while (!work.empty()) {
        const auto p = work.back();
        work.pop_back();
        if (p + 4 > code.size() || !visited.insert(p).second) continue;
        const auto word = word_at(code, p);
        if (is_exclusive(word) || is_clrex(word)) continue;  // consumes, clears or re-arms the monitor
        reached.insert(p);
        const auto displacement = branch_displacement(word);
        const bool is_call = (word & 0xfc00'0000) == 0x9400'0000;  // BL: a call returns, not a path to its target
        if (displacement && !is_call) {
            const auto target = static_cast<std::int64_t>(p) + *displacement;
            if (target >= 0 && target + 4 <= static_cast<std::int64_t>(code.size())) {
                work.push_back(static_cast<std::size_t>(target));
            }
        }
        // Fall through unless the word cannot reach the next one: an unconditional B, a register branch
        // (BR..., and RET xN used as one) or a safe return (RET x30, RETAA, RETAB). A call (BL, BLR)
        // returns, so it falls through, but is not followed to its target.
        const bool b_uncond = (word & 0xfc00'0000) == 0x1400'0000;
        if (!b_uncond && !is_register_branch(word) && !is_register_return(word)) work.push_back(p + 4);
    }
    return reached;
}

/// Among the offsets a monitor reaches (`reached`, from branch_reached_sequence), those from which a
/// store-exclusive or a register branch (BR...) is still reachable before the pairing ends, so the
/// island's memory could fall inside a live LL/SC (ADR-0020 step C C6). A reached offset whose monitor
/// is never consumed — every forward path ends in a return, a call or a CLREX, or re-arms at a nested
/// load — is safe to island, so scan() refuses only `reached && escapes`. The pairing ends at a
/// load-exclusive or CLREX (re-armed or cleared), a return (RET...) or a call (BL, BLR...): compiler
/// code pairs no LL/SC across a return or a call (a named limit, ADR-0020 C6). A register branch is a
/// danger too: its target the rewriter cannot follow, so a monitor reaching one may reach a store
/// (that closes the register residual for the uses before it). Backward propagation from the danger
/// seeds over reverse control edges built only among the reached offsets, held sparsely so a section
/// with nothing reached allocates nothing and the edge store is O(reached), not O(code).
std::unordered_set<std::size_t> monitor_escapes(std::span<const std::byte> code,
                                                const std::unordered_set<std::size_t> &reached,
                                                const std::function<bool(std::size_t)> &ends_hull) {
    std::unordered_set<std::size_t> escapes;
    if (reached.empty()) return escapes;  // no non-lone load reached anything: nothing can escape
    // A register branch that is no recognized jump table ends the pairing too (ADR-0020), as a return does.
    const auto ends_pairing = [&](std::size_t offset) {
        const auto w = word_at(code, offset);
        return is_load_exclusive(w) || is_clrex(w) || is_register_return(w) || is_register_call(w)
               || (w & 0xfc00'0000) == 0x9400'0000  // BL
               || (is_register_branch(w) && ends_hull(offset));
    };
    std::unordered_map<std::size_t, std::vector<std::size_t>> predecessors;  // reverse edges, reached words only
    std::vector<std::size_t> work;
    const auto seed = [&](std::size_t offset) {
        if (escapes.insert(offset).second) work.push_back(offset);
    };
    for (const auto p : reached) {
        const auto word = word_at(code, p);
        if (ends_pairing(p)) continue;  // the monitor does not carry a danger across it
        if (is_store_exclusive(word) || is_register_branch(word)) {
            seed(p);  // a reached register branch is itself the danger (a store-exclusive is never reached)
            continue;
        }
        const auto link = [&](std::int64_t s) {
            if (s < 0 || s + 4 > static_cast<std::int64_t>(code.size())) return;
            const auto index = static_cast<std::size_t>(s);
            const auto word_s = word_at(code, index);
            if (ends_pairing(index)) return;  // the successor ends the pairing: no danger crosses it
            if (is_store_exclusive(word_s) || is_register_branch(word_s)) seed(index);
            predecessors[index].push_back(p);
        };
        const bool b_uncond = (word & 0xfc00'0000) == 0x1400'0000;  // B: no fall-through
        if (!b_uncond) link(static_cast<std::int64_t>(p) + 4);
        const auto displacement = branch_displacement(word);
        const bool is_call = (word & 0xfc00'0000) == 0x9400'0000;
        if (displacement && !is_call) link(static_cast<std::int64_t>(p) + *displacement);
    }
    while (!work.empty()) {
        const auto p = work.back();
        work.pop_back();
        const auto it = predecessors.find(p);
        if (it == predecessors.end()) continue;
        for (const auto pred : it->second) seed(pred);
    }
    return escapes;
}

/// The words of the window [open, end] that a forward branch inside it can skip: what they write
/// may not have happened when a later word of the window runs.
std::vector<bool> skippable_words(std::span<const std::byte> code, std::size_t open, std::size_t end) {
    const auto count = static_cast<std::int64_t>((end - open) / 4 + 1);
    std::vector<bool> skippable(static_cast<std::size_t>(count), false);
    for (std::int64_t k = 0; k < count; ++k) {
        const auto displacement = branch_displacement(word_at(code, open + 4 * static_cast<std::size_t>(k)));
        if (!displacement) continue;
        const auto target = std::min(k + *displacement / 4, count);
        for (auto j = k + 1; j < target; ++j) skippable[static_cast<std::size_t>(j)] = true;
    }
    return skippable;
}

/// Whether one of `registers` is live into the window [open, end], the store after the window
/// counted as a read: a word reads it before a write that every path through the window passes, or
/// there is no such write.
bool live_into_window(std::span<const std::byte> code, std::size_t open, std::size_t end, std::uint32_t registers) {
    const auto skippable = skippable_words(code, open, end);
    std::uint32_t written = 0;
    for (std::size_t k = 0; open + 4 * k <= end; ++k) {
        const auto use = a64::register_use(word_at(code, open + 4 * k));
        if ((use.reads & registers & ~written) != 0) return true;
        if (!skippable[k]) written |= use.writes;
    }
    return (registers & ~written) != 0;
}

/// Builds the relocatable region for the window [open, end] when it is simple enough (ADR-0020
/// X2c): it uses x18, keeps a scratch register free, moves the stack pointer nowhere and
/// substitutes x18 in every word that uses it. Nullopt otherwise, with the cause in `problem` (nullptr for a
/// window without x18), so the x18 uses inside are refused instead. Whether the window may run again from its
/// start is restart_problem()'s question.
std::optional<ExclusiveRegion> build_exclusive_region(std::span<const std::byte> code, std::uint64_t address,
                                                      std::size_t open, std::size_t end, const char *&problem) {
    problem = nullptr;
    ExclusiveRegion region;
    region.address = address + open;
    std::uint32_t used = 0;
    bool any_x18 = false;
    for (std::size_t j = open; j <= end; j += 4) {
        const auto word = word_at(code, j);
        if (writes_stack_pointer(word)) {
            problem = window_stack;
            return std::nullopt;
        }
        if (reaches_below_stack_pointer(word)) {  // it would overwrite the scratch the island saves there
            problem = window_below_stack;
            return std::nullopt;
        }
        const auto use = a64::register_use(word);
        used |= use.reads | use.writes;
        if ((use.reads | use.writes) & x18_bit) {
            any_x18 = true;
            if (use.writes & x18_bit) region.writes_x18 = true;
        }
        region.words.push_back(word);
    }
    if (!any_x18) return std::nullopt;  // an exclusive loop without x18 needs no rewrite
    // The island loads x18 before the window when some path reads it before writing it, or leaves it
    // unwritten: the store after the window writes the value register back on every path (the first use
    // alone does not tell, a branch can skip it; ADR-0020). It loads x18 whenever the window writes
    // x18 as well: settle maps the value register to x18 from the first body word (ADR-0020h), so the
    // value register must hold the guest x18 there, both before the window's own first write of it and,
    // across a back-edge to the load-exclusive, on every later pass while slot 11 is still stale.
    region.loads_x18 = region.writes_x18 || live_into_window(code, open, end, x18_bit);

    // Free registers: the value in place of x18, and when the window writes x18 the TSD base for the
    // store-back; a window that only reads x18 loads it through the value register itself. They may
    // hold live values around the loop, so the island saves them in the red zone.
    const unsigned needed = region.writes_x18 ? 2 : 1;
    unsigned found = 0;
    for (unsigned candidate = 0; candidate < 29 && found < needed; ++candidate) {
        if (candidate == guest_x18 || (used & (1u << candidate)) != 0) continue;
        (found++ == 0 ? region.scratch : region.base) = static_cast<std::uint8_t>(candidate);
    }
    if (found < needed) {
        problem = region.writes_x18 ? window_registers : window_no_register;
        return std::nullopt;
    }
    for (const auto word : region.words) {
        const auto use = a64::register_use(word);
        if (((use.reads | use.writes) & x18_bit) && !a64::substitute(word, guest_x18, region.scratch)) {
            problem = window_field;
            return std::nullopt;
        }
    }
    return region;
}

/// Whether a direct branch anywhere in `code` lands strictly inside the window (open, end], which
/// would enter the relocated island in the middle. Indirect branches cannot be checked; the
/// compiler-built LL/SC loops of the test APK have none into their own body (ADR-0020c).
bool branch_enters_window(std::span<const std::byte> code, std::size_t open, std::size_t end) {
    for (std::size_t j = 0; j + 4 <= code.size(); j += 4) {
        if (j > open && j <= end) continue;  // branches inside the window are its own business
        if (const auto displacement = branch_displacement(word_at(code, j))) {
            const auto target = static_cast<std::int64_t>(j) + *displacement;
            if (target > static_cast<std::int64_t>(open) && target <= static_cast<std::int64_t>(end)) return true;
        }
    }
    return false;
}

/// The words of the window (open, end] that a direct branch from outside lands on, as word indices from `open`, in
/// order and without repeats (ADR-0020): each gets an entry pad that does the island's preamble and enters the body
/// there. Indirect branches cannot be checked; jump tables whose targets enter a window stay refused elsewhere.
std::vector<std::uint32_t> window_entries(std::span<const std::byte> code, std::size_t open, std::size_t end) {
    std::vector<std::uint32_t> entries;
    for (std::size_t j = 0; j + 4 <= code.size(); j += 4) {
        if (j >= open && j <= end) continue;
        if (const auto displacement = branch_displacement(word_at(code, j))) {
            const auto target = static_cast<std::int64_t>(j) + *displacement;
            if (target > static_cast<std::int64_t>(open) && target <= static_cast<std::int64_t>(end)) {
                entries.push_back(static_cast<std::uint32_t>((static_cast<std::size_t>(target) - open) / 4));
            }
        }
    }
    std::ranges::sort(entries);
    entries.erase(std::ranges::unique(entries).begin(), entries.end());
    return entries;
}

// --- Windows that run again from their start (ADR-0020) -------------------------------------
//
// A signal inside a relocated window sends the thread back to its load-exclusive, so running the
// window a second time must give what running it once gives.

/// Whether `word` may stand in such a window: data processing on general-purpose registers
/// (immediate and register; not ADR and ADRP, which the relocated island would compute for its own
/// place), a direct branch other than BL (restart_problem checks that it stays inside; the return
/// address of a BL would point into the island), a barrier, CLREX, and the exclusive pair itself.
/// Anything else the island would copy unchanged, a system instruction or SIMD register the checks
/// below cannot follow, or a memory access running twice.
bool allowed_in_window(std::uint32_t word) {
    if (is_exclusive(word) || is_clrex(word)) return true;
    if (branch_displacement(word)) return (word & 0xfc00'0000) != 0x9400'0000;  // not BL
    const auto barrier = word & 0xffff'f0ff;  // CRm cleared
    if (barrier == 0xd503'309f || barrier == 0xd503'30bf || barrier == 0xd503'30df) return true;  // DSB, DMB, ISB
    if ((word & 0x1c00'0000) == 0x1000'0000) return (word & 0x1f00'0000) != 0x1000'0000;         // DP (immediate)
    return (word & 0x0e00'0000) == 0x0a00'0000;                                                  // DP (register)
}

/// Whether `word`, allowed in a window, changes NZCV: the S forms of add and subtract (immediate,
/// shifted and extended register, with carry), ANDS and BICS, the conditional compares, RMIF, SETF8
/// and SETF16.
bool modifies_flags(std::uint32_t word) {
    if ((word & 0x1f00'0000) == 0x1100'0000 || (word & 0x1f00'0000) == 0x0b00'0000) return bit(word, 29);
    if ((word & 0x1f80'0000) == 0x1200'0000 || (word & 0x1f00'0000) == 0x0a00'0000) return ((word >> 29) & 3) == 3;
    if ((word & 0x1fe0'0000) == 0x1a00'0000) return bit(word, 29);  // ADCS, SBCS, RMIF, SETF8, SETF16
    return (word & 0x1fe0'0000) == 0x1a40'0000;                      // CCMN, CCMP
}

/// Whether `word`, allowed in a window, reads NZCV: B.cond and BC.cond, the conditional selects and
/// compares, and add and subtract with carry.
bool reads_flags(std::uint32_t word) {
    if ((word & 0xff00'0000) == 0x5400'0000) return true;                                         // B.cond, BC.cond
    if ((word & 0x1fe0'0000) == 0x1a80'0000 || (word & 0x1fe0'0000) == 0x1a40'0000) return true;  // CSEL.., CCMN, CCMP
    return (word & 0x1fe0'fc00) == 0x1a00'0000;                                                   // ADC, ADCS, SBC, SBCS
}

/// Whether `word` sets all of NZCV without reading them: ADDS, SUBS, ANDS, BICS.
bool sets_flags(std::uint32_t word) {
    return modifies_flags(word) && !reads_flags(word) && (word & 0x1fe0'0000) != 0x1a00'0000;
}

constexpr const char *window_branch_leaves =
    "it lies in an exclusive window that cannot run again from its start: a branch leaves it";
constexpr const char *window_instruction =
    "it lies in an exclusive window that cannot run again from its start: it holds an instruction other than "
    "data processing on general-purpose registers, a branch within the window (not a call), a barrier or the "
    "exclusive pair";
constexpr const char *window_memory =
    "it lies in an exclusive window that cannot run again from its start: it holds a memory access, which would run "
    "again";
constexpr const char *window_call =
    "it lies in an exclusive window that cannot run again from its start: it holds a call, whose return address would "
    "point into the island";
constexpr const char *window_writes_input =
    "it lies in an exclusive window that cannot run again from its start: it writes a register it reads first";
constexpr const char *window_reads_flags =
    "it lies in an exclusive window that cannot run again from its start: it reads the flags before it sets them";

/// Why the window [open, end] cannot run again from its load-exclusive, or nullptr when it can. It
/// holds only what allowed_in_window() allows, and no branch leaves it. It writes no register it
/// reads before writing it; x18 is exempt, the island renames it, and so is what the load-exclusive
/// loads and the status the store-exclusive writes, both of which come first or last. If it changes
/// the flags, it does not read them before it sets them.
const char *restart_problem(std::span<const std::byte> code, std::size_t open, std::size_t end) {
    const std::size_t count = (end - open) / 4 + 1;
    std::size_t commit = count - 1;  // the store-exclusive, or the CLREX that closes a window without one
    for (std::size_t k = 1; k < count; ++k) {
        if (is_store_exclusive(word_at(code, open + 4 * k))) {
            commit = k;
            break;
        }
    }
    std::uint32_t written = 0;
    bool changes_flags = false;
    for (std::size_t k = 0; k < count; ++k) {
        const auto word = word_at(code, open + 4 * k);
        if (!allowed_in_window(word)) {
            if (is_load_store(word)) return window_memory;
            // BL; BLR, BLRAA, BLRAB and their Z forms
            if ((word & 0xfc00'0000) == 0x9400'0000 || (word & 0xfeff'0000) == 0xd63f'0000) return window_call;
            return window_instruction;
        }
        if (const auto displacement = branch_displacement(word)) {
            const auto target = 4 * static_cast<std::int64_t>(k) + *displacement;
            if (target < 0 || target >= 4 * static_cast<std::int64_t>(count)) return window_branch_leaves;
        }
        if (k != commit) written |= a64::register_use(word).writes;
        changes_flags = changes_flags || modifies_flags(word);
    }
    written &= ~x18_bit;
    const auto skippable = skippable_words(code, open, end);
    const auto opening = a64::register_use(word_at(code, open));
    if ((opening.reads & written) != 0) return window_writes_input;
    std::uint32_t defined = opening.writes;
    bool flags_defined = false;
    for (std::size_t k = 1; k < count; ++k) {
        const auto word = word_at(code, open + 4 * k);
        const auto use = a64::register_use(word);
        if ((use.reads & ~defined & written) != 0) return window_writes_input;
        if (changes_flags && !flags_defined && reads_flags(word)) return window_reads_flags;
        if (!skippable[k]) {
            defined |= use.writes;
            flags_defined = flags_defined || sets_flags(word);
        }
    }
    return nullptr;
}

// --- Windows relocated as resumable islands (ADR-0020h, step C classes 2 and 3) --------------
//
// A signal taken in a relocated window is delivered at the exact instruction it interrupted, not sent
// back to the load-exclusive (leave() maps each island word to its guest instruction). So the window
// need not run the same again from its start: restart_problem above no longer gates relocation, only
// the keep-in-place windows of step B. A memory access or any other instruction in the window is
// copied in order and resumed in place. Only what the island cannot reproduce at its own address stays
// refused, and its x18 uses with it.

/// BR xN or RET xN, whose register is not x18: the register branches an exit pad can run after it has
/// restored the value register (ADR-0020).
bool is_plain_register_branch(std::uint32_t word) {
    const std::uint32_t reg = (word >> 5) & 0x1f;
    if (reg == guest_x18) return false;
    return (word & 0xffff'fc1f) == 0xd61f'0000 || (word & 0xffff'fc1f) == 0xd65f'0000;  // BR xN, RET xN
}

constexpr const char *relocated_window_call =
    "it lies in an exclusive window a signal can resume, but it holds a call, whose return address would point "
    "into the island";
constexpr const char *relocated_window_pc_relative =
    "it lies in an exclusive window a signal can resume, but it holds a pc-relative instruction the island cannot "
    "place for its own address";
constexpr const char *relocated_window_redirected =
    "it lies in an exclusive window a signal can resume, but it holds an instruction the converter redirects "
    "elsewhere (a thread-pointer access or an svc) that the island would copy and run unredirected";
constexpr const char *relocated_window_branch_leaves =
    "it lies in an exclusive window a signal can resume, but a branch leaves the window, skipping the island's "
    "tail that restores the scratch registers and stores x18 back to slot 11";
constexpr const char *relocated_window_register_branch =
    "it lies in an exclusive window a signal can resume, but it holds a register branch the island cannot "
    "retarget to its relocated body";

/// Why the window [open, end] cannot be relocated as a resumable island, or nullptr. A call's return
/// address would point into the island (and its own memory accesses would break LL/SC forward progress
/// on real hardware, so such a window is a mis-scan); a branch that leaves the window, or a register
/// branch the island cannot retarget, would skip the island's tail, which restores the scratch registers
/// and stores x18 back to slot 11; a pc-relative form emit_exclusive_region neither recomputes nor keeps
/// to one word, so it would break the island's one-word-per-guest-word map; and an instruction the
/// converter rewrites elsewhere (a guest thread-pointer read or write, an svc) the island would copy
/// verbatim and so run against the host, not the guest. The word right after the window counts as
/// outside it: a branch there skips the tail as well.
const char *relocation_problem(std::span<const std::byte> code, std::size_t open, std::size_t end,
                               bool exit_pads = false) {
    for (std::size_t j = open; j <= end; j += 4) {
        const auto word = word_at(code, j);
        // BL; BLR, BLRAA, BLRAB and their Z forms (restart_problem names the same shapes window_call).
        if ((word & 0xfc00'0000) == 0x9400'0000 || (word & 0xfeff'0000) == 0xd63f'0000) return relocated_window_call;
        // A direct branch whose target leaves [open, end], or (no displacement) a register branch -- BR,
        // RET, the pointer-authenticated branches -- which emit_exclusive_region would send straight at
        // guest code, past the tail. The in-window retry branches keep their target inside [open, end].
        // is_branch also matches the exception group (top byte 0xd4: svc, brk, hlt, hvc, dcps), which are
        // not register branches; an svc is caught by the redirected check below, so exclude 0xd4 here.
        if (const auto displacement = branch_displacement(word)) {
            const auto target = static_cast<std::int64_t>(j) + *displacement;
            if ((target < static_cast<std::int64_t>(open) || target > static_cast<std::int64_t>(end)) && !exit_pads) {
                return relocated_window_branch_leaves;
            }
        } else if (is_branch(word) && (word & 0xff00'0000) != 0xd400'0000) {
            // A plain BR xN or RET xN (N not x18) leaves through an exit pad that restores the value register and
            // runs the branch itself (ADR-0020); the value register is no register the window uses, so not xN.
            if (!(exit_pads && is_plain_register_branch(word))) return relocated_window_register_branch;
        }
        // pc_relative_words catches ADR, ADRP and the integer literal loads; the second test also catches
        // the SIMD/FP literal loads (bit 26 set) and PRFM (literal), which share the load-literal form but
        // which pc_relative_words skips -- emit_exclusive_region would keep their now-wrong imm19.
        if (pc_relative_words(word) != 0 || (word & 0x3b00'0000) == 0x1800'0000) return relocated_window_pc_relative;
        if ((word & register_mask) == mrs_tpidr_el0 || (word & register_mask) == msr_tpidr_el0 ||
            (word & svc_mask) == svc) {
            return relocated_window_redirected;
        }
    }
    return nullptr;
}

// --- Windows that keep x18 in the register (ADR-0020, the Unity test APK step B) -----------------------------
//
// XNU zeroes x18 only at a context switch (F4), which an exception brings, and every exception return clears the
// local exclusive monitor: the Arm ARM's AArch64.ExceptionReturn calls ClearExclusiveLocal unconditionally. So in
// a window that runs again from its load-exclusive when its store-exclusive fails, a pass that lost x18 fails, and
// only a pass without an exception, which kept x18, succeeds.

/// How many words after a window's retry branch x18 must be written again.
constexpr std::size_t dead_x18_reach = 16;

/// Whether the window [open, end], which an island cannot take, may run as it is with x18 in the register. It must
/// run the same again from its start (restart_problem), and no branch may enter it. It ends with its store-exclusive,
/// and the next word is CBNZ on its status register (not x18) back to the load-exclusive, so every pass ends at the
/// store-exclusive and fails when it lost x18. No path reads x18 before writing it, so a pass uses no value from
/// before its load-exclusive. No value derived from x18 decides a branch or gives the store-exclusive's address,
/// so a pass that lost x18 can neither loop nor fault, only compute values its failed store-exclusive discards;
/// nor does the window move sp or authenticate a pointer.
/// After the CBNZ, x18 is written within a few words before any read or branch: the guest's x18 lives in TSD slot
/// 11 (ADR-0020), which this window leaves alone, so x18 must be dead after it.
bool stays_in_place(std::span<const std::byte> code, std::size_t open, std::size_t end) {
    const auto closing = word_at(code, end);
    if (!is_store_exclusive(closing) || end + 4 >= code.size()) return false;
    const unsigned status = (closing >> 16) & 0x1f;
    if (status == guest_x18 || status == zero_register) return false;
    const auto retry = word_at(code, end + 4);
    if ((retry & 0x7f00'0000) != 0x3500'0000 || (retry & 0x1f) != status) return false;  // CBNZ wS|xS
    const auto back = static_cast<std::int64_t>(open) - static_cast<std::int64_t>(end + 4);
    if (conditional_branch_displacement(retry) != back) return false;
    if (restart_problem(code, open, end) != nullptr || branch_enters_window(code, open, end)) return false;
    // Two faults the checks below cannot see: sp, register 31, is no register the decoder reports, and an
    // authentication (PACIA, AUTIA, XPACI and the rest of data processing, 1 source, opcode2 1) can fault with
    // FEAT_FPAC where it would only compute a value.
    for (std::size_t j = open; j <= end; j += 4) {
        const auto word = word_at(code, j);
        if (writes_stack_pointer(word) || (word & 0xffff'0000) == 0xdac1'0000) return false;
    }

    // Written before read on every path through the window.
    const auto skippable = skippable_words(code, open, end);
    bool written = false;
    for (std::size_t k = 0; open + 4 * k <= end; ++k) {
        const auto use = a64::register_use(word_at(code, open + 4 * k));
        if ((use.reads & x18_bit) != 0 && !written) return false;
        if (!skippable[k]) written = written || (use.writes & x18_bit) != 0;
    }

    // What x18 reaches, whatever the order: registers and the flags, up to the store-exclusive, whose status is not.
    std::uint32_t tainted = x18_bit;
    bool flags = false;
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t j = open; j < end; j += 4) {
            const auto word = word_at(code, j);
            const auto use = a64::register_use(word);
            if ((use.reads & tainted) == 0 && !(flags && reads_flags(word))) continue;
            if ((use.writes & ~tainted) != 0) {
                tainted |= use.writes;
                changed = true;
            }
            if (!flags && modifies_flags(word)) flags = changed = true;
        }
    }
    for (std::size_t j = open; j < end; j += 4) {
        const auto word = word_at(code, j);
        if (!is_branch(word)) continue;  // any branch, the register branches with no displacement included
        if ((a64::register_use(word).reads & tainted) != 0 || (flags && reads_flags(word))) return false;
    }
    if ((tainted & (1u << rn_field(closing))) != 0) return false;

    // Dead after the window.
    for (std::size_t j = end + 8, n = 0; j + 4 <= code.size() && n < dead_x18_reach; j += 4, ++n) {
        const auto word = word_at(code, j);
        const auto use = a64::register_use(word);
        if ((use.reads & x18_bit) != 0) return false;
        if ((use.writes & x18_bit) != 0) return true;
        if (is_branch(word)) return false;
    }
    return false;
}

// From the use at `use_offset`, whether register `cand` (0..30) is dead right after it: walking
// forward, its first access is a write, reached before any branch and within dead_x18_reach words
// (ADR-0020 C7). The no-save island's value register must be dead, so loading the guest x18 into it and
// running the use there clobbers nothing the guest still needs. Generalizes the "dead after the window"
// walk of stays_in_place to an arbitrary register.
bool register_dead_after(std::span<const std::byte> code, std::size_t use_offset, unsigned cand) {
    const std::uint32_t bit = 1u << cand;
    for (std::size_t j = use_offset + 4, n = 0; j + 4 <= code.size() && n < dead_x18_reach; j += 4, ++n) {
        const auto word = word_at(code, j);
        const auto use = a64::register_use(word);
        if ((use.reads & bit) != 0) return false;   // read before any write -> live
        if ((use.writes & bit) != 0) return true;    // written before any read -> dead
        if (is_branch(word)) return false;           // a branch before the write -> cannot prove it dead
    }
    return false;  // the reach limit or the section's end came first
}

// The lowest general register (0..30) proven dead right after the use and not touched by the use itself
// (`operands` = its reads and writes, x18 included), so substituting it for x18 collides with no
// operand; APK_ISLAND_NO_REGISTER if none.
std::uint8_t dead_value_register(std::span<const std::byte> code, std::size_t use_offset, std::uint32_t operands) {
    for (unsigned cand = 0; cand < 31; ++cand) {
        if ((operands & (1u << cand)) != 0) continue;
        if (register_dead_after(code, use_offset, cand)) return static_cast<std::uint8_t>(cand);
    }
    return APK_ISLAND_NO_REGISTER;
}

// `count` distinct registers (0..30) proven dead right after the use and not touched by it, lowest first
// in `out`; false if fewer than `count` exist. A write use needs two (the value register Xd and the
// store-back base Xb); each must be free so the island can clobber it without the red zone.
bool dead_value_registers(std::span<const std::byte> code, std::size_t use_offset, std::uint32_t operands,
                          unsigned count, std::uint8_t out[]) {
    unsigned found = 0;
    for (unsigned cand = 0; cand < 31 && found < count; ++cand) {
        if ((operands & (1u << cand)) != 0) continue;
        if (register_dead_after(code, use_offset, cand)) out[found++] = static_cast<std::uint8_t>(cand);
    }
    return found == count;
}

// --- Jump tables through x18 (ADR-0020d) ------------------------------------------------------

constexpr std::uint32_t br_x18 = 0xd61f'0240;
constexpr std::uint32_t jump_table_trap = 0xd420'0300;  // BRK #0x18: a target without a landing pad
constexpr std::uint64_t max_jump_table_span = 32 * 1024;

// The island (see emit_jump_table): 13 words up to its BR, then the trap of 3; each landing pad has 4.
constexpr std::size_t jump_trap_word = 13;
constexpr std::size_t jump_island_words = 16;
constexpr std::size_t landing_pad_words = 4;
// The island table gives the length of an island in 16 bits (ADR-0020), which caps the span.
static_assert(jump_island_words + landing_pad_words * (max_jump_table_span / 4) <= 0xffff);

/// B.cond (not BC.cond): the condition in bits 3:0.
constexpr bool is_branch_on_flags(std::uint32_t word) {
    return (word & 0xff00'0010) == 0x5400'0000;
}
constexpr unsigned condition_hs = 0b0010;  // unsigned >=, also named CS
constexpr unsigned condition_hi = 0b1000;  // unsigned >

/// Whether `word` leaves NZCV alone, of the forms a compiler puts between a bounds check and its
/// branch: ADD and SUB (immediate, shifted or extended register) and the logical operations
/// without S, the wide moves, ADR, ADRP, loads and stores. Anything else counts as setting them.
bool leaves_flags(std::uint32_t word) {
    if (is_load_store(word)) return true;
    const auto operation = (word >> 29) & 0x3;
    if ((word & 0x1f00'0000) == 0x1100'0000 || (word & 0x1f00'0000) == 0x0b00'0000) return !bit(word, 29);
    if ((word & 0x1f00'0000) == 0x0a00'0000 || (word & 0x1f80'0000) == 0x1200'0000) return operation != 0b11;  // not ANDS
    if ((word & 0x1f80'0000) == 0x1280'0000) return true;  // MOVN, MOVZ, MOVK
    return (word & 0x1f00'0000) == 0x1000'0000;           // ADR, ADRP
}

struct BoundsCheck {
    std::size_t compare;    // offset of the CMP
    std::uint32_t entries;  // table entries the index can reach
};

/// The bounds check of the index register before the table load at `load`: CMP wI|xI, #n, then
/// B.HI (n + 1 entries) or B.HS (n). Between the CMP and the branch only words that leave the flags
/// and the index alone; between the branch and the load none that writes the index.
std::optional<BoundsCheck> bounds_check(std::span<const std::byte> code, std::size_t load, unsigned index) {
    constexpr std::size_t reach = 16 * 4;
    std::optional<unsigned> condition;
    for (std::size_t offset = load; offset >= 4 && load - offset < reach;) {
        offset -= 4;
        const auto word = word_at(code, offset);
        const bool writes_index = (a64::register_use(word).writes & (1u << index)) != 0;
        if (!condition) {
            if (is_branch_on_flags(word)) {
                condition = word & 0xf;
                if (*condition != condition_hi && *condition != condition_hs) return std::nullopt;
            } else if (writes_index) {
                return std::nullopt;
            }
            continue;
        }
        if ((word & 0x7fc0'001f) == 0x7100'001f && rn_field(word) == index) {  // SUBS (immediate) into the zero register
            const auto bound = (word >> 10) & 0xfff;
            const auto entries = *condition == condition_hi ? bound + 1 : bound;
            if (entries == 0) return std::nullopt;
            return BoundsCheck{offset, entries};
        }
        if (writes_index || !leaves_flags(word)) return std::nullopt;
    }
    return std::nullopt;
}

/// The table base in register `base` at the load at `load`: the last write of it before must be
/// ADD base, base, #low, and the last one before that ADRP base. Only the straight line back is
/// read; a loop that set the base anew further down would go unseen, and the island's check would
/// then stop the program rather than let it branch anywhere else (ADR-0020d).
std::optional<std::uint64_t> table_base(std::span<const std::byte> code, std::uint64_t address, std::size_t load,
                                        unsigned base) {
    constexpr std::size_t reach = 1024 * 4;
    std::optional<std::uint64_t> low;
    for (std::size_t offset = load; offset >= 4 && load - offset < reach;) {
        offset -= 4;
        const auto word = word_at(code, offset);
        if ((a64::register_use(word).writes & (1u << base)) == 0) continue;
        if (!low) {
            if ((word & 0xffc0'0000) != 0x9100'0000 || rd_field(word) != base || rn_field(word) != base) return std::nullopt;
            low = (word >> 10) & 0xfff;  // ADD (immediate), 64-bit, unshifted
            continue;
        }
        if ((word & 0x9f00'0000) != 0x9000'0000 || rd_field(word) != base) return std::nullopt;  // ADRP
        return pc_relative_target(word, address + offset) + *low;
    }
    return std::nullopt;
}

constexpr const char *not_a_jump_table = "it is a register branch that ends no jump table the rewriter knows";
// The table bytes are not served as read-only data, so they may lie in executable memory, where the
// x18 pass scans them as code and could rewrite an entry. Such a br stays refused rather than
// degrading to an indirect island, which would branch to a possibly corrupted runtime target (X2e).
constexpr const char *table_not_read_only = "it is a register branch whose table is not in read-only data";

/// The jump table that the `br x18` at `offset` ends, filled into `table`, or why there is none the
/// island can take (ADR-0020d).
const char *find_jump_table(std::span<const std::byte> code, std::uint64_t address, std::size_t offset,
                            const ReadOnlyData &read_only_data, JumpTable &table) {
    if (offset < 8) return not_a_jump_table;
    // ADD x18, x18, xB (or xB, x18): ADD (shifted register), 64-bit, unshifted.
    const auto add = word_at(code, offset - 4);
    if ((add & 0xffe0'fc00) != 0x8b00'0000 || rd_field(add) != guest_x18) return not_a_jump_table;
    const auto first = rn_field(add), second = (add >> 16) & 0x1f;
    if (first != guest_x18 && second != guest_x18) return not_a_jump_table;
    const auto base = first == guest_x18 ? second : first;
    if (base == guest_x18 || base == zero_register) return not_a_jump_table;
    // LDRSW x18, [xB, xI, LSL #2] or [xB, wI, UXTW #2]: LDRSW (register), scaled.
    const auto load = word_at(code, offset - 8);
    if ((load & 0xffe0'dc00) != 0xb8a0'5800 || rd_field(load) != guest_x18 || rn_field(load) != base) {
        return not_a_jump_table;
    }

    const auto check = bounds_check(code, offset - 8, (load >> 16) & 0x1f);
    if (!check) return "it is a register branch whose jump table has no bounds check before it";
    if (branch_enters_window(code, check->compare, offset)) {
        return "it is a register branch into whose jump sequence another branch leads";
    }
    // The bounds branch must leave the sequence (to the default case): a direct branch inside it
    // that lands back inside would change how many entries the index reaches (ADR-0020d).
    for (std::size_t j = check->compare; j < offset; j += 4) {
        if (const auto displacement = branch_displacement(word_at(code, j))) {
            const auto target = static_cast<std::int64_t>(j) + *displacement;
            if (target > static_cast<std::int64_t>(check->compare) && target <= static_cast<std::int64_t>(offset)) {
                return "it is a register branch whose bounds branch stays inside the jump sequence";
            }
        }
    }
    const auto start = table_base(code, address, offset - 8, base);
    if (!start) return "it is a register branch whose table base does not come from ADRP and ADD";

    const std::size_t size = 4 * std::size_t{check->entries};
    const auto entries = read_only_data ? read_only_data(*start, size) : std::span<const std::byte>{};
    if (entries.size() != size) return table_not_read_only;
    std::vector<std::uint64_t> targets;
    for (std::size_t at = 0; at < size; at += 4) {
        std::int32_t entry;
        std::memcpy(&entry, entries.data() + at, sizeof entry);
        const auto target = *start + static_cast<std::uint64_t>(std::int64_t{entry});
        if (target % 4 != 0 || target < address || target - address >= code.size()) {
            return "it is a register branch whose jump table has a target outside its code";
        }
        targets.push_back(target);
    }
    if (targets.empty()) return "it is a register branch whose jump table has no entries";  // guarded by bounds_check
    std::ranges::sort(targets);
    targets.erase(std::ranges::unique(targets).begin(), targets.end());
    if (targets.back() - targets.front() >= max_jump_table_span) {
        return "it is a register branch whose jump table spans more than 32 KiB";
    }
    table = {.address = address + offset, .table = *start, .entries = check->entries, .targets = std::move(targets)};
    return nullptr;
}

/// log2 of the bytes the landing pads cover: the span of the targets, rounded up to a power of two
/// and at least 16, so that one AND finds a target outside it or off a word. Also the one place that
/// checks a JumpTable an outside caller may have built, so the size and the emitter can trust it: the
/// targets are word-aligned, strictly ascending and no wider than the cap.
unsigned jump_table_span_bits(const JumpTable &table) {
    if (table.targets.empty()) throw RewriteError("a jump table without targets");
    for (std::size_t i = 0; i < table.targets.size(); ++i) {
        if (table.targets[i] % 4 != 0) throw RewriteError("a jump table target is not word aligned");
        if (i > 0 && table.targets[i] <= table.targets[i - 1]) {
            throw RewriteError("jump table targets are not strictly ascending");
        }
    }
    const auto span = table.targets.back() - table.targets.front() + 4;
    if (span > max_jump_table_span) throw RewriteError("a jump table spans more than the cap");
    unsigned bits = 4;
    while ((std::uint64_t{1} << bits) < span) ++bits;
    return bits;
}

std::size_t landing_pads(const JumpTable &table) {
    return (std::size_t{1} << jump_table_span_bits(table)) / 4;
}

}  // namespace

const char *instruction_kind(std::uint32_t word) {
    if (is_casp(word)) return "pair compare-and-swap";
    if (is_exclusive(word)) return "exclusive access";
    if (is_branch(word)) return "branch";
    if (writes_stack_pointer(word) || reaches_below_stack_pointer(word)) return "stack pointer use";
    return "other";
}

bool is_simd_sp_step_by_x18(std::uint32_t word) {
    // Multiple structures (0 Q 0011001 L 0 Rm opcode size Rn Rt) and single structures (0 Q 0011011 L R Rm ...),
    // both with post-index by register: bit 23 set, Rm in bits 20:16.
    const bool multiple = (word & 0xbfa0'0000) == 0x0c80'0000;
    const bool single = (word & 0xbf80'0000) == 0x0d80'0000;
    if (!multiple && !single) return false;
    return ((word >> 16) & 0x1f) == 18 && rn_field(word) == sp;
}

bool is_form_no_compiler_writes(std::uint32_t word) {
    if (is_simd_sp_step_by_x18(word) || reaches_below_stack_pointer(word)) return true;
    // 1101 0101 0 C L op0 op1 CRn CRm op2 Rt: C clear for SYS, SYSL, MSR and MRS (register), set for the pair forms.
    // op0 0 holds the hints, barriers and PSTATE moves: left out.
    if ((word & 0xff80'0000) != 0xd500'0000 || ((word >> 19) & 3) == 0) return false;
    const auto op1 = (word >> 16) & 7;
    return op1 >= 4 && op1 <= 6;
}

void scan(std::span<const std::byte> code, std::uint64_t address, Findings &findings,
          const ReadOnlyData &read_only_data, bool monitor_inside) {
    if (address % 4 != 0 || code.size() % 4 != 0) {
        throw RewriteError(std::format("code at {:#x} with {:#x} bytes is not word aligned", address, code.size()));
    }
    // First, relocate whole load-/store-exclusive windows that use x18 (ADR-0020c). Each covers
    // its offsets, so the main loop below leaves them alone. Every other window is dropped with its
    // cause, and its x18 uses are refused there with it: one without a close, one the island cannot
    // build, one a branch could enter in the middle, one that cannot run again from its start.
    // ADR-0020: a register branch that is no recognized jump table (and no return) ends the monitor hull of the
    // path that reaches it. Each one a hull met is counted in the findings, for the import report.
    const auto ends_hull = [&](std::size_t offset) {
        JumpTable table;
        if (find_jump_table(code, address, offset, read_only_data, table) == nullptr) return false;  // a jump table
        findings.hull_ending_register_branches.insert(address + offset);
        return true;
    };
    std::vector<std::pair<std::size_t, std::size_t>> covered;
    std::vector<std::tuple<std::size_t, std::size_t, const char *>> refused_windows;
    std::vector<std::size_t> lone_loads;  // load-exclusives that pair with no store-exclusive (step C C3)
    std::vector<std::size_t> unclosed_loads;  // window_unclosed loads whose uses go through C6 (step D)
    std::vector<std::pair<std::size_t, std::size_t>> all_windows;  // every load-exclusive's [open, extent], for (b)/(c)
    for (std::size_t offset = 0; offset + 4 <= code.size(); offset += 4) {
        if (!is_load_exclusive(word_at(code, offset))) continue;
        const auto end = exclusive_window_end(code, offset);
        all_windows.emplace_back(offset, end ? *end : unclosed_window(code, offset).first);
        if (!end) {
            if (lone_load_exclusive(code, offset)) {
                lone_loads.push_back(offset);  // not a window: its x18 uses run in ordinary islands (C3)
                continue;
            }
            const auto [last, initial_problem] = unclosed_window(code, offset);
            const char *problem = initial_problem;
            // ADR-0020 step D: a window that does not close within the cap and whose closure reaches no
            // register branch has its x18 uses decided by the C6 monitor-escape test below, not blanket-
            // refused here; a reachable store, register branch or out-of-section edge still refuses one.
            // A window another load-exclusive interrupts (window_nested) is decided the same way (ADR-0020): that load
            // re-arms the monitor, which ends this window's hull like a CLREX, so each x18 use is judged by the paths from
            // its own load-exclusive to a store-exclusive.
            if (problem == window_unclosed || problem == window_nested) {
                const auto register_branches = reached_register_branches(code, offset, ends_hull);
                if (register_branches.empty()) {
                    unclosed_loads.push_back(offset);
                    continue;
                }
                // Step E sizing: the window stays refused, but name whether every register branch its
                // closure reaches is a jump table in read-only data (step E could follow it) or not.
                const bool all_jump_tables = std::ranges::all_of(register_branches, [&](std::size_t rb) {
                    JumpTable table;
                    return find_jump_table(code, address, rb, read_only_data, table) == nullptr;
                });
                problem = all_jump_tables ? window_unclosed_jump_table : window_unclosed_register_branch;
            }
            refused_windows.emplace_back(offset, last, problem);
            continue;
        }
        const char *problem = nullptr;
        auto region = build_exclusive_region(code, address, offset, *end, problem);
        if (!region) {
            if (problem && stays_in_place(code, offset, *end)) {
                findings.in_place_windows.push_back(address + offset);
                covered.emplace_back(offset, *end);
            } else if (problem) {
                refused_windows.emplace_back(offset, *end, problem);
            }
            continue;
        }
        // A branch from outside into the middle of the window gets an entry pad (ADR-0020), so it no longer refuses.
        problem = relocation_problem(code, offset, *end, true);
        if (problem) {
            refused_windows.emplace_back(offset, *end, problem);
            continue;
        }
        region->entries = window_entries(code, offset, *end);
        findings.exclusive_regions.push_back(std::move(*region));
        covered.emplace_back(offset, *end);
    }
    const auto refused_window = [&](std::size_t offset) -> const char * {
        for (const auto &[open, end, problem] : refused_windows) {
            if (offset >= open && offset <= end) return problem;
        }
        return nullptr;
    };
    // The innermost load-exclusive construct [open, extent] that holds `offset`, for the (b)/(c) split: a refused
    // window, or a lone/unclosed/in-sequence construct. None when the use is in no exclusive construct (a register
    // branch, the thread pointer). live_into_window() below decides defined-in-loop vs live-in over it.
    const auto enclosing_window = [&](std::size_t offset) -> std::optional<std::pair<std::size_t, std::size_t>> {
        std::optional<std::pair<std::size_t, std::size_t>> best;
        for (const auto &[open, extent] : all_windows) {
            if (offset >= open && offset <= extent && (!best || open > best->first)) best = {open, extent};
        }
        return best;
    };
    const auto is_covered = [&](std::size_t offset) {
        return std::ranges::any_of(covered, [&](const auto &span) { return offset >= span.first && offset <= span.second; });
    };
    const auto is_lone_load = [&](std::size_t offset) { return std::ranges::find(lone_loads, offset) != lone_loads.end(); };
    const auto is_unclosed_load = [&](std::size_t offset) {
        return std::ranges::find(unclosed_loads, offset) != unclosed_loads.end();
    };
    // Whether a jump table target lies inside a relocated window, past its first word (ADR-0020d).
    const auto enters_window = [&](std::uint64_t target) {
        const auto offset = target - address;
        return std::ranges::any_of(covered, [&](const auto &span) { return offset > span.first && offset <= span.second; });
    };

    // x18 uses a non-lone load-exclusive's monitor still reaches past a direct branch out of its run,
    // and of those the ones from which a store-exclusive or register branch is still reachable: only
    // those could put an island's memory inside a live LL/SC.
    const auto branch_live = branch_reached_sequence(code);
    const auto monitor_escape = monitor_escapes(code, branch_live, ends_hull);
    // Words that some load-literal (LDR/LDRSW/SIMD-literal/PRFM) reads as a constant: data even when the word
    // decodes as an instruction, so a svc among them is kept as it is, not rewritten (the svc decision below).
    std::vector<bool> literal_target(code.size() / 4, false);
    for (std::size_t j = 0; j + 4 <= code.size(); j += 4) {
        const auto word = word_at(code, j);
        if ((word & 0x3b00'0000) != 0x1800'0000) continue;  // the load-literal form
        const std::int64_t imm19 = static_cast<std::int32_t>(word << 8) >> 13;
        const std::int64_t target = static_cast<std::int64_t>(j) + imm19 * 4;
        if (target >= 0 && static_cast<std::uint64_t>(target) + 4 <= code.size()) {
            literal_target[static_cast<std::size_t>(target) / 4] = true;
        }
    }
    // Whether the scan is between a load-exclusive and the store-exclusive or CLREX that ends it.
    bool exclusive_sequence = false;
    for (std::size_t offset = 0; offset < code.size(); offset += 4) {
        const auto instruction = word_at(code, offset);
        // A guest read of TPIDRRO_EL0 yields the Darwin TSD base, where the x18 islands keep the guest's x18 (slot
        // 11). It refuses the file wherever it appears: before is_covered, so a read inside a window another
        // island relocates (which would copy and run it) is caught too; and before the x18 use below, so
        // `mrs x18, TPIDRRO_EL0` is refused here rather than islanded as an ordinary x18 write. Android never
        // reads TPIDRRO_EL0, as XNU and Linux leave it zero at EL0.
        if ((instruction & register_mask) == mrs_tpidrro_el0_pattern) {
            findings.tpidrro_reads.push_back(address + offset);
            continue;
        }
        // FEAT_LSUI words are undefined on this CPU, on Android's hardware too: they trap before they write anything,
        // so they need no island, whatever registers they name. Kept as they are and counted.
        if (is_feat_lsui(instruction)) {
            findings.undefined_words.push_back(address + offset);
            continue;
        }
        if (is_covered(offset)) continue;
        const std::uint64_t at = address + offset;
        const auto rt = static_cast<std::uint8_t>(instruction & 0x1f);
        const auto use = a64::register_use(instruction);
        const bool reads = (use.reads & x18_bit) != 0;
        const bool writes = (use.writes & x18_bit) != 0;

        if (reads || writes) {
            if (reads && is_register_dump(code, offset)) {
                findings.x18_saves.push_back(at);
            } else if (reads) {
                findings.x18_reads.push_back(at);
            } else {
                findings.x18_writes.push_back(at);
            }
            const char *window_reason = refused_window(offset);
            const char *reason = window_reason;
            if (!reason) {
                reason = (exclusive_sequence && !is_exclusive(instruction))
                                 || (branch_live.contains(offset) && monitor_escape.contains(offset))
                             ? inside_exclusive_sequence
                             : unsupported_reason(instruction, is_lone_load(offset));
            }
            // (b) ADR-0020 C7: an in-sequence x18 use that no whole-window island took can still be
            // relocated to a no-save island over a register proven dead right after it. The island
            // touches only the TSD granule (C3b KEEPS the monitor inside a live LL/SC) and needs no
            // red-zone save, so dead registers are enough. Only a non-branch, non-exclusive use that
            // falls through to the next instruction qualifies: the island runs it and returns to site+4.
            // A read use needs one dead register (the value); a write use needs two -- the value and the
            // store-back base that returns the new x18 to slot 11 (a read-modify-write is a write use).
            bool nosave = false;
            if (reason == inside_exclusive_sequence && (reads || writes) && !is_branch(instruction)
                && !is_exclusive(instruction)) {
                const std::uint32_t operands = use.reads | use.writes;
                if (writes) {
                    std::uint8_t registers[2];
                    if (dead_value_registers(code, offset, operands, 2, registers)
                        && a64::substitute(instruction, guest_x18, registers[0])) {
                        findings.sites.push_back(
                            {at, SiteKind::x18_nosave, registers[0], instruction, registers[1]});
                        reason = nullptr;
                        nosave = true;
                    }
                } else {
                    const auto value = dead_value_register(code, offset, operands);
                    if (value != APK_ISLAND_NO_REGISTER && a64::substitute(instruction, guest_x18, value)) {
                        findings.sites.push_back({at, SiteKind::x18_nosave, value, instruction});
                        reason = nullptr;
                        nosave = true;
                    }
                }
            }
            // ADR-0020: a use that only a window's shape, an exclusive sequence or its own exclusive access refuses
            // runs in an ordinary island, whose memory accesses then lie inside the guest's LL/SC. A register branch has
            // its own islands, so is not taken here.
            if (monitor_inside && reason != nullptr &&
                (window_reason != nullptr || reason == inside_exclusive_sequence || is_exclusive(instruction)) &&
                !(is_branch(instruction) && !is_two_way_branch(instruction))) {
                const char *own = unsupported_reason(instruction, true);
                if (own == nullptr) findings.monitor_inside_sites.insert(at);
                reason = own;
            }
            if (instruction == br_x18 && window_reason == nullptr && reason != inside_exclusive_sequence) {
                // A br x18 runs as the end of a jump table through landing pads (X2d), or, when it ends
                // no jump table the rewriter knows, as a general indirect island that branches to the
                // guest x18 (X2e). A recognized table whose target enters a relocated exclusive window
                // stays refused: the indirect island cannot check the runtime target against it.
                JumpTable table;
                const char *table_reason = find_jump_table(code, address, offset, read_only_data, table);
                if (!table_reason && std::ranges::any_of(table.targets, enters_window)) {
                    reason = "it is a register branch whose jump table leads into a relocated exclusive window";
                } else if (!table_reason) {
                    findings.jump_tables.push_back(std::move(table));
                    reason = nullptr;
                } else if (table_reason == table_not_read_only) {
                    reason = table_reason;  // a table in executable memory: stay refused, do not degrade (X2e)
                } else {
                    findings.sites.push_back({at, SiteKind::x18, guest_x18, instruction});  // the indirect island
                    reason = nullptr;
                }
            } else if (!reason && !nosave) {
                findings.sites.push_back({at, SiteKind::x18, guest_x18, instruction});
            }
            if (reason) {
                findings.x18_unsupported.push_back({at, reason, instruction});
                // Split the refused use (ADR-0020 (b)/(c)): x18 defined in its exclusive construct before any read,
                // or live into it; a use in no exclusive construct is in neither count.
                if (const auto window = enclosing_window(offset)) {
                    if (live_into_window(code, window->first, window->second, x18_bit)) {
                        ++findings.x18_live_in;
                    } else {
                        ++findings.x18_defined_in_loop;
                    }
                }
            }
        } else if ((instruction & register_mask) == mrs_tpidr_el0) {
            findings.sites.push_back({at, SiteKind::thread_pointer_read, rt});
        } else if ((instruction & register_mask) == msr_tpidr_el0) {
            findings.sites.push_back({at, SiteKind::thread_pointer_write, rt});
        } else if ((instruction & register_mask) == mrs_ctr_el0) {
            findings.sites.push_back({at, SiteKind::cache_type_read, rt});
        } else if ((instruction & svc_mask) == svc) {
            // Linux takes the syscall number from x8 and never looks at the immediate (el0_svc), so every svc #imm
            // is a syscall, whatever its immediate: one rule, as the kernel has. The one exception is a word that a
            // PC-relative literal load provably reads: that is data, kept as it is, for svc #0 as for any other.
            if (literal_target[offset / 4]) {
                findings.data_syscalls.push_back(at);
            } else {
                findings.sites.push_back({at, SiteKind::syscall, 0});
            }
        }

        if (is_exclusive(instruction)) {
            // A lone load (step C C3) or a window_unclosed load (step D) opens no blanket sequence: its
            // following x18 uses are decided one by one (C3 islands them; step D by monitor_escapes).
            exclusive_sequence = is_load_exclusive(instruction) && !is_lone_load(offset) && !is_unclosed_load(offset);
        } else if (is_clrex(instruction)) {
            exclusive_sequence = false;
        }
    }
}

/// The sign-extended 21-bit immediate of an ADR or ADRP (immhi bits 23:5, immlo bits 30:29), in bytes.
std::int64_t adr_immediate(std::uint32_t word) {
    const std::int64_t imm = static_cast<std::int64_t>(((word >> 5) & 0x7ffff) << 2 | ((word >> 29) & 0x3));
    return (imm << 43) >> 43;  // sign-extend from bit 20
}

bool has_external_entry(std::span<const std::byte> code, std::uint64_t base, std::size_t begin, std::size_t end) {
    // Strictly inside (begin, end): a reach to begin is the normal entry, end is the next function.
    const auto interior = [&](std::int64_t offset) {
        return offset > static_cast<std::int64_t>(begin) && offset < static_cast<std::int64_t>(end);
    };
    for (std::size_t j = 0; j + 4 <= code.size(); j += 4) {
        if (j >= begin && j < end) continue;  // the function's own branches and address arithmetic are internal
        const auto word = word_at(code, j);
        if (const auto displacement = branch_displacement(word)) {  // B, BL, B.cond, CBZ/CBNZ, TBZ/TBNZ
            if (interior(static_cast<std::int64_t>(j) + *displacement)) return true;
        } else if ((word & 0x9f00'0000) == 0x1000'0000) {  // ADR: pc + imm21
            if (interior(static_cast<std::int64_t>(j) + adr_immediate(word))) return true;
        } else if ((word & 0x9f00'0000) == 0x9000'0000 && j + 8 <= code.size()) {  // ADRP paired with an adjacent ADD
            const auto add = word_at(code, j + 4);
            if ((add & 0xff00'0000) == 0x9100'0000 && ((add >> 5) & 0x1f) == (word & 0x1f)) {  // ADD (imm), Rn = ADRP's Rd
                const std::int64_t page =
                    static_cast<std::int64_t>((base + j) & ~std::uint64_t{0xfff}) + (adr_immediate(word) << 12);
                const std::uint64_t imm12 = (add >> 10) & 0xfff;
                const std::int64_t added = ((add >> 22) & 1) ? static_cast<std::int64_t>(imm12 << 12)
                                                             : static_cast<std::int64_t>(imm12);
                if (interior(page + added - static_cast<std::int64_t>(base))) return true;
            }
        }
    }
    return false;
}

bool has_internal_branch_to_begin(std::span<const std::byte> code, std::size_t begin, std::size_t end) {
    for (std::size_t offset = begin; offset + 4 <= end; offset += 4) {
        const auto word = word_at(code, offset);
        if ((word & 0xfc00'0000) == 0x9400'0000) continue;  // BL: a call, its island stores before the branch
        if (const auto displacement = branch_displacement(word)) {  // B, B.cond, CBZ/CBNZ, TBZ/TBNZ
            if (static_cast<std::int64_t>(offset) + *displacement == static_cast<std::int64_t>(begin)) return true;
        }
    }
    return false;
}

/// A store that spills x30 to the stack (STR x30, [sp, ...], STP x29/x30, [sp, ...]): a load/store with base sp that
/// reads x30 and does not write it (which would be a load). The spilled return address, returned to later, lands in
/// the call island and is handled there, so it is not a leak.
bool is_x30_stack_store(std::uint32_t word) {
    if (!is_load_store(word) || rn_field(word) != sp) return false;
    const auto use = a64::register_use(word);
    return (use.reads & (1u << x30)) != 0 && (use.writes & (1u << x30)) == 0;
}

bool c_entry_runs_first_instruction(std::uint32_t first) {
    // A control transfer there would leave the island without the load, or skip the body; a pc-relative instruction
    // would run at the island's PC, not the function's. Everything else runs correctly in the entry island.
    return !is_branch(first) && pc_relative_words(first) == 0 && (first & 0x3b00'0000) != 0x1800'0000;
}

bool reads_link_register_as_value(std::span<const std::byte> code) {
    for (std::size_t offset = 0; offset + 4 <= code.size(); offset += 4) {
        const auto word = word_at(code, offset);
        const auto use = a64::register_use(word);
        if ((use.reads & (1u << x30)) != 0 && !is_register_return(word) && !is_x30_stack_store(word)) {
            return true;  // x30 read as a value, not a return (RET/RETAA/RETAB) or a stack spill
        }
    }
    return false;
}

bool call_leaks_link_register(std::span<const std::byte> code) {
    bool has_call = false;
    for (std::size_t offset = 0; offset + 4 <= code.size(); offset += 4) {
        const auto word = word_at(code, offset);
        if ((word & 0xfc00'0000) == 0x9400'0000) {  // BL
            if (*branch_displacement(word) == 4) return true;  // bl .+4: a PC-getter
            has_call = true;
        } else if (is_register_call(word)) {  // BLR and its forms
            has_call = true;
        }
    }
    // The read and the call need no order: a branch or loop can run a read before the call after it, so any call
    // plus any such read is unsafe. Sound without a CFG, at the cost of the rare read-only-before-a-call function.
    return has_call && reads_link_register_as_value(code);
}

std::optional<unsigned> free_caller_saved_register(std::span<const std::byte> code) {
    std::uint32_t used = 0;
    bool leaf = true;  // no call and no branch out of the function; then the argument registers are safe to rename into
    for (std::size_t offset = 0; offset + 4 <= code.size(); offset += 4) {
        const auto word = word_at(code, offset);
        const auto use = a64::register_use(word);
        used |= use.reads | use.writes;
        if ((word & 0xffe0'001f) == 0xd400'0001) used |= 0x1ffu;  // svc reads x0-x8 implicitly (ADR-0020 must-have 8)
        if ((word & 0xfc00'0000) == 0x9400'0000) {  // BL: a call
            leaf = false;
        } else if ((word & 0xffff'fc1f) == 0xd63f'0000 || (word & 0xffff'fc1f) == 0xd61f'0000) {  // BLR, BR
            leaf = false;
        } else if (const auto displacement = branch_displacement(word)) {  // B, B.cond, CBZ/CBNZ, TBZ/TBNZ
            const auto target = static_cast<std::int64_t>(offset) + *displacement;
            if (target < 0 || target >= static_cast<std::int64_t>(code.size())) leaf = false;  // a branch out
        }
    }
    // The temporaries x9-x15 are always safe. The argument registers x2-x7 only in a leaf: a callee, or the target of
    // a tail branch out, reads x0-x7, and the function may pass a register it never touches through untouched. Never
    // x0 or x1 (the caller reads them after RET as a pass-through return), x8, x16/x17, x18, x19-x28, x29 or x30.
    static constexpr unsigned temporaries[] = {9, 10, 11, 12, 13, 14, 15};
    static constexpr unsigned arguments[] = {2, 3, 4, 5, 6, 7};
    for (const unsigned candidate : temporaries) {
        if ((used & (1u << candidate)) == 0) return candidate;
    }
    if (leaf) {
        for (const unsigned candidate : arguments) {
            if ((used & (1u << candidate)) == 0) return candidate;
        }
    }
    return std::nullopt;
}

bool can_rename_x18(std::span<const std::byte> code) {
    // A fixed probe register: whether x18's field can be redirected does not depend on the target register, so this
    // answers the same as rename_x18's first pass for any `reg` -- false only for a CASP pair or an ST64B block.
    constexpr unsigned probe = 9;
    for (std::size_t offset = 0; offset + 4 <= code.size(); offset += 4) {
        const auto word = word_at(code, offset);
        const auto use = a64::register_use(word);
        if (((use.reads | use.writes) & x18_bit) == 0) continue;
        if (!a64::substitute(word, guest_x18, probe)) return false;
    }
    return true;
}

bool rename_x18(std::span<std::byte> code, unsigned reg) {
    if (!can_rename_x18(code)) return false;  // some x18 use has no register field to redirect
    // Redirect every x18 use in place (same instruction size, so nothing shifts).
    for (std::size_t offset = 0; offset + 4 <= code.size(); offset += 4) {
        const auto word = word_at(code, offset);
        const auto use = a64::register_use(word);
        if (((use.reads | use.writes) & x18_bit) == 0) continue;
        const auto renamed = *a64::substitute(word, guest_x18, reg);
        std::memcpy(code.data() + offset, &renamed, sizeof renamed);
    }
    return true;
}

std::size_t stub_size(const Site &site) {
    switch (site.kind) {
        case SiteKind::thread_pointer_read: return site.reg == zero_register ? 0 : 4 * read_island_words;
        case SiteKind::cache_type_read: return site.reg == zero_register ? 0 : 4 * cache_type_read_island_words;
        case SiteKind::thread_pointer_write: return 4 * write_island_words;
        case SiteKind::syscall: return 4 * syscall_veneer_words;
        case SiteKind::x18: return 4 * x18_island_words(site.instruction);
        case SiteKind::x18_nosave: {
            // mrs, bic, ldr (load the guest x18 into the dead register); the use (1 to 3 words); for a
            // write use mrs, bic, str (store the new x18 back through the second dead register); the
            // branch back. No red-zone save -- the registers are dead.
            const auto body = std::max<std::size_t>(pc_relative_words(site.instruction), 1);
            const bool writes = site.base != APK_ISLAND_NO_REGISTER;
            return 4 * (3 + body + (writes ? 3u : 0u) + 1);
        }
    }
    throw RewriteError("unknown site kind");
}

std::uint32_t emit(const Site &site, std::uint64_t site_address, std::uint64_t stub_address,
                   std::uint64_t syscall_slot_address, std::span<std::byte> stub) {
    if (stub.size() != stub_size(site)) throw RewriteError("the stub buffer has the wrong size");
    StubWriter write(stub, stub_address);
    const std::uint64_t back = site_address + 4;

    switch (site.kind) {
        case SiteKind::thread_pointer_read:
            // A read into xzr has no effect at all, so it needs no island.
            if (site.reg == zero_register) return nop;
            write(mrs_tpidrro_el0(site.reg));
            write(bic_7(site.reg, site.reg));
            write(ldr_unsigned(site.reg, site.reg, guest_thread_pointer_offset));
            break;

        case SiteKind::cache_type_read:
            // A read into xzr has no effect at all, so it needs no island.
            if (site.reg == zero_register) return nop;
            // Load the synthesised CTR_EL0 value; the common branch-back follows. MOVZ clears the register's
            // upper bits, so the high 32 read as zero as a real CTR_EL0 read gives them.
            write(movz(site.reg, static_cast<std::uint16_t>(ctr_el0_value), 0));
            write(movk(site.reg, static_cast<std::uint16_t>(ctr_el0_value >> 16), 1));
            break;

        case SiteKind::thread_pointer_write: {
            // One scratch register, saved below the stack pointer. AArch64 has no red zone and keeps
            // sp 16-byte aligned, so a pre-indexed store of 16 bytes is always allowed.
            const unsigned scratch = site.reg == x16 ? x17 : x16;
            write(str_pre_index(scratch, sp, -16));
            write(mrs_tpidrro_el0(scratch));
            write(bic_7(scratch, scratch));
            write(str_unsigned(site.reg, scratch, guest_thread_pointer_offset));
            write(ldr_post_index(scratch, sp, 16));
            break;
        }

        case SiteKind::x18: {
            if (is_casp(site.instruction)) {
                // The pair island (ADR-0020): see casp_island_words.
                const auto even = casp_scratch(site.instruction);
                if (!even) throw RewriteError("no scratch pair for a CASP island");
                const unsigned e = *even, o = *even + 1;
                std::uint32_t word = site.instruction;
                if (casp_rs(word) == 18) word = (word & ~(0x1fu << 16)) | (e << 16);
                if (casp_rt(word) == 18) word = (word & ~0x1fu) | e;
                write(stur(e, sp, scratch_slot_0));
                write(stur(o, sp, scratch_slot_1));
                write(mrs_tpidrro_el0(e));
                write(bic_7(e, e));
                write(ldr_unsigned(e, e, guest_x18_offset));
                write(0xaa00'03e0u | (19u << 16) | o);  // mov E+1, x19
                write(word);
                if (casp_writes_x18(site.instruction)) {
                    write(0xaa00'03e0u | (o << 16) | 19u);  // mov x19, E+1: the old second half
                    write(mrs_tpidrro_el0(o));
                    write(bic_7(o, o));
                    write(str_unsigned(e, o, guest_x18_offset));  // x18 back to slot 11
                }
                write(ldur(e, sp, scratch_slot_0));
                write(ldur(o, sp, scratch_slot_1));
                write(b(write.next_address(), back));
                write.finish();
                return b(site_address, stub_address);
            }
            if (is_two_way_branch(site.instruction)) {
                // A two-way island: read guest x18 into the value scratch, test it with the branch
                // retargeted three words ahead, and restore the scratch on both exits before leaving.
                // Holds for CMPBR too (it reads a second register directly, x18 only through value).
                const auto value = scratch_registers(site.instruction).value;
                const auto tested = a64::substitute(site.instruction, guest_x18, value);
                if (!tested) throw RewriteError("x18 cannot be substituted in a two-way branch");
                write(stur(value, sp, scratch_slot_0));
                write(mrs_tpidrro_el0(value));
                write(bic_7(value, value));
                write(ldr_unsigned(value, value, guest_x18_offset));
                write(with_any_branch_displacement(*tested, 3 * 4));  // taken: skip to the restore below
                write(ldur(value, sp, scratch_slot_0));              // not taken: restore, then fall through
                write(b(write.next_address(), back));
                write(ldur(value, sp, scratch_slot_0));              // taken: restore, then branch on
                const auto taken = site_address + static_cast<std::uint64_t>(*branch_displacement(site.instruction));
                write(b(write.next_address(), taken));
                write.finish();
                return b(site_address, stub_address);
            }
            if (is_indirect_branch_on_x18(site.instruction)) {
                // An indirect island: load the guest x18 into x16 and branch to it. x16 (IP0) is dead
                // at both forms under the AArch64 PCS: BLR x18 is a call, so x16 is caller-saved and
                // not an argument; BR x18 is a tail branch to a function entry, where x16 is undefined
                // (and x18, reserved on Android, is never an intra-procedure branch register). So
                // clobbering x16 past the branch is sound for conforming code. A signal stopped inside
                // the island restores x16 (and, for BLR, x30) from the red zone and returns to the
                // site, so the pass re-runs cleanly (ADR-0020e).
                const bool is_call = site.instruction == 0xd63f'0240u;  // blr x18
                write(stur(x16, sp, scratch_slot_0));
                if (is_call) write(stur(x30, sp, scratch_slot_1));
                write(mrs_tpidrro_el0(x16));
                write(bic_7(x16, x16));
                write(ldr_unsigned(x16, x16, guest_x18_offset));
                if (is_call) {
                    // The guest's return address, the instruction after the call, for the island's place.
                    write(adrp(x30, write.next_address(), back));
                    write(add_immediate(x30, x30, back & 0xfff));
                }
                write(br(x16));
                write.finish();
                return b(site_address, stub_address);
            }
            if (is_sp_from_x18(site.instruction)) {
                // SP := f(x18) (ADR-0020, amendment): the new SP is computed in r, and the two saved scratch
                // registers are copied into the red zone of the NEW sp before it is written. So the runtime's signal
                // settling (before the commit back to the site, after it on, the registers always from sp - 128)
                // holds on both sides of the write.
                const auto scratch = scratch_registers(site.instruction);
                if (!scratch.found) throw RewriteError("no scratch registers for an SP island");
                const unsigned r = scratch.value, t = scratch.base;
                write(stur(r, sp, scratch_slot_0));
                write(stur(t, sp, scratch_slot_1));
                write(mrs_tpidrro_el0(r));
                write(bic_7(r, r));
                write(ldr_unsigned(r, r, guest_x18_offset));
                const std::uint32_t fields = (0x1fu << 5) | 0x1fu;
                write((site.instruction & ~fields) | (r << 5) | r);  // the word with Rn = Rd = r: the new SP
                write(stur(t, r, scratch_slot_1));                                     // t still holds its original
                write(ldur(t, sp, scratch_slot_0));                                    // the saved original of r
                write(stur(t, r, scratch_slot_0));
                write(add_immediate(sp, r, 0));                                        // the commit: sp = the new SP
                write(ldur(r, sp, scratch_slot_0));
                write(ldur(t, sp, scratch_slot_1));
                write(b(write.next_address(), back));
                write.finish();
                return b(site_address, stub_address);
            }
            const auto use = a64::register_use(site.instruction);
            const bool reads = (use.reads & (1u << 18)) != 0, writes = (use.writes & (1u << 18)) != 0;
            const auto scratch = scratch_registers(site.instruction);
            if (!scratch.found) throw RewriteError("no scratch register for an x18 island");
            const auto substituted = a64::substitute(site.instruction, guest_x18, scratch.value);
            if (!substituted) throw RewriteError("x18 cannot be substituted in this instruction");
            write(stur(scratch.value, sp, scratch_slot_0));
            if (writes) write(stur(scratch.base, sp, scratch_slot_1));
            if (reads) {
                write(mrs_tpidrro_el0(scratch.value));
                write(bic_7(scratch.value, scratch.value));
                write(ldr_unsigned(scratch.value, scratch.value, guest_x18_offset));
            }
            if (const auto words = pc_relative_words(site.instruction)) {
                // The same address, computed for the island's place: ADRP, then ADD and the load.
                const auto target = pc_relative_target(site.instruction, site_address);
                write(adrp(scratch.value, write.next_address(), target));
                if (words >= 2) write(add_immediate(scratch.value, scratch.value, target & 0xfff));
                if (words == 3) {
                    constexpr std::uint32_t loads[] = {0xb940'0000, 0xf940'0000, 0xb980'0000};  // LDR W, X; LDRSW
                    write(loads[site.instruction >> 30] | reg(scratch.value, 5) | reg(scratch.value, 0));
                }
            } else {
                write(*substituted);
            }
            if (writes) {
                write(mrs_tpidrro_el0(scratch.base));
                write(bic_7(scratch.base, scratch.base));
                write(str_unsigned(scratch.value, scratch.base, guest_x18_offset));
            }
            write(ldur(scratch.value, sp, scratch_slot_0));
            if (writes) write(ldur(scratch.base, sp, scratch_slot_1));
            break;
        }

        case SiteKind::syscall: {
            // x16 and x30 are the only registers the veneer touches, so they are the only ones it
            // saves; the syscall entry of the runtime keeps everything else, flags included.
            if (syscall_slot_address % 8 != 0) {
                throw RewriteError(std::format("the syscall slot at {:#x} is not 8-byte aligned", syscall_slot_address));
            }
            write(stp_pre_index(x16, x30, sp, -16));
            write(adrp(x16, write.next_address(), syscall_slot_address));
            write(ldr_unsigned(x16, x16, syscall_slot_address & 0xfff));
            write(blr(x16));
            write(ldp_post_index(x16, x30, sp, 16));
            break;
        }

        case SiteKind::x18_nosave: {
            // A use over registers proven dead right after it (ADR-0020 C7): load the guest x18 from the
            // TSD into the dead value register, run the use there, and branch back. No red-zone save (the
            // registers are dead). A write use also stores the new x18 back to slot 11 through a second
            // dead register; a read use leaves x18 unchanged, so its only memory access is the TSD load,
            // which C3b keeps the monitor across. (The write use's load and store are both to slot 11.)
            const auto value = site.reg;
            const auto substituted = a64::substitute(site.instruction, guest_x18, value);
            if (!substituted) throw RewriteError("x18 cannot be substituted in a no-save island");
            write(mrs_tpidrro_el0(value));
            write(bic_7(value, value));
            write(ldr_unsigned(value, value, guest_x18_offset));
            if (const auto words = pc_relative_words(site.instruction)) {
                const auto target = pc_relative_target(site.instruction, site_address);
                write(adrp(value, write.next_address(), target));
                if (words >= 2) write(add_immediate(value, value, target & 0xfff));
                if (words == 3) {
                    constexpr std::uint32_t loads[] = {0xb940'0000, 0xf940'0000, 0xb980'0000};  // LDR W, X; LDRSW
                    write(loads[site.instruction >> 30] | reg(value, 5) | reg(value, 0));
                }
            } else {
                write(*substituted);
            }
            if (site.base != APK_ISLAND_NO_REGISTER) {  // a write use returns the new x18 to the TSD
                write(mrs_tpidrro_el0(site.base));
                write(bic_7(site.base, site.base));
                write(str_unsigned(value, site.base, guest_x18_offset));
            }
            break;
        }
    }
    write(b(write.next_address(), back));
    write.finish();
    return b(site_address, stub_address);
}

namespace {

/// The branches of the window that leave it (a direct branch whose target is outside [0, 4 * words), the word after
/// the window included), in word order: each runs through an exit pad (ADR-0020).
std::vector<std::size_t> window_exits(const ExclusiveRegion &region) {
    std::vector<std::size_t> exits;
    for (std::size_t index = 0; index < region.words.size(); ++index) {
        if (const auto displacement = branch_displacement(region.words[index])) {
            const auto target = 4 * static_cast<std::int64_t>(index) + *displacement;
            if (target < 0 || target >= 4 * static_cast<std::int64_t>(region.words.size())) exits.push_back(index);
        } else if (is_plain_register_branch(region.words[index])) {
            exits.push_back(index);  // a register branch always leaves the window
        }
    }
    return exits;
}

}  // namespace

namespace {

/// The words of an exit pad: the restore of the value register and the branch, and in a window that writes x18 the tail's
/// store-back before them (mrs, bic, str) and the base's restore.
std::size_t exit_pad_words(const ExclusiveRegion &region) { return region.writes_x18 ? 6 : 2; }

/// The words of the island without its pads: the preamble, the window and the tail.
std::size_t island_words_without_pads(const ExclusiveRegion &region) {
    std::size_t words = 1 /* save value */ + region.words.size() + 1 /* restore value */ + 1 /* branch */;
    if (region.loads_x18) words += 3;                 // mrs, bic, ldr before the window
    if (region.writes_x18) words += 1 + 3 + 1;         // save base; mrs, bic, str; restore base
    return words;
}

/// The words of the preamble an entry pad repeats, before its branch into the body.
std::size_t island_preamble_words(const ExclusiveRegion &region) {
    return 1 + (region.writes_x18 ? 1u : 0u) + (region.loads_x18 ? 3u : 0u);
}

}  // namespace

std::size_t exclusive_region_stub_size(const ExclusiveRegion &region) {
    std::size_t words = island_words_without_pads(region);
    words += exit_pad_words(region) * window_exits(region).size();               // an exit pad per leaving branch
    words += region.entries.size() * (island_preamble_words(region) + 1);        // an entry pad per entry: preamble, b
    return 4 * words;
}

std::vector<std::pair<std::uint64_t, std::uint32_t>> exclusive_region_entry_patches(const ExclusiveRegion &region,
                                                                                    std::uint64_t region_address,
                                                                                    std::uint64_t stub_address) {
    std::vector<std::pair<std::uint64_t, std::uint32_t>> patches;
    const std::uint64_t first_pad =
        stub_address + 4 * (island_words_without_pads(region) + exit_pad_words(region) * window_exits(region).size());
    const std::uint64_t pad_bytes = 4 * (island_preamble_words(region) + 1);
    for (std::size_t k = 0; k < region.entries.size(); ++k) {
        const std::uint64_t site = region_address + 4 * std::uint64_t{region.entries[k]};
        patches.emplace_back(site, b(site, first_pad + pad_bytes * k));
    }
    return patches;
}

std::uint32_t emit_exclusive_region(const ExclusiveRegion &region, std::uint64_t region_address,
                                    std::uint64_t stub_address, std::span<std::byte> stub) {
    if (stub.size() != exclusive_region_stub_size(region)) throw RewriteError("the stub buffer has the wrong size");
    const auto value = region.scratch, base = region.base;
    const auto window_bytes = 4 * region.words.size();
    StubWriter write(stub, stub_address);

    write(stur(value, sp, scratch_slot_0));
    if (region.writes_x18) write(stur(base, sp, scratch_slot_1));
    if (region.loads_x18) {
        write(mrs_tpidrro_el0(value));
        write(bic_7(value, value));
        write(ldr_unsigned(value, value, guest_x18_offset));
    }
    // The window itself, x18 renamed to the value register and its own branches retargeted.
    const std::uint64_t window_start = write.next_address();
    // The exit pads follow the island's tail: pad k at `pads + 8 * k`, for the k-th leaving branch.
    const auto exits = window_exits(region);
    const std::size_t tail_words = region.writes_x18 ? 6 : 2;     // the tail: [store-back, base restore,] value restore, branch
    const std::uint64_t pads = window_start + window_bytes + 4 * tail_words;
    const std::uint64_t pad_bytes = 4 * exit_pad_words(region);
    std::size_t exit_index = 0;
    for (std::size_t index = 0; index < region.words.size(); ++index) {
        auto word = region.words[index];
        const auto use = a64::register_use(word);
        if ((use.reads | use.writes) & x18_bit) word = *a64::substitute(word, guest_x18, value);
        if (exit_index < exits.size() && exits[exit_index] == index && !branch_displacement(word)) {
            // A register branch: the exit pad restores the value register and runs it (ADR-0020).
            word = b(write.next_address(), pads + pad_bytes * exit_index++);
        } else if (const auto displacement = branch_displacement(word)) {
            const auto target = static_cast<std::int64_t>(region_address + 4 * index) + *displacement;
            const auto offset_in_window = target - static_cast<std::int64_t>(region_address);
            const bool inside = offset_in_window >= 0 && offset_in_window < static_cast<std::int64_t>(window_bytes);
            const bool through_pad = !inside && exit_index < exits.size() && exits[exit_index] == index;
            const std::uint64_t to = inside ? window_start + static_cast<std::uint64_t>(offset_in_window)
                                     : through_pad ? pads + pad_bytes * exit_index++
                                                   : static_cast<std::uint64_t>(target);
            word = with_any_branch_displacement(word, static_cast<std::int64_t>(to - write.next_address()));
        }
        write(word);
    }
    if (region.writes_x18) {
        write(mrs_tpidrro_el0(base));
        write(bic_7(base, base));
        write(str_unsigned(value, base, guest_x18_offset));
    }
    write(ldur(value, sp, scratch_slot_0));
    if (region.writes_x18) write(ldur(base, sp, scratch_slot_1));
    write(b(write.next_address(), region_address + window_bytes));  // the instruction after the window
    // The exit pads: restore the value register, then the branch's own target.
    for (const auto index : exits) {
        if (region.writes_x18) {  // the tail's store-back and base restore, then the branch
            write(mrs_tpidrro_el0(base));
            write(bic_7(base, base));
            write(str_unsigned(value, base, guest_x18_offset));
        }
        write(ldur(value, sp, scratch_slot_0));
        if (region.writes_x18) write(ldur(base, sp, scratch_slot_1));
        if (const auto displacement = branch_displacement(region.words[index])) {
            const auto target = static_cast<std::int64_t>(region_address + 4 * index) + *displacement;
            write(b(write.next_address(), static_cast<std::uint64_t>(target)));
        } else {
            write(region.words[index]);  // a register branch, run as the guest wrote it
        }
    }
    // The entry pads (ADR-0020): what a branch from outside runs in place of the window's word it lands on, the
    // island's preamble and then the body at that word.
    for (const auto entry : region.entries) {
        write(stur(value, sp, scratch_slot_0));
        if (region.writes_x18) write(stur(base, sp, scratch_slot_1));
        if (region.loads_x18) {
            write(mrs_tpidrro_el0(value));
            write(bic_7(value, value));
            write(ldr_unsigned(value, value, guest_x18_offset));
        }
        write(b(write.next_address(), window_start + 4 * std::uint64_t{entry}));
    }
    write.finish();
    return b(region_address, stub_address);
}

std::vector<CSyncPoint> c_sync_points(std::span<const std::byte> function) {
    std::vector<CSyncPoint> points;
    const auto size = function.size();
    for (std::size_t offset = 0; offset + 4 <= size; offset += 4) {
        if (offset == 0) {  // the function's first instruction: the entry island loads the register there
            points.push_back({0, CSyncKind::entry});
            continue;
        }
        const auto word = word_at(function, offset);
        const bool eret = word == 0xd69f'03e0 || word == 0xd69f'0bff || word == 0xd69f'0fff;  // ERET, ERETAA, ERETAB
        if ((word & 0xfc00'0000) == 0x9400'0000 || is_register_call(word)) {  // BL, or BLR and its forms
            points.push_back({offset, CSyncKind::call});
        } else if (is_register_return(word) || eret || is_register_branch(word)) {  // RET/ERET, or an indirect branch
            points.push_back({offset, CSyncKind::return_or_indirect_exit});
        } else if (const auto displacement = branch_displacement(word)) {  // B, B.cond, CBZ/CBNZ, TBZ/TBNZ, CMPBR
            const auto target = static_cast<std::int64_t>(offset) + *displacement;
            if (target < 0 || target >= static_cast<std::int64_t>(size)) {
                points.push_back({offset, CSyncKind::branch_exit});  // the branch leaves the function
            }
        }
    }
    return points;
}

std::vector<CRange> c_rename_ranges(std::span<const std::byte> function, std::uint64_t function_address, unsigned reg,
                                    std::uint64_t stub_address) {
    std::vector<CRange> ranges;
    const auto r = static_cast<std::uint8_t>(reg);
    // The body after the entry site: the entry island returns to function_address + 4 with reg holding the guest x18.
    ranges.push_back({function_address + 4, function_address + function.size(), r});
    std::uint64_t stub = stub_address;
    for (const auto &point : c_sync_points(function)) {
        std::uint32_t word;
        std::memcpy(&word, function.data() + point.offset, sizeof word);
        switch (point.kind) {
            case CSyncKind::entry:
                ranges.push_back({stub + 3 * 4, stub + c_entry_stub_size(word), r});  // after the ldr (words 3-4)
                stub += c_entry_stub_size(word);
                break;
            case CSyncKind::return_or_indirect_exit:
                ranges.push_back({stub, stub + 4 * 4, r});  // up to and including the store (words 0-3)
                stub += c_exit_stub_size(word);
                break;
            case CSyncKind::branch_exit:
                ranges.push_back({stub, stub + 4 * 4, r});  // up to and including the store (words 0-3)
                stub += c_branch_exit_stub_size(word);
                break;
            case CSyncKind::call:
                ranges.push_back({stub, stub + 4 * 4, r});                             // up to the store (words 0-3)
                ranges.push_back({stub + 9 * 4, stub + c_call_stub_size(word), r});    // after the reload (word 9)
                stub += c_call_stub_size(word);
                break;
        }
    }
    return ranges;
}

std::size_t c_rename_stub_bytes(std::span<const std::byte> function) {
    std::size_t total = 0;
    for (const auto &point : c_sync_points(function)) {
        std::uint32_t word;
        std::memcpy(&word, function.data() + point.offset, sizeof word);
        switch (point.kind) {
            case CSyncKind::entry: total += c_entry_stub_size(word); break;
            case CSyncKind::return_or_indirect_exit: total += c_exit_stub_size(word); break;
            case CSyncKind::branch_exit: total += c_branch_exit_stub_size(word); break;
            case CSyncKind::call: total += c_call_stub_size(word); break;
        }
    }
    return total;
}

std::vector<CRange> emit_c_rename(std::span<std::byte> function, std::uint64_t function_address, unsigned reg,
                                  std::uint64_t stub_address, std::span<std::byte> stub) {
    if (stub.size() != c_rename_stub_bytes(function)) throw RewriteError("the stub buffer has the wrong size");
    if (!rename_x18(function, reg)) {
        throw RewriteError("option (c): the function has an x18 use with no register field");
    }
    // The R-ranges before patching, while the sites still carry their real kinds (a patch turns them into branches).
    const auto ranges = c_rename_ranges(function, function_address, reg, stub_address);
    std::size_t stub_offset = 0;
    for (const auto &point : c_sync_points(function)) {
        std::uint32_t word;
        std::memcpy(&word, function.data() + point.offset, sizeof word);
        const auto site_address = function_address + point.offset;
        const auto stub_at = stub_address + stub_offset;
        std::size_t size = 0;
        std::uint32_t patch = 0;
        switch (point.kind) {
            case CSyncKind::entry:
                size = c_entry_stub_size(word);
                patch = emit_c_entry(reg, word, site_address, stub_at, stub.subspan(stub_offset, size));
                break;
            case CSyncKind::return_or_indirect_exit:
                size = c_exit_stub_size(word);
                patch = emit_c_exit(reg, word, site_address, stub_at, stub.subspan(stub_offset, size));
                break;
            case CSyncKind::branch_exit:
                size = c_branch_exit_stub_size(word);
                patch = emit_c_branch_exit(reg, word, site_address, stub_at, stub.subspan(stub_offset, size));
                break;
            case CSyncKind::call:
                size = c_call_stub_size(word);
                patch = emit_c_call(reg, word, site_address, stub_at, stub.subspan(stub_offset, size));
                break;
        }
        std::memcpy(function.data() + point.offset, &patch, sizeof patch);
        stub_offset += size;
    }
    return ranges;
}

std::size_t c_entry_stub_size(std::uint32_t) {
    return 4 * 5;  // mrs, bic, ldr (load guest x18 into reg); the first instruction; the branch back
}

std::uint32_t emit_c_entry(unsigned reg, std::uint32_t first, std::uint64_t begin_address, std::uint64_t stub_address,
                           std::span<std::byte> stub) {
    if (stub.size() != c_entry_stub_size(first)) throw RewriteError("the stub buffer has the wrong size");
    if (pc_relative_words(first) != 0 || (first & 0x3b00'0000) == 0x1800'0000) {
        throw RewriteError("option (c) cannot run a pc-relative first instruction in the entry island");
    }
    StubWriter write(stub, stub_address);
    write(mrs_tpidrro_el0(reg));
    write(bic_7(reg, reg));
    write(ldr_unsigned(reg, reg, guest_x18_offset));  // reg = guest x18 from TSD slot 11
    // The first instruction, already renamed; a direct branch keeps its absolute target from the island.
    std::uint32_t body = first;
    if (const auto displacement = branch_displacement(first)) {
        const auto target = static_cast<std::int64_t>(begin_address) + *displacement;
        body = with_any_branch_displacement(first, target - static_cast<std::int64_t>(write.next_address()));
    }
    write(body);
    write(b(write.next_address(), begin_address + 4));
    write.finish();
    return b(begin_address, stub_address);
}

bool entry_hook_runs_first_instruction(std::uint32_t first) {
    // A plain instruction, or a direct branch (B, B.cond, CBZ/CBNZ, TBZ/TBNZ): the original stub keeps its target. A
    // call (BL), a register branch or a return would leave the stub with another return address or none, and a
    // pc-relative instruction would run at the wrong address.
    const bool direct_branch = branch_displacement(first).has_value() && (first & 0xfc00'0000) != 0x9400'0000;
    if (!direct_branch && !c_entry_runs_first_instruction(first)) return false;
    // The hook stub clobbers x16, and the original stub runs the instruction after it: one that names x16 or x17 would
    // read the stub's value.
    const auto use = a64::register_use(first);
    return ((use.reads | use.writes) & ((1u << 16) | (1u << 17))) == 0;
}

std::size_t entry_hook_stub_size() {
    return 4 * 7;  // the original: three words; the hook: adrp, ldr, br, nop
}

std::uint32_t emit_entry_hook(std::uint32_t first, std::uint64_t entry_address, std::uint64_t stub_address,
                              std::uint64_t slot_address, std::span<std::byte> stub) {
    if (stub.size() != entry_hook_stub_size()) throw RewriteError("the stub buffer has the wrong size");
    if (!entry_hook_runs_first_instruction(first)) {
        throw RewriteError("an entry hook cannot run this first instruction in its original stub");
    }
    if (slot_address % 8 != 0) {
        throw RewriteError(std::format("the hook slot at {:#x} is not 8-byte aligned", slot_address));
    }
    StubWriter write(stub, stub_address);
    if (const auto displacement = branch_displacement(first)) {
        const auto target = static_cast<std::uint64_t>(static_cast<std::int64_t>(entry_address) + *displacement);
        if ((first & 0xfc00'0000) == 0x1400'0000) {  // B: the stub goes where the function would
            write(b(write.next_address(), target));
            write(nop);
            write(nop);
        } else {  // conditional: taken, a wide branch to the target; not taken, on to the function's second word
            write(with_any_branch_displacement(first, 2 * 4));
            write(b(write.next_address(), entry_address + 4));
            write(b(write.next_address(), target));
        }
    } else {
        write(first);
        write(b(write.next_address(), entry_address + 4));
        write(nop);
    }
    write(adrp(x16, write.next_address(), slot_address));
    write(ldr_unsigned(x16, x16, slot_address & 0xfff));
    write(0xd61f'0000 | reg(x16, 5));  // br x16
    write(nop);
    write.finish();
    return b(entry_address, stub_address + 12);
}

std::size_t c_exit_stub_size(std::uint32_t) {
    return 4 * 6;  // push x16, mrs, bic, str reg -> slot 11, pop x16, the exit
}

std::uint32_t emit_c_exit(unsigned reg, std::uint32_t exit, std::uint64_t site_address, std::uint64_t stub_address,
                          std::span<std::byte> stub) {
    if (stub.size() != c_exit_stub_size(exit)) throw RewriteError("the stub buffer has the wrong size");
    if (branch_displacement(exit)) {
        throw RewriteError("option (c) exit island takes a return or an indirect branch, not a direct one");
    }
    StubWriter write(stub, stub_address);
    write(str_pre_index(x16, sp, -16));               // preserve x16 (the TSD base scratch), signal-safe push
    write(mrs_tpidrro_el0(x16));
    write(bic_7(x16, x16));
    write(str_unsigned(reg, x16, guest_x18_offset));  // slot 11 <- reg (the guest x18) before leaving
    write(ldr_post_index(x16, sp, 16));               // restore x16, so the exit runs with it unchanged
    write(exit);                                      // the original return or indirect branch, unchanged
    write.finish();
    return b(site_address, stub_address);
}

std::size_t c_branch_exit_stub_size(std::uint32_t branch) {
    // push x16, mrs, bic, str reg -> slot 11, pop x16, then: a conditional also carries a fall-through branch back
    // into the function and a wide branch to the target (2 words); an unconditional tail just the one wide branch.
    return is_two_way_branch(branch) ? 4 * 8 : 4 * 6;
}

std::uint32_t emit_c_branch_exit(unsigned reg, std::uint32_t branch, std::uint64_t site_address,
                                 std::uint64_t stub_address, std::span<std::byte> stub) {
    if (stub.size() != c_branch_exit_stub_size(branch)) throw RewriteError("the stub buffer has the wrong size");
    if ((branch & 0xfc00'0000) == 0x9400'0000) throw RewriteError("option (c): a BL is a call, not a branch exit");
    const auto displacement = branch_displacement(branch);
    if (!displacement) throw RewriteError("option (c) branch exit island needs a direct branch");
    const auto target = static_cast<std::uint64_t>(static_cast<std::int64_t>(site_address) + *displacement);
    StubWriter write(stub, stub_address);
    write(str_pre_index(x16, sp, -16));               // preserve x16 (the TSD base scratch), signal-safe push
    write(mrs_tpidrro_el0(x16));
    write(bic_7(x16, x16));
    write(str_unsigned(reg, x16, guest_x18_offset));  // slot 11 <- reg (the guest x18); harmless when not taken
    write(ldr_post_index(x16, sp, 16));
    if (is_two_way_branch(branch)) {
        write(with_any_branch_displacement(branch, 2 * 4));  // taken: skip the fall-through, to the wide branch below
        write(b(write.next_address(), site_address + 4));    // not taken: back into the function after the site
        write(b(write.next_address(), target));              // taken: the branch's original target
    } else {
        write(b(write.next_address(), target));              // an unconditional tail: straight to the target
    }
    write.finish();
    return b(site_address, stub_address);
}

std::size_t c_call_stub_size(std::uint32_t) {
    // push x16, mrs, bic, str reg -> slot 11, pop x16; the call; reload reg <- slot 11 (mrs, bic, ldr); the branch back
    return 4 * 10;
}

std::uint32_t emit_c_call(unsigned reg, std::uint32_t call, std::uint64_t site_address, std::uint64_t stub_address,
                          std::span<std::byte> stub) {
    if (stub.size() != c_call_stub_size(call)) throw RewriteError("the stub buffer has the wrong size");
    const bool is_bl = (call & 0xfc00'0000) == 0x9400'0000;
    const bool is_blr = (call & 0xffff'fc1f) == 0xd63f'0000;
    if (!is_bl && !is_blr) throw RewriteError("option (c) call island needs a BL or a BLR");
    StubWriter write(stub, stub_address);
    write(str_pre_index(x16, sp, -16));               // preserve x16 (the TSD base scratch), signal-safe push
    write(mrs_tpidrro_el0(x16));
    write(bic_7(x16, x16));
    write(str_unsigned(reg, x16, guest_x18_offset));  // slot 11 <- reg before the call, so a callee reads it current
    write(ldr_post_index(x16, sp, 16));
    if (is_bl) {
        const std::int64_t target = static_cast<std::int64_t>(site_address) + *branch_displacement(call);
        write(with_any_branch_displacement(call, target - static_cast<std::int64_t>(write.next_address())));  // the BL
    } else {
        write(call);  // BLR: reads a register, carried through unchanged
    }
    write(mrs_tpidrro_el0(reg));                       // reload reg <- slot 11 after the call (reg itself as the base)
    write(bic_7(reg, reg));
    write(ldr_unsigned(reg, reg, guest_x18_offset));
    write(b(write.next_address(), site_address + 4));  // back to the instruction after the call
    write.finish();
    return b(site_address, stub_address);
}

std::size_t jump_table_stub_size(const JumpTable &table) {
    return 4 * (jump_island_words + landing_pad_words * landing_pads(table));
}

std::uint32_t emit_jump_table(const JumpTable &table, std::uint64_t branch_address, std::uint64_t stub_address,
                              std::span<std::byte> stub) {
    if (stub.size() != jump_table_stub_size(table)) throw RewriteError("the stub buffer has the wrong size");
    const auto scratch = scratch_registers(br_x18);  // the br names no other register: x0 and x1
    const auto value = scratch.value, base = scratch.base;
    // Each target keeps its distance to the br in the container.
    const auto in_container = [&](std::uint64_t target) { return branch_address + (target - table.address); };
    const auto low = in_container(table.targets.front());
    const auto trap = stub_address + 4 * jump_trap_word;
    const auto pads = stub_address + 4 * jump_island_words;
    StubWriter write(stub, stub_address);

    write(stur(value, sp, scratch_slot_0));
    write(stur(base, sp, scratch_slot_1));
    write(mrs_tpidrro_el0(value));
    write(bic_7(value, value));
    write(ldr_unsigned(value, value, guest_x18_offset));  // T, the target the guest computed
    write(adrp(base, write.next_address(), low));
    write(add_immediate(base, base, low & 0xfff));
    write(sub_register(value, value, base));  // T - lo
    write(and_outside_span(base, value, jump_table_span_bits(table)));
    write(cbnz(base, write.next_address(), trap));
    write(adr(base, write.next_address(), pads));
    write(add_shifted(value, base, value, 2));  // the landing pad of T: 16 bytes for each word
    write(br(value));
    if (write.next_address() != trap) throw RewriteError("the jump table island is not the expected length");
    // No landing pad for T: the guest's registers back, then stop.
    write(ldur(value, sp, scratch_slot_0));
    write(ldur(base, sp, scratch_slot_1));
    write(jump_table_trap);

    // One landing pad per word from lo: both scratch registers back, then on to the target; a word
    // that is no target of the table traps like the check above.
    if (write.next_address() != pads) throw RewriteError("the jump table landing pads are misplaced");
    auto target = table.targets.begin();
    for (std::size_t pad = 0; pad < landing_pads(table); ++pad) {
        const auto at = low + 4 * pad;
        write(ldur(value, sp, scratch_slot_0));
        write(ldur(base, sp, scratch_slot_1));
        if (target != table.targets.end() && in_container(*target) == at) {
            write(b(write.next_address(), at));
            ++target;
        } else {
            write(jump_table_trap);
        }
        write(jump_table_trap);
    }
    if (target != table.targets.end()) throw RewriteError("a jump table target has no landing pad");
    write.finish();
    return b(branch_address, stub_address);
}

IslandLayout island_layout(const Site &site) {
    if (site.kind == SiteKind::x18_nosave) {
        // As emit() writes it: mrs, bic, ldr load the guest x18 into the dead value register, then the
        // use (1 to 3 words), then -- for a write use -- mrs, bic, str return the new x18 to slot 11
        // through the second dead register, then the branch back. No red-zone save, so reconstruction
        // restores no register. commit is the use's last word; a read use stores nothing (store 0, base
        // NO_REGISTER), a write use's store word is the str, and between the commit and the store x18
        // lives in the value register.
        const auto body = std::max<std::size_t>(pc_relative_words(site.instruction), 1);
        const bool writes = site.base != APK_ISLAND_NO_REGISTER;
        IslandLayout layout{.kind = APK_ISLAND_SINGLE_NOSAVE,
                            .words = static_cast<std::uint32_t>(3 + body + (writes ? 3u : 0u) + 1),
                            .value = site.reg};
        layout.commit = static_cast<std::uint8_t>(2 + body);  // mrs(0) bic(1) ldr(2) use(3..2+body)
        if (writes) {
            layout.base = site.base;
            layout.store = static_cast<std::uint8_t>(5 + body);  // mrs, bic, str at 3+body, 4+body, 5+body
        }
        layout.resume = 1;                                    // after the commit, on to site + 4
        return layout;
    }
    if (site.kind != SiteKind::x18) throw RewriteError("only an x18 site has an island layout");
    if (is_casp(site.instruction)) {
        // As emit() writes it: save E, E + 1; load E (3 words); copy x19; the CASP is the commit (word 6); for a destination
        // pair mov x19, mrs, bic and the store (word 10). Before the CASP a thread goes back to the site; after it, on to
        // site + 4, with x19 taken from E + 1 until the write-back's first word has run (settle for APK_ISLAND_PAIR).
        const unsigned even = casp_scratch(site.instruction).value_or(0);
        IslandLayout layout{.kind = APK_ISLAND_PAIR,
                            .words = static_cast<std::uint32_t>(casp_island_words(site.instruction)),
                            .value = static_cast<std::uint8_t>(even),
                            .base = static_cast<std::uint8_t>(even + 1)};
        layout.commit = 6;
        layout.store = casp_writes_x18(site.instruction) ? 10 : 0;
        layout.resume = 1;
        return layout;
    }
    if (is_sp_from_x18(site.instruction)) {
        const auto registers = scratch_registers(site.instruction);
        IslandLayout layout{.kind = APK_ISLAND_SINGLE,
                            .words = static_cast<std::uint32_t>(sp_from_x18_island_words),
                            .value = static_cast<std::uint8_t>(registers.value),
                            .base = static_cast<std::uint8_t>(registers.base)};
        layout.commit = static_cast<std::uint8_t>(sp_from_x18_commit);
        layout.resume = 1;
        return layout;
    }
    const auto scratch = scratch_registers(site.instruction);
    IslandLayout layout{.kind = APK_ISLAND_SINGLE,
                        .words = static_cast<std::uint32_t>(x18_island_words(site.instruction)),
                        .value = static_cast<std::uint8_t>(scratch.value)};
    if (is_two_way_branch(site.instruction)) {
        layout.kind = APK_ISLAND_BRANCH;  // changes nothing but pc: always back to the site
        return layout;
    }
    if (is_indirect_branch_on_x18(site.instruction)) {
        // As emit() writes it: x16 holds the guest x18, and BLR also saves and recomputes x30. The
        // island branches to the guest x18 and never stores it, so (like APK_ISLAND_BRANCH) a signal
        // always returns to the site; the red zone gives x16 back from word 1 and x30 from word 2.
        layout.kind = APK_ISLAND_INDIRECT;
        layout.words = static_cast<std::uint32_t>(indirect_island_words(site.instruction));
        layout.value = x16;
        if (site.instruction == 0xd63f'0240u) layout.base = x30;  // blr x18 saves x30 for the return
        return layout;  // commit = NO_COMMIT, store = 0, resume = 0 by default
    }
    // As emit() writes it: save the value (and the base), load x18, the instruction in one to three
    // words, then store x18 with mrs, bic and str.
    const auto use = a64::register_use(site.instruction);
    const bool reads = (use.reads & x18_bit) != 0, writes = (use.writes & x18_bit) != 0;
    const std::size_t first = 1 + (writes ? 1u : 0u) + (reads ? 3u : 0u);
    const auto body = std::max<std::size_t>(pc_relative_words(site.instruction), 1);
    layout.commit = static_cast<std::uint8_t>(first + body - 1);
    if (writes) {
        layout.base = static_cast<std::uint8_t>(scratch.base);
        layout.store = static_cast<std::uint8_t>(layout.commit + 3);
    }
    layout.resume = 1;
    return layout;
}

IslandLayout exclusive_region_layout(const ExclusiveRegion &region) {
    IslandLayout layout{.kind = APK_ISLAND_EXCLUSIVE,
                        .words = static_cast<std::uint32_t>(exclusive_region_stub_size(region) / 4),
                        .value = region.scratch};
    // As emit_exclusive_region() writes it: save the value (and the base), load x18, the window,
    // then store x18 with mrs, bic and str. A relocated window is resumable (ADR-0020h), so commit
    // holds the preamble length, not a commit point: leave() resumes the thread at the exact guest
    // instruction, site + 4 * (word - preamble) for a body word.
    const std::size_t first = 1 + (region.writes_x18 ? 1u : 0u) + (region.loads_x18 ? 3u : 0u);
    layout.commit = static_cast<std::uint8_t>(first);
    if (region.writes_x18) {
        layout.base = region.base;
        layout.store = static_cast<std::uint8_t>(first + region.words.size() + 2);
    }
    layout.resume = static_cast<std::uint8_t>(region.words.size());
    return layout;
}

IslandLayout jump_table_layout(const JumpTable &table) {
    // As emit_jump_table() writes it: both scratch registers saved and nothing stored. The jump
    // changes nothing but pc, so the thread always goes back to the br.
    const auto scratch = scratch_registers(br_x18);
    return {.kind = APK_ISLAND_JUMP_TABLE,
            .words = static_cast<std::uint32_t>(jump_table_stub_size(table) / 4),
            .value = static_cast<std::uint8_t>(scratch.value),
            .base = static_cast<std::uint8_t>(scratch.base)};
}

}  // namespace apk::rewrite
