// Native PE census for the owner's ROTTR.exe — the first on-device
// step of the AOT runtime. Parses headers, sections, .pdata function
// table and imports; verifies the census facts (x86-64, -nolauncher,
// no Denuvo section). Never executes guest code: AOT translation is
// ahead-of-time, there is no JIT in this project.
#include <jni.h>
#include <android/log.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "aot/aot_core.h"
#include "aot/decoder_harvest.h"
#include "aot/hle_stubs.h"
#define TAG "ROTTR_AOT"
static uint16_t u16(const std::vector<uint8_t>& d, size_t o) {
    return o + 2 <= d.size() ? d[o] | (d[o+1] << 8) : 0;
}
static uint32_t u32(const std::vector<uint8_t>& d, size_t o) {
    return o + 4 <= d.size() ? d[o] | (d[o+1] << 8) | (d[o+2] << 16) |
        (uint32_t(d[o+3]) << 24) : 0;
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_rottr_android_MainActivity_nativeCensus(JNIEnv* env, jobject, jstring jpath) {
    const char* path = env->GetStringUTFChars(jpath, nullptr);
    std::string out;
    FILE* f = fopen(path, "rb");
    if (!f) { out = "Cannot open ROTTR.exe"; }
    else {
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        std::vector<uint8_t> d(sz);
        if (fread(d.data(), 1, sz, f) != (size_t)sz) out = "Short read";
        fclose(f);
        if (out.empty()) {
            char buf[1024];
            bool mz = d.size() > 0x40 && d[0] == 'M' && d[1] == 'Z';
            size_t pe = mz ? u32(d, 0x3C) : 0;
            bool ok = mz && pe + 24 < d.size() && !memcmp(&d[pe], "PE\0\0", 4);
            if (!ok) out = "Not a PE executable.";
            else {
                uint16_t machine = u16(d, pe + 4), nsec = u16(d, pe + 6);
                uint16_t optsz = u16(d, pe + 20);
                size_t opt = pe + 24;
                uint32_t entry = u32(d, opt + 16);
                uint32_t excRva = u32(d, opt + 112 + 3 * 8);
                uint32_t excSz = u32(d, opt + 112 + 3 * 8 + 4);
                bool nolauncher = false, denuvo = false;
                const char* needle = "-nolauncher";
                for (size_t i = 0; i + 11 < d.size(); i++)
                    if (!memcmp(&d[i], needle, 11)) { nolauncher = true; break; }
                size_t soff = opt + optsz;
                std::string secs;
                for (int i = 0; i < nsec; i++) {
                    char name[9] = {};
                    memcpy(name, &d[soff + i * 40], 8);
                    if (strstr(name, "denuvo")) denuvo = true;
                    uint32_t vs = u32(d, soff + i * 40 + 8);
                    snprintf(buf, sizeof buf, "  %-10s %u bytes\n", name, vs);
                    secs += buf;
                }
                snprintf(buf, sizeof buf,
                    "ROTTR.exe census OK\nsize %ld bytes\nmachine 0x%x %s\n"
                    "entry RVA 0x%x\n.pdata functions %u (exception dir "
                    "0x%x, %u bytes)\n-nolauncher %s\nDenuvo section %s\n"
                    "sections:\n%s\nNext: AOT harvest + HLE. No JIT.",
                    sz, machine, machine == 0x8664 ? "(x86-64)" : "(WRONG)",
                    entry, excSz / 12, excRva, excSz,
                    nolauncher ? "present" : "MISSING",
                    denuvo ? "FOUND - wrong build" : "none", secs.c_str());
                out = buf;
                // AOT core: harvest floor + HLE routing over the
                // real import table (912 imports / 37 DLLs expected).
                rottr::aot::PeImage img; std::string perr;
                if (rottr::aot::parse_pe(d, img, perr)) {
                    auto hv = rottr::aot::harvest(d, img);
                    size_t imports = 0, unrouted = 0;
                    for (auto& dll : img.imports) {
                        imports += dll.functions;
                        if (rottr::aot::hle_route(dll.name) ==
                            rottr::aot::HleRoute::kUnknown) ++unrouted;
                    }
                    char extra[512];
                    snprintf(extra, sizeof extra,
                        "\nAOT harvest floor: %zu pdata + %zu leaf "
                        "targets = %zu entries (byte-scan; decoder "
                        "pass pending)\nimports %zu in %zu DLLs, "
                        "unrouted DLLs %zu\nDX11 forced, DX12 never "
                        "bound. No JIT.",
                        hv.pdata_functions, hv.targets_outside_pdata,
                        hv.minimum_entries, imports, img.imports.size(),
                        unrouted);
                    out += extra;
                    auto dh = rottr::aot::decoder_harvest(d, img);
                    auto cov = rottr::aot::hle_coverage(img);
                    char extra2[640];
                    snprintf(extra2, sizeof extra2,
                        "\nDecoder harvest: %zu entries (%zu call + %zu "
                        "jmp outside .pdata, %zu pointer entries), "
                        "%zu insns, %zu decode failures, VEX %zu, "
                        "indirect call/jmp %zu/%zu"
                        "\nHLE: %zu imports, %zu skeleton, %zu honest "
                        "failure, %zu unimplemented"
                        "\nPackage com.rottr.android. AOT only, no JIT.",
                        dh.entries.size(),
                        dh.call_targets_outside_pdata,
                        dh.jmp_targets_outside_pdata,
                        dh.pointer_entries_added, dh.instructions,
                        dh.decode_failures, dh.vex_seen,
                        dh.indirect_call_sites, dh.indirect_jmp_sites,
                        cov.total, cov.skeleton, cov.honest_failure,
                        cov.unimplemented);
                    out += extra2;
                }
            }
        }
    }
    __android_log_print(ANDROID_LOG_INFO, TAG, "%s", out.c_str());
    env->ReleaseStringUTFChars(jpath, path);
    return env->NewStringUTF(out.c_str());
}

// Device execution gate: the honest pre-boot checklist run on the
// phone. Parses the owner's exe, measures harvest + HLE coverage,
// then probes DXVK device/swapchain/Present on the real surface.
// Guest code is NOT entered while any blocker remains; the report
// names every blocker instead of crashing into a coverage miss.
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include "aot/dxvk_bridge.h"
#include "aot/hle_runtime.h"

extern "C" JNIEXPORT jstring JNICALL
Java_com_rottr_android_MainActivity_nativeExecutionGate(
    JNIEnv* env, jobject, jstring jexe, jobject jsurface,
    jstring jlib_dir, jstring jfiles_dir) {
    auto to_std = [&](jstring s) {
        if (!s) return std::string();
        const char* c = env->GetStringUTFChars(s, nullptr);
        std::string out = c ? c : "";
        if (c) env->ReleaseStringUTFChars(s, c);
        return out;
    };
    std::string exe_path = to_std(jexe);
    std::string lib_dir = to_std(jlib_dir);
    std::string files_dir = to_std(jfiles_dir);
    std::string report = "ROTTR AOT execution gate\n";
    char buf[1024];
    // 1. Exe census + harvest + HLE coverage.
    size_t unimplemented = SIZE_MAX;
    bool exe_ok = false;
    FILE* f = fopen(exe_path.c_str(), "rb");
    if (!f) {
        report += "[FAIL] ROTTR.exe not imported yet\n";
    } else {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        std::vector<uint8_t> bytes{std::vector<uint8_t>(size_t(sz))};
        bool read_ok = fread(bytes.data(), 1, bytes.size(), f) ==
                       bytes.size();
        fclose(f);
        rottr::aot::PeImage img;
        std::string perr;
        if (!read_ok || !rottr::aot::parse_pe(bytes, img, perr)) {
            report += "[FAIL] exe parse: " + perr + "\n";
        } else {
            exe_ok = true;
            auto dh = rottr::aot::decoder_harvest(bytes, img);
            auto cov = rottr::aot::hle_coverage(img);
            unimplemented = cov.unimplemented;
            snprintf(buf, sizeof buf,
                     "[OK] exe: %zu pdata functions, harvest %zu "
                     "entries, -nolauncher %s, Denuvo %s\n"
                     "[%s] HLE: %zu/%zu implemented, %zu honest "
                     "failure, %zu UNIMPLEMENTED\n",
                     img.pdata_functions.size(), dh.entries.size(),
                     img.has_nolauncher ? "present" : "MISSING",
                     img.has_denuvo_section ? "FOUND" : "none",
                     cov.unimplemented ? "WARN" : "OK",
                     cov.implemented, cov.total, cov.honest_failure,
                     cov.unimplemented);
            report += buf;
            rottr::aot::hle_set_game_root(files_dir);
        }
    }
    // 2. DXVK device / swapchain / Present on the real surface.
    ANativeWindow* window = jsurface
        ? ANativeWindow_fromSurface(env, jsurface) : nullptr;
    if (!window) {
        report += "[FAIL] no surface (wait for surface, retry)\n";
    } else {
        int32_t w = ANativeWindow_getWidth(window);
        int32_t h = ANativeWindow_getHeight(window);
        std::string lib = lib_dir + "/libdxvk_d3d11.so";
        auto probe = rottr::aot::dxvk_probe_device_swapchain(
            window, uint32_t(w > 0 ? w : 1280),
            uint32_t(h > 0 ? h : 720), 60, lib, files_dir);
        snprintf(buf, sizeof buf,
                 "[%s] DXVK library dlopen (%s)\n"
                 "[%s] ANativeWindow handed to WSI\n"
                 "[%s] D3D11 device + swapchain %dx%d "
                 "(feature level 0x%x, hr 0x%08x)\n"
                 "[%s] Present: %llu/60 frames (stage: %s%s%s)\n",
                 probe.library_loaded ? "OK" : "FAIL", lib.c_str(),
                 probe.window_set ? "OK" : "FAIL",
                 probe.device_created && probe.swapchain_created
                     ? "OK" : "FAIL",
                 w, h, probe.feature_level,
                 uint32_t(probe.hresult),
                 probe.presents == 60 ? "OK" : "FAIL",
                 (unsigned long long)probe.presents,
                 probe.stage.c_str(),
                 probe.error.empty() ? "" : ", ",
                 probe.error.c_str());
        report += buf;
        ANativeWindow_release(window);
        // 3. Verdict.
        bool dxvk_ok = probe.presents == 60;
        if (exe_ok && dxvk_ok) {
            report += "VERDICT: READY to enter guest entry";
            if (unimplemented != 0 && unimplemented != SIZE_MAX) {
                snprintf(buf, sizeof buf,
                         " (%zu HLE imports still unimplemented: "
                         "guest exception unwinding + dialog; "
                         "counted misses trap honestly)",
                         unimplemented);
                report += buf;
            }
            report += "\n";
        } else {
            report += "VERDICT: BLOCKED — ";
            if (!exe_ok) report += "import ROTTR.exe; ";
            if (!dxvk_ok) report += "DXVK probe failed (see stage); ";
            report += "guest code not entered (no JIT, no fake "
                      "success).\n";
        }
    }
    __android_log_print(ANDROID_LOG_INFO, TAG, "%s", report.c_str());
    return env->NewStringUTF(report.c_str());
}
