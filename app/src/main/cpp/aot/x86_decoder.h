// From-scratch x86-64 length/branch decoder for the AOT harvest.
//
// This is deliberately not a disassembler and not an interpreter: it
// decodes instruction boundaries, direct-branch targets, RIP-relative
// targets and immediates so the ahead-of-time harvest can find every
// entry point before translation. Census: ROTTR.exe is SSE2/XMM only
// (zero AVX), so VEX/EVEX encodings are flagged as unsupported rather
// than decoded — if one ever appears in a real code path it is a
// coverage miss to report, never something to JIT around.
#pragma once
#include <cstddef>
#include <cstdint>

namespace rottr::aot {

enum class InsnKind {
    kOther,
    kCallDirect,    // E8 rel32
    kJmpDirect,     // E9 rel32 / EB rel8
    kJmpCond,       // 70-7F rel8 / 0F 80-8F rel32 / E0-E3 loop
    kCallIndirect,  // FF /2
    kJmpIndirect,   // FF /4
    kRet,           // C3 / C2
    kNop,
    kInt3,          // CC padding
    kLea,           // 8D (RIP-relative form yields a data/code pointer)
    kMovImm,        // B8-BF / C7 (immediate may be a code pointer)
    kUnsupported,   // VEX/EVEX or invalid-in-64-bit encoding
};

struct Decoded {
    bool ok = false;           // length is trustworthy
    uint8_t length = 0;
    uint32_t rva = 0;
    InsnKind kind = InsnKind::kOther;
    uint8_t opcode = 0;        // primary opcode (after prefixes/REX)
    uint8_t opcode2 = 0;       // 0F-map opcode, 0 if none
    bool two_byte = false;     // 0F escape
    bool rex_w = false;
    uint8_t rex = 0;
    bool operand16 = false;    // 66 prefix
    bool prefix_f2 = false;    // REPNE / scalar-double SSE prefix
    bool prefix_f3 = false;    // REP / scalar-single SSE prefix
    bool prefix_f0 = false;    // LOCK
    uint8_t opcode3 = 0;       // 0F 38/3A third opcode byte
    bool vex = false;          // VEX/EVEX seen (unsupported: no AVX)
    bool has_modrm = false;
    uint8_t mod = 0, reg = 0, rm = 0;      // raw ModRM fields
    uint8_t reg_full = 0, rm_full = 0;     // REX.R / REX.B applied
    bool has_branch_target = false;
    uint32_t branch_target = 0;            // RVA
    bool has_disp = false;
    int32_t disp = 0;                      // ModRM displacement
    uint8_t sib_index = 0, sib_scale = 0;  // valid when rm==4, mod!=3
    uint8_t sib_base = 0;      // REX.B applied; valid when has_sib
    bool sib_has_base = false; // false: disp32 absolute, no base
    bool sib_has_index = false;  // index field 4 without REX.X = none
    bool has_sib = false;
    bool has_rip_target = false;
    uint32_t rip_target = 0;               // RVA (mod=0, rm=5)
    bool has_imm = false;
    int64_t imm = 0;                       // sign-extended immediate
    uint64_t imm64 = 0;                    // raw immediate bits
    uint8_t imm_size = 0;
};

// Decode one instruction at bytes[0..size) located at guest RVA `rva`.
// Returns false (ok=false, length=1) for truncated/unsupported input so
// callers can count the miss and stop the sweep of that function.
bool decode_one(const uint8_t* bytes, size_t size, uint32_t rva,
                Decoded& out);

}  // namespace rottr::aot
