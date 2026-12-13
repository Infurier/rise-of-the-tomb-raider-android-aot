// Guest loader: map the PE image, bind imports, map AOT code.
//
// The translated code assumes guest VAs are host pointers at the
// PE image base (RIP-relative lea materialises image_base + RVA),
// so the loader maps the image at its preferred base when the OS
// allows it. If it cannot, loading fails honestly instead of
// running code with wrong absolute addresses — a load-bias-aware
// translator pass is the fix, not a silent wrong mapping.
//
// Import binding writes kHleThunkBase+index tokens into IAT slots;
// the dispatch resolver turns an indirect call through a token
// into the binding (dll/symbol/disposition). DX11 entry points
// bind to kDxvkThunkBase tokens; DX12 is never bound.
//
// AOT code is copied to an executable mapping (memfd + PROT_EXEC
// on Linux/Android) after bundle relocations are patched to the
// host stub addresses supplied by the caller. Stubs not supplied
// stay patched to the bundle BRK stub and are counted — the game
// must not start with unbound stubs pretending to work.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "aot_core.h"
#include "bundle.h"
#include "hle_stubs.h"

namespace rottr::aot {

struct ImportBinding {
    std::string dll;
    std::string symbol;
    uint16_t ordinal = 0;
    uint32_t iat_rva = 0;
    uint64_t token = 0;
    HleDisposition disposition = HleDisposition::kUnimplemented;
};

struct HostStubs {
    uint64_t dispatch_call = 0;
    uint64_t dispatch_jmp = 0;
    uint64_t div128_unsigned = 0;
    uint64_t div128_signed = 0;
};

struct LoadedGuest {
    uint64_t image_base = 0;   // where the image actually mapped
    uint32_t entry_rva = 0;
    uint64_t code_base = 0;    // executable AOT code mapping
    size_t code_bytes = 0;
    std::vector<ImportBinding> bindings;
    size_t relocations_applied = 0;
    size_t stub_relocations_bound = 0;
    size_t stub_relocations_unbound = 0;  // BRK-patched; do not start
    // Backing store when mapped into a heap buffer (host tests /
    // explicit-base loads). Empty when mmap'd at the image base.
    std::vector<uint8_t> image_buffer;
    void* image_mapping = nullptr;
    size_t image_mapping_size = 0;
    void* code_mapping = nullptr;
    int code_memfd = -1;

    ~LoadedGuest();
    LoadedGuest() = default;
    LoadedGuest(const LoadedGuest&) = delete;
    LoadedGuest& operator=(const LoadedGuest&) = delete;
};

// Copy sections into a zero-filled image buffer, apply base
// relocations for `load_base`, bind the IAT. Pure/host-testable:
// does not mmap and does not execute anything.
bool load_image_buffer(const std::vector<uint8_t>& exe_bytes,
                       const PeImage& image, const Bundle& bundle,
                       uint64_t load_base, LoadedGuest& out,
                       std::string& error);

// Full load: verify bundle/exe identity, map image at preferred
// base (mmap), bind imports, patch + map AOT code executable.
// Fails honestly when the preferred base is unavailable.
bool load_guest(const std::vector<uint8_t>& exe_bytes,
                const PeImage& image, const Bundle& bundle,
                const HostStubs& stubs, LoadedGuest& out,
                std::string& error);

// Patch bundle dispatch/div relocations in a mutable word copy.
// Returns bound count; unbound sites are patched to the BRK stub.
size_t patch_stub_relocations(std::vector<uint32_t>& words,
                              const Bundle& bundle, uint64_t code_base,
                              const HostStubs& stubs,
                              size_t& unbound_out);

}  // namespace rottr::aot
