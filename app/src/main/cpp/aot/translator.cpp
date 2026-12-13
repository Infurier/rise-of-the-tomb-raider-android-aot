#include "translator.h"

namespace rottr::aot {

uint32_t arm64_nop() { return 0xD503201Fu; }
uint32_t arm64_ret() { return 0xD65F03C0u; }
uint32_t arm64_brk() { return 0xD4200000u; }  // brk #0

uint32_t arm64_mov_reg(uint8_t rd, uint8_t rn) {
    return 0xAA0003E0u | (uint32_t(rn) << 16) | rd;  // orr rd, xzr, rn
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
// op: 0=and 1=orr 2=eor 3=ands (test)
uint32_t arm64_logic_reg(uint8_t rd, uint8_t rn, uint8_t rm, int op) {
    static const uint32_t kBase[4] = {0x8A000000u, 0xAA000000u,
                                      0xCA000000u, 0xEA000000u};
    return kBase[op & 3] | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | rd;
}
// op: 0=lsl 1=lsr 2=asr (UBFM/SBFM aliases)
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
    // RAX RCX RDX RBX RSP RBP RSI RDI R8 R9 R10 R11
    static const int kMap[16] = {19, 20, 21, 22, 23, 24, 25, 26,
                                 27, 28, 9,  10, -1, -1, -1, -1};
    return (guest_reg >= 0 && guest_reg < 16) ? kMap[guest_reg] : -1;
}

namespace {

void emit_mov_imm64(TranslatedFunction& fn, uint8_t rd, uint64_t v) {
    fn.words.push_back(arm64_movz(rd, uint16_t(v), 0));
    if (v >> 16) fn.words.push_back(arm64_movk(rd, uint16_t(v >> 16), 16));
    if (v >> 32) fn.words.push_back(arm64_movk(rd, uint16_t(v >> 32), 32));
    if (v >> 48) fn.words.push_back(arm64_movk(rd, uint16_t(v >> 48), 48));
}

void miss(TranslatedFunction& fn, const Decoded& d) {
    fn.misses.push_back({d.rva, d.opcode, d.opcode2});
    fn.words.push_back(arm64_brk());
}

}  // namespace

TranslatedFunction translate_function(const uint8_t* bytes, size_t size,
                                      uint32_t guest_rva,
                                      uint64_t image_base) {
    TranslatedFunction fn;
    fn.guest_rva = guest_rva;
    const int rsp = guest_reg_host(4);  // x23
    size_t i = 0;
    while (i < size) {
        Decoded d;
        if (!decode_one(bytes + i, size - i, guest_rva + uint32_t(i), d)) {
            miss(fn, d);
            break;
        }
        ++fn.guest_instructions;
        i += d.length;
        const uint8_t op = d.opcode;
        if (d.kind == InsnKind::kNop || d.kind == InsnKind::kInt3) {
            fn.words.push_back(arm64_nop());
        } else if (d.kind == InsnKind::kRet && op == 0xC3) {
            fn.words.push_back(arm64_ret());
        } else if (!d.two_byte && op >= 0x50 && op <= 0x57) {  // push reg
            int host = guest_reg_host((op - 0x50) | ((d.rex & 1) ? 8 : 0));
            if (host < 0) miss(fn, d);
            else fn.words.push_back(
                arm64_str_pre(uint8_t(host), uint8_t(rsp), -16));
        } else if (!d.two_byte && op >= 0x58 && op <= 0x5F) {  // pop reg
            int host = guest_reg_host((op - 0x58) | ((d.rex & 1) ? 8 : 0));
            if (host < 0) miss(fn, d);
            else fn.words.push_back(
                arm64_ldr_post(uint8_t(host), uint8_t(rsp), 16));
        } else if (!d.two_byte && (op == 0x89 || op == 0x8B) &&
                   d.has_modrm && d.mod == 3 && d.rex_w) {  // mov r64,r64
            int src = guest_reg_host(op == 0x89 ? d.reg_full : d.rm_full);
            int dst = guest_reg_host(op == 0x89 ? d.rm_full : d.reg_full);
            if (src < 0 || dst < 0) miss(fn, d);
            else fn.words.push_back(
                arm64_mov_reg(uint8_t(dst), uint8_t(src)));
        } else if (!d.two_byte && op >= 0xB8 && op <= 0xBF && d.rex_w) {
            int dst = guest_reg_host((op - 0xB8) | ((d.rex & 1) ? 8 : 0));
            if (dst < 0) miss(fn, d);
            else emit_mov_imm64(fn, uint8_t(dst), d.imm64);
        } else if (!d.two_byte && (op == 0x31 || op == 0x33) &&
                   d.has_modrm && d.mod == 3 &&
                   d.reg_full == d.rm_full) {  // xor reg,reg = zero
            int dst = guest_reg_host(d.rm_full);
            if (dst < 0) miss(fn, d);
            else fn.words.push_back(arm64_movz(uint8_t(dst), 0, 0));
        } else if (!d.two_byte && (op == 0x83 || op == 0x81) &&
                   d.has_modrm && d.mod == 3 &&
                   (d.reg == 0 || d.reg == 5)) {  // add/sub reg, imm
            int dst = guest_reg_host(d.rm_full);
            bool sub = d.reg == 5;
            int64_t imm = d.imm;
            if (dst < 0 || imm < 0 || imm > 0xFFF) {
                miss(fn, d);  // negative/large imm: later pass
            } else {
                fn.words.push_back(arm64_add_imm(uint8_t(dst),
                                                 uint8_t(dst),
                                                 uint16_t(imm), sub));
            }
        } else if (!d.two_byte && op == 0x8D && d.has_rip_target &&
                   d.rex_w) {  // lea r64, [rip+disp]
            int dst = guest_reg_host(d.reg_full);
            if (dst < 0) miss(fn, d);
            else emit_mov_imm64(fn, uint8_t(dst),
                                image_base + d.rip_target);

        } else if (!d.two_byte && d.has_modrm && d.mod == 3 && d.rex_w &&
                   (op == 0x01 || op == 0x03 || op == 0x29 || op == 0x2B ||
                    op == 0x39 || op == 0x3B || op == 0x85 || op == 0x21 ||
                    op == 0x09 || op == 0x31)) {
            // add/sub/cmp/test/and/or/xor r64, r64
            bool load_form = (op & 2) != 0 && op != 0x85;  // 03/2B/3B
            int dst = guest_reg_host(load_form ? d.reg_full : d.rm_full);
            int src = guest_reg_host(load_form ? d.rm_full : d.reg_full);
            if (dst < 0 || src < 0) {
                miss(fn, d);
            } else if (op == 0x01 || op == 0x03) {
                fn.words.push_back(arm64_add_reg(uint8_t(dst),
                                                 uint8_t(dst),
                                                 uint8_t(src), false));
            } else if (op == 0x29 || op == 0x2B) {
                fn.words.push_back(arm64_add_reg(uint8_t(dst),
                                                 uint8_t(dst),
                                                 uint8_t(src), true));
            } else if (op == 0x39 || op == 0x3B) {  // cmp -> subs xzr
                fn.words.push_back(arm64_add_reg(31, uint8_t(dst),
                                                 uint8_t(src), true));
            } else if (op == 0x85) {                // test -> ands xzr
                fn.words.push_back(arm64_logic_reg(31, uint8_t(dst),
                                                   uint8_t(src), 3));
            } else if (op == 0x21) {
                fn.words.push_back(arm64_logic_reg(uint8_t(dst),
                                                   uint8_t(dst),
                                                   uint8_t(src), 0));
            } else if (op == 0x09) {
                fn.words.push_back(arm64_logic_reg(uint8_t(dst),
                                                   uint8_t(dst),
                                                   uint8_t(src), 1));
            } else {  // 0x31 xor (non-zeroing form; zeroing handled above)
                fn.words.push_back(arm64_logic_reg(uint8_t(dst),
                                                   uint8_t(dst),
                                                   uint8_t(src), 2));
            }
        } else if (!d.two_byte && (op == 0x83 || op == 0x81) &&
                   d.has_modrm && d.mod == 3 && d.reg == 7 &&
                   d.imm >= 0 && d.imm <= 0xFFF) {  // cmp reg, imm
            int dst = guest_reg_host(d.rm_full);
            if (dst < 0) miss(fn, d);
            else fn.words.push_back(0xF1000000u |
                                    (uint32_t(d.imm) << 10) |
                                    (uint32_t(dst) << 5) | 31u);
        } else if (!d.two_byte && op == 0xC1 && d.has_modrm &&
                   d.mod == 3 && d.rex_w &&
                   (d.reg == 4 || d.reg == 5 || d.reg == 7) &&
                   d.imm >= 0 && d.imm < 64) {  // shl/shr/sar reg, imm8
            int dst = guest_reg_host(d.rm_full);
            int sop = d.reg == 4 ? 0 : (d.reg == 5 ? 1 : 2);
            if (dst < 0) miss(fn, d);
            else fn.words.push_back(arm64_shift_imm(
                     uint8_t(dst), uint8_t(dst), int(d.imm), sop));
        } else if (!d.two_byte && op == 0xFF && d.has_modrm &&
                   d.mod == 3 && (d.reg == 0 || d.reg == 1)) {  // inc/dec
            int dst = guest_reg_host(d.rm_full);
            if (dst < 0) miss(fn, d);
            else fn.words.push_back(arm64_add_imm(uint8_t(dst),
                                                  uint8_t(dst), 1,
                                                  d.reg == 1));
        } else if (!d.two_byte && (op == 0x8B || op == 0x89) &&
                   d.has_modrm && d.mod != 3 && d.rex_w && !d.has_sib &&
                   !d.has_rip_target) {  // mov r64,[reg+disp] / store
            int base = guest_reg_host(d.rm_full);
            int reg = guest_reg_host(d.reg_full);
            int32_t disp = d.has_disp ? d.disp : 0;
            if (base < 0 || reg < 0 || disp < 0 || disp % 8 != 0 ||
                disp > 32760) {
                miss(fn, d);
            } else if (op == 0x8B) {
                fn.words.push_back(arm64_ldr_imm(uint8_t(reg),
                                                 uint8_t(base),
                                                 uint16_t(disp)));
            } else {
                fn.words.push_back(arm64_str_imm(uint8_t(reg),
                                                 uint8_t(base),
                                                 uint16_t(disp)));
            }
        } else if (!d.two_byte && op == 0x8D && d.has_modrm &&
                   d.mod != 3 && !d.has_sib && !d.has_rip_target &&
                   d.rex_w) {  // lea r64, [reg+disp]
            int base = guest_reg_host(d.rm_full);
            int dst = guest_reg_host(d.reg_full);
            int32_t disp = d.has_disp ? d.disp : 0;
            if (base < 0 || dst < 0 || disp < 0 || disp > 0xFFF) {
                miss(fn, d);
            } else {
                fn.words.push_back(arm64_add_imm(uint8_t(dst),
                                                 uint8_t(base),
                                                 uint16_t(disp), false));
            }
        } else if (d.two_byte && d.has_modrm && d.mod == 3 &&
                   (d.opcode2 == 0xB6 || d.opcode2 == 0xB7 ||
                    d.opcode2 == 0xBE || d.opcode2 == 0xBF)) {
            // movzx/movsx r64, r8/r16 -> uxtb/uxth/sxtb/sxth
            int dst = guest_reg_host(d.reg_full);
            int src = guest_reg_host(d.rm_full);
            uint32_t base = (d.opcode2 == 0xB6) ? 0xD3401C00u
                          : (d.opcode2 == 0xB7) ? 0xD3403C00u
                          : (d.opcode2 == 0xBE) ? 0x93401C00u
                                                : 0x93403C00u;
            if (dst < 0 || src < 0) miss(fn, d);
            else fn.words.push_back(base | (uint32_t(src) << 5) |
                                    uint32_t(dst));
        } else if (d.kind == InsnKind::kJmpCond) {
            // x86 cc -> ARM64 cond (CF polarity already accounted:
            // JB=LO, JAE=HS). Parity (A/B) has no ARM64 PF: miss.
            static const int kCond[16] = {6, 7, 3, 2, 0, 1, 9, 8,
                                          4, 5, -1, -1, 11, 10, 13, 12};
            int cc = d.two_byte ? (d.opcode2 & 0xF)
                     : (op >= 0x70 && op <= 0x7F) ? (op & 0xF) : -1;
            if (cc < 0 || kCond[cc] < 0) {
                miss(fn, d);  // loop/jcxz/parity
            } else {
                fn.relocations.push_back(
                    {fn.words.size(), d.branch_target, false, kCond[cc]});
                fn.words.push_back(0x54000000u | uint32_t(kCond[cc]));
            }
        } else if (d.kind == InsnKind::kCallDirect ||
                   d.kind == InsnKind::kJmpDirect) {
            bool link = d.kind == InsnKind::kCallDirect;
            fn.relocations.push_back(
                {fn.words.size(), d.branch_target, link});
            fn.words.push_back(arm64_branch(0, link));  // patched later
        } else {
            miss(fn, d);
        }
    }
    return fn;
}

}  // namespace rottr::aot
