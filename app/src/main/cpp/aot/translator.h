// AOT translator skeleton: x86-64 (SSE2 subset) -> ARM64, ahead of
// time only. There is no runtime code generation anywhere in this
// project: a guest instruction the translator does not cover yet is
// recorded as a coverage miss and emitted as a BRK trap, so a bundle
// can never silently run wrong code. Misses are fixed by extending
// the translator and re-running the AOT pass on the build host.
//
// Guest register pinning (skeleton): the Win64 integer registers live
// in callee-saved ARM64 registers so HLE calls (AAPCS64) preserve
// them; R10/R11 are caller-saved scratch in both ABIs.
//   RAX x19  RCX x20  RDX x21  RBX x22  RSP x23  RBP x24
//   RSI x25  RDI x26  R8  x27  R9  x28  R10 x9   R11 x10
//   R12 x12  R13 x13  R14 x14  R15 x15 (caller-saved host regs:
//   the HLE thunk must preserve x12-x15 and q0-q15 around host
//   calls; guest-to-guest calls preserve them by construction)
//   XMM0-XMM15 -> v0-v15. Scratch: x16/x17, v30/v31.
// Guest RFLAGS arithmetic flags map to ARM64 NZCV for the covered
// add/sub/cmp forms; CF polarity differs (x86 borrow vs ARM carry)
// and is handled when conditional branches are covered.
#pragma once
#include <cstdint>
#include <utility>
#include <vector>

#include "x86_decoder.h"

namespace rottr::aot {

// ARM64 encoders (single instructions, verified in host tests).
uint32_t arm64_nop();
uint32_t arm64_ret();                       // ret x30
uint32_t arm64_brk();                       // coverage-miss trap
uint32_t arm64_mov_reg(uint8_t rd, uint8_t rn);          // orr rd, xzr, rn
uint32_t arm64_movz(uint8_t rd, uint16_t imm, int shift);  // shift 0/16/32/48
uint32_t arm64_movk(uint8_t rd, uint16_t imm, int shift);
uint32_t arm64_add_imm(uint8_t rd, uint8_t rn, uint16_t imm12, bool sub);
uint32_t arm64_add_reg(uint8_t rd, uint8_t rn, uint8_t rm, bool sub);
// bl/b with signed byte offset; returns 0 when out of rel26 range.
uint32_t arm64_branch(int32_t byte_offset, bool link);
// str/ldr Xt, [Xn, #imm9]! (pre) and [Xn], #imm9 (post).
uint32_t arm64_str_pre(uint8_t rt, uint8_t rn, int imm9);
uint32_t arm64_ldr_imm(uint8_t rt, uint8_t rn, uint16_t byte_offset);
uint32_t arm64_str_imm(uint8_t rt, uint8_t rn, uint16_t byte_offset);
uint32_t arm64_logic_reg(uint8_t rd, uint8_t rn, uint8_t rm, int op);
uint32_t arm64_shift_imm(uint8_t rd, uint8_t rn, int shift, int op);
uint32_t arm64_ldr_post(uint8_t rt, uint8_t rn, int imm9);

// Host ARM64 register for a guest register index (0=RAX..15=R15),
// or -1 when not pinned in the skeleton.
int guest_reg_host(int guest_reg);
// Host NEON register for guest XMM index 0-15 (identity v0-v15), -1 else.
int guest_xmm_host(int guest_xmm);

struct Relocation {
    size_t word_index = 0;   // in TranslatedFunction::words
    uint32_t target_rva = 0; // guest RVA the branch must reach
    bool link = false;       // bl vs b
    int cond = -1;           // ARM64 condition for b.cond, -1 = plain b/bl
};

struct CoverageMiss {
    uint32_t guest_rva = 0;
    uint8_t opcode = 0;
    uint8_t opcode2 = 0;
};

struct TranslatedFunction {
    uint32_t guest_rva = 0;
    std::vector<uint32_t> words;          // ARM64 machine code
    std::vector<Relocation> relocations;  // direct branches to patch
    std::vector<CoverageMiss> misses;     // BRK traps emitted
    size_t guest_instructions = 0;
    // Guest instruction RVA -> word index in `words`, in order. The
    // bundle builder uses this to resolve direct branches to targets
    // inside an already-translated function without re-translating
    // the tail of the function as a separate entry.
    std::vector<std::pair<uint32_t, size_t>> insn_map;
};

// Translate one guest function (bytes at guest_rva, `size` bytes).
// Covered: general ModRM/SIB/RIP addressing; 8/16/32/64-bit mov,
// ALU (add/or/and/sub/xor/cmp/test), inc/dec/neg/not, imul/mul,
// shifts, lea, push/pop, cmov/setcc, movzx/movsx/movsxd, direct
// call/jmp/jcc (relocation; parity = miss, ARM64 has no PF), and
// the SSE2 core: packed/scalar FP arithmetic, moves, logic,
// integer packed ops, shuffles/unpacks, converts, compares.
// Everything else is a recorded miss + BRK. Known divergences to
// fix before claiming correctness: packed min/max NaN handling,
// shufps/pshufb index masking, flag details (PF/AF, shift flags),
// indirect call/jmp dispatch (miss until the AOT dispatch table
// lands — never branch to a guest VA as if it were host code).
TranslatedFunction translate_function(const uint8_t* bytes, size_t size,
                                      uint32_t guest_rva,
                                      uint64_t image_base);

}  // namespace rottr::aot
