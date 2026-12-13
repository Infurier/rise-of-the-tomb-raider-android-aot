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
#include <functional>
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

// Execute one HLE call. args[0..11] are Win64 integer/pointer
// args (rcx, rdx, r8, r9, then stack args in order).
HleCallResult hle_call(const std::string& dll_name,
                       const std::string& symbol, const uint64_t args[12],
                       uint64_t& return_value);
// FP-aware form: xmm_args[0..3] are the low 64 bits of guest
// xmm0..xmm3 (Win64 FP argument positions), xmm_return is written
// back to guest xmm0. The import-stub dispatcher must use this
// form so CRT math/convert results land in xmm0, not rax.
HleCallResult hle_call_fp(const std::string& dll_name,
                          const std::string& symbol,
                          const uint64_t args[12],
                          const uint64_t xmm_args[4],
                          uint64_t& return_value,
                          uint64_t& xmm_return);

// ---- runtime configuration (launcher / Android layer) ------------
// Guest file paths (C:\ROTTR\...) map under this host directory.
// Case-insensitive component fallback matches Windows semantics on
// the case-sensitive Android filesystem.
void hle_set_game_root(const std::string& host_dir);
void hle_set_screen_size(int width, int height);
// Input state fed by touch/gamepad overlay.
void hle_set_key_state(int virtual_key, bool down);
void hle_set_mouse_pos(int x, int y);
void hle_queue_message(uint64_t hwnd, uint32_t message, uint64_t wparam,
                       uint64_t lparam);
// Guest-code runners, bound by the dispatch trampoline layer.
// Without a thread runner CreateThread fails honestly
// (ERROR_NOT_SUPPORTED) instead of spawning a thread that does
// nothing; without a wndproc runner messages queue for the guest
// pump and DispatchMessage falls back to DefWindowProc semantics.
using HleThreadRunner =
    std::function<uint32_t(uint64_t start_va, uint64_t param)>;
using HleWndProcRunner = std::function<uint64_t(
    uint64_t wndproc_va, uint64_t hwnd, uint32_t message,
    uint64_t wparam, uint64_t lparam)>;
void hle_set_thread_runner(HleThreadRunner runner);
void hle_set_wndproc_runner(HleWndProcRunner runner);
// Resolve a kProcThunkBase token from GetProcAddress.
bool hle_proc_binding(uint64_t token, std::string& dll,
                      std::string& symbol);
size_t hle_window_count();
#include <vector>
std::vector<uint64_t> hle_window_handles();
// Accessors for the remaining-import HLE batch.
std::string hle_game_root();
int hle_screen_width();
int hle_screen_height();
void hle_mouse_pos(int& x, int& y);
void hle_set_last_error(uint32_t error);
void hle_set_debug_string(const std::string& text);

// Diagnostics / tests.
uint32_t hle_last_error();
const std::string& hle_last_debug_string();
void hle_reset_state_for_tests();

}  // namespace rottr::aot
