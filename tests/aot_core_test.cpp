// Host test for the AOT core: synthetic PE only, no game files.
#include "../app/src/main/cpp/aot/aot_core.h"

#include <cassert>
#include <cstring>
#include <iostream>

using namespace rottr::aot;

static void put16(std::vector<uint8_t>& d, size_t o, uint16_t v) {
    d[o] = v & 0xFF; d[o + 1] = v >> 8;
}
static void put32(std::vector<uint8_t>& d, size_t o, uint32_t v) {
    for (int i = 0; i < 4; ++i) d[o + i] = (v >> (8 * i)) & 0xFF;
}
static void put64(std::vector<uint8_t>& d, size_t o, uint64_t v) {
    put32(d, o, uint32_t(v)); put32(d, o + 4, uint32_t(v >> 32));
}

int main() {
    // HLE routing from the census DLL set.
    assert(hle_route("KERNEL32.dll") == HleRoute::kKernel);
    assert(hle_route("api-ms-win-crt-heap-l1-1-0.dll") == HleRoute::kCrt);
    assert(hle_route("MSVCP140.dll") == HleRoute::kCppStdlib);
    assert(hle_route("steam_api64.dll") ==
           HleRoute::kOfflineHonestFailure);
    assert(hle_route("EOSSDK-Win64-Shipping.dll") ==
           HleRoute::kOfflineHonestFailure);
    assert(hle_route("bink2w64.dll") == HleRoute::kMovie);
    assert(hle_route("HID.DLL") == HleRoute::kGamepad);
    assert(hle_route("mystery.dll") == HleRoute::kUnknown);

    // DX11 bound, DX12 never.
    assert(is_dx11_entry_point("D3D11CreateDevice"));
    assert(!is_dx11_entry_point("D3D12CreateDevice"));
    assert(is_dx12_entry_point("D3D12CreateDevice"));

    // Bundle: DX11 flag required, JIT flag forbidden.
    BundleHeader h;
    h.flags = 0x1;
    assert(bundle_header_valid(h));
    h.flags = 0x3;
    assert(!bundle_header_valid(h));

    // Synthetic PE32+: one exec section, one .pdata function covering
    // RVA 0x1000-0x1100, a call inside it and a call to a leaf at
    // 0x1200 outside .pdata.
    std::vector<uint8_t> d(0x2000, 0);
    d[0] = 'M'; d[1] = 'Z';
    put32(d, 0x3C, 0x80);
    std::memcpy(&d[0x80], "PE\0\0", 4);
    put16(d, 0x84, 0x8664);          // machine
    put16(d, 0x86, 2);               // sections
    put16(d, 0x94, 240);             // optional header size
    size_t opt = 0x98;
    put16(d, opt, 0x20B);
    put32(d, opt + 16, 0x1000);      // entry
    put64(d, opt + 24, 0x140000000ull);
    put32(d, opt + 56, 0x3000);
    // exception directory -> RVA 0x2000, 12 bytes
    put32(d, opt + 112 + 3 * 8, 0x2000);
    put32(d, opt + 112 + 3 * 8 + 4, 12);
    size_t soff = opt + 240;
    auto section = [&](int i, const char* name, uint32_t va,
                       uint32_t raw, uint32_t chars) {
        size_t o = soff + size_t(i) * 40;
        std::memcpy(&d[o], name, std::strlen(name));
        put32(d, o + 8, 0x1000);
        put32(d, o + 12, va);
        put32(d, o + 16, 0x1000);
        put32(d, o + 20, raw);
        put32(d, o + 36, chars);
    };
    section(0, ".text", 0x1000, 0x400, 0x60000000);
    section(1, ".pdata", 0x2000, 0x1400, 0x40000000);
    // .pdata entry: begin 0x1000 end 0x1100
    put32(d, 0x1400, 0x1000);
    put32(d, 0x1404, 0x1100);
    // call at RVA 0x1000 -> 0x1050 (inside), call at 0x1010 -> 0x1200
    d[0x400] = 0xE8; put32(d, 0x401, 0x1050 - 0x1005);
    d[0x410] = 0xE8; put32(d, 0x411, 0x1200 - 0x1015);
    std::memcpy(&d[0x500], "-nolauncher", 11);

    PeImage img;
    std::string err;
    assert(parse_pe(d, img, err));
    assert(img.machine == 0x8664 && img.entry_rva == 0x1000);
    assert(img.has_nolauncher && !img.has_denuvo_section);
    assert(img.pdata_functions.size() == 1);
    Harvest hv = harvest(d, img);
    assert(hv.pdata_functions == 1);
    assert(hv.direct_targets == 2);
    assert(hv.targets_outside_pdata == 1);
    assert(hv.minimum_entries == 2);

    // Garbage is rejected, never executed.
    PeImage bad;
    assert(!parse_pe(std::vector<uint8_t>(64, 0), bad, err));

    std::cout << "aot_core_test PASS\n";
    return 0;
}
