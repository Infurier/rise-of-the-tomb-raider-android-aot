// HLE implementations behind the stub registry.
//
// Guest calls arrive through the import-boundary thunk, which
// marshals Win64 args (rcx, rdx, r8, r9, stack) into the args array
// and takes the return value back into rax. Pointer arguments are
// guest VAs; the runtime maps the guest image and guest heap at
// fixed bases so they are directly dereferenceable host pointers
// (same model the translator's lea/addressing assumes).
//
// Honesty rules (README): Steam/EOS/VR/Tobii return the API's own
// failure value, never fake success. Anything not implemented here
// returns kUnimplemented from hle_call so the thunk can log the
// exact symbol instead of silently returning garbage.
#pragma once
#include <cstdint>
#include <string>

namespace rottr::aot {

enum class HleCallResult {
    kOk,             // return_value is the API result
    kHonestFailure,  // offline API failure value in return_value
    kUnimplemented,  // logged coverage miss; do not run guest code
};

// True when hle_runtime.cpp has a real implementation for the symbol.
bool hle_implemented(const std::string& dll_name,
                     const std::string& symbol);

// Execute one HLE call. args[0..7] are Win64 integer/pointer args.
HleCallResult hle_call(const std::string& dll_name,
                       const std::string& symbol, const uint64_t args[8],
                       uint64_t& return_value);

// Diagnostics / tests.
uint32_t hle_last_error();
const std::string& hle_last_debug_string();
void hle_reset_state_for_tests();

}  // namespace rottr::aot
