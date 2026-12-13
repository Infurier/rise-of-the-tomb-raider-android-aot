#include "hle_stubs.h"

#include "hle_extra.h"
#include "hle_runtime.h"

#include <algorithm>
#include <cctype>
#include <unordered_map>
#include <unordered_set>

namespace rottr::aot {
namespace {

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

// Skeleton bindings with trivially correct semantics. Return values
// follow each API's documented contract (0 = FALSE/NULL unless the
// API defines otherwise).
const std::unordered_map<std::string, uint64_t>& skeleton_table() {
    static const std::unordered_map<std::string, uint64_t> table = {
        // kernel32 identity / diagnostics
        {"isdebuggerpresent", 0},          // FALSE: no debugger attached
        {"getcurrentprocessid", 1},
        {"getcurrentthreadid", 1},
        {"getlasterror", 0},               // ERROR_SUCCESS (store lands later)
        {"setlasterror", 0},               // void
        {"outputdebugstringa", 0},         // void; routed to log later
        {"outputdebugstringw", 0},
        {"debugbreak", 0},                 // void; no debugger to break into
        {"gettickcount", 0},               // monotonic clock lands with HLE
        {"gettickcount64", 0},
        {"queryperformancefrequency", 1},  // TRUE; frequency via out-param
        {"queryperformancecounter", 1},    // TRUE; value via out-param
        {"sleep", 0},                      // void; real sleep with threads HLE
        {"getmodulehandlea", 0},           // NULL until module table lands
        {"getmodulehandlew", 0},
        {"getmodulehandleexa", 0},
        {"getmodulehandleexw", 0},
        {"getprocaddress", 0},             // NULL: DX11 hook binds d3d11 here
        {"loadlibrarya", 0},
        {"loadlibraryw", 0},
        {"loadlibraryexa", 0},
        {"loadlibraryexw", 0},
        {"freelibrary", 1},                // TRUE
        {"getsysteminfo", 0},              // void; struct fill with kernel HLE
        {"getnativesysteminfo", 0},
        {"isprocessorfeaturepresent", 0},  // FALSE: SSE2-only guest (census)
        {"getversion", 0x00060002},        // Windows 6.2-ish, documented form
        // CRT trivialities
        {"_errno", 0},
        {"__errno", 0},
        {"_get_errno", 0},
        {"_set_errno", 0},
        {"_invalid_parameter_noinfo", 0},
        {"_invalid_parameter_noinfo_noreturn", 0},
        // user32: no window yet, honest NULL/FALSE
        {"getactivewindow", 0},
        {"getforegroundwindow", 0},
        {"iswindow", 0},
        {"getsystemmetrics", 0},
        {"showcursor", 0},
        {"setcursor", 0},
        {"getcursorpos", 0},
        // advapi32 registry: no registry yet, ERROR_FILE_NOT_FOUND-ish
        // failure is the documented "key absent" path games handle.
        {"regopenkeyexa", 2},
        {"regopenkeyexw", 2},
        {"regqueryvalueexa", 2},
        {"regqueryvalueexw", 2},
        {"regclosekey", 0},
    };
    return table;
}

bool is_offline_dll(const std::string& dll_lower) {
    return dll_lower.rfind("steam_api", 0) == 0 ||
           dll_lower.rfind("eos", 0) == 0 ||
           dll_lower == "openvr_api.dll" ||
           dll_lower == "stream_engine.dll";  // Tobii eye tracking
}

}  // namespace

HleStub resolve_hle(const std::string& dll_name,
                    const std::string& symbol) {
    HleStub stub;
    stub.route = hle_route(dll_name);
    const std::string dll = lower(dll_name);
    // DX12 is never bound (DX11 forced); a D3D12 resolve is a miss.
    if (is_dx12_entry_point(symbol)) return stub;
    if (is_dx11_entry_point(symbol)) {
        // Bound to the Vulkan translation layer at the dynamic-load
        // boundary; until that layer lands it is unimplemented, not
        // fake success.
        return stub;
    }
    if (hle_implemented(dll_name, symbol)) {
        stub.disposition = HleDisposition::kImplemented;
        return stub;
    }
    if (is_offline_dll(dll)) {
        stub.disposition = HleDisposition::kHonestFailure;
        stub.return_value = 0;  // NULL/FALSE per Steam/EOS init contract
        return stub;
    }
    auto it = skeleton_table().find(lower(symbol));
    if (it != skeleton_table().end()) {
        stub.disposition = HleDisposition::kSkeleton;
        stub.return_value = it->second;
    }
    return stub;
}

const char* hle_disposition_name(HleDisposition d) {
    switch (d) {
        case HleDisposition::kImplemented: return "implemented";
        case HleDisposition::kSkeleton: return "skeleton";
        case HleDisposition::kHonestFailure: return "honest failure";
        case HleDisposition::kUnimplemented: return "UNIMPLEMENTED";
    }
    return "UNIMPLEMENTED";
}

HleCoverage hle_coverage(const PeImage& image) {
    HleCoverage cov;
    for (const ImportDll& dll : image.imports) {
        for (const ImportFunction& fn : dll.symbols) {
            ++cov.total;
            std::string name = fn.name;
            if (name.empty()) {
                ++cov.ordinal_imports;
                // WS2_32 ordinal imports resolve to real names.
                if (const char* mapped = ws2_ordinal_name(fn.ordinal))
                    name = mapped;
                else {
                    ++cov.unimplemented;
                    continue;
                }
            }
            switch (resolve_hle(dll.name, name).disposition) {
                case HleDisposition::kImplemented:
                    ++cov.implemented;
                    break;
                case HleDisposition::kSkeleton: ++cov.skeleton; break;
                case HleDisposition::kHonestFailure:
                    ++cov.honest_failure;
                    break;
                case HleDisposition::kUnimplemented:
                    ++cov.unimplemented;
                    break;
            }
        }
    }
    return cov;
}

}  // namespace rottr::aot
