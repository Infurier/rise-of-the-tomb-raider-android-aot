// AOT bundle builder + format v2.
//
// The bundle is produced ahead of time from the owner's own exe
// (build host or first-run on device): every harvested guest entry
// is translated to ARM64 words, direct branches are patched to the
// translated target (veneer when a b.cond cannot reach), and the
// remaining relocations (indirect dispatch, 128-bit div helpers)
// are recorded for the guest loader to patch to host stubs.
//
// No JIT anywhere: a direct target that is not in the instruction
// map is queued as a new entry and translated now, at build time.
// A target that cannot be translated (outside executable sections)
// is counted as unresolved and its branch is patched to a BRK stub
// — a loud coverage miss, never a branch into guest bytes.
//
// Bundles are game-derived and must never be redistributed.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "aot_core.h"
#include "decoder_harvest.h"

namespace rottr::aot {

// Guest VA ranges the dispatch resolver recognises. Import thunks
// and DXVK entry points are not guest code; the loader writes these
// tokens into the IAT / returns them from GetProcAddress, and an
// indirect call through one resolves to the binding, not to code.
constexpr uint64_t kHleThunkBase = 0x484C450000000000ull;   // "HLE"
constexpr uint64_t kDxvkThunkBase = 0x4458564B00000000ull;  // "DXVK"
constexpr uint64_t kProcThunkBase = 0x50524F4300000000ull;  // "PROC"
constexpr uint64_t kThunkIndexMask = 0xFFFFFFFFull;

enum class BundleRelocKind : uint32_t {
    kDispatchCall = 0,  // cond -2: bl resolver, then blr x16
    kDispatchJmp = 1,   // cond -3: bl resolver, then br x16
    kDiv128Unsigned = 2,
    kDiv128Signed = 3,
};

struct BundleRelocation {
    uint32_t word_index = 0;  // branch word to patch at load time
    BundleRelocKind kind = BundleRelocKind::kDispatchCall;
};

struct BundleEntry {
    uint32_t guest_rva = 0;
    uint32_t guest_size = 0;
    uint32_t word_offset = 0;  // into Bundle::words
    uint32_t word_count = 0;
    uint32_t miss_count = 0;   // BRK traps inside this entry
};

struct BundleImport {
    std::string dll;
    std::string symbol;  // empty when by ordinal
    uint16_t ordinal = 0;
    uint32_t iat_rva = 0;
};

struct Bundle {
    BundleHeader header;  // version 2, flags bit0 DX11, bit1 never
    uint64_t image_base = 0;
    uint32_t entry_rva = 0;
    uint32_t size_of_image = 0;
    std::vector<BundleEntry> entries;  // sorted by guest_rva
    std::vector<uint32_t> words;       // ARM64 code blob (+ BRK stub)
    std::vector<BundleRelocation> relocations;
    std::vector<BundleImport> imports;
    // Build statistics (also serialized counts where relevant).
    size_t guest_instructions = 0;
    size_t coverage_misses = 0;
    size_t direct_branches_patched = 0;
    size_t veneers = 0;
    size_t unresolved_targets = 0;  // patched to BRK stub
    size_t entries_added_for_targets = 0;
    uint32_t brk_stub_word = 0;  // word index of the BRK stub
};

// First 8 bytes of SHA-256(bytes) as a little-endian u64 — the
// bundle/exe identity check (full hash stays in docs/CENSUS.md).
uint64_t sha256_prefix(const std::vector<uint8_t>& bytes);

// Translate the harvested entry set into a bundle. `harvest` may be
// a default DecoderHarvest (entries empty) — then .pdata starts +
// the PE entry point are used. Entries already covered by the
// instruction map of a translated function are not re-translated.
Bundle build_bundle(const std::vector<uint8_t>& bytes,
                    const PeImage& image, const DecoderHarvest& harvest);

// Binary serialization (explicit little-endian, no struct dumps).
std::vector<uint8_t> serialize_bundle(const Bundle& bundle);
bool deserialize_bundle(const std::vector<uint8_t>& bytes, Bundle& out,
                        std::string& error);

}  // namespace rottr::aot
