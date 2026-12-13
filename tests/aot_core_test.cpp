// Host test for the AOT core: synthetic PE only, no game files.
#include "../app/src/main/cpp/aot/aot_core.h"
#include "../app/src/main/cpp/aot/bundle.h"
#include "../app/src/main/cpp/aot/dispatch.h"
#include "../app/src/main/cpp/aot/guest_loader.h"
#include "../app/src/main/cpp/aot/decoder_harvest.h"
#include "../app/src/main/cpp/aot/dxvk_bridge.h"
#include "../app/src/main/cpp/aot/hle_crt.h"
#include "../app/src/main/cpp/aot/hle_extra.h"
#include "../app/src/main/cpp/aot/hle_runtime.h"
#include "../app/src/main/cpp/aot/trampoline.h"
#include "../app/src/main/cpp/aot/hle_stubs.h"
#include "../app/src/main/cpp/aot/perf.h"
#include "../app/src/main/cpp/aot/translator.h"
#include "../app/src/main/cpp/aot/x86_decoder.h"
#include <cstdio>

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

int main(int argc, char** argv) {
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

    // ---- x86-64 decoder -------------------------------------------
    auto dec = [](std::initializer_list<uint8_t> code, uint32_t rva) {
        std::vector<uint8_t> v(code);
        Decoded d;
        bool ok = decode_one(v.data(), v.size(), rva, d);
        assert(ok);
        return d;
    };
    // push rbp; mov rbp,rsp; sub rsp,0x20
    assert(dec({0x55}, 0x1000).length == 1);
    Decoded movrr = dec({0x48, 0x89, 0xE5}, 0x1000);
    assert(movrr.length == 3 && movrr.reg_full == 4 && movrr.rm_full == 5);
    Decoded sub = dec({0x48, 0x83, 0xEC, 0x20}, 0x1000);
    assert(sub.length == 4 && sub.reg == 5 && sub.imm == 0x20);
    // call rel32 -> 0x1050 from 0x1000
    Decoded call = dec({0xE8, 0x4B, 0, 0, 0}, 0x1000);
    assert(call.kind == InsnKind::kCallDirect &&
           call.branch_target == 0x1050);
    // je rel8, jcc rel32
    assert(dec({0x74, 0x05}, 0x1000).branch_target == 0x1007);
    Decoded jcc = dec({0x0F, 0x85, 0xFB, 0xFF, 0xFF, 0xFF}, 0x1000);
    assert(jcc.kind == InsnKind::kJmpCond && jcc.length == 6 &&
           jcc.branch_target == 0x1001);
    // lea rax,[rip+0x10] at 0x1000 -> 0x1017
    Decoded lea = dec({0x48, 0x8D, 0x05, 0x10, 0, 0, 0}, 0x1000);
    assert(lea.kind == InsnKind::kLea && lea.rip_target == 0x1017);
    // mov rax, imm64; SSE movaps xmm0,[rcx]; indirect call [rax]
    Decoded movi = dec({0x48, 0xB8, 1, 2, 3, 4, 5, 6, 7, 8}, 0x1000);
    assert(movi.length == 10 && movi.imm64 == 0x0807060504030201ull);
    assert(dec({0x0F, 0x28, 0x01}, 0x1000).length == 3);
    assert(dec({0xFF, 0xD0}, 0x1000).kind == InsnKind::kCallIndirect);
    assert(dec({0xFF, 0x24, 0xC5, 0, 0x20, 0, 0}, 0x1000).kind ==
           InsnKind::kJmpIndirect);  // jmp [rax*8+0x2000] jump table
    // VEX is flagged unsupported (census: zero AVX), never decoded.
    {
        uint8_t vex[] = {0xC5, 0xF8, 0x77};
        Decoded d;
        assert(!decode_one(vex, sizeof vex, 0x1000, d) && d.vex);
    }

    // ---- decoder harvest on the synthetic PE ----------------------
    // .text at file 0x400: fn 0x1000: call 0x1200 (leaf); ret.
    // Leaf bytes at 0x1200 are outside .pdata; a data pointer to
    // 0x1200 sits in .pdata section raw area used as data here.
    d[0x400] = 0xE8; put32(d, 0x401, 0x1200 - 0x1005);
    d[0x405] = 0xC3;
    for (int i = 0x406; i < 0x500; ++i) d[i] = 0xCC;
    put64(d, 0x1500, 0x140000000ull + 0x1200);
    PeImage img2;
    assert(parse_pe(d, img2, err));
    DecoderHarvest dh = decoder_harvest(d, img2);
    assert(dh.functions_swept == 1);
    assert(dh.direct_call_sites >= 1);
    assert(dh.call_targets_outside_pdata == 1);
    assert(dh.vex_seen == 0);
    bool leaf_in_entries = false;
    for (uint32_t e : dh.entries) leaf_in_entries |= e == 0x1200;
    assert(leaf_in_entries);

    // ---- ARM64 encoders (known encodings) -------------------------
    assert(arm64_nop() == 0xD503201Fu);
    assert(arm64_ret() == 0xD65F03C0u);
    assert(arm64_mov_reg(0, 1) == 0xAA0103E0u);       // mov x0, x1
    assert(arm64_add_imm(0, 0, 1, false) == 0x91000400u);  // add x0,x0,#1
    assert(arm64_add_imm(31, 31, 16, true) == 0xD10043FFu);  // sub sp,sp,#16
    assert(arm64_branch(8, true) == 0x94000002u);     // bl +8
    assert(arm64_branch(-4, false) == 0x17FFFFFFu);   // b -4
    assert(arm64_branch(1 << 28, true) == 0);         // out of rel26
    assert(arm64_str_pre(0, 31, -16) == 0xF81F0FE0u); // str x0,[sp,#-16]!
    assert(arm64_ldr_post(0, 31, 16) == 0xF84107E0u); // ldr x0,[sp],#16
    assert(guest_reg_host(0) == 19 && guest_reg_host(4) == 23);
    assert(guest_reg_host(15) == 15);
    assert(guest_xmm_host(15) == 15 && guest_xmm_host(16) == -1);

    // ---- translator skeleton --------------------------------------
    // push rbp; mov rbp,rsp; xor eax,eax; call +0x10; pop rbp; ret
    uint8_t fn_code[] = {0x55, 0x48, 0x89, 0xE5, 0x31, 0xC0,
                         0xE8, 0x10, 0, 0, 0, 0x5D, 0xC3};
    TranslatedFunction tf =
        translate_function(fn_code, sizeof fn_code, 0x1000, 0x140000000ull);
    assert(tf.guest_instructions == 6);
    assert(tf.misses.empty());
    assert(tf.relocations.size() == 1 &&
           tf.relocations[0].target_rva == 0x1000 + 11 + 0x10 &&
           tf.relocations[0].link);
    assert(tf.words.back() == arm64_ret());
    // Unsupported guest op -> recorded miss + BRK, never silent.
    uint8_t sse_code[] = {0x0F, 0x28, 0x01, 0xC3};  // movaps xmm0,[rcx]
    TranslatedFunction sf =
        translate_function(sse_code, sizeof sse_code, 0x1000, 0x140000000ull);
    assert(sf.misses.empty());
    uint8_t bad_code[] = {0x0F, 0x0B, 0xC3};  // ud2: honest miss
    TranslatedFunction bf =
        translate_function(bad_code, sizeof bad_code, 0x1000, 0x140000000ull);
    assert(bf.misses.size() == 1 && bf.words[0] == arm64_brk());

    // ---- HLE stub registry ----------------------------------------
    assert(resolve_hle("KERNEL32.dll", "IsDebuggerPresent").disposition ==
           HleDisposition::kImplemented);
    assert(resolve_hle("steam_api64.dll", "SteamAPI_Init").disposition ==
           HleDisposition::kHonestFailure);
    assert(resolve_hle("EOSSDK-Win64-Shipping.dll", "EOS_Initialize")
               .disposition == HleDisposition::kHonestFailure);
    assert(resolve_hle("KERNEL32.dll", "CreateFileW").disposition ==
           HleDisposition::kImplemented);
    assert(resolve_hle("d3d11.dll", "D3D11CreateDevice").disposition ==
           HleDisposition::kUnimplemented);  // no fake DX11 success
    assert(resolve_hle("d3d12.dll", "D3D12CreateDevice").disposition ==
           HleDisposition::kUnimplemented);  // DX12 never bound

    // Translator hot-core additions + perf model.
    assert(arm64_ldr_imm(0, 0, 0) == 0xF9400000u);   // ldr x0,[x0]
    assert(arm64_str_imm(0, 0, 8) == 0xF9000400u);   // str x0,[x0,#8]
    assert(arm64_shift_imm(0, 0, 1, 0) == 0xD37FF800u);  // lsl x0,x0,#1
    assert(arm64_logic_reg(0, 0, 1, 0) == 0x8A010000u);  // and x0,x0,x1
    {
        // cmp rax,0 ; jne +5 ; mov rcx,[rsp+0x20] ; ret
        uint8_t code[] = {0x48, 0x83, 0xF8, 0x00, 0x75, 0x05,
                          0x48, 0x8B, 0x4C, 0x24, 0x20, 0xC3};
        TranslatedFunction t =
            translate_function(code, sizeof code, 0x1000, 0x140000000ull);
        // cmp/jne/SIB load/ret all covered now.
        assert(t.relocations.size() == 2 && t.relocations[0].cond == 1 &&
               t.relocations[1].cond == -6);  // b.cond + companion b
        assert(t.misses.empty());
    }
    {
        PerfConfig fast = preset_fastest();
        assert(fast.fps_cap == 120 && fast.zerofg == ZeroFg::kOff);
        assert(fast.resolution_scale_pct == 75 && fast.cas_sharpening);
        assert(perf_config_text(fast).find("zerofg=0") != std::string::npos);
        // GameHub-class base rates: ZeroFG off; heavy-area drop: x2.
        assert(zerofg_recommended(90, 120) == ZeroFg::kOff);
        assert(zerofg_recommended(45, 120) == ZeroFg::kX2);
        assert(zerofg_recommended(30, 120) == ZeroFg::kX3);
        FramePacer pacer{fast};
        assert(pacer.interval_ns() == 1000000000 / 120);
        int64_t grid = 1000000000 / 120;
        int64_t dl = pacer.next_deadline_ns(0, 1);
        assert(dl >= grid && dl % grid == 0);
        PerfConfig fg = preset_balanced();
        fg.fps_cap = 30;
        fg.zerofg = ZeroFg::kX2;
        FramePacer fg_pacer{fg};
        assert(fg_pacer.interval_ns() == (1000000000 / 30) / 2);
    }

    // ---- SSE2 translator ------------------------------------------
    {
        // movaps xmm0,[rcx]; addps xmm0,xmm1; mulss xmm2,[rdx];
        // xorps xmm3,xmm3; shufps xmm0,xmm1,0x44; ret
        uint8_t code[] = {0x0F, 0x28, 0x01, 0x0F, 0x58, 0xC1,
                          0xF3, 0x0F, 0x59, 0x12, 0x0F, 0x57, 0xDB,
                          0x0F, 0xC6, 0xC1, 0x44, 0xC3};
        TranslatedFunction t =
            translate_function(code, sizeof code, 0x1000, 0x140000000ull);
        assert(t.misses.empty());
        // addps xmm0,xmm1 -> fadd v0.4s,v0.4s,v1.4s = 4E03D400
        bool saw_fadd = false;
        for (uint32_t w : t.words) saw_fadd |= w == 0x4E03D400u;
        assert(saw_fadd);
    }
    {
        // Indirect call [rax] -> dispatch relocation cond -2.
        uint8_t code[] = {0xFF, 0xD0, 0xC3};
        TranslatedFunction t =
            translate_function(code, sizeof code, 0x1000, 0x140000000ull);
        assert(t.misses.empty());
        assert(t.relocations.size() == 1 &&
               t.relocations[0].cond == -2);
    }

    // ---- HLE runtime ----------------------------------------------
    {
        hle_reset_state_for_tests();
        uint64_t args[12] = {};
        uint64_t rv = 0;
        args[0] = 1234;
        assert(hle_call("KERNEL32.dll", "SetLastError", args, rv) ==
               HleCallResult::kOk);
        assert(hle_call("KERNEL32.dll", "GetLastError", args, rv) ==
                   HleCallResult::kOk && rv == 1234);
        assert(hle_call("KERNEL32.dll", "IsProcessorFeaturePresent",
                        args, rv) == HleCallResult::kOk);
        args[0] = 6;  // PF_XMMI
        assert(hle_call("KERNEL32.dll", "IsProcessorFeaturePresent",
                        args, rv) == HleCallResult::kOk && rv == 1);
        args[0] = 39;  // AVX: never advertised
        assert(hle_call("KERNEL32.dll", "IsProcessorFeaturePresent",
                        args, rv) == HleCallResult::kOk && rv == 0);
        // Heap round-trip
        args[0] = 0; args[1] = 0x8; args[2] = 64;
        assert(hle_call("KERNEL32.dll", "HeapAlloc", args, rv) ==
                   HleCallResult::kOk && rv != 0);
        uint64_t ptr = rv;
        assert(reinterpret_cast<uint8_t*>(uintptr_t(ptr))[0] == 0);
        args[0] = 0; args[1] = 0; args[2] = ptr;
        assert(hle_call("KERNEL32.dll", "HeapFree", args, rv) ==
                   HleCallResult::kOk && rv == 1);
        // Registry round-trip (wide)
        uint16_t subkey[] = {'G', 'r', 'a', 'p', 'h', 'i', 'c', 's', 0};
        uint16_t valname[] = {'D', 'X', '1', '1', 0};
        uint64_t handle = 0;
        args[0] = 0x80000001ull;  // HKEY_CURRENT_USER token
        args[1] = uint64_t(uintptr_t(subkey));
        args[7] = uint64_t(uintptr_t(&handle));
        assert(hle_call("ADVAPI32.dll", "RegCreateKeyExW", args, rv) ==
                   HleCallResult::kOk && rv == 0 && handle != 0);
        uint32_t dx11 = 1;
        args[0] = handle;
        args[1] = uint64_t(uintptr_t(valname));
        args[4] = uint64_t(uintptr_t(&dx11));
        args[5] = 4;
        assert(hle_call("ADVAPI32.dll", "RegSetValueExW", args, rv) ==
                   HleCallResult::kOk && rv == 0);
        uint32_t out = 0, cap = 4;
        args[4] = uint64_t(uintptr_t(&out));
        args[5] = uint64_t(uintptr_t(&cap));
        assert(hle_call("ADVAPI32.dll", "RegQueryValueExW", args, rv) ==
                   HleCallResult::kOk && rv == 0 && out == 1);
        // Honest failure + unimplemented stay honest.
        assert(hle_call("steam_api64.dll", "SteamAPI_Init", args, rv) ==
               HleCallResult::kHonestFailure);
        // CreateFileW is implemented now; with no game root set it
        // fails honestly with INVALID_HANDLE_VALUE.
        hle_set_game_root("");
        args[0] = 0; args[1] = 0; args[4] = 3;
        assert(hle_call("KERNEL32.dll", "CreateFileW", args, rv) ==
                   HleCallResult::kOk &&
               rv == ~uint64_t(0));
        assert(resolve_hle("KERNEL32.dll", "HeapAlloc").disposition ==
               HleDisposition::kImplemented);
    }

    // ---- DXVK bridge ----------------------------------------------
    {
        PerfConfig fast = preset_fastest();
        DxvkConfig cfg = dxvk_config_for(fast, "/tmp/cache");
        assert(cfg.async_compile && cfg.state_cache);
        assert(cfg.max_frame_latency == 1);
        assert(dxvk_conf_text(cfg).find("maxFrameLatency") !=
               std::string::npos);
        assert(!dxvk_available());  // honest until library vendored
        assert(!dxvk_com_methods().empty());
        uint64_t before = present_stats().real_presents;
        note_real_present(1000);
        assert(present_stats().real_presents == before + 1);
    }


    // ---- bundle builder + dispatch + guest loader ------------------
    {
        // SHA-256("abc") = ba7816bf 8f01cfea ...
        std::vector<uint8_t> abc = {'a', 'b', 'c'};
        assert(sha256_prefix(abc) == 0xeacf018fbf1678baull);

        Bundle bundle = build_bundle(d, img2, dh);
        assert(bundle.header.version == 2);
        assert(bundle_header_valid(bundle.header));
        assert(!bundle.entries.empty() && !bundle.words.empty());
        bool entry_1000 = false, leaf_1200 = false;
        for (const BundleEntry& e : bundle.entries) {
            entry_1000 |= e.guest_rva == 0x1000;
            leaf_1200 |= e.guest_rva == 0x1200;
        }
        assert(entry_1000 && leaf_1200);
        // Direct call 0x1000 -> 0x1200 patched, not unresolved.
        assert(bundle.direct_branches_patched >= 1);
        std::vector<uint8_t> serialized = serialize_bundle(bundle);
        Bundle roundtrip;
        assert(deserialize_bundle(serialized, roundtrip, err));
        assert(roundtrip.entries.size() == bundle.entries.size());
        assert(roundtrip.words == bundle.words);
        assert(!deserialize_bundle(std::vector<uint8_t>(16, 0),
                                   roundtrip, err));

        DispatchTable dispatch(bundle, 0x7000000000ull);
        DispatchResult code =
            dispatch.resolve(0x140000000ull + 0x1000);
        assert(code.kind == DispatchKind::kCode);
        assert(dispatch.host_address(code) ==
               0x7000000000ull + uint64_t(code.word_offset) * 4);
        DispatchResult miss = dispatch.resolve(0x140000000ull + 0x7777);
        assert(miss.kind == DispatchKind::kUnresolved);
        assert(dispatch.unresolved_count() == 1);
        assert(dispatch.resolve(kHleThunkBase + 9999).kind ==
               DispatchKind::kUnresolved);  // no such import binding

        LoadedGuest loaded;
        assert(load_image_buffer(d, img2, bundle, 0x140000000ull,
                                 loaded, err));
        assert(loaded.image_buffer.size() == 0x3000);
        assert(loaded.image_buffer[0x1000] == 0xE8);  // call opcode
        assert(loaded.entry_rva == 0x1000);
        // Hash mismatch is refused, never loaded.
        std::vector<uint8_t> other = d;
        other[0x500] = 'X';
        LoadedGuest refused;
        assert(!load_image_buffer(other, img2, bundle, 0x140000000ull,
                                  refused, err));

        // Stub relocations: unbound -> BRK patch + counted.
        std::vector<uint32_t> words = bundle.words;
        size_t unbound = 0;
        HostStubs stubs;
        size_t bound = patch_stub_relocations(words, bundle,
                                              0x7000000000ull, stubs,
                                              unbound);
        assert(bound == 0 && unbound == bundle.relocations.size());

        uint64_t q = 0, r = 0;
        assert(udiv128(0, 100, 7, q, r) && q == 14 && r == 2);
        assert(!udiv128(5, 0, 5, q, r));  // overflow #DE
        int64_t sq = 0, sr = 0;
        assert(sdiv128(-1, uint64_t(-100), 7, sq, sr) && sq == -14 &&
               sr == -2);
        assert(!sdiv128(0, 1, 0, sq, sr));
    }

    // ---- HLE files / threads / window ------------------------------
    {
        hle_reset_state_for_tests();
        assert(std::system("mkdir -p /tmp/rottr_hle_test/sub") == 0);
        hle_set_game_root("/tmp/rottr_hle_test");
        uint64_t args[12] = {};
        uint64_t rv = 0;
        auto wide = [](const char* text) {
            static thread_local std::vector<uint16_t> buf;
            buf.clear();
            for (const char* p = text; *p; ++p) buf.push_back(*p);
            buf.push_back(0);
            return uint64_t(uintptr_t(buf.data()));
        };
        // Create + write + close, then reopen + read (case-insensitive
        // component fallback: SUB vs sub).
        args[0] = wide("C:\\ROTTR\\SUB\\save.dat");
        args[1] = 0xC0000000ull;  // GENERIC_READ|WRITE
        args[4] = 2;              // CREATE_ALWAYS
        assert(hle_call("KERNEL32.dll", "CreateFileW", args, rv) ==
                   HleCallResult::kOk &&
               rv != ~uint64_t(0));
        uint64_t file = rv;
        const char* payload = "Lara";
        uint32_t done = 0;
        args[0] = file;
        args[1] = uint64_t(uintptr_t(payload));
        args[2] = 4;
        args[3] = uint64_t(uintptr_t(&done));
        args[4] = 0;
        assert(hle_call("KERNEL32.dll", "WriteFile", args, rv) ==
                   HleCallResult::kOk &&
               rv == 1 && done == 4);
        args[0] = file;
        assert(hle_call("KERNEL32.dll", "CloseHandle", args, rv) ==
                   HleCallResult::kOk &&
               rv == 1);
        args[0] = wide("C:\\ROTTR\\sub\\SAVE.DAT");
        args[1] = 0x80000000ull;
        args[4] = 3;  // OPEN_EXISTING
        assert(hle_call("KERNEL32.dll", "CreateFileW", args, rv) ==
                   HleCallResult::kOk &&
               rv != ~uint64_t(0));
        file = rv;
        char readback[8] = {};
        args[0] = file;
        args[1] = uint64_t(uintptr_t(readback));
        args[2] = 4;
        args[3] = uint64_t(uintptr_t(&done));
        args[4] = 0;
        assert(hle_call("KERNEL32.dll", "ReadFile", args, rv) ==
                   HleCallResult::kOk &&
               done == 4 && std::memcmp(readback, "Lara", 4) == 0);
        args[0] = file;
        hle_call("KERNEL32.dll", "CloseHandle", args, rv);
        // FindFirstFile sees it.
        uint8_t find_data[592] = {};
        args[0] = wide("C:\\ROTTR\\sub\\*.dat");
        args[1] = uint64_t(uintptr_t(find_data));
        assert(hle_call("KERNEL32.dll", "FindFirstFileW", args, rv) ==
                   HleCallResult::kOk &&
               rv != ~uint64_t(0));
        args[0] = rv;
        assert(hle_call("KERNEL32.dll", "FindClose", args, rv) ==
                   HleCallResult::kOk &&
               rv == 1);
        // Path escape stays inside the root (no /etc/passwd).
        args[0] = wide("C:\\ROTTR\\..\\..\\etc\\passwd");
        args[1] = 0x80000000ull;
        args[4] = 3;
        assert(hle_call("KERNEL32.dll", "CreateFileW", args, rv) ==
                   HleCallResult::kOk &&
               rv == ~uint64_t(0));

        // Sync primitives.
        args[0] = 0; args[1] = 1; args[2] = 0; args[3] = 0;
        assert(hle_call("KERNEL32.dll", "CreateEventW", args, rv) ==
                   HleCallResult::kOk &&
               rv != 0);
        uint64_t event = rv;
        args[0] = event; args[1] = 0;
        assert(hle_call("KERNEL32.dll", "WaitForSingleObject", args,
                        rv) == HleCallResult::kOk &&
               rv == 0x102);  // WAIT_TIMEOUT
        args[0] = event;
        hle_call("KERNEL32.dll", "SetEvent", args, rv);
        args[0] = event; args[1] = 1000;
        assert(hle_call("KERNEL32.dll", "WaitForSingleObject", args,
                        rv) == HleCallResult::kOk &&
               rv == 0);
        args[0] = 0; args[1] = 0; args[2] = 0;
        hle_call("KERNEL32.dll", "CreateMutexW", args, rv);
        uint64_t mutex = rv;
        args[0] = mutex; args[1] = 0;
        hle_call("KERNEL32.dll", "WaitForSingleObject", args, rv);
        assert(rv == 0);
        args[0] = mutex;
        assert(hle_call("KERNEL32.dll", "ReleaseMutex", args, rv) ==
                   HleCallResult::kOk &&
               rv == 1);
        // Critical section + TLS.
        uint64_t cs_storage[8] = {};
        args[0] = uint64_t(uintptr_t(cs_storage));
        hle_call("KERNEL32.dll", "InitializeCriticalSection", args, rv);
        hle_call("KERNEL32.dll", "EnterCriticalSection", args, rv);
        hle_call("KERNEL32.dll", "LeaveCriticalSection", args, rv);
        hle_call("KERNEL32.dll", "TlsAlloc", args, rv);
        uint64_t slot = rv;
        args[0] = slot; args[1] = 4242;
        hle_call("KERNEL32.dll", "TlsSetValue", args, rv);
        args[0] = slot;
        assert(hle_call("KERNEL32.dll", "TlsGetValue", args, rv) ==
                   HleCallResult::kOk &&
               rv == 4242);
        // CreateThread: honest failure without a runner, real with one.
        args[2] = 0x140001000ull; args[3] = 7; args[4] = 0;
        uint32_t thread_id = 0;
        args[5] = uint64_t(uintptr_t(&thread_id));
        assert(hle_call("KERNEL32.dll", "CreateThread", args, rv) ==
                   HleCallResult::kOk &&
               rv == 0);
        hle_set_thread_runner(
            [](uint64_t start, uint64_t param) -> uint32_t {
                return start == 0x140001000ull
                           ? uint32_t(param + 1)
                           : 99;
            });
        assert(hle_call("KERNEL32.dll", "CreateThread", args, rv) ==
                   HleCallResult::kOk &&
               rv != 0);
        uint64_t thread = rv;
        args[0] = thread; args[1] = 5000;
        assert(hle_call("KERNEL32.dll", "WaitForSingleObject", args,
                        rv) == HleCallResult::kOk &&
               rv == 0);
        uint32_t exit_code = 0;
        args[0] = thread;
        args[1] = uint64_t(uintptr_t(&exit_code));
        hle_call("KERNEL32.dll", "GetExitCodeThread", args, rv);
        assert(exit_code == 8);
        hle_set_thread_runner(nullptr);

        // Window + message queue + input state.
        uint8_t wndclass[80] = {};
        uint64_t wndproc = 0x140002000ull;
        std::memcpy(wndclass + 8, &wndproc, 8);
        uint16_t class_name[] = {'R', 'O', 'T', 'T', 'R', 0};
        uint64_t name_ptr = uint64_t(uintptr_t(class_name));
        std::memcpy(wndclass + 64, &name_ptr, 8);
        args[0] = uint64_t(uintptr_t(wndclass));
        assert(hle_call("USER32.dll", "RegisterClassW", args, rv) ==
                   HleCallResult::kOk &&
               rv != 0);
        uint64_t create_args[12] = {};
        create_args[1] = name_ptr;
        create_args[2] = wide("Rise of the Tomb Raider");
        create_args[4] = 0; create_args[5] = 0;
        create_args[6] = 1920; create_args[7] = 1080;
        assert(hle_call("USER32.dll", "CreateWindowExW", create_args,
                        rv) == HleCallResult::kOk &&
               rv != 0);
        uint64_t hwnd = rv;
        assert(hle_window_count() == 1);
        args[0] = hwnd;
        assert(hle_call("USER32.dll", "IsWindow", args, rv) ==
                   HleCallResult::kOk &&
               rv == 1);
        uint32_t rect[4] = {};
        args[0] = hwnd;
        args[1] = uint64_t(uintptr_t(rect));
        hle_call("USER32.dll", "GetClientRect", args, rv);
        assert(rect[2] == 1920 && rect[3] == 1080);
        args[0] = hwnd; args[1] = 0x0100; args[2] = 0x41; args[3] = 0;
        hle_call("USER32.dll", "PostMessageW", args, rv);
        uint8_t msg[48] = {};
        args[0] = uint64_t(uintptr_t(msg));
        args[1] = 0; args[2] = 0; args[3] = 0; args[4] = 1;
        assert(hle_call("USER32.dll", "PeekMessageW", args, rv) ==
                   HleCallResult::kOk &&
               rv == 1);
        uint32_t msg_id = 0;
        std::memcpy(&msg_id, msg + 8, 4);
        assert(msg_id == 0x0100);
        hle_set_key_state(0x41, true);
        args[0] = 0x41;
        assert(hle_call("USER32.dll", "GetAsyncKeyState", args, rv) ==
                   HleCallResult::kOk &&
               (rv & 0x8000));
        args[0] = hwnd;
        hle_call("USER32.dll", "DestroyWindow", args, rv);
        assert(hle_window_count() == 0);

        // LoadLibrary / GetProcAddress binding (DX12 never bound).
        args[0] = uint64_t(uintptr_t("d3d11.dll"));
        assert(hle_call("KERNEL32.dll", "LoadLibraryA", args, rv) ==
                   HleCallResult::kOk &&
               rv == 0xD3110000ull);
        uint64_t module = rv;
        args[0] = module;
        args[1] = uint64_t(uintptr_t("D3D11CreateDevice"));
        assert(hle_call("KERNEL32.dll", "GetProcAddress", args, rv) ==
                   HleCallResult::kOk &&
               (rv & ~kThunkIndexMask) == kDxvkThunkBase);
        args[1] = uint64_t(uintptr_t("D3D12CreateDevice"));
        assert(hle_call("KERNEL32.dll", "GetProcAddress", args, rv) ==
                   HleCallResult::kOk &&
               rv == 0);
        args[0] = uint64_t(uintptr_t("kernel32.dll"));
        hle_call("KERNEL32.dll", "LoadLibraryA", args, rv);
        args[0] = rv;
        args[1] = uint64_t(uintptr_t("CreateFileW"));
        assert(hle_call("KERNEL32.dll", "GetProcAddress", args, rv) ==
                   HleCallResult::kOk &&
               (rv & ~kThunkIndexMask) == kProcThunkBase);
        std::string proc_dll, proc_symbol;
        assert(hle_proc_binding(rv, proc_dll, proc_symbol) &&
               proc_symbol == "CreateFileW");
        hle_set_game_root("");
    }

    // ---- DXVK thunks ------------------------------------------------
    {
        const ComMethod* present = nullptr;
        for (const ComMethod& m : dxvk_com_methods())
            if (std::string(m.method_name) == "Present") present = &m;
        assert(present);
        std::vector<uint32_t> thunk = generate_com_thunk(*present);
        assert(thunk.front() == 0xA9BF37ECu);  // stp x12,x13,[sp,#-16]!
        assert(thunk.back() == arm64_ret());
        bool saw_blr = false, saw_vtable_load = false;
        for (uint32_t w : thunk) {
            saw_blr |= w == 0xD63F0200u;        // blr x16
            saw_vtable_load |= w == 0xF9402210u;  // ldr x16,[x16,#64]
        }
        assert(saw_blr && saw_vtable_load);
        std::string error;
        assert(!dxvk_load_library("/nonexistent/libdxvk_d3d11.so",
                                  error));
        assert(!dxvk_available());  // still honest
    }


    // ---- trampoline + stub binding --------------------------------
    {
        // Import stub: preserve first, literal host fn last, ret
        // before literal, blr present, index encoded.
        std::vector<uint32_t> stub =
            generate_import_stub(0x1234, 0x1122334455667788ull);
        assert(stub.front() == 0xA9BF37ECu);
        assert(stub[stub.size() - 2] == 0x55667788u);
        assert(stub.back() == 0x11223344u);
        bool saw_blr = false, saw_ret = false, saw_index = false;
        for (uint32_t w : stub) {
            saw_blr |= w == 0xD63F0200u;
            saw_ret |= w == arm64_ret();
            saw_index |= w == arm64_movz(0, 0x1234, 0);
        }
        assert(saw_blr && saw_ret && saw_index);
        // Dispatch + div stubs.
        std::vector<uint32_t> disp = generate_dispatch_stub(0x1000);
        assert(disp.front() == 0xA9BF37ECu);
        std::vector<uint32_t> div = generate_div128_stub(false, 0x2000);
        bool saw_brk = false;
        for (uint32_t w : div) saw_brk |= w == arm64_brk();
        assert(saw_brk);
        // Guest thread preparation: TEB/PEB non-null fields.
        GuestContext ctx;
        GuestThreadBlock block;
        static uint8_t stack_mem[1 << 20];
        prepare_guest_thread(ctx, block, 0x140000000ull, stack_mem,
                             sizeof(stack_mem), 0x5000);
        assert(ctx.entry_host == 0x5000);
        assert(ctx.regs[1] == 0x140000000ull);
        assert(ctx.regs[4] % 16 == 8);
        uint64_t peb_ptr, loader_lock;
        std::memcpy(&peb_ptr, block.bytes + 0x60, 8);
        assert(peb_ptr == block.teb_address() +
                              GuestThreadBlock::kPebOffset);
        std::memcpy(&loader_lock,
                    block.bytes + GuestThreadBlock::kPebOffset + 0x118,
                    8);
        assert(loader_lock != 0);
#if !defined(__aarch64__)
        assert(!enter_guest(ctx));  // host: never execute guest code
#endif
        // Stub area binding + dispatch resolution (synthetic bundle
        // from earlier sections is out of scope; build a minimal one).
        Bundle mini;
        mini.image_base = 0x140000000ull;
        mini.size_of_image = 0x3000;
        mini.entries.push_back({0x1000, 0x100, 0, 4, 0});
        mini.words = {arm64_ret(), arm64_nop(), arm64_nop(),
                      arm64_brk()};
        mini.brk_stub_word = 3;
        mini.imports.push_back({"KERNEL32.dll", "Sleep", 0, 0x2000});
        StubArea area;
        std::string stub_err;
        bool hle_called = false;
        assert(bind_stub_area(
            area, mini, 1,
            [&](uint32_t index, uint64_t* args, uint64_t*,
                uint64_t*) -> uint64_t {
                hle_called = index == 0 && args[0] == 42;
                return 7;
            },
            nullptr, stub_err));
        assert(area.host_stubs.dispatch_call != 0);
        assert(area.import_stubs.size() == 1 + 256 + 64);
        area.code_base = 0x700000000ull;
        assert(resolve_dispatch_target(area, 0x140001000ull) ==
               0x700000000ull);
        assert(resolve_dispatch_target(area, kHleThunkBase + 0) ==
               area.import_stubs[0]);
        assert(resolve_dispatch_target(area, kProcThunkBase + 3) ==
               area.import_stubs[1 + 3]);
        assert(resolve_dispatch_target(area, kDxvkThunkBase + 2) ==
               area.import_stubs[1 + 256 + 2]);
        assert(resolve_dispatch_target(area, 0x140002000ull) == 0);
        assert(area.dispatch_misses == 1);
        (void)hle_called;
    }

    // ---- HLE audio / sockets / MSVCP -------------------------------
    {
        uint64_t args[12] = {};
        uint64_t ret = 0;
        // waveOut silent sink: open, write, position, close.
        uint8_t format[18] = {};
        uint16_t channels = 2, bits = 16;
        uint32_t rate = 48000, avg = 48000 * 4;
        std::memcpy(format + 2, &channels, 2);
        std::memcpy(format + 4, &rate, 4);
        std::memcpy(format + 8, &avg, 4);
        std::memcpy(format + 14, &bits, 2);
        uint64_t handle = 0;
        args[0] = uint64_t(uintptr_t(&handle));
        args[1] = 0xFFFFFFFFull;
        args[2] = uint64_t(uintptr_t(format));
        args[3] = args[4] = args[5] = 0;
        assert(hle_call("WINMM.dll", "waveOutOpen", args, ret) ==
               HleCallResult::kOk);
        assert(ret == 0 && handle != 0);
        uint8_t header[64] = {};
        uint32_t length = 192000;
        std::memcpy(header + 8, &length, 4);
        args[0] = handle;
        args[1] = uint64_t(uintptr_t(header));
        args[2] = sizeof(header);
        assert(hle_call("WINMM.dll", "waveOutWrite", args, ret) ==
               HleCallResult::kOk);
        uint32_t flags;
        std::memcpy(&flags, header + 32, 4);
        assert(flags & 1);  // WHDR_DONE
        assert(hle_audio_frames_written() >= 48000);
        uint8_t mmtime[16] = {};
        uint32_t type = 4;
        std::memcpy(mmtime, &type, 4);
        args[1] = uint64_t(uintptr_t(mmtime));
        args[2] = sizeof(mmtime);
        assert(hle_call("WINMM.dll", "waveOutGetPosition", args,
                        ret) == HleCallResult::kOk);
        args[0] = handle;
        assert(hle_call("WINMM.dll", "waveOutClose", args, ret) ==
               HleCallResult::kOk);
        // Sockets: ordinal names + loopback UDP round trip.
        assert(std::string(ws2_ordinal_name(115)) == "WSAStartup");
        assert(std::string(ws2_ordinal_name(23)) == "socket");
        uint8_t wsadata[400] = {};
        args[0] = 0x0202;
        args[1] = uint64_t(uintptr_t(wsadata));
        assert(hle_call("WS2_32.dll", "WSAStartup", args, ret) ==
               HleCallResult::kOk);
        args[0] = 2;   // AF_INET
        args[1] = 2;   // SOCK_DGRAM
        args[2] = 17;  // IPPROTO_UDP
        assert(hle_call("WS2_32.dll", "socket", args, ret) ==
               HleCallResult::kOk);
        uint64_t sock = ret;
        assert(sock != ~uint64_t(0));
        uint8_t sockaddr_in[16] = {};
        uint16_t family = 2, port = 0;  // ephemeral
        uint32_t addr = 0x0100007F;     // 127.0.0.1 network order
        std::memcpy(sockaddr_in, &family, 2);
        std::memcpy(sockaddr_in + 2, &port, 2);
        std::memcpy(sockaddr_in + 4, &addr, 4);
        args[0] = sock;
        args[1] = uint64_t(uintptr_t(sockaddr_in));
        args[2] = 16;
        assert(hle_call("WS2_32.dll", "bind", args, ret) ==
               HleCallResult::kOk);
        assert(ret == 0);
        uint8_t bound[16] = {};
        uint32_t bound_len = 16;
        args[1] = uint64_t(uintptr_t(bound));
        args[2] = uint64_t(uintptr_t(&bound_len));
        assert(hle_call("WS2_32.dll", "getsockname", args, ret) ==
               HleCallResult::kOk);
        const char* msg = "rottr";
        args[0] = sock;
        args[1] = uint64_t(uintptr_t(msg));
        args[2] = 5;
        args[3] = 0;
        args[4] = uint64_t(uintptr_t(bound));
        args[5] = 16;
        assert(hle_call("WS2_32.dll", "sendto", args, ret) ==
               HleCallResult::kOk);
        if (ret == 5) {
            // Loopback may be blocked in sandboxed CI (EPERM);
            // socket/bind/getsockname above already proved the
            // mapping, so only round-trip when send succeeded.
            char buf[16] = {};
            args[1] = uint64_t(uintptr_t(buf));
            args[2] = sizeof(buf);
            args[4] = 0;
            args[5] = 0;
            assert(hle_call("WS2_32.dll", "recvfrom", args, ret) ==
                   HleCallResult::kOk);
            assert(ret == 5 && std::memcmp(buf, "rottr", 5) == 0);
        } else {
            assert(ret == ~uint64_t(0) && hle_wsa_last_error() != 0);
        }
        args[0] = sock;
        assert(hle_call("WS2_32.dll", "closesocket", args, ret) ==
               HleCallResult::kOk);
        // MSVCP: mutex, lockit, ctype, data imports.
        uint8_t mtx[64] = {};
        args[0] = uint64_t(uintptr_t(mtx));
        args[1] = 0;
        assert(hle_call("MSVCP140.dll", "_Mtx_init", args, ret) ==
               HleCallResult::kOk);
        assert(hle_call("MSVCP140.dll", "_Mtx_lock", args, ret) ==
               HleCallResult::kOk);
        assert(hle_call("MSVCP140.dll", "_Mtx_unlock", args, ret) ==
               HleCallResult::kOk);
        assert(hle_is_data_import("?id@?$ctype@D@std@@2V0locale@2@A"));
        assert(hle_data_object_address(
                   "MSVCP140.dll",
                   "?id@?$ctype@D@std@@2V0locale@2@A") != 0);
        assert(hle_data_object_address("MSVCP140.dll", "_Mtx_lock") ==
               0);
    }



    // DXVK dlopen candidates: soname first, arm64 <-> arm64-v8a.
    {
        auto cands = dxvk_library_candidates(
            "/data/app/x/com.rottr.android-y/lib/arm64/"
            "libdxvk_d3d11.so");
        assert(!cands.empty() && cands[0] == "libdxvk_d3d11.so");
        bool saw_v8a = false, saw_given = false;
        for (auto& c : cands) {
            saw_v8a |= c.find("/lib/arm64-v8a/libdxvk_d3d11.so") !=
                       std::string::npos;
            saw_given |= c.find("/lib/arm64/libdxvk_d3d11.so") !=
                         std::string::npos;
        }
        assert(saw_v8a && saw_given);
        std::string error;
        assert(!dxvk_load_library(
            "/data/app/x/lib/arm64/libdxvk_d3d11.so", error));
        assert(error.find("libdxvk_d3d11.so") != std::string::npos);
    }

    // Remaining HLE batch.
    {
        uint64_t args[12] = {};
        uint64_t ret = 0;
        // SRW lock round-trip + try.
        uint64_t srw = 0;
        args[0] = uint64_t(uintptr_t(&srw));
        assert(hle_call("KERNEL32.dll", "InitializeSRWLock", args,
                        ret) == HleCallResult::kOk);
        assert(hle_call("KERNEL32.dll", "AcquireSRWLockExclusive",
                        args, ret) == HleCallResult::kOk);
        assert(hle_call("KERNEL32.dll", "ReleaseSRWLockExclusive",
                        args, ret) == HleCallResult::kOk);
        assert(hle_call("KERNEL32.dll", "TryAcquireSRWLockShared",
                        args, ret) == HleCallResult::kOk && ret == 1);
        assert(hle_call("KERNEL32.dll", "ReleaseSRWLockShared", args,
                        ret) == HleCallResult::kOk);
        // UTF-8 <-> UTF-16 conversion.
        uint16_t wide_buf[32] = {};
        args[0] = 65001; args[1] = 0;
        args[2] = uint64_t(uintptr_t("Lara"));
        args[3] = -1;
        args[4] = uint64_t(uintptr_t(wide_buf));
        args[5] = 32;
        assert(hle_call("KERNEL32.dll", "MultiByteToWideChar", args,
                        ret) == HleCallResult::kOk && ret == 5);
        assert(wide_buf[0] == 'L' && wide_buf[4] == 0);
        char narrow_buf[32] = {};
        args[2] = uint64_t(uintptr_t(wide_buf));
        args[4] = uint64_t(uintptr_t(narrow_buf));
        assert(hle_call("KERNEL32.dll", "WideCharToMultiByte", args,
                        ret) == HleCallResult::kOk && ret == 5);
        assert(std::string(narrow_buf) == "Lara");
        // Time: FILETIME now is after 2020, SYSTEMTIME round-trip.
        uint64_t ft = 0;
        args[0] = uint64_t(uintptr_t(&ft));
        assert(hle_call("KERNEL32.dll", "GetSystemTimeAsFileTime",
                        args, ret) == HleCallResult::kOk);
        assert(ft > 132223104000000000ull);
        uint16_t st[8] = {2026, 12, 0, 13, 12, 0, 0, 0};
        uint64_t ft2 = 0;
        args[0] = uint64_t(uintptr_t(st));
        args[1] = uint64_t(uintptr_t(&ft2));
        assert(hle_call("KERNEL32.dll", "SystemTimeToFileTime", args,
                        ret) == HleCallResult::kOk && ret == 1);
        uint16_t st2[8] = {};
        args[0] = uint64_t(uintptr_t(&ft2));
        args[1] = uint64_t(uintptr_t(st2));
        assert(hle_call("KERNEL32.dll", "FileTimeToSystemTime", args,
                        ret) == HleCallResult::kOk && ret == 1);
        assert(st2[0] == 2026 && st2[1] == 12 && st2[3] == 13);
        // Display settings: 120 Hz model, invalid mode fails.
        hle_set_screen_size(2772, 1280);
        uint8_t devmode[220] = {};
        args[0] = 0; args[1] = uint64_t(-1);
        args[2] = uint64_t(uintptr_t(devmode));
        assert(hle_call("USER32.dll", "EnumDisplaySettingsW", args,
                        ret) == HleCallResult::kOk && ret == 1);
        uint32_t width = 0, freq = 0;
        std::memcpy(&width, devmode + 172, 4);
        std::memcpy(&freq, devmode + 184, 4);
        assert(width == 2772 && freq == 120);
        args[1] = 7;
        assert(hle_call("USER32.dll", "EnumDisplaySettingsW", args,
                        ret) == HleCallResult::kOk && ret == 0);
        // Clipboard round-trip.
        args[0] = 1;
        args[1] = uint64_t(uintptr_t("ROTTR"));
        assert(hle_call("USER32.dll", "SetClipboardData", args, ret) ==
                   HleCallResult::kOk && ret != 0);
        args[0] = 1;
        assert(hle_call("USER32.dll", "GetClipboardData", args, ret) ==
                   HleCallResult::kOk && ret != 0);
        assert(std::string(reinterpret_cast<const char*>(
                   uintptr_t(ret))) == "ROTTR");
        // Honest failures: Bink, COM, internet, cert, SetupDi empty.
        args[0] = uint64_t(uintptr_t("movie.bik"));
        assert(hle_call("bink2w64.dll", "BinkOpen", args, ret) ==
                   HleCallResult::kOk && ret == 0);
        assert(hle_call("ole32.dll", "CoCreateInstance", args, ret) ==
               HleCallResult::kHonestFailure);
        assert(ret == 0x80040154ull);
        assert(hle_call("WININET.dll", "InternetOpenA", args, ret) ==
                   HleCallResult::kOk && ret == 0);
        args[0] = 0; args[1] = 0; args[2] = 0; args[3] = 0;
        assert(hle_call("SETUPAPI.dll", "SetupDiGetClassDevsW", args,
                        ret) == HleCallResult::kOk && ret != 0);
        uint64_t devs = ret;
        args[0] = devs; args[1] = 0; args[2] = 0;
        assert(hle_call("SETUPAPI.dll", "SetupDiEnumDeviceInfo", args,
                        ret) == HleCallResult::kOk && ret == 0);
        args[0] = devs;
        assert(hle_call("SETUPAPI.dll",
                        "SetupDiDestroyDeviceInfoList", args, ret) ==
                   HleCallResult::kOk && ret == 1);
        // Named event: create + open same name, waitable timer fires.
        uint16_t event_name[] = {'R', 'O', 'T', 'T', 'R', 0};
        args[0] = 0; args[1] = uint64_t(uintptr_t(event_name));
        args[2] = 1; args[3] = 0;  // manual-reset
        assert(hle_call("KERNEL32.dll", "CreateEventExW", args, ret) ==
                   HleCallResult::kOk && ret != 0);
        uint64_t event_handle = ret;
        args[0] = 0; args[1] = 0;
        args[2] = uint64_t(uintptr_t(event_name));
        assert(hle_call("KERNEL32.dll", "OpenEventW", args, ret) ==
                   HleCallResult::kOk && ret == event_handle);
        args[0] = 0; args[1] = 0; args[2] = 0;
        assert(hle_call("KERNEL32.dll", "CreateWaitableTimerA", args,
                        ret) == HleCallResult::kOk && ret != 0);
        uint64_t timer = ret;
        int64_t due = -10000;  // 1 ms relative
        args[0] = timer; args[1] = uint64_t(uintptr_t(&due));
        args[2] = 0; args[3] = 0; args[4] = 0; args[5] = 0;
        assert(hle_call("KERNEL32.dll", "SetWaitableTimer", args,
                        ret) == HleCallResult::kOk && ret == 1);
        args[0] = timer; args[1] = 5000;
        assert(hle_call("KERNEL32.dll", "WaitForSingleObject", args,
                        ret) == HleCallResult::kOk && ret == 0);
        // Exception unwinding stays an honest miss.
        assert(!hle_implemented("VCRUNTIME140.dll",
                                "__CxxFrameHandler3"));
        assert(!hle_implemented("KERNEL32.dll", "RaiseException"));
        assert(!hle_implemented("USER32.dll", "DialogBoxParamW"));
    }

    // DXVK probe: honest failure stages, never a fake device.
    {
        auto probe = dxvk_probe_device_swapchain(
            nullptr, 1280, 720, 30, "/nonexistent/libdxvk_d3d11.so",
            "/tmp");
        assert(!probe.library_loaded && probe.presents == 0);
        int fake_window = 0;
        probe = dxvk_probe_device_swapchain(
            &fake_window, 1280, 720, 30,
            "/nonexistent/libdxvk_d3d11.so", "/tmp");
        assert(!probe.library_loaded && probe.stage == "dlopen DXVK");
        assert(!probe.error.empty());
    }

    // CRT / MSVCP HLE: FP math, printf/scanf va_list, streams.
    {
        uint64_t args[12] = {};
        uint64_t xmm[4] = {};
        uint64_t ret = 0, xmm_ret = 0;
        auto d2b = [](double d) {
            uint64_t u; std::memcpy(&u, &d, 8); return u;
        };
        auto b2d = [](uint64_t u) {
            double d; std::memcpy(&d, &u, 8); return d;
        };
        // sqrt(144) = 12 via xmm0, not rax.
        xmm[0] = d2b(144.0);
        assert(hle_call_fp("api-ms-win-crt-math-l1-1-0.dll", "sqrt",
                           args, xmm, ret, xmm_ret) ==
               HleCallResult::kOk);
        assert(b2d(xmm_ret) == 12.0);
        // atan2(1,1) = pi/4; powf(2,10) = 1024.
        xmm[0] = d2b(1.0); xmm[1] = d2b(1.0);
        assert(hle_call_fp("api-ms-win-crt-math-l1-1-0.dll", "atan2",
                           args, xmm, ret, xmm_ret) ==
               HleCallResult::kOk);
        assert(b2d(xmm_ret) > 0.7853 && b2d(xmm_ret) < 0.7855);
        float two = 2.0f, ten = 10.0f;
        std::memcpy(&xmm[0], &two, 4);
        std::memcpy(&xmm[1], &ten, 4);
        assert(hle_call_fp("api-ms-win-crt-math-l1-1-0.dll", "powf",
                           args, xmm, ret, xmm_ret) ==
               HleCallResult::kOk);
        float pf; uint32_t pu = uint32_t(xmm_ret);
        std::memcpy(&pf, &pu, 4);
        assert(pf == 1024.0f);
        // Exception family stays an honest miss.
        assert(!hle_implemented("VCRUNTIME140.dll",
                                "__CxxFrameHandler3"));
        assert(hle_implemented("MSVCP140.dll",
            "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z"));
        // __stdio_common_vsprintf_s with guest va_list slots.
        char out[128] = {};
        const char* fmt = "hp=%d name=%s f=%.1f hex=%x";
        uint64_t slots[4];
        slots[0] = 42;
        slots[1] = uint64_t(uintptr_t("Lara"));
        slots[2] = d2b(2.5);
        slots[3] = 0xAB;
        args[0] = 0;
        args[1] = uint64_t(uintptr_t(out));
        args[2] = sizeof out;
        args[3] = uint64_t(uintptr_t(fmt));
        args[4] = 0;
        args[5] = uint64_t(uintptr_t(slots));
        assert(hle_call("api-ms-win-crt-stdio-l1-1-0.dll",
                        "__stdio_common_vsprintf_s", args, ret) ==
               HleCallResult::kOk);
        assert(std::strcmp(out, "hp=42 name=Lara f=2.5 hex=ab") == 0);
        // __stdio_common_vsscanf.
        int hp = 0; char name[32] = {}; double fv = 0;
        uint64_t scan_slots[3] = {uint64_t(uintptr_t(&hp)),
                                  uint64_t(uintptr_t(name)),
                                  uint64_t(uintptr_t(&fv))};
        args[0] = 0;
        args[1] = uint64_t(uintptr_t("7 Croft 1.5"));
        args[2] = 11;
        args[3] = uint64_t(uintptr_t("%d %s %lf"));
        args[4] = 0;
        args[5] = uint64_t(uintptr_t(scan_slots));
        assert(hle_call("api-ms-win-crt-stdio-l1-1-0.dll",
                        "__stdio_common_vsscanf", args, ret) ==
               HleCallResult::kOk);
        assert(ret == 3 && hp == 7 &&
               std::strcmp(name, "Croft") == 0 && fv == 1.5);
        // MSVCP streambuf: ctor zeroes fields, xsgetn pulls from
        // the get area, empty area is EOF only after uflow.
        alignas(16) uint8_t sb[128] = {};
        args[0] = uint64_t(uintptr_t(sb));
        assert(hle_call("MSVCP140.dll",
            "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ",
            args, ret) == HleCallResult::kOk);
        char getbuf[] = "hello";
        // setg inline equivalent: _Gfirst/_Gnext/_Gcount fields.
        uint64_t gptr_addr = uint64_t(uintptr_t(getbuf));
        std::memcpy(sb + 8, &gptr_addr, 8);
        std::memcpy(sb + 16, &gptr_addr, 8);
        int32_t gcount = 5;
        std::memcpy(sb + 24, &gcount, 4);
        char readback[8] = {};
        args[0] = uint64_t(uintptr_t(sb));
        args[1] = uint64_t(uintptr_t(readback));
        args[2] = 5;
        assert(hle_call("MSVCP140.dll",
            "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z",
            args, ret) == HleCallResult::kOk);
        assert(ret == 5 && std::memcmp(readback, "hello", 5) == 0);
        // ostream << int writes through the put area.
        alignas(16) uint8_t os[128] = {};
        char putbuf[64] = {};
        uint64_t pptr_addr = uint64_t(uintptr_t(putbuf));
        std::memcpy(sb + 32, &pptr_addr, 8);
        std::memcpy(sb + 40, &pptr_addr, 8);
        int32_t pcount = 64;
        std::memcpy(sb + 48, &pcount, 4);
        args[0] = uint64_t(uintptr_t(os));
        args[1] = uint64_t(uintptr_t(sb));
        args[2] = 0;
        assert(hle_call("MSVCP140.dll",
            "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",
            args, ret) == HleCallResult::kOk);
        args[0] = uint64_t(uintptr_t(os));
        args[1] = uint64_t(int64_t(-123));
        assert(hle_call("MSVCP140.dll",
            "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@H@Z",
            args, ret) == HleCallResult::kOk);
        assert(std::memcmp(putbuf, "-123", 4) == 0);
        // _Fiopen + fread round-trip under the game root.
        hle_set_game_root("/tmp");
        uint16_t wname[] = {'r','o','t','t','r','_','c','r','t',
                            '_','t','e','s','t','.','t','x','t',0};
        args[0] = uint64_t(uintptr_t(wname));
        args[1] = 2 | 16 | 32;  // out|trunc|binary
        args[2] = 0;
        assert(hle_call("MSVCP140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z",
                        args, ret) == HleCallResult::kOk);
        assert(ret != 0);
        uint64_t file_handle = ret;
        args[0] = uint64_t(uintptr_t("tiger"));
        args[1] = 1; args[2] = 5; args[3] = file_handle;
        assert(hle_call("api-ms-win-crt-stdio-l1-1-0.dll", "fwrite",
                        args, ret) == HleCallResult::kOk && ret == 5);
        args[0] = file_handle;
        assert(hle_call("api-ms-win-crt-stdio-l1-1-0.dll", "fclose",
                        args, ret) == HleCallResult::kOk);
        args[0] = uint64_t(uintptr_t(wname));
        args[1] = 1 | 32;  // in|binary
        args[2] = 0;
        assert(hle_call("MSVCP140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z",
                        args, ret) == HleCallResult::kOk && ret != 0);
        file_handle = ret;
        char file_read[8] = {};
        args[0] = uint64_t(uintptr_t(file_read));
        args[1] = 1; args[2] = 5; args[3] = file_handle;
        assert(hle_call("api-ms-win-crt-stdio-l1-1-0.dll", "fread",
                        args, ret) == HleCallResult::kOk && ret == 5);
        assert(std::memcmp(file_read, "tiger", 5) == 0);
        args[0] = file_handle;
        hle_call("api-ms-win-crt-stdio-l1-1-0.dll", "fclose", args,
                 ret);
    }

    // Optional: verify against the owner's real exe (parse-only).
    if (argc > 1) {
        FILE* f = std::fopen(argv[1], "rb");
        assert(f);
        std::fseek(f, 0, SEEK_END);
        long sz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        std::vector<uint8_t> exe{std::vector<uint8_t>(size_t(sz))};
        assert(std::fread(exe.data(), 1, exe.size(), f) == exe.size());
        std::fclose(f);
        PeImage real;
        assert(parse_pe(exe, real, err));
        DecoderHarvest rh = decoder_harvest(exe, real);
        HleCoverage cov = hle_coverage(real);
        std::printf(
            "real exe: pdata=%zu swept=%zu insns=%zu bytes=%zu "
            "failures=%zu vex=%zu call_sites=%zu jmp_sites=%zu "
            "indirect_call=%zu indirect_jmp=%zu ret=%zu "
            "call_outside=%zu jmp_outside=%zu ptr_candidates=%zu "
            "ptr_added=%zu rip_candidates=%zu imm_candidates=%zu "
            "entries=%zu\n",
            real.pdata_functions.size(), rh.functions_swept,
            rh.instructions, rh.bytes_covered, rh.decode_failures,
            rh.vex_seen, rh.direct_call_sites, rh.direct_jmp_sites,
            rh.indirect_call_sites, rh.indirect_jmp_sites, rh.ret_sites,
            rh.call_targets_outside_pdata, rh.jmp_targets_outside_pdata,
            rh.pointer_candidates, rh.pointer_entries_added,
            rh.rip_code_candidates, rh.imm_code_candidates,
            rh.entries.size());
        std::printf(
            "real exe HLE: total=%zu implemented=%zu skeleton=%zu "
            "honest_failure=%zu unimplemented=%zu ordinal=%zu\n",
            cov.total, cov.implemented, cov.skeleton,
            cov.honest_failure, cov.unimplemented, cov.ordinal_imports);
        // Translator coverage sample over every harvested function.
        size_t t_insns = 0, t_misses = 0, t_words = 0;
        for (const FunctionRange& fr : real.pdata_functions) {
            int64_t o = real.rva_to_offset(fr.begin);
            if (o < 0) continue;
            TranslatedFunction t = translate_function(
                exe.data() + o, fr.end - fr.begin, fr.begin,
                real.image_base);
            t_insns += t.guest_instructions;
            t_misses += t.misses.size();
            t_words += t.words.size();
        }
        std::printf("translator skeleton: insns=%zu misses=%zu words=%zu\n",
                    t_insns, t_misses, t_words);
        Bundle real_bundle = build_bundle(exe, real, rh);
        std::vector<uint8_t> serialized = serialize_bundle(real_bundle);
        Bundle check;
        assert(deserialize_bundle(serialized, check, err));
        LoadedGuest loaded;
        assert(load_image_buffer(exe, real, real_bundle,
                                 real.image_base, loaded, err));
        std::printf(
            "bundle: entries=%zu words=%zu bytes=%zu insns=%zu "
            "misses=%zu direct_patched=%zu veneers=%zu unresolved=%zu "
            "target_entries=%zu dispatch_relocs=%zu bindings=%zu\n",
            real_bundle.entries.size(), real_bundle.words.size(),
            serialized.size(), real_bundle.guest_instructions,
            real_bundle.coverage_misses,
            real_bundle.direct_branches_patched, real_bundle.veneers,
            real_bundle.unresolved_targets,
            real_bundle.entries_added_for_targets,
            real_bundle.relocations.size(), loaded.bindings.size());
    }

    std::cout << "aot_core_test PASS\n";
    return 0;
}
