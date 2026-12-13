#include "x86_decoder.h"

namespace rottr::aot {
namespace {

bool is_legacy_prefix(uint8_t b) {
    switch (b) {
        case 0xF0: case 0xF2: case 0xF3:
        case 0x2E: case 0x36: case 0x3E: case 0x26: case 0x64: case 0x65:
        case 0x66: case 0x67:
            return true;
        default:
            return false;
    }
}

// Immediate size for a primary-map opcode. `reg` is the ModRM reg field
// (for group opcodes). Returns -1 for encodings invalid in 64-bit mode.
// Sets *modrm when the opcode carries a ModRM byte.
int primary_imm_size(uint8_t op, uint8_t reg, bool operand16, bool rex_w,
                     bool* modrm) {
    *modrm = false;
    const int immz = operand16 ? 2 : 4;
    if (op < 0x40) {
        // ALU block: /r forms and accumulator-immediate forms.
        if ((op & 7) <= 3) { *modrm = true; return 0; }
        if ((op & 7) == 4) return 1;
        if ((op & 7) == 5) return immz;
        return -1;  // push/pop segment, DAA/DAS/AAA/AAS: invalid in 64-bit
    }
    if (op < 0x50) return -1;             // REX handled before opcode
    if (op < 0x60) return 0;              // push/pop reg
    switch (op) {
        case 0x63: *modrm = true; return 0;          // movsxd
        case 0x68: return immz;                      // push immz
        case 0x69: *modrm = true; return immz;       // imul immz
        case 0x6A: return 1;                         // push imm8
        case 0x6B: *modrm = true; return 1;          // imul imm8
        case 0x80: case 0x83: *modrm = true; return 1;
        case 0x81: *modrm = true; return immz;
        case 0xC0: case 0xC1: *modrm = true; return 1;
        case 0xC2: return 2;                         // ret imm16
        case 0xC6: *modrm = true; return 1;
        case 0xC7: *modrm = true; return immz;
        case 0xC8: return 3;                         // enter imm16,imm8
        case 0xCA: return 2;                         // retf imm16
        case 0xCD: return 1;                         // int imm8
        case 0xD4: case 0xD5: case 0xD6: return -1;  // invalid in 64-bit
        case 0xE4: case 0xE5: case 0xE6: case 0xE7: return 1;
        case 0xF6: *modrm = true; return (reg <= 1) ? 1 : 0;   // test
        case 0xF7: *modrm = true; return (reg <= 1) ? immz : 0;
        default: break;
    }
    if (op >= 0x70 && op <= 0x7F) return 1;          // jcc rel8
    if (op >= 0x84 && op <= 0x8F) { *modrm = true; return 0; }
    if (op >= 0x90 && op <= 0x9F) return op == 0x9A ? -1 : 0;
    if (op >= 0xA0 && op <= 0xA3) return 8;          // moffs (67: still 8 enc.)
    if (op == 0xA8) return 1;
    if (op == 0xA9) return immz;
    if (op >= 0xA4 && op <= 0xAF) return 0;
    if (op >= 0xB0 && op <= 0xB7) return 1;          // mov r8, imm8
    if (op >= 0xB8 && op <= 0xBF)                    // mov reg, imm
        return rex_w ? 8 : immz;
    if (op >= 0xD0 && op <= 0xD3) { *modrm = true; return 0; }
    if (op >= 0xD8 && op <= 0xDF) { *modrm = true; return 0; }  // x87
    if (op >= 0xE0 && op <= 0xE3) return 1;          // loop/jcxz rel8
    if (op == 0xE8 || op == 0xE9) return 4;          // call/jmp rel32
    if (op == 0xEA) return -1;                       // far jmp: invalid
    if (op == 0xEB) return 1;                        // jmp rel8
    if (op == 0xCE) return -1;                       // into: invalid
    if (op == 0xFE || op == 0xFF) { *modrm = true; return 0; }
    if (op == 0x60 || op == 0x61 || op == 0x62 || op == 0x82) return -1;
    return 0;  // remaining single-byte opcodes (string ops, flags, ...)
}

// Immediate size for a 0F-map opcode; -1 invalid.
int two_byte_imm_size(uint8_t op, bool* modrm) {
    *modrm = false;
    if (op >= 0x80 && op <= 0x8F) return 4;          // jcc rel32
    switch (op) {
        case 0x05: case 0x07: case 0x06: case 0x08: case 0x09:
        case 0x0B: case 0x30: case 0x31: case 0x32: case 0x33:
        case 0x37: case 0xA2: case 0xAA:
            return 0;                                // no ModRM
        case 0xA0: case 0xA1: case 0xA8: case 0xA9:
            return 0;                                // push/pop fs/gs
        case 0xA4: case 0xAC: case 0xBA:
            *modrm = true; return 1;
        case 0x70: case 0x71: case 0x72: case 0x73:
        case 0xC2: case 0xC4: case 0xC5: case 0xC6:
            *modrm = true; return 1;                 // SSE imm8 forms
        default:
            break;
    }
    if (op >= 0xC8 && op <= 0xCF) return 0;          // bswap
    *modrm = true;                                   // everything else /r
    return 0;
}

int32_t read_i32(const uint8_t* p) {
    return int32_t(uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
                   (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24));
}

}  // namespace

bool decode_one(const uint8_t* b, size_t size, uint32_t rva, Decoded& out) {
    out = Decoded{};
    out.rva = rva;
    out.length = 1;
    if (!b || size == 0) return false;
    size_t i = 0;
    bool addr67 = false;
    while (i < size && is_legacy_prefix(b[i])) {
        if (b[i] == 0x66) out.operand16 = true;
        if (b[i] == 0xF2) out.prefix_f2 = true;
        if (b[i] == 0xF3) out.prefix_f3 = true;
        if (b[i] == 0xF0) out.prefix_f0 = true;
        if (b[i] == 0x67) addr67 = true;
        ++i;
    }
    (void)addr67;
    if (i < size && b[i] >= 0x40 && b[i] <= 0x4F) {
        out.rex = b[i++];
        out.rex_w = (out.rex & 0x8) != 0;
    }
    if (i >= size) return false;
    uint8_t op = b[i++];
    out.opcode = op;

    // VEX/EVEX: census says no AVX in this game. Flag, do not decode.
    if (op == 0xC4 || op == 0xC5 || op == 0x62) {
        out.vex = true;
        out.kind = InsnKind::kUnsupported;
        return false;
    }

    int imm_size = 0;
    bool modrm = false;
    if (op == 0x0F) {
        if (i >= size) return false;
        uint8_t op2 = b[i++];
        out.two_byte = true;
        out.opcode2 = op2;
        if (op2 == 0x38) {           // three-byte SSE: ModRM, no imm
            modrm = true;
            imm_size = 0;
            if (i >= size) return false;
            out.opcode3 = b[i++];    // third opcode byte
        } else if (op2 == 0x3A) {    // three-byte SSE: ModRM + imm8
            modrm = true;
            imm_size = 1;
            if (i >= size) return false;
            out.opcode3 = b[i++];
        } else {
            imm_size = two_byte_imm_size(op2, &modrm);
            if (imm_size < 0) {
                out.kind = InsnKind::kUnsupported;
                return false;
            }
            if (op2 >= 0x80 && op2 <= 0x8F) out.kind = InsnKind::kJmpCond;
        }
    } else {
        // Group opcodes need the ModRM reg field before imm sizing
        // (F6/F7 test forms). Peek it when present.
        uint8_t peek_reg = (i < size) ? uint8_t((b[i] >> 3) & 7) : 0;
        imm_size = primary_imm_size(op, peek_reg, out.operand16,
                                    out.rex_w, &modrm);
        if (imm_size < 0) {
            out.kind = InsnKind::kUnsupported;
            return false;
        }
        switch (op) {
            case 0xE8: out.kind = InsnKind::kCallDirect; break;
            case 0xE9: case 0xEB: out.kind = InsnKind::kJmpDirect; break;
            case 0xC3: case 0xC2: out.kind = InsnKind::kRet; break;
            case 0x90: out.kind = InsnKind::kNop; break;
            case 0xCC: out.kind = InsnKind::kInt3; break;
            case 0x8D: out.kind = InsnKind::kLea; break;
            default:
                if (op >= 0x70 && op <= 0x7F) out.kind = InsnKind::kJmpCond;
                else if (op >= 0xE0 && op <= 0xE3) out.kind = InsnKind::kJmpCond;
                else if ((op >= 0xB8 && op <= 0xBF) || op == 0xC7)
                    out.kind = InsnKind::kMovImm;
                break;
        }
    }

    int32_t rip_disp = 0;
    bool rip_relative = false;
    if (modrm) {
        if (i >= size) return false;
        uint8_t m = b[i++];
        out.has_modrm = true;
        out.mod = m >> 6;
        out.reg = (m >> 3) & 7;
        out.rm = m & 7;
        out.reg_full = out.reg | ((out.rex & 0x4) ? 8 : 0);
        out.rm_full = out.rm | ((out.rex & 0x1) ? 8 : 0);
        if (out.mod != 3 && out.rm == 4) {           // SIB
            if (i >= size) return false;
            uint8_t sib = b[i++];
            uint8_t base = sib & 7;
            out.has_sib = true;
            out.sib_scale = sib >> 6;
            out.sib_index = ((sib >> 3) & 7) | ((out.rex & 0x2) ? 8 : 0);
            out.sib_has_index = !(((sib >> 3) & 7) == 4 &&
                                  !(out.rex & 0x2));
            out.sib_base = base | ((out.rex & 0x1) ? 8 : 0);
            out.sib_has_base = !(out.mod == 0 && base == 5);
            out.rm_full = out.sib_base;
            if (out.mod == 0 && base == 5) {
                if (i + 4 > size) return false;
                out.disp = read_i32(b + i);
                out.has_disp = true;
                i += 4;                              // disp32, no base
            } else if (out.mod == 1) {
                if (i >= size) return false;
                out.disp = int8_t(b[i]);
                out.has_disp = true;
                i += 1;
            } else if (out.mod == 2) {
                if (i + 4 > size) return false;
                out.disp = read_i32(b + i);
                out.has_disp = true;
                i += 4;
            }
        } else if (out.mod == 0 && out.rm == 5) {    // RIP + disp32
            if (i + 4 > size) return false;
            rip_disp = read_i32(b + i);
            rip_relative = true;
            out.disp = rip_disp;
            out.has_disp = true;
            i += 4;
        } else if (out.mod == 1) {
            if (i >= size) return false;
            out.disp = int8_t(b[i]);
            out.has_disp = true;
            i += 1;
        } else if (out.mod == 2) {
            if (i + 4 > size) return false;
            out.disp = read_i32(b + i);
            out.has_disp = true;
            i += 4;
        }
        if (!out.two_byte && op == 0xFF) {
            if (out.reg == 2) out.kind = InsnKind::kCallIndirect;
            else if (out.reg == 4) out.kind = InsnKind::kJmpIndirect;
        }
    }

    if (i + size_t(imm_size) > size) return false;
    if (imm_size > 0) {
        uint64_t v = 0;
        for (int k = imm_size - 1; k >= 0; --k) v = (v << 8) | b[i + k];
        out.has_imm = true;
        out.imm64 = v;
        out.imm_size = uint8_t(imm_size);
        // Sign-extend from the immediate width.
        int shift = 64 - imm_size * 8;
        out.imm = int64_t(v << shift) >> shift;
    }
    i += size_t(imm_size);
    if (i > 15) return false;  // architectural instruction length limit
    out.length = uint8_t(i);
    out.ok = true;

    const int64_t next = int64_t(rva) + i;
    if (out.kind == InsnKind::kCallDirect ||
        out.kind == InsnKind::kJmpDirect ||
        out.kind == InsnKind::kJmpCond) {
        out.has_branch_target = true;
        out.branch_target = uint32_t(next + out.imm);
    }
    if (rip_relative) {
        out.has_rip_target = true;
        out.rip_target = uint32_t(next + rip_disp);
    }
    return true;
}

}  // namespace rottr::aot
