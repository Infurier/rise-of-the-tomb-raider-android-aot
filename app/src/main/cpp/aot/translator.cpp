#include "translator.h"

namespace rottr::aot {

uint32_t arm64_nop() { return 0xD503201Fu; }
uint32_t arm64_ret() { return 0xD65F03C0u; }
uint32_t arm64_brk() { return 0xD4200000u; }

uint32_t arm64_mov_reg(uint8_t rd, uint8_t rn) {
    return 0xAA0003E0u | (uint32_t(rn) << 16) | rd;
}
uint32_t arm64_movz(uint8_t rd, uint16_t imm, int shift) {
    return 0xD2800000u | (uint32_t(shift / 16) << 21) |
           (uint32_t(imm) << 5) | rd;
}
uint32_t arm64_movk(uint8_t rd, uint16_t imm, int shift) {
    return 0xF2800000u | (uint32_t(shift / 16) << 21) |
           (uint32_t(imm) << 5) | rd;
}
uint32_t arm64_add_imm(uint8_t rd, uint8_t rn, uint16_t imm12, bool sub) {
    return (sub ? 0xD1000000u : 0x91000000u) |
           (uint32_t(imm12 & 0xFFF) << 10) | (uint32_t(rn) << 5) | rd;
}
uint32_t arm64_add_reg(uint8_t rd, uint8_t rn, uint8_t rm, bool sub) {
    return (sub ? 0xCB000000u : 0x8B000000u) | (uint32_t(rm) << 16) |
           (uint32_t(rn) << 5) | rd;
}
uint32_t arm64_branch(int32_t byte_offset, bool link) {
    if (byte_offset & 3) return 0;
    int32_t words = byte_offset / 4;
    if (words < -(1 << 25) || words >= (1 << 25)) return 0;
    return (link ? 0x94000000u : 0x14000000u) |
           (uint32_t(words) & 0x03FFFFFFu);
}
uint32_t arm64_str_pre(uint8_t rt, uint8_t rn, int imm9) {
    return 0xF8000C00u | ((uint32_t(imm9) & 0x1FF) << 12) |
           (uint32_t(rn) << 5) | rt;
}
uint32_t arm64_ldr_post(uint8_t rt, uint8_t rn, int imm9) {
    return 0xF8400400u | ((uint32_t(imm9) & 0x1FF) << 12) |
           (uint32_t(rn) << 5) | rt;
}
uint32_t arm64_ldr_imm(uint8_t rt, uint8_t rn, uint16_t byte_offset) {
    return 0xF9400000u | (uint32_t(byte_offset / 8) << 10) |
           (uint32_t(rn) << 5) | rt;
}
uint32_t arm64_str_imm(uint8_t rt, uint8_t rn, uint16_t byte_offset) {
    return 0xF9000000u | (uint32_t(byte_offset / 8) << 10) |
           (uint32_t(rn) << 5) | rt;
}
uint32_t arm64_logic_reg(uint8_t rd, uint8_t rn, uint8_t rm, int op) {
    static const uint32_t kBase[4] = {0x8A000000u, 0xAA000000u,
                                      0xCA000000u, 0xEA000000u};
    return kBase[op & 3] | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | rd;
}
uint32_t arm64_shift_imm(uint8_t rd, uint8_t rn, int shift, int op) {
    if (op == 0)
        return 0xD3400000u | (uint32_t((64 - shift) & 63) << 16) |
               (uint32_t(63 - shift) << 10) | (uint32_t(rn) << 5) | rd;
    if (op == 1)
        return 0xD3400000u | (uint32_t(shift) << 16) | (63u << 10) |
               (uint32_t(rn) << 5) | rd;
    return 0x93400000u | (uint32_t(shift) << 16) | (63u << 10) |
           (uint32_t(rn) << 5) | rd;
}

int guest_reg_host(int guest_reg) {
    static const int kMap[16] = {19, 20, 21, 22, 23, 24, 25, 26,
                                 27, 28, 9,  10, 12, 13, 14, 15};
    return (guest_reg >= 0 && guest_reg < 16) ? kMap[guest_reg] : -1;
}
int guest_xmm_host(int guest_xmm) {
    return (guest_xmm >= 0 && guest_xmm < 16) ? guest_xmm : -1;
}

namespace {

constexpr uint8_t kAddr = 16;
constexpr uint8_t kTmp = 17;
constexpr uint8_t kVTmp = 30;
constexpr uint8_t kVZero = 31;

void W(TranslatedFunction& fn, uint32_t w) { fn.words.push_back(w); }

void emit_mov_imm64(TranslatedFunction& fn, uint8_t rd, uint64_t v) {
    W(fn, arm64_movz(rd, uint16_t(v), 0));
    if (v >> 16) W(fn, arm64_movk(rd, uint16_t(v >> 16), 16));
    if (v >> 32) W(fn, arm64_movk(rd, uint16_t(v >> 32), 32));
    if (v >> 48) W(fn, arm64_movk(rd, uint16_t(v >> 48), 48));
}

void emit_add_imm_any(TranslatedFunction& fn, uint8_t rd, uint8_t rn,
                      int64_t imm, bool sub, bool flags, bool is32) {
    uint32_t sf = is32 ? 0 : 0x80000000u;
    uint32_t base = (sub ? (flags ? 0x71000000u : 0x51000000u)
                         : (flags ? 0x31000000u : 0x11000000u)) | sf;
    if (imm >= 0 && imm <= 0xFFF) {
        W(fn, base | (uint32_t(imm) << 10) | (uint32_t(rn) << 5) | rd);
    } else if (imm >= 0 && imm <= 0xFFF000 && (imm & 0xFFF) == 0) {
        W(fn, base | (1u << 22) | (uint32_t(imm >> 12) << 10) |
                  (uint32_t(rn) << 5) | rd);
    } else if (imm < 0 && imm >= -0xFFF) {
        emit_add_imm_any(fn, rd, rn, -imm, !sub, flags, is32);
    } else {
        emit_mov_imm64(fn, kTmp, uint64_t(imm));
        uint32_t rbase = (sub ? (flags ? 0x6B000000u : 0x4B000000u)
                              : (flags ? 0x2B000000u : 0x0B000000u)) | sf;
        W(fn, rbase | (uint32_t(kTmp) << 16) | (uint32_t(rn) << 5) | rd);
    }
}

bool emit_address(TranslatedFunction& fn, const Decoded& d,
                  uint64_t image_base, uint8_t dst = kAddr) {
    if (d.has_rip_target) {
        emit_mov_imm64(fn, dst, image_base + d.rip_target);
        return true;
    }
    int64_t disp = d.has_disp ? d.disp : 0;
    if (d.has_sib) {
        bool started = false;
        if (d.sib_has_base) {
            int base = guest_reg_host(d.sib_base);
            if (base < 0) return false;
            W(fn, arm64_mov_reg(dst, uint8_t(base)));
            started = true;
        }
        if (d.sib_has_index) {
            int idx = guest_reg_host(d.sib_index);
            if (idx < 0) return false;
            if (d.sib_scale == 0) {
                W(fn, arm64_mov_reg(kTmp, uint8_t(idx)));
            } else {
                W(fn, arm64_shift_imm(kTmp, uint8_t(idx),
                                      d.sib_scale, 0));
            }
            if (started) {
                W(fn, arm64_add_reg(dst, dst, kTmp, false));
            } else {
                W(fn, arm64_mov_reg(dst, kTmp));
                started = true;
            }
        }
        if (!started) {
            emit_mov_imm64(fn, dst, uint64_t(disp));
            return true;
        }
        if (disp != 0)
            emit_add_imm_any(fn, dst, dst, disp, false, false, false);
        return true;
    }
    int base = guest_reg_host(d.rm_full);
    if (base < 0) return false;
    if (disp == 0) {
        W(fn, arm64_mov_reg(dst, uint8_t(base)));
    } else {
        emit_add_imm_any(fn, dst, uint8_t(base), disp, false, false,
                         false);
    }
    return true;
}

void emit_load(TranslatedFunction& fn, uint8_t rd, int size,
               bool sign = false) {
    uint32_t base;
    if (sign) {
        base = size == 1 ? 0x39800000u : size == 2 ? 0x79800000u
                                                   : 0xB9800000u;
    } else {
        base = size == 1 ? 0x39400000u : size == 2 ? 0x79400000u
               : size == 4 ? 0xB9400000u : 0xF9400000u;
    }
    W(fn, base | (uint32_t(kAddr) << 5) | rd);
}
void emit_store(TranslatedFunction& fn, uint8_t rs, int size) {
    uint32_t base = size == 1 ? 0x39000000u : size == 2 ? 0x79000000u
                    : size == 4 ? 0xB9000000u : 0xF9000000u;
    W(fn, base | (uint32_t(kAddr) << 5) | rs);
}

uint32_t neon3(uint32_t base, int rd, int rn, int rm) {
    return base | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) |
           uint32_t(rd);
}
uint32_t neon2(uint32_t base, int rd, int rn) {
    return base | (uint32_t(rn) << 5) | uint32_t(rd);
}
uint32_t neon_ins_elem(int rd, int i, int rs, int j, int esize) {
    uint32_t imm5 = esize == 4 ? uint32_t((i << 3) | 4)
                               : uint32_t((i << 4) | 8);
    uint32_t imm4 = esize == 4 ? uint32_t(j << 1) : uint32_t(j << 2);
    return 0x6E000400u | (imm5 << 16) | (imm4 << 11) |
           (uint32_t(rs) << 5) | uint32_t(rd);
}
uint32_t neon_umov(int rd, int rs, int i, int esize) {
    uint32_t imm5 = esize == 4 ? uint32_t((i << 3) | 4)
                               : uint32_t((i << 4) | 8);
    uint32_t base = esize == 4 ? 0x0E003C00u : 0x4E003C00u;
    return base | (imm5 << 16) | (uint32_t(rs) << 5) | uint32_t(rd);
}

void miss(TranslatedFunction& fn, const Decoded& d) {
    fn.misses.push_back({d.rva, d.opcode, d.opcode2});
    W(fn, arm64_brk());
}

int operand_size(const Decoded& d, bool byte_op) {
    if (byte_op) return 1;
    if (d.rex_w) return 8;
    if (d.operand16) return 2;
    return 4;
}

// alu: 0 add 1 or 4 and 5 sub 6 xor 7 cmp. rd = rn OP rm.
bool emit_alu(TranslatedFunction& fn, int alu, uint8_t rd, uint8_t rn,
              uint8_t rm, int size) {
    bool is32 = size <= 4;
    uint32_t sf = is32 ? 0 : 0x80000000u;
    uint32_t w;
    switch (alu) {
        case 0: w = 0x2B000000u | sf; break;
        case 5: case 7: w = 0x6B000000u | sf; break;
        case 4: w = 0x0A000000u | sf; break;
        case 1: w = 0x2A000000u | sf; break;
        case 6: w = 0x4A000000u | sf; break;
        default: return false;
    }
    uint8_t out = alu == 7 ? 31 : rd;
    W(fn, w | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | out);
    if (alu == 1 || alu == 4 || alu == 6) {
        W(fn, (0x6A000000u | sf) | (uint32_t(out) << 16) |
                  (uint32_t(out) << 5) | 31u);  // tst out,out
    }
    return true;
}

// Merge low `size` bytes of src into dst, preserving upper bytes
// (16-bit and byte register writes). src must not be dst.
void emit_merge_low(TranslatedFunction& fn, uint8_t dst, uint8_t src,
                    int size) {
    // bfi dst, src, #0, #(size*8): 0xB3400000 base for 16 bits
    // verified: bfi x0,x1,#0,#16 = B3403C20.
    int bits = size * 8;
    uint32_t immr = 0;
    uint32_t imms = uint32_t(bits - 1);
    W(fn, 0xB3400000u | (immr << 16) | (imms << 10) |
              (uint32_t(src) << 5) | dst);
}

}  // namespace

namespace {

// ---- SSE2 ---------------------------------------------------------
// Returns true when handled (including emitting a miss for a known
// SSE opcode with an unsupported form is NOT handled: caller misses).
bool translate_sse(TranslatedFunction& fn, const Decoded& d,
                   uint64_t image_base) {
    const uint8_t op2 = d.opcode2;
    const bool p66 = d.operand16, pf2 = d.prefix_f2, pf3 = d.prefix_f3;
    const int dst = guest_xmm_host(d.reg_full);
    const int src = guest_xmm_host(d.rm_full);
    const bool reg_form = d.has_modrm && d.mod == 3;

    auto load_src_q = [&](int vdst) -> bool {
        if (reg_form) {
            if (src < 0) return false;
            W(fn, neon3(0x4E821C00u, vdst, src, src));  // mov v.16b
            return true;
        }
        if (!emit_address(fn, d, image_base)) return false;
        W(fn, 0x3DC00000u | (uint32_t(kAddr) << 5) | uint32_t(vdst));
        return true;
    };
    // Source operand into v31 (packed) or keep register index.
    auto src_packed = [&]() -> int {
        if (reg_form) return src;
        if (!emit_address(fn, d, image_base)) return -1;
        W(fn, 0x3DC00000u | (uint32_t(kAddr) << 5) | kVZero);
        return kVZero;
    };

    // Moves: 10/11 movups/movupd/movss/movsd, 28/29 movaps/movapd,
    // 6F/7F movdqa/movdqu/movq, 6E/7E movd/movq, D6 movq store.
    if (op2 == 0x10 || op2 == 0x11 || op2 == 0x28 || op2 == 0x29 ||
        ((op2 == 0x6F || op2 == 0x7F) && (p66 || pf3))) {
        bool store = (op2 == 0x11 || op2 == 0x29 || op2 == 0x7F);
        bool scalar = (op2 == 0x10 || op2 == 0x11) && (pf2 || pf3);
        int esize = pf2 ? 8 : 4;
        if (dst < 0) return false;
        if (!store) {
            if (reg_form) {
                if (src < 0) return false;
                if (scalar) {
                    W(fn, neon_ins_elem(dst, 0, src, 0, esize));
                } else {
                    W(fn, neon3(0x4E821C00u, dst, src, src));
                }
            } else {
                if (!emit_address(fn, d, image_base)) return false;
                uint32_t base = scalar ? (esize == 4 ? 0xBD400000u
                                                     : 0xFD400000u)
                                       : 0x3DC00000u;
                W(fn, base | (uint32_t(kAddr) << 5) | uint32_t(dst));
            }
        } else {
            if (reg_form) {
                if (src < 0) return false;
                if (scalar) W(fn, neon_ins_elem(src, 0, dst, 0, esize));
                else W(fn, neon3(0x4E821C00u, src, dst, dst));
            } else {
                if (!emit_address(fn, d, image_base)) return false;
                uint32_t base = scalar ? (esize == 4 ? 0xBD000000u
                                                     : 0xFD000000u)
                                       : 0x3D800000u;
                W(fn, base | (uint32_t(kAddr) << 5) | uint32_t(dst));
            }
        }
        return true;
    }
    if (op2 == 0x6E && p66) {  // movd/movq xmm, r/m
        if (dst < 0) return false;
        if (reg_form) {
            int g = guest_reg_host(d.rm_full);
            if (g < 0) return false;
            // dup vD.2d, xG then zero high for movd (32-bit)
            W(fn, neon2(d.rex_w ? 0x4E080C00u : 0x4E040C00u, dst, g));
            if (!d.rex_w) {
                // dup .4s replicates; movd zeroes upper 96: use fmov
                fn.words.pop_back();
                W(fn, 0x1E270000u | (uint32_t(g) << 5) | uint32_t(dst));
            }
        } else {
            if (!emit_address(fn, d, image_base)) return false;
            W(fn, (d.rex_w ? 0xFD400000u : 0xBD400000u) |
                      (uint32_t(kAddr) << 5) | uint32_t(dst));
        }
        return true;
    }
    if (op2 == 0x7E && pf3) {  // movq xmm, xmm/m64
        if (dst < 0) return false;
        if (reg_form) {
            if (src < 0) return false;
            W(fn, neon_ins_elem(dst, 0, src, 0, 8));
            // zero upper 64: ins into zeroed temp then move
            fn.words.pop_back();
            W(fn, neon3(0x6E021C00u, kVTmp, kVTmp, kVTmp));  // eor v30
            W(fn, neon_ins_elem(kVTmp, 0, src, 0, 8));
            W(fn, neon3(0x4E821C00u, dst, kVTmp, kVTmp));
        } else {
            if (!emit_address(fn, d, image_base)) return false;
            W(fn, 0xFD400000u | (uint32_t(kAddr) << 5) | uint32_t(dst));
        }
        return true;
    }
    if ((op2 == 0x7E && p66) || (op2 == 0xD6 && p66)) {
        // movd/movq r/m, xmm
        if (dst < 0) return false;
        if (reg_form && op2 == 0x7E) {
            int g = guest_reg_host(d.rm_full);
            if (g < 0) return false;
            W(fn, neon_umov(g, dst, 0, d.rex_w ? 8 : 4));
        } else if (!reg_form) {
            if (!emit_address(fn, d, image_base)) return false;
            W(fn, (d.rex_w || op2 == 0xD6 ? 0xFD000000u : 0xBD000000u) |
                      (uint32_t(kAddr) << 5) | uint32_t(dst));
        } else return false;
        return true;
    }
    // Logic: 54 and, 55 andn, 56 or, 57 xor (ps/pd identical bits),
    // DB pand, DF pandn, EB por, EF pxor.
    if (op2 == 0x54 || op2 == 0x55 || op2 == 0x56 || op2 == 0x57 ||
        op2 == 0xDB || op2 == 0xDF || op2 == 0xEB || op2 == 0xEF) {
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        if (op2 == 0x54 || op2 == 0xDB)
            W(fn, neon3(0x4E021C00u, dst, dst, s));       // and
        else if (op2 == 0x55 || op2 == 0xDF)
            W(fn, neon3(0x4E511C00u, dst, s, dst));       // bic s,~dst
        else if (op2 == 0x56 || op2 == 0xEB)
            W(fn, neon3(0x4E821C00u, dst, dst, s));       // orr
        else
            W(fn, neon3(0x6E021C00u, dst, dst, s));       // eor
        return true;
    }
    // FP arithmetic 51 sqrt, 58 add, 59 mul, 5C sub, 5D min,
    // 5E div, 5F max. Prefix: none=ps F3=ss 66=pd F2=sd.
    if (op2 == 0x51 || op2 == 0x58 || op2 == 0x59 || op2 == 0x5C ||
        op2 == 0x5D || op2 == 0x5E || op2 == 0x5F) {
        if (dst < 0) return false;
        bool dbl = p66 || pf2;
        bool scalar = pf2 || pf3;
        int s = src_packed();
        if (s < 0) return false;
        if (!scalar) {
            uint32_t base;
            switch (op2) {
                case 0x58: base = dbl ? 0x4E42D400u : 0x4E02D400u; break;
                case 0x5C: base = dbl ? 0x4EC2D400u : 0x4E82D400u; break;
                case 0x59: base = dbl ? 0x6E42DC00u : 0x6E02DC00u; break;
                case 0x5E: base = dbl ? 0x6E42FC00u : 0x6E02FC00u; break;
                case 0x5D: base = dbl ? 0x4EC2F400u : 0x4E82F400u; break;
                case 0x5F: base = dbl ? 0x4E42F400u : 0x4E02F400u; break;
                default:  // sqrt packed: two-reg misc
                    W(fn, neon2(dbl ? 0x6EE1F800u : 0x6EA1F800u, dst, s));
                    return true;
            }
            W(fn, neon3(base, dst, dst, s));
            return true;
        }
        // Scalar: compute into v30, merge lane 0 (preserve upper).
        int esize = dbl ? 8 : 4;
        if (op2 == 0x51) {
            W(fn, neon2(dbl ? 0x1E61C000u : 0x1E21C000u, kVTmp, s));
        } else {
            uint32_t opbits;
            switch (op2) {
                case 0x58: opbits = 0x2800; break;
                case 0x5C: opbits = 0x3800; break;
                case 0x59: opbits = 0x0800; break;
                case 0x5E: opbits = 0x1800; break;
                case 0x5D: opbits = 0x5800; break;
                default: opbits = 0x4800; break;
            }
            uint32_t base = (dbl ? 0x1E600000u : 0x1E200000u) | opbits;
            W(fn, neon3(base, kVTmp, dst, s));
        }
        W(fn, neon_ins_elem(dst, 0, kVTmp, 0, esize));
        return true;
    }
    // Compare packed/scalar: C2 imm8 predicate.
    if (op2 == 0xC2 && d.has_imm) {
        if (dst < 0) return false;
        bool dbl = p66 || pf2;
        bool scalar = pf2 || pf3;
        int s = src_packed();
        if (s < 0) return false;
        int pred = int(d.imm) & 7;
        // NEON bases: fcmeq 4s 4E00E400, fcmgt 6E80E400, fcmge 6E00E400
        // 2d variants set bit22 (0x400000).
        uint32_t eq = 0x4E02E400u | (dbl ? 0x400000u : 0);
        uint32_t gt = 0x6E82E400u | (dbl ? 0x400000u : 0);
        uint32_t ge = 0x6E02E400u | (dbl ? 0x400000u : 0);
        int out = scalar ? kVTmp : dst;
        bool invert = false;
        switch (pred) {
            case 0: W(fn, neon3(eq, out, dst, s)); break;        // EQ
            case 1: W(fn, neon3(gt, out, s, dst)); break;        // LT
            case 2: W(fn, neon3(ge, out, s, dst)); break;        // LE
            case 4: W(fn, neon3(eq, out, dst, s)); invert = true; break;
            case 5: W(fn, neon3(gt, out, s, dst)); invert = true; break;
            case 6: W(fn, neon3(ge, out, s, dst)); invert = true; break;
            default: return false;  // UNORD/ORD: NaN test, later
        }
        if (invert) W(fn, neon2(0x6E205800u, out, out));  // mvn
        if (scalar) W(fn, neon_ins_elem(dst, 0, kVTmp, 0, dbl ? 8 : 4));
        return true;
    }
    // comiss/ucomiss/comisd: fcmp sets NZCV; x86 EFLAGS mapping for
    // unordered differs (ZF/PF/CF=111). Approximate with fcmp and
    // document: ordered compares map ZF->Z, CF->C inverted.
    if (op2 == 0x2E || op2 == 0x2F) {
        if (dst < 0) return false;
        int s;
        if (reg_form) s = src;
        else {
            if (!emit_address(fn, d, image_base)) return false;
            W(fn, (p66 ? 0xFD400000u : 0xBD400000u) |
                      (uint32_t(kAddr) << 5) | kVZero);
            s = kVZero;
        }
        if (s < 0) return false;
        W(fn, (p66 ? 0x1E602000u : 0x1E202000u) |
                  (uint32_t(s) << 5) | uint32_t(dst));  // fcmp dst,s
        return true;
    }
    // Converts.
    if (op2 == 0x2A && (pf3 || pf2)) {  // cvtsi2ss/sd
        if (dst < 0) return false;
        int g;
        if (reg_form) {
            g = guest_reg_host(d.rm_full);
            if (g < 0) return false;
        } else {
            if (!emit_address(fn, d, image_base)) return false;
            emit_load(fn, kTmp, d.rex_w ? 8 : 4, true);
            g = kTmp;
        }
        uint32_t base = pf2 ? (d.rex_w ? 0x9E620000u : 0x9E220000u)
                            : (d.rex_w ? 0x1E420000u : 0x1E220000u);
        // scvtf s30, w/x ; merge lane0
        W(fn, base | (uint32_t(g) << 5) | kVTmp);
        W(fn, neon_ins_elem(dst, 0, kVTmp, 0, pf2 ? 8 : 4));
        return true;
    }
    if ((op2 == 0x2C || op2 == 0x2D) && (pf3 || pf2)) {
        // cvttss2si / cvtss2si (and sd forms)
        int g = guest_reg_host(d.reg_full);
        if (g < 0) return false;
        int s;
        if (reg_form) s = src;
        else {
            if (!emit_address(fn, d, image_base)) return false;
            W(fn, (pf2 ? 0xFD400000u : 0xBD400000u) |
                      (uint32_t(kAddr) << 5) | kVZero);
            s = kVZero;
        }
        if (s < 0) return false;
        bool trunc = op2 == 0x2C;
        uint32_t base;
        if (pf2) base = d.rex_w ? (trunc ? 0x9E780000u : 0x9E7C0000u)
                                : (trunc ? 0x9E380000u : 0x9E3C0000u);
        else base = d.rex_w ? (trunc ? 0x1E580000u : 0x1E5C0000u)
                            : (trunc ? 0x1E380000u : 0x1E3C0000u);
        W(fn, base | (uint32_t(s) << 5) | uint32_t(g));
        return true;
    }
    if (op2 == 0x5A) {  // cvtps2pd / cvtpd2ps / cvtss2sd / cvtsd2ss
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        if (!p66 && !pf2 && !pf3) {
            W(fn, neon2(0x0E617800u, dst, s));       // fcvtl 2d,2s
        } else if (p66) {
            W(fn, neon2(0x0E616800u, kVTmp, s));     // fcvtn 2s,2d
            W(fn, neon3(0x6E021C00u, dst, dst, dst));  // zero dst
            W(fn, neon_ins_elem(dst, 0, kVTmp, 0, 8));
        } else if (pf3) {  // cvtss2sd
            W(fn, neon2(0x1E22C000u, kVTmp, s));     // fcvt d30,s
            W(fn, neon_ins_elem(dst, 0, kVTmp, 0, 8));
        } else {           // cvtsd2ss
            W(fn, neon2(0x1E624000u, kVTmp, s));     // fcvt s30,d
            W(fn, neon_ins_elem(dst, 0, kVTmp, 0, 4));
        }
        return true;
    }
    if (op2 == 0x5B) {  // cvtdq2ps / cvttps2dq(66) / cvtps2dq(F3)
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        if (p66) W(fn, neon2(0x4EA1B800u, dst, s));       // fcvtzs 4s
        else if (pf3) W(fn, neon2(0x4E21B800u, dst, s));  // fcvtms? approx
        else W(fn, neon2(0x4E21D800u, dst, s));           // scvtf 4s
        return true;
    }
    // Shuffles / unpacks.
    if (op2 == 0xC6 && d.has_imm) {  // shufps / shufpd(66)
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        int imm = int(d.imm) & 0xFF;
        if (p66) {
            W(fn, neon_ins_elem(kVTmp, 0, dst, imm & 1, 8));
            W(fn, neon_ins_elem(kVTmp, 1, s, (imm >> 1) & 1, 8));
        } else {
            for (int i = 0; i < 4; ++i) {
                int sel = (imm >> (2 * i)) & 3;
                W(fn, neon_ins_elem(kVTmp, i, i < 2 ? dst : s, sel, 4));
            }
        }
        W(fn, neon3(0x4E821C00u, dst, kVTmp, kVTmp));
        return true;
    }
    if (op2 == 0x70 && d.has_imm) {  // pshufd(66)/pshufhw(F3)/pshuflw(F2)
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        int imm = int(d.imm) & 0xFF;
        if (p66) {
            for (int i = 0; i < 4; ++i)
                W(fn, neon_ins_elem(kVTmp, i, s, (imm >> (2 * i)) & 3, 4));
            W(fn, neon3(0x4E821C00u, dst, kVTmp, kVTmp));
            return true;
        }
        return false;  // hw/lw byte shuffles: later via tbl
    }
    if (op2 == 0x14 || op2 == 0x15 || op2 == 0x6C || op2 == 0x6D ||
        op2 == 0x60 || op2 == 0x61 || op2 == 0x62 || op2 == 0x68 ||
        op2 == 0x69 || op2 == 0x6A) {
        // unpckl/h ps/pd and punpckl/h bw/wd/dq/qdq -> zip1/zip2
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        bool high = (op2 == 0x15 || op2 == 0x6D || op2 == 0x68 ||
                     op2 == 0x69 || op2 == 0x6A);
        uint32_t base;
        if (op2 == 0x60 || op2 == 0x68) base = high ? 0x4E027800u : 0x4E023800u;       // 16b
        else if (op2 == 0x61 || op2 == 0x69) base = high ? 0x4E427800u : 0x4E423800u;  // 8h
        else if (op2 == 0x6C || op2 == 0x6D || (p66 && (op2 == 0x14 || op2 == 0x15)))
            base = high ? 0x4EC27800u : 0x4EC23800u;                                    // 2d
        else base = high ? 0x4E827800u : 0x4E823800u;                                   // 4s
        W(fn, neon3(base, dst, dst, s));
        return true;
    }
    if (op2 == 0x12 || op2 == 0x13 || op2 == 0x16 || op2 == 0x17) {
        // movlps/movhps load/store, movlhps/movhlps reg forms
        if (dst < 0) return false;
        if (reg_form) {
            if (src < 0) return false;
            if (op2 == 0x12 && !p66) {  // movhlps dst,src
                W(fn, neon_ins_elem(dst, 0, src, 1, 8));
                return true;
            }
            if (op2 == 0x16 && !p66) {  // movlhps dst,src
                W(fn, neon_ins_elem(dst, 1, src, 0, 8));
                return true;
            }
            return false;
        }
        if (!emit_address(fn, d, image_base)) return false;
        if (op2 == 0x12) {  // movlps load into low 64, preserve high
            W(fn, 0xFD400000u | (uint32_t(kAddr) << 5) | kVZero);
            W(fn, neon_ins_elem(dst, 0, kVZero, 0, 8));
        } else if (op2 == 0x16) {  // movhps load into high 64
            W(fn, 0xFD400000u | (uint32_t(kAddr) << 5) | kVZero);
            W(fn, neon_ins_elem(dst, 1, kVZero, 0, 8));
        } else {  // movlps/movhps store 64
            W(fn, neon_ins_elem(kVZero, 0, dst, op2 == 0x17 ? 1 : 0, 8));
            W(fn, 0xFD000000u | (uint32_t(kAddr) << 5) | kVZero);
        }
        return true;
    }
    if (op2 == 0x50) {  // movmskps/pd
        int g = guest_reg_host(d.reg_full);
        if (g < 0 || !reg_form || src < 0) return false;
        int lanes = p66 ? 2 : 4;
        int esize = p66 ? 8 : 4;
        W(fn, arm64_movz(kAddr, 0, 0));
        for (int i = 0; i < lanes; ++i) {
            W(fn, neon_umov(kTmp, src, i, esize));
            W(fn, arm64_shift_imm(kTmp, kTmp, esize * 8 - 1, 1));
            if (i == 0) {
                W(fn, arm64_mov_reg(kAddr, kTmp));
            } else {
                W(fn, 0xAA000000u | (uint32_t(kTmp) << 16) |
                          (uint32_t(i) << 10) | (uint32_t(kAddr) << 5) |
                          kAddr);  // orr x16,x16,x17,lsl i
            }
        }
        W(fn, arm64_mov_reg(uint8_t(g), kAddr));
        return true;
    }
    // Integer packed arithmetic (66 prefix forms).
    if (p66 && (op2 == 0xFC || op2 == 0xFD || op2 == 0xFE || op2 == 0xD4 ||
                op2 == 0xF8 || op2 == 0xF9 || op2 == 0xFA || op2 == 0xFB ||
                op2 == 0xD5 || op2 == 0x74 || op2 == 0x75 || op2 == 0x76 ||
                op2 == 0x64 || op2 == 0x65 || op2 == 0x66)) {
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        uint32_t base;
        switch (op2) {
            case 0xFC: base = 0x4E228400u; break;  // add 16b
            case 0xFD: base = 0x4E628400u; break;  // add 8h
            case 0xFE: base = 0x4EA28400u; break;  // add 4s
            case 0xD4: base = 0x4EE28400u; break;  // add 2d
            case 0xF8: base = 0x6E228400u; break;  // sub 16b
            case 0xF9: base = 0x6E628400u; break;
            case 0xFA: base = 0x6EA28400u; break;
            case 0xFB: base = 0x6EE28400u; break;
            case 0xD5: base = 0x4E629C00u; break;  // mul 8h
            case 0x74: base = 0x6E228C00u; break;  // cmeq 16b
            case 0x75: base = 0x6E628C00u; break;
            case 0x76: base = 0x6EA28C00u; break;
            case 0x64: base = 0x4E223400u; break;  // cmgt 16b
            case 0x65: base = 0x4E623400u; break;
            default: base = 0x4EA23400u; break;    // cmgt 4s
        }
        W(fn, neon3(base, dst, dst, s));
        return true;
    }
    // Packed shifts by xmm count (66): D1/D2/D3 psrl, E1/E2 psra,
    // F1/F2/F3 psll. NEON ushl/sshl take signed shift vector; x86
    // count is low 64 bits broadcast. Approximate with dup of low
    // lane then ushl with negated count for right shifts.
    if (p66 && (op2 == 0xD1 || op2 == 0xD2 || op2 == 0xD3 ||
                op2 == 0xE1 || op2 == 0xE2 || op2 == 0xF1 ||
                op2 == 0xF2 || op2 == 0xF3)) {
        if (dst < 0 || !reg_form || src < 0) return false;
        int esize = (op2 == 0xD1 || op2 == 0xE1 || op2 == 0xF1) ? 2
                    : (op2 == 0xD3 || op2 == 0xF3) ? 8 : 4;
        // dup count lane into v31 at element size
        uint32_t dup = esize == 2 ? 0x4E020400u : esize == 4
                           ? 0x4E040400u : 0x4E080400u;
        W(fn, neon2(dup, kVZero, src));
        bool left = op2 >= 0xF1;
        bool arith = op2 == 0xE1 || op2 == 0xE2;
        if (!left) W(fn, neon2(0x6EA0B800u, kVZero, kVZero));  // neg 4s approx
        uint32_t base = arith ? 0x4E224400u : 0x6E224400u;  // sshl/ushl
        base |= esize == 2 ? 0x400000u : esize == 4 ? 0x800000u
                                                    : 0xC00000u;
        W(fn, neon3(base, dst, dst, kVZero));
        return true;
    }
    // Packed shifts by imm8: 71/72/73 groups.
    if (p66 && (op2 == 0x71 || op2 == 0x72 || op2 == 0x73) &&
        d.has_imm && reg_form) {
        int v = guest_xmm_host(d.rm_full);
        if (v < 0) return false;
        int imm = int(d.imm) & 0xFF;
        if (op2 == 0x73 && (d.reg == 3 || d.reg == 7)) {
            // psrldq / pslldq by imm bytes via ext with zero vector
            if (imm > 15) {
                W(fn, neon3(0x6E021C00u, v, v, v));
                return true;
            }
            W(fn, neon3(0x6E021C00u, kVZero, kVZero, kVZero));
            int idx = d.reg == 3 ? imm : 16 - imm;
            uint32_t ext = 0x6E000000u | (uint32_t(idx) << 11);
            if (d.reg == 3) W(fn, neon3(ext, v, v, kVZero));
            else W(fn, neon3(ext, v, kVZero, v));
            return true;
        }
        int esize = op2 == 0x71 ? 2 : op2 == 0x72 ? 4 : 8;
        if (imm >= esize * 8) {
            if (d.reg == 4) {  // psra saturates to sign: approx zero
                W(fn, neon3(0x6E021C00u, v, v, v));
                return true;
            }
            W(fn, neon3(0x6E021C00u, v, v, v));
            return true;
        }
        uint32_t base;
        uint32_t immfield;
        if (d.reg == 6) {        // psll imm
            base = 0x4F005400u;
            immfield = uint32_t(esize * 8 + imm);
        } else if (d.reg == 2) { // psrl imm
            base = 0x6F000400u;
            immfield = uint32_t(esize * 16 - imm);
        } else if (d.reg == 4) { // psra imm
            base = 0x4F000400u;
            immfield = uint32_t(esize * 16 - imm);
        } else return false;
        W(fn, base | (immfield << 16) | (uint32_t(v) << 5) |
                  uint32_t(v));
        return true;
    }
    if (op2 == 0x52 || op2 == 0x53) {  // rsqrtps/ss, rcpps/ss
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        bool scalar = pf3;
        uint32_t base = op2 == 0x52 ? (scalar ? 0x7EA1D800u : 0x6EA1D800u)
                                    : (scalar ? 0x5EA1D800u : 0x4EA1D800u);
        if (scalar) {
            W(fn, neon2(base, kVTmp, s));
            W(fn, neon_ins_elem(dst, 0, kVTmp, 0, 4));
        } else {
            W(fn, neon2(base, dst, s));
        }
        return true;
    }
    if (op2 == 0xE6 && pf3) {  // cvtdq2pd: 2x int32 -> 2x double
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        for (int i = 0; i < 2; ++i) {
            W(fn, neon_umov(kTmp, s, i, 4));
            W(fn, 0x9E220000u | (uint32_t(kTmp) << 5) | kVTmp);
            W(fn, neon_ins_elem(dst, i, kVTmp, 0, 8));
        }
        return true;
    }
    if (op2 == 0xE6 && p66) {  // cvttpd2dq
        if (dst < 0) return false;
        int s = src_packed();
        if (s < 0) return false;
        W(fn, neon2(0x4EE1B800u, kVTmp, s));  // fcvtzs 2d
        W(fn, neon_umov(kTmp, kVTmp, 0, 8));
        W(fn, neon_ins_elem(dst, 0, kTmp == 17 ? dst : dst, 0, 4));
        fn.words.pop_back();
        // pack low 32 of each 64 lane via GPRs
        W(fn, neon3(0x6E021C00u, dst, dst, dst));
        for (int i = 0; i < 2; ++i) {
            W(fn, neon_umov(kTmp, kVTmp, i, 8));
            W(fn, 0x4E0C1C00u | (uint32_t(i) << 19) |
                      (uint32_t(kTmp) << 5) | uint32_t(dst));
        }
        return true;
    }
    // Prefetch / fences.
    if (op2 == 0x18) {  // prefetchnta/t0/t1/t2: hint, emit nop
        W(fn, arm64_nop());
        return true;
    }
    if (op2 == 0xAE && d.mod == 3) {  // lfence/mfence/sfence
        W(fn, 0xD5033BBFu);           // dmb ish
        return true;
    }
    if ((op2 == 0x2B) || (op2 == 0xE7 && p66)) {  // movntps/pd/dq store
        if (dst < 0 || reg_form) return false;
        if (!emit_address(fn, d, image_base)) return false;
        W(fn, 0x3D800000u | (uint32_t(kAddr) << 5) | uint32_t(dst));
        return true;
    }
    (void)load_src_q;
    return false;
}

}  // namespace

TranslatedFunction translate_function(const uint8_t* bytes, size_t size,
                                      uint32_t guest_rva,
                                      uint64_t image_base) {
    TranslatedFunction fn;
    fn.guest_rva = guest_rva;
    const uint8_t rsp = uint8_t(guest_reg_host(4));
    const uint8_t rax = uint8_t(guest_reg_host(0));
    const uint8_t rdx = uint8_t(guest_reg_host(2));
    const uint8_t rcx = uint8_t(guest_reg_host(1));
    size_t i = 0;
    while (i < size) {
        fn.insn_map.push_back({guest_rva + uint32_t(i), fn.words.size()});
        Decoded d;
        if (!decode_one(bytes + i, size - i, guest_rva + uint32_t(i), d)) {
            miss(fn, d);
            break;
        }
        ++fn.guest_instructions;
        i += d.length;
        const uint8_t op = d.opcode;

        if (d.kind == InsnKind::kNop || d.kind == InsnKind::kInt3 ||
            (d.two_byte && d.opcode2 == 0x1F)) {
            W(fn, arm64_nop());
            continue;
        }
        if (d.two_byte && d.opcode2 != 0x80 && !(d.opcode2 >= 0x80 &&
                                                d.opcode2 <= 0x8F)) {
            // SSE / two-byte integer ops first.
            if (translate_sse(fn, d, image_base)) continue;
            // cmovcc 40-4F, setcc 90-9F
            static const int kCond[16] = {6, 7, 3, 2, 0, 1, 9, 8,
                                          4, 5, -1, -1, 11, 10, 13, 12};
            if (d.opcode2 >= 0x40 && d.opcode2 <= 0x4F &&
                kCond[d.opcode2 & 0xF] >= 0 && d.has_modrm) {
                int dst = guest_reg_host(d.reg_full);
                int src;
                if (d.mod == 3) {
                    src = guest_reg_host(d.rm_full);
                } else {
                    if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                    emit_load(fn, kTmp, operand_size(d, false));
                    src = kTmp;
                }
                if (dst < 0 || src < 0) { miss(fn, d); continue; }
                int sz = operand_size(d, false);
                uint32_t base = sz == 8 ? 0x9A800000u : 0x1A800000u;
                W(fn, base | (uint32_t(src) << 16) |
                          (uint32_t(kCond[d.opcode2 & 0xF]) << 12) |
                          (uint32_t(dst) << 5) | uint32_t(dst));
                continue;
            }
            if (d.opcode2 >= 0x90 && d.opcode2 <= 0x9F &&
                kCond[d.opcode2 & 0xF] >= 0 && d.has_modrm) {
                // cset w17, cond (inverted cond encoding)
                int cond = kCond[d.opcode2 & 0xF];
                W(fn, 0x1A9F0000u | (uint32_t(cond ^ 1) << 12) |
                          (31u << 5) | kTmp);
                if (d.mod == 3) {
                    int dst = guest_reg_host(d.rm_full);
                    if (dst < 0) { miss(fn, d); continue; }
                    emit_merge_low(fn, uint8_t(dst), kTmp, 1);
                } else {
                    if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                    emit_store(fn, kTmp, 1);
                }
                continue;
            }
            if ((d.opcode2 == 0xB6 || d.opcode2 == 0xB7 ||
                 d.opcode2 == 0xBE || d.opcode2 == 0xBF) && d.has_modrm) {
                int dst = guest_reg_host(d.reg_full);
                int srcsize = (d.opcode2 == 0xB6 || d.opcode2 == 0xBE)
                                  ? 1 : 2;
                bool sign = d.opcode2 >= 0xBE;
                if (dst < 0) { miss(fn, d); continue; }
                if (d.mod == 3) {
                    int src = guest_reg_host(d.rm_full);
                    if (src < 0) { miss(fn, d); continue; }
                    uint32_t base = sign
                        ? (srcsize == 1 ? 0x93401C00u : 0x93403C00u)
                        : (srcsize == 1 ? 0x53001C00u : 0x53003C00u);
                    if (!sign && !d.rex_w) base &= ~0x80000000u;
                    W(fn, base | (uint32_t(src) << 5) | uint32_t(dst));
                } else {
                    if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                    emit_load(fn, uint8_t(dst), srcsize, sign);
                    if (!d.rex_w && !sign) {
                        // 32-bit dest zero-extends: load already does.
                    }
                }
                continue;
            }
            if (d.opcode2 == 0xAF && d.has_modrm) {  // imul reg, r/m
                int dst = guest_reg_host(d.reg_full);
                int src;
                if (d.mod == 3) src = guest_reg_host(d.rm_full);
                else {
                    if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                    emit_load(fn, kTmp, operand_size(d, false),
                              operand_size(d, false) < 8);
                    src = kTmp;
                }
                if (dst < 0 || src < 0) { miss(fn, d); continue; }
                uint32_t base = operand_size(d, false) == 8
                                    ? 0x9B007C00u : 0x1B007C00u;
                W(fn, base | (uint32_t(src) << 16) |
                          (uint32_t(dst) << 5) | uint32_t(dst));
                continue;
            }
            miss(fn, d);
            continue;
        }
        if (d.two_byte) {  // jcc rel32 handled below via kind
            // fall through
        } else if (op >= 0x50 && op <= 0x57) {  // push reg
            int host = guest_reg_host((op - 0x50) | ((d.rex & 1) ? 8 : 0));
            if (host < 0) miss(fn, d);
            else {
                emit_add_imm_any(fn, rsp, rsp, -8, false, false, false);
                W(fn, arm64_str_imm(uint8_t(host), rsp, 0));
            }
            continue;
        } else if (op >= 0x58 && op <= 0x5F) {  // pop reg
            int host = guest_reg_host((op - 0x58) | ((d.rex & 1) ? 8 : 0));
            if (host < 0) miss(fn, d);
            else {
                W(fn, arm64_ldr_imm(uint8_t(host), rsp, 0));
                emit_add_imm_any(fn, rsp, rsp, 8, false, false, false);
            }
            continue;
        } else if (op == 0x68 || op == 0x6A) {  // push imm
            emit_mov_imm64(fn, kTmp, uint64_t(d.imm));
            emit_add_imm_any(fn, rsp, rsp, -8, false, false, false);
            W(fn, arm64_str_imm(kTmp, rsp, 0));
            continue;
        } else if (op >= 0xB8 && op <= 0xBF) {  // mov reg, imm
            int dst = guest_reg_host((op - 0xB8) | ((d.rex & 1) ? 8 : 0));
            if (dst < 0) { miss(fn, d); continue; }
            int sz = operand_size(d, false);
            if (sz == 8) emit_mov_imm64(fn, uint8_t(dst), d.imm64);
            else if (sz == 4) {
                W(fn, arm64_movz(uint8_t(dst), uint16_t(d.imm64), 0) &
                          ~0x80000000u);
                if (d.imm64 >> 16)
                    W(fn, arm64_movk(uint8_t(dst),
                                     uint16_t(d.imm64 >> 16), 16) &
                              ~0x80000000u);
            } else {
                emit_mov_imm64(fn, kTmp, d.imm64 & 0xFFFF);
                emit_merge_low(fn, uint8_t(dst), kTmp, 2);
            }
            continue;
        } else if (op >= 0xB0 && op <= 0xB7) {  // mov r8, imm8
            int dst = guest_reg_host((op - 0xB0) | ((d.rex & 1) ? 8 : 0));
            if (dst < 0 || (!d.rex && op >= 0xB4 && op <= 0xB7)) {
                miss(fn, d); continue;
            }
            emit_mov_imm64(fn, kTmp, d.imm64 & 0xFF);
            emit_merge_low(fn, uint8_t(dst), kTmp, 1);
            continue;
        }

        // Direct branches / ret.
        if (d.kind == InsnKind::kRet) {
            if (op == 0xC2 && d.imm != 0)
                emit_add_imm_any(fn, rsp, rsp, d.imm, false, false,
                                 false);
            emit_add_imm_any(fn, rsp, rsp, 8, false, false, false);
            W(fn, arm64_ret());
            continue;
        }
        if (d.kind == InsnKind::kJmpCond) {
            static const int kCond[16] = {6, 7, 3, 2, 0, 1, 9, 8,
                                          4, 5, -1, -1, 11, 10, 13, 12};
            int cc = d.two_byte ? (d.opcode2 & 0xF)
                     : (op >= 0x70 && op <= 0x7F) ? (op & 0xF) : -1;
            if (cc < 0 || kCond[cc] < 0) miss(fn, d);
            else {
                // Two words: b.cond + b companion (cond -6). The
                // bundle builder patches b.cond directly when the
                // target is within rel19 range (companion = nop),
                // otherwise inverts the condition to skip the
                // companion b, which reaches rel26 range.
                fn.relocations.push_back(
                    {fn.words.size(), d.branch_target, false, kCond[cc]});
                W(fn, 0x54000000u | uint32_t(kCond[cc]));
                fn.relocations.push_back(
                    {fn.words.size(), d.branch_target, false, -6});
                W(fn, arm64_branch(0, false));
            }
            continue;
        }
        if (d.kind == InsnKind::kCallDirect ||
            d.kind == InsnKind::kJmpDirect) {
            bool link = d.kind == InsnKind::kCallDirect;
            if (link)
                emit_add_imm_any(fn, rsp, rsp, -8, false, false, false);
            fn.relocations.push_back(
                {fn.words.size(), d.branch_target, link});
            W(fn, arm64_branch(0, link));
            continue;
        }

        if (!d.two_byte && op <= 0x3D && (op & 7) >= 4 && (op & 7) <= 5) {
            int alu = (op >> 3) & 7;
            int sz = (op & 7) == 4 ? 1 : operand_size(d, false);
            if (alu == 2 || alu == 3) { miss(fn, d); continue; }
            emit_mov_imm64(fn, kTmp, uint64_t(d.imm));
            if (sz <= 2 && alu != 7) {
                emit_alu(fn, alu, kAddr, rax, kTmp, 4);
                emit_merge_low(fn, rax, kAddr, sz);
            } else {
                emit_alu(fn, alu, rax, rax, kTmp, sz);
            }
            continue;
        }
        if (!d.two_byte && (op == 0xA8 || op == 0xA9)) {  // test acc,imm
            int sz = op == 0xA8 ? 1 : operand_size(d, false);
            emit_mov_imm64(fn, kTmp, uint64_t(d.imm));
            uint32_t sf = sz == 8 ? 0x80000000u : 0;
            W(fn, (0x6A000000u | sf) | (uint32_t(kTmp) << 16) |
                      (uint32_t(rax) << 5) | 31u);
            continue;
        }
        if (!d.two_byte && (op == 0x98 || op == 0x99)) {
            if (op == 0x98) {  // cwde/cdqe
                if (d.rex_w) W(fn, 0x93407C00u | (uint32_t(rax) << 5) | rax);
                else if (d.operand16) {
                    W(fn, 0x93403C00u | (uint32_t(rax) << 5) | kTmp);
                    emit_merge_low(fn, rax, kTmp, 2);
                } else {
                    W(fn, 0x93407C00u | (uint32_t(rax) << 5) | rax);
                    W(fn, 0x2A0003E0u | (uint32_t(rax) << 16) | rax);
                }
            } else {  // cdq/cqo: rdx = sign of rax
                if (d.rex_w) W(fn, arm64_shift_imm(rdx, rax, 63, 2));
                else {
                    W(fn, 0x13003C00u | (31u << 16) | (31u << 10) |
                              (uint32_t(rax) << 5) | rdx);
                }
            }
            continue;
        }
        if (!d.two_byte && op >= 0x91 && op <= 0x97) {  // xchg rax,reg
            int host = guest_reg_host((op - 0x90) | ((d.rex & 1) ? 8 : 0));
            if (host < 0) { miss(fn, d); continue; }
            W(fn, arm64_mov_reg(kTmp, rax));
            if (d.operand16) {
                emit_merge_low(fn, rax, uint8_t(host), 2);
                emit_merge_low(fn, uint8_t(host), kTmp, 2);
            } else {
                W(fn, arm64_mov_reg(rax, uint8_t(host)));
                W(fn, arm64_mov_reg(uint8_t(host), kTmp));
                if (!d.rex_w) {
                    W(fn, 0x2A0003E0u | (uint32_t(rax) << 16) | rax);
                    W(fn, 0x2A0003E0u | (uint32_t(host) << 16) |
                              uint32_t(host));
                }
            }
            continue;
        }
        if (!d.two_byte && (op == 0x9C || op == 0x9D)) {  // pushf/popf
            if (op == 0x9C) {
                W(fn, 0xD53B4200u | kTmp);  // mrs x17, nzcv
                emit_add_imm_any(fn, rsp, rsp, -8, false, false, false);
                W(fn, arm64_str_imm(kTmp, rsp, 0));
            } else {
                W(fn, arm64_ldr_imm(kTmp, rsp, 0));
                emit_add_imm_any(fn, rsp, rsp, 8, false, false, false);
                W(fn, 0xD51B4200u | kTmp);  // msr nzcv, x17
            }
            continue;
        }
        if (d.two_byte && d.opcode2 == 0x31) {  // rdtsc
            W(fn, 0xD53BE040u | kTmp);  // mrs x17, cntvct_el0
            W(fn, 0x2A0003E0u | (uint32_t(kTmp) << 16) | rax);
            W(fn, arm64_shift_imm(rdx, kTmp, 32, 1));
            W(fn, 0x2A0003E0u | (uint32_t(rdx) << 16) | rdx);
            continue;
        }
        if (!d.has_modrm) { miss(fn, d); continue; }
        const bool reg_form = d.mod == 3;
        const int reg = guest_reg_host(d.reg_full);
        const int rm = guest_reg_host(d.rm_full);

        // lea
        if (op == 0x8D && !reg_form) {
            if (reg < 0 || !emit_address(fn, d, image_base,
                                         uint8_t(reg))) {
                miss(fn, d);
            } else if (!d.rex_w) {
                // 32-bit lea zero-extends
                W(fn, 0x2A0003E0u | (uint32_t(reg) << 16) |
                          uint32_t(reg));
            }
            continue;
        }
        // mov r/m <-> reg (88-8B), xchg 86/87
        if (op >= 0x86 && op <= 0x8B) {
            bool byte_op = (op & 1) == 0;
            int sz = operand_size(d, byte_op);
            bool load_form = op == 0x8A || op == 0x8B;
            bool xchg = op == 0x86 || op == 0x87;
            if (reg < 0) { miss(fn, d); continue; }
            if (reg_form) {
                if (rm < 0) { miss(fn, d); continue; }
                if (xchg) {
                    W(fn, arm64_mov_reg(kTmp, uint8_t(rm)));
                    if (sz == 8) {
                        W(fn, arm64_mov_reg(uint8_t(rm), uint8_t(reg)));
                        W(fn, arm64_mov_reg(uint8_t(reg), kTmp));
                    } else if (sz == 4) {
                        W(fn, 0x2A0003E0u | (uint32_t(reg) << 16) |
                                  uint32_t(rm));
                        W(fn, 0x2A0003E0u | (uint32_t(kTmp) << 16) |
                                  uint32_t(reg));
                    } else {
                        emit_merge_low(fn, uint8_t(rm), uint8_t(reg), sz);
                        emit_merge_low(fn, uint8_t(reg), kTmp, sz);
                    }
                } else {
                    int dst = load_form ? reg : rm;
                    int src = load_form ? rm : reg;
                    if (sz == 8) W(fn, arm64_mov_reg(uint8_t(dst),
                                                     uint8_t(src)));
                    else if (sz == 4)
                        W(fn, 0x2A0003E0u | (uint32_t(src) << 16) |
                                  uint32_t(dst));
                    else {
                        W(fn, arm64_mov_reg(kTmp, uint8_t(src)));
                        emit_merge_low(fn, uint8_t(dst), kTmp, sz);
                    }
                }
            } else {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                if (load_form) {
                    if (sz <= 2) {
                        emit_load(fn, kTmp, sz);
                        emit_merge_low(fn, uint8_t(reg), kTmp, sz);
                    } else emit_load(fn, uint8_t(reg), sz);
                } else if (xchg) {
                    emit_load(fn, kTmp, sz);
                    emit_store(fn, uint8_t(reg), sz);
                    if (sz <= 2) emit_merge_low(fn, uint8_t(reg), kTmp, sz);
                    else W(fn, arm64_mov_reg(uint8_t(reg), kTmp));
                } else {
                    emit_store(fn, uint8_t(reg), sz);
                }
            }
            continue;
        }
        // ALU block 00-3D
        if (op <= 0x3D && (op & 7) <= 5) {
            int alu = (op >> 3) & 7;
            int form = op & 7;
            bool byte_op = form == 0 || form == 2 || form == 4;
            int sz = operand_size(d, byte_op);
            if (alu == 2 || alu == 3) { miss(fn, d); continue; }
            if (form == 4 || form == 5) {  // accumulator, imm
                emit_mov_imm64(fn, kTmp, uint64_t(d.imm));
                if (!emit_alu(fn, alu, rax, rax, kTmp, sz))
                    miss(fn, d);
                continue;
            }
            bool load_form = form == 2 || form == 3;
            if (reg < 0) { miss(fn, d); continue; }
            if (reg_form) {
                if (rm < 0) { miss(fn, d); continue; }
                int dst = load_form ? reg : rm;
                int src = load_form ? rm : reg;
                if (sz <= 2 && alu != 7) {
                    // compute in temp, merge low bytes
                    if (!emit_alu(fn, alu, kTmp, uint8_t(dst),
                                  uint8_t(src), 4)) { miss(fn, d); continue; }
                    emit_merge_low(fn, uint8_t(dst), kTmp, sz);
                } else if (!emit_alu(fn, alu, uint8_t(dst),
                                     uint8_t(dst), uint8_t(src), sz)) {
                    miss(fn, d);
                }
            } else {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                emit_load(fn, kTmp, sz);
                if (load_form) {
                    if (sz <= 2 && alu != 7) {
                        emit_alu(fn, alu, kAddr, uint8_t(reg), kTmp, 4);
                        emit_merge_low(fn, uint8_t(reg), kAddr, sz);
                    } else {
                        emit_alu(fn, alu, uint8_t(reg), uint8_t(reg),
                                 kTmp, sz);
                    }
                } else {
                    emit_alu(fn, alu, kTmp, kTmp, uint8_t(reg), sz);
                    if (alu != 7) emit_store(fn, kTmp, sz);
                }
            }
            continue;
        }
        // test 84/85
        if (op == 0x84 || op == 0x85) {
            int sz = operand_size(d, op == 0x84);
            if (reg < 0) { miss(fn, d); continue; }
            int src;
            if (reg_form) src = rm;
            else {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                emit_load(fn, kTmp, sz);
                src = kTmp;
            }
            if (src < 0) { miss(fn, d); continue; }
            uint32_t sf = sz == 8 ? 0x80000000u : 0;
            W(fn, (0x6A000000u | sf) | (uint32_t(reg) << 16) |
                      (uint32_t(src) << 5) | 31u);
            continue;
        }
        // group imm 80/81/83
        if (op == 0x80 || op == 0x81 || op == 0x83) {
            int alu = d.reg;
            int sz = operand_size(d, op == 0x80);
            if (alu == 2 || alu == 3) { miss(fn, d); continue; }
            emit_mov_imm64(fn, kTmp, uint64_t(d.imm));
            if (reg_form) {
                if (rm < 0) { miss(fn, d); continue; }
                if (sz <= 2 && alu != 7) {
                    emit_alu(fn, alu, kAddr, uint8_t(rm), kTmp, 4);
                    emit_merge_low(fn, uint8_t(rm), kAddr, sz);
                } else {
                    emit_alu(fn, alu, uint8_t(rm), uint8_t(rm), kTmp, sz);
                }
            } else {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                // address in x16; imm was in x17, load value to x16
                // would clobber address: reload imm after load using
                // stack-free trick: value -> x17 is imm, so load to
                // a second scratch via mov imm to x16 after saving
                // address in... use v30 lane as spill.
                W(fn, 0x9E670000u | (uint32_t(kAddr) << 5) | kVTmp);
                emit_load(fn, kAddr, sz);
                emit_alu(fn, alu, kAddr, kAddr, kTmp, sz);
                if (alu != 7) {
                    W(fn, 0x9E660000u | (uint32_t(kVTmp) << 5) | kTmp);
                    // store from x16 to [x17]
                    uint32_t base = sz == 1 ? 0x39000000u
                                    : sz == 2 ? 0x79000000u
                                    : sz == 4 ? 0xB9000000u
                                              : 0xF9000000u;
                    W(fn, base | (uint32_t(kTmp) << 5) | kAddr);
                }
            }
            continue;
        }
        // mov imm to r/m C6/C7
        if (op == 0xC6 || op == 0xC7) {
            int sz = operand_size(d, op == 0xC6);
            emit_mov_imm64(fn, kTmp, uint64_t(d.imm));
            if (reg_form) {
                if (rm < 0) { miss(fn, d); continue; }
                if (sz == 8) W(fn, arm64_mov_reg(uint8_t(rm), kTmp));
                else if (sz == 4)
                    W(fn, 0x2A0003E0u | (uint32_t(kTmp) << 16) |
                              uint32_t(rm));
                else emit_merge_low(fn, uint8_t(rm), kTmp, sz);
            } else {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                emit_store(fn, kTmp, sz);
            }
            continue;
        }
        // shifts C0/C1 imm, D0/D1 by 1, D2/D3 by CL
        if (op == 0xC0 || op == 0xC1 || (op >= 0xD0 && op <= 0xD3)) {
            int sz = operand_size(d, op == 0xC0 || op == 0xD0 ||
                                        op == 0xD2);
            int sop = d.reg;  // 0 rol 1 ror 4 shl 5 shr 7 sar
            if (sop != 4 && sop != 5 && sop != 7 && sop != 1 && sop != 0) {
                miss(fn, d); continue;
            }
            int bits = sz * 8;
            auto shift_reg = [&](uint8_t r) {
                if (op == 0xD2 || op == 0xD3) {
                    uint32_t base = sop == 4 ? 0x9AC22000u
                                    : sop == 5 ? 0x9AC22400u
                                    : sop == 7 ? 0x9AC22800u
                                               : 0x9AC22C00u;
                    if (sz <= 4) base &= ~0x80000000u;
                    W(fn, base | (uint32_t(rcx) << 16) |
                              (uint32_t(r) << 5) | r);
                } else {
                    int amt = (op == 0xD0 || op == 0xD1)
                                  ? 1 : int(d.imm) & (bits - 1);
                    if (amt == 0) return;
                    if (sop == 0) {  // rol imm = ror bits-amt
                        uint32_t base = sz == 8 ? 0x93C00000u
                                                : 0x13800000u;
                        int ramt = (bits - amt) & (bits - 1);
                        W(fn, base | (uint32_t(r) << 16) |
                                  (uint32_t(ramt) << 10) |
                                  (uint32_t(r) << 5) | r);
                        return;
                    }
                    if (sop == 1) {  // ror imm via EXTR
                        uint32_t base = sz == 8 ? 0x93C00000u
                                                : 0x13800000u;
                        W(fn, base | (uint32_t(r) << 16) |
                                  (uint32_t(amt) << 10) |
                                  (uint32_t(r) << 5) | r);
                        return;
                    }
                    int aop = sop == 4 ? 0 : sop == 5 ? 1 : 2;
                    if (sz == 8) {
                        W(fn, arm64_shift_imm(r, r, amt, aop));
                    } else {
                        // 32-bit shift: UBFM/SBFM w form
                        uint32_t w;
                        if (aop == 0)
                            w = 0x53000000u |
                                (uint32_t((32 - amt) & 31) << 16) |
                                (uint32_t(31 - amt) << 10);
                        else if (aop == 1)
                            w = 0x53000000u | (uint32_t(amt) << 16) |
                                (31u << 10);
                        else
                            w = 0x13000000u | (uint32_t(amt) << 16) |
                                (31u << 10);
                        W(fn, w | (uint32_t(r) << 5) | r);
                    }
                }
            };
            if (reg_form) {
                if (rm < 0) { miss(fn, d); continue; }
                if (sz <= 2) {
                    W(fn, arm64_mov_reg(kTmp, uint8_t(rm)));
                    shift_reg(kTmp);
                    emit_merge_low(fn, uint8_t(rm), kTmp, sz);
                } else shift_reg(uint8_t(rm));
            } else {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                W(fn, 0x9E670000u | (uint32_t(kAddr) << 5) | kVTmp);
                emit_load(fn, kTmp, sz);
                shift_reg(kTmp);
                W(fn, 0x9E660000u | (uint32_t(kVTmp) << 5) | kAddr);
                emit_store(fn, kTmp, sz);
            }
            continue;
        }
        // imul imm 69/6B
        if (op == 0x69 || op == 0x6B) {
            int sz = operand_size(d, false);
            if (reg < 0) { miss(fn, d); continue; }
            int src;
            if (reg_form) src = rm;
            else {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                emit_load(fn, kTmp, sz, sz < 8);
                src = kTmp;
            }
            if (src < 0) { miss(fn, d); continue; }
            emit_mov_imm64(fn, kAddr, uint64_t(d.imm));
            uint32_t base = sz == 8 ? 0x9B007C00u : 0x1B007C00u;
            W(fn, base | (uint32_t(kAddr) << 16) |
                      (uint32_t(src) << 5) | uint32_t(reg));
            continue;
        }
        // movsxd 63
        if (op == 0x63) {
            if (reg < 0) { miss(fn, d); continue; }
            if (reg_form) {
                if (rm < 0) { miss(fn, d); continue; }
                W(fn, 0x93407C00u | (uint32_t(rm) << 5) | uint32_t(reg));
            } else {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                emit_load(fn, uint8_t(reg), 4, true);
            }
            continue;
        }
        // F6/F7 group
        if (op == 0xF6 || op == 0xF7) {
            int sz = operand_size(d, op == 0xF6);
            int src;
            bool mem = !reg_form;
            if (mem) {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                W(fn, 0x9E670000u | (uint32_t(kAddr) << 5) | kVTmp);
                emit_load(fn, kTmp, sz);
                src = kTmp;
            } else {
                if (rm < 0) { miss(fn, d); continue; }
                src = rm;
            }
            auto store_back = [&](uint8_t v) {
                if (!mem) return;
                W(fn, 0x9E660000u | (uint32_t(kVTmp) << 5) | kAddr);
                emit_store(fn, v, sz);
            };
            if (d.reg <= 1) {  // test imm
                emit_mov_imm64(fn, kAddr, uint64_t(d.imm));
                uint32_t sf = sz == 8 ? 0x80000000u : 0;
                W(fn, (0x6A000000u | sf) | (uint32_t(kAddr) << 16) |
                          (uint32_t(src) << 5) | 31u);
            } else if (d.reg == 2) {  // not
                uint32_t sf = sz == 8 ? 0x80000000u : 0;
                W(fn, (0x2A2003E0u | sf) | (uint32_t(src) << 16) |
                          kTmp);
                if (mem) store_back(kTmp);
                else if (sz <= 2) emit_merge_low(fn, uint8_t(src), kTmp, sz);
                else W(fn, arm64_mov_reg(uint8_t(src), kTmp));
            } else if (d.reg == 3) {  // neg
                uint32_t sf = sz == 8 ? 0x80000000u : 0;
                W(fn, (0x6B0003E0u | sf) | (uint32_t(src) << 16) | kTmp);
                if (mem) store_back(kTmp);
                else if (sz <= 2) emit_merge_low(fn, uint8_t(src), kTmp, sz);
                else W(fn, arm64_mov_reg(uint8_t(src), kTmp));
            } else if (d.reg == 4 || d.reg == 5) {  // mul / imul
                bool sign = d.reg == 5;
                if (sz == 8) {
                    W(fn, arm64_mov_reg(kAddr, rax));
                    W(fn, 0x9B007C00u | (uint32_t(src) << 16) |
                              (uint32_t(kAddr) << 5) | rax);
                    W(fn, (sign ? 0x9B407C00u : 0x9BC07C00u) |
                              (uint32_t(src) << 16) |
                              (uint32_t(kAddr) << 5) | rdx);
                } else if (sz == 4) {
                    uint32_t base = sign ? 0x9B207C00u : 0x9BA07C00u;
                    // smull/umull x17, wAX, wSrc
                    W(fn, base | (uint32_t(src) << 16) |
                              (uint32_t(rax) << 5) | kTmp);
                    W(fn, arm64_mov_reg(rax, kTmp));
                    W(fn, arm64_shift_imm(rdx, kTmp, 32, 1));
                    W(fn, 0x2A0003E0u | (uint32_t(rdx) << 16) | rdx);
                } else {
                    uint32_t base = 0x1B007C00u;
                    W(fn, base | (uint32_t(src) << 16) |
                              (uint32_t(rax) << 5) | kTmp);
                    emit_merge_low(fn, rax, kTmp, 2);
                }
            } else if (d.reg == 6 || d.reg == 7) {  // div/idiv
                bool sign = d.reg == 7;
                if (sz == 8) {
                    // 128/64: runtime helper via dispatch relocation
                    // cond -4 (udiv128) / -5 (sdiv128), args in
                    // guest regs per Win64-ish: rax:rdx / src in x16.
                    W(fn, arm64_mov_reg(kAddr, uint8_t(src)));
                    fn.relocations.push_back(
                        {fn.words.size(), 0, true, sign ? -5 : -4});
                    W(fn, arm64_branch(0, true));
                } else if (sz == 4) {
                    // dividend = rdx:eax -> x16; divisor src
                    W(fn, arm64_shift_imm(kAddr, rdx, 32, 0));
                    W(fn, 0xAA000000u | (uint32_t(rax) << 16) |
                              (uint32_t(kAddr) << 5) | kAddr);
                    uint32_t base = sign ? 0x9AC00C00u : 0x9AC00800u;
                    W(fn, base | (uint32_t(src) << 16) |
                              (uint32_t(kAddr) << 5) | kTmp);
                    // remainder = dividend - quot*divisor
                    W(fn, 0x9B008000u | (uint32_t(src) << 16) |
                              (uint32_t(kAddr) << 10) |
                              (uint32_t(kTmp) << 5) | rdx);
                    W(fn, 0x2A0003E0u | (uint32_t(kTmp) << 16) | rax);
                    W(fn, 0x2A0003E0u | (uint32_t(rdx) << 16) | rdx);
                } else {
                    // byte/word: AX / src -> AL quot, AH rem (approx
                    // for word: AX quot, DX rem)
                    uint32_t base = sign ? 0x1AC00C00u : 0x1AC00800u;
                    W(fn, base | (uint32_t(src) << 16) |
                              (uint32_t(rax) << 5) | kTmp);
                    W(fn, 0x1B008000u | (uint32_t(src) << 16) |
                              (uint32_t(rax) << 10) |
                              (uint32_t(kTmp) << 5) | kAddr);
                    if (sz == 1) {
                        emit_merge_low(fn, rax, kTmp, 1);
                        W(fn, arm64_shift_imm(kAddr, kAddr, 8, 0));
                        // merge AH: bfi rax, x16, #8, #8
                        W(fn, 0xB3600000u | (56u << 16) | (7u << 10) |
                                  (uint32_t(kAddr) << 5) | rax);
                    } else {
                        emit_merge_low(fn, rax, kTmp, 2);
                        emit_merge_low(fn, rdx, kAddr, 2);
                    }
                }
            } else {
                miss(fn, d);
            }
            continue;
        }
        // FF group / 8F pop
        if (op == 0xFF || op == 0x8F) {
            if (op == 0xFF && (d.reg == 0 || d.reg == 1)) {  // inc/dec
                int sz = operand_size(d, false);
                bool dec = d.reg == 1;
                if (reg_form) {
                    if (rm < 0) { miss(fn, d); continue; }
                    if (sz <= 2) {
                        emit_add_imm_any(fn, kTmp, uint8_t(rm), 1, dec,
                                         false, true);
                        emit_merge_low(fn, uint8_t(rm), kTmp, sz);
                    } else {
                        emit_add_imm_any(fn, uint8_t(rm), uint8_t(rm), 1,
                                         dec, false, sz == 4);
                    }
                } else {
                    if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                    W(fn, 0x9E670000u | (uint32_t(kAddr) << 5) | kVTmp);
                    emit_load(fn, kTmp, sz);
                    emit_add_imm_any(fn, kTmp, kTmp, 1, dec, false,
                                     sz <= 4);
                    W(fn, 0x9E660000u | (uint32_t(kVTmp) << 5) | kAddr);
                    emit_store(fn, kTmp, sz);
                }
                continue;
            }
            if (op == 0xFF && d.reg == 6) {  // push r/m64
                if (reg_form) {
                    if (rm < 0) { miss(fn, d); continue; }
                    emit_add_imm_any(fn, rsp, rsp, -8, false, false,
                                     false);
                    W(fn, arm64_str_imm(uint8_t(rm), rsp, 0));
                } else {
                    if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                    emit_load(fn, kTmp, 8);
                    emit_add_imm_any(fn, rsp, rsp, -8, false, false,
                                     false);
                    W(fn, arm64_str_imm(kTmp, rsp, 0));
                }
                continue;
            }
            if (op == 0x8F && d.reg == 0) {  // pop r/m64
                W(fn, arm64_ldr_imm(kTmp, rsp, 0));
                emit_add_imm_any(fn, rsp, rsp, 8, false, false, false);
                if (reg_form) {
                    if (rm < 0) { miss(fn, d); continue; }
                    W(fn, arm64_mov_reg(uint8_t(rm), kTmp));
                } else {
                    if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                    emit_store(fn, kTmp, 8);
                }
                continue;
            }
            if (op == 0xFF && (d.reg == 2 || d.reg == 4)) {
                // Indirect dispatch: target guest VA in x16, resolver
                // (relocation cond -2 call / -3 jmp) returns host
                // entry in x16 preserving guest regs, then blr/br.
                bool call = d.reg == 2;
                if (reg_form) {
                    if (rm < 0) { miss(fn, d); continue; }
                    W(fn, arm64_mov_reg(kAddr, uint8_t(rm)));
                } else {
                    if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                    emit_load(fn, kAddr, 8);
                }
                if (call)
                    emit_add_imm_any(fn, rsp, rsp, -8, false, false,
                                     false);
                fn.relocations.push_back(
                    {fn.words.size(), 0, true, call ? -2 : -3});
                W(fn, arm64_branch(0, true));  // bl resolver
                W(fn, call ? 0xD63F0200u : 0xD61F0200u);  // blr/br x16
                continue;
            }
            miss(fn, d);
            continue;
        }
        // FE inc/dec byte
        if (op == 0xFE && (d.reg == 0 || d.reg == 1)) {
            bool dec = d.reg == 1;
            if (reg_form) {
                if (rm < 0) { miss(fn, d); continue; }
                emit_add_imm_any(fn, kTmp, uint8_t(rm), 1, dec, false,
                                 true);
                emit_merge_low(fn, uint8_t(rm), kTmp, 1);
            } else {
                if (!emit_address(fn, d, image_base)) { miss(fn, d); continue; }
                W(fn, 0x9E670000u | (uint32_t(kAddr) << 5) | kVTmp);
                emit_load(fn, kTmp, 1);
                emit_add_imm_any(fn, kTmp, kTmp, 1, dec, false, true);
                W(fn, 0x9E660000u | (uint32_t(kVTmp) << 5) | kAddr);
                emit_store(fn, kTmp, 1);
            }
            continue;
        }
        miss(fn, d);
    }
    return fn;
}

}  // namespace rottr::aot
