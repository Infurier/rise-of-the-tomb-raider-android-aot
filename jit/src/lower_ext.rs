#![allow(deprecated)]
//! Extended post-prefix x86-64 instruction lowering (SSE/SSE2/SSSE3/SSE4.1 packed FP & int,
//! double-precision shifts, rotate-through-carry, string ops, flag ops, x87 fallback).

use crate::lower::{mf_trusted, xmm_index, Lowerer};
use crate::memory::HelperId;
use cranelift_codegen::ir::condcodes::{FloatCC, IntCC};
use cranelift_codegen::ir::types;
use cranelift_codegen::ir::{InstBuilder, MachMemFlags, Value};
use iced_x86::{Instruction, Mnemonic, OpKind, Register};

impl<'a, 'b> Lowerer<'a, 'b> {
    /// Load a 128-bit XMM operand into two `i64` values `(lo, hi)`.
    pub(crate) fn load_xmm_pair(&mut self, ins: &Instruction, op: u32) -> (Value, Value) {
        let v = self.load_xmm_v128(ins, op, types::I64X2);
        (self.b.ins().extractlane(v, 0), self.b.ins().extractlane(v, 1))
    }

    /// Load a 128-bit XMM operand into 4 `f32` lanes.
    fn load_xmm_f32x4(&mut self, ins: &Instruction, op: u32) -> [Value; 4] {
        let v = self.load_xmm_v128(ins, op, types::F32X4);
        core::array::from_fn(|i| self.b.ins().extractlane(v, i as u8))
    }

    /// Load a 128-bit XMM operand into 2 `f64` lanes.
    fn load_xmm_f64x2(&mut self, ins: &Instruction, op: u32) -> [Value; 2] {
        let v = self.load_xmm_v128(ins, op, types::F64X2);
        [self.b.ins().extractlane(v, 0), self.b.ins().extractlane(v, 1)]
    }

    /// Load an integer lane vector of `lanes` elements of `lane_sz` bytes (`1, 2, 4, 8`) from `op`.
    /// Reads only `lanes * lane_sz` bytes for memory operands (safe for sub-128-bit PMOVZX/SX).
    fn load_xmm_lanes(&mut self, ins: &Instruction, op: u32, lane_ty: types::Type, lane_sz: i32, lanes: usize) -> Vec<Value> {
        if ins.op_kind(op) == OpKind::Register {
            let vty = match lane_sz {
                1 => types::I8X16,
                2 => types::I16X8,
                4 => types::I32X4,
                _ => types::I64X2,
            };
            let v = self.read_xmm(xmm_index(ins.op_register(op)).unwrap(), vty);
            (0..lanes).map(|i| self.b.ins().extractlane(v, i as u8)).collect()
        } else if self.identity_mem && (lanes * (lane_sz as usize)) == 16 {
            let vty = match lane_sz {
                1 => types::I8X16,
                2 => types::I16X8,
                4 => types::I32X4,
                _ => types::I64X2,
            };
            let v = self.load_xmm_v128(ins, op, vty);
            (0..lanes).map(|i| self.b.ins().extractlane(v, i as u8)).collect()
        } else {
            let a = self.effective_addr(ins);
            (0..lanes)
                .map(|i| {
                    let la = if i == 0 { a } else { self.b.ins().iadd_imm(a, (i as i64) * (lane_sz as i64)) };
                    let raw = self.mem_load(la, lane_sz as u32);
                    if lane_ty == types::I64 { raw } else { self.b.ins().ireduce(lane_ty, raw) }
                })
                .collect()
        }
    }

    fn x86_fcmp_cc(pred: u8) -> FloatCC {
        match pred & 7 {
            0 => FloatCC::Equal,
            1 => FloatCC::LessThan,
            2 => FloatCC::LessThanOrEqual,
            3 => FloatCC::Unordered,
            4 => FloatCC::NotEqual,
            5 => FloatCC::UnorderedOrGreaterThanOrEqual,
            6 => FloatCC::UnorderedOrGreaterThan,
            _ => FloatCC::Ordered,
        }
    }

    /// Emit x86 SSE/SSE2 packed `cmpps`/`cmppd` predicate (imm8 & 7) using only universally
    /// lowered Cranelift vector `fcmp` conditions (`Equal`, `LessThan`, `LessThanOrEqual`)
    /// so ARM64 NEON ISLE never hits unimplemented `vec_cmp` rules on `UNORD`/`NLT`/`NLE`/`ORD`.
    fn emit_x86_vfcmp(&mut self, a: Value, b: Value, pred: u8) -> Value {
        match pred & 7 {
            0 => self.b.ins().fcmp(FloatCC::Equal, a, b),
            1 => self.b.ins().fcmp(FloatCC::LessThan, a, b),
            2 => self.b.ins().fcmp(FloatCC::LessThanOrEqual, a, b),
            3 => {
                // UNORD: !(a == a && b == b)
                let oa = self.b.ins().fcmp(FloatCC::Equal, a, a);
                let ob = self.b.ins().fcmp(FloatCC::Equal, b, b);
                let ord = self.b.ins().band(oa, ob);
                self.b.ins().bnot(ord)
            }
            4 => {
                // NEQ (unordered-or-not-equal): !(a == b)
                let eq = self.b.ins().fcmp(FloatCC::Equal, a, b);
                self.b.ins().bnot(eq)
            }
            5 => {
                // NLT (unordered-or-ge): !(a < b)
                let lt = self.b.ins().fcmp(FloatCC::LessThan, a, b);
                self.b.ins().bnot(lt)
            }
            6 => {
                // NLE (unordered-or-gt): !(a <= b)
                let le = self.b.ins().fcmp(FloatCC::LessThanOrEqual, a, b);
                self.b.ins().bnot(le)
            }
            _ => {
                // ORD: (a == a) & (b == b)
                let oa = self.b.ins().fcmp(FloatCC::Equal, a, a);
                let ob = self.b.ins().fcmp(FloatCC::Equal, b, b);
                self.b.ins().band(oa, ob)
            }
        }
    }

    /// Emit x86 SSE/SSE2 `cmpss/cmpsd` predicate (imm8 & 7), returning all-1s or 0s scalar mask.
    fn emit_x86_fcmp_mask(&mut self, a: Value, b: Value, pred: u8, mask_ty: types::Type) -> Value {
        let cond = self.b.ins().fcmp(Self::x86_fcmp_cc(pred), a, b);
        let all1 = self.b.ins().iconst(mask_ty, -1);
        let zero = self.b.ins().iconst(mask_ty, 0);
        self.b.ins().select(cond, all1, zero)
    }

    /// Emit rounding (`roundss`/`roundsd`/`roundps`/`roundpd`) for imm8[1:0].
    fn emit_x86_fround(&mut self, v: Value, imm: u8) -> Value {
        match imm & 3 {
            0 => self.b.ins().nearest(v),
            1 => self.b.ins().floor(v),
            2 => self.b.ins().ceil(v),
            _ => self.b.ins().trunc(v),
        }
    }

    /// Lower extended post-prefix instructions.
    /// Returns `Ok(Some(terminated))` if handled, `Ok(None)` if not recognized.
    pub(crate) fn lower_ext_insn(&mut self, ins: &Instruction) -> Result<Option<bool>, String> {
        let m = ins.mnemonic();
        let pc = ins.ip();
        let next_pc = ins.next_ip();
        let mf = mf_trusted();

        match m {
            // ----------------------------------------------------------------
            // Flag / control / misc instructions
            // ----------------------------------------------------------------
            Mnemonic::Clc => {
                let z = self.b.ins().iconst(types::I8, 0);
                self.b.def_var(self.cf, z);
                return Ok(Some(false));
            }
            Mnemonic::Stc => {
                let o = self.b.ins().iconst(types::I8, 1);
                self.b.def_var(self.cf, o);
                return Ok(Some(false));
            }
            Mnemonic::Cmc => {
                let c = self.b.use_var(self.cf);
                let nc = self.b.ins().bxor_imm(c, 1);
                self.b.def_var(self.cf, nc);
                return Ok(Some(false));
            }
            Mnemonic::Lahf => {
                // AH <- SF:ZF:0:AF:0:PF:1:CF
                let mut ah = self.b.ins().iconst(types::I64, 2);
                for (var, sh) in [(self.cf, 0i64), (self.pf, 2), (self.af, 4), (self.zf, 6), (self.sf, 7)] {
                    let b = self.b.use_var(var);
                    let e = self.b.ins().uextend(types::I64, b);
                    let s = if sh == 0 { e } else { self.b.ins().ishl_imm(e, sh) };
                    ah = self.b.ins().bor(ah, s);
                }
                self.write_gpr(Register::AH, ah);
                return Ok(Some(false));
            }
            Mnemonic::Sahf => {
                let ah = self.read_gpr(Register::AH);
                for (var, mask) in [(self.cf, 1i64), (self.pf, 4), (self.af, 16), (self.zf, 64), (self.sf, 128)] {
                    let m_v = self.and_imm(ah, mask as u64);
                    let bit = self.b.ins().icmp_imm(IntCC::NotEqual, m_v, 0);
                    self.b.def_var(var, bit);
                }
                return Ok(Some(false));
            }
            Mnemonic::Leave => {
                let rbp = self.b.use_var(self.regs[5]);
                let new_rbp = self.mem_load(rbp, 8);
                let new_rsp = self.b.ins().iadd_imm(rbp, 8);
                self.b.def_var(self.regs[5], new_rbp);
                self.b.def_var(self.regs[4], new_rsp);
                return Ok(Some(false));
            }
            Mnemonic::Xlatb => {
                let rbx = self.b.use_var(self.regs[3]);
                let al = self.read_gpr(Register::AL);
                let addr = self.b.ins().iadd(rbx, al);
                let v = self.mem_load(addr, 1);
                self.write_gpr(Register::AL, v);
                return Ok(Some(false));
            }
            Mnemonic::Jrcxz | Mnemonic::Jecxz => {
                let target = ins.near_branch_target();
                let rcx = if m == Mnemonic::Jecxz {
                    self.read_gpr(Register::ECX)
                } else {
                    self.b.use_var(self.regs[1])
                };
                let taken = self.b.ins().icmp_imm(IntCC::Equal, rcx, 0);
                self.emit_cond_branch(taken, target, next_pc, pc);
                return Ok(Some(true));
            }
            Mnemonic::Loop | Mnemonic::Loope | Mnemonic::Loopne => {
                let target = ins.near_branch_target();
                let rcx = self.b.use_var(self.regs[1]);
                let nrcx = self.b.ins().iadd_imm(rcx, -1);
                self.b.def_var(self.regs[1], nrcx);
                let nz = self.b.ins().icmp_imm(IntCC::NotEqual, nrcx, 0);
                let taken = match m {
                    Mnemonic::Loop => nz,
                    Mnemonic::Loope => {
                        let z = self.b.use_var(self.zf);
                        self.b.ins().band(nz, z)
                    }
                    Mnemonic::Loopne => {
                        let z = self.b.use_var(self.zf);
                        let z0 = self.b.ins().icmp_imm(IntCC::Equal, z, 0);
                        self.b.ins().band(nz, z0)
                    }
                    _ => unreachable!(),
                };
                self.emit_cond_branch(taken, target, next_pc, pc);
                return Ok(Some(true));
            }
            Mnemonic::Wait | Mnemonic::Clflush | Mnemonic::Clflushopt
            | Mnemonic::Bndstx | Mnemonic::Bndldx | Mnemonic::Bndmov
            | Mnemonic::Bndmk | Mnemonic::Bndcl | Mnemonic::Bndcu | Mnemonic::Bndcn => {
                return Ok(Some(false));
            }
            Mnemonic::Fxsave | Mnemonic::Xsave => {
                // Save MXCSR and XMM0..15 in standard 512-byte FXSAVE layout.
                let base = self.effective_addr(ins);
                let mx = self.b.ins().load(types::I32, mf, self.cpu, 500);
                let mx64 = self.b.ins().uextend(types::I64, mx);
                let a24 = self.b.ins().iadd_imm(base, 24);
                self.mem_store(a24, mx64, 4);
                for i in 0..16i64 {
                    let v = self.read_xmm(i as usize, types::I64X2);
                    let a0 = self.b.ins().iadd_imm(base, 160 + i * 16);
                    self.store_xmm_mem(a0, v);
                }
                return Ok(Some(false));
            }
            Mnemonic::Fxrstor | Mnemonic::Xrstor => {
                let base = self.effective_addr(ins);
                let a24 = self.b.ins().iadd_imm(base, 24);
                let mx64 = self.mem_load(a24, 4);
                let mx32 = self.b.ins().ireduce(types::I32, mx64);
                self.b.ins().store(mf, mx32, self.cpu, 500);
                for i in 0..16i64 {
                    let a0 = self.b.ins().iadd_imm(base, 160 + i * 16);
                    let v = if self.identity_mem {
                        self.b.ins().load(types::I8X16, MachMemFlags::new(), a0, 0)
                    } else {
                        let a8 = self.b.ins().iadd_imm(base, 168 + i * 16);
                        let lo = self.mem_load(a0, 8);
                        let hi = self.mem_load(a8, 8);
                        let v0 = self.b.ins().scalar_to_vector(types::I64X2, lo);
                        self.b.ins().insertlane(v0, hi, 1)
                    };
                    self.write_xmm(i as usize, v);
                }
                return Ok(Some(false));
            }

            // ----------------------------------------------------------------
            // Double-precision shifts (SHLD / SHRD) & Rotate-through-carry (RCL / RCR)
            // ----------------------------------------------------------------
            Mnemonic::Shld | Mnemonic::Shrd => {
                let w = self.op_size(ins, 0);
                let bits = (w * 8) as i64;
                let mask_c = if w == 8 { 63u64 } else { 31u64 };
                let dst_raw = self.read_op(ins, 0, w);
                let dst = self.mask_width(dst_raw, w);
                let src_raw = self.read_op(ins, 1, w);
                let src = self.mask_width(src_raw, w);
                let cnt_raw = if ins.op_kind(2) == OpKind::Immediate8 {
                    self.b.ins().iconst(types::I64, ins.immediate8() as i64)
                } else {
                    self.read_gpr(Register::CL)
                };
                let cnt = self.and_imm(cnt_raw, mask_c);
                let cnt_eff = if w == 2 {
                    // For 16-bit, count mod 32; keep simple & sound for cnt < 16
                    self.and_imm(cnt, 15)
                } else {
                    cnt
                };
                let bits_v = self.b.ins().iconst(types::I64, bits);
                let inv = self.b.ins().isub(bits_v, cnt_eff);
                let res_raw = if m == Mnemonic::Shld {
                    let lo = self.b.ins().ishl(dst, cnt_eff);
                    let hi = self.b.ins().ushr(src, inv);
                    let comb = self.b.ins().bor(lo, hi);
                    self.mask_width(comb, w)
                } else {
                    let lo = self.b.ins().ushr(dst, cnt_eff);
                    let hi = self.b.ins().ishl(src, inv);
                    let comb = self.b.ins().bor(lo, hi);
                    self.mask_width(comb, w)
                };
                let is_zero = self.b.ins().icmp_imm(IntCC::Equal, cnt_eff, 0);
                let final_res = self.b.ins().select(is_zero, dst, res_raw);
                self.write_op(ins, 0, final_res, w);
                // Update ZF/SF/PF/CF when count != 0
                let old_cf = self.b.use_var(self.cf);
                let new_cf64 = if m == Mnemonic::Shld {
                    let s = self.b.ins().ushr(dst, inv);
                    self.and_imm(s, 1)
                } else {
                    let cm1 = self.b.ins().iadd_imm(cnt_eff, -1);
                    let s = self.b.ins().ushr(dst, cm1);
                    self.and_imm(s, 1)
                };
                let new_cf = self.b.ins().ireduce(types::I8, new_cf64);
                let cf_v = self.b.ins().select(is_zero, old_cf, new_cf);
                self.b.def_var(self.cf, cf_v);
                let zf_new = self.b.ins().icmp_imm(IntCC::Equal, final_res, 0);
                let old_zf = self.b.use_var(self.zf);
                let zf_v = self.b.ins().select(is_zero, old_zf, zf_new);
                self.b.def_var(self.zf, zf_v);
                let sb = self.b.ins().ushr_imm(final_res, bits - 1);
                let sf_new = self.b.ins().ireduce(types::I8, sb);
                let old_sf = self.b.use_var(self.sf);
                let sf_v = self.b.ins().select(is_zero, old_sf, sf_new);
                self.b.def_var(self.sf, sf_v);
                return Ok(Some(false));
            }
            Mnemonic::Rcl | Mnemonic::Rcr => {
                // Rotate through carry (width 1/2/4/8): exact for count 1..bits.
                let w = self.op_size(ins, 0);
                let bits = (w * 8) as i64;
                let a_raw = self.read_op(ins, 0, w);
                let a = self.mask_width(a_raw, w);
                let cnt_raw = if ins.op_count() == 1 {
                    self.b.ins().iconst(types::I64, 1)
                } else if ins.op_kind(1) == OpKind::Immediate8 {
                    self.b.ins().iconst(types::I64, ins.immediate8() as i64)
                } else {
                    self.read_gpr(Register::CL)
                };
                let mask_c = if w == 8 { 63u64 } else { 31u64 };
                let cnt = self.and_imm(cnt_raw, mask_c);
                let modulus = self.b.ins().iconst(types::I64, bits + 1);
                let c_mod = self.b.ins().urem(cnt, modulus);
                let is_zero = self.b.ins().icmp_imm(IntCC::Equal, c_mod, 0);
                let old_cf = self.b.use_var(self.cf);
                let cf64 = self.b.ins().uextend(types::I64, old_cf);

                let (res, new_cf) = if m == Mnemonic::Rcl {
                    let shl_part = self.b.ins().ishl(a, c_mod);
                    let cf_pos = self.b.ins().iadd_imm(c_mod, -1);
                    let cf_part = self.b.ins().ishl(cf64, cf_pos);
                    let inv = self.b.ins().isub(modulus, c_mod);
                    let wrap_part = self.b.ins().ushr(a, inv);
                    let c1 = self.b.ins().bor(shl_part, cf_part);
                    let comb = self.b.ins().bor(c1, wrap_part);
                    let r = self.mask_width(comb, w);
                    let bits_v = self.b.ins().iconst(types::I64, bits);
                    let cf_sh = self.b.ins().isub(bits_v, c_mod);
                    let cf_bit = self.b.ins().ushr(a, cf_sh);
                    let cf_bit1 = self.and_imm(cf_bit, 1);
                    (r, self.b.ins().ireduce(types::I8, cf_bit1))
                } else {
                    let shr_part = self.b.ins().ushr(a, c_mod);
                    let bits_v = self.b.ins().iconst(types::I64, bits);
                    let cf_pos = self.b.ins().isub(bits_v, c_mod);
                    let cf_part = self.b.ins().ishl(cf64, cf_pos);
                    let inv = self.b.ins().isub(modulus, c_mod);
                    let wrap_part = self.b.ins().ishl(a, inv);
                    let c1 = self.b.ins().bor(shr_part, cf_part);
                    let comb = self.b.ins().bor(c1, wrap_part);
                    let r = self.mask_width(comb, w);
                    let cf_sh = self.b.ins().iadd_imm(c_mod, -1);
                    let cf_bit = self.b.ins().ushr(a, cf_sh);
                    let cf_bit1 = self.and_imm(cf_bit, 1);
                    (r, self.b.ins().ireduce(types::I8, cf_bit1))
                };
                let final_r = self.b.ins().select(is_zero, a, res);
                let final_cf = self.b.ins().select(is_zero, old_cf, new_cf);
                self.write_op(ins, 0, final_r, w);
                self.b.def_var(self.cf, final_cf);
                return Ok(Some(false));
            }

            // ----------------------------------------------------------------
            // Atomic CMPXCHG16B
            // ----------------------------------------------------------------
            Mnemonic::Cmpxchg16b => {
                let addr = self.effective_addr(ins);
                self.flush_state_to_cpu();
                let fn_addr = self.helper_ptr(HelperId::LockCmpxchg16b);
                let id_v = self.b.ins().iconst(types::I32, i64::from(self.identity_mem));
                self.b.ins().call_indirect(self.sig_x87, fn_addr, &[self.cpu, addr, id_v]);
                self.load_state_from_cpu();
                return Ok(Some(false));
            }

            // ----------------------------------------------------------------
            // Extended string ops: SCAS*, CMPS* (non-SSE), LODS*
            // ----------------------------------------------------------------
            Mnemonic::Scasb | Mnemonic::Scasw | Mnemonic::Scasd | Mnemonic::Scasq
            | Mnemonic::Cmpsb | Mnemonic::Cmpsw | Mnemonic::Cmpsq
            | Mnemonic::Lodsb | Mnemonic::Lodsw | Mnemonic::Lodsd | Mnemonic::Lodsq
            | Mnemonic::Cmpsd if ins.op_count() != 3 => {
                let (op_id, esz) = match m {
                    Mnemonic::Scasb => (2u32, 1u32),
                    Mnemonic::Scasw => (2, 2),
                    Mnemonic::Scasd => (2, 4),
                    Mnemonic::Scasq => (2, 8),
                    Mnemonic::Cmpsb => (3, 1),
                    Mnemonic::Cmpsw => (3, 2),
                    Mnemonic::Cmpsd => (3, 4),
                    Mnemonic::Cmpsq => (3, 8),
                    Mnemonic::Lodsb => (4, 1),
                    Mnemonic::Lodsw => (4, 2),
                    Mnemonic::Lodsd => (4, 4),
                    Mnemonic::Lodsq => (4, 8),
                    _ => unreachable!(),
                };
                let rep_mode = if ins.has_repne_prefix() {
                    2u32
                } else if ins.has_repe_prefix() || ins.has_rep_prefix() {
                    1u32
                } else {
                    0u32
                };
                let flags = op_id | (rep_mode << 4) | if self.identity_mem { 0x100 } else { 0 };
                self.flush_state_to_cpu();
                let fn_addr = self.helper_ptr(HelperId::RepString);
                let f_v = self.b.ins().iconst(types::I32, flags as i64);
                let s_v = self.b.ins().iconst(types::I32, esz as i64);
                self.b.ins().call_indirect(self.sig_rep, fn_addr, &[self.cpu, f_v, s_v]);
                self.load_state_from_cpu();
                return Ok(Some(false));
            }

            // ----------------------------------------------------------------
            // Non-temporal stores (identical semantics to aligned stores)
            // ----------------------------------------------------------------
            Mnemonic::Movntps | Mnemonic::Movntpd | Mnemonic::Movntdq => {
                let v = self.read_xmm(xmm_index(ins.op1_register()).unwrap(), types::I64X2);
                let a = self.effective_addr(ins);
                self.store_xmm_mem(a, v);
                return Ok(Some(false));
            }
            Mnemonic::Movnti => {
                let w = self.op_size(ins, 1);
                let v = self.read_op(ins, 1, w);
                let a = self.effective_addr(ins);
                self.mem_store(a, v, w);
                return Ok(Some(false));
            }

            // ----------------------------------------------------------------
            // Packed/Scalar FP: MINPS/MAXPS/MINPD/MAXPD/RCP/RSQRT/CMP/SHUFPD/HADD/DP/ROUND/BLEND
            // ----------------------------------------------------------------
            Mnemonic::Minps | Mnemonic::Maxps => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let cc = if m == Mnemonic::Maxps { FloatCC::GreaterThan } else { FloatCC::LessThan };
                let av = self.read_xmm(d_idx, types::F32X4);
                let bv = self.load_xmm_v128(ins, 1, types::F32X4);
                let mask = self.b.ins().fcmp(cc, av, bv);
                let ai = self.bitcast_v128(av, types::I32X4);
                let bi = self.bitcast_v128(bv, types::I32X4);
                let rv = self.b.ins().bitselect(mask, ai, bi);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Minpd | Mnemonic::Maxpd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let cc = if m == Mnemonic::Maxpd { FloatCC::GreaterThan } else { FloatCC::LessThan };
                let av = self.read_xmm(d_idx, types::F64X2);
                let bv = self.load_xmm_v128(ins, 1, types::F64X2);
                let mask = self.b.ins().fcmp(cc, av, bv);
                let ai = self.bitcast_v128(av, types::I64X2);
                let bi = self.bitcast_v128(bv, types::I64X2);
                let rv = self.b.ins().bitselect(mask, ai, bi);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Rcpss | Mnemonic::Rsqrtss => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let v = self.load_scalar_f32(ins, 1);
                let one = self.b.ins().f32const(1.0);
                let denom = if m == Mnemonic::Rsqrtss { self.b.ins().sqrt(v) } else { v };
                let res = self.b.ins().fdiv(one, denom);
                self.write_xmm_lane(d_idx, types::F32X4, 0, res);
                return Ok(Some(false));
            }
            Mnemonic::Rcpps | Mnemonic::Rsqrtps => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let bv = self.load_xmm_v128(ins, 1, types::F32X4);
                let one = self.b.ins().f32const(1.0);
                let ones = self.b.ins().splat(types::F32X4, one);
                let denom = if m == Mnemonic::Rsqrtps { self.b.ins().sqrt(bv) } else { bv };
                let rv = self.b.ins().fdiv(ones, denom);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Cmpps => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let av = self.read_xmm(d_idx, types::F32X4);
                let bv = self.load_xmm_v128(ins, 1, types::F32X4);
                let mask = self.emit_x86_vfcmp(av, bv, ins.immediate8());
                self.write_xmm(d_idx, mask);
                return Ok(Some(false));
            }
            Mnemonic::Cmppd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let av = self.read_xmm(d_idx, types::F64X2);
                let bv = self.load_xmm_v128(ins, 1, types::F64X2);
                let mask = self.emit_x86_vfcmp(av, bv, ins.immediate8());
                self.write_xmm(d_idx, mask);
                return Ok(Some(false));
            }
            Mnemonic::Cmpss => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let pred = ins.immediate8();
                let a = self.read_xmm_lane(d_idx, types::F32X4, 0);
                let b = self.load_scalar_f32(ins, 1);
                let mask = self.emit_x86_fcmp_mask(a, b, pred, types::I32);
                self.write_xmm_lane(d_idx, types::I32X4, 0, mask);
                return Ok(Some(false));
            }
            Mnemonic::Cmpsd if ins.op_count() == 3 => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let pred = ins.immediate8();
                let a = self.read_xmm_lane(d_idx, types::F64X2, 0);
                let b = self.load_scalar_f64(ins, 1);
                let mask = self.emit_x86_fcmp_mask(a, b, pred, types::I64);
                self.write_xmm_lane(d_idx, types::I64X2, 0, mask);
                return Ok(Some(false));
            }
            Mnemonic::Shufpd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let av = self.read_xmm(d_idx, types::I8X16);
                let bv = self.load_xmm_v128(ins, 1, types::I8X16);
                let rv = self.shuffle_i64x2(av, bv, [imm & 1, 2 + ((imm >> 1) & 1)]);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Movddup => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let lo = if ins.op1_kind() == OpKind::Register {
                    self.read_xmm_lane(xmm_index(ins.op1_register()).unwrap(), types::I64X2, 0)
                } else {
                    let a = self.effective_addr(ins);
                    self.mem_load(a, 8)
                };
                let rv = self.b.ins().splat(types::I64X2, lo);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Movsldup | Mnemonic::Movshdup => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let sv = self.load_xmm_v128(ins, 1, types::I8X16);
                let lanes = if m == Mnemonic::Movsldup { [0, 0, 2, 2] } else { [1, 1, 3, 3] };
                let rv = self.shuffle_i32x4(sv, sv, lanes);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Addsubps => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let a = self.load_xmm_f32x4(ins, 0);
                let b = self.load_xmm_f32x4(ins, 1);
                let r0 = self.b.ins().fsub(a[0], b[0]);
                let r1 = self.b.ins().fadd(a[1], b[1]);
                let r2 = self.b.ins().fsub(a[2], b[2]);
                let r3 = self.b.ins().fadd(a[3], b[3]);
                self.write_xmm_lanes(d_idx, types::F32X4, &[r0, r1, r2, r3]);
                return Ok(Some(false));
            }
            Mnemonic::Addsubpd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let a = self.load_xmm_f64x2(ins, 0);
                let b = self.load_xmm_f64x2(ins, 1);
                let r0 = self.b.ins().fsub(a[0], b[0]);
                let r1 = self.b.ins().fadd(a[1], b[1]);
                self.write_xmm_lanes(d_idx, types::F64X2, &[r0, r1]);
                return Ok(Some(false));
            }
            Mnemonic::Lddqu | Mnemonic::Movntdqa => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let v = self.load_xmm_v128(ins, 1, types::I8X16);
                self.write_xmm(d_idx, v);
                return Ok(Some(false));
            }
            Mnemonic::Haddps | Mnemonic::Hsubps => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let av = self.read_xmm(d_idx, types::I8X16);
                let bv = self.load_xmm_v128(ins, 1, types::I8X16);
                let evens = self.shuffle_i32x4(av, bv, [0, 2, 4, 6]);
                let odds = self.shuffle_i32x4(av, bv, [1, 3, 5, 7]);
                let ef = self.bitcast_v128(evens, types::F32X4);
                let of = self.bitcast_v128(odds, types::F32X4);
                let rv = if m == Mnemonic::Haddps {
                    self.b.ins().fadd(ef, of)
                } else {
                    self.b.ins().fsub(ef, of)
                };
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Haddpd | Mnemonic::Hsubpd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let av = self.read_xmm(d_idx, types::I8X16);
                let bv = self.load_xmm_v128(ins, 1, types::I8X16);
                let lo_raw = self.shuffle_i64x2(av, bv, [0, 2]);
                let hi_raw = self.shuffle_i64x2(av, bv, [1, 3]);
                let lo = self.bitcast_v128(lo_raw, types::F64X2);
                let hi = self.bitcast_v128(hi_raw, types::F64X2);
                let rv = if m == Mnemonic::Haddpd {
                    self.b.ins().fadd(lo, hi)
                } else {
                    self.b.ins().fsub(lo, hi)
                };
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Dpps => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let av = self.read_xmm(d_idx, types::F32X4);
                let bv = self.load_xmm_v128(ins, 1, types::F32X4);
                let prod = self.b.ins().fmul(av, bv);
                let zero = self.b.ins().f32const(0.0);
                let mut sum = zero;
                for i in 0..4u8 {
                    if (imm & (1 << (4 + i))) != 0 {
                        let p = self.b.ins().extractlane(prod, i);
                        sum = self.b.ins().fadd(sum, p);
                    }
                }
                let out: [Value; 4] = core::array::from_fn(|i| if (imm & (1 << i)) != 0 { sum } else { zero });
                self.write_xmm_lanes(d_idx, types::F32X4, &out);
                return Ok(Some(false));
            }
            Mnemonic::Dppd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let a = self.load_xmm_f64x2(ins, 0);
                let b = self.load_xmm_f64x2(ins, 1);
                let zero = self.b.ins().f64const(0.0);
                let mut sum = zero;
                for i in 0..2 {
                    if (imm & (1 << (4 + i))) != 0 {
                        let p = self.b.ins().fmul(a[i], b[i]);
                        sum = self.b.ins().fadd(sum, p);
                    }
                }
                let out = [
                    if (imm & 1) != 0 { sum } else { zero },
                    if (imm & 2) != 0 { sum } else { zero },
                ];
                self.write_xmm_lanes(d_idx, types::F64X2, &out);
                return Ok(Some(false));
            }
            Mnemonic::Roundss => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let v = self.load_scalar_f32(ins, 1);
                let r = self.emit_x86_fround(v, imm);
                self.write_xmm_lane(d_idx, types::F32X4, 0, r);
                return Ok(Some(false));
            }
            Mnemonic::Roundsd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let v = self.load_scalar_f64(ins, 1);
                let r = self.emit_x86_fround(v, imm);
                self.write_xmm_lane(d_idx, types::F64X2, 0, r);
                return Ok(Some(false));
            }
            Mnemonic::Roundps => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let bv = self.load_xmm_v128(ins, 1, types::F32X4);
                let rv = self.emit_x86_fround(bv, imm);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Roundpd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let bv = self.load_xmm_v128(ins, 1, types::F64X2);
                let rv = self.emit_x86_fround(bv, imm);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Blendps | Mnemonic::Blendpd | Mnemonic::Pblendw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let av = self.read_xmm(d_idx, types::I8X16);
                let bv = self.load_xmm_v128(ins, 1, types::I8X16);
                let (sz, lanes) = match m {
                    Mnemonic::Blendps => (4usize, 4usize),
                    Mnemonic::Blendpd => (8, 2),
                    _ => (2, 8),
                };
                let mut mask = [0u8; 16];
                for i in 0..lanes {
                    let base = if (imm & (1 << i)) != 0 { 16 + i * sz } else { i * sz };
                    for k in 0..sz {
                        mask[i * sz + k] = (base + k) as u8;
                    }
                }
                let rv = self.shuffle_v128(av, bv, mask);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Blendvps | Mnemonic::Blendvpd | Mnemonic::Pblendvb => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let (vty, shift) = match m {
                    Mnemonic::Blendvps => (types::I32X4, 31i64),
                    Mnemonic::Blendvpd => (types::I64X2, 63),
                    _ => (types::I8X16, 7),
                };
                let av = self.read_xmm(d_idx, vty);
                let bv = self.load_xmm_v128(ins, 1, vty);
                let mv = self.read_xmm(0, vty); // implicit XMM0
                let sh = self.b.ins().iconst(types::I32, shift);
                let mask = self.b.ins().sshr(mv, sh);
                let rv = self.b.ins().bitselect(mask, bv, av);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }

            // ----------------------------------------------------------------
            // Packed Integer SIMD: byte shifts, unpack, pack, shuffles, multiplies, sign/zero extend
            // ----------------------------------------------------------------
            Mnemonic::Psrldq | Mnemonic::Pslldq => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let shift = (ins.immediate8() as usize).min(16);
                if shift >= 16 {
                    let zv = self.zero_v128();
                    self.write_xmm(d_idx, zv);
                    return Ok(Some(false));
                }
                let av = self.read_xmm(d_idx, types::I8X16);
                let zv = self.zero_v128();
                let mut mask = [16u8; 16];
                for i in 0..16 {
                    if m == Mnemonic::Psrldq {
                        if i + shift < 16 { mask[i] = (i + shift) as u8; }
                    } else if i >= shift {
                        mask[i] = (i - shift) as u8;
                    }
                }
                let rv = self.shuffle_v128(av, zv, mask);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Punpcklbw | Mnemonic::Punpcklwd | Mnemonic::Punpckldq | Mnemonic::Punpcklqdq
            | Mnemonic::Punpckhbw | Mnemonic::Punpckhwd | Mnemonic::Punpckhdq | Mnemonic::Punpckhqdq => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let (sz, lanes, hi) = match m {
                    Mnemonic::Punpcklbw => (1usize, 16usize, false),
                    Mnemonic::Punpckhbw => (1, 16, true),
                    Mnemonic::Punpcklwd => (2, 8, false),
                    Mnemonic::Punpckhwd => (2, 8, true),
                    Mnemonic::Punpckldq => (4, 4, false),
                    Mnemonic::Punpckhdq => (4, 4, true),
                    Mnemonic::Punpcklqdq => (8, 2, false),
                    Mnemonic::Punpckhqdq => (8, 2, true),
                    _ => unreachable!(),
                };
                let av = self.read_xmm(d_idx, types::I8X16);
                let bv = self.load_xmm_v128(ins, 1, types::I8X16);
                let half = lanes / 2;
                let base = if hi { half } else { 0 };
                let mut mask = [0u8; 16];
                for i in 0..half {
                    for k in 0..sz {
                        mask[(2 * i) * sz + k] = ((base + i) * sz + k) as u8;
                        mask[(2 * i + 1) * sz + k] = (16 + (base + i) * sz + k) as u8;
                    }
                }
                let rv = self.shuffle_v128(av, bv, mask);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Packsswb | Mnemonic::Packuswb | Mnemonic::Packssdw | Mnemonic::Packusdw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let (in_ty, in_sz, in_lanes, out_ty, out_vty, min_v, max_v) = match m {
                    Mnemonic::Packsswb => (types::I16, 2i32, 8usize, types::I8, types::I8X16, -128i64, 127i64),
                    Mnemonic::Packuswb => (types::I16, 2, 8, types::I8, types::I8X16, 0, 255),
                    Mnemonic::Packssdw => (types::I32, 4, 4, types::I16, types::I16X8, -32768, 32767),
                    Mnemonic::Packusdw => (types::I32, 4, 4, types::I16, types::I16X8, 0, 65535),
                    _ => unreachable!(),
                };
                let a = self.load_xmm_lanes(ins, 0, in_ty, in_sz, in_lanes);
                let b = self.load_xmm_lanes(ins, 1, in_ty, in_sz, in_lanes);
                let lo_c = self.b.ins().iconst(types::I64, min_v);
                let hi_c = self.b.ins().iconst(types::I64, max_v);
                let out_vals: Vec<Value> = a
                    .into_iter()
                    .chain(b.into_iter())
                    .map(|val| {
                        let s64 = self.b.ins().sextend(types::I64, val);
                        let c_lo = self.b.ins().icmp(IntCC::SignedLessThan, s64, lo_c);
                        let t1 = self.b.ins().select(c_lo, lo_c, s64);
                        let c_hi = self.b.ins().icmp(IntCC::SignedGreaterThan, t1, hi_c);
                        let clamped = self.b.ins().select(c_hi, hi_c, t1);
                        self.b.ins().ireduce(out_ty, clamped)
                    })
                    .collect();
                self.write_xmm_lanes(d_idx, out_vty, &out_vals);
                return Ok(Some(false));
            }
            Mnemonic::Pshuflw | Mnemonic::Pshufhw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let sv = self.load_xmm_v128(ins, 1, types::I8X16);
                let mut mask: [u8; 16] = core::array::from_fn(|i| i as u8);
                let base = if m == Mnemonic::Pshufhw { 4usize } else { 0usize };
                for i in 0..4 {
                    let sel = ((imm >> (i * 2)) & 3) as usize;
                    mask[(base + i) * 2] = ((base + sel) * 2) as u8;
                    mask[(base + i) * 2 + 1] = ((base + sel) * 2 + 1) as u8;
                }
                let rv = self.shuffle_v128(sv, sv, mask);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Pshufb => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let src = self.read_xmm(d_idx, types::I8X16);
                let ctrl = self.load_xmm_v128(ins, 1, types::I8X16);
                // x86 PSHUFB: bit 7 set -> 0; else bits [3:0] index 0..15.
                // Cranelift swizzle zeroes any lane >= 16, so masking with 0x8F makes it exact!
                let m8f = self.b.ins().iconst(types::I8, 0x8Fu8 as i64);
                let m8f_v = self.b.ins().splat(types::I8X16, m8f);
                let clean = self.b.ins().band(ctrl, m8f_v);
                let rv = self.b.ins().swizzle(src, clean);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Palignr => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let shift = ins.immediate8() as usize;
                let rv = if shift >= 32 {
                    self.zero_v128()
                } else if shift <= 16 {
                    let av = self.read_xmm(d_idx, types::I8X16);
                    let bv = self.load_xmm_v128(ins, 1, types::I8X16);
                    let mut mask = [0u8; 16];
                    for i in 0..16 {
                        mask[i] = (i + shift) as u8;
                    }
                    self.shuffle_v128(bv, av, mask)
                } else {
                    let av = self.read_xmm(d_idx, types::I8X16);
                    let zv = self.zero_v128();
                    let s2 = shift - 16;
                    let mut mask = [16u8; 16];
                    for i in 0..16 {
                        if i + s2 < 16 { mask[i] = (i + s2) as u8; }
                    }
                    self.shuffle_v128(av, zv, mask)
                };
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Pmulld | Mnemonic::Pmullw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let vty = if m == Mnemonic::Pmulld { types::I32X4 } else { types::I16X8 };
                let av = self.read_xmm(d_idx, vty);
                let bv = self.load_xmm_v128(ins, 1, vty);
                let rv = self.b.ins().imul(av, bv);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Pmulhw | Mnemonic::Pmulhuw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let a = self.load_xmm_lanes(ins, 0, types::I16, 2, 8);
                let b = self.load_xmm_lanes(ins, 1, types::I16, 2, 8);
                let out: Vec<Value> = (0..8)
                    .map(|i| {
                        let (ea, eb) = if m == Mnemonic::Pmulhw {
                            (self.b.ins().sextend(types::I32, a[i]), self.b.ins().sextend(types::I32, b[i]))
                        } else {
                            (self.b.ins().uextend(types::I32, a[i]), self.b.ins().uextend(types::I32, b[i]))
                        };
                        let p = self.b.ins().imul(ea, eb);
                        let hi = self.b.ins().ushr_imm(p, 16);
                        self.b.ins().ireduce(types::I16, hi)
                    })
                    .collect();
                self.write_xmm_lanes(d_idx, types::I16X8, &out);
                return Ok(Some(false));
            }
            Mnemonic::Pmuludq | Mnemonic::Pmuldq => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let a = self.load_xmm_lanes(ins, 0, types::I32, 4, 4);
                let b = self.load_xmm_lanes(ins, 1, types::I32, 4, 4);
                let out: [Value; 2] = core::array::from_fn(|lane| {
                    let (ea, eb) = if m == Mnemonic::Pmuldq {
                        (self.b.ins().sextend(types::I64, a[lane * 2]), self.b.ins().sextend(types::I64, b[lane * 2]))
                    } else {
                        (self.b.ins().uextend(types::I64, a[lane * 2]), self.b.ins().uextend(types::I64, b[lane * 2]))
                    };
                    self.b.ins().imul(ea, eb)
                });
                self.write_xmm_lanes(d_idx, types::I64X2, &out);
                return Ok(Some(false));
            }
            Mnemonic::Pmaddwd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let a = self.load_xmm_lanes(ins, 0, types::I16, 2, 8);
                let b = self.load_xmm_lanes(ins, 1, types::I16, 2, 8);
                let out: [Value; 4] = core::array::from_fn(|lane| {
                    let a0 = self.b.ins().sextend(types::I32, a[lane * 2]);
                    let b0 = self.b.ins().sextend(types::I32, b[lane * 2]);
                    let a1 = self.b.ins().sextend(types::I32, a[lane * 2 + 1]);
                    let b1 = self.b.ins().sextend(types::I32, b[lane * 2 + 1]);
                    let p0 = self.b.ins().imul(a0, b0);
                    let p1 = self.b.ins().imul(a1, b1);
                    self.b.ins().iadd(p0, p1)
                });
                self.write_xmm_lanes(d_idx, types::I32X4, &out);
                return Ok(Some(false));
            }
            Mnemonic::Pmovzxbw | Mnemonic::Pmovzxbd | Mnemonic::Pmovzxbq
            | Mnemonic::Pmovzxwd | Mnemonic::Pmovzxwq | Mnemonic::Pmovzxdq
            | Mnemonic::Pmovsxbw | Mnemonic::Pmovsxbd | Mnemonic::Pmovsxbq
            | Mnemonic::Pmovsxwd | Mnemonic::Pmovsxwq | Mnemonic::Pmovsxdq => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let (signed, in_ty, in_sz, out_ty, out_vty, lanes) = match m {
                    Mnemonic::Pmovzxbw => (false, types::I8, 1i32, types::I16, types::I16X8, 8usize),
                    Mnemonic::Pmovzxbd => (false, types::I8, 1, types::I32, types::I32X4, 4),
                    Mnemonic::Pmovzxbq => (false, types::I8, 1, types::I64, types::I64X2, 2),
                    Mnemonic::Pmovzxwd => (false, types::I16, 2, types::I32, types::I32X4, 4),
                    Mnemonic::Pmovzxwq => (false, types::I16, 2, types::I64, types::I64X2, 2),
                    Mnemonic::Pmovzxdq => (false, types::I32, 4, types::I64, types::I64X2, 2),
                    Mnemonic::Pmovsxbw => (true, types::I8, 1, types::I16, types::I16X8, 8),
                    Mnemonic::Pmovsxbd => (true, types::I8, 1, types::I32, types::I32X4, 4),
                    Mnemonic::Pmovsxbq => (true, types::I8, 1, types::I64, types::I64X2, 2),
                    Mnemonic::Pmovsxwd => (true, types::I16, 2, types::I32, types::I32X4, 4),
                    Mnemonic::Pmovsxwq => (true, types::I16, 2, types::I64, types::I64X2, 2),
                    Mnemonic::Pmovsxdq => (true, types::I32, 4, types::I64, types::I64X2, 2),
                    _ => unreachable!(),
                };
                let src = self.load_xmm_lanes(ins, 1, in_ty, in_sz, lanes);
                let out: Vec<Value> = src
                    .into_iter()
                    .map(|v| {
                        if signed {
                            self.b.ins().sextend(out_ty, v)
                        } else {
                            self.b.ins().uextend(out_ty, v)
                        }
                    })
                    .collect();
                self.write_xmm_lanes(d_idx, out_vty, &out);
                return Ok(Some(false));
            }
            Mnemonic::Pminub | Mnemonic::Pmaxub | Mnemonic::Pminsb | Mnemonic::Pmaxsb
            | Mnemonic::Pminuw | Mnemonic::Pmaxuw | Mnemonic::Pminsw | Mnemonic::Pmaxsw
            | Mnemonic::Pminud | Mnemonic::Pmaxud | Mnemonic::Pminsd | Mnemonic::Pmaxsd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let vty = match m {
                    Mnemonic::Pminub | Mnemonic::Pmaxub | Mnemonic::Pminsb | Mnemonic::Pmaxsb => types::I8X16,
                    Mnemonic::Pminuw | Mnemonic::Pmaxuw | Mnemonic::Pminsw | Mnemonic::Pmaxsw => types::I16X8,
                    _ => types::I32X4,
                };
                let av = self.read_xmm(d_idx, vty);
                let bv = self.load_xmm_v128(ins, 1, vty);
                let rv = match m {
                    Mnemonic::Pminub | Mnemonic::Pminuw | Mnemonic::Pminud => self.b.ins().umin(av, bv),
                    Mnemonic::Pmaxub | Mnemonic::Pmaxuw | Mnemonic::Pmaxud => self.b.ins().umax(av, bv),
                    Mnemonic::Pminsb | Mnemonic::Pminsw | Mnemonic::Pminsd => self.b.ins().smin(av, bv),
                    _ => self.b.ins().smax(av, bv),
                };
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Paddsb | Mnemonic::Paddsw | Mnemonic::Paddusb | Mnemonic::Paddusw
            | Mnemonic::Psubsb | Mnemonic::Psubsw | Mnemonic::Psubusb | Mnemonic::Psubusw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let vty = match m {
                    Mnemonic::Paddsb | Mnemonic::Paddusb | Mnemonic::Psubsb | Mnemonic::Psubusb => types::I8X16,
                    _ => types::I16X8,
                };
                let av = self.read_xmm(d_idx, vty);
                let bv = self.load_xmm_v128(ins, 1, vty);
                let rv = match m {
                    Mnemonic::Paddsb | Mnemonic::Paddsw => self.b.ins().sadd_sat(av, bv),
                    Mnemonic::Paddusb | Mnemonic::Paddusw => self.b.ins().uadd_sat(av, bv),
                    Mnemonic::Psubsb | Mnemonic::Psubsw => self.b.ins().ssub_sat(av, bv),
                    _ => self.b.ins().usub_sat(av, bv),
                };
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Pavgb | Mnemonic::Pavgw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let (ty, sz, vty, lanes) = if m == Mnemonic::Pavgb {
                    (types::I8, 1i32, types::I8X16, 16usize)
                } else {
                    (types::I16, 2, types::I16X8, 8)
                };
                let a = self.load_xmm_lanes(ins, 0, ty, sz, lanes);
                let b = self.load_xmm_lanes(ins, 1, ty, sz, lanes);
                let out: Vec<Value> = (0..lanes)
                    .map(|i| {
                        let ea = self.b.ins().uextend(types::I32, a[i]);
                        let eb = self.b.ins().uextend(types::I32, b[i]);
                        let s = self.b.ins().iadd(ea, eb);
                        let s1 = self.b.ins().iadd_imm(s, 1);
                        let avg = self.b.ins().ushr_imm(s1, 1);
                        self.b.ins().ireduce(ty, avg)
                    })
                    .collect();
                self.write_xmm_lanes(d_idx, vty, &out);
                return Ok(Some(false));
            }
            Mnemonic::Pabsb | Mnemonic::Pabsw | Mnemonic::Pabsd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let vty = match m {
                    Mnemonic::Pabsb => types::I8X16,
                    Mnemonic::Pabsw => types::I16X8,
                    _ => types::I32X4,
                };
                let bv = self.load_xmm_v128(ins, 1, vty);
                let rv = self.b.ins().iabs(bv);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Pcmpeqq | Mnemonic::Pcmpgtq => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let av = self.read_xmm(d_idx, types::I64X2);
                let bv = self.load_xmm_v128(ins, 1, types::I64X2);
                let cc = if m == Mnemonic::Pcmpeqq { IntCC::Equal } else { IntCC::SignedGreaterThan };
                let rv = self.b.ins().icmp(cc, av, bv);
                self.write_xmm(d_idx, rv);
                return Ok(Some(false));
            }
            Mnemonic::Pinsrb | Mnemonic::Pinsrq => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let is_q = m == Mnemonic::Pinsrq;
                let imm = ins.immediate8() & if is_q { 1 } else { 15 };
                let val = self.read_op(ins, 1, if is_q { 8 } else { 1 });
                if is_q {
                    self.write_xmm_lane(d_idx, types::I64X2, imm, val);
                } else {
                    let v8 = self.b.ins().ireduce(types::I8, val);
                    self.write_xmm_lane(d_idx, types::I8X16, imm, v8);
                }
                return Ok(Some(false));
            }
            Mnemonic::Pextrb | Mnemonic::Pextrq | Mnemonic::Extractps => {
                let s_idx = xmm_index(ins.op1_register()).unwrap();
                let val = match m {
                    Mnemonic::Pextrb => {
                        let imm = ins.immediate8() & 15;
                        let v8 = self.read_xmm_lane(s_idx, types::I8X16, imm);
                        self.b.ins().uextend(types::I64, v8)
                    }
                    Mnemonic::Extractps => {
                        let imm = ins.immediate8() & 3;
                        let v32 = self.read_xmm_lane(s_idx, types::I32X4, imm);
                        self.b.ins().uextend(types::I64, v32)
                    }
                    _ => {
                        let imm = ins.immediate8() & 1;
                        self.read_xmm_lane(s_idx, types::I64X2, imm)
                    }
                };
                self.write_op(ins, 0, val, self.op_size(ins, 0));
                return Ok(Some(false));
            }
            Mnemonic::Insertps => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let imm = ins.immediate8();
                let dst_lane = (imm >> 4) & 3;
                let src_lane = (imm >> 6) & 3;
                let src_val = if ins.op1_kind() == OpKind::Register {
                    self.read_xmm_lane(xmm_index(ins.op1_register()).unwrap(), types::I32X4, src_lane)
                } else {
                    let a = self.effective_addr(ins);
                    let raw = self.mem_load(a, 4);
                    self.b.ins().ireduce(types::I32, raw)
                };
                let mut dv = self.read_xmm(d_idx, types::I32X4);
                dv = self.b.ins().insertlane(dv, src_val, dst_lane);
                let z = self.b.ins().iconst(types::I32, 0);
                for lane in 0..4u8 {
                    if (imm & (1 << lane)) != 0 {
                        dv = self.b.ins().insertlane(dv, z, lane);
                    }
                }
                self.write_xmm(d_idx, dv);
                return Ok(Some(false));
            }
            Mnemonic::Ptest => {
                let (a0, a1) = self.load_xmm_pair(ins, 0);
                let (b0, b1) = self.load_xmm_pair(ins, 1);
                let and0 = self.b.ins().band(a0, b0);
                let and1 = self.b.ins().band(a1, b1);
                let and_or = self.b.ins().bor(and0, and1);
                let zf_v = self.b.ins().icmp_imm(IntCC::Equal, and_or, 0);
                let na0 = self.b.ins().bnot(a0);
                let na1 = self.b.ins().bnot(a1);
                let anc0 = self.b.ins().band(na0, b0);
                let anc1 = self.b.ins().band(na1, b1);
                let anc_or = self.b.ins().bor(anc0, anc1);
                let cf_v = self.b.ins().icmp_imm(IntCC::Equal, anc_or, 0);
                let z8 = self.b.ins().iconst(types::I8, 0);
                self.b.def_var(self.zf, zf_v);
                self.b.def_var(self.cf, cf_v);
                self.b.def_var(self.of, z8);
                self.b.def_var(self.sf, z8);
                self.b.def_var(self.pf, z8);
                self.b.def_var(self.af, z8);
                return Ok(Some(false));
            }
            Mnemonic::Psadbw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let a = self.load_xmm_lanes(ins, 0, types::I8, 1, 16);
                let b = self.load_xmm_lanes(ins, 1, types::I8, 1, 16);
                let out: [Value; 2] = core::array::from_fn(|half| {
                    let mut sum = self.b.ins().iconst(types::I64, 0);
                    for i in 0..8 {
                        let ea = self.b.ins().uextend(types::I64, a[half * 8 + i]);
                        let eb = self.b.ins().uextend(types::I64, b[half * 8 + i]);
                        let diff = self.b.ins().isub(ea, eb);
                        let ad = self.b.ins().iabs(diff);
                        sum = self.b.ins().iadd(sum, ad);
                    }
                    sum
                });
                self.write_xmm_lanes(d_idx, types::I64X2, &out);
                return Ok(Some(false));
            }
            Mnemonic::Phaddw | Mnemonic::Phaddd | Mnemonic::Phsubw | Mnemonic::Phsubd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let is_sub = matches!(m, Mnemonic::Phsubw | Mnemonic::Phsubd);
                let (ty, sz, vty, lanes) = if matches!(m, Mnemonic::Phaddw | Mnemonic::Phsubw) {
                    (types::I16, 2i32, types::I16X8, 8usize)
                } else {
                    (types::I32, 4, types::I32X4, 4)
                };
                let a = self.load_xmm_lanes(ins, 0, ty, sz, lanes);
                let b = self.load_xmm_lanes(ins, 1, ty, sz, lanes);
                let half = lanes / 2;
                let mut out = Vec::with_capacity(lanes);
                for i in 0..half {
                    out.push(if is_sub { self.b.ins().isub(a[2 * i], a[2 * i + 1]) } else { self.b.ins().iadd(a[2 * i], a[2 * i + 1]) });
                }
                for i in 0..half {
                    out.push(if is_sub { self.b.ins().isub(b[2 * i], b[2 * i + 1]) } else { self.b.ins().iadd(b[2 * i], b[2 * i + 1]) });
                }
                self.write_xmm_lanes(d_idx, vty, &out);
                return Ok(Some(false));
            }
            Mnemonic::Phaddsw | Mnemonic::Phsubsw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let is_sub = m == Mnemonic::Phsubsw;
                let a = self.load_xmm_lanes(ins, 0, types::I16, 2, 8);
                let b = self.load_xmm_lanes(ins, 1, types::I16, 2, 8);
                let lo_c = self.b.ins().iconst(types::I32, -32768);
                let hi_c = self.b.ins().iconst(types::I32, 32767);
                let out: Vec<Value> = (0..8)
                    .map(|idx| {
                        let (x, y) = if idx < 4 { (a[2 * idx], a[2 * idx + 1]) } else { (b[2 * (idx - 4)], b[2 * (idx - 4) + 1]) };
                        let ex = self.b.ins().sextend(types::I32, x);
                        let ey = self.b.ins().sextend(types::I32, y);
                        let s = if is_sub { self.b.ins().isub(ex, ey) } else { self.b.ins().iadd(ex, ey) };
                        let c_lo = self.b.ins().icmp(IntCC::SignedLessThan, s, lo_c);
                        let t1 = self.b.ins().select(c_lo, lo_c, s);
                        let c_hi = self.b.ins().icmp(IntCC::SignedGreaterThan, t1, hi_c);
                        let cl = self.b.ins().select(c_hi, hi_c, t1);
                        self.b.ins().ireduce(types::I16, cl)
                    })
                    .collect();
                self.write_xmm_lanes(d_idx, types::I16X8, &out);
                return Ok(Some(false));
            }
            Mnemonic::Pmaddubsw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let a = self.load_xmm_lanes(ins, 0, types::I8, 1, 16);
                let b = self.load_xmm_lanes(ins, 1, types::I8, 1, 16);
                let lo_c = self.b.ins().iconst(types::I32, -32768);
                let hi_c = self.b.ins().iconst(types::I32, 32767);
                let out: Vec<Value> = (0..8)
                    .map(|i| {
                        let a0 = self.b.ins().uextend(types::I32, a[2 * i]);
                        let b0 = self.b.ins().sextend(types::I32, b[2 * i]);
                        let a1 = self.b.ins().uextend(types::I32, a[2 * i + 1]);
                        let b1 = self.b.ins().sextend(types::I32, b[2 * i + 1]);
                        let p0 = self.b.ins().imul(a0, b0);
                        let p1 = self.b.ins().imul(a1, b1);
                        let sum = self.b.ins().iadd(p0, p1);
                        let c_lo = self.b.ins().icmp(IntCC::SignedLessThan, sum, lo_c);
                        let t1 = self.b.ins().select(c_lo, lo_c, sum);
                        let c_hi = self.b.ins().icmp(IntCC::SignedGreaterThan, t1, hi_c);
                        let cl = self.b.ins().select(c_hi, hi_c, t1);
                        self.b.ins().ireduce(types::I16, cl)
                    })
                    .collect();
                self.write_xmm_lanes(d_idx, types::I16X8, &out);
                return Ok(Some(false));
            }
            Mnemonic::Pmulhrsw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let a = self.load_xmm_lanes(ins, 0, types::I16, 2, 8);
                let b = self.load_xmm_lanes(ins, 1, types::I16, 2, 8);
                let out: Vec<Value> = (0..8)
                    .map(|i| {
                        let ea = self.b.ins().sextend(types::I32, a[i]);
                        let eb = self.b.ins().sextend(types::I32, b[i]);
                        let p = self.b.ins().imul(ea, eb);
                        let rnd = self.b.ins().iadd_imm(p, 0x4000);
                        let sh = self.b.ins().sshr_imm(rnd, 15);
                        self.b.ins().ireduce(types::I16, sh)
                    })
                    .collect();
                self.write_xmm_lanes(d_idx, types::I16X8, &out);
                return Ok(Some(false));
            }
            Mnemonic::Psignb | Mnemonic::Psignw | Mnemonic::Psignd => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let (ty, sz, vty, lanes) = match m {
                    Mnemonic::Psignb => (types::I8, 1i32, types::I8X16, 16usize),
                    Mnemonic::Psignw => (types::I16, 2, types::I16X8, 8),
                    _ => (types::I32, 4, types::I32X4, 4),
                };
                let a = self.load_xmm_lanes(ins, 0, ty, sz, lanes);
                let b = self.load_xmm_lanes(ins, 1, ty, sz, lanes);
                let zero = self.b.ins().iconst(ty, 0);
                let out: Vec<Value> = (0..lanes)
                    .map(|i| {
                        let is_neg = self.b.ins().icmp_imm(IntCC::SignedLessThan, b[i], 0);
                        let is_zero = self.b.ins().icmp_imm(IntCC::Equal, b[i], 0);
                        let neg_a = self.b.ins().ineg(a[i]);
                        let t1 = self.b.ins().select(is_neg, neg_a, a[i]);
                        self.b.ins().select(is_zero, zero, t1)
                    })
                    .collect();
                self.write_xmm_lanes(d_idx, vty, &out);
                return Ok(Some(false));
            }
            Mnemonic::Phminposuw => {
                let d_idx = xmm_index(ins.op0_register()).unwrap();
                let s = self.load_xmm_lanes(ins, 1, types::I16, 2, 8);
                let mut min_v = s[0];
                let mut min_i = self.b.ins().iconst(types::I16, 0);
                for i in 1..8 {
                    let lt = self.b.ins().icmp(IntCC::UnsignedLessThan, s[i], min_v);
                    let idx_c = self.b.ins().iconst(types::I16, i as i64);
                    min_v = self.b.ins().select(lt, s[i], min_v);
                    min_i = self.b.ins().select(lt, idx_c, min_i);
                }
                let v0 = self.b.ins().scalar_to_vector(types::I16X8, min_v);
                let v = self.b.ins().insertlane(v0, min_i, 1);
                self.write_xmm(d_idx, v);
                return Ok(Some(false));
            }
            Mnemonic::Crc32 => {
                let dst_w = self.op_size(ins, 0);
                let src_w = self.op_size(ins, 1);
                let d64 = self.read_op(ins, 0, dst_w);
                let s64 = self.read_op(ins, 1, src_w);
                let mut crc = self.b.ins().ireduce(types::I32, d64);
                let poly = self.b.ins().iconst(types::I32, 0x82F6_3B78u32 as i64);
                let zero = self.b.ins().iconst(types::I32, 0);
                for byte_i in 0..src_w {
                    let shifted = if byte_i == 0 { s64 } else { self.b.ins().ushr_imm(s64, (byte_i * 8) as i64) };
                    let b32 = self.b.ins().ireduce(types::I32, shifted);
                    let b8 = self.b.ins().band_imm(b32, 0xFF);
                    crc = self.b.ins().bxor(crc, b8);
                    for _ in 0..8 {
                        let lsb = self.b.ins().band_imm(crc, 1);
                        let is_one = self.b.ins().icmp_imm(IntCC::NotEqual, lsb, 0);
                        let shr = self.b.ins().ushr_imm(crc, 1);
                        let mask = self.b.ins().select(is_one, poly, zero);
                        crc = self.b.ins().bxor(shr, mask);
                    }
                }
                let res64 = self.b.ins().uextend(types::I64, crc);
                self.write_op(ins, 0, res64, dst_w);
                return Ok(Some(false));
            }

            // ----------------------------------------------------------------
            // Legacy x87 FPU instructions (delegated to clean thread-local helper)
            // ----------------------------------------------------------------
            Mnemonic::Fld | Mnemonic::Fild | Mnemonic::Fldz | Mnemonic::Fld1
            | Mnemonic::Fst | Mnemonic::Fstp | Mnemonic::Fist | Mnemonic::Fistp | Mnemonic::Fisttp
            | Mnemonic::Fadd | Mnemonic::Fsub | Mnemonic::Fmul | Mnemonic::Fdiv
            | Mnemonic::Faddp | Mnemonic::Fsubp | Mnemonic::Fmulp | Mnemonic::Fdivp
            | Mnemonic::Fiadd | Mnemonic::Fimul | Mnemonic::Fidiv | Mnemonic::Fidivr
            | Mnemonic::Fnstsw | Mnemonic::Fcom | Mnemonic::Fcomp | Mnemonic::Fcomi | Mnemonic::Fcomip
            | Mnemonic::Fchs | Mnemonic::Fabs | Mnemonic::Fsqrt | Mnemonic::Fxch | Mnemonic::Frndint
            | Mnemonic::Fcmovb | Mnemonic::Fcmovnb | Mnemonic::Fcmove | Mnemonic::Fcmovne
            | Mnemonic::Fcmovbe | Mnemonic::Fcmovnbe | Mnemonic::Fcmovu | Mnemonic::Fcmovnu => {
                let op_code: Option<(u32, bool)> = match m {
                    Mnemonic::Fld if ins.op0_kind() == OpKind::Memory => {
                        Some((if ins.memory_size().size() == 4 { 1 } else { 2 }, true))
                    }
                    Mnemonic::Fld => Some((6, false)),
                    Mnemonic::Fild => Some((
                        match ins.memory_size().size() { 2 => 3, 4 => 4, _ => 5 },
                        true,
                    )),
                    Mnemonic::Fldz => Some((7, false)),
                    Mnemonic::Fld1 => Some((8, false)),
                    Mnemonic::Fst if ins.op0_kind() == OpKind::Memory => {
                        Some((if ins.memory_size().size() == 4 { 10 } else { 12 }, true))
                    }
                    Mnemonic::Fstp if ins.op0_kind() == OpKind::Memory => {
                        Some((if ins.memory_size().size() == 4 { 11 } else { 13 }, true))
                    }
                    Mnemonic::Fstp => Some((14, false)),
                    Mnemonic::Fistp => Some((
                        match ins.memory_size().size() { 2 => 15, 4 => 16, _ => 17 },
                        true,
                    )),
                    Mnemonic::Fisttp => Some((
                        match ins.memory_size().size() { 2 => 52, 4 => 18, _ => 19 },
                        true,
                    )),
                    Mnemonic::Fist => Some((if ins.memory_size().size() == 2 { 51 } else { 20 }, true)),
                    Mnemonic::Fadd if ins.op0_kind() == OpKind::Memory => {
                        Some((if ins.memory_size().size() == 4 { 21 } else { 22 }, true))
                    }
                    Mnemonic::Fadd => Some((42, false)),
                    Mnemonic::Fsub if ins.op0_kind() == OpKind::Memory => {
                        Some((if ins.memory_size().size() == 4 { 23 } else { 24 }, true))
                    }
                    Mnemonic::Fsub => Some((44, false)),
                    Mnemonic::Fmul if ins.op0_kind() == OpKind::Memory => {
                        Some((if ins.memory_size().size() == 4 { 25 } else { 26 }, true))
                    }
                    Mnemonic::Fmul => Some((43, false)),
                    Mnemonic::Fdiv if ins.op0_kind() == OpKind::Memory => {
                        Some((if ins.memory_size().size() == 4 { 27 } else { 28 }, true))
                    }
                    Mnemonic::Fdiv => Some((45, false)),
                    Mnemonic::Faddp => Some((46, false)),
                    Mnemonic::Fmulp => Some((47, false)),
                    Mnemonic::Fsubp => Some((48, false)),
                    Mnemonic::Fdivp => Some((49, false)),
                    Mnemonic::Fiadd => Some((29, true)),
                    Mnemonic::Fimul => Some((30, true)),
                    Mnemonic::Fidiv => Some((31, true)),
                    Mnemonic::Fidivr => Some((32, true)),
                    Mnemonic::Fnstsw => Some((33, false)),
                    Mnemonic::Fcom => Some((34, true)),
                    Mnemonic::Fcomp => Some((35, true)),
                    Mnemonic::Fcomi => Some((36, false)),
                    Mnemonic::Fcomip => Some((37, false)),
                    Mnemonic::Fchs => Some((38, false)),
                    Mnemonic::Fabs => Some((39, false)),
                    Mnemonic::Fsqrt => Some((40, false)),
                    Mnemonic::Fxch => Some((41, false)),
                    Mnemonic::Frndint => Some((50, false)),
                    Mnemonic::Fcmovb => Some((53, false)),
                    Mnemonic::Fcmovnb => Some((54, false)),
                    Mnemonic::Fcmove => Some((55, false)),
                    Mnemonic::Fcmovne => Some((56, false)),
                    Mnemonic::Fcmovbe => Some((57, false)),
                    Mnemonic::Fcmovnbe => Some((58, false)),
                    Mnemonic::Fcmovu => Some((59, false)),
                    Mnemonic::Fcmovnu => Some((60, false)),
                    _ => None,
                };
                if let Some((code, uses_mem)) = op_code {
                    let arg = if uses_mem {
                        self.effective_addr(ins)
                    } else if ins.op_count() > 0 && ins.op0_kind() == OpKind::Register {
                        let r0 = ins.op0_register();
                        let st_idx = if r0 == Register::ST0
                            && ins.op_count() > 1
                            && ins.op1_kind() == OpKind::Register
                            && ins.op1_register() >= Register::ST0
                            && ins.op1_register() <= Register::ST7
                        {
                            (ins.op1_register() as u32 - Register::ST0 as u32) as i64
                        } else if r0 >= Register::ST0 && r0 <= Register::ST7 {
                            (r0 as u32 - Register::ST0 as u32) as i64
                        } else if ins.op_count() > 1 && ins.op1_kind() == OpKind::Register {
                            let r1 = ins.op1_register();
                            if r1 >= Register::ST0 && r1 <= Register::ST7 {
                                (r1 as u32 - Register::ST0 as u32) as i64
                            } else { 1 }
                        } else { 0 };
                        self.b.ins().iconst(types::I64, st_idx)
                    } else {
                        self.b.ins().iconst(types::I64, 1)
                    };
                    self.flush_state_to_cpu();
                    let fn_addr = self.helper_ptr(HelperId::X87Op);
                    let op_v = self.b.ins().iconst(types::I32, code as i64);
                    let id_v = self.b.ins().iconst(types::I32, i64::from(self.identity_mem));
                    self.b.ins().call_indirect(self.sig_x87_4, fn_addr, &[self.cpu, op_v, arg, id_v]);
                    self.load_state_from_cpu();
                    return Ok(Some(false));
                }
                return Ok(None);
            }

            _ => Ok(None),
        }
    }
}
