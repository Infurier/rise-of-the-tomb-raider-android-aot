#include "trampoline.h"

#include <cstring>
#include <thread>

#include "translator.h"

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace rottr::aot {
namespace {

// ---- ARM64 encoders beyond translator.h --------------------------
uint32_t stp_x_pre(uint8_t rt, uint8_t rt2) {  // stp rt,rt2,[sp,#-16]!
    return 0xA9BF0000u | (uint32_t(rt2) << 10) | (31u << 5) | rt;
}
uint32_t ldp_x_post(uint8_t rt, uint8_t rt2) {  // ldp rt,rt2,[sp],#16
    return 0xA8C10000u | (uint32_t(rt2) << 10) | (31u << 5) | rt;
}
uint32_t stp_q_pre(uint8_t rt, uint8_t rt2) {  // stp q,q,[sp,#-32]!
    return 0xADBF0000u | (uint32_t(rt2) << 10) | (31u << 5) | rt;
}
uint32_t ldp_q_post(uint8_t rt, uint8_t rt2) {  // ldp q,q,[sp],#32
    return 0xACC10000u | (uint32_t(rt2) << 10) | (31u << 5) | rt;
}
uint32_t str_x_imm(uint8_t rt, uint8_t rn, uint16_t off) {
    return arm64_str_imm(rt, rn, off);
}
uint32_t add_imm(uint8_t rd, uint8_t rn, uint16_t imm) {
    return arm64_add_imm(rd, rn, imm, false);
}
uint32_t sub_imm(uint8_t rd, uint8_t rn, uint16_t imm) {
    return arm64_add_imm(rd, rn, imm, true);
}
// ldr x16, [pc, #byte_off] (literal pool after the ret)
uint32_t ldr_literal_x16(int32_t byte_off) {
    return 0x58000000u | (uint32_t((byte_off / 4) & 0x7FFFF) << 5) | 16u;
}

void emit_preserve(std::vector<uint32_t>& w) {
    w.push_back(stp_x_pre(12, 13));
    w.push_back(stp_x_pre(14, 15));
    w.push_back(stp_x_pre(30, 31));
    for (int q = 0; q < 16; q += 2) w.push_back(stp_q_pre(q, q + 1));
}
void emit_restore(std::vector<uint32_t>& w) {
    for (int q = 14; q >= 0; q -= 2) w.push_back(ldp_q_post(q, q + 1));
    w.push_back(ldp_x_post(30, 31));
    w.push_back(ldp_x_post(14, 15));
    w.push_back(ldp_x_post(12, 13));
}
// Append ret + 64-bit literal; patch the placeholder ldr at
// `ldr_index` to reach it.
void emit_ret_literal(std::vector<uint32_t>& w, size_t ldr_index,
                      uint64_t value) {
    w.push_back(arm64_ret());
    size_t literal = w.size();
    w[ldr_index] =
        ldr_literal_x16(int32_t(literal - ldr_index) * 4);
    w.push_back(uint32_t(value));
    w.push_back(uint32_t(value >> 32));
}

void put64(uint8_t* p, size_t off, uint64_t v) {
    std::memcpy(p + off, &v, 8);
}
void put32(uint8_t* p, size_t off, uint32_t v) {
    std::memcpy(p + off, &v, 4);
}
void put16(uint8_t* p, size_t off, uint16_t v) {
    std::memcpy(p + off, &v, 2);
}
void put_unicode_string(uint8_t* p, size_t off, uint64_t str_addr,
                        const char* ascii) {
    size_t len = std::strlen(ascii);
    put16(p, off, uint16_t(len * 2));
    put16(p, off + 2, uint16_t((len + 1) * 2));
    put64(p, off + 8, str_addr);
    uint16_t* dst = reinterpret_cast<uint16_t*>(
        reinterpret_cast<uintptr_t>(str_addr));
    for (size_t i = 0; i <= len; ++i) dst[i] = uint16_t(ascii[i]);
}

StubArea* g_area = nullptr;

}  // namespace

void prepare_guest_thread(GuestContext& ctx, GuestThreadBlock& block,
                          uint64_t image_base, void* stack_memory,
                          size_t stack_bytes, uint64_t entry_host) {
    std::memset(block.bytes, 0, GuestThreadBlock::kSize);
    uint8_t* teb = block.bytes;
    uint64_t teb_addr = block.teb_address();
    uint64_t peb_addr = teb_addr + GuestThreadBlock::kPebOffset;
    uint64_t params_addr = teb_addr + GuestThreadBlock::kParamsOffset;
    uint64_t lock_addr = teb_addr + GuestThreadBlock::kLoaderLockOffset;
    uint64_t tls_addr = teb_addr + GuestThreadBlock::kTlsArrayOffset;
    uint64_t stack_top =
        uint64_t(uintptr_t(stack_memory)) + stack_bytes;
    stack_top &= ~uint64_t(15);

    // TEB (Win64 offsets).
    put64(teb, 0x00, ~uint64_t(0));        // ExceptionList end
    put64(teb, 0x08, stack_top);           // StackBase
    put64(teb, 0x10, stack_top - stack_bytes);  // StackLimit
    put64(teb, 0x30, teb_addr);            // Self
    put64(teb, 0x58, tls_addr);            // ThreadLocalStoragePointer
    put64(teb, 0x60, peb_addr);            // ProcessEnvironmentBlock
    put32(teb, 0x68, 0);                   // LastErrorValue

    // PEB.
    uint8_t* peb = teb + GuestThreadBlock::kPebOffset;
    peb[2] = 0;                            // BeingDebugged
    put64(peb, 0x10, image_base);          // ImageBaseAddress
    // Ldr: zeroed block after params, lists self-linked.
    uint64_t ldr_addr = params_addr + 0x400;
    put64(peb, 0x18, ldr_addr);
    uint8_t* ldr = teb + GuestThreadBlock::kParamsOffset + 0x400;
    put32(ldr, 0, 0x58);                   // Length
    for (size_t off : {0x10, 0x20, 0x30}) {  // module lists
        put64(ldr, off, ldr_addr + off);
        put64(ldr, off + 8, ldr_addr + off);
    }
    put64(peb, 0x20, params_addr);         // ProcessParameters
    put64(peb, 0x30, lock_addr + 0x100);   // ProcessHeap (opaque)
    put64(peb, 0x38, lock_addr + 0x40);    // FastPebLock (non-null)
    put64(peb, 0x80, tls_addr + 0x200);    // TlsBitmap
    put32(peb, 0xC0, std::max(1u, std::thread::hardware_concurrency()));
    put64(peb, 0x118, lock_addr);          // LoaderLock (non-null)
    put32(peb, 0x120, 10);                 // OSMajorVersion
    put32(peb, 0x124, 0);                  // OSMinorVersion
    put16(peb, 0x128, 19045);              // OSBuildNumber

    // RTL_USER_PROCESS_PARAMETERS.
    uint8_t* params = teb + GuestThreadBlock::kParamsOffset;
    put32(params, 0, 0x400);               // MaximumLength
    put32(params, 4, 0x400);               // Length
    uint64_t cmd_addr = teb_addr + GuestThreadBlock::kCommandLineOffset;
    put_unicode_string(params, 56, cmd_addr + 0x100, "C:\\ROTTR");
    put_unicode_string(params, 88, cmd_addr + 0x180,
                       "C:\\ROTTR\\ROTTR.exe");
    put_unicode_string(params, 104, cmd_addr,
                       "ROTTR.exe -nolauncher");

    ctx = GuestContext{};
    ctx.entry_host = entry_host;
    ctx.teb = teb_addr;
    ctx.stack_base = stack_top;
    ctx.stack_limit = stack_top - stack_bytes;
    ctx.regs[1] = image_base;              // rcx = hInstance
    ctx.regs[2] = 1;                       // rdx = DLL_PROCESS_ATTACH
    ctx.regs[4] = stack_top - 8;           // rsp, %16 == 8 (post-call)
    // Sentinel return slot: guest entry ret lands in the trampoline
    // via x30; the stack slot is never read by translated code.
    put64(reinterpret_cast<uint8_t*>(uintptr_t(stack_top - 8)), 0, 0);
}

#if defined(__aarch64__)
// Naked entry: x0 = GuestContext*. Offsets: regs 0, xmm 128,
// entry_host 384. Guest regs pinned per translator.h.
extern "C" __attribute__((naked)) void rottr_guest_entry_asm(
    GuestContext*) {
    __asm__ volatile(
        "stp x19, x20, [sp, #-16]!\n"
        "stp x21, x22, [sp, #-16]!\n"
        "stp x23, x24, [sp, #-16]!\n"
        "stp x25, x26, [sp, #-16]!\n"
        "stp x27, x28, [sp, #-16]!\n"
        "stp x29, x30, [sp, #-16]!\n"
        "stp q8, q9, [sp, #-32]!\n"
        "stp q10, q11, [sp, #-32]!\n"
        "stp q12, q13, [sp, #-32]!\n"
        "stp q14, q15, [sp, #-32]!\n"
        "str x0, [sp, #-16]!\n"
        "mov x9, x0\n"
        "ldr x16, [x9, #384]\n"
        "ldr x19, [x9, #0]\n"    // rax
        "ldr x20, [x9, #8]\n"    // rcx
        "ldr x21, [x9, #16]\n"   // rdx
        "ldr x22, [x9, #24]\n"   // rbx
        "ldr x23, [x9, #32]\n"   // rsp
        "ldr x24, [x9, #40]\n"   // rbp
        "ldr x25, [x9, #48]\n"   // rsi
        "ldr x26, [x9, #56]\n"   // rdi
        "ldr x27, [x9, #64]\n"   // r8
        "ldr x28, [x9, #72]\n"   // r9
        "ldr x12, [x9, #96]\n"   // r12
        "ldr x13, [x9, #104]\n"  // r13
        "ldr x14, [x9, #112]\n"  // r14
        "ldr x15, [x9, #120]\n"  // r15
        "ldr q0, [x9, #128]\n"
        "ldr q1, [x9, #144]\n"
        "ldr q2, [x9, #160]\n"
        "ldr q3, [x9, #176]\n"
        "ldr q4, [x9, #192]\n"
        "ldr q5, [x9, #208]\n"
        "ldr q6, [x9, #224]\n"
        "ldr q7, [x9, #240]\n"
        "ldr q8, [x9, #256]\n"
        "ldr q9, [x9, #272]\n"
        "ldr q10, [x9, #288]\n"
        "ldr q11, [x9, #304]\n"
        "ldr q12, [x9, #320]\n"
        "ldr q13, [x9, #336]\n"
        "ldr q14, [x9, #352]\n"
        "ldr q15, [x9, #368]\n"
        "ldr x10, [x9, #88]\n"   // r11
        "ldr x9, [x9, #80]\n"    // r10 (ctx ptr no longer needed)
        "blr x16\n"
        "ldr x9, [sp], #16\n"    // ctx back
        "str x19, [x9, #0]\n"
        "str x20, [x9, #8]\n"
        "str x21, [x9, #16]\n"
        "str x22, [x9, #24]\n"
        "str x23, [x9, #32]\n"
        "str x24, [x9, #40]\n"
        "str x25, [x9, #48]\n"
        "str x26, [x9, #56]\n"
        "str x27, [x9, #64]\n"
        "str x28, [x9, #72]\n"
        "str x12, [x9, #96]\n"
        "str x13, [x9, #104]\n"
        "str x14, [x9, #112]\n"
        "str x15, [x9, #120]\n"
        "str q0, [x9, #128]\n"
        "str q1, [x9, #144]\n"
        "str q2, [x9, #160]\n"
        "str q3, [x9, #176]\n"
        "str q4, [x9, #192]\n"
        "str q5, [x9, #208]\n"
        "str q6, [x9, #224]\n"
        "str q7, [x9, #240]\n"
        "str q8, [x9, #256]\n"
        "str q9, [x9, #272]\n"
        "str q10, [x9, #288]\n"
        "str q11, [x9, #304]\n"
        "str q12, [x9, #320]\n"
        "str q13, [x9, #336]\n"
        "str q14, [x9, #352]\n"
        "str q15, [x9, #368]\n"
        "str x10, [x9, #88]\n"
        // r10 (x9) cannot be stored through itself; guest r10 is
        // caller-saved scratch, its final value is not preserved.
        "ldp q14, q15, [sp], #32\n"
        "ldp q12, q13, [sp], #32\n"
        "ldp q10, q11, [sp], #32\n"
        "ldp q8, q9, [sp], #32\n"
        "ldp x29, x30, [sp], #16\n"
        "ldp x27, x28, [sp], #16\n"
        "ldp x25, x26, [sp], #16\n"
        "ldp x23, x24, [sp], #16\n"
        "ldp x21, x22, [sp], #16\n"
        "ldp x19, x20, [sp], #16\n"
        "ret\n");
}
#endif

bool enter_guest(GuestContext& ctx) {
#if defined(__aarch64__)
    if (!ctx.entry_host) return false;
    rottr_guest_entry_asm(&ctx);
    return true;
#else
    (void)ctx;
    return false;  // host tests: encodings only, never execute
#endif
}

std::vector<uint32_t> generate_import_stub(uint32_t index,
                                           uint64_t host_fn) {
    std::vector<uint32_t> w;
    emit_preserve(w);
    // Args block: 12 int args (96) + xmm0-3 low64 (32) + xmm
    // return (8) + pad = 144, rounded to 16.
    w.push_back(sub_imm(31, 31, 144));
    // rcx/rdx/r8/r9 = x20/x21/x27/x28
    w.push_back(str_x_imm(20, 31, 0));
    w.push_back(str_x_imm(21, 31, 8));
    w.push_back(str_x_imm(27, 31, 16));
    w.push_back(str_x_imm(28, 31, 24));
    // Stack args at guest [rsp+0x28..] (return slot + shadow).
    for (int i = 0; i < 8; ++i) {
        w.push_back(arm64_ldr_imm(17, 23, uint16_t(0x28 + i * 8)));
        w.push_back(str_x_imm(17, 31, uint16_t(32 + i * 8)));
    }
    // xmm0-3 low 64: fmov x17, dN
    for (int i = 0; i < 4; ++i) {
        w.push_back(0x9E660000u | (uint32_t(i) << 5) | 17u);
        w.push_back(str_x_imm(17, 31, uint16_t(96 + i * 8)));
    }
    // x0=index, x1=args, x2=xmm_args, x3=&xmm_return
    w.push_back(arm64_movz(0, uint16_t(index & 0xFFFF), 0));
    if (index >> 16)
        w.push_back(arm64_movk(0, uint16_t(index >> 16), 16));
    w.push_back(add_imm(1, 31, 0));
    w.push_back(add_imm(2, 31, 96));
    w.push_back(add_imm(3, 31, 128));
    size_t ldr_index = w.size();
    w.push_back(0);  // ldr x16, literal (patched below)
    w.push_back(0xD63F0200u);  // blr x16
    w.push_back(arm64_mov_reg(19, 0));  // rax = result
    w.push_back(arm64_ldr_imm(17, 31, 128));  // xmm return in x17
    w.push_back(add_imm(31, 31, 144));
    emit_restore(w);  // restores q0-q15; x17 survives it
    w.push_back(0x9E670000u | (17u << 5) | 0u);  // fmov d0, x17
    emit_ret_literal(w, ldr_index, host_fn);
    return w;
}

std::vector<uint32_t> generate_dispatch_stub(uint64_t host_fn) {
    std::vector<uint32_t> w;
    emit_preserve(w);
    w.push_back(arm64_mov_reg(0, 16));  // x0 = guest VA
    size_t ldr_index = w.size();
    w.push_back(0);
    w.push_back(0xD63F0200u);           // blr x16
    w.push_back(arm64_mov_reg(16, 0));  // x16 = host entry
    emit_restore(w);
    emit_ret_literal(w, ldr_index, host_fn);
    return w;
}

std::vector<uint32_t> generate_div128_stub(bool /*is_signed*/,
                                           uint64_t host_fn) {
    // Signedness is baked into which host wrapper the literal
    // points at; the stub shape is identical.
    std::vector<uint32_t> w;
    emit_preserve(w);
    w.push_back(sub_imm(31, 31, 32));
    w.push_back(arm64_mov_reg(0, 21));  // hi = rdx
    w.push_back(arm64_mov_reg(1, 19));  // lo = rax
    w.push_back(arm64_mov_reg(2, 16));  // divisor
    w.push_back(add_imm(3, 31, 0));     // &quot
    w.push_back(add_imm(4, 31, 8));     // &rem
    size_t ldr_index = w.size();
    w.push_back(0);
    w.push_back(0xD63F0200u);           // blr x16
    // cmp x0, #0 ; b.eq trap
    w.push_back(0xF100001Fu);
    size_t beq_index = w.size();
    w.push_back(0x54000000u);           // b.eq (patched below)
    w.push_back(arm64_ldr_imm(19, 31, 0));   // rax = quot
    w.push_back(arm64_ldr_imm(21, 31, 8));   // rdx = rem
    w.push_back(add_imm(31, 31, 32));
    emit_restore(w);
    w.push_back(arm64_ret());
    size_t trap_index = w.size();
    w[beq_index] = 0x54000000u |
                   (uint32_t((trap_index - beq_index) & 0x7FFFF) << 5);
    w.push_back(arm64_brk());           // #DE trap, never fake result
    size_t literal = w.size();
    w[ldr_index] = ldr_literal_x16(int32_t(literal - ldr_index) * 4);
    w.push_back(uint32_t(host_fn));
    w.push_back(uint32_t(host_fn >> 32));
    return w;
}

namespace {

// Stub index layout: [0, imports) HLE bindings,
// [imports, imports+256) GetProcAddress tokens,
// [imports+256, imports+320) DXVK entries.
constexpr size_t kProcStubCount = 256;
constexpr size_t kDxvkStubCount = 64;

extern "C" uint64_t rottr_stub_dispatch_cb(uint32_t index,
                                           uint64_t* args,
                                           uint64_t* xmm_args,
                                           uint64_t* xmm_return) {
    // Preserve xmm0 unless the dispatcher writes a return.
    *xmm_return = xmm_args[0];
    if (!g_area) return 0;
    size_t imports = g_area->import_stubs.size() - kProcStubCount -
                     kDxvkStubCount;
    if (index < imports + kProcStubCount) {
        if (g_area->hle_dispatch)
            return g_area->hle_dispatch(index, args, xmm_args,
                                        xmm_return);
        return 0;
    }
    if (g_area->dxvk_dispatch)
        return g_area->dxvk_dispatch(
            uint32_t(index - imports - kProcStubCount), args,
            xmm_args, xmm_return);
    return 0;
}

extern "C" uint64_t rottr_dispatch_resolve_cb(uint64_t guest_va) {
    if (!g_area) return 0;
    uint64_t host = resolve_dispatch_target(*g_area, guest_va);
    if (host) return host;
    // Coverage miss: BRK stub in the AOT code blob when mapped,
    // else the stub area's own BRK word.
    if (g_area->code_base && g_area->bundle)
        return g_area->code_base +
               uint64_t(g_area->bundle->brk_stub_word) * 4;
    return g_area->base + g_area->bytes - 4;
}

extern "C" int rottr_udiv128_cb(uint64_t hi, uint64_t lo,
                                uint64_t divisor, uint64_t* quot,
                                uint64_t* rem) {
    return udiv128(hi, lo, divisor, *quot, *rem) ? 1 : 0;
}
extern "C" int rottr_sdiv128_cb(uint64_t hi, uint64_t lo,
                                uint64_t divisor, uint64_t* quot,
                                uint64_t* rem) {
    int64_t q = 0, r = 0;
    if (!sdiv128(int64_t(hi), lo, int64_t(divisor), q, r)) return 0;
    *quot = uint64_t(q);
    *rem = uint64_t(r);
    return 1;
}

}  // namespace

uint64_t resolve_dispatch_target(StubArea& area, uint64_t guest_va) {
    if (!area.bundle) return 0;
    DispatchTable table(*area.bundle, area.code_base);
    DispatchResult result = table.resolve(guest_va);
    size_t imports = area.import_stubs.size() - kProcStubCount -
                     kDxvkStubCount;
    switch (result.kind) {
        case DispatchKind::kCode:
            return area.code_base ? table.host_address(result) : 0;
        case DispatchKind::kImport:
            return result.binding_index < imports
                       ? area.import_stubs[result.binding_index]
                       : 0;
        case DispatchKind::kProc:
            return result.binding_index < kProcStubCount
                       ? area.import_stubs[imports +
                                           result.binding_index]
                       : 0;
        case DispatchKind::kDxvk:
            return result.binding_index < kDxvkStubCount
                       ? area.import_stubs[imports + kProcStubCount +
                                           result.binding_index]
                       : 0;
        case DispatchKind::kUnresolved:
            ++area.dispatch_misses;
            area.last_dispatch_miss = guest_va;
            return 0;
    }
    return 0;
}

StubArea::~StubArea() {
#if defined(__linux__) || defined(__ANDROID__)
    if (mapping) munmap(mapping, bytes);
    if (memfd >= 0) close(memfd);
#endif
    if (g_area == this) g_area = nullptr;
}

bool bind_stub_area(StubArea& area, const Bundle& bundle,
                    size_t import_count, HleDispatchFn hle_dispatch,
                    DxvkDispatchFn dxvk_dispatch, std::string& error) {
    area.bundle = &bundle;
    area.hle_dispatch = std::move(hle_dispatch);
    area.dxvk_dispatch = std::move(dxvk_dispatch);

    std::vector<uint32_t> words;
    std::vector<size_t> stub_offsets;
    size_t total_stubs = import_count + kProcStubCount + kDxvkStubCount;
    for (size_t i = 0; i < total_stubs; ++i) {
        stub_offsets.push_back(words.size());
        std::vector<uint32_t> stub = generate_import_stub(
            uint32_t(i),
            uint64_t(uintptr_t(&rottr_stub_dispatch_cb)));
        words.insert(words.end(), stub.begin(), stub.end());
    }
    size_t dispatch_offset = words.size();
    {
        std::vector<uint32_t> stub = generate_dispatch_stub(
            uint64_t(uintptr_t(&rottr_dispatch_resolve_cb)));
        words.insert(words.end(), stub.begin(), stub.end());
    }
    size_t udiv_offset = words.size();
    {
        std::vector<uint32_t> stub = generate_div128_stub(
            false, uint64_t(uintptr_t(&rottr_udiv128_cb)));
        words.insert(words.end(), stub.begin(), stub.end());
    }
    size_t sdiv_offset = words.size();
    {
        std::vector<uint32_t> stub = generate_div128_stub(
            true, uint64_t(uintptr_t(&rottr_sdiv128_cb)));
        words.insert(words.end(), stub.begin(), stub.end());
    }
    words.push_back(arm64_brk());  // final miss trap word

#if defined(__linux__) || defined(__ANDROID__)
    size_t bytes = (words.size() * 4 + 4095) & ~size_t(4095);
    void* reserve = mmap(nullptr, bytes, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserve == MAP_FAILED) {
        error = "cannot reserve stub area address";
        return false;
    }
    int fd = -1;
#if defined(SYS_memfd_create)
    fd = int(syscall(SYS_memfd_create, "rottr-stubs", 0));
#endif
    if (fd < 0 || ftruncate(fd, off_t(bytes)) != 0 ||
        pwrite(fd, words.data(), words.size() * 4, 0) !=
            ssize_t(words.size() * 4)) {
        if (fd >= 0) close(fd);
        munmap(reserve, bytes);
        error = "cannot write stub area memfd";
        return false;
    }
    void* mapping = mmap(reserve, bytes, PROT_READ | PROT_EXEC,
                         MAP_PRIVATE | MAP_FIXED, fd, 0);
    if (mapping == MAP_FAILED) {
        close(fd);
        munmap(reserve, bytes);
        error = "cannot map stub area executable";
        return false;
    }
    area.base = uint64_t(uintptr_t(mapping));
    area.bytes = bytes;
    area.mapping = mapping;
    area.memfd = fd;
#else
    // Host tests: keep the words addressable for encoding checks via
    // a static buffer; never executed.
    static std::vector<uint32_t> host_words;
    host_words = words;
    area.base = uint64_t(uintptr_t(host_words.data()));
    area.bytes = words.size() * 4;
#endif
    area.import_stubs.clear();
    for (size_t off : stub_offsets)
        area.import_stubs.push_back(area.base + off * 4);
    area.host_stubs.dispatch_call = area.base + dispatch_offset * 4;
    area.host_stubs.dispatch_jmp = area.host_stubs.dispatch_call;
    area.host_stubs.div128_unsigned = area.base + udiv_offset * 4;
    area.host_stubs.div128_signed = area.base + sdiv_offset * 4;
    g_area = &area;
    return true;
}

}  // namespace rottr::aot
