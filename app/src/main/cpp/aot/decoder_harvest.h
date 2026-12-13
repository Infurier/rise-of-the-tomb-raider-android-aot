// Decoder harvest: linear-sweep every .pdata function with the
// from-scratch x86-64 decoder and collect the AOT entry-point set.
//
// Entry points come from, in order of confidence:
//   1. .pdata function starts (unwind table — authoritative)
//   2. direct call/jump targets outside every .pdata function
//      (leaf functions with no unwind info)
//   3. code pointers stored in non-executable sections (vtables,
//      callback tables) that land on a function start or outside
//      .pdata — indirect targets the coverage gate must not miss
// RIP-relative LEA targets inside executable sections and absolute
// immediates pointing at code are counted as candidates, not added:
// they are usually jump-table bases or data, and adding them blindly
// would harvest data as code. With no JIT fallback, every miss here
// is a hard failure at runtime, so the counts are reported honestly.
#pragma once
#include <cstdint>
#include <vector>

#include "aot_core.h"

namespace rottr::aot {

struct DecoderHarvest {
    size_t functions_swept = 0;
    size_t instructions = 0;
    size_t bytes_covered = 0;
    size_t decode_failures = 0;      // sweeps stopped early
    size_t vex_seen = 0;             // must stay 0 (census: no AVX)
    size_t direct_call_sites = 0;
    size_t direct_jmp_sites = 0;     // jmp + jcc
    size_t indirect_call_sites = 0;  // FF /2 — resolved via entry set
    size_t indirect_jmp_sites = 0;   // FF /4 — jump tables / tail calls
    size_t ret_sites = 0;
    size_t call_targets_outside_pdata = 0;
    size_t jmp_targets_outside_pdata = 0;
    size_t pointer_candidates = 0;        // unique code ptrs in data
    size_t pointer_entries_added = 0;     // of those, new entry points
    size_t jump_tables = 0;               // switch tables in .text
    size_t jump_table_targets = 0;        // unique case targets seeded
    size_t leaf_functions_swept = 0;      // entries outside .pdata
    size_t rip_code_candidates = 0;       // LEA/mov into exec (counted)
    size_t imm_code_candidates = 0;
    // Sorted unique entry-point RVAs for the AOT translator.
    std::vector<uint32_t> entries;
};

DecoderHarvest decoder_harvest(const std::vector<uint8_t>& bytes,
                               const PeImage& image);

}  // namespace rottr::aot
