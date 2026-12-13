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
    /// Every executable section `[lo, hi)` (not just `.text`): `code_lo..code_hi`
    /// is only their span, and a non-executable section between two code
    /// sections must not count as code or be skipped by the pointer scan.
    pub exec_ranges: Vec<(u64, u64)>,
    /// Structured PE entry targets (see `parse_structured_targets`): exports,
    /// TLS callbacks, DIR64 base-relocation code pointers (exact slots, so
    /// unaligned and in-`.text` imm64 pointers are covered without raw-scan
    /// false positives), and load-config guard/SEH/EH-continuation tables.
    pub structured_targets: Vec<u64>,
    /// IAT slots (absolute VAs) of setjmp-family imports, plus `jmp [slot]`
    /// thunks to them. A longjmp resumes at the exact return address of the
    /// setjmp call (runtime `w64_jit_longjmp` -> `w64_jit_call_raw`), so those
    /// mid-function resume addresses need their own compiled entries
    /// (ROTTR: 7 `call __intrinsic_setjmp` sites, none previously harvested).
    pub resume_slots: Vec<u64>,
    pub resume_thunks: Vec<u64>,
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

/// Parse EH dispatch targets from unwind info (mirrors runtime eh64.c, plus
/// the classes eh64 does not dispatch today so AOT stays complete if it
/// learns to): language handler RVA, C++ catch funclets, FH3/FH4
/// destructor (unwind-map) funclets, FH4 continuations in both RVA and
/// function-offset form, and inline SEH scope-table filter/jump targets.
/// UNW_FLAG_UHANDLER-only ranges count too (ROTTR: 115 of them, 113 with
/// FH3 FuncInfo whose destructor funclets were previously unharvested;
/// 447 of 513 FH3 destructor funclets and 18 of 26 SEH scope targets were
/// missing from the old harvest). GS handler data (cookie offset + flags,
/// not an RVA) fails every validation below and contributes only the
/// handler itself; GS+EH/GS+SEH wrappers carry real FuncInfo/scope data
/// in the same place and parse normally.
fn parse_eh_targets(
    slice: &[u8],
    base: u64,
    code_lo: u64,
    code_hi: u64,
    ranges: &[(u64, u64)],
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
    for (i, &unw) in unwind_rvas.iter().enumerate() {
        let Some(&(beg, end)) = ranges.get(i) else { continue };
        let (beg_rva, end_rva) = ((beg - base) as u32, (end - base) as u32);
        let Some(&ver_flags) = slice.get(unw as usize) else { continue };
        let flags = (ver_flags >> 3) & 0x1f;
        if flags & 0x03 == 0 { continue; } // neither EHANDLER nor UHANDLER
        let Some(&ncodes) = slice.get(unw as usize + 2) else { continue };
        let hd = unw + 4 + (((ncodes as u32 + 1) & !1) * 2);
        let Some(handler) = rd_u32(slice, hd) else { continue };
        if let Some(va) = in_code(handler as i64) { out.insert(va); }
        let Some(lsda) = rd_u32(slice, hd + 4) else { continue };
        if lsda == 0 { continue; }
        // Inline SEH scope table (__C_specific_handler / GS+SEH): the word
        // after the handler is a count, then {begin,end,filter,jump} RVA
        // entries inside this unwind range. Filter 0/1 is a constant, not
        // code. Strict in-range validation keeps GS cookie data out.
        if (1..=64).contains(&lsda)
            && (0..lsda).all(|k| {
                let e = hd + 8 + 16 * k;
                match (rd_u32(slice, e), rd_u32(slice, e + 4)) {
                    (Some(b), Some(en)) => b >= beg_rva && b <= en && en <= end_rva,
                    _ => false,
                }
            })
        {
            for k in 0..lsda {
                let e = hd + 8 + 16 * k;
                for off in [8u32, 12] {
                    if let Some(t) = rd_u32(slice, e + off) {
                        if let Some(va) = in_code(t as i64) { out.insert(va); }
                    }
                }
            }
            continue;
        }
        // FuncInfo lives in .rdata; a small word here is GS cookie data.
        if lsda < 0x1000 || lsda as usize >= slice.len()
            || (base + (lsda as u64) >= code_lo && base + (lsda as u64) < code_hi)
        {
            continue;
        }
        // FH3 FuncInfo?
        if let Some(magic) = rd_u32(slice, lsda) {
            if magic & !0xfu32 == 0x1993_0520 {
                // Destructor funclets: unwind map {to_state, action} pairs.
                if let (Some(max_state), Some(umap)) =
                    (rd_i32(slice, lsda as i32 + 4), rd_i32(slice, lsda as i32 + 8))
                {
                    if (0..=4096).contains(&max_state) && umap > 0 {
                        for k in 0..max_state {
                            if let Some(a) = rd_i32(slice, umap + 8 * k + 4) {
                                if let Some(va) = in_code(a as i64) { out.insert(va); }
                            }
                        }
                    }
                }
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
        // FH4 compressed (validate strictly; GS data must not parse).
        // Separated code segments (hdr & 2) still carry the unwind/try
        // maps before the IP map, so harvest those instead of bailing.
        let mut p = lsda;
        let Some(&hdr) = slice.get(p as usize) else { continue };
        p += 1;
        if hdr & 0x80 != 0 { continue; }
        let mut ok = true;
        if hdr & 0x04 != 0 { ok &= fh4_u(slice, &mut p).is_some(); }
        let mut umap = 0i32;
        if hdr & 0x08 != 0 {
            match fh4_i(slice, &mut p) { Some(v) => umap = v, None => ok = false }
        }
        let mut trymap = 0i32;
        if hdr & 0x10 != 0 {
            match fh4_i(slice, &mut p) { Some(v) => trymap = v, None => ok = false }
        }
        if !ok || (umap <= 0 && trymap <= 0) { continue; }
        // Destructor funclets: compressed count, then entries of
        // (type|next<<2, [action RVA, [object offset]]); type 0 = none,
        // 1/2 = dtor with object/pointer offset, 3 = direct funclet.
        if umap > 0 && rd_u32(slice, umap as u32).is_some() {
            let mut q = umap as u32;
            if let Some(n) = fh4_u(slice, &mut q) {
                if n <= 4096 {
                    for _ in 0..n {
                        let Some(tn) = fh4_u(slice, &mut q) else { break };
                        match tn & 3 {
                            1 | 2 => {
                                if let Some(a) = fh4_i(slice, &mut q) {
                                    if let Some(va) = in_code(a as i64) { out.insert(va); }
                                }
                                let _ = fh4_u(slice, &mut q);
                            }
                            3 => {
                                if let Some(a) = fh4_i(slice, &mut q) {
                                    if let Some(va) = in_code(a as i64) { out.insert(va); }
                                }
                            }
                            _ => {}
                        }
                    }
                }
            }
        }
        if trymap <= 0 || rd_u32(slice, trymap as u32).is_none() { continue; }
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
                        // RVA form, or offset from this unwind range's
                        // begin (exactly how eh64 resumes: fn + cont).
                        let rva = if h & 8 != 0 { c as i64 } else { beg_rva as i64 + c as i64 };
                        if let Some(va) = in_code(rva) { out.insert(va); }
                    }
                }
            }
        }
    }
    out.into_iter().collect()
}

/// Structured PE entry targets from the data directories, for the exe and
/// every guest DLL alike: export address table (leaf exports have no
/// `.pdata` and no pointer reference, only an RVA here), TLS callbacks,
/// DIR64 base-relocation code pointers, and load-config tables (CFG
/// address-taken functions, longjmp targets, EH continuations, SEH
/// handlers, guard check/dispatch routines). Delay imports name no guest
/// code (their IAT is HLE; the guest delay-load helper is reached by
/// direct call), and CRT `.CRT$X*` initializers are merged into `.rdata`
/// pointer arrays in a linked image, so both are covered by the closure
/// and pointer scans. Every candidate is re-validated by the caller.
fn parse_structured_targets(
    slice: &[u8],
    base: u64,
    code_lo: u64,
    code_hi: u64,
    dirs: &[(u32, u32)],
) -> Vec<u64> {
    let mut out: BTreeSet<u64> = BTreeSet::new();
    let in_code = |va: u64| va >= code_lo && va < code_hi;
    let rd64 = |rva: u32| -> Option<u64> {
        slice.get(rva as usize..rva as usize + 8)
            .map(|b| u64::from_le_bytes(b.try_into().unwrap()))
    };
    let dir = |i: usize| dirs.get(i).copied().unwrap_or((0, 0));
    // Exports (skip forwarder strings inside the export directory).
    let (exp, exp_sz) = dir(0);
    if exp > 0 {
        if let (Some(nfun), Some(funcs)) = (rd_u32(slice, exp + 20), rd_u32(slice, exp + 28)) {
            for i in 0..nfun.min(1_000_000) {
                if let Some(rva) = rd_u32(slice, funcs + 4 * i) {
                    let va = base + rva as u64;
                    if rva > 0 && !(exp..exp + exp_sz).contains(&rva) && in_code(va) {
                        out.insert(va);
                    }
                }
            }
        }
    }
    // TLS callbacks: null-terminated VA array.
    let (tls, _) = dir(9);
    if tls > 0 {
        if let Some(cb) = rd64(tls + 24) {
            if cb >= base {
                for i in 0..256u32 {
                    match rd64((cb - base) as u32 + 8 * i) {
                        Some(v) if v != 0 => { if in_code(v) { out.insert(v); } }
                        _ => break,
                    }
                }
            }
        }
    }
    // Base relocations: DIR64 slots are the exact absolute pointers of the
    // image, including unaligned slots and imm64s inside code that the
    // aligned non-code pointer scan cannot see.
    let (rel, rel_sz) = dir(5);
    let mut o = rel;
    while rel > 0 && o + 8 <= rel + rel_sz {
        let (Some(page), Some(bsz)) = (rd_u32(slice, o), rd_u32(slice, o + 4)) else { break };
        if bsz < 8 { break; }
        for k in 0..(bsz - 8) / 2 {
            let e = (o + 8 + 2 * k) as usize;
            let Some(b) = slice.get(e..e + 2) else { break };
            let v = u16::from_le_bytes(b.try_into().unwrap());
            if v >> 12 == 10 {
                if let Some(t) = rd64(page + (v & 0xfff) as u32) {
                    if in_code(t) { out.insert(t); }
                }
            }
        }
        o += bsz;
    }
    // Load config (PE32+ offsets; each field only when the directory is
    // large enough to carry it).
    let (lc, lc_sz) = dir(10);
    if lc > 0 {
        let field = |off: u32| -> Option<u64> {
            if off + 8 <= lc_sz { rd64(lc + off) } else { None }
        };
        // Function-pointer slots: the field points at a slot holding code.
        for off in [0x70u32, 0x78, 0xd8, 0xe8, 0x118, 0x120, 0x128, 0x130, 0x138] {
            if let Some(slot) = field(off) {
                if slot >= base {
                    if let Some(t) = rd64((slot - base) as u32) {
                        if in_code(t) { out.insert(t); }
                    }
                }
            }
        }
        if let Some(t) = field(0xd0) { if in_code(t) { out.insert(t); } } // GuardRF failure routine
        let guard_flags = if lc_sz >= 0x94 { rd_u32(slice, lc + 0x90).unwrap_or(0) } else { 0 };
        // RVA tables: SEH handlers, CFG functions (stride from GuardFlags),
        // longjmp targets, EH continuations.
        let tables = [
            (0x60u32, 0x68u32, 4u32),
            (0x80, 0x88, 4 + ((guard_flags >> 28) & 0xf)),
            (0xb0, 0xb8, 4),
            (0x108, 0x110, 4),
        ];
        for (t_off, c_off, stride) in tables {
            if let (Some(table), Some(count)) = (field(t_off), field(c_off)) {
                if table >= base && stride >= 4 {
                    for i in 0..count.min(1_000_000) as u32 {
                        if let Some(rva) = rd_u32(slice, (table - base) as u32 + stride * i) {
                            let va = base + rva as u64;
                            if rva > 0 && in_code(va) { out.insert(va); }
                        }
                    }
                }
            }
        }
    }
    out.into_iter().collect()
}

/// IAT slots of setjmp-family imports (normal and delay imports) plus the
/// `jmp [slot]` thunks that reach them, so the closure can harvest the
/// exact mid-function addresses a longjmp resumes at.
fn parse_resume_imports(
    slice: &[u8],
    base: u64,
    code_lo: u64,
    code_hi: u64,
    dirs: &[(u32, u32)],
) -> (Vec<u64>, Vec<u64>) {
    const NAMES: [&str; 6] = [
        "__intrinsic_setjmp", "_setjmp", "setjmp", "__setjmp", "_setjmp3", "__sigsetjmp",
    ];
    let rd64 = |rva: u32| -> Option<u64> {
        slice.get(rva as usize..rva as usize + 8)
            .map(|b| u64::from_le_bytes(b.try_into().unwrap()))
    };
    let name_at = |rva: u32| -> String {
        match slice.get(rva as usize..) {
            Some(b) => {
                let end = b.iter().take(128).position(|&c| c == 0).unwrap_or(0);
                String::from_utf8_lossy(&b[..end]).into_owned()
            }
            None => String::new(),
        }
    };
    let mut slots: BTreeSet<u64> = BTreeSet::new();
    let walk = |int_rva: u32, iat_rva: u32, slots: &mut BTreeSet<u64>| {
        for i in 0..8192u32 {
            let Some(v) = rd64(int_rva + 8 * i) else { break };
            if v == 0 { break; }
            if v >> 63 == 0 && NAMES.contains(&name_at((v & 0x7fff_ffff) as u32 + 2).as_str()) {
                slots.insert(base + (iat_rva + 8 * i) as u64);
            }
        }
    };
    let dir = |i: usize| dirs.get(i).copied().unwrap_or((0, 0));
    let (imp, _) = dir(1);
    for d in 0..1024u32 {
        if imp == 0 { break; }
        let o = imp + 20 * d;
        let (Some(oft), Some(name), Some(ft)) =
            (rd_u32(slice, o), rd_u32(slice, o + 12), rd_u32(slice, o + 16)) else { break };
        if name == 0 { break; }
        walk(if oft != 0 { oft } else { ft }, ft, &mut slots);
    }
    let (delay, _) = dir(13);
    for d in 0..1024u32 {
        if delay == 0 { break; }
        let o = delay + 32 * d;
        let (Some(attrs), Some(name), Some(iat), Some(int)) = (
            rd_u32(slice, o), rd_u32(slice, o + 4),
            rd_u32(slice, o + 12), rd_u32(slice, o + 16),
        ) else { break };
        if name == 0 { break; }
        // attrs bit 0: fields are RVAs; otherwise legacy VAs.
        let to_rva = |v: u32| if attrs & 1 != 0 { v } else { (v as u64).saturating_sub(base) as u32 };
        walk(to_rva(int), to_rva(iat), &mut slots);
    }
    // jmp qword [rip+disp32] thunks to those slots, anywhere in code.
    let mut thunks: BTreeSet<u64> = BTreeSet::new();
    if !slots.is_empty() && code_lo >= base {
        let (lo, hi) = ((code_lo - base) as usize, ((code_hi - base) as usize).min(slice.len()));
        for i in lo..hi.saturating_sub(6) {
            if slice[i] == 0xff && slice[i + 1] == 0x25 {
                let disp = i32::from_le_bytes(slice[i + 2..i + 6].try_into().unwrap()) as i64;
                let slot = (base + i as u64 + 6).wrapping_add(disp as u64);
                if slots.contains(&slot) { thunks.insert(base + i as u64); }
            }
        }
    }
    (slots.into_iter().collect(), thunks.into_iter().collect())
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
        let mut exec_ranges: Vec<(u64, u64)> = Vec::new();
        let mut dirs: Vec<(u32, u32)> = Vec::new();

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
                    // All 16 data directories (harvest reads exports,
                    // imports, relocations, TLS, load config, delay imports).
                    for i in 0..16 {
                        let o = opt + 112 + i * 8;
                        if o + 8 <= size {
                            dirs.push((
                                u32::from_le_bytes(slice[o..o + 4].try_into().unwrap()),
                                u32::from_le_bytes(slice[o + 4..o + 8].try_into().unwrap()),
                            ));
                        }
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
                        if (chars & 0x2000_0000) != 0 && span > 0 {
                            min_x = min_x.min(base + rva);
                            max_x = max_x.max(base + rva + span);
                            exec_ranges.push((base + rva, (base + rva + span).min(base + size as u64)));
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
                    exec_ranges.sort_unstable_by_key(|&(lo, _)| lo);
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

        let eh_targets = parse_eh_targets(slice, base, code_lo, code_hi, &pdata, &unwind_rvas);
        let structured_targets = parse_structured_targets(slice, base, code_lo, code_hi, &dirs);
        let (resume_slots, resume_thunks) =
            parse_resume_imports(slice, base, code_lo, code_hi, &dirs);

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
            exec_ranges,
            structured_targets,
            resume_slots,
            resume_thunks,
            entry_va,
        }
    }

    #[inline]
    pub fn contains_code(&self, va: u64) -> bool {
        if self.exec_ranges.is_empty() {
            return va >= self.code_lo && va < self.code_hi;
        }
        self.exec_ranges.iter().any(|&(lo, hi)| va >= lo && va < hi)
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
                            // Internal labels are CFG blocks, unless the
                            // decode never reached them (MAX_INSNS split
                            // of a mega-function): compiled code then
                            // tail-dispatches there by exact address.
                            if !internal || !decoded.block_starts.contains(&t) {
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
            // Absolute code address in an immediate (mov reg, imm64 fn;
            // imm32 only for mov, so low-base images do not turn every
            // constant into an entry). ROTTR has none (zero .text
            // relocations); guest DLLs may.
            for op in 0..ins.op_count() {
                let t = match ins.op_kind(op) {
                    OpKind::Immediate64 => Some(ins.immediate64()),
                    OpKind::Immediate32 if ins.mnemonic() == Mnemonic::Mov => {
                        Some(ins.immediate32() as u64)
                    }
                    _ => None,
                };
                if let Some(t) = t {
                    if !self.is_logical_start(t) && self.valid_leaf_entry(t) {
                        out.insert(t);
                    }
                }
            }
            // setjmp resume: longjmp re-enters at this call's exact return
            // address, direct thunk or through the IAT slot.
            if matches!(ins.flow_control(), FlowControl::Call | FlowControl::IndirectCall) {
                let direct = ins.op_count() == 1
                    && matches!(ins.op0_kind(), OpKind::NearBranch64 | OpKind::NearBranch32)
                    && self.resume_thunks.contains(&ins.near_branch_target());
                let indirect = ins.is_ip_rel_memory_operand()
                    && self.resume_slots.contains(&ins.ip_rel_memory_address());
                if (direct || indirect) && self.valid_leaf_entry(ins.next_ip()) {
                    out.insert(ins.next_ip());
                }
            }
            // Fallthrough the decode never reached (MAX_INSNS split, or a
            // conditional whose successor was cut): lower.rs tail-
            // dispatches to it by exact address.
            if matches!(
                ins.flow_control(),
                FlowControl::Next | FlowControl::Call | FlowControl::IndirectCall
                    | FlowControl::ConditionalBranch
            ) {
                let n = ins.next_ip();
                if n >= decoded.bound_lo && n < decoded.bound_hi
                    && !decoded.instructions.contains_key(&n)
                    && !self.is_logical_start(n)
                    && self.valid_leaf_entry(n)
                {
                    out.insert(n);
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
        // Bound hint from cmp idx, imm (ja guard) or and idx, mask. Only a
        // hint: the last cmp on the index register is not always the guard
        // (ROTTR 0x14038b150: unrelated cmp eax,1, guard is cmp ecx,0xa on
        // another register, so a hard cap harvested 2 of 11 cases), so
        // harvest_table also runs until the first implausible entry.
        let bound = |from: usize, to: usize, idx_reg: usize| -> Option<usize> {
            let mut count = None;
            for a in &insns[from..to] {
                if a.op_count() >= 2
                    && a.op_kind(0) == OpKind::Register
                    && gpr_index(a.op_register(0)) == Some(idx_reg)
                {
                    if let Some(imm) = imm_of(a) {
                        if a.mnemonic() == Mnemonic::Cmp && (0..=4096).contains(&imm) {
                            count = Some(imm as usize + 1);
                        } else if a.mnemonic() == Mnemonic::And
                            && (1..=4096).contains(&imm) && (imm + 1) & imm == 0
                        {
                            count = Some(imm as usize + 1);
                        }
                    }
                }
            }
            count
        };
        // lea reg, [rip+..] in insns[from..to], latest first.
        let lea_of = |from: usize, to: usize, reg: usize| -> Option<u64> {
            insns[from..to].iter().rev().find_map(|a| {
                (a.mnemonic() == Mnemonic::Lea
                    && a.op_count() >= 2
                    && a.op_kind(0) == OpKind::Register
                    && gpr_index(a.op_register(0)) == Some(reg)
                    && a.is_ip_rel_memory_operand())
                .then(|| a.ip_rel_memory_address())
            })
        };
        for (i, ins) in insns.iter().enumerate() {
            if ins.flow_control() != FlowControl::IndirectBranch || ins.op_count() != 1 {
                continue;
            }
            let start = i.saturating_sub(24);
            // jmp qword [base+idx*8+disp] / [idx*8+abs]: absolute pointer
            // table, no load to find.
            if ins.op_kind(0) == OpKind::Memory {
                if let Some(idx_reg) = gpr_index(ins.memory_index()) {
                    if ins.memory_index_scale() == 8 {
                        let lea = match gpr_index(ins.memory_base()) {
                            Some(b) => lea_of(start, i, b).unwrap_or(self.base),
                            None => 0,
                        };
                        let table = lea.wrapping_add(ins.memory_displacement64());
                        self.harvest_table(entry, entry_logical, table, 8, 8, false, lea,
                            bound(start, i, idx_reg), out);
                    }
                }
                continue;
            }
            if ins.op_kind(0) != OpKind::Register { continue; }
            let Some(jmp_reg) = gpr_index(ins.op_register(0)) else { continue };
            // Find the table load feeding the jmp register.
            for j in (start..i).rev() {
                let ld = insns[j];
                if !matches!(ld.mnemonic(),
                        Mnemonic::Mov | Mnemonic::Movsxd | Mnemonic::Movsx | Mnemonic::Movzx)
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
                let size = ld.memory_size().size();
                if !matches!(size, 1 | 2 | 4 | 8) { continue; }
                let stride = (ld.memory_index_scale() as usize).max(size);
                // No lea: base_reg holds the image base (MSVC keeps it in
                // r15 in ROTTR: `mov ecx,[r15+rax*4+0x19c8b8]; add rcx,r15;
                // jmp rcx`, case 0x14019c44b, device log 2026-12-13 22:51).
                // Displacement is then the table RVA and entries are RVAs
                // from the image base; the entry validation in
                // harvest_table rejects non-image-base bases.
                let lea = lea_of(start, j, base_reg).unwrap_or(self.base);
                // RVA/offset tables add the base back after the load
                // (add reg,base or lea reg,[base+reg]).
                let has_add = insns[j + 1..i].iter().any(|a| {
                    a.op_count() >= 2
                        && a.op_kind(0) == OpKind::Register
                        && gpr_index(a.op_register(0)) == Some(jmp_reg)
                        && ((a.mnemonic() == Mnemonic::Add
                                && a.op_kind(1) == OpKind::Register
                                && gpr_index(a.op_register(1)) == Some(base_reg))
                            || (a.mnemonic() == Mnemonic::Lea
                                && gpr_index(a.memory_base()) == Some(base_reg)))
                });
                if size < 8 && !has_add { continue; }
                let signed = matches!(ld.mnemonic(), Mnemonic::Movsxd | Mnemonic::Movsx);
                let table = lea.wrapping_add(ld.memory_displacement64());
                self.harvest_table(entry, entry_logical, table, stride, size, signed, lea,
                    bound(start, i, idx_reg), out);
                break;
            }
        }
    }

    /// Harvest one switch table: `size`-byte entries at `stride`, absolute
    /// pointers (8) or RVA/signed offsets from `lea`. Scans the hinted
    /// count, then keeps going while entries stay local (same logical
    /// function, or near a leaf entry) so an undercounted cmp guard and
    /// contiguous sibling tables are both covered; entries inside the
    /// hinted count may be non-local code (cold-split cases).
    #[allow(clippy::too_many_arguments)]
    fn harvest_table(
        &self,
        entry: u64,
        entry_logical: Option<(u64, u64)>,
        table: u64,
        stride: usize,
        size: usize,
        signed: bool,
        lea: u64,
        count: Option<usize>,
        out: &mut BTreeSet<u64>,
    ) {
        let hinted = count.unwrap_or(0).min(4096);
        for n in 0..4096usize {
            let Some(bytes) = self.slice_from(table + (n * stride) as u64, size) else { break };
            if bytes.len() < size { break; }
            let mut raw = [0u8; 8];
            raw[..size].copy_from_slice(bytes);
            let v = u64::from_le_bytes(raw);
            let target = if size == 8 {
                v
            } else if signed {
                let shift = 64 - size * 8;
                lea.wrapping_add((((v << shift) as i64) >> shift) as u64)
            } else {
                lea.wrapping_add(v)
            };
            let local = self.valid_leaf_entry(target)
                && match entry_logical {
                    Some((lo, hi)) => target >= lo && target < hi,
                    None => target.abs_diff(entry) < 1_048_576,
                };
            if local || (n < hinted && self.valid_leaf_entry(target)) {
                out.insert(target);
            } else if n >= hinted {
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
    /// Harvest therefore = every `.pdata` range start (logical functions
    /// AND their CHAININFO fragments: a fragment is normally only reached
    /// inside its logical function, but with no JIT to fall back on an
    /// exact-address dispatch to one must not miss) + entry point +
    /// structured PE targets (exports/TLS/relocations/load config) +
    /// int3-padding boundaries (leaf functions nothing references
    /// statically) + aligned code pointers in non-writable
    /// AND writable sections (vtables; some live in `.data`, e.g. thunk
    /// 0x140bcc080 `xor edx,edx; jmp` referenced only from `.data`
    /// 0x10c17b8, device log 2026-12-13 23:42 after swapchain creation —
    /// exe check: 413 non-start code-pointer targets in `.data`) that
    /// are not logical starts + closure over
    /// direct call/jmp/cond and RIP-relative `lea` targets found by
    /// decoding every harvested entry, iterated until no new leaf
    /// appears (leaves call leaves), including immediate code addresses,
    /// setjmp resume addresses and undecoded split successors. Switch
    /// jump-table case labels and EH catch/destructor/SEH targets are
    /// harvested too (scan_jump_tables / parse_eh_targets): all dispatch
    /// by exact internal address. Speculative candidates are validated
    /// as decodable code here and skipped-with-log at compile time if
    /// they still fail, never failing the whole AOT lock. Remaining
    /// uncovered indirect targets trap/log as named misses.
    pub fn harvest_targets(&self) -> Vec<u64> {
        let mut set: BTreeSet<u64> = self.pdata.iter().map(|&(lo, _)| lo)
            .filter(|&lo| self.contains_code(lo)).collect();
        if self.valid_leaf_entry(self.entry_va) {
            set.insert(self.entry_va);
        }
        for &t in self.eh_targets.iter().chain(self.structured_targets.iter()) {
            if self.valid_leaf_entry(t) {
                set.insert(t);
            }
        }
        // Int3-padding boundaries: MSVC pads between functions/funclets,
        // so the address after a run of >= 2 int3s is an entry candidate
        // (a single 0xcc is usually an immediate/displacement byte).
        // ROTTR audit: 233 candidates the old harvest lacked, the gap
        // ones aligned leaf functions; table bytes that slip through are
        // decodable-checked here and skipped at compile if they fail.
        for &(lo, hi) in &self.exec_ranges {
            let Some(bytes) = self.slice_from(lo, (hi - lo) as usize) else { continue };
            let mut i = 0usize;
            while i < bytes.len() {
                if bytes[i] == 0xcc {
                    let mut j = i;
                    while j < bytes.len() && bytes[j] == 0xcc { j += 1; }
                    if j - i >= 2 && j < bytes.len() {
                        let t = lo + j as u64;
                        if !set.contains(&t) && self.valid_leaf_entry(t) {
                            set.insert(t);
                        }
                    }
                    i = j;
                } else {
                    i += 1;
                }
            }
        }
        for &(lo, hi) in self.ro_ranges.iter().chain(self.rw_ranges.iter()) {
            if self.exec_ranges.contains(&(lo, hi)) { continue; } // skip code sections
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
