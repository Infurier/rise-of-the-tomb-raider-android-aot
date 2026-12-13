//! PE64 `.pdata` unwind-range parser & `iced-x86` CFG function decoder.
//! Operates directly on the user's mapped PE image in RAM (zero game bytes in repo).

use iced_x86::{Decoder, DecoderOptions, FlowControl, Instruction, OpKind};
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
    /// Sorted non-writable PE section `[lo, hi)` ranges (`.text`, `.rdata`, `.pdata`) — immutable at runtime.
    pub ro_ranges: Vec<(u64, u64)>,
    pub code_lo: u64,
    pub code_hi: u64,
    /// AddressOfEntryPoint (absolute VA), 0 if absent. Harvested explicitly:
    /// the entry stub may sit just past a `.pdata` range (ROTTR entry
    /// 0x140cc7170 follows the 0x140cc7004..0x140cc7170 CRT function).
    pub entry_va: u64,
}
unsafe impl Send for MappedPe {}
unsafe impl Sync for MappedPe {}

impl MappedPe {
    /// Parse PE64 headers directly from the mapped image in memory.
    pub unsafe fn from_memory(base: u64, bytes: *const u8, size: usize) -> Self {
        let mut pdata = Vec::new();
        let mut chained: Vec<bool> = Vec::new();
        let mut eh_funcs = HashSet::new();
        let mut ro_ranges = Vec::new();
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
                            }
                        }
                        let mut paired: Vec<((u64, u64), bool)> =
                            pdata.drain(..).zip(chained.drain(..)).collect();
                        paired.sort_unstable_by_key(|&((lo, _), _)| lo);
                        for (range, is_chained) in paired {
                            pdata.push(range);
                            chained.push(is_chained);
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
                        if (chars & 0x8000_0000) == 0 && span > 0 {
                            let lo = base + rva;
                            let hi = (base + rva + span).min(base + size as u64);
                            if lo < hi {
                                ro_ranges.push((lo, hi));
                            }
                        }
                    }
                    ro_ranges.sort_unstable_by_key(|&(lo, _)| lo);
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

        Self {
            base,
            bytes,
            size,
            pdata,
            logical,
            eh_funcs,
            ro_ranges,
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
    /// sections (vtables) that are not logical starts + closure over
    /// direct call/jmp/cond and RIP-relative `lea` targets found by
    /// decoding every harvested entry, iterated until no new leaf
    /// appears (leaves call leaves). Indirect targets with no static
    /// reference (jump tables, EH funclets) are not covered yet and
    /// trap/log as misses.
    pub fn harvest_targets(&self) -> Vec<u64> {
        let mut set: BTreeSet<u64> = self.logical.iter().map(|&(lo, _)| lo)
            .filter(|&lo| self.contains_code(lo)).collect();
        if self.valid_leaf_entry(self.entry_va) {
            set.insert(self.entry_va);
        }
        for &(lo, hi) in &self.ro_ranges {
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
