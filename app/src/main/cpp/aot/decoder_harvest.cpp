#include "decoder_harvest.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

#include "x86_decoder.h"

namespace rottr::aot {
namespace {

bool inside_pdata(const PeImage& image, uint32_t rva) {
    const auto& fns = image.pdata_functions;
    auto it = std::upper_bound(
        fns.begin(), fns.end(), rva,
        [](uint32_t v, const FunctionRange& f) { return v < f.begin; });
    return it != fns.begin() && rva < (it - 1)->end;
}

const FunctionRange* function_of(const PeImage& image, uint32_t rva) {
    const auto& fns = image.pdata_functions;
    auto it = std::upper_bound(
        fns.begin(), fns.end(), rva,
        [](uint32_t v, const FunctionRange& f) { return v < f.begin; });
    if (it == fns.begin()) return nullptr;
    --it;
    return rva < it->end ? &*it : nullptr;
}

bool is_pdata_start(const PeImage& image, uint32_t rva) {
    const auto& fns = image.pdata_functions;
    auto it = std::lower_bound(
        fns.begin(), fns.end(), rva,
        [](const FunctionRange& f, uint32_t v) { return f.begin < v; });
    return it != fns.end() && it->begin == rva;
}

bool in_exec(const PeImage& image, uint32_t rva) {
    const Section* s = image.section_for_rva(rva);
    return s && s->executable();
}

struct Sweep {
    const std::vector<uint8_t>& bytes;
    const PeImage& image;
    DecoderHarvest& h;
    std::unordered_set<uint32_t>& call_outside;
    std::unordered_set<uint32_t>& jmp_outside;
    std::unordered_set<uint32_t>& rip_candidates;
    std::unordered_set<uint32_t>& imm_candidates;

    // Recursive-descent sweep of [begin, end) from the given seeds.
    // Linear sweep is wrong here: .pdata ranges embed switch jump
    // tables (dword RVA arrays) after the code, and decoding them as
    // instructions both fails and loses the case bodies after them.
    void run(uint32_t begin, uint32_t end,
             const std::vector<uint32_t>& seeds, bool leaf = false) {
        std::unordered_set<uint32_t> visited;
        std::vector<uint32_t> work = seeds;
        while (!work.empty()) {
            uint32_t rva = work.back();
            work.pop_back();
            if (rva < begin || rva >= end || !visited.insert(rva).second)
                continue;
            int64_t o = image.rva_to_offset(rva);
            if (o < 0 || size_t(o) >= bytes.size()) continue;
            size_t avail = std::min<size_t>(bytes.size() - size_t(o),
                                            end - rva + 15);
            Decoded d;
            if (!decode_one(bytes.data() + o, avail, rva, d)) {
                ++h.decode_failures;
                if (d.vex) ++h.vex_seen;
                continue;
            }
            ++h.instructions;
            h.bytes_covered += d.length;
            const uint32_t next = rva + d.length;
            auto follow = [&](uint32_t target) {
                if (target >= begin && target < end) work.push_back(target);
            };
            switch (d.kind) {
                case InsnKind::kCallDirect:
                    ++h.direct_call_sites;
                    if (in_exec(image, d.branch_target) &&
                        !inside_pdata(image, d.branch_target))
                        call_outside.insert(d.branch_target);
                    follow(next);
                    break;
                case InsnKind::kJmpDirect:
                    ++h.direct_jmp_sites;
                    if (in_exec(image, d.branch_target) &&
                        !inside_pdata(image, d.branch_target) &&
                        !(leaf && d.branch_target >= begin &&
                          d.branch_target < end))
                        jmp_outside.insert(d.branch_target);
                    follow(d.branch_target);
                    break;
                case InsnKind::kJmpCond:
                    ++h.direct_jmp_sites;
                    if (in_exec(image, d.branch_target) &&
                        !inside_pdata(image, d.branch_target) &&
                        !(leaf && d.branch_target >= begin &&
                          d.branch_target < end))
                        jmp_outside.insert(d.branch_target);
                    follow(d.branch_target);
                    follow(next);
                    break;
                case InsnKind::kCallIndirect:
                    ++h.indirect_call_sites;
                    follow(next);
                    break;
                case InsnKind::kJmpIndirect:
                    ++h.indirect_jmp_sites;
                    break;  // jump-table cases are seeded separately
                case InsnKind::kRet:
                    ++h.ret_sites;
                    break;
                case InsnKind::kInt3:
                    break;  // padding
                default:
                    follow(next);
                    break;
            }
            if (d.has_rip_target && in_exec(image, d.rip_target))
                rip_candidates.insert(d.rip_target);
            if (d.kind == InsnKind::kMovImm && d.has_imm) {
                uint64_t v = d.imm64;
                if (v >= image.image_base &&
                    v - image.image_base <= 0xFFFFFFFFull &&
                    in_exec(image, uint32_t(v - image.image_base)))
                    imm_candidates.insert(uint32_t(v - image.image_base));
            }
        }
    }
};

}  // namespace

DecoderHarvest decoder_harvest(const std::vector<uint8_t>& bytes,
                               const PeImage& image) {
    DecoderHarvest h;
    std::unordered_set<uint32_t> entries;
    std::unordered_set<uint32_t> call_outside, jmp_outside;
    std::unordered_set<uint32_t> rip_candidates, imm_candidates;
    for (const FunctionRange& f : image.pdata_functions)
        entries.insert(f.begin);

    // Switch jump tables embedded in executable sections: runs of
    // >=4 consecutive dwords, each an RVA inside the same .pdata
    // function as the table itself. Their case targets seed the
    // recursive-descent sweep of that function.
    std::unordered_map<uint32_t, std::vector<uint32_t>> table_seeds;
    {
        std::unordered_set<uint32_t> table_targets;
        for (const Section& s : image.sections) {
            if (!s.executable() || s.raw_size < 16) continue;
            size_t start = s.raw_offset;
            size_t end = std::min(bytes.size(), start + size_t(s.raw_size));
            size_t first = start + ((4 - (s.virtual_address & 3)) & 3);
            std::vector<std::pair<uint32_t, uint32_t>> run;  // (at, target)
            auto flush = [&]() {
                if (run.size() >= 4) {
                    ++h.jump_tables;
                    const FunctionRange* fn = function_of(image, run[0].first);
                    for (auto& e : run) {
                        table_targets.insert(e.second);
                        if (fn) table_seeds[fn->begin].push_back(e.second);
                    }
                }
                run.clear();
            };
            for (size_t i = first; i + 4 <= end; i += 4) {
                uint32_t v = uint32_t(bytes[i]) | (uint32_t(bytes[i + 1]) << 8) |
                             (uint32_t(bytes[i + 2]) << 16) |
                             (uint32_t(bytes[i + 3]) << 24);
                uint32_t at = s.virtual_address + uint32_t(i - start);
                const FunctionRange* fn_at = function_of(image, at);
                const FunctionRange* fn_to = function_of(image, v);
                if (fn_at && fn_at == fn_to) run.push_back({at, v});
                else flush();
            }
            flush();
        }
        h.jump_table_targets = table_targets.size();
    }

    Sweep sweep{bytes, image, h, call_outside, jmp_outside,
                rip_candidates, imm_candidates};
    for (const FunctionRange& f : image.pdata_functions) {
        if (image.rva_to_offset(f.begin) < 0) continue;
        ++h.functions_swept;
        std::vector<uint32_t> seeds{f.begin};
        auto it = table_seeds.find(f.begin);
        if (it != table_seeds.end())
            seeds.insert(seeds.end(), it->second.begin(), it->second.end());
        sweep.run(f.begin, f.end, seeds);
    }

    // Code pointers in data sections (vtables / callback tables):
    // 8-byte aligned absolute VAs into an executable section. Added
    // as entries only when they name a function start or land
    // outside .pdata (a mid-function pointer is a jump-table or
    // data false positive, already covered by its function).
    std::unordered_set<uint32_t> pointer_candidates;
    for (const Section& s : image.sections) {
        if (s.executable() || s.raw_size < 8) continue;
        size_t start = s.raw_offset;
        size_t end = std::min(bytes.size(), start + size_t(s.raw_size));
        size_t first = start + ((8 - (s.virtual_address & 7)) & 7);
        for (size_t i = first; i + 8 <= end; i += 8) {
            uint64_t v = 0;
            for (int k = 7; k >= 0; --k) v = (v << 8) | bytes[i + k];
            if (v < image.image_base) continue;
            uint64_t rva64 = v - image.image_base;
            if (rva64 > 0xFFFFFFFFull) continue;
            uint32_t rva = uint32_t(rva64);
            if (in_exec(image, rva)) pointer_candidates.insert(rva);
        }
    }
    h.pointer_candidates = pointer_candidates.size();
    std::unordered_set<uint32_t> pointer_entries;
    for (uint32_t t : pointer_candidates) {
        if (is_pdata_start(image, t) || !inside_pdata(image, t))
            pointer_entries.insert(t);
    }

    // Sweep leaf entries (outside .pdata) recursively: their own
    // direct targets are further entries. Bounded window; the sweep
    // stops at ret/int3 and never falls into a .pdata function
    // (already swept) because seeds stay inside the window and
    // branch targets outside .pdata are queued as new leaves.
    std::unordered_set<uint32_t> leaf_queue, leaf_done;
    for (uint32_t t : call_outside) leaf_queue.insert(t);
    for (uint32_t t : jmp_outside) leaf_queue.insert(t);
    while (!leaf_queue.empty()) {
        uint32_t entry = *leaf_queue.begin();
        leaf_queue.erase(leaf_queue.begin());
        if (!leaf_done.insert(entry).second) continue;
        if (image.rva_to_offset(entry) < 0) continue;
        ++h.leaf_functions_swept;
        size_t before_call = call_outside.size();
        size_t before_jmp = jmp_outside.size();
        uint32_t bound = entry + 0x10000;
        const auto& fns = image.pdata_functions;
        auto it = std::upper_bound(
            fns.begin(), fns.end(), entry,
            [](uint32_t v, const FunctionRange& f) { return v < f.begin; });
        if (it != fns.end() && it->begin > entry)
            bound = std::min(bound, it->begin);
        sweep.run(entry, bound, {entry}, true);
        if (call_outside.size() != before_call ||
            jmp_outside.size() != before_jmp) {
            for (uint32_t t : call_outside)
                if (!leaf_done.count(t)) leaf_queue.insert(t);
            for (uint32_t t : jmp_outside)
                if (!leaf_done.count(t)) leaf_queue.insert(t);
        }
    }

    h.call_targets_outside_pdata = call_outside.size();
    h.jmp_targets_outside_pdata = jmp_outside.size();
    h.rip_code_candidates = rip_candidates.size();
    h.imm_code_candidates = imm_candidates.size();
    for (uint32_t t : call_outside) entries.insert(t);
    for (uint32_t t : jmp_outside) entries.insert(t);
    for (uint32_t t : pointer_entries)
        if (entries.insert(t).second) ++h.pointer_entries_added;

    h.entries.assign(entries.begin(), entries.end());
    std::sort(h.entries.begin(), h.entries.end());
    return h;
}

}  // namespace rottr::aot
