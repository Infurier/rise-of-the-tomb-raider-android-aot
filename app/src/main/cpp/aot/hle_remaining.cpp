#include "hle_remaining.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "hle_crt.h"

#if defined(__linux__) || defined(__ANDROID__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace rottr::aot {
namespace {

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}
bool write_u32(uint64_t p, uint32_t v) {
    if (!p) return false;
    std::memcpy(reinterpret_cast<void*>(uintptr_t(p)), &v, 4);
    return true;
}
bool write_u64(uint64_t p, uint64_t v) {
    if (!p) return false;
    std::memcpy(reinterpret_cast<void*>(uintptr_t(p)), &v, 8);
    return true;
}
uint32_t read_u32(uint64_t p) {
    uint32_t v = 0;
    if (p) std::memcpy(&v, reinterpret_cast<const void*>(uintptr_t(p)), 4);
    return v;
}
std::string read_cstr(uint64_t ptr, bool wide, size_t max_len = 4096) {
    if (!ptr) return {};
    std::string out;
    if (wide) {
        const uint16_t* p =
            reinterpret_cast<const uint16_t*>(uintptr_t(ptr));
        for (size_t i = 0; i < max_len && p[i]; ++i) {
            uint32_t cp = p[i];
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < max_len &&
                p[i + 1] >= 0xDC00 && p[i + 1] <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) +
                     (p[i + 1] - 0xDC00);
                ++i;
            }
            if (cp < 0x80) out.push_back(char(cp));
            else if (cp < 0x800) {
                out.push_back(char(0xC0 | (cp >> 6)));
                out.push_back(char(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out.push_back(char(0xE0 | (cp >> 12)));
                out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(char(0x80 | (cp & 0x3F)));
            } else {
                out.push_back(char(0xF0 | (cp >> 18)));
                out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(char(0x80 | (cp & 0x3F)));
            }
        }
    } else {
        const char* p = reinterpret_cast<const char*>(uintptr_t(ptr));
        for (size_t i = 0; i < max_len && p[i]; ++i) out.push_back(p[i]);
    }
    return out;
}
// Write UTF-8 string as ANSI or UTF-16; returns chars written
// excluding NUL, or -1 when the buffer is too small.
int write_str(uint64_t ptr, bool wide, const std::string& utf8,
              size_t capacity) {
    if (wide) {
        std::vector<uint16_t> units;
        for (size_t i = 0; i < utf8.size();) {
            unsigned char c = utf8[i];
            uint32_t cp = c;
            size_t n = 1;
            if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
                cp = ((c & 0x1F) << 6) | (utf8[i + 1] & 0x3F);
                n = 2;
            } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
                cp = ((c & 0x0F) << 12) |
                     ((utf8[i + 1] & 0x3F) << 6) | (utf8[i + 2] & 0x3F);
                n = 3;
            } else if ((c & 0xF8) == 0xF0 && i + 3 < utf8.size()) {
                cp = ((c & 0x07) << 18) |
                     ((utf8[i + 1] & 0x3F) << 12) |
                     ((utf8[i + 2] & 0x3F) << 6) | (utf8[i + 3] & 0x3F);
                n = 4;
            }
            i += n;
            if (cp >= 0x10000) {
                cp -= 0x10000;
                units.push_back(uint16_t(0xD800 + (cp >> 10)));
                units.push_back(uint16_t(0xDC00 + (cp & 0x3FF)));
            } else {
                units.push_back(uint16_t(cp));
            }
        }
        if (!ptr || capacity == 0) return int(units.size());
        if (capacity < units.size() + 1) return -1;
        auto* p = reinterpret_cast<uint16_t*>(uintptr_t(ptr));
        std::memcpy(p, units.data(), units.size() * 2);
        p[units.size()] = 0;
        return int(units.size());
    }
    if (!ptr || capacity == 0) return int(utf8.size());
    if (capacity < utf8.size() + 1) return -1;
    auto* p = reinterpret_cast<char*>(uintptr_t(ptr));
    std::memcpy(p, utf8.data(), utf8.size());
    p[utf8.size()] = 0;
    return int(utf8.size());
}

std::mutex g_m;
std::unordered_map<uint64_t, std::shared_ptr<std::shared_mutex>> g_srw;
std::map<std::pair<uint64_t, std::string>, uint64_t> g_props;
std::map<std::pair<uint64_t, int64_t>, uint64_t> g_class_longs;
std::map<std::pair<uint64_t, int>, uint32_t> g_dlg_checks;
std::map<uint64_t, int> g_window_enabled;
std::string g_clipboard_text;
uint64_t g_clipboard_handle = 0;
uint32_t g_text_color = 0, g_bk_mode = 2, g_stretch_mode = 1;
uint64_t g_selected_object = 0;
uint32_t g_sym_options = 0;
uint64_t g_unhandled_filter = 0;
std::atomic<uint64_t> g_next_token{0x600000};
uint64_t next_token() { return g_next_token.fetch_add(0x10); }

int64_t filetime_now() {
    using namespace std::chrono;
    int64_t unix_100ns =
        duration_cast<nanoseconds>(system_clock::now()
                                       .time_since_epoch())
            .count() /
        100;
    return unix_100ns + 116444736000000000LL;
}
void fill_system_time(uint64_t ptr, bool local) {
    if (!ptr) return;
    std::time_t t = std::time(nullptr);
    std::tm tm {};
    if (local) localtime_r(&t, &tm);
    else gmtime_r(&t, &tm);
    uint16_t fields[8] = {uint16_t(tm.tm_year + 1900),
                          uint16_t(tm.tm_mon + 1),
                          uint16_t(tm.tm_wday),
                          uint16_t(tm.tm_mday),
                          uint16_t(tm.tm_hour),
                          uint16_t(tm.tm_min),
                          uint16_t(tm.tm_sec), 0};
    std::memcpy(reinterpret_cast<void*>(uintptr_t(ptr)), fields, 16);
}
bool system_time_to_filetime(uint64_t st_ptr, uint64_t ft_ptr) {
    if (!st_ptr || !ft_ptr) return false;
    uint16_t f[8];
    std::memcpy(f, reinterpret_cast<const void*>(uintptr_t(st_ptr)),
                16);
    std::tm tm {};
    tm.tm_year = f[0] - 1900;
    tm.tm_mon = f[1] - 1;
    tm.tm_mday = f[3];
    tm.tm_hour = f[4];
    tm.tm_min = f[5];
    tm.tm_sec = f[6];
#if defined(__linux__) || defined(__ANDROID__)
    std::time_t t = timegm(&tm);
#else
    std::time_t t = std::mktime(&tm);
#endif
    if (t < 0) return false;
    int64_t ft = int64_t(t) * 10000000LL + f[7] * 10000LL +
                 116444736000000000LL;
    return write_u64(ft_ptr, uint64_t(ft));
}

const std::unordered_set<std::string>& remaining_set() {
    static const std::unordered_set<std::string> set = {
        // kernel32 (runtime-integrated ones live in hle_runtime)
        "getsystemtimeasfiletime", "lockfileex", "unlockfileex",
        "multibytetowidechar", "widechartomultibyte",
        "setnamedpipehandlestate", "getstartupinfow",
        "terminateprocess", "unhandledexceptionfilter",
        "rtlvirtualunwind", "rtllookupfunctionentry",
        "initializeslisthead", "terminatethread", "searchpathw",
        "setenvironmentvariablew", "getconsolewindow", "allocconsole",
        "freeconsole", "setconsolescreenbuffersize",
        "globalmemorystatusex", "setstdhandle", "getstdhandle",
        "getlocaleinfow", "setunhandledexceptionfilter",
        "k32getmoduleinformation", "k32getmodulefilenameexa",
        "k32getmodulebasenamea", "k32enumprocessmodules",
        "getcomputernamew", "getcomputernamea", "gettempfilenamea",
        "getlocaleinfoex", "getphysicallyinstalledsystemmemory",
        "formatmessagea", "formatmessagew", "transactnamedpipe",
        "createnamedpipew", "waitnamedpipew", "comparefiletime",
        "filetimetosystemtime", "writeconsolea", "setconsoletitlea",
        "globallock", "globalunlock", "getcommandlinea",
        "getdateformata", "systemtimetofiletime", "getlocaltime",
        "exitprocess", "tryacquiresrwlockshared",
        "acquiresrwlockshared", "releasesrwlockshared",
        "getprocessaffinitymask", "tryacquiresrwlockexclusive",
        "initializesrwlock", "openprocess", "setpriorityclass",
        "createprocessw", "createprocessa", "rtlcapturecontext",
        "gettimezoneinformation", "getsystemdirectorya",
        "getsystemdirectoryw", "getfullpathnamew", "lstrcmpa",
        "getgeoinfoa", "acquiresrwlockexclusive",
        "releasesrwlockexclusive", "getusergeoid", "exitthread",
        // user32
        "loadbitmapw", "getpropa", "setpropa", "checkdlgbutton",
        "enablewindow", "isdlgbuttonchecked", "senddlgitemmessagew",
        "getdlgitem", "getrawinputdeviceinfow",
        "physicaltologicalpoint", "logicaltophysicalpoint",
        "getphysicalcursorpos", "screentoclient",
        "enumdisplaysettingsw", "setphysicalcursorpos",
        "mapvirtualkeyw", "getkeynametextw",
        "getkeyboardlayoutnamew", "activatekeyboardlayout",
        "monitorfromwindow", "getparent", "insertmenuitemw",
        "getsystemmenu", "drawmenubar", "mouse_event", "isiconic",
        "setwindowplacement", "flashwindowex",
        "systemparametersinfow", "intersectrect",
        "enumdisplaymonitors", "setclasslongptrw", "clienttoscreen",
        "invalidaterect", "getupdaterect", "releasedc", "enddialog",
        "getclassnamew", "enumwindows", "setforegroundwindow",
        "getdc", "setactivewindow", "drawtextw", "setfocus",
        "getwindowplacement", "getmonitorinfow",
        "getwindowthreadprocessid", "unregisterclassw",
        "enumdisplaydevicesw", "waitmessage", "sendinput",
        "beginpaint", "endpaint", "openclipboard", "closeclipboard",
        "setclipboarddata", "getkeyboardlayout", "emptyclipboard",
        "getclipboarddata", "charlowerbuffa", "getdesktopwindow",
        "loadimagew",
        // advapi32 / ole32 / dbghelp
        "systemfunction036", "cryptacquirecontexta",
        "cryptreleasecontext", "cryptgenrandom", "getusernamew",
        "buildsecuritydescriptorw", "buildexplicitaccesswithnamew",
        "convertstringsecuritydescriptortosecuritydescriptorw",
        "coinitialize", "couninitialize", "cotaskmemfree",
        "cocreateinstance", "propvariantclear", "clsidfromstring",
        "symgetsymfromaddr64", "symgetmoduleinfo64",
        "symfunctiontableaccess64", "symgetoptions",
        "symgetlinefromaddr64", "symsetoptions", "stackwalk64",
        "minidumpwritedump", "syminitialize", "symsetsearchpath",
        "symloadmodule64", "symgetmodulebase64",
        // bink: honest no-decoder model
        "binkgetframebuffersinfo", "binkgettrackid", "binksetmemory",
        "binkopendirectsound", "binksetsoundsystem", "binkdoframe",
        "binkdoframeasyncwait", "binkdoframeasync",
        "binkstartasyncthread", "binksetvolume", "binkgetrects",
        "binkpause", "binkopen", "binksetsoundtrack", "binkclose",
        "binkwait", "binknextframe",
        // setupapi / hid: honest empty device set
        "setupdidestroydeviceinfolist", "setupdigetclassdevsw",
        "setupdigetdeviceregistrypropertyw", "setupdienumdeviceinfo",
        "setupdienumdeviceinterfaces",
        "setupdigetdeviceinterfacedetailw",
        "hidd_getserialnumberstring", "hidd_getproductstring",
        "hidd_getmanufacturerstring", "hidd_setfeature",
        "hidd_getfeature", "hidd_freepreparseddata",
        "hidd_getpreparseddata", "hidd_gethidguid",
        "hidd_getattributes", "hidp_getvaluecaps",
        "hidp_getbuttoncaps", "hidp_getcaps",
        // shell / network / cert: honest offline failure
        "shcreatedirectoryexw", "shellexecutew", "shgetfolderpathw",
        "shellexecuteexw", "shreggetusvaluea", "internetopena",
        "internetopenurla", "internetgetconnectedstate",
        "internetclosehandle", "getipforwardtable",
        "certgetcertificatechain", "certverifycertificatechainpolicy",
        "certfreecertificatecontext", "certcreatecertificatecontext",
        "certopenstore", "certaddencodedcertificatetostore",
        "certfreecertificatechain", "enablethemedialogtexture",
        "reportfault", "getsavefilenamew",
        // gdi32 software-DC model
        "getstockobject", "getobjectw", "settextcolor",
        "setstretchbltmode", "stretchblt", "setbkmode", "deletedc",
        "getdevicecaps", "deleteobject", "createfontw",
        "createcompatibledc", "createcompatiblebitmap", "bitblt",
        "createdca", "extescape", "selectobject",
    };
    return set;
}

}  // namespace

bool hle_remaining_implemented(const std::string&,
                               const std::string& symbol) {
    return remaining_set().count(lower(symbol)) != 0;
}
HleCallResult hle_remaining_call(const std::string& dll_name,
                                 const std::string& symbol,
                                 const uint64_t args[12],
                                 uint64_t& return_value) {
    (void)dll_name;
    return_value = 0;
    const std::string sym = lower(symbol);
    auto ok = [&](uint64_t v) {
        return_value = v;
        return HleCallResult::kOk;
    };
    auto fail = [&](uint64_t v, uint32_t error) {
        hle_set_last_error(error);
        return_value = v;
        return HleCallResult::kHonestFailure;
    };
    if (!hle_remaining_implemented(dll_name, symbol))
        return HleCallResult::kUnimplemented;

    // ---- kernel32: time / date -------------------------------------
    if (sym == "getsystemtimeasfiletime")
        return ok(write_u64(args[0], uint64_t(filetime_now())) ? 0 : 0);
    if (sym == "getlocaltime") {
        fill_system_time(args[0], true);
        return ok(0);
    }
    if (sym == "comparefiletime") {
        int64_t a = 0, b = 0;
        if (args[0])
            std::memcpy(&a, reinterpret_cast<const void*>(
                                uintptr_t(args[0])), 8);
        if (args[1])
            std::memcpy(&b, reinterpret_cast<const void*>(
                                uintptr_t(args[1])), 8);
        return ok(uint64_t(int64_t(a < b ? -1 : a > b ? 1 : 0)));
    }
    if (sym == "filetimetosystemtime") {
        if (!args[0] || !args[1]) return ok(0);
        int64_t ft = 0;
        std::memcpy(&ft,
                    reinterpret_cast<const void*>(uintptr_t(args[0])),
                    8);
        std::time_t t =
            std::time_t((ft - 116444736000000000LL) / 10000000LL);
        std::tm tm {};
        gmtime_r(&t, &tm);
        uint16_t f[8] = {uint16_t(tm.tm_year + 1900),
                         uint16_t(tm.tm_mon + 1), uint16_t(tm.tm_wday),
                         uint16_t(tm.tm_mday), uint16_t(tm.tm_hour),
                         uint16_t(tm.tm_min), uint16_t(tm.tm_sec),
                         uint16_t((ft % 10000000LL) / 10000LL)};
        std::memcpy(reinterpret_cast<void*>(uintptr_t(args[1])), f,
                    16);
        return ok(1);
    }
    if (sym == "systemtimetofiletime")
        return ok(system_time_to_filetime(args[0], args[1]) ? 1 : 0);
    if (sym == "gettimezoneinformation") {
        if (args[0]) {
            auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[0]));
            std::memset(p, 0, 172);  // TIME_ZONE_INFORMATION
            std::time_t t = std::time(nullptr);
            std::tm local {};
            localtime_r(&t, &local);
            int32_t bias = 0;
#if defined(__linux__) || defined(__ANDROID__)
            bias = int32_t(-local.tm_gmtoff / 60);
#endif
            std::memcpy(p, &bias, 4);
            write_str(args[0] + 4, true, "Local Standard Time", 32);
            write_str(args[0] + 84, true, "Local Daylight Time", 32);
        }
        return ok(1);  // TIME_ZONE_ID_STANDARD
    }
    if (sym == "getdateformata") {
        // (locale, flags, SYSTEMTIME*, format, out, out_len)
        char buf[64];
        if (args[2]) {
            uint16_t f[8] = {};
            std::memcpy(f, reinterpret_cast<const void*>(
                               uintptr_t(args[2])), 16);
            std::snprintf(buf, sizeof buf, "%02u/%02u/%04u", f[1],
                          f[3], f[0]);
        } else {
            std::time_t t = std::time(nullptr);
            std::tm tm {};
            localtime_r(&t, &tm);
            std::snprintf(buf, sizeof buf, "%02d/%02d/%04d",
                          tm.tm_mon + 1, tm.tm_mday, tm.tm_year + 1900);
        }
        int n = write_str(args[4], false, buf, size_t(args[5]));
        return ok(n < 0 ? 0 : uint64_t(n + 1));
    }
    // ---- kernel32: string conversion / locale ----------------------
    if (sym == "multibytetowidechar") {
        // (cp, flags, src, src_len, dst, dst_len)
        int src_len = int32_t(args[3]);
        std::string src = read_cstr(
            args[2], false, src_len > 0 ? size_t(src_len) : 65536);
        if (src_len > 0) src.resize(std::min(src.size(),
                                             size_t(src_len)));
        int need = write_str(0, true, src, 0);
        if (!args[4] || args[5] == 0)
            return ok(uint64_t(need + (src_len < 0 ? 1 : 0)));
        int n = write_str(args[4], true, src, size_t(args[5]));
        if (n < 0) {
            hle_set_last_error(122);
            return ok(0);
        }
        return ok(uint64_t(n + (src_len < 0 ? 1 : 0)));
    }
    if (sym == "widechartomultibyte") {
        int src_len = int32_t(args[3]);
        std::string src = read_cstr(
            args[2], true, src_len > 0 ? size_t(src_len) : 65536);
        if (!args[4] || args[5] == 0)
            return ok(uint64_t(src.size() + (src_len < 0 ? 1 : 0)));
        int n = write_str(args[4], false, src, size_t(args[5]));
        if (n < 0) {
            hle_set_last_error(122);
            return ok(0);
        }
        return ok(uint64_t(n + (src_len < 0 ? 1 : 0)));
    }
    if (sym == "getlocaleinfow" || sym == "getlocaleinfoex") {
        // W: (locale, type, out, len)  Ex: (name, type, out, len)
        uint32_t type = uint32_t(args[1]) & 0xFFFF;
        const char* value = "";
        switch (type) {
            case 0x0002: value = "English"; break;
            case 0x0003: value = "EN"; break;
            case 0x0004: value = "English (United States)"; break;
            case 0x0007: value = "United States"; break;
            case 0x0008: value = "US"; break;
            case 0x000B: value = "."; break;
            case 0x000C: value = ","; break;
            case 0x000E: value = ","; break;
            case 0x001D: value = "/"; break;
            case 0x001E: value = ":"; break;
            case 0x0020: value = "M/d/yyyy"; break;
            case 0x0021: value = "dddd, MMMM d, yyyy"; break;
            case 0x1003: value = "h:mm:ss tt"; break;
            case 0x1004: value = "1252"; break;
            case 0x0059: value = "en"; break;
            case 0x005A: value = "US"; break;
            case 0x005C: value = "en-US"; break;
            default: value = "0"; break;
        }
        int n = write_str(args[2], true, value, size_t(args[3]));
        return ok(n < 0 ? 0 : uint64_t(n + 1));
    }
    if (sym == "getgeoinfoa") {
        const char* value = args[1] == 0x0005 ? "244" : "US";
        int n = write_str(args[2], false, value, size_t(args[3]));
        return ok(n < 0 ? 0 : uint64_t(n + 1));
    }
    if (sym == "getusergeoid") return ok(244);  // United States
    if (sym == "lstrcmpa") {
        std::string a = read_cstr(args[0], false);
        std::string b = read_cstr(args[1], false);
        int c = a.compare(b);
        return ok(uint64_t(int64_t(c < 0 ? -1 : c > 0 ? 1 : 0)));
    }
    if (sym == "formatmessagea" || sym == "formatmessagew") {
        bool wide = sym.back() == 'w';
        uint32_t flags = uint32_t(args[0]);
        std::string text;
        if (flags & 0x00000400) {  // FROM_STRING
            text = read_cstr(args[1], wide);
        } else {
            char buf[64];
            std::snprintf(buf, sizeof buf, "Error %u.",
                          uint32_t(args[2]));
            text = buf;
        }
        if (flags & 0x00000100) {  // ALLOCATE_BUFFER
            size_t bytes = wide ? (text.size() + 1) * 2
                                : text.size() + 1;
            void* mem = std::malloc(bytes);
            if (!mem) return ok(0);
            write_str(uint64_t(uintptr_t(mem)), wide, text,
                      wide ? bytes / 2 : bytes);
            write_u64(args[4], uint64_t(uintptr_t(mem)));
            return ok(uint64_t(text.size()));
        }
        int n = write_str(args[4], wide, text, size_t(args[5]));
        return ok(n < 0 ? 0 : uint64_t(n));
    }
    // ---- kernel32: SRW locks (real shared_mutex per guest ptr) -----
    if (sym == "initializesrwlock" ||
        sym.find("srwlock") != std::string::npos) {
        std::shared_ptr<std::shared_mutex> lock;
        {
            std::lock_guard<std::mutex> guard(g_m);
            auto& slot = g_srw[args[0]];
            if (!slot) slot = std::make_shared<std::shared_mutex>();
            lock = slot;
        }
        if (sym == "initializesrwlock") {
            if (args[0])
                std::memset(reinterpret_cast<void*>(uintptr_t(args[0])),
                            0, 8);
            return ok(0);
        }
        if (sym == "acquiresrwlockexclusive") lock->lock();
        else if (sym == "acquiresrwlockshared") lock->lock_shared();
        else if (sym == "releasesrwlockexclusive") lock->unlock();
        else if (sym == "releasesrwlockshared") lock->unlock_shared();
        else if (sym == "tryacquiresrwlockexclusive")
            return ok(lock->try_lock() ? 1 : 0);
        else if (sym == "tryacquiresrwlockshared")
            return ok(lock->try_lock_shared() ? 1 : 0);
        return ok(0);
    }
    if (sym == "initializeslisthead") {
        if (args[0])
            std::memset(reinterpret_cast<void*>(uintptr_t(args[0])), 0,
                        16);
        return ok(0);
    }
    // ---- kernel32: process / system --------------------------------
    if (sym == "globalmemorystatusex") {
        if (args[0]) {
            auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[0]));
            std::memset(p, 0, 64);
            write_u32(args[0], 64);
            write_u32(args[0] + 4, 50);  // dwMemoryLoad %
            const uint64_t total = 12ull << 30;
            write_u64(args[0] + 8, total);
            write_u64(args[0] + 16, total / 2);
            write_u64(args[0] + 24, total);
            write_u64(args[0] + 32, total / 2);
            write_u64(args[0] + 40, 4ull << 30);
            write_u64(args[0] + 48, 2ull << 30);
        }
        return ok(1);
    }
    if (sym == "getphysicallyinstalledsystemmemory")
        return ok(write_u64(args[0], 12ull << 20) ? 1 : 0);  // KB
    if (sym == "getprocessaffinitymask") {
        uint64_t mask = 0;
        unsigned cpus =
            std::max(1u, std::thread::hardware_concurrency());
        for (unsigned i = 0; i < cpus && i < 64; ++i) mask |= 1ull << i;
        write_u64(args[1], mask);
        write_u64(args[2], mask);
        return ok(1);
    }
    if (sym == "openprocess") {
#if defined(__linux__) || defined(__ANDROID__)
        if (int32_t(args[2]) == int32_t(getpid()))
            return ok(~uint64_t(0));
#endif
        return fail(0, 5);  // ERROR_ACCESS_DENIED: no other processes
    }
    if (sym == "setpriorityclass") return ok(1);
    if (sym == "createprocessa" || sym == "createprocessw")
        return fail(0, 50);  // ERROR_NOT_SUPPORTED: no child processes
    if (sym == "terminateprocess") {
        if (args[0] == ~uint64_t(0))
            throw HleGuestExit{int(args[1])};
        return fail(0, 5);
    }
    if (sym == "exitprocess") throw HleGuestExit{int(args[0])};
    if (sym == "exitthread") throw HleGuestExit{int(args[0])};
    if (sym == "terminatethread") return fail(0, 5);
    if (sym == "k32enumprocessmodules") {
        write_u64(args[1], 0x140000000ull);
        write_u32(args[3], 8);
        return ok(1);
    }
    if (sym == "k32getmoduleinformation") {
        write_u64(args[2], 0x140000000ull);       // lpBaseOfDll
        write_u32(args[2] + 8, 0x4000000);        // SizeOfImage
        write_u64(args[2] + 16, 0x1400CC7170ull); // EntryPoint
        return ok(1);
    }
    if (sym == "k32getmodulefilenameexa" ||
        sym == "k32getmodulebasenamea") {
        const char* name = sym.find("basename") != std::string::npos
                               ? "ROTTR.exe"
                               : "C:\\ROTTR\\ROTTR.exe";
        int n = write_str(args[2], false, name, size_t(args[3]));
        return ok(n < 0 ? 0 : uint64_t(n));
    }
    if (sym == "getcomputernamew" || sym == "getcomputernamea") {
        bool wide = sym.back() == 'w';
        uint32_t capacity = read_u32(args[1]);
        int n = write_str(args[0], wide, "ROTTR-PC", capacity);
        if (n < 0) {
            write_u32(args[1], 9);
            hle_set_last_error(234);
            return ok(0);
        }
        write_u32(args[1], uint32_t(n));
        return ok(1);
    }
    if (sym == "getstartupinfow") {
        if (args[0]) {
            std::memset(reinterpret_cast<void*>(uintptr_t(args[0])), 0,
                        104);
            write_u32(args[0], 104);
        }
        return ok(0);
    }
    if (sym == "getcommandlinea") {
        static const char* cmdline = "ROTTR.exe -nolauncher";
        return ok(uint64_t(uintptr_t(cmdline)));
    }
    if (sym == "setenvironmentvariablew") {
        std::string name = read_cstr(args[0], true);
        if (args[1]) {
            std::string value = read_cstr(args[1], true);
            setenv(name.c_str(), value.c_str(), 1);
        } else {
            unsetenv(name.c_str());
        }
        return ok(1);
    }
    // ---- kernel32: console (virtual, routed to debug log) ----------
    if (sym == "allocconsole" || sym == "freeconsole" ||
        sym == "setconsolescreenbuffersize" ||
        sym == "setconsoletitlea" || sym == "setstdhandle")
        return ok(1);
    if (sym == "getconsolewindow") return ok(0);
    if (sym == "getstdhandle")
        return ok(0x1000 + (uint32_t(args[0]) & 0xF));
    if (sym == "writeconsolea") {
        std::string text = read_cstr(args[1], false,
                                     size_t(args[2]));
        text.resize(std::min(text.size(), size_t(args[2])));
        hle_set_debug_string(text);
        write_u32(args[3], uint32_t(text.size()));
        return ok(1);
    }
    // ---- kernel32: paths / files misc ------------------------------
    if (sym == "lockfileex" || sym == "unlockfileex") return ok(1);
    if (sym == "globallock") return ok(args[0]);
    if (sym == "globalunlock") return ok(1);
    if (sym == "getsystemdirectorya" || sym == "getsystemdirectoryw") {
        bool wide = sym.back() == 'w';
        int n = write_str(args[0], wide, "C:\\Windows\\System32",
                          size_t(args[1]));
        return ok(n < 0 ? 25 : uint64_t(n));
    }
    if (sym == "getfullpathnamew") {
        std::string path = read_cstr(args[0], true);
        for (char& c : path)
            if (c == '/') c = '\\';
        if (!(path.size() >= 2 && path[1] == ':'))
            path = "C:\\ROTTR\\" + path;
        int n = write_str(args[2], true, path, size_t(args[1]));
        if (n < 0) return ok(uint64_t(path.size() + 1));
        if (args[3]) {
            size_t pos = path.find_last_of('\\');
            write_u64(args[3],
                      args[2] + (pos == std::string::npos
                                     ? 0
                                     : (pos + 1) * 2));
        }
        return ok(uint64_t(n));
    }
    if (sym == "searchpathw") {
        // (path, file, ext, out_len, out, file_part)
        std::string file = read_cstr(args[1], true);
        std::string ext = read_cstr(args[2], true);
        if (!ext.empty() && file.find('.') == std::string::npos)
            file += ext;
        std::string root = hle_game_root();
        std::string host = root + "/" + file;
        struct stat st {};
        if (root.empty() || stat(host.c_str(), &st) != 0) {
            hle_set_last_error(2);
            return ok(0);
        }
        std::string guest = "C:\\ROTTR\\" + file;
        int n = write_str(args[4], true, guest, size_t(args[3]));
        if (n < 0) return ok(uint64_t(guest.size() + 1));
        if (args[5]) write_u64(args[5], args[4] + 9 * 2);
        return ok(uint64_t(n));
    }
    if (sym == "gettempfilenamea") {
        // (path, prefix, unique, out)
        std::string prefix = read_cstr(args[1], false);
        uint32_t unique = uint32_t(args[2]);
        if (unique == 0)
            unique = uint32_t(std::chrono::steady_clock::now()
                                  .time_since_epoch()
                                  .count() &
                              0xFFFF) |
                     1;
        char name[64];
        std::snprintf(name, sizeof name, "%s%04X.tmp",
                      prefix.substr(0, 3).c_str(), unique & 0xFFFF);
        std::string guest = "C:\\ROTTR\\Temp\\" + std::string(name);
        std::string root = hle_game_root();
        if (!root.empty()) {
            std::string dir = root + "/Temp";
            mkdir(dir.c_str(), 0755);
            FILE* f = std::fopen((dir + "/" + name).c_str(), "wb");
            if (f) std::fclose(f);
        }
        write_str(args[3], false, guest, 260);
        return ok(unique);
    }
    // ---- kernel32: named pipes (honest: no pipe server) ------------
    if (sym == "createnamedpipew") {
        hle_set_last_error(50);
        return ok(~uint64_t(0));  // INVALID_HANDLE_VALUE
    }
    if (sym == "waitnamedpipew" || sym == "transactnamedpipe" ||
        sym == "setnamedpipehandlestate") {
        hle_set_last_error(2);
        return ok(0);
    }
    // ---- kernel32: exception plumbing (no guest unwinding) ---------
    if (sym == "rtllookupfunctionentry" ||
        sym == "rtlvirtualunwind")
        return ok(0);  // no unwind entry: documented NULL result
    if (sym == "rtlcapturecontext") {
        if (args[0])
            std::memset(reinterpret_cast<void*>(uintptr_t(args[0])), 0,
                        1232);  // CONTEXT x64
        return ok(0);
    }
    if (sym == "unhandledexceptionfilter") return ok(0);
    if (sym == "setunhandledexceptionfilter") {
        std::lock_guard<std::mutex> guard(g_m);
        uint64_t prev = g_unhandled_filter;
        g_unhandled_filter = args[0];
        return ok(prev);
    }
    // ---- user32: display / monitor ---------------------------------
    if (sym == "enumdisplaysettingsw") {
        int32_t mode = int32_t(args[1]);
        if (mode != 0 && mode != -1 && mode != -2) {
            hle_set_last_error(87);
            return ok(0);
        }
        if (args[2]) {
            auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[2]));
            std::memset(p, 0, 220);  // DEVMODEW
            write_str(args[2], true, "ROTTR Display", 32);
            uint16_t dm_size = 220;
            std::memcpy(p + 68, &dm_size, 2);
            uint32_t fields = 0x00080000 | 0x00100000 | 0x00400000 |
                              0x00040000;  // PELSWIDTH/HEIGHT/FREQ/BPP
            std::memcpy(p + 72, &fields, 4);
            write_u32(args[2] + 168, 32);  // dmBitsPerPel
            write_u32(args[2] + 172, uint32_t(hle_screen_width()));
            write_u32(args[2] + 176, uint32_t(hle_screen_height()));
            write_u32(args[2] + 184, 120);  // dmDisplayFrequency
        }
        return ok(1);
    }
    if (sym == "enumdisplaydevicesw") {
        if (args[0] != 0) {
            hle_set_last_error(87);
            return ok(0);
        }
        if (args[2]) {
            auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[2]));
            uint32_t cb = read_u32(args[2]);
            std::memset(p, 0, cb ? std::min(cb, 840u) : 840);
            write_u32(args[2], 840);
            write_str(args[2] + 4, true, "\\\\.\\DISPLAY1", 32);
            write_str(args[2] + 68, true, "Adreno 825", 128);
            write_u32(args[2] + 324, 1 | 4);  // ACTIVE | PRIMARY
            write_str(args[2] + 328, true, "MONITOR\\ROTTR", 128);
        }
        return ok(1);
    }
    if (sym == "monitorfromwindow") return ok(1);
    if (sym == "getmonitorinfow") {
        if (!args[1]) return ok(0);
        auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[1]));
        uint32_t cb = read_u32(args[1]);
        std::memset(p, 0, cb ? std::min(cb, 104u) : 40);
        write_u32(args[1], cb ? cb : 40);
        write_u32(args[1] + 12, uint32_t(hle_screen_width()));
        write_u32(args[1] + 16, uint32_t(hle_screen_height()));
        write_u32(args[1] + 28, uint32_t(hle_screen_width()));
        write_u32(args[1] + 32, uint32_t(hle_screen_height()));
        write_u32(args[1] + 36, 1);  // MONITORINFOF_PRIMARY
        if (cb >= 104) write_str(args[1] + 40, true, "\\\\.\\DISPLAY1", 32);
        return ok(1);
    }
    if (sym == "enumdisplaymonitors") {
        auto runner = hle_crt_guest_call_runner();
        if (!runner) return HleCallResult::kUnimplemented;
        static int32_t rect[4];
        rect[0] = 0; rect[1] = 0;
        rect[2] = hle_screen_width(); rect[3] = hle_screen_height();
        uint64_t cont = runner(args[2], 1 /*monitor*/,
                               uint64_t(uintptr_t(rect)), 0, args[3]);
        return ok(cont ? 1 : 0);
    }
    if (sym == "enumwindows") {
        auto runner = hle_crt_guest_call_runner();
        auto handles = hle_window_handles();
        if (handles.empty()) return ok(1);
        if (!runner) return HleCallResult::kUnimplemented;
        for (uint64_t hwnd : handles)
            if (!runner(args[0], hwnd, args[1], 0, 0)) return ok(0);
        return ok(1);
    }
    // ---- user32: window state --------------------------------------
    if (sym == "getparent") return ok(0);
    if (sym == "getdesktopwindow") return ok(0xDE5709);
    if (sym == "isiconic") return ok(0);
    if (sym == "enablewindow") {
        std::lock_guard<std::mutex> guard(g_m);
        int prev = g_window_enabled.count(args[0])
                       ? g_window_enabled[args[0]]
                       : 1;
        g_window_enabled[args[0]] = args[1] ? 1 : 0;
        return ok(prev ? 0 : 1);  // returns previous DISABLED state
    }
    if (sym == "setforegroundwindow" || sym == "setactivewindow" ||
        sym == "setfocus")
        return ok(args[0]);
    if (sym == "flashwindowex") return ok(0);
    if (sym == "setwindowplacement") return ok(1);
    if (sym == "getwindowplacement") {
        if (args[1]) {
            auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[1]));
            std::memset(p, 0, 44);  // WINDOWPLACEMENT
            write_u32(args[1], 44);
            write_u32(args[1] + 8, 1);  // SW_SHOWNORMAL
            write_u32(args[1] + 36, uint32_t(hle_screen_width()));
            write_u32(args[1] + 40, uint32_t(hle_screen_height()));
        }
        return ok(1);
    }
    if (sym == "getwindowthreadprocessid") {
        write_u32(args[1], 1);
        return ok(1);
    }
    if (sym == "unregisterclassw") return ok(1);
    if (sym == "getclassnamew") {
        int n = write_str(args[1], true, "ROTTRWindow",
                          size_t(args[2]));
        return ok(n < 0 ? 0 : uint64_t(n));
    }
    if (sym == "setclasslongptrw") {
        std::lock_guard<std::mutex> guard(g_m);
        auto key = std::make_pair(args[0], int64_t(int32_t(args[1])));
        uint64_t prev = g_class_longs[key];
        g_class_longs[key] = args[2];
        return ok(prev);
    }
    if (sym == "systemparametersinfow") {
        if (args[0] == 0x0030 && args[2]) {  // SPI_GETWORKAREA
            write_u32(args[2], 0);
            write_u32(args[2] + 4, 0);
            write_u32(args[2] + 8, uint32_t(hle_screen_width()));
            write_u32(args[2] + 12, uint32_t(hle_screen_height()));
        } else if (args[2]) {
            write_u32(args[2], 0);
        }
        return ok(1);
    }
    if (sym == "invalidaterect") return ok(1);
    if (sym == "getupdaterect") return ok(0);  // no pending update
    if (sym == "waitmessage") {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return ok(1);
    }
    // ---- user32: coordinates (fullscreen identity) ------------------
    if (sym == "screentoclient" || sym == "clienttoscreen" ||
        sym == "physicaltologicalpoint" ||
        sym == "logicaltophysicalpoint")
        return ok(1);
    if (sym == "getphysicalcursorpos") {
        int x = 0, y = 0;
        hle_mouse_pos(x, y);
        write_u32(args[0], uint32_t(x));
        write_u32(args[0] + 4, uint32_t(y));
        return ok(1);
    }
    if (sym == "setphysicalcursorpos") {
        hle_set_mouse_pos(int32_t(args[0]), int32_t(args[1]));
        return ok(1);
    }
    if (sym == "intersectrect") {
        if (!args[0] || !args[1] || !args[2]) return ok(0);
        int32_t a[4], b[4];
        std::memcpy(a, reinterpret_cast<const void*>(uintptr_t(args[1])), 16);
        std::memcpy(b, reinterpret_cast<const void*>(uintptr_t(args[2])), 16);
        int32_t r[4] = {std::max(a[0], b[0]), std::max(a[1], b[1]),
                        std::min(a[2], b[2]), std::min(a[3], b[3])};
        if (r[2] <= r[0] || r[3] <= r[1]) {
            std::memset(reinterpret_cast<void*>(uintptr_t(args[0])), 0, 16);
            return ok(0);
        }
        std::memcpy(reinterpret_cast<void*>(uintptr_t(args[0])), r, 16);
        return ok(1);
    }
    // ---- user32: keyboard / input injection -------------------------
    if (sym == "getkeyboardlayout") return ok(0x04090409);
    if (sym == "activatekeyboardlayout") return ok(0x04090409);
    if (sym == "getkeyboardlayoutnamew") {
        write_str(args[0], true, "00000409", 10);
        return ok(1);
    }
    if (sym == "mapvirtualkeyw") return ok(args[0] & 0xFF);
    if (sym == "getkeynametextw") {
        int n = write_str(args[1], true, "Key", size_t(args[2]));
        return ok(n < 0 ? 0 : uint64_t(n));
    }
    if (sym == "mouse_event") {
        uint32_t flags = uint32_t(args[0]);
        if (flags & 0x0001)  // MOVE (absolute model when ABSOLUTE set)
            hle_set_mouse_pos(int32_t(args[1]), int32_t(args[2]));
        if (flags & 0x0002) hle_set_key_state(0x01, true);
        if (flags & 0x0004) hle_set_key_state(0x01, false);
        if (flags & 0x0008) hle_set_key_state(0x02, true);
        if (flags & 0x0010) hle_set_key_state(0x02, false);
        if (flags & 0x0020) hle_set_key_state(0x04, true);
        if (flags & 0x0040) hle_set_key_state(0x04, false);
        return ok(0);
    }
    if (sym == "sendinput") {
        // INPUT x64 is 40 bytes: type, pad, union.
        uint32_t count = uint32_t(args[0]);
        for (uint32_t i = 0; i < count && args[1]; ++i) {
            uint64_t p = args[1] + i * 40;
            uint32_t type = read_u32(p);
            if (type == 1) {  // INPUT_KEYBOARD: wVk at +8, flags +12
                uint16_t vk = uint16_t(read_u32(p + 8) & 0xFFFF);
                uint32_t flags = read_u32(p + 12);
                hle_set_key_state(vk, !(flags & 0x0002));
            } else if (type == 0) {  // INPUT_MOUSE
                uint32_t flags = read_u32(p + 20);
                if (flags & 0x0001)
                    hle_set_mouse_pos(int32_t(read_u32(p + 8)),
                                      int32_t(read_u32(p + 12)));
            }
        }
        return ok(count);
    }
    if (sym == "getrawinputdeviceinfow") {
        hle_set_last_error(87);
        return ok(0xFFFFFFFFull);
    }
    // ---- user32: props / dialog / menu ------------------------------
    if (sym == "setpropa") {
        std::lock_guard<std::mutex> guard(g_m);
        g_props[{args[0], read_cstr(args[1], false)}] = args[2];
        return ok(1);
    }
    if (sym == "getpropa") {
        std::lock_guard<std::mutex> guard(g_m);
        auto it = g_props.find({args[0], read_cstr(args[1], false)});
        return ok(it == g_props.end() ? 0 : it->second);
    }
    if (sym == "checkdlgbutton") {
        std::lock_guard<std::mutex> guard(g_m);
        g_dlg_checks[{args[0], int(args[1])}] = uint32_t(args[2]);
        return ok(1);
    }
    if (sym == "isdlgbuttonchecked") {
        std::lock_guard<std::mutex> guard(g_m);
        auto it = g_dlg_checks.find({args[0], int(args[1])});
        return ok(it == g_dlg_checks.end() ? 0 : it->second);
    }
    if (sym == "getdlgitem") return ok(0);
    if (sym == "senddlgitemmessagew") return ok(0);
    if (sym == "enddialog") return ok(1);
    if (sym == "getsystemmenu") return ok(0x4D454E55);
    if (sym == "insertmenuitemw" || sym == "drawmenubar")
        return ok(1);
    // ---- user32: DC / paint / text ----------------------------------
    if (sym == "getdc") return ok(0xDC0001);
    if (sym == "releasedc") return ok(1);
    if (sym == "beginpaint") {
        if (args[1]) {
            auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[1]));
            std::memset(p, 0, 72);  // PAINTSTRUCT x64
            write_u64(args[1], 0xDC0001);
            write_u32(args[1] + 20, uint32_t(hle_screen_width()));
            write_u32(args[1] + 24, uint32_t(hle_screen_height()));
        }
        return ok(0xDC0001);
    }
    if (sym == "endpaint") return ok(1);
    if (sym == "drawtextw") {
        int32_t count = int32_t(args[2]);
        std::string text = read_cstr(
            args[1], true, count > 0 ? size_t(count) : 4096);
        hle_set_debug_string(text);
        return ok(16);  // one line at the model font height
    }
    if (sym == "loadbitmapw" || sym == "loadimagew")
        return ok(next_token());
    if (sym == "charlowerbuffa") {
        if (args[0]) {
            char* p = reinterpret_cast<char*>(uintptr_t(args[0]));
            for (uint32_t i = 0; i < uint32_t(args[1]) && p[i]; ++i)
                p[i] = char(std::tolower((unsigned char)p[i]));
        }
        return ok(args[1]);
    }
    // ---- user32: clipboard (in-memory text) -------------------------
    if (sym == "openclipboard" || sym == "closeclipboard")
        return ok(1);
    if (sym == "emptyclipboard") {
        std::lock_guard<std::mutex> guard(g_m);
        g_clipboard_text.clear();
        g_clipboard_handle = 0;
        return ok(1);
    }
    if (sym == "setclipboarddata") {
        std::lock_guard<std::mutex> guard(g_m);
        if (args[0] == 1)  // CF_TEXT
            g_clipboard_text = read_cstr(args[1], false);
        else if (args[0] == 13)  // CF_UNICODETEXT
            g_clipboard_text = read_cstr(args[1], true);
        else
            return ok(0);
        g_clipboard_handle = next_token();
        return ok(g_clipboard_handle);
    }
    if (sym == "getclipboarddata") {
        std::lock_guard<std::mutex> guard(g_m);
        if (g_clipboard_text.empty()) return ok(0);
        if (args[0] == 1) {
            static thread_local std::string storage;
            storage = g_clipboard_text;
            return ok(uint64_t(uintptr_t(storage.c_str())));
        }
        if (args[0] == 13) {
            static thread_local std::vector<uint16_t> storage;
            storage.clear();
            for (char c : g_clipboard_text)
                storage.push_back(uint16_t((unsigned char)c));
            storage.push_back(0);
            return ok(uint64_t(uintptr_t(storage.data())));
        }
        return ok(0);
    }
    // ---- advapi32: random / identity --------------------------------
    if (sym == "systemfunction036" || sym == "cryptgenrandom") {
        uint64_t buf = sym == "systemfunction036" ? args[0] : args[2];
        size_t len = size_t(sym == "systemfunction036" ? args[1]
                                                       : args[1]);
        if (!buf) return ok(0);
        bool filled = false;
#if defined(__linux__) || defined(__ANDROID__)
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) {
            size_t done = 0;
            while (done < len) {
                ssize_t n = read(fd, reinterpret_cast<char*>(
                                         uintptr_t(buf)) + done,
                                 len - done);
                if (n <= 0) break;
                done += size_t(n);
            }
            close(fd);
            filled = done == len;
        }
#endif
        if (!filled) {
            auto* p = reinterpret_cast<uint8_t*>(uintptr_t(buf));
            uint64_t x = uint64_t(std::chrono::steady_clock::now()
                                      .time_since_epoch()
                                      .count()) ^
                         0x9E3779B97F4A7C15ull;
            for (size_t i = 0; i < len; ++i) {
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                p[i] = uint8_t(x >> 32);
            }
        }
        return ok(1);
    }
    if (sym == "cryptacquirecontexta") {
        write_u64(args[0], next_token());
        return ok(1);
    }
    if (sym == "cryptreleasecontext") return ok(1);
    if (sym == "getusernamew") {
        uint32_t capacity = read_u32(args[1]);
        int n = write_str(args[0], true, "Player", capacity);
        if (n < 0) {
            write_u32(args[1], 7);
            hle_set_last_error(122);
            return ok(0);
        }
        write_u32(args[1], uint32_t(n + 1));
        return ok(1);
    }
    if (sym == "buildexplicitaccesswithnamew") {
        if (args[0])
            std::memset(reinterpret_cast<void*>(uintptr_t(args[0])), 0,
                        48);  // EXPLICIT_ACCESS_W
        return ok(0);
    }
    if (sym == "buildsecuritydescriptorw") return ok(50);
    if (sym == "convertstringsecuritydescriptortosecuritydescriptorw") {
        hle_set_last_error(50);
        return ok(0);
    }
    // ---- ole32 --------------------------------------------------------
    if (sym == "coinitialize") return ok(0);  // S_OK
    if (sym == "couninitialize") return ok(0);
    if (sym == "cotaskmemfree") {
        std::free(reinterpret_cast<void*>(uintptr_t(args[0])));
        return ok(0);
    }
    if (sym == "cocreateinstance")
        return fail(0x80040154ull, 0);  // CLASS_E_CLASSNOTAVAILABLE
    if (sym == "propvariantclear") {
        if (args[0])
            std::memset(reinterpret_cast<void*>(uintptr_t(args[0])), 0,
                        24);
        return ok(0);
    }
    if (sym == "clsidfromstring") {
        std::string s = read_cstr(args[0], true);
        unsigned d1 = 0, d2 = 0, d3 = 0;
        unsigned b[8] = {};
        int matched = std::sscanf(
            s.c_str(), "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}", &d1,
            &d2, &d3, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5],
            &b[6], &b[7]);
        if (matched != 11 || !args[1])
            return fail(0x800401F3ull, 0);  // CO_E_CLASSSTRING
        auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[1]));
        std::memcpy(p, &d1, 4);
        uint16_t v2 = uint16_t(d2), v3 = uint16_t(d3);
        std::memcpy(p + 4, &v2, 2);
        std::memcpy(p + 6, &v3, 2);
        for (int i = 0; i < 8; ++i) p[8 + i] = uint8_t(b[i]);
        return ok(0);
    }
    // ---- dbghelp: no symbols in the AOT bundle -----------------------
    if (sym == "syminitialize" || sym == "symsetsearchpath")
        return ok(1);
    if (sym == "symsetoptions") {
        std::lock_guard<std::mutex> guard(g_m);
        uint32_t prev = g_sym_options;
        g_sym_options = uint32_t(args[0]);
        return ok(prev);
    }
    if (sym == "symgetoptions") {
        std::lock_guard<std::mutex> guard(g_m);
        return ok(g_sym_options);
    }
    if (sym.rfind("sym", 0) == 0 || sym == "stackwalk64" ||
        sym == "minidumpwritedump") {
        hle_set_last_error(126);  // ERROR_MOD_NOT_FOUND: no symbols
        return ok(0);
    }
    // ---- bink: honest no-decoder (movies skipped by the game) -------
    if (sym.rfind("bink", 0) == 0) {
        if (sym == "binkopen" || sym == "binkopendirectsound")
            hle_set_debug_string(
                "Bink movie skipped: no decoder in AOT runtime");
        return ok(0);
    }
    // ---- setupapi / hid: honest empty device set ---------------------
    if (sym == "setupdigetclassdevsw") return ok(next_token());
    if (sym == "setupdidestroydeviceinfolist") return ok(1);
    if (sym.rfind("setupdi", 0) == 0) {
        hle_set_last_error(259);  // ERROR_NO_MORE_ITEMS
        return ok(0);
    }
    if (sym == "hidd_gethidguid") {
        // {4D1E55B2-F16F-11CF-88CB-001111000030}
        static const uint8_t guid[16] = {0xB2, 0x55, 0x1E, 0x4D,
                                         0x6F, 0xF1, 0xCF, 0x11,
                                         0x88, 0xCB, 0x00, 0x11,
                                         0x11, 0x00, 0x00, 0x30};
        if (args[0])
            std::memcpy(reinterpret_cast<void*>(uintptr_t(args[0])),
                        guid, 16);
        return ok(0);
    }
    if (sym.rfind("hidd_", 0) == 0) return ok(0);  // no HID device
    if (sym.rfind("hidp_", 0) == 0)
        return ok(0xC0110001ull);  // HIDP_STATUS_INVALID_PREPARSED_DATA
    // ---- shell32 ------------------------------------------------------
    if (sym == "shcreatedirectoryexw") {
        std::string guest = read_cstr(args[1], true);
        std::string root = hle_game_root();
        if (!root.empty()) {
            std::string rel = guest;
            for (char& c : rel)
                if (c == '\\') c = '/';
            size_t pos = rel.find("ROTTR/");
            if (pos != std::string::npos) rel = rel.substr(pos + 6);
            std::string cur = root;
            size_t start = 0;
            while (start < rel.size()) {
                size_t slash = rel.find('/', start);
                std::string part = rel.substr(
                    start, slash == std::string::npos
                               ? std::string::npos
                               : slash - start);
                if (!part.empty() && part != "." && part != "..") {
                    cur += "/" + part;
                    mkdir(cur.c_str(), 0755);
                }
                if (slash == std::string::npos) break;
                start = slash + 1;
            }
        }
        return ok(0);  // ERROR_SUCCESS
    }
    if (sym == "shgetfolderpathw") {
        // CSIDL_PERSONAL=5 (Documents), CSIDL_APPDATA=26, profile=40
        const char* path = args[1] == 26
                               ? "C:\\Users\\Player\\AppData\\Roaming"
                               : "C:\\Users\\Player\\Documents";
        write_str(args[3], true, path, 260);
        return ok(0);  // S_OK
    }
    if (sym == "shellexecutew") return ok(31);  // SE_ERR_NOASSOC
    if (sym == "shellexecuteexw") {
        hle_set_last_error(50);
        return ok(0);
    }
    if (sym == "shreggetusvaluea") return ok(2);  // not found
    // ---- wininet / crypt32: honest offline failure -------------------
    if (sym.rfind("internet", 0) == 0) {
        hle_set_last_error(12007);  // ERROR_INTERNET_NAME_NOT_RESOLVED
        return ok(0);
    }
    if (sym.rfind("cert", 0) == 0) {
        hle_set_last_error(50);
        return ok(0);
    }
    if (sym == "getipforwardtable") {
        if (!args[0]) {
            write_u32(args[1], 4);
            return ok(122);  // ERROR_INSUFFICIENT_BUFFER
        }
        write_u32(args[0], 0);  // zero routes in the offline model
        return ok(0);
    }
    if (sym == "enablethemedialogtexture") return ok(0);  // S_OK
    if (sym == "reportfault") return ok(0);
    if (sym == "getsavefilenamew") return ok(0);  // user cancelled
    // ---- gdi32 software-DC model --------------------------------------
    if (sym == "getstockobject") return ok(0x570000 + args[0]);
    if (sym == "createcompatibledc" || sym == "createdca" ||
        sym == "createcompatiblebitmap" || sym == "createfontw")
        return ok(next_token());
    if (sym == "deletedc" || sym == "deleteobject") return ok(1);
    if (sym == "selectobject") {
        std::lock_guard<std::mutex> guard(g_m);
        uint64_t prev = g_selected_object;
        g_selected_object = args[1];
        return ok(prev ? prev : 0x570000);
    }
    if (sym == "getobjectw") {
        // BITMAP: type, width, height, widthBytes, planes, bpp, bits
        if (args[2] && args[1] >= 24) {
            auto* p = reinterpret_cast<uint8_t*>(uintptr_t(args[2]));
            std::memset(p, 0, 32);
            write_u32(args[2] + 4, uint32_t(hle_screen_width()));
            write_u32(args[2] + 8, uint32_t(hle_screen_height()));
            write_u32(args[2] + 12,
                      uint32_t(hle_screen_width() * 4));
            uint16_t planes = 1, bpp = 32;
            std::memcpy(p + 16, &planes, 2);
            std::memcpy(p + 18, &bpp, 2);
            return ok(24);
        }
        return ok(24);
    }
    if (sym == "getdevicecaps") {
        switch (args[1]) {
            case 8: return ok(uint64_t(hle_screen_width()));   // HORZRES
            case 10: return ok(uint64_t(hle_screen_height())); // VERTRES
            case 12: return ok(32);                            // BITSPIXEL
            case 14: return ok(1);                             // PLANES
            case 88: case 90: return ok(96);                   // LOGPIXELS
            case 116: return ok(120);                          // VREFRESH
            default: return ok(0);
        }
    }
    if (sym == "settextcolor") {
        std::lock_guard<std::mutex> guard(g_m);
        uint32_t prev = g_text_color;
        g_text_color = uint32_t(args[1]);
        return ok(prev);
    }
    if (sym == "setbkmode") {
        std::lock_guard<std::mutex> guard(g_m);
        uint32_t prev = g_bk_mode;
        g_bk_mode = uint32_t(args[1]);
        return ok(prev);
    }
    if (sym == "setstretchbltmode") {
        std::lock_guard<std::mutex> guard(g_m);
        uint32_t prev = g_stretch_mode;
        g_stretch_mode = uint32_t(args[1]);
        return ok(prev);
    }
    if (sym == "bitblt" || sym == "stretchblt") return ok(1);
    if (sym == "extescape") return ok(0);

    return HleCallResult::kUnimplemented;
}

}  // namespace rottr::aot
