#include "hle_runtime.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "bundle.h"
#include "hle_crt.h"
#include "hle_extra.h"
#include "hle_remaining.h"
#include "hle_stubs.h"

#if defined(__linux__) || defined(__ANDROID__)
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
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


// ---- files / threads / window state ------------------------------
struct FileState {
    int fd = -1;
    std::string host_path;
    bool is_dir = false;
};
struct FindState {
    std::vector<std::pair<std::string, uint64_t>> entries;  // name,size
    std::vector<bool> dirs;
    size_t index = 0;
};
struct SyncState {
    enum Kind { kEvent, kMutex, kSemaphore, kThread } kind = kEvent;
    std::mutex m;
    std::condition_variable cv;
    bool signaled = false;   // event
    bool manual_reset = false;
    int count = 0;           // semaphore / mutex recursion
    int max_count = 0;
    std::thread::id owner{};
    bool finished = false;   // thread
    uint32_t exit_code = 0;
    int suspend_count = 0;
    int priority = 0;
    uint64_t affinity = ~uint64_t(0);
};
struct MappingState {
    int fd = -1;
    uint64_t size = 0;
};
struct WindowState {
    std::string class_name;
    std::string title;
    uint64_t wndproc = 0;
    int x = 0, y = 0, w = 0, h = 0;
    bool visible = false;
    std::map<int64_t, uint64_t> longs;
};
struct QueuedMessage {
    uint64_t hwnd = 0;
    uint32_t message = 0;
    uint64_t wparam = 0, lparam = 0;
};
struct TimerState {
    uint64_t hwnd = 0;
    uint64_t id = 0;
    uint32_t interval_ms = 0;
    int64_t next_ns = 0;
    uint64_t proc = 0;
};

std::mutex g_state_mutex;
std::condition_variable g_message_cv;
std::string g_game_root;
std::string g_current_dir = "C:\\ROTTR";
int g_screen_w = 1920, g_screen_h = 1080;
uint8_t g_key_state[256] = {};
int g_mouse_x = 0, g_mouse_y = 0;
uint64_t g_capture_hwnd = 0;
std::unordered_map<uint64_t, std::shared_ptr<FileState>> g_files;
std::unordered_map<uint64_t, std::shared_ptr<FindState>> g_finds;
std::unordered_map<uint64_t, std::shared_ptr<SyncState>> g_syncs;
std::unordered_map<std::string, uint64_t> g_named_syncs;
std::unordered_map<uint64_t, std::shared_ptr<MappingState>> g_mappings;
std::unordered_map<void*, size_t> g_views;
std::unordered_map<uint64_t, WindowState> g_windows;
std::unordered_map<std::string, uint64_t> g_classes;  // name -> wndproc
std::deque<QueuedMessage> g_messages;
std::vector<TimerState> g_timers;
std::unordered_map<uint64_t, std::string> g_modules;  // token -> dll
std::vector<std::pair<std::string, std::string>> g_procs;
HleThreadRunner g_thread_runner;
HleWndProcRunner g_wndproc_runner;

struct CritSec {
    std::recursive_mutex m;
    std::thread::id owner{};
    int count = 0;
};
std::unordered_map<uint64_t, std::shared_ptr<CritSec>>& crit_secs() {
    static std::unordered_map<uint64_t, std::shared_ptr<CritSec>> map;
    return map;
}
std::shared_ptr<CritSec> crit_sec(uint64_t ptr, bool create) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    auto it = crit_secs().find(ptr);
    if (it != crit_secs().end()) return it->second;
    if (!create) return nullptr;
    auto cs = std::make_shared<CritSec>();
    crit_secs()[ptr] = cs;
    return cs;
}

// TLS slots: slot -> (thread hash -> value)
std::vector<std::unordered_map<size_t, uint64_t>>& tls_slots() {
    static std::vector<std::unordered_map<size_t, uint64_t>> slots;
    return slots;
}
size_t thread_hash() {
    return std::hash<std::thread::id>{}(std::this_thread::get_id());
}

std::string guest_basename(const std::string& path) {
    size_t pos = path.find_last_of("\\/");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

// Map a guest Windows path under the game root. Returns empty on
// escape attempts (.. past root) or when no root is configured and
// the path is not already a host path.
std::string guest_to_host(const std::string& guest_path,
                          bool for_create = false) {
    std::string p = guest_path;
    for (char& c : p)
        if (c == '\\') c = '/';
    bool absolute = false;
    if (p.size() >= 2 && p[1] == ':') {
        p = p.substr(2);
        absolute = true;
    }
    if (!p.empty() && p[0] == '/') absolute = true;
    if (!absolute) {
        std::string cur = g_current_dir;
        for (char& c : cur)
            if (c == '\\') c = '/';
        if (cur.size() >= 2 && cur[1] == ':') cur = cur.substr(2);
        p = cur + "/" + p;
    }
    // Normalise components, rejecting escape past the root. The
    // first component is the install folder name (ROTTR) and maps
    // to the root itself.
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < p.size()) {
        size_t j = p.find('/', i);
        std::string part = p.substr(i, j == std::string::npos
                                           ? std::string::npos
                                           : j - i);
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    if (!parts.empty() && lower(parts[0]) == "rottr")
        parts.erase(parts.begin());
    if (g_game_root.empty()) return {};
    std::string host = g_game_root;
    for (size_t k = 0; k < parts.size(); ++k) {
        std::string candidate = host + "/" + parts[k];
#if defined(__linux__) || defined(__ANDROID__)
        struct stat st {};
        if (::stat(candidate.c_str(), &st) != 0 &&
            !(for_create && k + 1 == parts.size())) {
            // Case-insensitive component fallback (Windows semantics).
            DIR* dir = opendir(host.c_str());
            bool found = false;
            if (dir) {
                while (dirent* e = readdir(dir)) {
                    if (lower(e->d_name) == lower(parts[k])) {
                        candidate = host + "/" + e->d_name;
                        found = true;
                        break;
                    }
                }
                closedir(dir);
            }
            if (!found && !for_create) {
                // Keep the literal path so the caller reports
                // ERROR_FILE_NOT_FOUND for the right name.
            }
        }
#endif
        host = candidate;
    }
    return host;
}

bool wildcard_match(const std::string& pattern, const std::string& name) {
    std::string p = lower(pattern), n = lower(name);
    size_t pi = 0, ni = 0, star = std::string::npos, mark = 0;
    while (ni < n.size()) {
        if (pi < p.size() && (p[pi] == '?' || p[pi] == n[ni])) {
            ++pi; ++ni;
        } else if (pi < p.size() && p[pi] == '*') {
            star = pi++;
            mark = ni;
        } else if (star != std::string::npos) {
            pi = star + 1;
            ni = ++mark;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*') ++pi;
    return pi == p.size();
}

void fill_find_data(uint64_t ptr, bool wide, const std::string& name,
                    uint64_t size, bool is_dir) {
    if (!ptr) return;
    uint8_t* p = reinterpret_cast<uint8_t*>(uintptr_t(ptr));
    std::memset(p, 0, wide ? 592 : 320);
    uint32_t attrs = is_dir ? 0x10 : 0x80;
    std::memcpy(p, &attrs, 4);
    uint32_t hi = uint32_t(size >> 32), lo = uint32_t(size);
    std::memcpy(p + 28, &hi, 4);
    std::memcpy(p + 32, &lo, 4);
    if (wide) {
        uint16_t* dst = reinterpret_cast<uint16_t*>(p + 44);
        size_t n = std::min<size_t>(name.size(), 259);
        for (size_t i = 0; i < n; ++i) dst[i] = uint16_t(name[i]);
        dst[n] = 0;
    } else {
        std::memcpy(p + 44, name.c_str(),
                    std::min<size_t>(name.size(), 259));
    }
}

void queue_message_locked(uint64_t hwnd, uint32_t message,
                          uint64_t wparam, uint64_t lparam) {
    g_messages.push_back({hwnd, message, wparam, lparam});
    g_message_cv.notify_all();
}

void fire_due_timers_locked() {
    int64_t now = monotonic_ns();
    for (TimerState& t : g_timers) {
        if (now >= t.next_ns) {
            queue_message_locked(t.hwnd, 0x0113 /*WM_TIMER*/, t.id,
                                 t.proc);
            t.next_ns = now + int64_t(t.interval_ms) * 1000000;
        }
    }
}

bool fill_msg(uint64_t ptr, const QueuedMessage& m) {
    if (!ptr) return false;
    uint8_t* p = reinterpret_cast<uint8_t*>(uintptr_t(ptr));
    std::memset(p, 0, 48);
    std::memcpy(p, &m.hwnd, 8);
    std::memcpy(p + 8, &m.message, 4);
    std::memcpy(p + 16, &m.wparam, 8);
    std::memcpy(p + 24, &m.lparam, 8);
    uint32_t time = uint32_t(monotonic_ns() / 1000000);
    std::memcpy(p + 32, &time, 4);
    std::memcpy(p + 36, &g_mouse_x, 4);
    std::memcpy(p + 40, &g_mouse_y, 4);
    return true;
}

uint64_t module_token_for(const std::string& dll_lower) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    for (const auto& [token, name] : g_modules)
        if (name == dll_lower) return token;
    uint64_t token = next_handle() | 0x4D4F440000000000ull;  // "MOD"
    g_modules[token] = dll_lower;
    return token;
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
        // kernel32: files
        "createfilea", "createfilew", "readfile", "writefile",
        "closehandle", "getfilesize", "getfilesizeex",
        "setfilepointer", "setfilepointerex", "getfileattributesa",
        "getfileattributesw", "findfirstfilea", "findfirstfilew",
        "findnextfilea", "findnextfilew", "findclose",
        "createdirectorya", "createdirectoryw", "deletefilea",
        "deletefilew", "removedirectorya", "removedirectoryw",
        "movefilea", "movefilew", "copyfilea", "copyfilew",
        "getcurrentdirectorya", "getcurrentdirectoryw",
        "setcurrentdirectorya", "setcurrentdirectoryw",
        "gettemppatha", "gettemppathw", "flushfilebuffers",
        "createfilemappinga", "createfilemappingw", "mapviewoffile",
        "unmapviewoffile", "getfiletype", "setendoffile",
        // kernel32: threads / sync / TLS
        "createthread", "createeventa", "createeventw", "setevent",
        "resetevent", "pulseevent", "createmutexa", "createmutexw",
        "releasemutex", "createsemaphorea", "createsemaphorew",
        "releasesemaphore", "waitforsingleobject",
        "waitforsingleobjectex", "waitformultipleobjects",
        "waitformultipleobjectsex", "initializecriticalsection",
        "initializecriticalsectionandspincount",
        "entercriticalsection", "leavecriticalsection",
        "tryentercriticalsection", "deletecriticalsection",
        "setcriticalsectionspincount", "tlsalloc", "tlsfree",
        "tlsgetvalue", "tlssetvalue", "getexitcodethread",
        "suspendthread", "resumethread", "setthreadpriority",
        "getthreadpriority", "setthreadaffinitymask", "sleepex",
        "switchtothread", "loadlibrarya", "loadlibraryw",
        "loadlibraryexa", "loadlibraryexw", "getprocaddress",
        // user32: window / message / input
        "registerclassa", "registerclassw", "registerclassexa",
        "registerclassexw", "createwindowexa", "createwindowexw",
        "defwindowproca", "defwindowprocw", "showwindow",
        "updatewindow", "destroywindow", "getclientrect",
        "getwindowrect", "adjustwindowrect", "adjustwindowrectex",
        "setwindowtexta", "setwindowtextw", "getwindowtexta",
        "getwindowtextw", "setwindowpos", "movewindow",
        "getwindowlongptra", "getwindowlongptrw",
        "setwindowlongptra", "setwindowlongptrw",
        "peekmessagea", "peekmessagew", "getmessagea", "getmessagew",
        "postmessagea", "postmessagew", "postthreadmessagea",
        "postthreadmessagew", "sendmessagea", "sendmessagew",
        "translatemessage", "dispatchmessagea", "dispatchmessagew",
        "settimer", "killtimer", "registerrawinputdevices",
        "getrawinputdata", "getrawinputdevicelist", "loadcursora",
        "loadcursorw", "loadicona", "loadiconw", "messageboxa",
        "messageboxw", "setcapture", "releasecapture", "getcapture",
        "clipcursor", "getclipcursor", "postquitmessage",
        // runtime-integrated remaining imports (sync/file/registry
        // state lives in this file)
        "createeventexw", "createsemaphoreexw", "openeventw",
        "openeventa", "createwaitabletimera", "setwaitabletimer",
        "findfirstfileexa", "findfirstfileexw",
        "getfileattributesexa", "getfileattributesexw", "getfiletime",
        "openfile", "initializecriticalsectionex", "regenumkeya",
        "regopenkeya",
    };
    return set;
}

}  // namespace

bool hle_implemented(const std::string& dll_name,
                     const std::string& symbol) {
    return implemented_set().count(lower(symbol)) != 0 ||
           hle_extra_implemented(dll_name, symbol) ||
           hle_crt_implemented(dll_name, symbol) ||
           hle_remaining_implemented(dll_name, symbol);
}

uint32_t hle_last_error() { return g_last_error; }
const std::string& hle_last_debug_string() { return g_debug_string; }
void hle_set_game_root(const std::string& host_dir) {
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_game_root = host_dir;
    }
    hle_crt_set_game_root(host_dir);
}
void hle_set_screen_size(int width, int height) {
    g_screen_w = width;
    g_screen_h = height;
}
void hle_set_key_state(int virtual_key, bool down) {
    if (virtual_key < 0 || virtual_key > 255) return;
    g_key_state[virtual_key] =
        down ? uint8_t(g_key_state[virtual_key] | 0x80)
             : uint8_t(g_key_state[virtual_key] & 0x01);
    if (down) g_key_state[virtual_key] ^= 0x01;
}
void hle_set_mouse_pos(int x, int y) {
    g_mouse_x = x;
    g_mouse_y = y;
}
void hle_queue_message(uint64_t hwnd, uint32_t message, uint64_t wparam,
                       uint64_t lparam) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    queue_message_locked(hwnd, message, wparam, lparam);
}
void hle_set_thread_runner(HleThreadRunner runner) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_thread_runner = std::move(runner);
}
void hle_set_wndproc_runner(HleWndProcRunner runner) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_wndproc_runner = std::move(runner);
}
bool hle_proc_binding(uint64_t token, std::string& dll,
                      std::string& symbol) {
    if ((token & ~kThunkIndexMask) != kProcThunkBase) return false;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    size_t idx = size_t(token & kThunkIndexMask);
    if (idx >= g_procs.size()) return false;
    dll = g_procs[idx].first;
    symbol = g_procs[idx].second;
    return true;
}
size_t hle_window_count() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_windows.size();
}
std::vector<uint64_t> hle_window_handles() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    std::vector<uint64_t> out;
    for (auto& [hwnd, win] : g_windows) out.push_back(hwnd);
    return out;
}
std::string hle_game_root() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_game_root;
}
int hle_screen_width() { return g_screen_w; }
int hle_screen_height() { return g_screen_h; }
void hle_mouse_pos(int& x, int& y) { x = g_mouse_x; y = g_mouse_y; }
void hle_set_last_error(uint32_t error) { g_last_error = error; }
void hle_set_debug_string(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_debug_string = text;
}

void hle_reset_state_for_tests() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_last_error = 0;
        g_debug_string.clear();
        registry().clear();
        open_keys().clear();
        heap_sizes().clear();
    }
    std::lock_guard<std::mutex> lock(g_state_mutex);
#if defined(__linux__) || defined(__ANDROID__)
    for (auto& [handle, f] : g_files)
        if (f->fd >= 0) close(f->fd);
    for (auto& [ptr, size] : g_views) munmap(ptr, size);
#endif
    g_files.clear();
    g_finds.clear();
    g_syncs.clear();
    g_named_syncs.clear();
    g_mappings.clear();
    g_views.clear();
    g_windows.clear();
    g_classes.clear();
    g_messages.clear();
    g_timers.clear();
    g_modules.clear();
    g_procs.clear();
    crit_secs().clear();
    tls_slots().clear();
    std::memset(g_key_state, 0, sizeof(g_key_state));
    g_capture_hwnd = 0;
}

HleCallResult hle_call(const std::string& dll_name,
                       const std::string& symbol, const uint64_t args[12],
                       uint64_t& return_value) {
    uint64_t xmm_args[4] = {};
    uint64_t xmm_return = 0;
    return hle_call_fp(dll_name, symbol, args, xmm_args,
                       return_value, xmm_return);
}

HleCallResult hle_call_fp(const std::string& dll_name,
                          const std::string& symbol,
                          const uint64_t args[12],
                          const uint64_t xmm_args[4],
                          uint64_t& return_value,
                          uint64_t& xmm_return) {
    return_value = 0;
    const std::string sym = lower(symbol);
    HleStub stub = resolve_hle(dll_name, symbol);
    if (stub.disposition == HleDisposition::kHonestFailure) {
        return_value = stub.return_value;
        return HleCallResult::kHonestFailure;
    }
    if (hle_crt_implemented(dll_name, symbol)) {
        return hle_crt_call_fp(dll_name, symbol, args, xmm_args,
                               return_value, xmm_return);
    }
    if (hle_extra_implemented(dll_name, symbol)) {
        return hle_extra_call(dll_name, symbol, args, return_value);
    }
    if (hle_remaining_implemented(dll_name, symbol)) {
        return hle_remaining_call(dll_name, symbol, args,
                                  return_value);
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
        } else if (hle_route(ln) != HleRoute::kUnknown) {
            return_value = module_token_for(ln);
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
        if (sym == "regopenkeya") {
            std::string sub = read_cstr(args[1], false);
            std::string path =
                std::to_string(args[0]) + "\\" + lower(sub);
            if (registry().find(path) == registry().end()) {
                return_value = 2;
                return HleCallResult::kOk;
            }
            uint64_t handle = next_handle();
            open_keys()[handle] = path;
            write_u64(args[2], handle);
            return_value = 0;
            return HleCallResult::kOk;
        }
        if (sym == "regenumkeya") {
            auto kit2 = open_keys().find(args[0]);
            if (kit2 == open_keys().end()) {
                return_value = 6;
                return HleCallResult::kOk;
            }
            std::string prefix = kit2->second + "\\";
            std::vector<std::string> subkeys;
            for (auto& [path, vals] : registry()) {
                (void)vals;
                if (path.rfind(prefix, 0) == 0) {
                    std::string rest = path.substr(prefix.size());
                    if (rest.find('\\') == std::string::npos)
                        subkeys.push_back(rest);
                }
            }
            if (args[1] >= subkeys.size()) {
                return_value = 259;  // ERROR_NO_MORE_ITEMS
                return HleCallResult::kOk;
            }
            const std::string& name = subkeys[size_t(args[1])];
            uint32_t cap = 0;
            if (args[3])
                std::memcpy(&cap, reinterpret_cast<void*>(
                                      uintptr_t(args[3])), 4);
            if (args[2] && cap > name.size()) {
                std::memcpy(reinterpret_cast<void*>(uintptr_t(args[2])),
                            name.c_str(), name.size() + 1);
                write_u32(args[3], uint32_t(name.size()));
                return_value = 0;
            } else {
                write_u32(args[3], uint32_t(name.size() + 1));
                return_value = 234;  // ERROR_MORE_DATA
            }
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
    if (sym == "getactivewindow" || sym == "getforegroundwindow") {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (!g_windows.empty()) return_value = g_windows.begin()->first;
        return HleCallResult::kOk;
    }
    if (sym == "iswindow") {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        return_value = g_windows.count(args[0]) ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym == "setcursor") {
        return_value = 0xC0FFEEull;
        return HleCallResult::kOk;
    }
    if (sym == "getsystemmetrics") {
        // SM_CXSCREEN=0, SM_CYSCREEN=1 from the launcher panel model;
        // SM_CMONITORS=80.
        return_value = args[0] == 0    ? uint64_t(g_screen_w)
                       : args[0] == 1  ? uint64_t(g_screen_h)
                       : args[0] == 80 ? 1
                                       : 0;
        return HleCallResult::kOk;
    }
    if (sym == "showcursor") { return_value = 0; return HleCallResult::kOk; }
    if (sym == "getcursorpos" || sym == "setcursorpos") {
        if (sym == "getcursorpos" && args[0]) {
            write_u32(args[0], uint32_t(g_mouse_x));
            write_u32(args[0] + 4, uint32_t(g_mouse_y));
        }
        if (sym == "setcursorpos") {
            g_mouse_x = int32_t(args[0]);
            g_mouse_y = int32_t(args[1]);
        }
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "getkeystate" || sym == "getasynckeystate") {
        int vk = int32_t(args[0]) & 0xFF;
        uint8_t state = g_key_state[vk];
        return_value = uint64_t(uint16_t(
            (state & 0x80 ? 0x8000 : 0) | (state & 0x01)));
        return HleCallResult::kOk;
    }
    if (sym == "getkeyboardstate") {
        if (args[0])
            std::memcpy(reinterpret_cast<void*>(uintptr_t(args[0])),
                        g_key_state, 256);
        return_value = 1;
        return HleCallResult::kOk;
    }

    // ---- files -----------------------------------------------------
#if defined(__linux__) || defined(__ANDROID__)
    if (sym == "createfilea" || sym == "createfilew") {
        bool wide = sym.back() == 'w';
        std::string guest = read_cstr(args[0], wide);
        uint32_t access = uint32_t(args[1]);
        uint32_t disposition = uint32_t(args[4]);
        uint32_t flags = uint32_t(args[5]);
        bool want_write = access & 0x40000000u;
        bool want_read = access & 0x80000000u;
        int oflags = want_write && want_read ? O_RDWR
                     : want_write            ? O_WRONLY
                                             : O_RDONLY;
        switch (disposition) {
            case 1: oflags |= O_CREAT | O_EXCL; break;   // CREATE_NEW
            case 2: oflags |= O_CREAT | O_TRUNC; break;  // CREATE_ALWAYS
            case 4: oflags |= O_CREAT; break;            // OPEN_ALWAYS
            case 5: oflags |= O_TRUNC; break;            // TRUNCATE_EXISTING
            default: break;                              // OPEN_EXISTING
        }
        if (flags & 0x02000000u) oflags |= O_DIRECTORY;
        std::string host = guest_to_host(guest, want_write);
        int fd = host.empty() ? -1 : open(host.c_str(), oflags, 0644);
        if (fd < 0) {
            g_last_error = errno == EEXIST ? 80 : 2;
            return_value = ~uint64_t(0);  // INVALID_HANDLE_VALUE
            return HleCallResult::kOk;
        }
        auto state = std::make_shared<FileState>();
        state->fd = fd;
        state->host_path = host;
        struct stat st {};
        state->is_dir = fstat(fd, &st) == 0 && S_ISDIR(st.st_mode);
        uint64_t handle = next_handle();
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_files[handle] = state;
        }
        return_value = handle;
        return HleCallResult::kOk;
    }
    auto file_state = [&](uint64_t handle) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        auto it = g_files.find(handle);
        return it == g_files.end() ? std::shared_ptr<FileState>()
                                   : it->second;
    };
    if (sym == "readfile" || sym == "writefile") {
        auto f = file_state(args[0]);
        if (!f) { g_last_error = 6; return HleCallResult::kOk; }
        size_t want = size_t(uint32_t(args[2]));
        ssize_t done = sym == "readfile"
                           ? read(f->fd, reinterpret_cast<void*>(
                                             uintptr_t(args[1])), want)
                           : write(f->fd, reinterpret_cast<const void*>(
                                              uintptr_t(args[1])), want);
        if (done < 0) {
            g_last_error = 5;
            write_u32(args[3], 0);
            return HleCallResult::kOk;
        }
        write_u32(args[3], uint32_t(done));
        if (args[4]) {  // OVERLAPPED: synchronous completion
            write_u64(args[4], 0);
            write_u64(args[4] + 8, uint64_t(done));
        }
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "closehandle") {
        uint64_t handle = args[0];
        if (handle == ~uint64_t(0) || handle == ~uint64_t(1)) {
            return_value = 1;
            return HleCallResult::kOk;
        }
        std::lock_guard<std::mutex> lock(g_state_mutex);
        auto fit = g_files.find(handle);
        if (fit != g_files.end()) {
            if (fit->second->fd >= 0) close(fit->second->fd);
            g_files.erase(fit);
            return_value = 1;
            return HleCallResult::kOk;
        }
        if (g_finds.erase(handle) || g_syncs.erase(handle) ||
            g_mappings.erase(handle)) {
            return_value = 1;
            return HleCallResult::kOk;
        }
        g_last_error = 6;
        return HleCallResult::kOk;
    }
    if (sym == "getfilesizeex" || sym == "getfilesize") {
        auto f = file_state(args[0]);
        struct stat st {};
        if (!f || fstat(f->fd, &st) != 0) {
            g_last_error = 6;
            return_value = sym == "getfilesize" ? 0xFFFFFFFFull : 0;
            return HleCallResult::kOk;
        }
        if (sym == "getfilesizeex") {
            return_value = write_u64(args[1], uint64_t(st.st_size)) ? 1 : 0;
        } else {
            write_u32(args[1], uint32_t(uint64_t(st.st_size) >> 32));
            return_value = uint32_t(st.st_size);
        }
        return HleCallResult::kOk;
    }
    if (sym == "setfilepointerex" || sym == "setfilepointer") {
        auto f = file_state(args[0]);
        if (!f) {
            g_last_error = 6;
            return_value = sym == "setfilepointer" ? 0xFFFFFFFFull : 0;
            return HleCallResult::kOk;
        }
        int64_t dist;
        uint32_t method;
        if (sym == "setfilepointerex") {
            dist = int64_t(args[1]);
            method = uint32_t(args[3]);
        } else {
            uint32_t hi = 0;
            if (args[2])
                std::memcpy(&hi, reinterpret_cast<void*>(
                                     uintptr_t(args[2])), 4);
            dist = int64_t((uint64_t(hi) << 32) | uint32_t(args[1]));
            method = uint32_t(args[3]);
        }
        int whence = method == 1 ? SEEK_CUR : method == 2 ? SEEK_END
                                                          : SEEK_SET;
        off_t pos = lseek(f->fd, off_t(dist), whence);
        if (pos < 0) {
            g_last_error = 25;
            return_value = sym == "setfilepointer" ? 0xFFFFFFFFull : 0;
            return HleCallResult::kOk;
        }
        if (sym == "setfilepointerex") {
            write_u64(args[2], uint64_t(pos));
            return_value = 1;
        } else {
            write_u32(args[2], uint32_t(uint64_t(pos) >> 32));
            return_value = uint32_t(pos);
        }
        return HleCallResult::kOk;
    }
    if (sym == "getfileattributesa" || sym == "getfileattributesw") {
        std::string host =
            guest_to_host(read_cstr(args[0], sym.back() == 'w'));
        struct stat st {};
        if (host.empty() || stat(host.c_str(), &st) != 0) {
            g_last_error = 2;
            return_value = 0xFFFFFFFFull;
        } else {
            return_value = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
        }
        return HleCallResult::kOk;
    }
    if (sym == "findfirstfilea" || sym == "findfirstfilew" ||
        sym == "findfirstfileexa" || sym == "findfirstfileexw" ||
        sym == "findnextfilea" || sym == "findnextfilew") {
        bool wide = sym.back() == 'w';
        bool find_ex = sym.rfind("findfirstfileex", 0) == 0;
        uint64_t find_data = find_ex ? args[2] : args[1];
        if (sym.rfind("findfirst", 0) == 0) {
            std::string guest = read_cstr(args[0], wide);
            std::string pattern = guest_basename(guest);
            std::string dir_guest =
                guest.substr(0, guest.size() - pattern.size());
            std::string host_dir = guest_to_host(
                dir_guest.empty() ? std::string("C:\\ROTTR") : dir_guest);
            auto state = std::make_shared<FindState>();
            DIR* dir = host_dir.empty() ? nullptr
                                        : opendir(host_dir.c_str());
            if (dir) {
                while (dirent* e = readdir(dir)) {
                    std::string name = e->d_name;
                    if (name == "." || name == "..") continue;
                    if (!wildcard_match(pattern, name)) continue;
                    struct stat st {};
                    std::string full = host_dir + "/" + name;
                    uint64_t size = 0;
                    bool is_dir = false;
                    if (stat(full.c_str(), &st) == 0) {
                        size = uint64_t(st.st_size);
                        is_dir = S_ISDIR(st.st_mode);
                    }
                    state->entries.push_back({name, size});
                    state->dirs.push_back(is_dir);
                }
                closedir(dir);
            }
            if (state->entries.empty()) {
                g_last_error = 2;
                return_value = ~uint64_t(0);
                return HleCallResult::kOk;
            }
            std::sort(state->entries.begin(), state->entries.end());
            fill_find_data(find_data, wide, state->entries[0].first,
                           state->entries[0].second, state->dirs[0]);
            state->index = 1;
            uint64_t handle = next_handle();
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                g_finds[handle] = state;
            }
            return_value = handle;
            return HleCallResult::kOk;
        }
        std::shared_ptr<FindState> state;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            auto it = g_finds.find(args[0]);
            if (it != g_finds.end()) state = it->second;
        }
        if (!state || state->index >= state->entries.size()) {
            g_last_error = 18;  // ERROR_NO_MORE_FILES
            return HleCallResult::kOk;
        }
        size_t i = state->index++;
        fill_find_data(args[1], wide, state->entries[i].first,
                       state->entries[i].second, state->dirs[i]);
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "findclose") {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        return_value = g_finds.erase(args[0]) ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym.rfind("createdirectory", 0) == 0 ||
        sym.rfind("removedirectory", 0) == 0 ||
        sym.rfind("deletefile", 0) == 0) {
        std::string host = guest_to_host(
            read_cstr(args[0], sym.back() == 'w'), true);
        int rc = -1;
        if (!host.empty()) {
            if (sym.rfind("createdirectory", 0) == 0)
                rc = mkdir(host.c_str(), 0755);
            else if (sym.rfind("removedirectory", 0) == 0)
                rc = rmdir(host.c_str());
            else
                rc = unlink(host.c_str());
        }
        if (rc != 0) g_last_error = errno == EEXIST ? 183 : 2;
        return_value = rc == 0 ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym.rfind("movefile", 0) == 0 || sym.rfind("copyfile", 0) == 0) {
        bool wide = sym.back() == 'w';
        std::string src = guest_to_host(read_cstr(args[0], wide));
        std::string dst =
            guest_to_host(read_cstr(args[1], wide), true);
        int rc = -1;
        if (!src.empty() && !dst.empty()) {
            if (sym.rfind("movefile", 0) == 0) {
                rc = rename(src.c_str(), dst.c_str());
            } else {
                int in = open(src.c_str(), O_RDONLY);
                int out = in < 0 ? -1
                                 : open(dst.c_str(),
                                        O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (in >= 0 && out >= 0) {
                    char buf[65536];
                    ssize_t n;
                    rc = 0;
                    while ((n = read(in, buf, sizeof buf)) > 0)
                        if (write(out, buf, size_t(n)) != n) rc = -1;
                }
                if (in >= 0) close(in);
                if (out >= 0) close(out);
            }
        }
        if (rc != 0) g_last_error = 2;
        return_value = rc == 0 ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym == "getcurrentdirectorya" || sym == "getcurrentdirectoryw") {
        bool wide = sym.back() == 'w';
        size_t cap = size_t(uint32_t(args[0]));
        if (cap > g_current_dir.size() && args[1]) {
            if (wide) {
                uint16_t* p =
                    reinterpret_cast<uint16_t*>(uintptr_t(args[1]));
                for (size_t i = 0; i <= g_current_dir.size(); ++i)
                    p[i] = i < g_current_dir.size()
                               ? uint16_t(g_current_dir[i]) : 0;
            } else {
                std::memcpy(reinterpret_cast<void*>(uintptr_t(args[1])),
                            g_current_dir.c_str(),
                            g_current_dir.size() + 1);
            }
            return_value = g_current_dir.size();
        } else {
            return_value = g_current_dir.size() + 1;
        }
        return HleCallResult::kOk;
    }
    if (sym == "setcurrentdirectorya" || sym == "setcurrentdirectoryw") {
        std::string guest = read_cstr(args[0], sym.back() == 'w');
        std::string host = guest_to_host(guest);
        struct stat st {};
        if (!host.empty() && stat(host.c_str(), &st) == 0 &&
            S_ISDIR(st.st_mode)) {
            g_current_dir = guest;
            return_value = 1;
        } else {
            g_last_error = 2;
        }
        return HleCallResult::kOk;
    }
    if (sym == "gettemppatha" || sym == "gettemppathw") {
        const char* path = "C:\\ROTTR\\Temp\\";
        std::string host = guest_to_host("C:\\ROTTR\\Temp", true);
        if (!host.empty()) mkdir(host.c_str(), 0755);
        size_t cap = size_t(uint32_t(args[0]));
        size_t len = std::strlen(path);
        if (cap > len && args[1]) {
            if (sym.back() == 'w') {
                uint16_t* p =
                    reinterpret_cast<uint16_t*>(uintptr_t(args[1]));
                for (size_t i = 0; i <= len; ++i) p[i] = uint16_t(path[i]);
            } else {
                std::memcpy(reinterpret_cast<void*>(uintptr_t(args[1])),
                            path, len + 1);
            }
            return_value = len;
        } else {
            return_value = len + 1;
        }
        return HleCallResult::kOk;
    }
    if (sym == "flushfilebuffers") {
        auto f = file_state(args[0]);
        return_value = f && fsync(f->fd) == 0 ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym == "getfiletype") {
        auto f = file_state(args[0]);
        return_value = f ? (f->is_dir ? 0 : 1) : 0;  // FILE_TYPE_DISK=1
        return HleCallResult::kOk;
    }
    if (sym == "setendoffile") {
        auto f = file_state(args[0]);
        off_t pos = f ? lseek(f->fd, 0, SEEK_CUR) : -1;
        return_value =
            f && pos >= 0 && ftruncate(f->fd, pos) == 0 ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym == "createfilemappinga" || sym == "createfilemappingw") {
        auto state = std::make_shared<MappingState>();
        state->size = (args[3] << 32) | uint32_t(args[4]);
        if (args[0] && args[0] != ~uint64_t(0)) {
            auto f = file_state(args[0]);
            if (!f) { g_last_error = 6; return HleCallResult::kOk; }
            state->fd = dup(f->fd);
            if (state->size == 0) {
                struct stat st {};
                if (fstat(state->fd, &st) == 0)
                    state->size = uint64_t(st.st_size);
            }
        }
        if (state->size == 0) { g_last_error = 87; return HleCallResult::kOk; }
        uint64_t handle = next_handle();
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_mappings[handle] = state;
        }
        return_value = handle;
        return HleCallResult::kOk;
    }
    if (sym == "mapviewoffile") {
        std::shared_ptr<MappingState> state;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            auto it = g_mappings.find(args[0]);
            if (it != g_mappings.end()) state = it->second;
        }
        if (!state) { g_last_error = 6; return HleCallResult::kOk; }
        uint64_t offset = (args[2] << 32) | uint32_t(args[3]);
        size_t bytes = size_t(args[4] ? args[4]
                                      : state->size - offset);
        void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                       state->fd >= 0 ? MAP_SHARED : MAP_PRIVATE |
                           MAP_ANONYMOUS,
                       state->fd, off_t(offset));
        if (p == MAP_FAILED) { g_last_error = 8; return HleCallResult::kOk; }
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_views[p] = bytes;
        }
        return_value = uint64_t(uintptr_t(p));
        return HleCallResult::kOk;
    }
    if (sym == "unmapviewoffile") {
        void* p = reinterpret_cast<void*>(uintptr_t(args[0]));
        size_t bytes = 0;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            auto it = g_views.find(p);
            if (it != g_views.end()) {
                bytes = it->second;
                g_views.erase(it);
            }
        }
        return_value = bytes && munmap(p, bytes) == 0 ? 1 : 0;
        return HleCallResult::kOk;
    }
#endif

    // ---- threads / sync / TLS --------------------------------------
    auto sync_state = [&](uint64_t handle) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        auto it = g_syncs.find(handle);
        return it == g_syncs.end() ? std::shared_ptr<SyncState>()
                                   : it->second;
    };
    if (sym == "createeventa" || sym == "createeventw" ||
        sym == "createeventexw" ||
        sym == "createmutexa" || sym == "createmutexw" ||
        sym == "createsemaphorea" || sym == "createsemaphorew" ||
        sym == "createsemaphoreexw" ||
        sym == "createwaitabletimera") {
        auto state = std::make_shared<SyncState>();
        std::string sync_name;
        if (sym == "createeventexw") {
            state->kind = SyncState::kEvent;
            state->manual_reset = (args[2] & 0x1) != 0;
            state->signaled = (args[2] & 0x2) != 0;
            sync_name = read_cstr(args[1], true);
        } else if (sym.rfind("createevent", 0) == 0) {
            state->kind = SyncState::kEvent;
            state->manual_reset = args[1] != 0;
            state->signaled = args[2] != 0;
            sync_name = read_cstr(args[3], sym.back() == 'w');
        } else if (sym.rfind("createmutex", 0) == 0) {
            state->kind = SyncState::kMutex;
            if (args[1]) {
                state->owner = std::this_thread::get_id();
                state->count = 1;
            }
            sync_name = read_cstr(args[2], sym.back() == 'w');
        } else if (sym == "createwaitabletimera") {
            state->kind = SyncState::kEvent;
            state->manual_reset = true;
            sync_name = read_cstr(args[2], false);
        } else {
            state->kind = SyncState::kSemaphore;
            state->count = int32_t(args[1]);
            state->max_count = int32_t(args[2]);
            sync_name = read_cstr(args[3], sym.back() == 'w');
        }
        uint64_t handle = next_handle();
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            if (!sync_name.empty()) {
                auto existing = g_named_syncs.find(lower(sync_name));
                if (existing != g_named_syncs.end() &&
                    g_syncs.count(existing->second)) {
                    g_last_error = 183;  // ERROR_ALREADY_EXISTS
                    return_value = existing->second;
                    return HleCallResult::kOk;
                }
                g_named_syncs[lower(sync_name)] = handle;
            }
            g_syncs[handle] = state;
        }
        return_value = handle;
        return HleCallResult::kOk;
    }
    if (sym == "openeventw" || sym == "openeventa") {
        std::string name = read_cstr(args[2], sym.back() == 'w');
        std::lock_guard<std::mutex> lock(g_state_mutex);
        auto it = g_named_syncs.find(lower(name));
        if (it == g_named_syncs.end() || !g_syncs.count(it->second)) {
            g_last_error = 2;  // ERROR_FILE_NOT_FOUND
            return HleCallResult::kOk;
        }
        return_value = it->second;
        return HleCallResult::kOk;
    }
    if (sym == "setwaitabletimer") {
        auto state = sync_state(args[0]);
        if (!state) {
            g_last_error = 6;
            return HleCallResult::kOk;
        }
        int64_t due_100ns = 0;
        if (args[1])
            std::memcpy(&due_100ns,
                        reinterpret_cast<const void*>(
                            uintptr_t(args[1])), 8);
        int64_t delay_ms = due_100ns < 0 ? -due_100ns / 10000 : 0;
        int64_t period_ms = int64_t(int32_t(args[2]));
        uint64_t handle = args[0];
        std::thread([state, delay_ms, period_ms, handle] {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(delay_ms));
            while (true) {
                {
                    std::lock_guard<std::mutex> lock(state->m);
                    state->signaled = true;
                }
                state->cv.notify_all();
                if (period_ms <= 0) break;
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(period_ms));
                std::lock_guard<std::mutex> lock(g_state_mutex);
                if (!g_syncs.count(handle)) break;
            }
        }).detach();
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "setevent" || sym == "resetevent" ||
        sym == "pulseevent") {
        auto state = sync_state(args[0]);
        if (!state || state->kind != SyncState::kEvent) {
            g_last_error = 6;
            return HleCallResult::kOk;
        }
        {
            std::lock_guard<std::mutex> lock(state->m);
            state->signaled = sym != "resetevent";
        }
        state->cv.notify_all();
        if (sym == "pulseevent") {
            std::lock_guard<std::mutex> lock(state->m);
            state->signaled = false;
        }
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "releasemutex") {
        auto state = sync_state(args[0]);
        if (!state || state->kind != SyncState::kMutex) {
            g_last_error = 6;
            return HleCallResult::kOk;
        }
        {
            std::lock_guard<std::mutex> lock(state->m);
            if (state->owner != std::this_thread::get_id() ||
                state->count <= 0) {
                g_last_error = 288;  // ERROR_NOT_OWNER
                return HleCallResult::kOk;
            }
            if (--state->count == 0) state->owner = {};
        }
        state->cv.notify_all();
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "releasesemaphore") {
        auto state = sync_state(args[0]);
        if (!state || state->kind != SyncState::kSemaphore) {
            g_last_error = 6;
            return HleCallResult::kOk;
        }
        {
            std::lock_guard<std::mutex> lock(state->m);
            write_u32(args[2], uint32_t(state->count));
            state->count = std::min(state->max_count,
                                    state->count + int32_t(args[1]));
        }
        state->cv.notify_all();
        return_value = 1;
        return HleCallResult::kOk;
    }
    auto try_acquire = [](const std::shared_ptr<SyncState>& state) {
        std::lock_guard<std::mutex> lock(state->m);
        switch (state->kind) {
            case SyncState::kEvent:
                if (!state->signaled) return false;
                if (!state->manual_reset) state->signaled = false;
                return true;
            case SyncState::kMutex:
                if (state->count == 0 ||
                    state->owner == std::this_thread::get_id()) {
                    state->owner = std::this_thread::get_id();
                    ++state->count;
                    return true;
                }
                return false;
            case SyncState::kSemaphore:
                if (state->count <= 0) return false;
                --state->count;
                return true;
            case SyncState::kThread:
                return state->finished;
        }
        return false;
    };
    if (sym == "waitforsingleobject" || sym == "waitforsingleobjectex") {
        auto state = sync_state(args[0]);
        if (!state) {
            g_last_error = 6;
            return_value = 0xFFFFFFFFull;
            return HleCallResult::kOk;
        }
        uint32_t timeout = uint32_t(args[1]);
        int64_t deadline = monotonic_ns() + int64_t(timeout) * 1000000;
        while (!try_acquire(state)) {
            if (timeout == 0 ||
                (timeout != 0xFFFFFFFFu && monotonic_ns() >= deadline)) {
                return_value = 0x102;  // WAIT_TIMEOUT
                return HleCallResult::kOk;
            }
            std::unique_lock<std::mutex> lock(state->m);
            state->cv.wait_for(lock, std::chrono::milliseconds(5));
        }
        return_value = 0;  // WAIT_OBJECT_0
        return HleCallResult::kOk;
    }
    if (sym == "waitformultipleobjects" ||
        sym == "waitformultipleobjectsex") {
        uint32_t count = uint32_t(args[0]);
        bool wait_all = args[2] != 0;
        uint32_t timeout = uint32_t(args[3]);
        std::vector<std::shared_ptr<SyncState>> states;
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t handle = 0;
            std::memcpy(&handle,
                        reinterpret_cast<const void*>(
                            uintptr_t(args[1] + i * 8)), 8);
            auto state = sync_state(handle);
            if (!state) {
                g_last_error = 6;
                return_value = 0xFFFFFFFFull;
                return HleCallResult::kOk;
            }
            states.push_back(state);
        }
        int64_t deadline = monotonic_ns() + int64_t(timeout) * 1000000;
        while (true) {
            if (wait_all) {
                // Peek without acquiring: all must be acquirable.
                bool all = true;
                for (auto& st : states) {
                    std::lock_guard<std::mutex> lock(st->m);
                    bool ready =
                        (st->kind == SyncState::kEvent && st->signaled) ||
                        (st->kind == SyncState::kMutex &&
                         (st->count == 0 ||
                          st->owner == std::this_thread::get_id())) ||
                        (st->kind == SyncState::kSemaphore &&
                         st->count > 0) ||
                        (st->kind == SyncState::kThread && st->finished);
                    all = all && ready;
                }
                if (all) {
                    for (auto& st : states) try_acquire(st);
                    return_value = 0;
                    return HleCallResult::kOk;
                }
            } else {
                for (size_t i = 0; i < states.size(); ++i) {
                    if (try_acquire(states[i])) {
                        return_value = i;
                        return HleCallResult::kOk;
                    }
                }
            }
            if (timeout == 0 ||
                (timeout != 0xFFFFFFFFu && monotonic_ns() >= deadline)) {
                return_value = 0x102;
                return HleCallResult::kOk;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (sym == "createthread") {
        HleThreadRunner runner;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            runner = g_thread_runner;
        }
        if (!runner) {
            // Honest: no guest-code runner bound yet (dispatch
            // trampoline). Never spawn a do-nothing thread.
            g_last_error = 50;  // ERROR_NOT_SUPPORTED
            return HleCallResult::kOk;
        }
        auto state = std::make_shared<SyncState>();
        state->kind = SyncState::kThread;
        state->suspend_count = (args[4] & 0x4) ? 1 : 0;
        uint64_t start_va = args[2], param = args[3];
        std::thread([state, runner, start_va, param]() {
            {
                std::unique_lock<std::mutex> lock(state->m);
                state->cv.wait(lock, [&] {
                    return state->suspend_count == 0;
                });
            }
            uint32_t code = runner(start_va, param);
            {
                std::lock_guard<std::mutex> lock(state->m);
                state->exit_code = code;
                state->finished = true;
            }
            state->cv.notify_all();
        }).detach();
        uint64_t handle = next_handle();
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_syncs[handle] = state;
        }
        write_u32(args[5], uint32_t(handle & 0x7FFFFFFF));
        return_value = handle;
        return HleCallResult::kOk;
    }
    if (sym == "getexitcodethread") {
        auto state = sync_state(args[0]);
        if (!state || state->kind != SyncState::kThread) {
            g_last_error = 6;
            return HleCallResult::kOk;
        }
        std::lock_guard<std::mutex> lock(state->m);
        write_u32(args[1], state->finished ? state->exit_code
                                           : 259 /*STILL_ACTIVE*/);
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "suspendthread" || sym == "resumethread") {
        auto state = sync_state(args[0]);
        if (!state || state->kind != SyncState::kThread) {
            g_last_error = 6;
            return_value = 0xFFFFFFFFull;
            return HleCallResult::kOk;
        }
        uint32_t prev;
        {
            std::lock_guard<std::mutex> lock(state->m);
            prev = uint32_t(state->suspend_count);
            state->suspend_count += sym == "suspendthread" ? 1 : -1;
            if (state->suspend_count < 0) state->suspend_count = 0;
        }
        state->cv.notify_all();
        return_value = prev;
        return HleCallResult::kOk;
    }
    if (sym == "setthreadpriority" || sym == "getthreadpriority" ||
        sym == "setthreadaffinitymask") {
        auto state = sync_state(args[0]);
        if (sym == "getthreadpriority") {
            return_value = state ? uint64_t(int64_t(state->priority)) : 0;
            return HleCallResult::kOk;
        }
        if (sym == "setthreadaffinitymask") {
            uint64_t prev = state ? state->affinity : ~uint64_t(0);
            if (state) state->affinity = args[1];
            return_value = prev;
            return HleCallResult::kOk;
        }
        if (state) state->priority = int32_t(args[1]);
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "sleepex") {
        if (args[0] != 0xFFFFFFFFull)
            std::this_thread::sleep_for(
                std::chrono::milliseconds(args[0]));
        return HleCallResult::kOk;
    }
    if (sym == "switchtothread") {
        std::this_thread::yield();
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym.rfind("criticalsection", 0) != std::string::npos ||
        sym == "initializecriticalsection" ||
        sym == "initializecriticalsectionandspincount" ||
        sym == "entercriticalsection" ||
        sym == "leavecriticalsection" ||
        sym == "tryentercriticalsection" ||
        sym == "deletecriticalsection" ||
        sym == "setcriticalsectionspincount") {
        if (sym.rfind("initializecriticalsection", 0) == 0) {
            crit_sec(args[0], true);
            return_value = 1;
            return HleCallResult::kOk;
        }
        auto cs = crit_sec(args[0], true);
        if (sym == "entercriticalsection") {
            cs->m.lock();
            cs->owner = std::this_thread::get_id();
            ++cs->count;
        } else if (sym == "tryentercriticalsection") {
            if (cs->m.try_lock()) {
                cs->owner = std::this_thread::get_id();
                ++cs->count;
                return_value = 1;
            }
        } else if (sym == "leavecriticalsection") {
            if (cs->owner == std::this_thread::get_id() &&
                cs->count > 0) {
                if (--cs->count == 0) cs->owner = {};
                cs->m.unlock();
            }
        } else if (sym == "deletecriticalsection") {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            crit_secs().erase(args[0]);
        }
        return HleCallResult::kOk;
    }
    if (sym == "tlsalloc" || sym == "tlsfree" || sym == "tlsgetvalue" ||
        sym == "tlssetvalue") {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        auto& slots = tls_slots();
        if (sym == "tlsalloc") {
            slots.emplace_back();
            return_value = slots.size() - 1;
        } else if (size_t(args[0]) < slots.size()) {
            if (sym == "tlsgetvalue")
                return_value = slots[size_t(args[0])][thread_hash()];
            else if (sym == "tlssetvalue") {
                slots[size_t(args[0])][thread_hash()] = args[1];
                return_value = 1;
            } else {
                slots[size_t(args[0])].clear();
                return_value = 1;
            }
        } else {
            g_last_error = 87;
            return_value = sym == "tlsalloc" ? 0xFFFFFFFFull : 0;
        }
        return HleCallResult::kOk;
    }

    // ---- modules: LoadLibrary / GetProcAddress ---------------------
    if (sym.rfind("loadlibrary", 0) == 0) {
        bool wide = sym.find('w') != std::string::npos &&
                    sym.back() == 'w';
        std::string name = lower(guest_basename(read_cstr(args[0], wide)));
        if (name.find("d3d11") != std::string::npos ||
            name.find("dxgi") != std::string::npos) {
            return_value = 0xD3110000ull;  // DXVK bridge module token
        } else if (hle_route(name) != HleRoute::kUnknown) {
            return_value = module_token_for(name);
        } else {
            g_last_error = 126;  // ERROR_MOD_NOT_FOUND
        }
        return HleCallResult::kOk;
    }
    if (sym == "getprocaddress") {
        std::string dll;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            auto it = g_modules.find(args[0]);
            if (it != g_modules.end()) dll = it->second;
        }
        if (args[0] == 0xD3110000ull) dll = "d3d11.dll";
        if (args[0] == 0x140000000ull) dll = "rottr.exe";
        std::string symbol;
        if (args[1] < 0x10000) {
            symbol = "#" + std::to_string(args[1]);
        } else {
            symbol = read_cstr(args[1], false);
        }
        if (is_dx12_entry_point(symbol)) {
            g_last_error = 127;  // DX12 never bound (DX11 forced)
            return HleCallResult::kOk;
        }
        if (is_dx11_entry_point(symbol) ||
            symbol == "CreateDXGIFactory" ||
            symbol == "CreateDXGIFactory1" ||
            symbol == "CreateDXGIFactory2") {
            // DXVK bridge entry token; dxvk_available() stays honest
            // until the library is loaded (dxvk_bridge).
            std::lock_guard<std::mutex> lock(g_state_mutex);
            size_t idx = g_procs.size();
            g_procs.push_back({dll.empty() ? "d3d11.dll" : dll, symbol});
            return_value = kDxvkThunkBase + idx;
            return HleCallResult::kOk;
        }
        std::lock_guard<std::mutex> lock(g_state_mutex);
        size_t idx = g_procs.size();
        g_procs.push_back({dll, symbol});
        return_value = kProcThunkBase + idx;
        return HleCallResult::kOk;
    }

    // ---- window / message / input ----------------------------------
    if (sym.rfind("registerclass", 0) == 0) {
        bool wide = sym.back() == 'w';
        uint64_t wndproc = 0, name_ptr = 0;
        if (args[0]) {
            std::memcpy(&wndproc,
                        reinterpret_cast<const void*>(
                            uintptr_t(args[0] + 8)), 8);
            std::memcpy(&name_ptr,
                        reinterpret_cast<const void*>(
                            uintptr_t(args[0] + 64)), 8);
        }
        std::string name = name_ptr < 0x10000
                               ? "#" + std::to_string(name_ptr)
                               : read_cstr(name_ptr, wide);
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_classes[lower(name)] = wndproc;
        }
        return_value = 0xC000 + (std::hash<std::string>{}(name) & 0x3FF);
        return HleCallResult::kOk;
    }
    if (sym == "createwindowexa" || sym == "createwindowexw") {
        bool wide = sym.back() == 'w';
        std::string class_name =
            args[1] < 0x10000 ? "#" + std::to_string(args[1])
                              : read_cstr(args[1], wide);
        WindowState win;
        win.class_name = class_name;
        win.title = read_cstr(args[2], wide);
        win.x = int32_t(args[4]);
        win.y = int32_t(args[5]);
        win.w = int32_t(args[6]);
        win.h = int32_t(args[7]);
        uint64_t hwnd = next_handle() | 0x57494E0000000000ull;  // "WIN"
        HleWndProcRunner runner;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            auto it = g_classes.find(lower(class_name));
            win.wndproc = it == g_classes.end() ? 0 : it->second;
            g_windows[hwnd] = win;
            runner = g_wndproc_runner;
        }
        if (runner && win.wndproc)
            runner(win.wndproc, hwnd, 0x0001 /*WM_CREATE*/, 0, args[11]);
        return_value = hwnd;
        return HleCallResult::kOk;
    }
    if (sym == "defwindowproca" || sym == "defwindowprocw") {
        return HleCallResult::kOk;  // 0: default handling
    }
    if (sym == "showwindow" || sym == "updatewindow" ||
        sym == "destroywindow" || sym == "setwindowtexta" ||
        sym == "setwindowtextw" || sym == "getwindowtexta" ||
        sym == "getwindowtextw" || sym == "setwindowpos" ||
        sym == "movewindow" || sym == "getclientrect" ||
        sym == "getwindowrect") {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        auto it = g_windows.find(args[0]);
        if (it == g_windows.end()) {
            g_last_error = 1400;  // ERROR_INVALID_WINDOW_HANDLE
            return HleCallResult::kOk;
        }
        WindowState& win = it->second;
        if (sym == "showwindow") {
            return_value = win.visible ? 1 : 0;
            win.visible = args[1] != 0;
        } else if (sym == "updatewindow") {
            return_value = 1;
        } else if (sym == "destroywindow") {
            queue_message_locked(args[0], 0x0002 /*WM_DESTROY*/, 0, 0);
            g_windows.erase(it);
            return_value = 1;
        } else if (sym.rfind("setwindowtext", 0) == 0) {
            win.title = read_cstr(args[1], sym.back() == 'w');
            return_value = 1;
        } else if (sym.rfind("getwindowtext", 0) == 0) {
            size_t cap = size_t(int32_t(args[2]));
            size_t n = std::min(cap ? cap - 1 : 0, win.title.size());
            if (args[1] && cap) {
                if (sym.back() == 'w') {
                    uint16_t* p =
                        reinterpret_cast<uint16_t*>(uintptr_t(args[1]));
                    for (size_t i = 0; i < n; ++i)
                        p[i] = uint16_t(win.title[i]);
                    p[n] = 0;
                } else {
                    std::memcpy(reinterpret_cast<void*>(
                                    uintptr_t(args[1])),
                                win.title.c_str(), n);
                    reinterpret_cast<char*>(uintptr_t(args[1]))[n] = 0;
                }
            }
            return_value = n;
        } else if (sym == "setwindowpos") {
            win.x = int32_t(args[3]);
            win.y = int32_t(args[4]);
            win.w = int32_t(args[5]);
            win.h = int32_t(args[6]);
            return_value = 1;
        } else if (sym == "movewindow") {
            win.x = int32_t(args[1]);
            win.y = int32_t(args[2]);
            win.w = int32_t(args[3]);
            win.h = int32_t(args[4]);
            return_value = 1;
        } else {  // rect queries
            uint64_t rect = args[1];
            bool client = sym == "getclientrect";
            write_u32(rect, client ? 0 : uint32_t(win.x));
            write_u32(rect + 4, client ? 0 : uint32_t(win.y));
            write_u32(rect + 8,
                      client ? uint32_t(win.w)
                             : uint32_t(win.x + win.w));
            write_u32(rect + 12,
                      client ? uint32_t(win.h)
                             : uint32_t(win.y + win.h));
            return_value = 1;
        }
        return HleCallResult::kOk;
    }
    if (sym == "adjustwindowrect" || sym == "adjustwindowrectex") {
        return_value = 1;  // borderless model: rect unchanged
        return HleCallResult::kOk;
    }
    if (sym.rfind("getwindowlongptr", 0) == 0 ||
        sym.rfind("setwindowlongptr", 0) == 0) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        auto it = g_windows.find(args[0]);
        if (it == g_windows.end()) {
            g_last_error = 1400;
            return HleCallResult::kOk;
        }
        int64_t index = int64_t(int32_t(args[1]));
        return_value = it->second.longs[index];
        if (sym.rfind("setwindowlongptr", 0) == 0)
            it->second.longs[index] = args[2];
        return HleCallResult::kOk;
    }
    if (sym.rfind("peekmessage", 0) == 0 ||
        sym.rfind("getmessage", 0) == 0) {
        bool peek = sym.rfind("peekmessage", 0) == 0;
        std::unique_lock<std::mutex> lock(g_state_mutex);
        fire_due_timers_locked();
        if (!peek) {
            // Block until a message arrives (timers re-checked).
            while (g_messages.empty()) {
                if (g_message_cv.wait_for(
                        lock, std::chrono::milliseconds(10)) ==
                    std::cv_status::timeout)
                    fire_due_timers_locked();
            }
        }
        if (g_messages.empty()) return HleCallResult::kOk;  // FALSE
        QueuedMessage msg = g_messages.front();
        bool remove = !peek || (args[4] & 0x1);
        if (remove) g_messages.pop_front();
        fill_msg(args[0], msg);
        return_value = peek ? 1 : (msg.message == 0x0012 ? 0 : 1);
        return HleCallResult::kOk;
    }
    if (sym.rfind("postmessage", 0) == 0 ||
        sym.rfind("postthreadmessage", 0) == 0) {
        bool thread_form = sym.rfind("postthreadmessage", 0) == 0;
        std::lock_guard<std::mutex> lock(g_state_mutex);
        queue_message_locked(thread_form ? 0 : args[0],
                             uint32_t(args[1]), args[2], args[3]);
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "postquitmessage") {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        queue_message_locked(0, 0x0012 /*WM_QUIT*/, args[0], 0);
        return HleCallResult::kOk;
    }
    if (sym.rfind("sendmessage", 0) == 0) {
        HleWndProcRunner runner;
        uint64_t wndproc = 0;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            auto it = g_windows.find(args[0]);
            if (it != g_windows.end()) wndproc = it->second.wndproc;
            runner = g_wndproc_runner;
        }
        if (runner && wndproc)
            return_value = runner(wndproc, args[0], uint32_t(args[1]),
                                  args[2], args[3]);
        return HleCallResult::kOk;
    }
    if (sym == "translatemessage") {
        uint32_t message = 0;
        if (args[0])
            std::memcpy(&message,
                        reinterpret_cast<const void*>(
                            uintptr_t(args[0] + 8)), 4);
        return_value =
            (message >= 0x0100 && message <= 0x0109) ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (sym.rfind("dispatchmessage", 0) == 0) {
        QueuedMessage msg;
        if (args[0]) {
            const uint8_t* p =
                reinterpret_cast<const uint8_t*>(uintptr_t(args[0]));
            std::memcpy(&msg.hwnd, p, 8);
            std::memcpy(&msg.message, p + 8, 4);
            std::memcpy(&msg.wparam, p + 16, 8);
            std::memcpy(&msg.lparam, p + 24, 8);
        }
        HleWndProcRunner runner;
        uint64_t wndproc = 0;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            auto it = g_windows.find(msg.hwnd);
            if (it != g_windows.end()) wndproc = it->second.wndproc;
            runner = g_wndproc_runner;
        }
        if (runner && wndproc)
            return_value = runner(wndproc, msg.hwnd, msg.message,
                                  msg.wparam, msg.lparam);
        return HleCallResult::kOk;
    }
    if (sym == "settimer" || sym == "killtimer") {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (sym == "settimer") {
            uint64_t id = args[1] ? args[1] : next_handle();
            g_timers.erase(
                std::remove_if(g_timers.begin(), g_timers.end(),
                               [&](const TimerState& t) {
                                   return t.hwnd == args[0] &&
                                          t.id == id;
                               }),
                g_timers.end());
            g_timers.push_back({args[0], id, uint32_t(args[2]),
                                monotonic_ns() +
                                    int64_t(args[2]) * 1000000,
                                args[3]});
            return_value = id;
        } else {
            size_t before = g_timers.size();
            g_timers.erase(
                std::remove_if(g_timers.begin(), g_timers.end(),
                               [&](const TimerState& t) {
                                   return t.hwnd == args[0] &&
                                          t.id == args[1];
                               }),
                g_timers.end());
            return_value = g_timers.size() != before ? 1 : 0;
        }
        return HleCallResult::kOk;
    }
    if (sym == "registerrawinputdevices") {
        return_value = 1;  // overlay feeds key/mouse state directly
        return HleCallResult::kOk;
    }
    if (sym == "getrawinputdata" || sym == "getrawinputdevicelist") {
        g_last_error = 87;
        return_value = sym == "getrawinputdata" ? 0xFFFFFFFFull : 0;
        return HleCallResult::kOk;
    }
    if (sym.rfind("loadcursor", 0) == 0 ||
        sym.rfind("loadicon", 0) == 0) {
        return_value = 0xC0FFEEull;  // stock cursor/icon token
        return HleCallResult::kOk;
    }
    if (sym == "messageboxa" || sym == "messageboxw") {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_debug_string = read_cstr(args[1], sym.back() == 'w');
        return_value = 1;  // IDOK: launcher policy, text logged above
        return HleCallResult::kOk;
    }
    if (sym == "setcapture" || sym == "releasecapture" ||
        sym == "getcapture" || sym == "clipcursor" ||
        sym == "getclipcursor") {
        if (sym == "setcapture") {
            return_value = g_capture_hwnd;
            g_capture_hwnd = args[0];
        } else if (sym == "releasecapture") {
            g_capture_hwnd = 0;
            return_value = 1;
        } else if (sym == "getcapture") {
            return_value = g_capture_hwnd;
        } else if (sym == "clipcursor") {
            return_value = 1;
        } else {
            write_u32(args[0], 0);
            write_u32(args[0] + 4, 0);
            write_u32(args[0] + 8, uint32_t(g_screen_w));
            write_u32(args[0] + 12, uint32_t(g_screen_h));
            return_value = 1;
        }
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

    // ---- remaining runtime-integrated file APIs --------------------
#if defined(__linux__) || defined(__ANDROID__)
    if (sym == "getfileattributesexa" ||
        sym == "getfileattributesexw") {
        std::string host = guest_to_host(
            read_cstr(args[0], sym.back() == 'w'));
        struct stat st {};
        if (host.empty() || stat(host.c_str(), &st) != 0 || !args[2]) {
            g_last_error = 2;
            return HleCallResult::kOk;
        }
        auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[2]));
        std::memset(p, 0, 36);  // WIN32_FILE_ATTRIBUTE_DATA
        write_u32(args[2], S_ISDIR(st.st_mode) ? 0x10 : 0x80);
        auto to_ft = [](int64_t unix_sec) {
            return uint64_t(unix_sec * 10000000LL +
                            116444736000000000LL);
        };
        write_u64(args[2] + 4, to_ft(st.st_ctime));
        write_u64(args[2] + 12, to_ft(st.st_atime));
        write_u64(args[2] + 20, to_ft(st.st_mtime));
        write_u32(args[2] + 28, uint32_t(uint64_t(st.st_size) >> 32));
        write_u32(args[2] + 32, uint32_t(st.st_size));
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "getfiletime") {
        auto f = file_state(args[0]);
        struct stat st {};
        if (!f || fstat(f->fd, &st) != 0) {
            g_last_error = 6;
            return HleCallResult::kOk;
        }
        auto to_ft = [](int64_t unix_sec) {
            return uint64_t(unix_sec * 10000000LL +
                            116444736000000000LL);
        };
        if (args[1]) write_u64(args[1], to_ft(st.st_ctime));
        if (args[2]) write_u64(args[2], to_ft(st.st_atime));
        if (args[3]) write_u64(args[3], to_ft(st.st_mtime));
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym == "openfile") {
        std::string guest = read_cstr(args[0], false);
        uint32_t style = uint32_t(args[2]);
        std::string host = guest_to_host(guest, style & 0x1000);
        struct stat st {};
        bool exists = !host.empty() && stat(host.c_str(), &st) == 0;
        auto fill_ofstruct = [&](uint16_t err) {
            if (args[1]) {
                auto* p =
                    reinterpret_cast<uint8_t*>(uintptr_t(args[1]));
                std::memset(p, 0, 136);  // OFSTRUCT
                p[0] = 136;
                std::memcpy(p + 2, &err, 2);
                std::string name = guest.substr(0, 127);
                std::memcpy(p + 8, name.c_str(), name.size() + 1);
            }
        };
        if (style & 0x4000) {  // OF_EXIST
            fill_ofstruct(exists ? 0 : 2);
            return_value = exists ? 1 : ~uint64_t(0);
            return HleCallResult::kOk;
        }
        int oflags = (style & 0x2) ? O_RDWR
                     : (style & 0x1) ? O_WRONLY
                                     : O_RDONLY;
        if (style & 0x1000) oflags |= O_CREAT | O_TRUNC;
        int fd = host.empty() ? -1 : open(host.c_str(), oflags, 0644);
        if (fd < 0) {
            fill_ofstruct(2);
            g_last_error = 2;
            return_value = ~uint64_t(0);
            return HleCallResult::kOk;
        }
        auto state = std::make_shared<FileState>();
        state->fd = fd;
        state->host_path = host;
        uint64_t handle = next_handle();
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_files[handle] = state;
        }
        fill_ofstruct(0);
        return_value = handle;
        return HleCallResult::kOk;
    }
#endif

    return HleCallResult::kUnimplemented;
}

}  // namespace rottr::aot
