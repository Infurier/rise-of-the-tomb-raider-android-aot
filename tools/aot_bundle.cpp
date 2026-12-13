// Host AOT bundle builder CLI.
//
// Usage: aot_bundle <ROTTR.exe> <output.raot>
//
// Translates the owner's own exe ahead of time (no JIT): decoder
// harvest -> bundle builder -> serialized RAOT v2 bundle. The
// output is game-derived and must never be redistributed or
// committed (see README rules; *.raot is gitignored).
#include <cstdio>
#include <vector>

#include "../app/src/main/cpp/aot/bundle.h"
#include "../app/src/main/cpp/aot/decoder_harvest.h"
#include "../app/src/main/cpp/aot/hle_stubs.h"

using namespace rottr::aot;

static bool read_file(const char* path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (size < 0) {
        std::fclose(f);
        return false;
    }
    out.resize(size_t(size));
    bool ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: aot_bundle <ROTTR.exe> <out.raot>\n");
        return 2;
    }
    std::vector<uint8_t> exe;
    if (!read_file(argv[1], exe)) {
        std::fprintf(stderr, "cannot read %s\n", argv[1]);
        return 1;
    }
    PeImage image;
    std::string error;
    if (!parse_pe(exe, image, error)) {
        std::fprintf(stderr, "PE parse failed: %s\n", error.c_str());
        return 1;
    }
    if (image.has_denuvo_section) {
        std::fprintf(stderr, "Denuvo section present; refusing\n");
        return 1;
    }
    DecoderHarvest harvest = decoder_harvest(exe, image);
    Bundle bundle = build_bundle(exe, image, harvest);
    std::vector<uint8_t> serialized = serialize_bundle(bundle);

    // Round-trip check before writing anything.
    Bundle check;
    if (!deserialize_bundle(serialized, check, error) ||
        check.entries.size() != bundle.entries.size() ||
        check.words.size() != bundle.words.size()) {
        std::fprintf(stderr, "bundle round-trip failed: %s\n",
                     error.c_str());
        return 1;
    }
    FILE* f = std::fopen(argv[2], "wb");
    if (!f || std::fwrite(serialized.data(), 1, serialized.size(), f) !=
                  serialized.size()) {
        std::fprintf(stderr, "cannot write %s\n", argv[2]);
        if (f) std::fclose(f);
        return 1;
    }
    std::fclose(f);

    HleCoverage cov = hle_coverage(image);
    std::printf(
        "bundle: entries=%zu words=%zu bytes=%zu insns=%zu misses=%zu "
        "direct_patched=%zu veneers=%zu unresolved=%zu "
        "target_entries=%zu dispatch_relocs=%zu imports=%zu\n",
        bundle.entries.size(), bundle.words.size(), serialized.size(),
        bundle.guest_instructions, bundle.coverage_misses,
        bundle.direct_branches_patched, bundle.veneers,
        bundle.unresolved_targets, bundle.entries_added_for_targets,
        bundle.relocations.size(), bundle.imports.size());
    std::printf(
        "hle: total=%zu implemented=%zu skeleton=%zu "
        "honest_failure=%zu unimplemented=%zu ordinal=%zu\n",
        cov.total, cov.implemented, cov.skeleton, cov.honest_failure,
        cov.unimplemented, cov.ordinal_imports);
    return 0;
}
