//! W^X executable code arena (Android 10-15 SELinux & 16 KiB page safe) +
//! lock-free compiled-function lookup table.

use crate::cpu::SeNtFn64;
use std::collections::HashMap;
use std::ptr;
use std::sync::atomic::{AtomicPtr, AtomicU64, Ordering};
use std::sync::Mutex;

const CACHE_SLOTS: usize = 1 << 19; // 524,288 slots (~8 MiB, holds full 314k-function ROTTR AOT bundle)
const CACHE_MASK: usize = CACHE_SLOTS - 1;
const L1_SLOTS: usize = 8192; // 128 KiB per-thread direct-mapped cache; 1024 evicted hot functions every frame (101k AOT functions)
const L1_MASK: usize = L1_SLOTS - 1;
const CHUNK_SIZE: usize = 4 * 1024 * 1024; // 4 MiB W^X slabs

struct ThreadL1 {
    gen: u64,
    entries: [(u64, usize); L1_SLOTS],
}

thread_local! {
    static L1_CACHE: core::cell::UnsafeCell<ThreadL1> = const {
        core::cell::UnsafeCell::new(ThreadL1 {
            gen: 0,
            entries: [(0, 0); L1_SLOTS],
        })
    };
}

struct Slot {
    target: AtomicU64,
    fn_ptr: AtomicPtr<u8>,
}

pub struct CodeTable {
    slots: Box<[Slot]>,
    gen: AtomicU64,
    fallback: Mutex<HashMap<u64, usize>>,
}

impl CodeTable {
    pub fn new() -> Self {
        let mut v = Vec::with_capacity(CACHE_SLOTS);
        for _ in 0..CACHE_SLOTS {
            v.push(Slot {
                target: AtomicU64::new(0),
                fn_ptr: AtomicPtr::new(ptr::null_mut()),
            });
        }
        Self {
            slots: v.into_boxed_slice(),
            gen: AtomicU64::new(1),
            fallback: Mutex::new(HashMap::new()),
        }
    }

    #[inline(always)]
    fn hash(target: u64) -> usize {
        ((target.wrapping_mul(0x9E37_79B9_7F4A_7C15)) >> 45) as usize & CACHE_MASK
    }

    #[inline(always)]
    fn l1_idx(target: u64) -> usize {
        ((target.wrapping_mul(0x9E37_79B9_7F4A_7C15)) >> 51) as usize & L1_MASK
    }

    #[inline(always)]
    fn unpack(raw: usize) -> (SeNtFn64, bool) {
        let has_eh = (raw & 1) != 0;
        let func: SeNtFn64 = unsafe { core::mem::transmute(raw & !1usize) };
        (func, has_eh)
    }

    #[inline(always)]
    pub fn get_tagged(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        let cur_gen = self.gen.load(Ordering::Relaxed);
        let idx = Self::l1_idx(target);
        if let Some(hit) = L1_CACHE.with(|cell| unsafe {
            let l1 = &mut *cell.get();
            if l1.gen == cur_gen {
                let (k, raw) = *l1.entries.get_unchecked(idx);
                if k == target && raw != 0 {
                    return Some(Self::unpack(raw));
                }
            } else {
                l1.entries.fill((0, 0));
                l1.gen = cur_gen;
            }
            None
        }) {
            return Some(hit);
        }

        let h = Self::hash(target);
        let slot0 = unsafe { self.slots.get_unchecked(h) };
        let k0 = slot0.target.load(Ordering::Relaxed);
        let raw = if k0 == target {
            let p = slot0.fn_ptr.load(Ordering::Acquire) as usize;
            if p != 0 { p } else { return None; }
        } else if k0 == 0 {
            return None;
        } else {
            self.get_slow_raw(target, h)?
        };
        L1_CACHE.with(|cell| unsafe {
            let l1 = &mut *cell.get();
            *l1.entries.get_unchecked_mut(idx) = (target, raw);
        });
        Some(Self::unpack(raw))
    }

    #[cold]
    #[inline(never)]
    fn get_slow_raw(&self, target: u64, h: usize) -> Option<usize> {
        for probe in 1..8 {
            let slot = &self.slots[(h + probe) & CACHE_MASK];
            let k = slot.target.load(Ordering::Relaxed);
            if k == target {
                let p = slot.fn_ptr.load(Ordering::Acquire) as usize;
                if p != 0 {
                    return Some(p);
                }
            } else if k == 0 {
                return None;
            }
        }
        self.fallback.lock().unwrap().get(&target).copied()
    }

    pub fn insert_tagged(&self, target: u64, func: SeNtFn64, has_eh: bool) {
        let raw = (func as usize) | (has_eh as usize);
        let ptr_val = raw as *mut u8;
        let h = Self::hash(target);
        for probe in 0..8 {
            let slot = &self.slots[(h + probe) & CACHE_MASK];
            let cur = slot.target.load(Ordering::Relaxed);
            if cur == target {
                slot.fn_ptr.store(ptr_val, Ordering::Release);
                return;
            }
            if cur == 0
                && slot
                    .target
                    .compare_exchange(0, target, Ordering::AcqRel, Ordering::Relaxed)
                    .is_ok()
            {
                slot.fn_ptr.store(ptr_val, Ordering::Release);
                return;
            }
        }
        self.fallback.lock().unwrap().insert(target, raw);
    }

    pub fn clear(&self) {
        for slot in self.slots.iter() {
            slot.fn_ptr.store(ptr::null_mut(), Ordering::Release);
            slot.target.store(0, Ordering::Release);
        }
        self.fallback.lock().unwrap().clear();
        self.gen.fetch_add(1, Ordering::Release);
    }

    pub fn freeze(&self) -> FrozenCodeTable {
        let mut entries: Vec<(u64, usize)> = Vec::new();
        for slot in self.slots.iter() {
            let k = slot.target.load(Ordering::Acquire);
            let p = slot.fn_ptr.load(Ordering::Acquire) as usize;
            if k != 0 && p != 0 {
                entries.push((k, p));
            }
        }
        {
            let fb = self.fallback.lock().unwrap();
            for (&k, &p) in fb.iter() {
                if k != 0 && p != 0 {
                    entries.push((k, p));
                }
            }
        }
        // Load factor <= 25% (min 262,144 slots, normally capped at 2,097,152 slots = 32 MiB)
        // while guaranteeing at least one empty sentinel slot so linear probing terminates.
        let want = entries.len().saturating_mul(4).max(1 << 18);
        let min_cap = entries.len().saturating_add(1).next_power_of_two();
        let cap = want.next_power_of_two().min(1 << 21).max(min_cap);
        let mask = cap - 1;
        let mut slots = vec![FrozenSlot { target: 0, raw: 0 }; cap].into_boxed_slice();
        let mut count = 0usize;
        for (target, raw) in entries {
            let mut idx = FrozenCodeTable::hash(target, mask);
            while slots[idx].target != 0 && slots[idx].target != target {
                idx = (idx + 1) & mask;
            }
            if slots[idx].target == 0 {
                count += 1;
            }
            slots[idx] = FrozenSlot { target, raw };
        }
        FrozenCodeTable { slots, mask, count }
    }

    /// Lock-free reverse lookup (signal-handler safe): finds the compiled guest
    /// function VA whose native code address is closest <= `host_pc`.
    pub fn lookup_host_pc(&self, host_pc: usize) -> (u64, usize) {
        let mut best_va = 0u64;
        let mut best_off = usize::MAX;
        for slot in self.slots.iter() {
            let p = (slot.fn_ptr.load(Ordering::Relaxed) as usize) & !1usize;
            if p != 0 && host_pc >= p {
                let off = host_pc - p;
                if off < best_off && off < 0x100000 {
                    best_off = off;
                    best_va = slot.target.load(Ordering::Relaxed);
                }
            }
        }
        if best_va == 0 { (0, 0) } else { (best_va, best_off) }
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
struct FrozenSlot {
    target: u64,
    raw: usize, // (func as usize) | (has_eh as usize)
}

/// Immutable, lock-free snapshot built once after `precompile_all_and_lock()`.
/// Eliminates OnceLock, generation checks, TLS L1 cache thrashing, and per-slot
/// Acquire barriers on every locked AOT direct call / tail jump / guest entry.
pub struct FrozenCodeTable {
    slots: Box<[FrozenSlot]>,
    mask: usize,
    count: usize,
}

impl FrozenCodeTable {
    #[inline(always)]
    fn hash(target: u64, mask: usize) -> usize {
        ((target.wrapping_mul(0x9E37_79B9_7F4A_7C15)) >> 43) as usize & mask
    }

    #[inline(always)]
    pub fn get_tagged(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        let idx = Self::hash(target, self.mask);
        let s = unsafe { *self.slots.get_unchecked(idx) };
        if s.target == target {
            return Some(CodeTable::unpack(s.raw));
        }
        if s.target == 0 {
            return None;
        }
        self.get_slow(target, idx)
    }

    #[cold]
    #[inline(never)]
    fn get_slow(&self, target: u64, mut idx: usize) -> Option<(SeNtFn64, bool)> {
        loop {
            idx = (idx + 1) & self.mask;
            let s = unsafe { *self.slots.get_unchecked(idx) };
            if s.target == target {
                return Some(CodeTable::unpack(s.raw));
            }
            if s.target == 0 {
                return None;
            }
        }
    }

    pub fn slot_count(&self) -> usize {
        self.slots.len()
    }

    pub fn entry_count(&self) -> usize {
        self.count
    }
}

struct Slab {
    base: *mut u8,
    len: usize,
    used: usize,
}
unsafe impl Send for Slab {}

/// Strict W^X arena: switches current slab RW -> copy -> RX + icache flush.
/// Never maps a page PROT_WRITE|PROT_EXEC simultaneously (Android SELinux safe).
pub struct WxArena {
    slabs: Mutex<Vec<Slab>>,
    page_size: usize,
}

impl WxArena {
    pub fn new() -> Self {
        let ps = unsafe { libc::sysconf(libc::_SC_PAGESIZE) };
        let page_size = if ps > 0 { ps as usize } else { 4096 };
        Self {
            slabs: Mutex::new(Vec::new()),
            page_size,
        }
    }

    fn alloc_slab(&self, min_size: usize) -> Result<Slab, String> {
        let size = (min_size.max(CHUNK_SIZE) + self.page_size - 1) & !(self.page_size - 1);
        let p = unsafe {
            libc::mmap(
                ptr::null_mut(),
                size,
                libc::PROT_READ | libc::PROT_EXEC,
                libc::MAP_PRIVATE | libc::MAP_ANONYMOUS,
                -1,
                0,
            )
        };
        if p == libc::MAP_FAILED {
            return Err(format!("mmap W^X slab failed (size={size})"));
        }
        Ok(Slab {
            base: p as *mut u8,
            len: size,
            used: 0,
        })
    }

    /// Emit machine code bytes aligned to 16 bytes into an executable W^X page.
    pub fn emit(&self, code: &[u8]) -> Result<*const u8, String> {
        if code.is_empty() {
            return Err("empty machine code".into());
        }
        let mut slabs = self.slabs.lock().unwrap();
        let need = (code.len() + 15) & !15;
        let has_room = slabs
            .last()
            .map(|s| s.used + need <= s.len)
            .unwrap_or(false);
        if !has_room {
            let slab = self.alloc_slab(need)?;
            slabs.push(slab);
        }
        let slab = slabs.last_mut().unwrap();
        let start_off = slab.used;
        let end_off = start_off + need;
        let page_start = start_off & !(self.page_size - 1);
        let page_end = (end_off + self.page_size - 1) & !(self.page_size - 1);
        let prot_ptr = unsafe { slab.base.add(page_start) };
        let prot_len = page_end - page_start;

        // W^X transition: RX -> RW -> copy -> RX -> clear icache.
        if unsafe { libc::mprotect(prot_ptr as *mut _, prot_len, libc::PROT_READ | libc::PROT_WRITE) } != 0 {
            return Err("mprotect RW failed".into());
        }
        let dst = unsafe { slab.base.add(start_off) };
        unsafe {
            ptr::copy_nonoverlapping(code.as_ptr(), dst, code.len());
            // Pad remaining alignment bytes with safe traps/nops
            if need > code.len() {
                ptr::write_bytes(dst.add(code.len()), 0, need - code.len());
            }
        }
        if unsafe { libc::mprotect(prot_ptr as *mut _, prot_len, libc::PROT_READ | libc::PROT_EXEC) } != 0 {
            return Err("mprotect RX failed".into());
        }
        clear_icache(dst, code.len());
        slab.used = end_off;
        Ok(dst)
    }

    /// Batch-emit many compiled functions at startup (single RW -> RX mprotect per 4 MiB slab).
    /// Eliminates hundreds of thousands of mprotect syscalls when loading large AOT bundles.
    pub fn emit_batch(&self, slices: &[&[u8]]) -> Result<Vec<*const u8>, String> {
        let mut out = Vec::with_capacity(slices.len());
        if slices.is_empty() {
            return Ok(out);
        }
        let mut slabs = self.slabs.lock().unwrap();
        let mut idx = 0usize;
        while idx < slices.len() {
            let first_need = (slices[idx].len() + 15) & !15;
            if first_need == 0 {
                return Err("empty machine code in batch".into());
            }
            let has_room = slabs
                .last()
                .map(|s| s.used + first_need <= s.len)
                .unwrap_or(false);
            if !has_room {
                let slab = self.alloc_slab(first_need)?;
                slabs.push(slab);
            }
            let slab = slabs.last_mut().unwrap();
            let batch_start = slab.used;
            let mut cursor = batch_start;
            let mut end_idx = idx;
            while end_idx < slices.len() {
                let need = (slices[end_idx].len() + 15) & !15;
                if need == 0 || cursor + need > slab.len {
                    break;
                }
                cursor += need;
                end_idx += 1;
            }
            let page_start = batch_start & !(self.page_size - 1);
            let page_end = (cursor + self.page_size - 1) & !(self.page_size - 1);
            let prot_ptr = unsafe { slab.base.add(page_start) };
            let prot_len = page_end - page_start;
            if unsafe { libc::mprotect(prot_ptr as *mut _, prot_len, libc::PROT_READ | libc::PROT_WRITE) } != 0 {
                return Err("batch mprotect RW failed".into());
            }
            let mut off = batch_start;
            for code in &slices[idx..end_idx] {
                let need = (code.len() + 15) & !15;
                let dst = unsafe { slab.base.add(off) };
                unsafe {
                    ptr::copy_nonoverlapping(code.as_ptr(), dst, code.len());
                    if need > code.len() {
                        ptr::write_bytes(dst.add(code.len()), 0, need - code.len());
                    }
                }
                out.push(dst as *const u8);
                off += need;
            }
            if unsafe { libc::mprotect(prot_ptr as *mut _, prot_len, libc::PROT_READ | libc::PROT_EXEC) } != 0 {
                return Err("batch mprotect RX failed".into());
            }
            clear_icache(unsafe { slab.base.add(batch_start) }, cursor - batch_start);
            slab.used = cursor;
            idx = end_idx;
        }
        Ok(out)
    }

    /// Concurrent-safe W^X emit for multi-threaded Unity runtime: always starts on an
    /// unused page so no live thread executing earlier code can ever hit an RW transition.
    pub fn emit_live(&self, code: &[u8]) -> Result<*const u8, String> {
        if code.is_empty() {
            return Err("empty machine code".into());
        }
        let mut slabs = self.slabs.lock().unwrap();
        let need = (code.len() + self.page_size - 1) & !(self.page_size - 1);
        let can_fit = slabs
            .last()
            .map(|s| {
                let aligned = (s.used + self.page_size - 1) & !(self.page_size - 1);
                aligned + need <= s.len
            })
            .unwrap_or(false);
        if !can_fit {
            let slab = self.alloc_slab(need)?;
            slabs.push(slab);
        }
        let slab = slabs.last_mut().unwrap();
        let start_off = (slab.used + self.page_size - 1) & !(self.page_size - 1);
        let dst = unsafe { slab.base.add(start_off) };
        if unsafe { libc::mprotect(dst as *mut _, need, libc::PROT_READ | libc::PROT_WRITE) } != 0 {
            return Err("mprotect RW failed".into());
        }
        unsafe {
            ptr::copy_nonoverlapping(code.as_ptr(), dst, code.len());
            if need > code.len() {
                ptr::write_bytes(dst.add(code.len()), 0, need - code.len());
            }
        }
        if unsafe { libc::mprotect(dst as *mut _, need, libc::PROT_READ | libc::PROT_EXEC) } != 0 {
            return Err("mprotect RX failed".into());
        }
        clear_icache(dst, code.len());
        slab.used = start_off + need;
        Ok(dst)
    }
}

#[inline]
fn clear_icache(start: *const u8, len: usize) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        // Explicit ARMv8 D-cache clean to PoU + I-cache invalidate to PoU.
        // Works on all Android ARM64 kernels without needing libgcc __clear_cache.
        let mut ctr: u64;
        core::arch::asm!("mrs {}, ctr_el0", out(reg) ctr, options(nomem, nostack, preserves_flags));
        let dline = 4usize << ((ctr >> 16) & 0xf);
        let iline = 4usize << (ctr & 0xf);
        let s = start as usize;
        let e = s + len;
        let mut p = s & !(dline - 1);
        while p < e {
            core::arch::asm!("dc cvau, {}", in(reg) p, options(nostack, preserves_flags));
            p += dline;
        }
        core::arch::asm!("dsb ish", options(nostack, preserves_flags));
        let mut q = s & !(iline - 1);
        while q < e {
            core::arch::asm!("ic ivau, {}", in(reg) q, options(nostack, preserves_flags));
            q += iline;
        }
        core::arch::asm!("dsb ish; isb", options(nostack, preserves_flags));
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let _ = (start, len);
    }
}
