#include "hle_runtime.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "hle_stubs.h"

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace rottr::aot {
namespace {

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

thread_local uint32_t g_last_error = 0;
std::string g_debug_string;
std::mutex g_mutex;

// In-memory registry: key path -> (value name -> bytes). Seeded with
// the DX11-forcing graphics values the launcher model writes; the
// game reads them back through RegQueryValueEx.
std::map<std::string, std::map<std::string, std::vector<uint8_t>>>&
registry() {
    static std::map<std::string,
                    std::map<std::string, std::vector<uint8_t>>> reg;
    return reg;
}
std::unordered_map<uint64_t, std::string>& open_keys() {
    static std::unordered_map<uint64_t, std::string> keys;
    return keys;
}
uint64_t next_handle() {
    static std::atomic<uint64_t> counter{0x10000};
    return counter.fetch_add(0x10);
}

std::unordered_map<uint64_t, size_t>& heap_sizes() {
    static std::unordered_map<uint64_t, size_t> sizes;
    return sizes;
}

int64_t monotonic_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}

bool write_u32(uint64_t ptr, uint32_t v) {
    if (!ptr) return false;
    std::memcpy(reinterpret_cast<void*>(uintptr_t(ptr)), &v, 4);
    return true;
}
bool write_u64(uint64_t ptr, uint64_t v) {
    if (!ptr) return false;
    std::memcpy(reinterpret_cast<void*>(uintptr_t(ptr)), &v, 8);
    return true;
}
std::string read_cstr(uint64_t ptr, bool wide) {
    if (!ptr) return {};
    std::string out;
    if (wide) {
        const uint16_t* p =
            reinterpret_cast<const uint16_t*>(uintptr_t(ptr));
        for (size_t i = 0; i < 4096 && p[i]; ++i)
            out.push_back(p[i] < 128 ? char(p[i]) : '?');
    } else {
        const char* p = reinterpret_cast<const char*>(uintptr_t(ptr));
        for (size_t i = 0; i < 4096 && p[i]; ++i) out.push_back(p[i]);
    }
    return out;
}

const std::unordered_set<std::string>& implemented_set() {
    static const std::unordered_set<std::string> set = {
        // kernel32: error / identity / time
        "getlasterror", "setlasterror", "isdebuggerpresent",
        "getcurrentprocessid", "getcurrentthreadid", "getcurrentprocess",
        "getcurrentthread", "gettickcount", "gettickcount64",
        "queryperformancefrequency", "queryperformancecounter", "sleep",
        "outputdebugstringa", "outputdebugstringw", "debugbreak",
        "getsysteminfo", "getnativesysteminfo",
        "isprocessorfeaturepresent", "getversion", "getversionexa",
        "getversionexw", "muldiv", "interlockedincrement",
        "interlockeddecrement", "interlockedexchange",
        "interlockedcompareexchange",
        // kernel32: memory
        "heapcreate", "heapdestroy", "heapalloc", "heapfree",
        "heaprealloc", "heapsize", "getprocessheap", "localalloc",
        "localfree", "globalalloc", "globalfree", "virtualalloc",
        "virtualfree", "virtualprotect", "virtualquery",
        // kernel32: modules (DX11 hook binds at GetProcAddress)
        "getmodulehandlea", "getmodulehandlew", "getmodulehandleexa",
        "getmodulehandleexw", "freelibrary", "getmodulefilenamea",
        "getmodulefilenamew",
        // advapi32 registry (in-memory)
        "regcreatekeyexa", "regcreatekeyexw", "regopenkeyexa",
        "regopenkeyexw", "regqueryvalueexa", "regqueryvalueexw",
        "regsetvalueexa", "regsetvalueexw", "regclosekey",
        "regdeletekeya", "regdeletekeyw", "regdeletevaluea",
        "regdeletevaluew",
        // user32 trivial queries
        "getactivewindow", "getforegroundwindow", "iswindow",
        "getsystemmetrics", "showcursor", "setcursor", "getcursorpos",
        "setcursorpos", "getkeystate", "getasynckeystate",
        "getkeyboardstate",
        // CRT errno
        "_errno", "__errno", "_get_errno", "_set_errno",
        "_invalid_parameter_noinfo",
    };
    return set;
}

}  // namespace

bool hle_implemented(const std::string& dll_name,
                     const std::string& symbol) {
    (void)dll_name;
    return implemented_set().count(lower(symbol)) != 0;
}

uint32_t hle_last_error() { return g_last_error; }
const std::string& hle_last_debug_string() { return g_debug_string; }
void hle_reset_state_for_tests() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_last_error = 0;
    g_debug_string.clear();
    registry().clear();
    open_keys().clear();
    heap_sizes().clear();
}

HleCallResult hle_call(const std::string& dll_name,
                       const std::string& symbol, const uint64_t args[8],
                       uint64_t& return_value) {
    return_value = 0;
    const std::string sym = lower(symbol);
    HleStub stub = resolve_hle(dll_name, symbol);
    if (stub.disposition == HleDisposition::kHonestFailure) {
        return_value = stub.return_value;
        return HleCallResult::kHonestFailure;
    }
    if (!hle_implemented(dll_name, symbol)) {
        if (stub.disposition == HleDisposition::kSkeleton) {
            return_value = stub.return_value;
            return HleCallResult::kOk;
        }
        return HleCallResult::kUnimplemented;
    }

    // ---- error / identity / time ----------------------------------
    if (sym == "getlasterror") { return_value = g_last_error; return HleCallResult::kOk; }
    if (sym == "setlasterror") { g_last_error = uint32_t(args[0]); return HleCallResult::kOk; }
    if (sym == "isdebuggerpresent") return HleCallResult::kOk;
    if (sym == "getcurrentprocessid") {
#if defined(__linux__) || defined(__ANDROID__)
        return_value = uint64_t(getpid());
#else
        return_value = 1;
#endif
        return HleCallResult::kOk;
    }
    if (sym == "getcurrentthreadid") {
        return_value = uint64_t(
            std::hash<std::thread::id>{}(std::this_thread::get_id()) &
            0x7FFFFFFF);
        if (return_value == 0) return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "getcurrentprocess") { return_value = ~uint64_t(0); return HleCallResult::kOk; }
    if (sym == "getcurrentthread") { return_value = ~uint64_t(1); return HleCallResult::kOk; }
    if (sym == "gettickcount" || sym == "gettickcount64") {
        return_value = uint64_t(monotonic_ns() / 1000000);
        return HleCallResult::kOk;
    }
    if (sym == "queryperformancefrequency") {
        return_value = write_u64(args[0], 1000000000ull) ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym == "queryperformancecounter") {
        return_value =
            write_u64(args[0], uint64_t(monotonic_ns())) ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym == "sleep") {
        if (args[0] != 0xFFFFFFFFull)
            std::this_thread::sleep_for(
                std::chrono::milliseconds(args[0]));
        return HleCallResult::kOk;
    }
    if (sym == "outputdebugstringa" || sym == "outputdebugstringw") {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_debug_string = read_cstr(args[0], sym.back() == 'w');
        return HleCallResult::kOk;
    }
    if (sym == "debugbreak") return HleCallResult::kOk;
    if (sym == "getsysteminfo" || sym == "getnativesysteminfo") {
        // SYSTEM_INFO (x64): wProcessorArchitecture=9 (AMD64),
        // dwPageSize, lpMin/Max, dwNumberOfProcessors, ...
        if (args[0]) {
            uint8_t* p = reinterpret_cast<uint8_t*>(uintptr_t(args[0]));
            std::memset(p, 0, 48);
            uint16_t arch = 9;
            std::memcpy(p, &arch, 2);
            uint32_t page = 4096;
            std::memcpy(p + 4, &page, 4);
            uint32_t cpus = std::max(1u, std::thread::hardware_concurrency());
            std::memcpy(p + 32, &cpus, 4);
            uint32_t gran = 65536;
            std::memcpy(p + 40, &gran, 4);
        }
        return HleCallResult::kOk;
    }
    if (sym == "isprocessorfeaturepresent") {
        // PF_XMMI_INSTRUCTIONS_AVAILABLE=6, PF_XMMI64=10,
        // PF_SSE3=13, PF_SSSE3=36, PF_SSE4_1=37, PF_SSE4_2=38 true;
        // AVX (39/40) false: guest is SSE2-only by census and the
        // translator has no VEX coverage, so never advertise AVX.
        switch (args[0]) {
            case 6: case 10: case 13: case 36: case 37: case 38:
                return_value = 1;
                break;
            default:
                return_value = 0;
                break;
        }
        return HleCallResult::kOk;
    }
    if (sym == "getversion") { return_value = 0x00060002; return HleCallResult::kOk; }
    if (sym == "getversionexa" || sym == "getversionexw") {
        if (args[0]) {
            uint8_t* p = reinterpret_cast<uint8_t*>(uintptr_t(args[0]));
            uint32_t size;
            std::memcpy(&size, p, 4);
            if (size >= 20) {
                uint32_t major = 10, minor = 0, build = 19045;
                std::memcpy(p + 4, &major, 4);
                std::memcpy(p + 8, &minor, 4);
                std::memcpy(p + 12, &build, 4);
                uint32_t platform = 2;  // VER_PLATFORM_WIN32_NT
                std::memcpy(p + 16, &platform, 4);
            }
            return_value = 1;
        }
        return HleCallResult::kOk;
    }
    if (sym == "muldiv") {
        int64_t n = int32_t(args[0]), m = int32_t(args[1]),
                d = int32_t(args[2]);
        return_value = d == 0 ? uint64_t(-1)
                              : uint64_t(int32_t((n * m + d / 2) / d));
        return HleCallResult::kOk;
    }
    if (sym.rfind("interlocked", 0) == 0) {
        auto* target =
            reinterpret_cast<std::atomic<int32_t>*>(uintptr_t(args[0]));
        if (!target) return HleCallResult::kOk;
        if (sym == "interlockedincrement")
            return_value = uint64_t(int64_t(target->fetch_add(1) + 1));
        else if (sym == "interlockeddecrement")
            return_value = uint64_t(int64_t(target->fetch_sub(1) - 1));
        else if (sym == "interlockedexchange")
            return_value = uint64_t(int64_t(
                target->exchange(int32_t(args[1]))));
        else {
            int32_t expected = int32_t(args[2]);
            target->compare_exchange_strong(expected, int32_t(args[1]));
            return_value = uint64_t(int64_t(expected));
        }
        return HleCallResult::kOk;
    }

    // ---- memory ----------------------------------------------------
    if (sym == "getprocessheap" || sym == "heapcreate") {
        return_value = 0x48454150;  // 'HEAP' token handle
        return HleCallResult::kOk;
    }
    if (sym == "heapdestroy") { return_value = 1; return HleCallResult::kOk; }
    if (sym == "heapalloc" || sym == "localalloc" ||
        sym == "globalalloc") {
        // HeapAlloc(heap, flags, bytes); Local/GlobalAlloc(flags, bytes)
        bool heap_form = sym == "heapalloc";
        uint64_t flags = heap_form ? args[1] : args[0];
        size_t bytes = size_t(heap_form ? args[2] : args[1]);
        void* p = std::malloc(bytes ? bytes : 1);
        if (!p) { g_last_error = 8; return HleCallResult::kOk; }
        if (flags & 0x8) std::memset(p, 0, bytes);  // HEAP_ZERO_MEMORY
        std::lock_guard<std::mutex> lock(g_mutex);
        heap_sizes()[uint64_t(uintptr_t(p))] = bytes;
        return_value = uint64_t(uintptr_t(p));
        return HleCallResult::kOk;
    }
    if (sym == "heapfree" || sym == "localfree" || sym == "globalfree") {
        uint64_t ptr = sym == "heapfree" ? args[2] : args[0];
        std::lock_guard<std::mutex> lock(g_mutex);
        heap_sizes().erase(ptr);
        std::free(reinterpret_cast<void*>(uintptr_t(ptr)));
        return_value = sym == "heapfree" ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym == "heaprealloc") {
        void* p = std::realloc(
            reinterpret_cast<void*>(uintptr_t(args[2])),
            size_t(args[3]) ? size_t(args[3]) : 1);
        if (p) {
            std::lock_guard<std::mutex> lock(g_mutex);
            heap_sizes().erase(args[2]);
            heap_sizes()[uint64_t(uintptr_t(p))] = size_t(args[3]);
            return_value = uint64_t(uintptr_t(p));
        }
        return HleCallResult::kOk;
    }
    if (sym == "heapsize") {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = heap_sizes().find(args[2]);
        return_value = it == heap_sizes().end() ? ~uint64_t(0)
                                                : it->second;
        return HleCallResult::kOk;
    }
    if (sym == "virtualalloc") {
        // VirtualAlloc(addr, size, type, protect): commit/reserve via
        // mmap RW; protect is advisory in the guest mapping model.
        size_t bytes = size_t(args[1]);
        if (bytes == 0) { g_last_error = 87; return HleCallResult::kOk; }
        bytes = (bytes + 4095) & ~size_t(4095);
#if defined(__linux__) || defined(__ANDROID__)
        void* p = mmap(reinterpret_cast<void*>(uintptr_t(args[0])),
                       bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS |
                           (args[0] ? MAP_FIXED_NOREPLACE : 0),
                       -1, 0);
        if (p == MAP_FAILED) { g_last_error = 8; return HleCallResult::kOk; }
        std::lock_guard<std::mutex> lock(g_mutex);
        heap_sizes()[uint64_t(uintptr_t(p))] = bytes;
        return_value = uint64_t(uintptr_t(p));
#else
        return_value = 0;
#endif
        return HleCallResult::kOk;
    }
    if (sym == "virtualfree") {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = heap_sizes().find(args[0]);
        size_t bytes = it == heap_sizes().end() ? size_t(args[1])
                                                : it->second;
        heap_sizes().erase(args[0]);
#if defined(__linux__) || defined(__ANDROID__)
        return_value =
            munmap(reinterpret_cast<void*>(uintptr_t(args[0])),
                   (bytes + 4095) & ~size_t(4095)) == 0 ? 1 : 0;
#else
        return_value = 0;
#endif
        return HleCallResult::kOk;
    }
    if (sym == "virtualprotect") {
        // Guest pages stay RW in the mapping model; report success
        // and previous protection PAGE_READWRITE (0x04).
        write_u32(args[3], 0x04);
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "virtualquery") {
        if (args[2] >= 48 && args[1]) {
            uint8_t* p = reinterpret_cast<uint8_t*>(uintptr_t(args[1]));
            std::memset(p, 0, 48);
            uint64_t base = args[0] & ~uint64_t(4095);
            std::memcpy(p, &base, 8);            // BaseAddress
            std::memcpy(p + 16, &base, 8);       // AllocationBase
            uint32_t protect = 0x04, state = 0x1000, type = 0x20000;
            std::memcpy(p + 32, &protect, 4);
            uint64_t region = 4096;
            std::memcpy(p + 24, &region, 8);
            std::memcpy(p + 36, &state, 4);
            std::memcpy(p + 40, &protect, 4);
            std::memcpy(p + 44, &type, 4);
            return_value = 48;
        }
        return HleCallResult::kOk;
    }

    // ---- modules ---------------------------------------------------
    if (sym.rfind("getmodulehandle", 0) == 0) {
        std::string name = read_cstr(args[0], sym.back() == 'w');
        std::string ln = lower(name);
        if (name.empty() || ln == "rottr.exe") {
            return_value = 0x140000000ull;  // guest image base token
        } else if (ln.find("d3d11") != std::string::npos ||
                   ln.find("dxgi") != std::string::npos) {
            return_value = 0xD3110000ull;  // DXVK bridge module token
        } else {
            g_last_error = 126;  // ERROR_MOD_NOT_FOUND
            return_value = 0;
        }
        return HleCallResult::kOk;
    }
    if (sym == "freelibrary") { return_value = 1; return HleCallResult::kOk; }
    if (sym == "getmodulefilenamea" || sym == "getmodulefilenamew") {
        const char* path = "C:\\ROTTR\\ROTTR.exe";
        bool wide = sym.back() == 'w';
        size_t cap = size_t(args[2]);
        size_t len = std::strlen(path);
        if (args[1] && cap > len) {
            if (wide) {
                uint16_t* p =
                    reinterpret_cast<uint16_t*>(uintptr_t(args[1]));
                for (size_t i = 0; i <= len; ++i) p[i] = uint16_t(path[i]);
            } else {
                std::memcpy(reinterpret_cast<void*>(uintptr_t(args[1])),
                            path, len + 1);
            }
            return_value = len;
        }
        return HleCallResult::kOk;
    }

    // ---- registry (in-memory) --------------------------------------
    if (sym.rfind("reg", 0) == 0) {
        std::lock_guard<std::mutex> lock(g_mutex);
        bool wide = sym.back() == 'w';
        if (sym.rfind("regcreatekeyex", 0) == 0 ||
            sym.rfind("regopenkeyex", 0) == 0) {
            bool create = sym.rfind("regcreatekeyex", 0) == 0;
            std::string sub = read_cstr(args[1], wide);
            std::string path = std::to_string(args[0]) + "\\" + lower(sub);
            auto& reg = registry();
            if (!create && reg.find(path) == reg.end()) {
                return_value = 2;  // ERROR_FILE_NOT_FOUND
                return HleCallResult::kOk;
            }
            reg[path];
            uint64_t handle = next_handle();
            open_keys()[handle] = path;
            uint64_t out = create ? args[7] : args[4];
            write_u64(out, handle);
            return_value = 0;  // ERROR_SUCCESS
            return HleCallResult::kOk;
        }
        if (sym == "regclosekey") {
            open_keys().erase(args[0]);
            return_value = 0;
            return HleCallResult::kOk;
        }
        auto kit = open_keys().find(args[0]);
        if (kit == open_keys().end()) {
            return_value = 6;  // ERROR_INVALID_HANDLE
            return HleCallResult::kOk;
        }
        auto& values = registry()[kit->second];
        if (sym.rfind("regqueryvalueex", 0) == 0) {
            std::string name = lower(read_cstr(args[1], wide));
            auto vit = values.find(name);
            if (vit == values.end()) {
                return_value = 2;
                return HleCallResult::kOk;
            }
            write_u32(args[3], 3);  // REG_BINARY-ish; type stored loosely
            uint32_t cap = 0;
            if (args[5])
                std::memcpy(&cap,
                            reinterpret_cast<void*>(uintptr_t(args[5])), 4);
            if (args[4] && cap >= vit->second.size()) {
                std::memcpy(reinterpret_cast<void*>(uintptr_t(args[4])),
                            vit->second.data(), vit->second.size());
            }
            write_u32(args[5], uint32_t(vit->second.size()));
            return_value = 0;
            return HleCallResult::kOk;
        }
        if (sym.rfind("regsetvalueex", 0) == 0) {
            std::string name = lower(read_cstr(args[1], wide));
            const uint8_t* data =
                reinterpret_cast<const uint8_t*>(uintptr_t(args[4]));
            size_t bytes = size_t(args[5]);
            values[name].assign(data, data + bytes);
            return_value = 0;
            return HleCallResult::kOk;
        }
        if (sym.rfind("regdeletevalue", 0) == 0) {
            std::string name = lower(read_cstr(args[1], wide));
            return_value = values.erase(name) ? 0 : 2;
            return HleCallResult::kOk;
        }
        if (sym.rfind("regdeletekey", 0) == 0) {
            return_value = 0;
            return HleCallResult::kOk;
        }
        return HleCallResult::kUnimplemented;
    }

    // ---- user32 trivial --------------------------------------------
    if (sym == "getactivewindow" || sym == "getforegroundwindow" ||
        sym == "iswindow" || sym == "setcursor") {
        return HleCallResult::kOk;
    }
    if (sym == "getsystemmetrics") {
        // SM_CXSCREEN=0, SM_CYSCREEN=1: report 1920x1080 panel model;
        // launcher resolution selection overrides render size.
        return_value = args[0] == 0 ? 1920 : args[0] == 1 ? 1080 : 0;
        return HleCallResult::kOk;
    }
    if (sym == "showcursor") { return_value = 0; return HleCallResult::kOk; }
    if (sym == "getcursorpos" || sym == "setcursorpos") {
        if (sym == "getcursorpos" && args[0]) {
            write_u32(args[0], 0);
            write_u32(args[0] + 4, 0);
        }
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "getkeystate" || sym == "getasynckeystate") {
        return HleCallResult::kOk;  // no keys down in skeleton state
    }
    if (sym == "getkeyboardstate") {
        if (args[0])
            std::memset(reinterpret_cast<void*>(uintptr_t(args[0])), 0,
                        256);
        return_value = 1;
        return HleCallResult::kOk;
    }

    // ---- CRT errno ---------------------------------------------------
    if (sym == "_errno" || sym == "__errno") {
        static thread_local int errno_storage = 0;
        return_value = uint64_t(uintptr_t(&errno_storage));
        return HleCallResult::kOk;
    }
    if (sym == "_get_errno") {
        return_value = write_u32(args[0], 0) ? 0 : 22;
        return HleCallResult::kOk;
    }
    if (sym == "_set_errno" || sym == "_invalid_parameter_noinfo") {
        return HleCallResult::kOk;
    }

    return HleCallResult::kUnimplemented;
}

}  // namespace rottr::aot
