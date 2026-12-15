//! Persistent ASLR-safe on-device relocatable JIT code cache (`<userdir>/jit_cache/`).
//!
//! Format: append-only binary log `<cache_dir>/rottrjit-v1-<arch>-<pe_sha16>.bin`.
//! Each record stores the unpatched relocatable machine code + `(offset, helper_id)` table.
//! On reload, `patch_relocs` fills in current-process helper addresses so cached code is
//! 100% ASLR-safe across restarts, and truncated tail records are safely ignored.

use crate::arena::{CodeTable, WxArena};
use crate::cpu::SeNtFn64;
use crate::lower::{arm_tso_mode, host_arm64_caps, patch_relocs, CompiledCode};
use crate::memory::HELPER_COUNT;
use std::fs::{self, File, OpenOptions};
use std::io::{BufWriter, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::sync::Mutex;

pub const CACHE_MAGIC: &[u8; 8] = b"ROTTRJT6";
// v6: complete harvest (CHAININFO fragments, exports/TLS/relocations/
// load config, EH destructor+SEH, setjmp resumes, padding boundaries,
// jump tables without cmp undercount); target set changed, so old caches
// must not be reused as if they were the full AOT set.
// v5: logical-function (primary + chained fragments) decode bounds;
// v4 fragment-bounded compilations AOT-miss on cross-fragment branches
// and must never load (device log 2026-12-13 22:31, miss 0x1403c6bf7).
pub const CACHE_VERSION: u32 = 6;
pub const RECORD_MAGIC: u32 = 0x5245_4331; // "REC1"

pub const FLAG_EH: u32 = 4;

/// Streaming writer for large ASLR-safe relocatable ARM64 AOT bundles so even 300k+
/// functions (e.g. full `ROTTR.exe`) build in < 2 GB RAM on modest host machines.
pub struct AotBundleWriter {
    tmp_path: PathBuf,
    final_path: PathBuf,
    writer: BufWriter<File>,
    total_bytes: u64,
    record_count: usize,
}

impl AotBundleWriter {
    pub fn create(out_path: &Path, pe_size: u64) -> std::io::Result<Self> {
        if let Some(parent) = out_path.parent() {
            fs::create_dir_all(parent)?;
        }
        let tmp_path = out_path.with_extension("bin.tmp");
        let file = File::create(&tmp_path)?;
        let mut writer = BufWriter::with_capacity(4 * 1024 * 1024, file);
        let mut hdr = [0u8; 24];
        hdr[0..8].copy_from_slice(CACHE_MAGIC);
        hdr[8..12].copy_from_slice(&CACHE_VERSION.to_le_bytes());
        hdr[12..16].copy_from_slice(&(HELPER_COUNT as u32).to_le_bytes());
        hdr[16..24].copy_from_slice(&pe_size.to_le_bytes());
        writer.write_all(&hdr)?;
        Ok(Self {
            tmp_path,
            final_path: out_path.to_path_buf(),
            writer,
            total_bytes: 24,
            record_count: 0,
        })
    }

    pub fn write_record(&mut self, va: u64, flags: u32, compiled: &CompiledCode) -> std::io::Result<()> {
        let mut rh = [0u8; 24];
        rh[0..4].copy_from_slice(&RECORD_MAGIC.to_le_bytes());
        rh[4..12].copy_from_slice(&va.to_le_bytes());
        rh[12..16].copy_from_slice(&flags.to_le_bytes());
        rh[16..20].copy_from_slice(&(compiled.bytes.len() as u32).to_le_bytes());
        rh[20..24].copy_from_slice(&(compiled.relocs.len() as u32).to_le_bytes());
        self.writer.write_all(&rh)?;
        for &(off, id) in &compiled.relocs {
            let mut rb = [0u8; 8];
            rb[0..4].copy_from_slice(&off.to_le_bytes());
            rb[4..6].copy_from_slice(&id.to_le_bytes());
            self.writer.write_all(&rb)?;
        }
        self.writer.write_all(&compiled.bytes)?;
        self.total_bytes += 24 + (compiled.relocs.len() as u64) * 8 + (compiled.bytes.len() as u64);
        self.record_count += 1;
        Ok(())
    }

    pub fn finish(mut self) -> std::io::Result<(usize, u64)> {
        self.writer.flush()?;
        drop(self.writer);
        fs::rename(&self.tmp_path, &self.final_path)?;
        Ok((self.record_count, self.total_bytes))
    }
}

/// Write a complete ASLR-safe relocatable ARM64 AOT bundle in one call.
pub fn write_aot_bundle(
    out_path: &Path,
    pe_size: u64,
    records: &[(u64, u32, CompiledCode)],
) -> std::io::Result<u64> {
    let mut w = AotBundleWriter::create(out_path, pe_size)?;
    for (va, flags, compiled) in records {
        w.write_record(*va, *flags, compiled)?;
    }
    let (_, bytes) = w.finish()?;
    Ok(bytes)
}

fn load_cache_file(
    path: &Path,
    pe_size: u64,
    arena: &WxArena,
    nt_table: &CodeTable,
) -> (bool, usize, u64) {
    let mut loaded = 0usize;
    let mut valid_len = 0u64;
    let mut header_ok = false;

    if let Ok(mut f) = File::open(path) {
        let mut hdr = [0u8; 24];
        if f.read_exact(&mut hdr).is_ok()
            && &hdr[0..8] == CACHE_MAGIC
            && u32::from_le_bytes(hdr[8..12].try_into().unwrap()) == CACHE_VERSION
            && u32::from_le_bytes(hdr[12..16].try_into().unwrap()) == HELPER_COUNT as u32
            && u64::from_le_bytes(hdr[16..24].try_into().unwrap()) == pe_size
        {
            header_ok = true;
            valid_len = 24;
            let mut rec_hdr = [0u8; 24];
            // Batch-emit in ~16 MiB chunks to bound peak RAM while keeping mprotect count minimal.
            let mut pending_meta: Vec<(u64, u32)> = Vec::new();
            let mut pending_code: Vec<Vec<u8>> = Vec::new();
            let mut pending_bytes = 0usize;
            let flush_batch = |meta: &mut Vec<(u64, u32)>,
                               code: &mut Vec<Vec<u8>>,
                               bytes: &mut usize,
                               loaded: &mut usize| -> bool {
                if code.is_empty() {
                    return true;
                }
                let slices: Vec<&[u8]> = code.iter().map(|v| v.as_slice()).collect();
                let Ok(ptrs) = arena.emit_batch(&slices) else {
                    return false;
                };
                for ((va, flags), ptr) in meta.drain(..).zip(ptrs.into_iter()) {
                    let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
                    let has_eh = (flags & FLAG_EH) != 0;
                    nt_table.insert_tagged(va, func, has_eh);
                    *loaded += 1;
                }
                code.clear();
                *bytes = 0;
                true
            };
            while f.read_exact(&mut rec_hdr).is_ok() {
                let rmagic = u32::from_le_bytes(rec_hdr[0..4].try_into().unwrap());
                if rmagic != RECORD_MAGIC {
                    break;
                }
                let va = u64::from_le_bytes(rec_hdr[4..12].try_into().unwrap());
                let flags = u32::from_le_bytes(rec_hdr[12..16].try_into().unwrap());
                let code_len = u32::from_le_bytes(rec_hdr[16..20].try_into().unwrap()) as usize;
                let reloc_count = u32::from_le_bytes(rec_hdr[20..24].try_into().unwrap()) as usize;
                if code_len == 0 || code_len > 4 * 1024 * 1024 || reloc_count > 65536 {
                    break;
                }
                let mut rel_buf = vec![0u8; reloc_count * 8];
                if f.read_exact(&mut rel_buf).is_err() {
                    break;
                }
                let mut code_buf = vec![0u8; code_len];
                if f.read_exact(&mut code_buf).is_err() {
                    break;
                }
                let mut relocs = Vec::with_capacity(reloc_count);
                for i in 0..reloc_count {
                    let off = u32::from_le_bytes(rel_buf[i * 8..i * 8 + 4].try_into().unwrap());
                    let id = u16::from_le_bytes(rel_buf[i * 8 + 4..i * 8 + 6].try_into().unwrap());
                    relocs.push((off, id));
                }
                if patch_relocs(&mut code_buf, &relocs).is_err() {
                    break;
                }
                pending_bytes += code_buf.len();
                pending_meta.push((va, flags));
                pending_code.push(code_buf);
                valid_len += 24 + (reloc_count as u64) * 8 + (code_len as u64);
                if pending_bytes >= 16 * 1024 * 1024 {
                    if !flush_batch(&mut pending_meta, &mut pending_code, &mut pending_bytes, &mut loaded) {
                        return (false, loaded, 0);
                    }
                }
            }
            if !flush_batch(&mut pending_meta, &mut pending_code, &mut pending_bytes, &mut loaded) {
                return (false, loaded, 0);
            }
        }
    }
    (header_ok, loaded, valid_len)
}

/// Find the highest-capability compatible bundled AOT file in `dir`:
/// `rottrjit-v{CACHE_VERSION}-{arch}-aot-c{aot_caps}-t{tso}-{pe_sha16}.bin`
/// where `(aot_caps & host_caps) == aot_caps` (so portable `c0` bundles load on all ARM64 devices,
/// while `c7` bundles load on LSE+FP16+DotProd devices and fall back cleanly on older CPUs).
fn find_compatible_aot_bundle(
    dir: &Path,
    arch: &str,
    host_caps: u32,
    tso: u32,
    pe_sha16: &str,
) -> Option<PathBuf> {
    let prefix = format!("rottrjit-v{CACHE_VERSION}-{arch}-aot-c");
    let suffix = format!("-t{tso}-{pe_sha16}.bin");
    let mut best: Option<(u32, PathBuf)> = None;
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten() {
            let name = entry.file_name();
            let Some(s) = name.to_str() else { continue };
            if !s.starts_with(&prefix) || !s.ends_with(&suffix) {
                continue;
            }
            let mid = &s[prefix.len()..s.len() - suffix.len()];
            let Ok(aot_caps) = mid.parse::<u32>() else { continue };
            if (aot_caps & host_caps) == aot_caps {
                if best.as_ref().map(|(c, _)| aot_caps.count_ones() >= c.count_ones()).unwrap_or(true) {
                    best = Some((aot_caps, entry.path()));
                }
            }
        }
    }
    best.map(|(_, p)| p)
}

pub struct DiskCache {
    path: PathBuf,
    writer: Mutex<Option<File>>,
}

impl DiskCache {
    pub fn open_and_load(
        cache_dir: &str,
        pe_sha16: &str,
        pe_size: u64,
        arena: &WxArena,
        nt_table: &CodeTable,
    ) -> (Option<Self>, usize) {
        if cache_dir.is_empty() {
            return (None, 0);
        }
        let dir = PathBuf::from(cache_dir);
        if fs::create_dir_all(&dir).is_err() {
            return (None, 0);
        }
        let arch = if cfg!(target_arch = "aarch64") {
            "aarch64"
        } else if cfg!(target_arch = "x86_64") {
            "x86_64"
        } else {
            "other"
        };
        let caps = host_arm64_caps();
        let tso = arm_tso_mode();
        // Remove stale older-version cache files so upgrades don't leave hundreds of MB behind.
        if let Ok(entries) = fs::read_dir(&dir) {
            let cur_prefix = format!("rottrjit-v{CACHE_VERSION}-");
            for entry in entries.flatten() {
                let name = entry.file_name();
                if let Some(s) = name.to_str() {
                    if s.starts_with("rottrjit-v") && s.ends_with(".bin") && !s.starts_with(&cur_prefix) {
                        let _ = fs::remove_file(entry.path());
                    }
                }
            }
        }

        // 1. Load optional read-only Self-Build AOT bundle first (if seeded from APK assets/aot/).
        let aot_loaded = if let Some(aot_path) = find_compatible_aot_bundle(&dir, arch, caps, tso, pe_sha16) {
            let (_, n, bytes) = load_cache_file(&aot_path, pe_size, arena, nt_table);
            if n > 0 {
            }
            n
        } else {
            0
        };

        // 2. Load the mutable on-device AOT cache on top (the precompile
        // batches append here; execution lookup is cache-only, no JIT).
        let path = dir.join(format!("rottrjit-v{CACHE_VERSION}-{arch}-c{caps}-t{tso}-{pe_sha16}.bin"));
        let (header_ok, jit_loaded, valid_len) = load_cache_file(&path, pe_size, arena, nt_table);
        let loaded = aot_loaded + jit_loaded;

        let writer = if header_ok {
            let mut f = OpenOptions::new().read(true).write(true).open(&path).ok();
            if let Some(ref mut file) = f {
                let _ = file.set_len(valid_len);
                let _ = file.seek(SeekFrom::End(0));
            }
            f
        } else {
            let mut f = OpenOptions::new()
                .create(true)
                .truncate(true)
                .write(true)
                .open(&path)
                .ok();
            if let Some(ref mut file) = f {
                let mut hdr = [0u8; 24];
                hdr[0..8].copy_from_slice(CACHE_MAGIC);
                hdr[8..12].copy_from_slice(&CACHE_VERSION.to_le_bytes());
                hdr[12..16].copy_from_slice(&(HELPER_COUNT as u32).to_le_bytes());
                hdr[16..24].copy_from_slice(&pe_size.to_le_bytes());
                if file.write_all(&hdr).is_err() {
                    f = None;
                }
            }
            f
        };

        (
            Some(Self {
                path,
                writer: Mutex::new(writer),
            }),
            loaded,
        )
    }

    pub fn append(&self, va: u64, flags: u32, unpatched: &CompiledCode) {
        let Ok(mut guard) = self.writer.lock() else {
            return;
        };
        let Some(ref mut f) = *guard else {
            return;
        };
        let mut buf = Vec::with_capacity(24 + unpatched.relocs.len() * 8 + unpatched.bytes.len());
        buf.extend_from_slice(&RECORD_MAGIC.to_le_bytes());
        buf.extend_from_slice(&va.to_le_bytes());
        buf.extend_from_slice(&flags.to_le_bytes());
        buf.extend_from_slice(&(unpatched.bytes.len() as u32).to_le_bytes());
        buf.extend_from_slice(&(unpatched.relocs.len() as u32).to_le_bytes());
        for &(off, id) in &unpatched.relocs {
            buf.extend_from_slice(&off.to_le_bytes());
            buf.extend_from_slice(&id.to_le_bytes());
            buf.extend_from_slice(&0u16.to_le_bytes());
        }
        buf.extend_from_slice(&unpatched.bytes);
        if f.write_all(&buf).is_err() {
            *guard = None;
        }
    }

    pub fn path(&self) -> &PathBuf {
        &self.path
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::lower::CompiledCode;

    #[test]
    fn aot_bundle_caps_compat_and_lazy_overlay() {
        let dir = std::env::temp_dir().join(format!("rottr_aot_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();

        let arch = if cfg!(target_arch = "aarch64") {
            "aarch64"
        } else if cfg!(target_arch = "x86_64") {
            "x86_64"
        } else {
            "other"
        };
        let tso = arm_tso_mode();
        let sha16 = "766387df4077a58c";
        let pe_size = 0x9bba000u64;
        let mk_dummy = || CompiledCode {
            bytes: vec![0xC3, 0x90, 0x90, 0x90],
            relocs: vec![],
        };

        // Portable c0 AOT bundle matches any host_caps (0, 1, 7, ...)
        let aot_c0 = dir.join(format!("rottrjit-v{CACHE_VERSION}-{arch}-aot-c0-t{tso}-{sha16}.bin"));
        let written = write_aot_bundle(
            &aot_c0,
            pe_size,
            &[(0x14000_1000, 0, mk_dummy()), (0x14000_2000, FLAG_EH, mk_dummy())],
        )
        .unwrap();
        assert!(written > 24);

        // Caps compatibility logic: c7 requires host_caps & 7 == 7, c0 matches any host_caps
        let aot_c7 = dir.join(format!("rottrjit-v{CACHE_VERSION}-{arch}-aot-c7-t{tso}-{sha16}.bin"));
        write_aot_bundle(&aot_c7, pe_size, &[(0x14000_3000, 0, mk_dummy())]).unwrap();
        assert_eq!(find_compatible_aot_bundle(&dir, arch, 0, tso, sha16), Some(aot_c0.clone()));
        assert_eq!(find_compatible_aot_bundle(&dir, arch, 7, tso, sha16), Some(aot_c7.clone()));
        let _ = fs::remove_file(&aot_c7);

        let arena = WxArena::new();
        let table = CodeTable::new();
        let (dc, loaded) = DiskCache::open_and_load(dir.to_str().unwrap(), sha16, pe_size, &arena, &table);
        assert!(dc.is_some());
        assert_eq!(loaded, 2);
        assert_eq!(table.get_tagged(0x14000_1000).map(|(_, eh)| eh), Some(false));
        assert_eq!(table.get_tagged(0x14000_2000).map(|(_, eh)| eh), Some(true));
        // Appending a precompiled function writes to mutable cache, not AOT bundle
        let aot_len_before = fs::metadata(&aot_c0).unwrap().len();
        dc.as_ref().unwrap().append(0x14000_4000, 0, &mk_dummy());
        assert_eq!(fs::metadata(&aot_c0).unwrap().len(), aot_len_before);
        let _ = fs::remove_dir_all(&dir);
    }
}
