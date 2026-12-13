// HLE stub registry: how each imported Win64 symbol is bound in the
// AOT runtime. Guest calls use the Win64 ABI (rcx, rdx, r8, r9, stack;
// return in rax); the AOT translator will marshal to AAPCS64 at the
// import boundary. This file is the binding table, not yet the
// implementations.
//
// Dispositions are honest by construction:
//   kSkeleton   — trivially correct semantics, implementable now
//                 (identity queries, last-error store, debug output)
//   kHonestFailure — Steam/EOS/VR/Tobii: returns the API's own
//                 failure value. Never fake success (README rule).
//   kUnimplemented — everything else: a logged coverage miss until
//                 the real HLE implementation lands. Binding an
//                 unimplemented import to a fake success return is
//                 exactly how ports corrupt state silently.
#pragma once
#include <cstdint>
#include <string>

#include "aot_core.h"

namespace rottr::aot {

enum class HleDisposition {
    kImplemented,  // real implementation in hle_runtime.cpp
    kSkeleton,
    kHonestFailure,
    kUnimplemented,
};

struct HleStub {
    HleRoute route = HleRoute::kUnknown;
    HleDisposition disposition = HleDisposition::kUnimplemented;
    // Return value for kSkeleton/kHonestFailure bindings (rax).
    uint64_t return_value = 0;
};

HleStub resolve_hle(const std::string& dll_name,
                    const std::string& symbol);
const char* hle_disposition_name(HleDisposition d);

// Coverage over a parsed import table: how many of the 912 imports
// are skeleton-bound, honest-failure, or still unimplemented.
struct HleCoverage {
    size_t total = 0;
    size_t implemented = 0;
    size_t skeleton = 0;
    size_t honest_failure = 0;
    size_t unimplemented = 0;
    size_t ordinal_imports = 0;
};
HleCoverage hle_coverage(const PeImage& image);

}  // namespace rottr::aot
