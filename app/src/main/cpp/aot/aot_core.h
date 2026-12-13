// ROTTR Android AOT core — from-scratch native library.
//
// AOT only: guest x86-64 code is harvested and translated ahead of
// time. There is deliberately no JIT entry point in this library; a
// coverage miss is a hard, logged failure to fix by expanding the
// harvest, never a runtime compile.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace rottr::aot {

struct Section {
    std::string name;
    uint32_t virtual_size = 0;
    uint32_t virtual_address = 0;  // RVA
    uint32_t raw_size = 0;
    uint32_t raw_offset = 0;
    uint32_t characteristics = 0;
    bool executable() const { return characteristics & 0x20000000u; }
};

struct ImportFunction {
    std::string name;      // empty when imported by ordinal
    uint16_t ordinal = 0;  // valid when name is empty
    uint32_t iat_rva = 0;  // slot the guest loader binds to a thunk
};

struct ImportDll {
    std::string name;
    uint32_t first_thunk_rva = 0;
    uint32_t functions = 0;
    std::vector<ImportFunction> symbols;  // same order as the IAT
};

struct FunctionRange {
    uint32_t begin = 0;  // RVA
    uint32_t end = 0;    // RVA, exclusive
};

struct BaseRelocation {
    uint32_t rva = 0;
    uint16_t type = 0;  // 10 = DIR64, 3 = HIGHLOW
};

struct PeImage {
    uint16_t machine = 0;
    uint64_t image_base = 0;
    uint32_t entry_rva = 0;
    uint32_t size_of_image = 0;
    uint64_t stack_reserve = 0;
    uint64_t stack_commit = 0;
    uint64_t heap_reserve = 0;
    uint64_t heap_commit = 0;
    uint32_t tls_rva = 0;
    uint32_t tls_size = 0;
    std::vector<BaseRelocation> relocations;
    std::vector<Section> sections;
    std::vector<ImportDll> imports;
    std::vector<FunctionRange> pdata_functions;
    bool has_nolauncher = false;
    bool has_denuvo_section = false;

    const Section* section_for_rva(uint32_t rva) const;
    // File offset for an RVA, or -1 when it is not backed by raw data.
    int64_t rva_to_offset(uint32_t rva) const;
};

// Parse headers/sections/imports/.pdata. Never executes guest code.
bool parse_pe(const std::vector<uint8_t>& bytes, PeImage& out,
              std::string& error);

struct Harvest {
    size_t pdata_functions = 0;
    size_t direct_targets = 0;       // unique E8/E9 targets in exec sections
    size_t targets_outside_pdata = 0;  // leaf entries the harvest must add
    size_t minimum_entries = 0;      // pdata + outside targets
};

// Harvest set sizing: .pdata functions plus direct call/jump targets
// that fall outside them. Indirect targets (vtables, jump tables,
// callbacks) are added by later passes and the on-device coverage
// gate; this is the measurable floor from docs/CENSUS.md.
Harvest harvest(const std::vector<uint8_t>& bytes, const PeImage& image);

// ---- HLE routing -------------------------------------------------
// Every imported DLL gets an explicit route. Steam/EOS route to
// honest offline failure — never fake success.
enum class HleRoute {
    kKernel, kUser, kCrt, kCppStdlib, kAudio, kSockets, kRegistry,
    kGraphicsDialog, kGamepad, kMovie, kOfflineHonestFailure,
    kStub, kUnknown,
};
HleRoute hle_route(const std::string& dll_name);
const char* hle_route_name(HleRoute route);

// ---- DX11 hook point ---------------------------------------------
// D3D11 is loaded dynamically by the game (census: 57 d3d11 refs, no
// static import), so the Vulkan translation layer binds at the
// dynamic-load boundary for these entry points. DX12 is never bound.
bool is_dx11_entry_point(const std::string& symbol);
bool is_dx12_entry_point(const std::string& symbol);

// ---- AOT bundle format -------------------------------------------
// Header of the ahead-of-time bundle produced from the owner's own
// exe on the build host. Bundles are game-derived and must never be
// redistributed (see README rules).
struct BundleHeader {
    char magic[4] = {'R', 'A', 'O', 'T'};
    uint32_t version = 1;
    uint64_t exe_sha256_prefix = 0;  // first 8 bytes of exe SHA-256
    uint32_t entry_count = 0;
    uint32_t flags = 0;  // bit0: DX11 forced; bit1 must stay 0 (no JIT)
};
bool bundle_header_valid(const BundleHeader& h);

}  // namespace rottr::aot
