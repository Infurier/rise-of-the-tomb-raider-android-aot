// Guest entry trampoline + host stub binding (AOT, no JIT).
//
// Translated guest code keeps Win64 integer registers pinned in
// ARM64 callee-saved regs (translator.h), XMM0-15 in v0-v15, guest
// RSP in x23, and the host return address in x30 (guest call = bl,
// guest ret = ret; the guest stack return slot is reserved by the
// translator but never read). Three kinds of host boundary exist:
//
//   1. Entry trampoline: host C++ -> guest entry. Saves the host
//      callee-saved set, loads pinned guest regs from GuestContext,
//      blr to the translated entry, stores guest regs back. The
//      guest stack and a fake TEB/PEB are prepared by
//      prepare_guest_thread() so CRT startup sees sane stack
//      limits, TLS array and process parameters pointers instead
//      of nulls (the SOTTR boot lesson: null LoaderLock/PEB fields
//      crash before any useful log line).
//   2. Import stubs: one generated stub per import binding. Guest
//      code calls it with Win64 conventions; the stub preserves
//      caller-saved pinned regs (x12-x15, q0-q15, x30), marshals
//      rcx/rdx/r8/r9 + stack args + xmm0-3 into an args block and
//      calls the host HLE dispatcher with the binding index.
//      Result returns in rax (x19) and xmm0 (v0 low 64).
//   3. Dispatch/div stubs: the bundle relocation targets. The
//      dispatch stub takes the guest target VA in x16 and returns
//      the host entry in x16 (translated code, an import stub, a
//      DXVK entry thunk, or the BRK stub for a coverage miss —
//      counted, never a branch into guest bytes). Div128 stubs
//      take rdx:rax / x16 and write quotient/remainder back to
//      rax/rdx, trapping (BRK) on #DE conditions.
//
// Stub code is generated ahead of time into one executable mapping
// (memfd, W^X) at load; nothing is compiled during play. On
// non-ARM64 hosts the generators still run (host tests verify the
// encodings) but entering guest code fails honestly.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "bundle.h"
#include "dispatch.h"
#include "guest_loader.h"

namespace rottr::aot {

// Pinned guest register file exchanged with the entry trampoline.
// Index order is x86 encoding order: rax rcx rdx rbx rsp rbp rsi
// rdi r8..r15.
struct GuestContext {
    uint64_t regs[16] = {};
    uint64_t xmm[16][2] = {};
    uint64_t entry_host = 0;   // translated entry point to blr to
    uint64_t teb = 0;          // fake TEB (prepare_guest_thread)
    uint64_t stack_base = 0;   // guest stack top (high address)
    uint64_t stack_limit = 0;  // guest stack bottom
};

// Fake TEB/PEB block. Layout follows the Win64 TEB offsets guest
// CRT code actually reads: exception list, stack base/limit, self
// pointer, TLS array, PEB pointer, last-error slot. The PEB carries
// ImageBaseAddress, a LoaderLock critical-section pointer (non-null
// — a null LoaderLock was a real SOTTR boot crash), process
// parameters and TLS bitmap fields, all pointing inside this block
// so no field the CRT dereferences is null.
struct GuestThreadBlock {
    static constexpr size_t kTebSize = 0x1000;
    static constexpr size_t kPebOffset = 0x1000;
    static constexpr size_t kPebSize = 0x1000;
    static constexpr size_t kParamsOffset = 0x2000;
    static constexpr size_t kLoaderLockOffset = 0x2400;
    static constexpr size_t kTlsArrayOffset = 0x2500;  // 64 slots
    static constexpr size_t kCommandLineOffset = 0x2700;
    static constexpr size_t kSize = 0x3000;
    alignas(16) uint8_t bytes[kSize] = {};
    uint64_t teb_address() const {
        return uint64_t(uintptr_t(bytes));
    }
};

// Fill ctx + block for one guest thread: stack (caller-owned
// memory, `stack_bytes`), TEB/PEB fields, entry registers
// (rcx = image base, rdx = DLL_PROCESS_ATTACH-style reason 1 for
// the exe entry the CRT expects, rsp = stack top - 8 so
// rsp % 16 == 8 as after a Win64 call). Command line is
// "ROTTR.exe -nolauncher" (DX11 forced by the HLE registry seed).
void prepare_guest_thread(GuestContext& ctx, GuestThreadBlock& block,
                          uint64_t image_base, void* stack_memory,
                          size_t stack_bytes, uint64_t entry_host);

// Enter translated guest code. Returns false on non-ARM64 hosts
// (host tests) or when entry_host is 0. On ARM64 the guest runs
// until its entry returns; ctx.regs/xmm hold the final state.
bool enter_guest(GuestContext& ctx);

// ---- generated stub words (host-testable encodings) -------------
// Import stub for binding `index`, calling host dispatcher at
// `host_fn` (uint64_t (*)(uint32_t index, uint64_t* args,
// uint64_t* xmm_args, uint64_t* xmm_return)). The host address is
// embedded as a literal after the ret, loaded PC-relative, so the
// stub works wherever the stub area is mapped.
std::vector<uint32_t> generate_import_stub(uint32_t index,
                                           uint64_t host_fn);
// Dispatch resolver stub: x16 guest VA in, x16 host entry out,
// calling uint64_t (*)(uint64_t guest_va) at `host_fn`.
std::vector<uint32_t> generate_dispatch_stub(uint64_t host_fn);
// Div128 stub: rdx:rax / x16, signed flag baked in, calling
// int (*)(uint64_t hi, uint64_t lo, uint64_t divisor,
//         uint64_t* quot, uint64_t* rem) at `host_fn`;
// BRK trap when it returns 0 (#DE).
std::vector<uint32_t> generate_div128_stub(bool is_signed,
                                           uint64_t host_fn);

// ---- stub area binding ------------------------------------------
// Host callbacks the stubs call. `hle_dispatch` receives the
// binding index into LoadedGuest::bindings (or bundle imports).
using HleDispatchFn = std::function<uint64_t(
    uint32_t index, uint64_t* args, uint64_t* xmm_args,
    uint64_t* xmm_return)>;
using DxvkDispatchFn = std::function<uint64_t(
    uint32_t index, uint64_t* args, uint64_t* xmm_args,
    uint64_t* xmm_return)>;

struct StubArea {
    uint64_t base = 0;                 // executable mapping base
    size_t bytes = 0;
    std::vector<uint64_t> import_stubs;  // per binding index
    HostStubs host_stubs;              // for patch_stub_relocations
    void* mapping = nullptr;
    int memfd = -1;
    // Resolution state used by the dispatch callback.
    const Bundle* bundle = nullptr;
    uint64_t code_base = 0;
    HleDispatchFn hle_dispatch;
    DxvkDispatchFn dxvk_dispatch;
    size_t dispatch_misses = 0;
    uint64_t last_dispatch_miss = 0;
    ~StubArea();
    StubArea() = default;
    StubArea(const StubArea&) = delete;
    StubArea& operator=(const StubArea&) = delete;
};

// Generate + map the stub area for `import_count` bindings and wire
// the process-global dispatch/HLE callbacks to `area` (one guest
// process at a time; the callbacks are the stub literal targets).
// `bundle`/`code_base` are recorded for dispatch resolution and may
// be updated after load_guest maps the code (set area.code_base).
bool bind_stub_area(StubArea& area, const Bundle& bundle,
                    size_t import_count, HleDispatchFn hle_dispatch,
                    DxvkDispatchFn dxvk_dispatch, std::string& error);

// Resolve a guest VA to a host entry using the bound stub area:
// translated code, import stub, DXVK dispatch stub (index in the
// args block), GetProcAddress token stub, or 0 for a counted miss
// (the dispatch stub then returns the bundle BRK stub address).
uint64_t resolve_dispatch_target(StubArea& area, uint64_t guest_va);

}  // namespace rottr::aot
