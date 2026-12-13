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
