#include "bundle.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <unordered_set>

#include "translator.h"

namespace rottr::aot {
namespace {

// ---- SHA-256 (identity prefix only) -------------------------------
struct Sha256 {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    static uint32_t rotr(uint32_t x, int n) {
        return (x >> n) | (x << (32 - n));
    }
    void block(const uint8_t* p) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b,
            0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
            0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7,
            0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
            0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152,
            0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
            0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
            0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
            0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
            0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
            0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
            0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t(p[i * 4]) << 24) | (uint32_t(p[i * 4 + 1]) << 16) |
                   (uint32_t(p[i * 4 + 2]) << 8) | p[i * 4 + 3];
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^
                          (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^
                          (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4],
                 f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + s1 + ch + k[i] + w[i];
            uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = s0 + mj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
};

void put32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i)));
}
void put64(std::vector<uint8_t>& out, uint64_t v) {
    put32(out, uint32_t(v));
    put32(out, uint32_t(v >> 32));
}
void put_str(std::vector<uint8_t>& out, const std::string& s) {
    put32(out, uint32_t(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

struct Reader {
    const std::vector<uint8_t>& d;
    size_t pos = 0;
    bool u32(uint32_t& v) {
        if (pos + 4 > d.size()) return false;
        v = uint32_t(d[pos]) | (uint32_t(d[pos + 1]) << 8) |
            (uint32_t(d[pos + 2]) << 16) | (uint32_t(d[pos + 3]) << 24);
        pos += 4;
        return true;
    }
    bool u64(uint64_t& v) {
        uint32_t lo = 0, hi = 0;
        if (!u32(lo) || !u32(hi)) return false;
        v = lo | (uint64_t(hi) << 32);
        return true;
    }
    bool str(std::string& s) {
        uint32_t n = 0;
        if (!u32(n) || pos + n > d.size()) return false;
        s.assign(reinterpret_cast<const char*>(d.data() + pos), n);
        pos += n;
        return true;
    }
};

}  // namespace

uint64_t sha256_prefix(const std::vector<uint8_t>& bytes) {
    Sha256 ctx;
    size_t i = 0;
    while (i + 64 <= bytes.size()) {
        ctx.block(bytes.data() + i);
        i += 64;
    }
    uint8_t tail[128] = {};
    size_t rem = bytes.size() - i;
    std::memcpy(tail, bytes.data() + i, rem);
    tail[rem] = 0x80;
    size_t tail_len = rem < 56 ? 64 : 128;
    uint64_t bits = uint64_t(bytes.size()) * 8;
    for (int j = 0; j < 8; ++j)
        tail[tail_len - 1 - j] = uint8_t(bits >> (8 * j));
    ctx.block(tail);
    if (tail_len == 128) ctx.block(tail + 64);
    uint64_t prefix = 0;
    for (int j = 0; j < 8; ++j) {
        uint8_t byte = uint8_t(ctx.h[j / 4] >> (24 - 8 * (j % 4)));
        prefix |= uint64_t(byte) << (8 * j);
    }
    return prefix;
}

Bundle build_bundle(const std::vector<uint8_t>& bytes,
                    const PeImage& image, const DecoderHarvest& harvest) {
    Bundle bundle;
    bundle.header.version = 2;
    bundle.header.flags = 0x1;  // DX11 forced; no-JIT bit never set
    bundle.header.exe_sha256_prefix = sha256_prefix(bytes);
    bundle.image_base = image.image_base;
    bundle.entry_rva = image.entry_rva;
    bundle.size_of_image = image.size_of_image;
    for (const ImportDll& dll : image.imports)
        for (const ImportFunction& fn : dll.symbols)
            bundle.imports.push_back(
                {dll.name, fn.name, fn.ordinal, fn.iat_rva});

    // Sorted pdata begins for size lookup / next-entry bounds.
    std::vector<uint32_t> sorted_entries = harvest.entries;
    std::sort(sorted_entries.begin(), sorted_entries.end());
    sorted_entries.erase(
        std::unique(sorted_entries.begin(), sorted_entries.end()),
        sorted_entries.end());

    auto guest_size_for = [&](uint32_t rva) -> uint32_t {
        // Inside a .pdata function: translate to its end.
        const auto& fns = image.pdata_functions;
        auto it = std::upper_bound(
            fns.begin(), fns.end(), rva,
            [](uint32_t v, const FunctionRange& f) { return v < f.begin; });
        if (it != fns.begin()) {
            const FunctionRange& f = *(it - 1);
            if (rva >= f.begin && rva < f.end) return f.end - rva;
        }
        // Leaf entry: to the next harvested entry / pdata begin /
        // section end, capped so a false-positive pointer candidate
        // cannot translate megabytes of data as code.
        uint32_t limit = rva + 0x10000;
        auto ne = std::upper_bound(sorted_entries.begin(),
                                   sorted_entries.end(), rva);
        if (ne != sorted_entries.end()) limit = std::min(limit, *ne);
        if (it != fns.end()) limit = std::min(limit, it->begin);
        const Section* s = image.section_for_rva(rva);
        if (s)
            limit = std::min(
                limit, s->virtual_address +
                           std::max(s->virtual_size, s->raw_size));
        return limit > rva ? limit - rva : 0;
    };

    struct Pending {
        uint32_t guest_rva;
        TranslatedFunction fn;
        uint32_t word_offset;
    };
    std::vector<Pending> translated;
    std::unordered_map<uint32_t, uint32_t> insn_word;  // rva -> word idx
    std::unordered_set<uint32_t> queued;
    std::deque<uint32_t> queue;
    auto enqueue = [&](uint32_t rva, bool for_target) {
        if (!rva || queued.count(rva) || insn_word.count(rva)) return;
        const Section* s = image.section_for_rva(rva);
        if (!s || !s->executable()) return;
        queued.insert(rva);
        queue.push_back(rva);
        if (for_target) ++bundle.entries_added_for_targets;
    };

    // Phase 1: .pdata starts + PE entry (authoritative functions).
    for (const FunctionRange& f : image.pdata_functions)
        enqueue(f.begin, false);
    enqueue(image.entry_rva, false);

    size_t harvest_cursor = 0;
    const size_t kMaxEntries = 250000;
    while (!queue.empty() || harvest_cursor < sorted_entries.size()) {
        if (queue.empty()) {
            // Phase 2: harvested entries not already covered by the
            // instruction map (leaf functions, vtable targets).
            while (harvest_cursor < sorted_entries.size()) {
                uint32_t rva = sorted_entries[harvest_cursor++];
                if (!insn_word.count(rva) && !queued.count(rva)) {
                    enqueue(rva, false);
                    break;
                }
            }
            continue;
        }
        if (translated.size() >= kMaxEntries) break;
        uint32_t rva = queue.front();
        queue.pop_front();
        int64_t off = image.rva_to_offset(rva);
        uint32_t size = guest_size_for(rva);
        if (off < 0 || size == 0 ||
            size_t(off) + size > bytes.size() + size) {
            continue;
        }
        size = std::min<uint32_t>(
            size, uint32_t(bytes.size() - std::min<size_t>(
                                               size_t(off), bytes.size())));
        if (size == 0) continue;
        TranslatedFunction fn = translate_function(
            bytes.data() + off, size, rva, image.image_base);
        uint32_t word_offset = uint32_t(bundle.words.size());
        for (const auto& [insn_rva, word_idx] : fn.insn_map)
            insn_word.emplace(insn_rva,
                              word_offset + uint32_t(word_idx));
        bundle.words.insert(bundle.words.end(), fn.words.begin(),
                            fn.words.end());
        bundle.guest_instructions += fn.guest_instructions;
        bundle.coverage_misses += fn.misses.size();
        // Direct targets not yet covered become entries now (AOT),
        // never a runtime compile.
        for (const Relocation& r : fn.relocations)
            if (r.cond >= -1 && r.target_rva &&
                !insn_word.count(r.target_rva))
                enqueue(r.target_rva, true);
        translated.push_back({rva, std::move(fn), word_offset});
    }

    // BRK stub for unresolved targets / unpatched stubs.
    bundle.brk_stub_word = uint32_t(bundle.words.size());
    bundle.words.push_back(arm64_brk());

    // Patch relocations. b.cond sites have a companion b word
    // (cond -6, next word): in rel19 range the b.cond goes direct
    // and the companion is a nop; out of range the condition is
    // inverted to skip the companion, which branches rel26.
    auto patch_branch = [&](uint32_t site_word, uint32_t target_word,
                            bool link, int cond) -> bool {
        int64_t byte_off =
            (int64_t(target_word) - int64_t(site_word)) * 4;
        if (cond >= 0) {
            if (byte_off >= -(1 << 20) && byte_off < (1 << 20)) {
                bundle.words[site_word] =
                    0x54000000u |
                    (uint32_t((byte_off >> 2) & 0x7FFFF) << 5) |
                    uint32_t(cond);
                return true;
            }
            return false;  // caller uses companion word
        }
        uint32_t w = arm64_branch(int32_t(byte_off), link);
        if (!w && byte_off != 0) return false;
        bundle.words[site_word] = w ? w : arm64_branch(0, link);
        return true;
    };

    std::unordered_set<uint32_t> companion_live;
    for (const Pending& p : translated) {
        for (const Relocation& r : p.fn.relocations) {
            uint32_t site = p.word_offset + uint32_t(r.word_index);
            if (r.cond <= -2 && r.cond >= -5) {
                BundleRelocKind kind =
                    r.cond == -2 ? BundleRelocKind::kDispatchCall
                    : r.cond == -3 ? BundleRelocKind::kDispatchJmp
                    : r.cond == -4 ? BundleRelocKind::kDiv128Unsigned
                                   : BundleRelocKind::kDiv128Signed;
                bundle.relocations.push_back({site, kind});
                // Default patch: BRK stub until the loader binds a
                // real host stub address.
                patch_branch(site, bundle.brk_stub_word, true, -1);
                continue;
            }
            auto tit = insn_word.find(r.target_rva);
            if (r.cond == -6) {
                // Companion b: only live when the preceding b.cond
                // was out of rel19 range (marked in companion_live).
                if (companion_live.count(site) &&
                    tit != insn_word.end()) {
                    patch_branch(site, tit->second, false, -1);
                } else {
                    bundle.words[site] = arm64_nop();
                }
                continue;
            }
            if (tit == insn_word.end()) {
                ++bundle.unresolved_targets;
                if (r.cond >= 0) {
                    // Inverted cond skips companion, companion
                    // branches to BRK stub.
                    bundle.words[site] =
                        0x54000000u | (2u << 5) |
                        uint32_t(r.cond ^ 1);
                    companion_live.insert(site + 1);
                    // Point companion at BRK via insn_word trick:
                    insn_word[r.target_rva] = bundle.brk_stub_word;
                } else {
                    patch_branch(site, bundle.brk_stub_word, r.link,
                                 r.cond);
                }
                continue;
            }
            if (patch_branch(site, tit->second, r.link, r.cond)) {
                ++bundle.direct_branches_patched;
            } else if (r.cond >= 0) {
                // Out of rel19: invert condition, skip companion b.
                bundle.words[site] =
                    0x54000000u | (2u << 5) | uint32_t(r.cond ^ 1);
                companion_live.insert(site + 1);
                ++bundle.veneers;
                ++bundle.direct_branches_patched;
            } else {
                ++bundle.unresolved_targets;
                patch_branch(site, bundle.brk_stub_word, r.link, r.cond);
            }
        }
        bundle.entries.push_back(
            {p.guest_rva,
             p.fn.insn_map.empty()
                 ? 0
                 : guest_size_for(p.guest_rva),
             p.word_offset, uint32_t(p.fn.words.size()),
             uint32_t(p.fn.misses.size())});
    }
    std::sort(bundle.entries.begin(), bundle.entries.end(),
              [](const BundleEntry& a, const BundleEntry& b) {
                  return a.guest_rva < b.guest_rva;
              });
    bundle.header.entry_count = uint32_t(bundle.entries.size());
    return bundle;
}

std::vector<uint8_t> serialize_bundle(const Bundle& b) {
    std::vector<uint8_t> out;
    out.insert(out.end(), {'R', 'A', 'O', 'T'});
    put32(out, b.header.version);
    put64(out, b.header.exe_sha256_prefix);
    put32(out, uint32_t(b.entries.size()));
    put32(out, b.header.flags);
    put64(out, b.image_base);
    put32(out, b.entry_rva);
    put32(out, b.size_of_image);
    put32(out, b.brk_stub_word);
    put32(out, uint32_t(b.words.size()));
    for (uint32_t w : b.words) put32(out, w);
    for (const BundleEntry& e : b.entries) {
        put32(out, e.guest_rva);
        put32(out, e.guest_size);
        put32(out, e.word_offset);
        put32(out, e.word_count);
        put32(out, e.miss_count);
    }
    put32(out, uint32_t(b.relocations.size()));
    for (const BundleRelocation& r : b.relocations) {
        put32(out, r.word_index);
        put32(out, uint32_t(r.kind));
    }
    put32(out, uint32_t(b.imports.size()));
    for (const BundleImport& imp : b.imports) {
        put_str(out, imp.dll);
        put_str(out, imp.symbol);
        put32(out, imp.ordinal);
        put32(out, imp.iat_rva);
    }
    put64(out, uint64_t(b.guest_instructions));
    put64(out, uint64_t(b.coverage_misses));
    put64(out, uint64_t(b.direct_branches_patched));
    put64(out, uint64_t(b.veneers));
    put64(out, uint64_t(b.unresolved_targets));
    put64(out, uint64_t(b.entries_added_for_targets));
    return out;
}

bool deserialize_bundle(const std::vector<uint8_t>& bytes, Bundle& out,
                        std::string& error) {
    out = Bundle{};
    Reader r{bytes};
    if (bytes.size() < 4 || std::memcmp(bytes.data(), "RAOT", 4)) {
        error = "not a RAOT bundle";
        return false;
    }
    r.pos = 4;
    uint32_t entry_count = 0, word_count = 0;
    if (!r.u32(out.header.version) ||
        !r.u64(out.header.exe_sha256_prefix) || !r.u32(entry_count) ||
        !r.u32(out.header.flags) || !r.u64(out.image_base) ||
        !r.u32(out.entry_rva) || !r.u32(out.size_of_image) ||
        !r.u32(out.brk_stub_word) || !r.u32(word_count)) {
        error = "truncated bundle header";
        return false;
    }
    out.header.entry_count = entry_count;
    if (!bundle_header_valid(out.header)) {
        error = "bundle header invalid (DX11/no-JIT flags)";
        return false;
    }
    out.words.resize(word_count);
    for (uint32_t& w : out.words)
        if (!r.u32(w)) {
            error = "truncated bundle code";
            return false;
        }
    out.entries.resize(entry_count);
    for (BundleEntry& e : out.entries) {
        if (!r.u32(e.guest_rva) || !r.u32(e.guest_size) ||
            !r.u32(e.word_offset) || !r.u32(e.word_count) ||
            !r.u32(e.miss_count)) {
            error = "truncated bundle entries";
            return false;
        }
        if (uint64_t(e.word_offset) + e.word_count > word_count) {
            error = "bundle entry outside code blob";
            return false;
        }
    }
    uint32_t reloc_count = 0;
    if (!r.u32(reloc_count)) {
        error = "truncated bundle relocations";
        return false;
    }
    out.relocations.resize(reloc_count);
    for (BundleRelocation& rel : out.relocations) {
        uint32_t kind = 0;
        if (!r.u32(rel.word_index) || !r.u32(kind) || kind > 3 ||
            rel.word_index >= word_count) {
            error = "bad bundle relocation";
            return false;
        }
        rel.kind = BundleRelocKind(kind);
    }
    uint32_t import_count = 0;
    if (!r.u32(import_count)) {
        error = "truncated bundle imports";
        return false;
    }
    out.imports.resize(import_count);
    for (BundleImport& imp : out.imports) {
        uint32_t ordinal = 0;
        if (!r.str(imp.dll) || !r.str(imp.symbol) || !r.u32(ordinal) ||
            !r.u32(imp.iat_rva)) {
            error = "truncated bundle imports";
            return false;
        }
        imp.ordinal = uint16_t(ordinal);
    }
    uint64_t v = 0;
    auto stat = [&](size_t& dst) {
        if (r.u64(v)) dst = size_t(v);
    };
    stat(out.guest_instructions);
    stat(out.coverage_misses);
    stat(out.direct_branches_patched);
    stat(out.veneers);
    stat(out.unresolved_targets);
    stat(out.entries_added_for_targets);
    return true;
}

}  // namespace rottr::aot
