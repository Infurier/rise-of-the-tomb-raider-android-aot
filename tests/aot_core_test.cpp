// Host test for the AOT core: synthetic PE only, no game files.
#include "../app/src/main/cpp/aot/aot_core.h"
#include "../app/src/main/cpp/aot/decoder_harvest.h"
#include "../app/src/main/cpp/aot/dxvk_bridge.h"
#include "../app/src/main/cpp/aot/hle_runtime.h"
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
           HleDisposition::kUnimplemented);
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
        assert(t.relocations.size() == 1 && t.relocations[0].cond == 1);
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
        uint64_t args[8] = {};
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
        assert(hle_call("KERNEL32.dll", "CreateFileW", args, rv) ==
               HleCallResult::kUnimplemented);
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
    }

    std::cout << "aot_core_test PASS\n";
    return 0;
}
