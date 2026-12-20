//! Clean-room `librottrjit.a` entrypoint: on-device x86-64 -> ARM64/x86-64 Cranelift AOT
//! (precompile the user's imported image, then locked; no JIT during
//! gameplay) for multi-module Win64 PE images (zero copyrighted game bytes).
//! `jit`/`rottrjit` are legacy internal names, not behavior.

pub mod arena;
pub mod cache;
pub mod cpu;
pub mod decoder;
pub mod lower;
pub mod lower_ext;
pub mod memory;
pub mod sha256;

use crate::arena::{CodeTable, WxArena};
use crate::cache::{DiskCache, FLAG_EH};
use crate::cpu::*;
use crate::decoder::MappedPe;
use core::ffi::{c_char, c_void, CStr};
use std::sync::atomic::{AtomicBool, AtomicPtr, AtomicU64, AtomicUsize, Ordering};
use std::sync::{OnceLock, RwLock};

/// loggers-off-v1: AOT/Rust diagnostics off unless W64_LOG=1.
pub(crate) fn log_enabled() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| std::env::var("W64_LOG").map(|v| v != "0" && !v.is_empty()).unwrap_or(false))
}
macro_rules! rlog { ($($t:tt)*) => { if $crate::log_enabled() { eprintln!($($t)*); } } }
pub(crate) use rlog;

struct JitEngine {
    images: RwLock<Vec<MappedPe>>,
    nt_table: CodeTable,
    arena: WxArena,
    cache: RwLock<Option<DiskCache>>,
    compiled_count: AtomicU64,
    cache_loaded_count: AtomicU64,
    /// AOT-only: once locked, unharvested targets trap/log, never compile.
    aot_locked: AtomicBool,
    aot_miss_count: AtomicU64,
}

impl JitEngine {
    fn new() -> Self {
        Self {
            images: RwLock::new(Vec::new()),
            nt_table: CodeTable::new(),
            arena: WxArena::new(),
            cache: RwLock::new(None),
            compiled_count: AtomicU64::new(0),
            cache_loaded_count: AtomicU64::new(0),
            aot_locked: AtomicBool::new(false),
            aot_miss_count: AtomicU64::new(0),
        }
    }

    #[inline(always)]
    pub(crate) fn nt_fast_lookup(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged(target) {
            return Some(hit);
        }
        self.lookup_aot(target)
    }

    /// Execution-time lookup is cache-only, locked or not: there is no
    /// compile-on-miss path in this build at all. Compilation happens
    /// only in the precompile batches (`w64_jit_init` before guest
    /// entry, `w64_jit_add_image` at load time), never while guest
    /// code runs. A miss here is not yet fatal by itself: C dispatch()
    /// can still resolve HLE sentinels, native COM, and import thunks
    /// (`jmp [rip+disp]`), and it fails an unresolvable guest-module
    /// target loudly by name (`AOT miss: unharvested guest target ...`
    /// in runtime/src/core.c, forced past loggers-off). The miss line
    /// below therefore stays behind W64_LOG like every other logger.
    fn lookup_aot(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged(target) {
            return Some(hit);
        }
        // HLE sentinel slots (runtime HLE_BASE 0xE5E30000, 0x10000 slots
        // x 8 bytes) are import calls dispatch() handles; logging them
        // as AOT misses is noise (miss#1 0xe5e31b00, log 2026-12-13 22:31).
        if (0xE5E3_0000..0xE5E3_0000 + 0x8_0000).contains(&target) {
            return None;
        }
        let n = self.aot_miss_count.fetch_add(1, Ordering::Relaxed) + 1;
        if n <= 50 {
            rlog!("[aot] MISS unharvested target=0x{target:x} miss#{n} (AOT-only, no JIT fallback)");
        }
        None
    }

    /// Loud named miss for the paths C dispatch() never sees (EH/longjmp
    /// resume via `w64_jit_call_raw`, or no dispatch bridge at all).
    /// Unconditional eprintln, not rlog!: loggers-off-v1 keeps crash/
    /// fatal reporting, and the caller turns this into SE_TARGET, which
    /// runtime/src/w64_jit.c fatals on. Dispatchable misses must NOT
    /// come through here (import thunks are legitimate, see lookup_aot).
    fn report_fatal_miss(&self, target: u64, ctx: &str) {
        eprintln!("[aot] FATAL AOT miss: unharvested guest target 0x{target:x} ({ctx}, no JIT fallback)");
    }

    /// Precompile every harvested (.pdata) function of all loaded images in
    /// parallel, then lock: gameplay runs pure AOT, misses trap/log.
    fn precompile_all_and_lock(&self) {
        let mut targets: Vec<u64> = Vec::new();
        {
            let imgs = self.images.read().unwrap();
            for pe in imgs.iter() {
                targets.extend(pe.harvest_targets());
            }
        }
        targets.sort_unstable();
        targets.dedup();
        let total = targets.len();
        let cached = self.cache_loaded_count.load(Ordering::Relaxed);
        rlog!("[aot] precompile start targets={total} (logical-function+leaf+jump-table+EH+data-ptr harvest closure + CHAININFO fragments+exports/TLS/reloc/loadcfg+EH-dtor/SEH+setjmp-resume+padding, cache v6) cache_loaded={cached} (AOT-only aot-only=1 no-env-toggle no-compile-on-miss, no JIT during gameplay)");
        let next = AtomicUsize::new(0);
        let ok = AtomicUsize::new(0);
        let fail = AtomicUsize::new(0);
        let jobs = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4).clamp(1, 8);
        std::thread::scope(|scope| {
            for _ in 0..jobs {
                scope.spawn(|| loop {
                    let start = next.fetch_add(256, Ordering::Relaxed);
                    if start >= total { break; }
                    for &t in &targets[start..(start + 256).min(total)] {
                        if self.nt_table.get_tagged(t).is_some() || self.compile_target(t).is_some() {
                            ok.fetch_add(1, Ordering::Relaxed);
                        } else {
                            fail.fetch_add(1, Ordering::Relaxed);
                        }
                    }
                    let done = ok.load(Ordering::Relaxed) + fail.load(Ordering::Relaxed);
                    if done % 10240 < 256 {
                        rlog!("[aot] precompile {done}/{total}");
                    }
                });
            }
        });
        self.aot_locked.store(true, Ordering::Release);
        let frozen = Box::leak(Box::new(self.nt_table.freeze()));
        let f_entries = frozen.entry_count();
        let f_slots = frozen.slot_count();
        FROZEN_PTR.store(frozen, Ordering::Release);
        rlog!("[aot] precompile done ok={} fail={} total={total} locked=1",
            ok.load(Ordering::Relaxed), fail.load(Ordering::Relaxed));
        rlog!("[cpu] cpu-perf-v4 frozen-table entries={} slots={} load={:.1}% (zero-TLS direct lookup)",
            f_entries, f_slots, (f_entries as f64 * 100.0) / (f_slots.max(1) as f64));
        let (caps, tso, lrcpc, ldapr) = lower::cpu_perf_v2_stats();
        rlog!("[cpu] cpu-perf-v2 caps=c{caps} tso=t{tso} lrcpc={} ldar->ldapr={ldapr} (in-memory only, disk cache unchanged; 0 with lrcpc=1 means the rewrite did not match Cranelift output)",
            lrcpc as u32);
    }

    /// Precompile batches only (precompile_all_and_lock / add_image).
    /// No execution path may call this: lookup_aot is cache-only.
    fn compile_target(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged(target) {
            return Some(hit);
        }

        let imgs = self.images.read().unwrap();
        let pe = imgs.iter().find(|p| p.contains_code(target))?;
        let has_eh = pe.is_eh_entry(target);

        let decoded = match decoder::decode_function(pe, target, 0) {
            Ok(d) => d,
            Err(e) => {
                rlog!("[jit] decode_err target=0x{target:x} err={e}");
                return None;
            }
        };

        let compiled = match lower::compile_function(&decoded, 0, true) {
            Ok(c) => c,
            Err(e) => {
                rlog!("[jit] compile_err target=0x{target:x} err={e}");
                return None;
            }
        };

        // Persist unpatched template bytes + relocs to on-device cache before patching.
        if let Ok(cache_guard) = self.cache.read() {
            if let Some(ref dc) = *cache_guard {
                let flags = if has_eh { FLAG_EH } else { 0 };
                dc.append(target, flags, &compiled);
            }
        }

        let mut patched = compiled.bytes;
        if let Err(e) = lower::patch_relocs(&mut patched, &compiled.relocs) {
            rlog!("[jit] reloc_err target=0x{target:x} err={e}");
            return None;
        }

        // Concurrent-safe W^X emit: never toggles PROT_EXEC off any page with live code.
        let ptr = match self.arena.emit_live(&patched) {
            Ok(p) => p,
            Err(e) => {
                rlog!("[jit] arena_err target=0x{target:x} err={e}");
                return None;
            }
        };

        let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
        self.nt_table.insert_tagged(target, func, has_eh);
        self.compiled_count.fetch_add(1, Ordering::Relaxed);
        Some((func, has_eh))
    }
}

static ENGINE: OnceLock<JitEngine> = OnceLock::new();
static FROZEN_PTR: AtomicPtr<arena::FrozenCodeTable> = AtomicPtr::new(core::ptr::null_mut());

fn engine() -> &'static JitEngine {
    ENGINE.get_or_init(JitEngine::new)
}

#[inline(always)]
pub(crate) fn nt_fast_lookup_global(entry: u64) -> Option<(SeNtFn64, bool)> {
    let fp = FROZEN_PTR.load(Ordering::Acquire);
    if !fp.is_null() {
        if let Some(hit) = unsafe { (*fp).get_tagged(entry) } {
            return Some(hit);
        }
    }
    engine().nt_fast_lookup(entry)
}

// ============================================================================
// Clean-room C ABI (`runtime/src/w64_jit.h`)
// ============================================================================

#[no_mangle]
pub unsafe extern "C" fn w64_jit_lookup_host_pc(host_pc: usize, off_out: *mut usize) -> u64 {
    if let Some(eng) = ENGINE.get() {
        let (va, off) = eng.nt_table.lookup_host_pc(host_pc);
        if !off_out.is_null() {
            *off_out = off;
        }
        return va;
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_set_eh_hook(eh_call_fn: *mut c_void) {
    memory::EH_CALL_HOOK.store(eh_call_fn, Ordering::Release);
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_init(
    image_base: u64,
    image_bytes: *const u8,
    image_size: usize,
    cache_dir: *const c_char,
) -> i32 {
    if image_bytes.is_null() || image_size == 0 {
        return -1;
    }
    let eng = engine();
    let pe = MappedPe::from_memory(image_base, image_bytes, image_size);
    let pe_slice = core::slice::from_raw_parts(image_bytes, image_size);
    /* Hash the first executable (.text) section only so runtime IAT patching with
     * host ASLR data-import addresses never invalidates the persistent disk cache. */
    let mut hash_slice = pe_slice;
    if pe_slice.len() >= 0x40 {
        let pe_off = u32::from_le_bytes([pe_slice[0x3c], pe_slice[0x3d], pe_slice[0x3e], pe_slice[0x3f]]) as usize;
        if pe_off + 24 <= pe_slice.len() {
            let nsecs = u16::from_le_bytes([pe_slice[pe_off + 6], pe_slice[pe_off + 7]]) as usize;
            let opt_sz = u16::from_le_bytes([pe_slice[pe_off + 20], pe_slice[pe_off + 21]]) as usize;
            let sec_base = pe_off + 24 + opt_sz;
            for i in 0..nsecs {
                let so = sec_base + i * 40;
                if so + 40 > pe_slice.len() { break; }
                let ch = u32::from_le_bytes([pe_slice[so + 36], pe_slice[so + 37], pe_slice[so + 38], pe_slice[so + 39]]);
                if (ch & 0x2000_0000) != 0 {
                    let vs = u32::from_le_bytes([pe_slice[so + 8], pe_slice[so + 9], pe_slice[so + 10], pe_slice[so + 11]]) as usize;
                    let va = u32::from_le_bytes([pe_slice[so + 12], pe_slice[so + 13], pe_slice[so + 14], pe_slice[so + 15]]) as usize;
                    let end = va.saturating_add(vs).min(pe_slice.len());
                    if end > va {
                        hash_slice = &pe_slice[va..end];
                        break;
                    }
                }
            }
        }
    }
    let pe_sha16 = sha256::sha256_hex_prefix(hash_slice, 8);

    FROZEN_PTR.store(core::ptr::null_mut(), Ordering::Release);
    eng.nt_table.clear();
    let cache_dir_str = if !cache_dir.is_null() {
        CStr::from_ptr(cache_dir).to_str().unwrap_or("")
    } else {
        ""
    };
    let (dc, loaded) = DiskCache::open_and_load(
        cache_dir_str,
        &pe_sha16,
        image_size as u64,
        &eng.arena,
        &eng.nt_table,
    );
    eng.cache_loaded_count.store(loaded as u64, Ordering::Relaxed);
    *eng.cache.write().unwrap() = dc;
    {
        let mut imgs = eng.images.write().unwrap();
        imgs.clear();
        imgs.push(pe);
    }
    // AOT-only, unconditionally: no env/setting can skip the precompile
    // or re-enable lazy compilation (the old debug ROTTR_AOT_ONLY=0
    // escape hatch is deleted; the debug.rottrrecomp.env property in
    // android_main.c sets arbitrary env vars, so it could reach that
    // escape in a shipped build). Guest entry runs only after this
    // returns locked.
    eng.precompile_all_and_lock();
    0
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_add_image(
    image_base: u64,
    image_bytes: *const u8,
    image_size: usize,
) -> i32 {
    if image_bytes.is_null() || image_size == 0 {
        return -1;
    }
    let eng = engine();
    let pe = MappedPe::from_memory(image_base, image_bytes, image_size);
    let targets: Vec<u64> = pe.harvest_targets();
    eng.images.write().unwrap().push(pe);
    // Load-time AOT for a newly mapped guest DLL, unconditionally:
    // compile its harvested functions now, before any of its code runs.
    // In production this is always after w64_jit_init locked the main
    // image (w64_jit_setup order); the lock is never dropped and
    // execution lookup stays cache-only either way.
    let mut ok = 0usize;
    for t in &targets {
        if eng.nt_table.get_tagged(*t).is_some() || eng.compile_target(*t).is_some() { ok += 1; }
    }
    rlog!("[aot] add_image base=0x{image_base:x} precompiled {ok}/{} locked={}",
        targets.len(), eng.aot_locked.load(Ordering::Acquire) as u32);
    0
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_call(c: *mut SeCpu, mut target: u64) -> i32 {
    if c.is_null() {
        return SE_TARGET;
    }
    let eng = engine();
    loop {
        let Some((func, has_eh)) = nt_fast_lookup_global(target) else {
            if let Some(disp) = (*c).dispatch {
                return disp(c, target);
            }
            eng.report_fatal_miss(target, "w64_jit_call, no dispatch bridge");
            (*c).rip = target;
            (*c).error = SE_TARGET;
            return SE_TARGET;
        };
        let rc = memory::invoke_jit(c, target, func, has_eh);
        if rc == SE_TAIL_PENDING && (*c).error == SE_OK {
            target = (*c).rip;
            continue;
        }
        return rc;
    }
}

/// Direct continuation entry (skips EH push since caller's landing pad is already active).
#[no_mangle]
pub unsafe extern "C" fn w64_jit_call_raw(c: *mut SeCpu, mut target: u64) -> i32 {
    if c.is_null() {
        return SE_TARGET;
    }
    let eng = engine();
    let Some((func, _)) = nt_fast_lookup_global(target) else {
        // EH/longjmp resume PC: guest code only, never an import thunk
        // or HLE sentinel, and dispatch() is not consulted here.
        eng.report_fatal_miss(target, "w64_jit_call_raw resume");
        (*c).rip = target;
        (*c).error = SE_TARGET;
        return SE_TARGET;
    };
    let mut rc = func(c);
    while rc == SE_TAIL_PENDING && (*c).error == SE_OK {
        target = (*c).rip;
        let Some((f2, eh2)) = nt_fast_lookup_global(target) else {
            if let Some(disp) = (*c).dispatch {
                return disp(c, target);
            }
            eng.report_fatal_miss(target, "w64_jit_call_raw tail, no dispatch bridge");
            (*c).rip = target;
            (*c).error = SE_TARGET;
            return SE_TARGET;
        };
        rc = memory::invoke_jit(c, target, f2, eh2);
    }
    rc
}

/// True if `target` already has compiled AOT code. Lets dispatch() tell a
/// genuine AOT miss apart from a compilable target: re-entering
/// w64_jit_dispatch on a locked miss recursed dispatch->jit->dispatch
/// until the host stack overflowed (device log 2026-12-13 22:22: 50
/// MISS lines, then signal 11 in linker64).
#[no_mangle]
pub extern "C" fn w64_jit_has_target(target: u64) -> i32 {
    match ENGINE.get() {
        Some(eng) => eng.nt_table.get_tagged(target).is_some() as i32,
        None => 0,
    }
}

#[no_mangle]
pub extern "C" fn w64_jit_aot_locked() -> i32 {
    match ENGINE.get() {
        Some(eng) => eng.aot_locked.load(Ordering::Acquire) as i32,
        None => 0,
    }
}

#[no_mangle]
pub extern "C" fn w64_jit_stats(compiled_out: *mut u64, cached_out: *mut u64) {
    let eng = engine();
    if !compiled_out.is_null() {
        unsafe { *compiled_out = eng.compiled_count.load(Ordering::Relaxed); }
    }
    if !cached_out.is_null() {
        unsafe { *cached_out = eng.cache_loaded_count.load(Ordering::Relaxed); }
    }
}
