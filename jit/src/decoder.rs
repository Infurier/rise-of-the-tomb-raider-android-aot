//! PE64 `.pdata` unwind-range parser & `iced-x86` CFG function decoder.
//! Operates directly on the user's mapped PE image in RAM (zero game bytes in repo).

use iced_x86::{Decoder, DecoderOptions, FlowControl, Instruction, Mnemonic, OpKind, Register};
use std::collections::{BTreeMap, BTreeSet, HashSet, VecDeque};

#[derive(Clone, Debug)]
pub struct MappedPe {
    pub base: u64,
    pub bytes: *const u8,
    pub size: usize,
    /// Sorted non-overlapping `(lo, hi)` `.pdata` RUNTIME_FUNCTION ranges (absolute VAs).
    pub pdata: Vec<(u64, u64)>,
    /// Logical function ranges: a primary `.pdata` range merged with its
    /// contiguous UNW_FLAG_CHAININFO fragments. MSVC splits one logical
    /// function into many chained unwind fragments (ROTTR: 34,240 of
    /// 72,050 ranges are chained; e.g. the CRT thread-safe-static init at
    /// 0x1403c6ba0 is 10 fragments spanning 0x1403c6ba0..0x1403c6e08).
    /// Decoding/compiling per-fragment made branches back into the middle
    /// of another fragment (jne 0x1403c6bf7 from 0x1403c6de5, device log
    /// 2026-12-13 22:31) dispatch to a non-entry address and AOT-miss.
    pub logical: Vec<(u64, u64)>,
    /// Function start VAs whose `.pdata` unwind info carries UNW_FLAG_EHANDLER or UNW_FLAG_UHANDLER.
    pub eh_funcs: HashSet<u64>,
    /// EH dispatch targets parsed from unwind info: language handler RVAs
    /// plus C++ catch funclets (FH3 FuncInfo try-map / FH4 compressed).
    /// eh64 dispatches catch funclets by exact address, and funclets
    /// return continuation labels (lea targets, harvested by closure
    /// scan of the funclet entry), so both need compiled entries.
    pub eh_targets: Vec<u64>,
    /// Sorted non-writable PE section `[lo, hi)` ranges (`.text`, `.rdata`, `.pdata`) — immutable at runtime.
    pub ro_ranges: Vec<(u64, u64)>,
    /// Sorted writable non-executable PE section `[lo, hi)` ranges
    /// (`.data`, `.tls`). Harvest pointer-scan only: some vtables live in
    /// `.data` (ROTTR thunk 0x140bcc080 is referenced solely from `.data`
    /// RVA 0x10c17b8; device log 2026-12-13 23:42, after swapchain +
    /// frame pacer, virtual call [rsi+0x60]). Never used for TSO/codegen
    /// immutability — that stays `ro_ranges`.
    pub rw_ranges: Vec<(u64, u64)>,
    pub code_lo: u64,
    pub code_hi: u64,
    /// AddressOfEntryPoint (absolute VA), 0 if absent. Harvested explicitly:
    /// the entry stub may sit just past a `.pdata` range (ROTTR entry
    /// 0x140cc7170 follows the 0x140cc7004..0x140cc7170 CRT function).
    pub entry_va: u64,
}
unsafe impl Send for MappedPe {}
unsafe impl Sync for MappedPe {}

fn rd_u32(slice: &[u8], rva: u32) -> Option<u32> {
    let o = rva as usize;
    slice.get(o..o + 4).map(|b| u32::from_le_bytes(b.try_into().unwrap()))
}
fn rd_i32(slice: &[u8], rva: i32) -> Option<i32> {
    if rva < 0 { return None; }
    rd_u32(slice, rva as u32).map(|v| v as i32)
}

/// Parse EH dispatch targets from unwind info (mirrors runtime eh64.c):
/// language handler RVA + C++ catch funclets. FH3: handler data is a
/// FuncInfo RVA (magic 0x1993052x), try-map entries point at handler
/// arrays whose entries carry the catch funclet RVA. FH4: compressed
/// header/try-map (handler + continuation RVAs). SEH scope tables and
/// GS handler data are not dispatched by eh64 and fail FH3/FH4
/// validation here, so they contribute only the handler RVA itself.
fn parse_eh_targets(
    slice: &[u8],
    base: u64,
    code_lo: u64,
    code_hi: u64,
    unwind_rvas: &[u32],
) -> Vec<u64> {
    let in_code = |rva: i64| -> Option<u64> {
        if rva <= 0 { return None; }
        let va = base + rva as u64;
        (va >= code_lo && va < code_hi).then_some(va)
    };
    let mut out: BTreeSet<u64> = BTreeSet::new();
    // FH4 compressed unsigned (mirrors eh64 fh4_u).
    fn fh4_u(slice: &[u8], p: &mut u32) -> Option<u32> {
        const LEN: [u32; 16] = [1, 2, 1, 3, 1, 2, 1, 4, 1, 2, 1, 3, 1, 2, 1, 5];
        const SH: [u32; 16] = [25, 18, 25, 11, 25, 18, 25, 4, 25, 18, 25, 11, 25, 18, 25, 0];
        let lb = (*slice.get(*p as usize)? & 0x0f) as usize;
        let v = rd_u32(slice, p.wrapping_add(LEN[lb]).wrapping_sub(4))? >> SH[lb];
        *p = p.wrapping_add(LEN[lb]);
        Some(v)
    }
    fn fh4_i(slice: &[u8], p: &mut u32) -> Option<i32> {
        let v = rd_i32(slice, *p as i32)?;
        *p = p.wrapping_add(4);
        Some(v)
    }
    for &unw in unwind_rvas {
        let Some(&ver_flags) = slice.get(unw as usize) else { continue };
        let flags = (ver_flags >> 3) & 0x1f;
        if flags & 0x01 == 0 { continue; } // no UNW_FLAG_EHANDLER
        let Some(&ncodes) = slice.get(unw as usize + 2) else { continue };
        let hd = unw + 4 + (((ncodes as u32 + 1) & !1) * 2);
        let Some(handler) = rd_u32(slice, hd) else { continue };
        if let Some(va) = in_code(handler as i64) { out.insert(va); }
        let Some(lsda) = rd_u32(slice, hd + 4) else { continue };
        if lsda == 0 { continue; }
        // FH3 FuncInfo?
        if let Some(magic) = rd_u32(slice, lsda) {
            if magic & !0xfu32 == 0x1993_0520 {
                let (Some(n_try), Some(try_map)) =
                    (rd_i32(slice, lsda as i32 + 12), rd_i32(slice, lsda as i32 + 16))
                else { continue };
                if !(0..=4096).contains(&n_try) { continue; }
                for t in 0..n_try {
                    let e = try_map + 20 * t;
                    let (Some(nc), Some(ha)) =
                        (rd_i32(slice, e + 12), rd_i32(slice, e + 16)) else { continue };
                    if !(0..=256).contains(&nc) { continue; }
                    for k in 0..nc {
                        if let Some(h) = rd_i32(slice, ha + 20 * k + 12) {
                            if let Some(va) = in_code(h as i64) { out.insert(va); }
                        }
                    }
                }
                continue;
            }
        }
        // FH4 compressed (validate strictly; GS/SEH data must not parse).
        let mut p = lsda;
        let Some(&hdr) = slice.get(p as usize) else { continue };
        p += 1;
        if hdr & 0x80 != 0 || hdr & 0x02 != 0 { continue; }
        let mut ok = true;
        if hdr & 0x04 != 0 { ok &= fh4_u(slice, &mut p).is_some(); }
        if hdr & 0x08 != 0 { ok &= fh4_i(slice, &mut p).is_some(); }
        let mut trymap = 0i32;
        if hdr & 0x10 != 0 {
            match fh4_i(slice, &mut p) { Some(v) => trymap = v, None => ok = false }
        }
        let ipmap = fh4_i(slice, &mut p);
        if !ok || trymap <= 0 || ipmap.is_none() { continue; }
        if rd_u32(slice, trymap as u32).is_none() { continue; }
        let mut q = trymap as u32;
        let Some(ntry) = fh4_u(slice, &mut q) else { continue };
        if ntry > 4096 { continue; }
        for _ in 0..ntry {
            let (Some(_lo), Some(_hi), Some(_ch), Some(ha)) = (
                fh4_u(slice, &mut q), fh4_u(slice, &mut q),
                fh4_u(slice, &mut q), fh4_i(slice, &mut q),
            ) else { break };
            if ha <= 0 { continue; }
            let mut r = ha as u32;
            let Some(nh) = fh4_u(slice, &mut r) else { continue };
            if nh > 256 { continue; }
            for _ in 0..nh {
                let Some(&h) = slice.get(r as usize) else { break };
                r += 1;
                if h & 1 != 0 { let _ = fh4_u(slice, &mut r); }
                if h & 2 != 0 { let _ = fh4_i(slice, &mut r); }
                if h & 4 != 0 { let _ = fh4_u(slice, &mut r); }
                if let Some(handler) = fh4_i(slice, &mut r) {
                    if let Some(va) = in_code(handler as i64) { out.insert(va); }
                }
                let ncont = (h >> 4) & 3;
                for _ in 0..ncont {
                    let cont = if h & 8 != 0 { fh4_i(slice, &mut r) } else {
                        fh4_u(slice, &mut r).map(|v| v as i32)
                    };
                    if let Some(c) = cont {
                        // cont_rva form is an RVA; offset form is relative
                        // to the catching function (unknown here) and is
                        // only harvested when it also lands in code as RVA.
                        if h & 8 != 0 {
                            if let Some(va) = in_code(c as i64) { out.insert(va); }
                        }
                    }
                }
            }
        }
    }
    out.into_iter().collect()
}

fn gpr_index(reg: Register) -> Option<usize> {
    use Register::*;
    Some(match reg {
        RAX | EAX | AX | AL | AH => 0,
        RCX | ECX | CX | CL | CH => 1,
        RDX | EDX | DX | DL | DH => 2,
        RBX | EBX | BX | BL | BH => 3,
        RSP | ESP | SP | SPL => 4,
        RBP | EBP | BP | BPL => 5,
        RSI | ESI | SI | SIL => 6,
        RDI | EDI | DI | DIL => 7,
        R8 | R8D | R8W | R8L => 8,
        R9 | R9D | R9W | R9L => 9,
        R10 | R10D | R10W | R10L => 10,
        R11 | R11D | R11W | R11L => 11,
        R12 | R12D | R12W | R12L => 12,
        R13 | R13D | R13W | R13L => 13,
        R14 | R14D | R14W | R14L => 14,
        R15 | R15D | R15W | R15L => 15,
        _ => return Option::None,
    })
}

impl MappedPe {
    /// Parse PE64 headers directly from the mapped image in memory.
    pub unsafe fn from_memory(base: u64, bytes: *const u8, size: usize) -> Self {
        let mut pdata = Vec::new();
        let mut chained: Vec<bool> = Vec::new();
        let mut unwind_rvas: Vec<u32> = Vec::new();
        let mut eh_funcs = HashSet::new();
        let mut ro_ranges = Vec::new();
        let mut rw_ranges = Vec::new();
        let mut code_lo = base.saturating_add(0x1000);
        let mut code_hi = base.saturating_add(size as u64);
        let mut entry_va = 0u64;

        let slice = core::slice::from_raw_parts(bytes, size);
        if size >= 0x40 && &slice[0..2] == b"MZ" {
            let e_lfanew = u32::from_le_bytes(slice[0x3c..0x40].try_into().unwrap()) as usize;
            if e_lfanew + 24 + 240 <= size && &slice[e_lfanew..e_lfanew + 4] == b"PE\0\0" {
                let num_sec = u16::from_le_bytes(slice[e_lfanew + 6..e_lfanew + 8].try_into().unwrap()) as usize;
                let opt_size = u16::from_le_bytes(slice[e_lfanew + 20..e_lfanew + 22].try_into().unwrap()) as usize;
                let opt = e_lfanew + 24;
                let magic = u16::from_le_bytes(slice[opt..opt + 2].try_into().unwrap());
                if magic == 0x20b && opt + 112 + 32 <= size {
                    let entry_rva = u32::from_le_bytes(slice[opt + 16..opt + 20].try_into().unwrap()) as u64;
                    if entry_rva > 0 {
                        entry_va = base + entry_rva;
                    }
                    // DataDirectory[3] = Exception Directory (.pdata)
                    let dd_off = opt + 112 + 3 * 8;
                    let exc_rva = u32::from_le_bytes(slice[dd_off..dd_off + 4].try_into().unwrap()) as usize;
                    let exc_sz = u32::from_le_bytes(slice[dd_off + 4..dd_off + 8].try_into().unwrap()) as usize;
                    if exc_rva > 0 && exc_rva + exc_sz <= size {
                        let count = exc_sz / 12;
                        pdata.reserve(count);
                        for i in 0..count {
                            let off = exc_rva + i * 12;
                            let beg = u32::from_le_bytes(slice[off..off + 4].try_into().unwrap()) as u64;
                            let end = u32::from_le_bytes(slice[off + 4..off + 8].try_into().unwrap()) as u64;
                            let unw = u32::from_le_bytes(slice[off + 8..off + 12].try_into().unwrap()) as usize;
                            if beg < end && (end as usize) <= size {
                                pdata.push((base + beg, base + end));
                                let mut is_chained = false;
                                if unw > 0 && unw < size {
                                    let flags = (slice[unw] >> 3) & 0x1f;
                                    // UNW_FLAG_CHAININFO = 0x04: fragment of the
                                    // preceding primary function, not a new function.
                                    is_chained = (flags & 0x04) != 0;
                                    if (flags & 0x03) != 0 {
                                        eh_funcs.insert(base + beg);
                                    }
                                }
                                chained.push(is_chained);
                                unwind_rvas.push(unw as u32);
                            }
                        }
                        let mut paired: Vec<((u64, u64), bool, u32)> = pdata
                            .drain(..)
                            .zip(chained.drain(..))
                            .zip(unwind_rvas.drain(..))
                            .map(|((range, is_chained), unw)| (range, is_chained, unw))
                            .collect();
                        paired.sort_unstable_by_key(|&((lo, _), _, _)| lo);
                        for (range, is_chained, unw) in paired {
                            pdata.push(range);
                            chained.push(is_chained);
                            unwind_rvas.push(unw);
                        }
                    }
                    // Find executable section bounds
                    let sec_off = opt + opt_size;
                    let mut min_x = u64::MAX;
                    let mut max_x = 0u64;
                    for s in 0..num_sec {
                        let o = sec_off + s * 40;
                        if o + 40 > size {
                            break;
                        }
                        let vsize = u32::from_le_bytes(slice[o + 8..o + 12].try_into().unwrap()) as u64;
                        let rva = u32::from_le_bytes(slice[o + 12..o + 16].try_into().unwrap()) as u64;
                        let raw_sz = u32::from_le_bytes(slice[o + 16..o + 20].try_into().unwrap()) as u64;
                        let chars = u32::from_le_bytes(slice[o + 36..o + 40].try_into().unwrap());
                        let span = if vsize > 0 { vsize } else { raw_sz };
                        if (chars & 0x2000_0000) != 0 {
                            min_x = min_x.min(base + rva);
                            max_x = max_x.max(base + rva + span);
                        }
                        // IMAGE_SCN_MEM_WRITE = 0x8000_0000: non-writable sections (.text/.rdata/.pdata)
                        // never change concurrently during execution and need no ARM64 TSO barriers.
                        if span > 0 {
                            let lo = base + rva;
                            let hi = (base + rva + span).min(base + size as u64);
                            if lo < hi {
                                if (chars & 0x8000_0000) == 0 {
                                    ro_ranges.push((lo, hi));
                                } else if (chars & 0x2000_0000) == 0 {
                                    rw_ranges.push((lo, hi));
                                }
                            }
                        }
                    }
                    ro_ranges.sort_unstable_by_key(|&(lo, _)| lo);
                    rw_ranges.sort_unstable_by_key(|&(lo, _)| lo);
                    if min_x < max_x {
                        code_lo = min_x;
                        code_hi = max_x;
                    }
                }
            }
        }

        // Merge each primary range with its contiguous chained fragments
        // into one logical function range (verified on ROTTR.exe: all
        // 34,240 chained fragments are contiguous with the previous range,
        // giving 37,810 logical functions).
        let mut logical: Vec<(u64, u64)> = Vec::new();
        for (i, &(lo, hi)) in pdata.iter().enumerate() {
            if chained.get(i).copied().unwrap_or(false) {
                if let Some(last) = logical.last_mut() {
                    if last.1 == lo {
                        last.1 = hi;
                        continue;
                    }
                }
            }
            logical.push((lo, hi));
        }

        let eh_targets = parse_eh_targets(slice, base, code_lo, code_hi, &unwind_rvas);

        Self {
            base,
            bytes,
            size,
            pdata,
            logical,
            eh_funcs,
            eh_targets,
            ro_ranges,
            rw_ranges,
            code_lo,
            code_hi,
            entry_va,
        }
    }

    #[inline]
    pub fn contains_code(&self, va: u64) -> bool {
        va >= self.code_lo && va < self.code_hi
    }

    #[inline]
    pub fn is_eh_entry(&self, va: u64) -> bool {
        self.eh_funcs.contains(&va)
    }

    /// Return the `.pdata` `[lo, hi)` span containing `va`, if any.
    pub fn pdata_range_for(&self, va: u64) -> Option<(u64, u64)> {
        let idx = self.pdata.partition_point(|&(lo, _)| lo <= va);
        if idx == 0 {
            return None;
        }
        let (lo, hi) = self.pdata[idx - 1];
        if va >= lo && va < hi {
            Some((lo, hi))
        } else {
            None
        }
    }

    /// Return the logical-function `[lo, hi)` span containing `va`, if any.
    pub fn logical_range_for(&self, va: u64) -> Option<(u64, u64)> {
        let idx = self.logical.partition_point(|&(lo, _)| lo <= va);
        if idx == 0 {
            return None;
        }
        let (lo, hi) = self.logical[idx - 1];
        if va >= lo && va < hi {
            Some((lo, hi))
        } else {
            None
        }
    }

    /// True if `va` is the start of a logical function (primary range).
    pub fn is_logical_start(&self, va: u64) -> bool {
        self.logical.binary_search_by_key(&va, |&(lo, _)| lo).is_ok()
    }

    /// True if `v` plausibly starts a leaf function: in code, not int3
    /// padding, first instruction decodes.
    fn valid_leaf_entry(&self, v: u64) -> bool {
        if !self.contains_code(v) {
            return false;
        }
        match self.slice_from(v, 15) {
            Some(cb) if !cb.is_empty() && cb[0] != 0xcc => {
                let mut dec = Decoder::with_ip(64, cb, v, DecoderOptions::NONE);
                let ins = dec.decode();
                !ins.is_invalid() && ins.len() > 0
            }
            _ => false,
        }
    }

    /// Scan one decoded entry for outgoing targets that need their own
    /// compiled entry: direct near call targets and RIP-relative `lea`
    /// code addresses (function pointers taken by address) that are not
    /// logical-function starts, plus jmp/cond-branch targets that leave
    /// the entry's logical function for a non-start address (chained
    /// fragment starts and mid-fragment labels of another logical
    /// function dispatch by exact address and would otherwise AOT-miss).
    /// Branch targets inside the same logical function are internal
    /// blocks, already covered by that function's CFG.
    fn scan_entry_targets(&self, entry: u64, out: &mut BTreeSet<u64>) {
        let Ok(decoded) = decode_function(self, entry, 0) else {
            return;
        };
        let entry_logical = self.logical_range_for(entry);
        for ins in decoded.instructions.values() {
            match ins.flow_control() {
                FlowControl::Call
                | FlowControl::UnconditionalBranch
                | FlowControl::ConditionalBranch => {
                    if ins.op_count() == 1
                        && matches!(
                            ins.op0_kind(),
                            OpKind::NearBranch64 | OpKind::NearBranch32 | OpKind::NearBranch16
                        )
                    {
                        let t = ins.near_branch_target();
                        if self.is_logical_start(t) || !self.valid_leaf_entry(t) {
                            continue;
                        }
                        if ins.flow_control() == FlowControl::Call {
                            out.insert(t);
                        } else {
                            let t_logical = self.logical_range_for(t);
                            let internal = match (entry_logical, t_logical) {
                                (Some(a), Some(b)) => a == b,
                                // Leaf entry: branches inside its decode
                                // window are internal labels.
                                (None, None) => t >= entry && t < entry.saturating_add(65536),
                                _ => false,
                            };
                            if !internal {
                                out.insert(t);
                            }
                        }
                    }
                }
                _ => {}
            }
            if ins.mnemonic() == iced_x86::Mnemonic::Lea && ins.is_ip_rel_memory_operand() {
                let t = ins.ip_rel_memory_address();
                if !self.is_logical_start(t) && self.valid_leaf_entry(t) {
                    out.insert(t);
                }
            }
        }
        self.scan_jump_tables(entry, entry_logical, &decoded, out);
    }

    /// Switch jump tables: `lea base,[rip..]; mov edx,[base+idx*4+disp];
    /// add rdx,base; jmp rdx` (RVA table, disp = table offset from base)
    /// and the movsxd/offset and pointer-table variants. Case labels are
    /// internal to the logical function, so direct-branch harvest never
    /// sees them, but the indirect jmp dispatches by exact address and
    /// AOT-only mode misses (device log 2026-12-13 22:38: table[3] =
    /// 0x1403c5de6 inside 0x1403c5d60..0x1403c5e64, rbp=3). Harvest every
    /// validated table entry as its own compiled entry.
    fn scan_jump_tables(
        &self,
        entry: u64,
        entry_logical: Option<(u64, u64)>,
        decoded: &DecodedFunction,
        out: &mut BTreeSet<u64>,
    ) {
        let insns: Vec<&Instruction> = decoded.instructions.values().collect();
        let imm_of = |ins: &Instruction| -> Option<i64> {
            if ins.op_count() < 2 { return None; }
            Some(match ins.op_kind(1) {
                OpKind::Immediate8 => ins.immediate8() as i64,
                OpKind::Immediate16 => ins.immediate16() as i64,
                OpKind::Immediate32 => ins.immediate32() as i64,
                OpKind::Immediate64 => ins.immediate64() as i64,
                OpKind::Immediate8to16 => ins.immediate8to16() as i64,
                OpKind::Immediate8to32 => ins.immediate8to32() as i64,
                OpKind::Immediate8to64 => ins.immediate8to64(),
                OpKind::Immediate32to64 => ins.immediate32to64(),
                _ => return Option::None,
            })
        };
        for (i, ins) in insns.iter().enumerate() {
            if ins.flow_control() != FlowControl::IndirectBranch
                || ins.op_count() != 1
                || ins.op_kind(0) != OpKind::Register
            {
                continue;
            }
            let Some(jmp_reg) = gpr_index(ins.op_register(0)) else { continue };
            let start = i.saturating_sub(16);
            // Find the table load feeding the jmp register.
            for j in (start..i).rev() {
                let ld = insns[j];
                if !matches!(ld.mnemonic(), Mnemonic::Mov | Mnemonic::Movsxd)
                    || ld.op_count() < 2
                    || ld.op_kind(0) != OpKind::Register
                    || gpr_index(ld.op_register(0)) != Some(jmp_reg)
                    || ld.op_kind(1) != OpKind::Memory
                {
                    continue;
                }
                let (Some(base_reg), Some(idx_reg)) =
                    (gpr_index(ld.memory_base()), gpr_index(ld.memory_index()))
                else { continue };
                let scale = ld.memory_index_scale();
                if scale != 4 && scale != 8 { continue; }
                // lea base_reg, [rip+..] before the load.
                let mut lea_target = None;
                for k in (start..j).rev() {
                    let a = insns[k];
                    if a.mnemonic() == Mnemonic::Lea
                        && a.op_count() >= 2
                        && a.op_kind(0) == OpKind::Register
                        && gpr_index(a.op_register(0)) == Some(base_reg)
                        && a.is_ip_rel_memory_operand()
                    {
                        lea_target = Some(a.ip_rel_memory_address());
                        break;
                    }
                }
                // No lea: base_reg holds the image base (MSVC keeps it in
                // r15 in ROTTR: `mov ecx,[r15+rax*4+0x19c8b8]; add rcx,r15;
                // jmp rcx`, case 0x14019c44b, device log 2026-12-13 22:51).
                // Displacement is then the table RVA and entries are RVAs
                // from the image base; the in-logical-function entry
                // validation below rejects non-image-base bases.
                let lea = lea_target.unwrap_or(self.base);
                // RVA/offset tables add the base back after the load.
                let has_add = insns[j + 1..i].iter().any(|a| {
                    a.mnemonic() == Mnemonic::Add
                        && a.op_count() >= 2
                        && a.op_kind(0) == OpKind::Register
                        && gpr_index(a.op_register(0)) == Some(jmp_reg)
                        && a.op_kind(1) == OpKind::Register
                        && gpr_index(a.op_register(1)) == Some(base_reg)
                });
                if scale == 4 && !has_add { continue; }
                // Bound from cmp idx, imm before the jmp (ja/jb guard).
                let mut count: Option<usize> = None;
                for a in &insns[start..i] {
                    if a.mnemonic() == Mnemonic::Cmp
                        && a.op_count() >= 2
                        && a.op_kind(0) == OpKind::Register
                        && gpr_index(a.op_register(0)) == Some(idx_reg)
                    {
                        if let Some(imm) = imm_of(a) {
                            if (0..=4096).contains(&imm) {
                                count = Some(imm as usize + 1);
                            }
                        }
                    }
                }
                let table = lea.wrapping_add(ld.memory_displacement64());
                let max = count.unwrap_or(2048).min(4096);
                for n in 0..max {
                    let Some(bytes) = self.slice_from(table + (n as u64) * (scale as u64), scale as usize)
                    else { break };
                    if bytes.len() < scale as usize { break; }
                    let target = if scale == 8 {
                        u64::from_le_bytes(bytes.try_into().unwrap())
                    } else if ld.mnemonic() == Mnemonic::Movsxd {
                        lea.wrapping_add(i32::from_le_bytes(bytes.try_into().unwrap()) as i64 as u64)
                    } else {
                        lea + u32::from_le_bytes(bytes.try_into().unwrap()) as u64
                    };
                    let plausible = self.valid_leaf_entry(target)
                        && match entry_logical {
                            Some((lo, hi)) => target >= lo && target < hi,
                            None => target.abs_diff(entry) < 1_048_576,
                        };
                    if plausible {
                        out.insert(target);
                    } else if count.is_none() {
                        break;
                    }
                }
                break;
            }
        }
    }

    /// AOT harvest closure. Leaf helpers have no unwind entry, so
    /// `.pdata`-only harvest misses them and AOT-only mode traps:
    /// - vtable-referenced leaf `mov al,1; ret` 0x140b39b40
    ///   (device log 2026-12-13 22:13, 50 misses, then crash);
    /// - direct-call-only leaf 0x140cc7748 (`xor eax,eax; cmp [global],eax;
    ///   setne al; ret`, 3 direct callers, zero pointer refs;
    ///   device log 2026-12-13 22:22, 50 misses, then crash).
    /// Harvest therefore = logical-function starts (primary `.pdata`
    /// ranges; chained fragments compile as part of their logical
    /// function) + entry point + aligned code pointers in non-writable
    /// AND writable sections (vtables; some live in `.data`, e.g. thunk
    /// 0x140bcc080 `xor edx,edx; jmp` referenced only from `.data`
    /// 0x10c17b8, device log 2026-12-13 23:42 after swapchain creation —
    /// exe check: 413 non-start code-pointer targets in `.data`) that
    /// are not logical starts + closure over
    /// direct call/jmp/cond and RIP-relative `lea` targets found by
    /// decoding every harvested entry, iterated until no new leaf
    /// appears (leaves call leaves). Switch jump-table case labels and
    /// EH catch funclets are harvested too (scan_jump_tables /
    /// parse_eh_targets): both dispatch by exact internal address.
    /// Remaining uncovered indirect targets trap/log as named misses.
    pub fn harvest_targets(&self) -> Vec<u64> {
        let mut set: BTreeSet<u64> = self.logical.iter().map(|&(lo, _)| lo)
            .filter(|&lo| self.contains_code(lo)).collect();
        if self.valid_leaf_entry(self.entry_va) {
            set.insert(self.entry_va);
        }
        for &t in &self.eh_targets {
            if self.valid_leaf_entry(t) {
                set.insert(t);
            }
        }
        for &(lo, hi) in self.ro_ranges.iter().chain(self.rw_ranges.iter()) {
            if lo >= self.code_lo && lo < self.code_hi { continue; } // skip .text itself
            let mut va = lo;
            while va + 8 <= hi {
                if let Some(b) = self.slice_from(va, 8) {
                    if b.len() == 8 {
                        let v = u64::from_le_bytes(b.try_into().unwrap());
                        if !self.is_logical_start(v)
                            && !set.contains(&v)
                            && self.valid_leaf_entry(v)
                        {
                            set.insert(v);
                        }
                    }
                }
                va += 8;
            }
        }
        // Closure rounds: decode the frontier in parallel, add new leaves,
        // repeat with only the new leaves as frontier.
        let mut frontier: Vec<u64> = set.iter().copied().collect();
        loop {
            let jobs = std::thread::available_parallelism()
                .map(|n| n.get()).unwrap_or(4).clamp(1, 8);
            let chunk = frontier.len().div_ceil(jobs).max(1);
            let found: Vec<BTreeSet<u64>> = std::thread::scope(|scope| {
                let handles: Vec<_> = frontier.chunks(chunk).map(|part| {
                    scope.spawn(move || {
                        let mut out = BTreeSet::new();
                        for &entry in part {
                            self.scan_entry_targets(entry, &mut out);
                        }
                        out
                    })
                }).collect();
                handles.into_iter().map(|h| h.join().unwrap_or_default()).collect()
            });
            let mut new_frontier: Vec<u64> = Vec::new();
            for part in found {
                for t in part {
                    if set.insert(t) {
                        new_frontier.push(t);
                    }
                }
            }
            if new_frontier.is_empty() {
                break;
            }
            frontier = new_frontier;
        }
        set.into_iter().collect()
    }

    #[inline]
    pub fn slice_from(&self, va: u64, max_len: usize) -> Option<&[u8]> {
        if va < self.base {
            return None;
        }
        let off = (va - self.base) as usize;
        if off >= self.size {
            return None;
        }
        let avail = (self.size - off).min(max_len);
        Some(unsafe { core::slice::from_raw_parts(self.bytes.add(off), avail) })
    }
}

#[derive(Debug)]
pub struct DecodedFunction {
    pub entry: u64,
    pub bound_lo: u64,
    pub bound_hi: u64,
    pub instructions: BTreeMap<u64, Instruction>,
    /// Basic-block entry PCs (entry + all internal branch targets + post-branch fallthroughs).
    pub block_starts: BTreeSet<u64>,
    /// Non-writable PE section `[lo, hi)` ranges from the owning image.
    pub ro_ranges: Vec<(u64, u64)>,
}

/// Decode a bounded CFG starting at `entry` using `iced-x86`.
pub fn decode_function(pe: &MappedPe, entry: u64, stop_pc: u64) -> Result<DecodedFunction, String> {
    if !pe.contains_code(entry) {
        return Err(format!("entry 0x{entry:x} outside code range 0x{:x}..0x{:x}", pe.code_lo, pe.code_hi));
    }

    // Use the logical-function range (primary + chained fragments) if
    // available; otherwise a bounded 64 KiB leaf window. Bounding to a
    // single chained fragment split one logical function into separately
    // dispatched pieces and AOT-missed on branches back into the middle
    // of another fragment (0x1403c6bf7, device log 2026-12-13 22:31).
    let (bound_lo, bound_hi) = if let Some((lo, hi)) = pe.logical_range_for(entry) {
        (lo, hi.min(pe.code_hi))
    } else {
        (entry, entry.saturating_add(65536).min(pe.code_hi))
    };

    // Logical functions (primary + chained fragments) span up to ~29 KiB
    // in ROTTR.exe; 4096 split them mid-function into tail dispatches to
    // unharvested successors. Mega-functions still split at 16384.
    const MAX_INSNS: usize = 16384;
    let mut instructions: BTreeMap<u64, Instruction> = BTreeMap::new();
    let mut block_starts: BTreeSet<u64> = BTreeSet::new();
    let mut queue: VecDeque<u64> = VecDeque::new();

    block_starts.insert(entry);
    queue.push_back(entry);

    'outer: while let Some(mut pc) = queue.pop_front() {
        while !instructions.contains_key(&pc) {
            if pc < bound_lo || pc >= bound_hi {
                break;
            }
            if instructions.len() >= MAX_INSNS {
                // Split mega-functions (e.g. RE Engine 450-580 KB reflection/init functions) into
                // fast bounded chunks; any undecoded successor becomes a conservative tail-exit.
                break 'outer;
            }
            let Some(bytes) = pe.slice_from(pc, 15) else {
                break;
            };
            let mut dec = Decoder::with_ip(64, bytes, pc, DecoderOptions::NONE);
            let ins = dec.decode();
            if ins.is_invalid() || ins.len() == 0 {
                break;
            }
            let next_pc = ins.next_ip();
            instructions.insert(pc, ins);

            // Cold-prefix checkpoint terminates this block explicitly.
            if stop_pc != 0 && pc == stop_pc {
                break;
            }

            match ins.flow_control() {
                FlowControl::Next => {
                    pc = next_pc;
                }
                FlowControl::UnconditionalBranch => {
                    if ins.op_count() == 1
                        && matches!(ins.op0_kind(), OpKind::NearBranch64 | OpKind::NearBranch32 | OpKind::NearBranch16)
                    {
                        let target = ins.near_branch_target();
                        if target >= bound_lo && target < bound_hi {
                            block_starts.insert(target);
                            if !instructions.contains_key(&target) {
                                queue.push_back(target);
                            }
                        }
                    }
                    break;
                }
                FlowControl::ConditionalBranch => {
                    let target = ins.near_branch_target();
                    if target >= bound_lo && target < bound_hi {
                        block_starts.insert(target);
                        if !instructions.contains_key(&target) {
                            queue.push_back(target);
                        }
                    }
                    if next_pc >= bound_lo && next_pc < bound_hi {
                        block_starts.insert(next_pc);
                        if !instructions.contains_key(&next_pc) {
                            queue.push_back(next_pc);
                        }
                    }
                    break;
                }
                FlowControl::Call | FlowControl::IndirectCall => {
                    // Calls return to next_pc (unless the callee doesn't return; safe to decode fallthrough).
                    if next_pc >= bound_lo && next_pc < bound_hi {
                        block_starts.insert(next_pc);
                        pc = next_pc;
                    } else {
                        break;
                    }
                }
                FlowControl::Interrupt => {
                    // Treat single mid-function `int3` (e.g. Unity DebugBreak) as fallthrough,
                    // while stopping at multi-byte `0xCC` inter-function padding.
                    if ins.mnemonic() == iced_x86::Mnemonic::Int3
                        && next_pc >= bound_lo
                        && next_pc < bound_hi
                        && pe.slice_from(next_pc, 1).map(|b| b[0] != 0xCC).unwrap_or(false)
                    {
                        pc = next_pc;
                    } else {
                        break;
                    }
                }
                FlowControl::Return | FlowControl::IndirectBranch | FlowControl::Exception => {
                    break;
                }
                FlowControl::XbeginXabortXend => {
                    pc = next_pc;
                }
            }
        }
    }

    if !instructions.contains_key(&entry) {
        return Err(format!("failed to decode entry instruction at 0x{entry:x}"));
    }

    Ok(DecodedFunction {
        entry,
        bound_lo,
        bound_hi,
        instructions,
        block_starts,
        ro_ranges: pe.ro_ranges.clone(),
    })
}
