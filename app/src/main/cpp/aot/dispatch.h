// Indirect dispatch resolver.
//
// Translated indirect call/jmp sites load the guest target VA into
// x16 and branch to a resolver stub (bundle relocation kinds
// kDispatchCall/kDispatchJmp). The stub preserves guest registers,
// calls dispatch_resolve() with the guest VA, and returns the host
// entry in x16 for the following blr/br. This file is the resolver
// logic the stub calls; the register-preserving stub assembly is
// generated with the COM thunks (dxvk_bridge) and bound by the
// guest loader.
//
// Resolution is exact and honest:
//   - guest VA == image_base + entry RVA  -> translated code
//   - kHleThunkBase + index               -> import binding
//   - kDxvkThunkBase + index              -> DXVK entry binding
//   - anything else                       -> unresolved coverage
//     miss (counted + last miss recorded), host entry = BRK stub.
// Never branch to a guest VA as if it were host code, and never
// compile at runtime: a miss means expand the harvest and rebuild
// the bundle ahead of time.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "bundle.h"

namespace rottr::aot {

enum class DispatchKind {
    kCode,
    kImport,
    kDxvk,
    kProc,  // GetProcAddress token (hle_proc_binding)
    kUnresolved,
};

struct DispatchResult {
    DispatchKind kind = DispatchKind::kUnresolved;
    uint32_t word_offset = 0;    // kCode: into Bundle::words
    uint32_t binding_index = 0;  // kImport/kDxvk
    uint32_t guest_rva = 0;
};

class DispatchTable {
  public:
    // `code_base` is where Bundle::words will execute (0 in host
    // tests / before mapping). Entry word offsets are relative.
    DispatchTable(const Bundle& bundle, uint64_t code_base);

    DispatchResult resolve(uint64_t guest_va) const;
    // Host address for a resolved code entry (code_base + offset).
    uint64_t host_address(const DispatchResult& result) const;

    size_t unresolved_count() const { return unresolved_; }
    uint64_t last_unresolved_va() const { return last_unresolved_; }
    void reset_stats() {
        unresolved_ = 0;
        last_unresolved_ = 0;
    }

  private:
    const Bundle& bundle_;
    uint64_t code_base_;
    mutable size_t unresolved_ = 0;
    mutable uint64_t last_unresolved_ = 0;
};

// 128-bit div helpers for bundle relocations kDiv128*. Guest form:
// rdx:rax / divisor. Returns false on divide-by-zero / overflow
// (x86 #DE) so the stub can trap instead of inventing a result.
bool udiv128(uint64_t hi, uint64_t lo, uint64_t divisor, uint64_t& quot,
             uint64_t& rem);
bool sdiv128(int64_t hi, uint64_t lo, int64_t divisor, int64_t& quot,
             int64_t& rem);

}  // namespace rottr::aot
