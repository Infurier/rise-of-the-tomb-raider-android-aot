#include "aot_core.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <unordered_set>

namespace rottr::aot {
namespace {

uint16_t rd16(const std::vector<uint8_t>& d, size_t o) {
    return o + 2 <= d.size() ? uint16_t(d[o] | (d[o + 1] << 8)) : 0;
}
uint32_t rd32(const std::vector<uint8_t>& d, size_t o) {
    return o + 4 <= d.size()
               ? uint32_t(d[o]) | (uint32_t(d[o + 1]) << 8) |
                     (uint32_t(d[o + 2]) << 16) | (uint32_t(d[o + 3]) << 24)
               : 0;
}
uint64_t rd64(const std::vector<uint8_t>& d, size_t o) {
    return o + 8 <= d.size() ? uint64_t(rd32(d, o)) |
                                   (uint64_t(rd32(d, o + 4)) << 32)
                             : 0;
}
std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}
std::string cstr_at(const std::vector<uint8_t>& d, int64_t off) {
    if (off < 0 || size_t(off) >= d.size()) return {};
    size_t end = size_t(off);
    while (end < d.size() && d[end]) ++end;
    return std::string(reinterpret_cast<const char*>(d.data() + off),
                       end - size_t(off));
}

}  // namespace

const Section* PeImage::section_for_rva(uint32_t rva) const {
    for (const Section& s : sections) {
        uint32_t span = std::max(s.virtual_size, s.raw_size);
        if (rva >= s.virtual_address && rva < s.virtual_address + span)
            return &s;
    }
    return nullptr;
}

int64_t PeImage::rva_to_offset(uint32_t rva) const {
    const Section* s = section_for_rva(rva);
    if (!s) return -1;
    uint32_t delta = rva - s->virtual_address;
    if (delta >= s->raw_size) return -1;  // zero-fill only
    return int64_t(s->raw_offset) + delta;
}

bool parse_pe(const std::vector<uint8_t>& d, PeImage& out,
              std::string& error) {
    out = PeImage{};
    if (d.size() < 0x40 || d[0] != 'M' || d[1] != 'Z') {
        error = "not an MZ executable";
        return false;
    }
    size_t pe = rd32(d, 0x3C);
    if (pe + 24 > d.size() || std::memcmp(&d[pe], "PE\0\0", 4)) {
        error = "missing PE signature";
        return false;
    }
    out.machine = rd16(d, pe + 4);
    uint16_t nsec = rd16(d, pe + 6);
    uint16_t opt_size = rd16(d, pe + 20);
    size_t opt = pe + 24;
    if (opt + opt_size > d.size() || rd16(d, opt) != 0x20B) {
        error = "not a PE32+ optional header";
        return false;
    }
    out.entry_rva = rd32(d, opt + 16);
    out.image_base = rd64(d, opt + 24);
    out.size_of_image = rd32(d, opt + 56);
    out.stack_reserve = rd64(d, opt + 72);
    out.stack_commit = rd64(d, opt + 80);
    out.heap_reserve = rd64(d, opt + 88);
    out.heap_commit = rd64(d, opt + 96);

    size_t soff = opt + opt_size;
    for (int i = 0; i < nsec; ++i) {
        size_t o = soff + size_t(i) * 40;
        if (o + 40 > d.size()) break;
        Section s;
        char name[9] = {};
        std::memcpy(name, &d[o], 8);
        s.name = name;
        s.virtual_size = rd32(d, o + 8);
        s.virtual_address = rd32(d, o + 12);
        s.raw_size = rd32(d, o + 16);
        s.raw_offset = rd32(d, o + 20);
        s.characteristics = rd32(d, o + 36);
        if (lower(s.name).find("denuvo") != std::string::npos)
            out.has_denuvo_section = true;
        out.sections.push_back(std::move(s));
    }

    const char* needle = "-nolauncher";
    for (size_t i = 0; i + 11 <= d.size(); ++i)
        if (!std::memcmp(&d[i], needle, 11)) {
            out.has_nolauncher = true;
            break;
        }

    // Data directories start at opt+112 in PE32+.
    auto directory = [&](int idx, uint32_t& rva, uint32_t& size) {
        size_t o = opt + 112 + size_t(idx) * 8;
        rva = (o + 8 <= opt + opt_size) ? rd32(d, o) : 0;
        size = (o + 8 <= opt + opt_size) ? rd32(d, o + 4) : 0;
    };

    // Imports (directory 1): descriptor array, 20 bytes each.
    uint32_t imp_rva = 0, imp_size = 0;
    directory(1, imp_rva, imp_size);
    for (uint32_t desc = imp_rva; desc; desc += 20) {
        int64_t o = out.rva_to_offset(desc);
        if (o < 0 || size_t(o) + 20 > d.size()) break;
        uint32_t oft = rd32(d, size_t(o));
        uint32_t name_rva = rd32(d, size_t(o) + 12);
        uint32_t ft = rd32(d, size_t(o) + 16);
        if (!oft && !name_rva && !ft) break;
        ImportDll dll;
        dll.name = cstr_at(d, out.rva_to_offset(name_rva));
        dll.first_thunk_rva = ft;
        uint32_t thunk_rva = oft ? oft : ft;
        for (uint32_t t = thunk_rva; t; t += 8) {
            int64_t to = out.rva_to_offset(t);
            if (to < 0 || rd64(d, size_t(to)) == 0) break;
            uint64_t thunk = rd64(d, size_t(to));
            ImportFunction fn;
            // IAT slot RVA: FirstThunk array, same index as the
            // OriginalFirstThunk walk (t - thunk_rva is the offset).
            fn.iat_rva = ft ? ft + (t - thunk_rva) : 0;
            if (thunk >> 63) {
                fn.ordinal = uint16_t(thunk & 0xFFFF);
            } else {
                // Hint/name: u16 hint followed by the symbol name.
                int64_t no = out.rva_to_offset(uint32_t(thunk & 0x7FFFFFFF));
                fn.name = cstr_at(d, no < 0 ? -1 : no + 2);
            }
            dll.symbols.push_back(std::move(fn));
            ++dll.functions;
        }
        if (!dll.name.empty()) out.imports.push_back(std::move(dll));
    }

    // Exception directory (3): .pdata RUNTIME_FUNCTION array, 12 B each.
    uint32_t exc_rva = 0, exc_size = 0;
    directory(3, exc_rva, exc_size);
    int64_t exc_off = out.rva_to_offset(exc_rva);
    if (exc_off >= 0) {
        for (uint32_t i = 0; i + 12 <= exc_size; i += 12) {
            size_t o = size_t(exc_off) + i;
            if (o + 12 > d.size()) break;
            uint32_t begin = rd32(d, o), end = rd32(d, o + 4);
            if (begin && end > begin)
                out.pdata_functions.push_back({begin, end});
        }
        std::sort(out.pdata_functions.begin(), out.pdata_functions.end(),
                  [](const FunctionRange& a, const FunctionRange& b) {
                      return a.begin < b.begin;
                  });
    }
    // Base relocations (directory 5) + TLS directory (9): the guest
    // loader needs both to map the image at a non-preferred base and
    // to set up the main thread's TLS block.
    uint32_t rel_rva = 0, rel_size = 0;
    directory(5, rel_rva, rel_size);
    for (uint32_t done = 0; done + 8 <= rel_size;) {
        int64_t o = out.rva_to_offset(rel_rva + done);
        if (o < 0 || size_t(o) + 8 > d.size()) break;
        uint32_t page = rd32(d, size_t(o));
        uint32_t block = rd32(d, size_t(o) + 4);
        if (block < 8 || done + block > rel_size + 8) break;
        for (uint32_t i = 8; i + 2 <= block; i += 2) {
            uint16_t e = rd16(d, size_t(o) + i);
            if (e >> 12)  // type 0 is padding
                out.relocations.push_back(
                    {page + (e & 0xFFF), uint16_t(e >> 12)});
        }
        done += block;
    }
    directory(9, out.tls_rva, out.tls_size);
    return true;
}

Harvest harvest(const std::vector<uint8_t>& d, const PeImage& image) {
    Harvest h;
    h.pdata_functions = image.pdata_functions.size();
    std::unordered_set<uint32_t> targets;
    for (const Section& s : image.sections) {
        if (!s.executable()) continue;
        size_t start = s.raw_offset;
        size_t end = std::min(d.size(), start + size_t(s.raw_size));
        for (size_t i = start; i + 5 <= end; ++i) {
            uint8_t op = d[i];
            if (op != 0xE8 && op != 0xE9) continue;  // call/jmp rel32
            int32_t rel = int32_t(rd32(d, i + 1));
            uint32_t site_rva = s.virtual_address + uint32_t(i - start);
            int64_t target = int64_t(site_rva) + 5 + rel;
            if (target < 0 || target > 0xFFFFFFFFll) continue;
            const Section* ts = image.section_for_rva(uint32_t(target));
            if (ts && ts->executable()) targets.insert(uint32_t(target));
        }
    }
    h.direct_targets = targets.size();
    const auto& fns = image.pdata_functions;
    for (uint32_t t : targets) {
        auto it = std::upper_bound(
            fns.begin(), fns.end(), t,
            [](uint32_t v, const FunctionRange& f) { return v < f.begin; });
        bool inside = it != fns.begin() && t < (it - 1)->end;
        if (!inside) ++h.targets_outside_pdata;
    }
    h.minimum_entries = h.pdata_functions + h.targets_outside_pdata;
    return h;
}

HleRoute hle_route(const std::string& dll_name) {
    std::string n = lower(dll_name);
    if (n.rfind("api-ms-win-crt-", 0) == 0 || n == "ucrtbase.dll")
        return HleRoute::kCrt;
    if (n == "kernel32.dll" || n == "kernelbase.dll")
        return HleRoute::kKernel;
    if (n == "user32.dll") return HleRoute::kUser;
    if (n.rfind("msvcp", 0) == 0 || n.rfind("vcruntime", 0) == 0)
        return HleRoute::kCppStdlib;
    if (n == "winmm.dll" || n == "msacm32.dll" || n.rfind("xaudio", 0) == 0)
        return HleRoute::kAudio;
    if (n == "ws2_32.dll" || n == "wininet.dll") return HleRoute::kSockets;
    if (n == "advapi32.dll" || n == "crypt32.dll" || n == "setupapi.dll")
        return HleRoute::kRegistry;
    if (n == "gdi32.dll" || n == "uxtheme.dll")
        return HleRoute::kGraphicsDialog;
    if (n == "hid.dll" || n.rfind("xinput", 0) == 0)
        return HleRoute::kGamepad;
    if (n.rfind("bink", 0) == 0) return HleRoute::kMovie;
    if (n.rfind("steam_api", 0) == 0 || n.rfind("eos", 0) == 0)
        return HleRoute::kOfflineHonestFailure;
    if (n == "dbghelp.dll" || n == "stream_engine.dll" ||
        n == "openvr_api.dll" || n == "ole32.dll" || n == "shell32.dll" ||
        n == "faultrep.dll" || n == "shlwapi.dll" ||
        n == "iphlpapi.dll" || n == "comdlg32.dll")
        return HleRoute::kStub;
    return HleRoute::kUnknown;
}

const char* hle_route_name(HleRoute route) {
    switch (route) {
        case HleRoute::kKernel: return "kernel HLE";
        case HleRoute::kUser: return "window/input HLE";
        case HleRoute::kCrt: return "CRT HLE";
        case HleRoute::kCppStdlib: return "C++ stdlib HLE";
        case HleRoute::kAudio: return "audio HLE";
        case HleRoute::kSockets: return "sockets HLE";
        case HleRoute::kRegistry: return "registry/crypto HLE";
        case HleRoute::kGraphicsDialog: return "dialog HLE";
        case HleRoute::kGamepad: return "gamepad HLE";
        case HleRoute::kMovie: return "movie decode/stub";
        case HleRoute::kOfflineHonestFailure:
            return "offline, honest failure";
        case HleRoute::kStub: return "stub";
        case HleRoute::kUnknown: return "UNROUTED";
    }
    return "UNROUTED";
}

bool is_dx11_entry_point(const std::string& symbol) {
    return symbol == "D3D11CreateDevice" ||
           symbol == "D3D11CreateDeviceAndSwapChain" ||
           symbol == "D3D11CoreCreateDevice";
}

bool is_dx12_entry_point(const std::string& symbol) {
    return symbol.rfind("D3D12", 0) == 0;
}

bool bundle_header_valid(const BundleHeader& h) {
    return std::memcmp(h.magic, "RAOT", 4) == 0 &&
           (h.version == 1 || h.version == 2) &&
           (h.flags & 0x1u) &&        // DX11 forced
           !(h.flags & 0x2u);         // no-JIT bit must never be set
}

}  // namespace rottr::aot
