#include "hle_crt.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "hle_extra.h"

namespace rottr::aot {
namespace {

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}
bool is_crt_dll(const std::string& dll) {
    std::string d = lower(dll);
    return d.rfind("api-ms-win-crt-", 0) == 0 || d == "ucrtbase.dll" ||
           d == "vcruntime140.dll" || d == "msvcp140.dll" ||
           d == "msvcr120.dll" || d == "msvcrt.dll";
}
thread_local int g_errno = 0;
HleGuestCallRunner g_guest_call = nullptr;

char* cp(uint64_t p) { return reinterpret_cast<char*>(uintptr_t(p)); }
const char* ccp(uint64_t p) {
    return reinterpret_cast<const char*>(uintptr_t(p));
}
uint16_t* wp(uint64_t p) {
    return reinterpret_cast<uint16_t*>(uintptr_t(p));
}
const uint16_t* cwp(uint64_t p) {
    return reinterpret_cast<const uint16_t*>(uintptr_t(p));
}
void* vp(uint64_t p) { return reinterpret_cast<void*>(uintptr_t(p)); }
uint64_t addr(const void* p) { return uint64_t(uintptr_t(p)); }
double darg(const uint64_t xmm[4], int i) {
    double d; std::memcpy(&d, &xmm[i], 8); return d;
}
float farg(const uint64_t xmm[4], int i) {
    float f; uint32_t u = uint32_t(xmm[i]); std::memcpy(&f, &u, 4);
    return f;
}
void dret(uint64_t& xmm_return, double d) {
    std::memcpy(&xmm_return, &d, 8);
}
void fret(uint64_t& xmm_return, float f) {
    uint32_t u; std::memcpy(&u, &f, 4); xmm_return = u;
}
bool write_mem(uint64_t p, const void* src, size_t n) {
    if (!p) return false;
    std::memcpy(vp(p), src, n);
    return true;
}
template <typename T> bool write_val(uint64_t p, T v) {
    return write_mem(p, &v, sizeof(T));
}
std::string read_wide(uint64_t p, size_t max = 4096) {
    std::string out;
    if (!p) return out;
    const uint16_t* w = cwp(p);
    for (size_t i = 0; i < max && w[i]; ++i) {
        uint32_t c = w[i];
        if (c >= 0xD800 && c < 0xDC00 && w[i + 1] >= 0xDC00 &&
            w[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (w[i + 1] - 0xDC00);
            ++i;
        }
        if (c < 0x80) out.push_back(char(c));
        else if (c < 0x800) {
            out.push_back(char(0xC0 | (c >> 6)));
            out.push_back(char(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(char(0xE0 | (c >> 12)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(char(0x80 | (c & 0x3F)));
        } else {
            out.push_back(char(0xF0 | (c >> 18)));
            out.push_back(char(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(char(0x80 | (c & 0x3F)));
        }
    }
    return out;
}
size_t wide_len(uint64_t p) {
    if (!p) return 0;
    const uint16_t* w = cwp(p);
    size_t n = 0;
    while (w[n]) ++n;
    return n;
}
int wide_cmp(uint64_t a, uint64_t b, bool icase, size_t limit) {
    const uint16_t* x = cwp(a);
    const uint16_t* y = cwp(b);
    if (!x || !y) return x == y ? 0 : (x ? 1 : -1);
    for (size_t i = 0; i < limit; ++i) {
        uint32_t cx = x[i], cy = y[i];
        if (icase) {
            cx = uint32_t(std::tolower(int(cx)));
            cy = uint32_t(std::tolower(int(cy)));
        }
        if (cx != cy) return cx < cy ? -1 : 1;
        if (!cx) return 0;
    }
    return 0;
}
// Guest FILE* values are host FILE* (guest VAs are host pointers in
// this runtime). stdin/stdout/stderr get real host streams so
// __acrt_iob_func(0..2) behaves; game file IO goes through fopen
// under the game root mapping done by the caller-visible path.
std::mutex g_stream_mutex;
std::unordered_set<uint64_t> g_open_streams;
uint64_t register_stream(FILE* f) {
    if (!f) return 0;
    std::lock_guard<std::mutex> lock(g_stream_mutex);
    g_open_streams.insert(addr(f));
    return addr(f);
}
FILE* stream_of(uint64_t p) {
    if (!p) return nullptr;
    if (p == addr(stdin) || p == addr(stdout) || p == addr(stderr))
        return reinterpret_cast<FILE*>(uintptr_t(p));
    std::lock_guard<std::mutex> lock(g_stream_mutex);
    return g_open_streams.count(p)
               ? reinterpret_cast<FILE*>(uintptr_t(p))
               : nullptr;
}
std::string g_game_root_crt;
}  // namespace

void hle_crt_set_guest_call_runner(HleGuestCallRunner runner) {
    g_guest_call = runner;
}
HleGuestCallRunner hle_crt_guest_call_runner() { return g_guest_call; }
int hle_crt_errno() { return g_errno; }
size_t hle_crt_open_streams() {
    std::lock_guard<std::mutex> lock(g_stream_mutex);
    return g_open_streams.size();
}

namespace {
// Path mapping mirrors hle_runtime: C:\ROTTR\... and relative
// paths resolve under the game root when one is set through
// hle_set_game_root (kept in sync by hle_crt_set_game_root below
// via the shared setter wrapper in hle_runtime.cpp).
std::string map_path(const std::string& guest) {
    std::string p = guest;
    for (char& c : p) if (c == '\\') c = '/';
    // Strip drive letter.
    if (p.size() > 2 && p[1] == ':' && p[2] == '/') p = p.substr(3);
    else if (!p.empty() && p[0] == '/') p = p.substr(1);
    // Drop leading ROTTR component (game root already points there).
    if (lower(p).rfind("rottr/", 0) == 0) p = p.substr(6);
    if (g_game_root_crt.empty()) return guest;
    if (p.empty()) return g_game_root_crt;
    return g_game_root_crt + "/" + p;
}
FILE* crt_fopen(const std::string& guest_path, const std::string& mode) {
    std::string host = map_path(guest_path);
    FILE* f = std::fopen(host.c_str(), mode.c_str());
    if (!f && host != guest_path) f = std::fopen(guest_path.c_str(),
                                                mode.c_str());
    if (!f) g_errno = errno ? errno : 2;
    return f;
}
}  // namespace
namespace {
// Symbols deliberately NOT implemented: guest exception unwinding
// (__CxxFrameHandler3, __C_specific_handler, _CxxThrowException,
// __std_exception_*, __std_terminate, __std_type_info_name),
// setjmp/longjmp over translated frames, _purecall. Returning a
// fake result from any of these corrupts guest state silently;
// they stay counted misses until unwinding lands.
bool crt_unimplemented_forever(const std::string& sym) {
    static const std::unordered_set<std::string> set = {
        "__c_specific_handler", "__cxxframehandler3",
        "_cxxthrowexception", "__std_terminate",
        "__std_exception_copy", "__std_exception_destroy",
        "__std_type_info_name", "longjmp", "__intrinsic_setjmp",
        "_purecall",
    };
    return set.count(lower(sym)) != 0;
}
bool msvcp_implemented(const std::string& sym) {
    if (hle_is_data_import(sym)) return true;
    static const char* kPrefixes[] = {
        "??0?$basic_streambuf@", "??1?$basic_streambuf@",
        "??0?$basic_ios@", "??1?$basic_ios@",
        "??0?$basic_ostream@", "??1?$basic_ostream@",
        "??0?$basic_istream@", "??1?$basic_istream@",
        "??0?$basic_iostream@", "??1?$basic_iostream@",
        "??0_Locinfo@std@@", "??1_Locinfo@std@@",
        "??0facet@locale@std@@", "??1facet@locale@std@@",
        "??4?$_Yarn@D@std@@", "?c_str@?$_Yarn@D@std@@",
        "?_Fiopen@std@@", "?_BADOFF@std@@",
        "?_Ios_base_dtor@ios_base@std@@",
        "?good@ios_base@std@@", "?bad@ios_base@std@@",
        "??Bios_base@std@@", "?getloc@ios_base@std@@",
        "?setstate@?$basic_ios@", "?getloc@?$basic_streambuf@",
        "?gptr@?$basic_streambuf@", "?pptr@?$basic_streambuf@",
        "?_Gninc@?$basic_streambuf@", "?_Pninc@?$basic_streambuf@",
        "?_Init@?$basic_streambuf@", "?gbump@?$basic_streambuf@",
        "?pbump@?$basic_streambuf@", "?sputc@?$basic_streambuf@",
        "?sputn@?$basic_streambuf@", "?xsgetn@?$basic_streambuf@",
        "?xsputn@?$basic_streambuf@", "?uflow@?$basic_streambuf@",
        "?sync@?$basic_streambuf@", "?showmanyc@?$basic_streambuf@",
        "?setbuf@?$basic_streambuf@", "?imbue@?$basic_streambuf@",
        "?_Lock@?$basic_streambuf@", "?_Unlock@?$basic_streambuf@",
        "?write@?$basic_ostream@", "?put@?$basic_ostream@",
        "?flush@?$basic_ostream@", "?_Osfx@?$basic_ostream@",
        "??6?$basic_ostream@", "?read@?$basic_istream@",
        "?seekg@?$basic_istream@", "?tellg@?$basic_istream@",
        "?_Makeloc@_Locimp@locale@std@@",
        "?_New_Locimp@_Locimp@locale@std@@",
        "?_Init@locale@std@@", "?_Getgloballocale@locale@std@@",
        "?_Getcat@?$ctype@", "?_Getcat@?$codecvt@",
        "?_Getcoll@_Locinfo@std@@",
    };
    for (const char* p : kPrefixes)
        if (sym.rfind(p, 0) == 0) return true;
    return false;
}
const std::unordered_set<std::string>& crt_set() {
    static const std::unordered_set<std::string> set = {
        // math (FP dispatch)
        "sin","asin","acos","asinf","fmodf","cos","tan","atan2",
        "_isnan","ldexp","_finite","expf","logf","ceil","log",
        "roundf","log2f","pow","log10","atan","exp",
        "__setusermatherr","floor","sqrt","ceilf","tanhf","atanf",
        "sqrtf","floorf","atan2f","fmod","sinf","powf","log10f",
        "cosf","fabs","acosf","tanf","fabsf","sinh","cosh","tanh",
        "sinhf","coshf","log2","round","trunc","truncf","fmodl",
        // string / ctype
        "isalnum","wcsncpy_s","_wcsdup","wcscoll","_wcsicoll",
        "strcspn","strspn","strcmp","isxdigit","_strdup","_strlwr",
        "wcsncpy","wcsncat_s","strlen","strcat","wcscat_s","strcpy",
        "strncat","strtok","tolower","strcat_s","strncmp","strncpy",
        "strpbrk","isalpha","strncpy_s","wcscpy_s","strtok_s",
        "isdigit","isspace","toupper","wcscat","wcscmp","wcslen",
        "_wcsicmp","strcpy_s","_stricmp","_strnicmp","memset",
        "memcpy","memcmp","strchr","strrchr","strstr","memmove",
        "memchr","wcsrchr","wcscpy","wcsncat","strnlen","wcsnlen",
        "iswalpha","iswdigit","iswspace","towlower","towupper",
        // convert
        "wcstoul","atoi","atol","atof","strtod","strtol","strtoull",
        "_strtoui64","_itoa_s","_atoi64","_i64toa","mbstowcs_s",
        "wcstombs","_itoa","strtoul","strtof","wcstod","_i64toa_s",
        "_ui64toa_s","_ultoa_s","mbstowcs","wcstombs_s",
        // heap
        "free","malloc","realloc","_set_new_mode","calloc",
        "_aligned_malloc","_aligned_free",
        // utility
        "rand","abs","qsort","srand","labs","llabs","div","ldiv",
        // time
        "clock","_localtime64_s","strftime","_ftime64_s",
        "_mktime64","_time64","_ftime64","time","_gmtime64_s",
        "localtime","gmtime","mktime","difftime",
        // locale / environment
        "localeconv","_configthreadlocale","getenv","setlocale",
        "_strcoll","_strxfrm",
        // filesystem
        "_wstat64","_unlock_file","_waccess","_lock_file",
        "_fullpath","_wremove","remove","rename","_wrename",
        "_access","_stat64",
        // stdio
        "puts","__stdio_common_vsnwprintf_s","_wfsopen",
        "__stdio_common_vsprintf_s","__p__commode",
        "__stdio_common_vswprintf_s","_set_fmode",
        "__stdio_common_vsscanf","__stdio_common_vfscanf","fwrite",
        "ftell","fseek","fread","fopen","fflush","fclose",
        "__stdio_common_vswprintf","_wfopen",
        "__stdio_common_vsprintf","fputs","__stdio_common_vswscanf",
        "_dup2","__stdio_common_vfprintf","__acrt_iob_func",
        "__stdio_common_vsprintf_p","__stdio_common_vfprintf_s",
        "_get_stream_buffer_pointers","fgetc","fgetpos","fputc",
        "fsetpos","_fseeki64","setvbuf","_isatty","_fileno",
        "ungetc","__stdio_common_vsnprintf_s","printf","fprintf",
        "sprintf","snprintf","_ftelli64","rewind","feof","ferror",
        "clearerr","fgets","fgetws","fputws","_wfopen_s","fopen_s",
        // runtime startup / exit
        "_endthreadex","terminate","signal",
        "_set_invalid_parameter_handler","set_terminate",
        "_beginthread","_endthread","_configure_narrow_argv",
        "exit","_initialize_narrow_environment",
        "_initialize_onexit_table","_register_onexit_function",
        "_crt_atexit","_cexit","_seh_filter_exe","_set_app_type",
        "_get_narrow_winmain_command_line","_beginthreadex",
        "abort","_control87","_initterm","_initterm_e","_c_exit",
        "_register_thread_local_exe_atexit_callback","_wassert",
        "_exit","atexit","_invalid_parameter_noinfo_noreturn",
        "_errno","__errno","_get_errno","_set_errno",
        // vcruntime
        "__vcrt_initializecriticalsectionex",
    };
    return set;
}
}  // namespace

bool hle_crt_implemented(const std::string& dll_name,
                         const std::string& symbol) {
    if (!is_crt_dll(dll_name)) return false;
    if (crt_unimplemented_forever(symbol)) return false;
    if (lower(dll_name) == "msvcp140.dll")
        return msvcp_implemented(symbol);
    return crt_set().count(lower(symbol)) != 0;
}
void hle_crt_set_game_root(const std::string& host_dir) {
    g_game_root_crt = host_dir;
}

namespace {
// ---- guest va_list printf ---------------------------------------
// Win64 va_list is a pointer to 8-byte argument slots; FP variadic
// args travel in the integer slot as their bit pattern.
struct VaList {
    const uint64_t* slots;
    size_t index = 0;
    uint64_t next() { return slots ? slots[index++] : 0; }
};
// Format one conversion with host snprintf. `spec` is the full
// %-spec (narrow). Returns formatted text.
std::string format_one(const std::string& spec, VaList& va, bool wide_fmt) {
    // Classify conversion + length.
    char conv = spec.back();
    bool long_double = false;
    int length = 0;  // 0 int, 1 long, 2 ll, 3 size_t/ptr
    for (size_t i = 1; i + 1 < spec.size(); ++i) {
        if (spec[i] == 'l') ++length;
        if (spec[i] == 'z' || spec[i] == 't' || spec[i] == 'j')
            length = 3;
        if (spec[i] == 'L') long_double = true;
        if (spec[i] == 'I' && spec.substr(i, 3) == "I64") length = 2;
        if (spec[i] == 'I' && spec.substr(i, 3) == "I32") length = 0;
    }
    // Width/precision may come from '*' args.
    std::string norm = "%";
    size_t i = 1;
    while (i + 1 < spec.size() &&
           std::strchr("-+ #0'", spec[i])) norm += spec[i++];
    if (i + 1 < spec.size() && spec[i] == '*') {
        norm += std::to_string(int32_t(va.next()));
        ++i;
    } else {
        while (i + 1 < spec.size() && std::isdigit((unsigned char)spec[i]))
            norm += spec[i++];
    }
    if (i + 1 < spec.size() && spec[i] == '.') {
        norm += '.';
        ++i;
        if (i + 1 < spec.size() && spec[i] == '*') {
            norm += std::to_string(int32_t(va.next()));
            ++i;
        } else {
            while (i + 1 < spec.size() &&
                   std::isdigit((unsigned char)spec[i]))
                norm += spec[i++];
        }
    }
    char buf[1024];
    if (conv == '%') return "%";
    if (conv == 'c' || conv == 'C') {
        uint64_t v = va.next();
        bool wide_char = (conv == 'C') || length >= 1;
        if (wide_fmt && conv == 'c') wide_char = false;
        if (wide_char) {
            std::string s = read_wide(addr(&v), 1);
            // v holds the wchar value itself, not a pointer.
            uint16_t w = uint16_t(v);
            uint64_t wp_ = addr(&w);
            s = read_wide(wp_, 1);
            return s.empty() ? std::string(1, char(v)) : s;
        }
        return std::string(1, char(v));
    }
    if (conv == 's' || conv == 'S') {
        uint64_t p = va.next();
        bool wide_str = (conv == 'S') || length >= 1;
        if (wide_fmt) wide_str = (conv == 's' && length == 0) ||
                                 (conv == 'S' ? false : wide_str);
        if (!p) return "(null)";
        std::string s = wide_str ? read_wide(p) : std::string(ccp(p));
        // Apply precision truncation + width padding manually.
        return s;
    }
    if (conv == 'p') {
        uint64_t v = va.next();
        std::snprintf(buf, sizeof buf, "%p", vp(v));
        return buf;
    }
    if (std::strchr("fFeEgGaA", conv)) {
        uint64_t bits = va.next();
        double d;
        std::memcpy(&d, &bits, 8);
        std::string f = norm + conv;
        std::snprintf(buf, sizeof buf, f.c_str(), d);
        return buf;
    }
    if (conv == 'n') {
        va.next();
        return "";
    }
    // Integer conversions.
    uint64_t v = va.next();
    std::string f = norm;
    if (length >= 2) f += "ll";
    else if (length == 1) f += "l";
    f += conv;
    if (std::strchr("di", conv)) {
        if (length >= 2)
            std::snprintf(buf, sizeof buf, f.c_str(), (long long)v);
        else if (length == 1)
            std::snprintf(buf, sizeof buf, f.c_str(), (long)v);
        else
            std::snprintf(buf, sizeof buf, f.c_str(), int32_t(v));
    } else {
        if (length >= 2)
            std::snprintf(buf, sizeof buf, f.c_str(),
                          (unsigned long long)v);
        else if (length == 1)
            std::snprintf(buf, sizeof buf, f.c_str(),
                          (unsigned long)v);
        else
            std::snprintf(buf, sizeof buf, f.c_str(), uint32_t(v));
    }
    (void)long_double;
    return buf;
}
std::string guest_vformat(const std::string& fmt, uint64_t va_ptr,
                          bool wide_fmt) {
    VaList va{reinterpret_cast<const uint64_t*>(uintptr_t(va_ptr))};
    std::string out;
    for (size_t i = 0; i < fmt.size();) {
        if (fmt[i] != '%') { out += fmt[i++]; continue; }
        size_t j = i + 1;
        while (j < fmt.size() &&
               !std::strchr("diouxXeEfFgGaAcCsSpn%", fmt[j]))
            ++j;
        if (j >= fmt.size()) { out += fmt.substr(i); break; }
        out += format_one(fmt.substr(i, j - i + 1), va, wide_fmt);
        i = j + 1;
    }
    return out;
}
int guest_vscan(const std::string& input, const std::string& fmt,
                uint64_t va_ptr, bool wide_fmt) {
    VaList va{reinterpret_cast<const uint64_t*>(uintptr_t(va_ptr))};
    size_t pos = 0;
    int assigned = 0;
    auto skip_ws = [&] {
        while (pos < input.size() &&
               std::isspace((unsigned char)input[pos])) ++pos;
    };
    for (size_t i = 0; i < fmt.size();) {
        if (std::isspace((unsigned char)fmt[i])) {
            skip_ws();
            while (i < fmt.size() &&
                   std::isspace((unsigned char)fmt[i])) ++i;
            continue;
        }
        if (fmt[i] != '%') {
            if (pos < input.size() && input[pos] == fmt[i]) ++pos;
            else break;
            ++i;
            continue;
        }
        size_t j = i + 1;
        bool suppress = false;
        if (j < fmt.size() && fmt[j] == '*') { suppress = true; ++j; }
        int width = -1;
        if (j < fmt.size() && std::isdigit((unsigned char)fmt[j])) {
            width = 0;
            while (j < fmt.size() &&
                   std::isdigit((unsigned char)fmt[j]))
                width = width * 10 + (fmt[j++] - '0');
        }
        int length = 0;
        while (j < fmt.size() && std::strchr("hlztjL", fmt[j])) {
            if (fmt[j] == 'l') ++length;
            if (fmt[j] == 'z' || fmt[j] == 't') length = 3;
            ++j;
        }
        if (j >= fmt.size()) break;
        char conv = fmt[j];
        i = j + 1;
        if (conv == '%') {
            skip_ws();
            if (pos < input.size() && input[pos] == '%') ++pos;
            else break;
            continue;
        }
        uint64_t dst = suppress ? 0 : va.next();
        if (conv == 'c') {
            int n = width > 0 ? width : 1;
            if (pos >= input.size()) break;
            int take = std::min<int>(n, int(input.size() - pos));
            if (dst) std::memcpy(cp(dst), input.data() + pos, take);
            pos += take;
            if (!suppress) ++assigned;
            continue;
        }
        skip_ws();
        if (pos >= input.size()) break;
        const char* begin = input.c_str() + pos;
        char* end = nullptr;
        if (conv == 's' || conv == 'S') {
            size_t start = pos;
            while (pos < input.size() &&
                   !std::isspace((unsigned char)input[pos]) &&
                   (width < 0 || int(pos - start) < width))
                ++pos;
            if (pos == start) break;
            bool wide_str = wide_fmt ? (conv == 's') : (conv == 'S' || length >= 1);
            if (dst) {
                if (wide_str) {
                    uint16_t* w = wp(dst);
                    for (size_t k = start; k < pos; ++k)
                        w[k - start] = uint16_t(input[k]);
                    w[pos - start] = 0;
                } else {
                    std::memcpy(cp(dst), input.data() + start,
                                pos - start);
                    cp(dst)[pos - start] = 0;
                }
            }
            if (!suppress) ++assigned;
            continue;
        }
        if (std::strchr("fFeEgGaA", conv)) {
            double d = std::strtod(begin, &end);
            if (end == begin) break;
            if (dst) {
                if (length >= 1) write_val<double>(dst, d);
                else write_val<float>(dst, float(d));
            }
            pos += size_t(end - begin);
            if (!suppress) ++assigned;
            continue;
        }
        int base = conv == 'x' || conv == 'X' ? 16
                   : conv == 'o' ? 8 : conv == 'i' ? 0 : 10;
        unsigned long long uv = std::strtoull(begin, &end, base);
        if (end == begin) break;
        // strtoull handles a leading '-' by negation, matching scanf.
        if (dst) {
            if (length >= 2) write_val<uint64_t>(dst, uv);
            else if (length == 1) write_val<uint32_t>(dst, uint32_t(uv));
            else if (length == 3) write_val<uint64_t>(dst, uv);
            else write_val<uint32_t>(dst, uint32_t(uv));
        }
        pos += size_t(end - begin);
        if (!suppress) ++assigned;
    }
    return assigned;
}
}  // namespace

namespace {
// ---- MSVCP locale / iostream state ------------------------------
struct LocimpState {
    int refs = 1;
    std::string name = "C";
    std::map<std::string, uint64_t> facets;  // facet key -> object
};
struct FacetState { int refs = 0; };
struct IosState {
    int state = 0;        // iostate bits: eof=1 fail=2 bad=4
    int except = 0;
    int fmtflags = 0x201; // dec | skipws-ish defaults set at ctor
    int64_t prec = 6;
    int64_t wide = 0;
    uint64_t streambuf = 0;
    uint64_t locimp = 0;
    uint64_t tie = 0;
};
std::mutex g_msvcp_state_mutex;
std::unordered_map<uint64_t, std::shared_ptr<LocimpState>> g_locimps;
std::unordered_map<uint64_t, std::shared_ptr<FacetState>> g_facets;
std::unordered_map<uint64_t, std::shared_ptr<IosState>> g_ios;
std::unordered_map<uint64_t, std::string> g_yarns;
uint64_t g_global_locimp = 0;

uint64_t new_locimp(const std::string& name) {
    auto state = std::make_shared<LocimpState>();
    state->name = name;
    // Guest-visible object: one word holding a magic + refs so a
    // guest read of _Locimp fields never sees garbage pointers.
    uint64_t* obj = new uint64_t[8]();
    obj[0] = 0x4C4F43494D500001ull;  // "LOCIMP"
    obj[1] = 1;
    std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
    g_locimps[addr(obj)] = state;
    return addr(obj);
}
uint64_t global_locimp() {
    {
        std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
        if (g_global_locimp) return g_global_locimp;
    }
    uint64_t loc = new_locimp("C");
    std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
    if (!g_global_locimp) g_global_locimp = loc;
    return g_global_locimp;
}
uint64_t facet_for(uint64_t locimp, const std::string& key) {
    std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
    auto it = g_locimps.find(locimp);
    if (it == g_locimps.end()) {
        // Unknown locimp (guest-constructed): register on the fly.
        auto state = std::make_shared<LocimpState>();
        g_locimps[locimp] = state;
        it = g_locimps.find(locimp);
    }
    auto fit = it->second->facets.find(key);
    if (fit != it->second->facets.end()) return fit->second;
    uint64_t* obj = new uint64_t[8]();
    obj[0] = 0x4641434554000001ull;  // "FACET"
    g_facets[addr(obj)] = std::make_shared<FacetState>();
    it->second->facets[key] = addr(obj);
    return addr(obj);
}
std::shared_ptr<IosState> ios_for(uint64_t self, bool create) {
    std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
    auto it = g_ios.find(self);
    if (it != g_ios.end()) return it->second;
    if (!create) return nullptr;
    auto state = std::make_shared<IosState>();
    state->locimp = 0;  // filled lazily (global locale)
    g_ios[self] = state;
    return state;
}
// basic_streambuf field accessors (MSVC x64 layout, see header).
struct StreambufFields {
    uint64_t* gfirst; uint64_t* gnext; int32_t* gcount;
    uint64_t* pfirst; uint64_t* pnext; int32_t* pcount;
    uint64_t* plocale;
};
StreambufFields sb_fields(uint64_t self) {
    uint8_t* base = reinterpret_cast<uint8_t*>(uintptr_t(self));
    return {reinterpret_cast<uint64_t*>(base + 8),
            reinterpret_cast<uint64_t*>(base + 16),
            reinterpret_cast<int32_t*>(base + 24),
            reinterpret_cast<uint64_t*>(base + 32),
            reinterpret_cast<uint64_t*>(base + 40),
            reinterpret_cast<int32_t*>(base + 48),
            reinterpret_cast<uint64_t*>(base + 56)};
}
void sb_init(uint64_t self) {
    if (!self) return;
    auto f = sb_fields(self);
    *f.gfirst = *f.gnext = *f.pfirst = *f.pnext = 0;
    *f.gcount = *f.pcount = 0;
    *f.plocale = global_locimp();
}
// Virtual call through the guest vtable when the slot holds a
// guest VA and a guest-call runner is bound; returns false when
// the slot is a host/data-object slot (base-class behaviour).
bool sb_virtual(uint64_t self, int slot, uint64_t a, uint64_t b,
                uint64_t c, uint64_t& result) {
    if (!self || !g_guest_call) return false;
    uint64_t vtable = *reinterpret_cast<uint64_t*>(uintptr_t(self));
    if (!vtable) return false;
    uint64_t fn = reinterpret_cast<uint64_t*>(uintptr_t(vtable))[slot];
    // Guest VAs live in the image (0x140000000-based) or thunk
    // token space; host pointers do not. Only dispatch guest VAs.
    if (fn < 0x100000000ull || fn >= 0x800000000000ull) return false;
    result = g_guest_call(fn, self, a, b, c);
    return true;
}
// Base xsgetn: copy from get area, pull through uflow when empty.
// elem = 1 (char) or 2 (wchar). Returns elements read.
int64_t sb_xsgetn(uint64_t self, uint64_t dst, int64_t count,
                  int elem) {
    if (!self || !dst || count <= 0) return 0;
    auto f = sb_fields(self);
    int64_t done = 0;
    while (done < count) {
        if (*f.gcount > 0 && *f.gnext) {
            int64_t take = std::min<int64_t>(*f.gcount, count - done);
            std::memcpy(cp(dst) + done * elem, cp(*f.gnext),
                        size_t(take * elem));
            *f.gnext += uint64_t(take * elem);
            *f.gcount -= int32_t(take);
            done += take;
            continue;
        }
        // Get area empty: uflow (virtual slot 3) must refill or
        // return EOF. Never report EOF from an empty area alone.
        uint64_t ch = 0;
        bool called = sb_virtual(self, 3, 0, 0, 0, ch);
        if (!called) {
            // Base uflow: nothing buffered -> EOF.
            break;
        }
        if (int32_t(ch) == -1) break;  // EOF
        if (elem == 1) cp(dst)[done] = char(ch);
        else wp(dst)[done] = uint16_t(ch);
        ++done;
    }
    return done;
}
int64_t sb_xsputn(uint64_t self, uint64_t src, int64_t count,
                  int elem) {
    if (!self || !src || count <= 0) return 0;
    auto f = sb_fields(self);
    int64_t done = 0;
    while (done < count) {
        if (*f.pcount > 0 && *f.pnext) {
            int64_t take = std::min<int64_t>(*f.pcount, count - done);
            std::memcpy(cp(*f.pnext), cp(src) + done * elem,
                        size_t(take * elem));
            *f.pnext += uint64_t(take * elem);
            *f.pcount -= int32_t(take);
            done += take;
            continue;
        }
        uint64_t ch = elem == 1 ? uint8_t(cp(src)[done])
                                : wp(src)[done];
        uint64_t res = 0;
        if (!sb_virtual(self, 1, ch, 0, 0, res)) break;  // overflow
        if (int32_t(res) == -1) break;
        ++done;
    }
    return done;
}
bool sb_is_wide(const std::string& sym) {
    return sym.find("@_WU") != std::string::npos;
}
}  // namespace

namespace {
std::mutex g_crt_misc_mutex;
std::vector<uint64_t> g_atexit_funcs;
std::map<uint64_t, std::vector<uint64_t>> g_onexit_tables;
uint64_t g_signal_handlers[32] = {};
uint64_t g_terminate_handler = 0;
uint64_t g_invalid_param_handler = 0;
uint32_t g_rand_state = 1;
int g_app_type = 0;
char g_command_line[] = "ROTTR.exe -nolauncher";
std::string g_locale_name = "C";
struct LconvStorage {
    char* decimal_point; char* thousands_sep; char* grouping;
    char* int_curr_symbol; char* currency_symbol; char* mon_decimal_point;
    char* mon_thousands_sep; char* mon_grouping; char* positive_sign;
    char* negative_sign; char int_frac_digits; char frac_digits;
    char p_cs_precedes; char p_sep_by_space; char n_cs_precedes;
    char n_sep_by_space; char p_sign_posn; char n_sign_posn;
    char* int_n_cs_precedes; // padding-ish tail, never read by guest
};
char g_empty_str[] = "";
char g_dot_str[] = ".";
LconvStorage g_lconv = {g_dot_str, g_empty_str, g_empty_str,
                        g_empty_str, g_empty_str, g_dot_str,
                        g_empty_str, g_empty_str, g_empty_str,
                        g_empty_str, 127, 127, 127, 127, 127, 127,
                        127, 127, nullptr};
thread_local uint64_t g_thread_exit_code = 0;

}  // namespace

HleCallResult hle_crt_call_fp(const std::string& dll_name,
                              const std::string& symbol,
                              const uint64_t args[12],
                              const uint64_t xmm_args[4],
                              uint64_t& return_value,
                              uint64_t& xmm_return) {
    return_value = 0;
    if (!hle_crt_implemented(dll_name, symbol))
        return HleCallResult::kUnimplemented;
    const std::string sym = lower(symbol);
    auto ok = [&](uint64_t v) {
        return_value = v;
        return HleCallResult::kOk;
    };
    // ---- MSVCP (mangled, case-sensitive) -------------------------
    if (lower(dll_name) == "msvcp140.dll") {
        const std::string& s = symbol;
        if (hle_is_data_import(s))
            return ok(hle_data_object_address(dll_name, s));
        bool wide = sb_is_wide(s);
        int elem = wide ? 2 : 1;
        auto starts = [&](const char* p) {
            return s.rfind(p, 0) == 0;
        };
        if (starts("??0?$basic_streambuf@")) {
            sb_init(args[0]);
            // Vtable: data-object slots return 0 visibly; derived
            // guest ctors overwrite with their own vtable.
            write_val<uint64_t>(args[0], hle_data_object_address(
                dll_name, wide ? "??_7?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@6B@"
                               : "??_7?$basic_streambuf@DU?$char_traits@D@std@@@std@@6B@"));
            return ok(args[0]);
        }
        if (starts("??1?$basic_streambuf@")) return ok(0);
        if (starts("?_Init@?$basic_streambuf@")) {
            sb_init(args[0]);
            return ok(0);
        }
        if (starts("?_Lock@?$basic_streambuf@") ||
            starts("?_Unlock@?$basic_streambuf@"))
            return ok(0);
        if (starts("?gptr@?$basic_streambuf@"))
            return ok(*sb_fields(args[0]).gnext);
        if (starts("?pptr@?$basic_streambuf@"))
            return ok(*sb_fields(args[0]).pnext);
        if (starts("?_Gninc@?$basic_streambuf@")) {
            auto f = sb_fields(args[0]);
            if (--*f.gcount < 0) return ok(0);
            uint64_t p = *f.gnext;
            *f.gnext += uint64_t(elem);
            return ok(p);
        }
        if (starts("?_Pninc@?$basic_streambuf@")) {
            auto f = sb_fields(args[0]);
            if (--*f.pcount < 0) return ok(0);
            uint64_t p = *f.pnext;
            *f.pnext += uint64_t(elem);
            return ok(p);
        }
        if (starts("?gbump@?$basic_streambuf@")) {
            auto f = sb_fields(args[0]);
            *f.gnext += uint64_t(int64_t(int32_t(args[1])) * elem);
            *f.gcount -= int32_t(args[1]);
            return ok(0);
        }
        if (starts("?pbump@?$basic_streambuf@")) {
            auto f = sb_fields(args[0]);
            *f.pnext += uint64_t(int64_t(int32_t(args[1])) * elem);
            *f.pcount -= int32_t(args[1]);
            return ok(0);
        }
        if (starts("?getloc@?$basic_streambuf@"))
            return ok(*sb_fields(args[0]).plocale);
        if (starts("?imbue@?$basic_streambuf@")) {
            // args[1] points at a locale (one Locimp*).
            if (args[1])
                *sb_fields(args[0]).plocale =
                    *reinterpret_cast<uint64_t*>(uintptr_t(args[1]));
            return ok(0);
        }
        if (starts("?setbuf@?$basic_streambuf@")) {
            uint64_t res = 0;
            if (sb_virtual(args[0], 9, args[1], args[2], 0, res))
                return ok(res);
            return ok(args[0]);  // base setbuf returns this
        }
        if (starts("?sync@?$basic_streambuf@")) {
            uint64_t res = 0;
            if (sb_virtual(args[0], 10, 0, 0, 0, res)) return ok(res);
            return ok(0);
        }
        if (starts("?showmanyc@?$basic_streambuf@"))
            return ok(uint64_t(int64_t(*sb_fields(args[0]).gcount)));
        if (starts("?uflow@?$basic_streambuf@")) {
            auto f = sb_fields(args[0]);
            if (*f.gcount > 0 && *f.gnext) {
                uint64_t ch = elem == 1 ? uint8_t(*cp(*f.gnext))
                                         : *wp(*f.gnext);
                *f.gnext += uint64_t(elem);
                --*f.gcount;
                return ok(ch);
            }
            return ok(uint64_t(int64_t(-1)));  // EOF
        }
        if (starts("?xsgetn@?$basic_streambuf@"))
            return ok(uint64_t(sb_xsgetn(args[0], args[1],
                                         int64_t(args[2]), elem)));
        if (starts("?xsputn@?$basic_streambuf@"))
            return ok(uint64_t(sb_xsputn(args[0], args[1],
                                         int64_t(args[2]), elem)));
        if (starts("?sputc@?$basic_streambuf@")) {
            auto f = sb_fields(args[0]);
            if (*f.pcount > 0 && *f.pnext) {
                if (elem == 1) *cp(*f.pnext) = char(args[1]);
                else *wp(*f.pnext) = uint16_t(args[1]);
                *f.pnext += uint64_t(elem);
                --*f.pcount;
                return ok(args[1] & (elem == 1 ? 0xFF : 0xFFFF));
            }
            uint64_t res = 0;
            if (sb_virtual(args[0], 1, args[1], 0, 0, res))
                return ok(res);
            return ok(uint64_t(int64_t(-1)));
        }
        if (starts("?sputn@?$basic_streambuf@"))
            return ok(uint64_t(sb_xsputn(args[0], args[1],
                                         int64_t(args[2]), elem)));
        // ios_base / basic_ios
        if (starts("??0?$basic_ios@") || starts("??0?$basic_ostream@") ||
            starts("??0?$basic_istream@") ||
            starts("??0?$basic_iostream@")) {
            auto state = ios_for(args[0], true);
            state->state = 0;
            state->except = 0;
            state->fmtflags = 0x200 | 0x001;  // dec | skipws
            state->prec = 6;
            state->wide = 0;
            state->streambuf = args[1];
            state->locimp = global_locimp();
            write_val<uint64_t>(args[0], hle_data_object_address(
                dll_name, "??_7ios_base@std@@6B@"));
            return ok(args[0]);
        }
        if (starts("??1?$basic_ios@") || starts("??1?$basic_ostream@") ||
            starts("??1?$basic_istream@") ||
            starts("??1?$basic_iostream@") ||
            starts("?_Ios_base_dtor@ios_base@std@@")) {
            std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
            g_ios.erase(args[0]);
            return ok(0);
        }
        if (starts("?good@ios_base@std@@")) {
            auto st = ios_for(args[0], false);
            return ok(st && st->state == 0 ? 1 : 0);
        }
        if (starts("?bad@ios_base@std@@")) {
            auto st = ios_for(args[0], false);
            return ok(st && (st->state & 4) ? 1 : 0);
        }
        if (starts("??Bios_base@std@@")) {
            auto st = ios_for(args[0], false);
            return ok(st && !(st->state & 6) ? 1 : 0);
        }
        if (starts("?getloc@ios_base@std@@")) {
            auto st = ios_for(args[0], true);
            return ok(st->locimp ? st->locimp : global_locimp());
        }
        if (starts("?setstate@?$basic_ios@")) {
            auto st = ios_for(args[0], true);
            st->state |= int32_t(args[1]);
            return ok(0);
        }
        // ostream output
        if (starts("?write@?$basic_ostream@") ||
            starts("?put@?$basic_ostream@") ||
            starts("?flush@?$basic_ostream@") ||
            starts("?_Osfx@?$basic_ostream@") ||
            starts("??6?$basic_ostream@")) {
            auto st = ios_for(args[0], true);
            uint64_t sb = st->streambuf;
            if (starts("?flush@") || starts("?_Osfx@")) {
                if (sb) {
                    uint64_t res = 0;
                    sb_virtual(sb, 10, 0, 0, 0, res);
                }
                return ok(args[0]);
            }
            if (!sb) { st->state |= 4; return ok(args[0]); }
            if (starts("?write@")) {
                int64_t n = sb_xsputn(sb, args[1], int64_t(args[2]),
                                      elem);
                if (n < int64_t(args[2])) st->state |= 4;
                return ok(args[0]);
            }
            if (starts("?put@")) {
                uint64_t ch = args[1];
                int64_t n = sb_xsputn(sb, addr(&ch), 1, elem);
                if (n < 1) st->state |= 4;
                return ok(args[0]);
            }
            // operator<< overloads: distinguish by mangled arg type.
            std::string text;
            if (s.find("@P6A") != std::string::npos) {
                // Manipulator function pointer: guest code.
                if (g_guest_call && args[1] >= 0x100000000ull)
                    g_guest_call(args[1], args[0], 0, 0, 0);
                return ok(args[0]);
            } else if (s.find("@PEBX@") != std::string::npos) {
                char buf[32];
                std::snprintf(buf, sizeof buf, "%p", vp(args[1]));
                text = buf;
            } else if (s.find("@_K@") != std::string::npos) {
                text = std::to_string(args[1]);
            } else if (s.find("@K@") != std::string::npos) {
                text = std::to_string(uint32_t(args[1]));
            } else if (s.find("@I@") != std::string::npos) {
                text = std::to_string(uint32_t(args[1]));
            } else if (s.find("@G@") != std::string::npos) {
                text = std::to_string(uint16_t(args[1]));
            } else {  // @H@ int and anything else integer-like
                text = std::to_string(int32_t(args[1]));
            }
            // fmtflags: hex=0x800? MSVC: hex 0x800, oct 0x400,
            // showbase 0x8, uppercase 0x4. Reformat integers.
            bool is_int = s.find("@PEBX@") == std::string::npos;
            if (is_int && (st->fmtflags & 0xC00)) {
                char buf[40];
                bool hex = (st->fmtflags & 0x800) != 0;
                std::snprintf(buf, sizeof buf,
                              hex ? ((st->fmtflags & 0x4) ? "%s%llX"
                                                          : "%s%llx")
                                  : "%s%llo",
                              (st->fmtflags & 0x8) ? (hex ? "0x" : "0")
                                                   : "",
                              (unsigned long long)args[1]);
                text = buf;
            }
            if (wide) {
                std::vector<uint16_t> w(text.begin(), text.end());
                sb_xsputn(sb, addr(w.data()), int64_t(w.size()), 2);
            } else {
                sb_xsputn(sb, addr(text.data()),
                          int64_t(text.size()), 1);
            }
            return ok(args[0]);
        }
        // istream input
        if (starts("?read@?$basic_istream@")) {
            auto st = ios_for(args[0], true);
            if (!st->streambuf) { st->state |= 4; return ok(args[0]); }
            int64_t n = sb_xsgetn(st->streambuf, args[1],
                                  int64_t(args[2]), elem);
            if (n < int64_t(args[2])) st->state |= 1 | 2;  // eof+fail
            return ok(args[0]);
        }
        if (starts("?seekg@?$basic_istream@")) {
            // seekg(off, dir): virtual seekoff(slot 7) with hidden
            // fpos return: rcx=hidden, rdx=this, r8=off, r9=dir,
            // stack mode. Our runner passes 4 regs; mode defaults
            // to in (1) via the seekoff default in guest headers.
            auto st = ios_for(args[0], true);
            uint64_t fpos[2] = {uint64_t(-1), 0};
            bool called = st->streambuf &&
                sb_virtual(st->streambuf, 7, args[1], args[2], 1,
                           fpos[0]);
            if (!called || int64_t(fpos[0]) < 0) st->state |= 2;
            else st->state &= ~1;
            return ok(args[0]);
        }
        if (starts("?tellg@?$basic_istream@")) {
            // Hidden fpos return in rcx, this in rdx.
            auto st = ios_for(args[1], true);
            uint64_t pos = uint64_t(-1);
            if (st->streambuf)
                sb_virtual(st->streambuf, 7, 0, 1, 1, pos);
            if (int64_t(pos) < 0) st->state |= 2;
            write_val<uint64_t>(args[0], pos);
            write_val<uint64_t>(args[0] + 8, 0);
            return ok(args[0]);
        }
        // locale machinery
        if (starts("??0_Locinfo@std@@")) {
            // (category, name) or (name)
            const char* name = ccp(args[2] ? args[2] : args[1]);
            std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
            g_yarns[args[0]] = name ? name : "C";
            return ok(args[0]);
        }
        if (starts("??1_Locinfo@std@@")) {
            std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
            g_yarns.erase(args[0]);
            return ok(0);
        }
        if (starts("?_Getcoll@_Locinfo@std@@")) {
            // Hidden _Collvec return: {const char* ptr; size_t n}
            write_val<uint64_t>(args[0], addr(g_empty_str));
            write_val<uint64_t>(args[0] + 8, 0);
            return ok(args[0]);
        }
        if (starts("??0facet@locale@std@@")) {
            std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
            auto st = std::make_shared<FacetState>();
            st->refs = int(args[1]);
            g_facets[args[0]] = st;
            return ok(args[0]);
        }
        if (starts("??1facet@locale@std@@")) {
            std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
            g_facets.erase(args[0]);
            return ok(0);
        }
        if (starts("?_Makeloc@_Locimp@locale@std@@") ||
            starts("?_New_Locimp@_Locimp@locale@std@@"))
            return ok(new_locimp("C"));
        if (starts("?_Init@locale@std@@") ||
            starts("?_Getgloballocale@locale@std@@"))
            return ok(global_locimp());
        if (starts("?_Getcat@")) {
            // _Getcat(const facet** out, const locale* loc)
            uint64_t locimp = args[1]
                ? *reinterpret_cast<uint64_t*>(uintptr_t(args[1]))
                : global_locimp();
            if (!locimp) locimp = global_locimp();
            std::string key = s.substr(0, s.find("@@SA"));
            uint64_t facet = facet_for(locimp, key);
            write_val<uint64_t>(args[0], facet);
            // Category index: ctype 0, codecvt 1 (stable per key).
            return ok(key.find("codecvt") != std::string::npos ? 1 : 0);
        }
        if (starts("??4?$_Yarn@D@std@@")) {
            std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
            g_yarns[args[0]] = args[1] ? ccp(args[1]) : "";
            return ok(args[0]);
        }
        if (starts("?c_str@?$_Yarn@D@std@@")) {
            std::lock_guard<std::mutex> lock(g_msvcp_state_mutex);
            auto it = g_yarns.find(args[0]);
            if (it == g_yarns.end()) return ok(addr(g_empty_str));
            return ok(addr(it->second.c_str()));
        }
        if (starts("?_Fiopen@std@@")) {
            // _Fiopen(const wchar_t* name, openmode, prot)
            std::string name = read_wide(args[0]);
            int mode = int32_t(args[1]);
            const char* fmode = "rb";
            bool in = mode & 1, out = mode & 2, app = mode & 8;
            bool trunc = mode & 16, binary = mode & 32;
            if (app) fmode = binary ? "ab+" : "a+";
            else if (in && out) fmode = trunc ? "wb+" : "rb+";
            else if (out) fmode = trunc ? "wb" : "wb";
            else fmode = binary ? "rb" : "r";
            if (!binary && in && !out) fmode = "r";
            FILE* f = crt_fopen(name, fmode);
            return ok(register_stream(f));
        }
        return HleCallResult::kUnimplemented;
    }
    // ---- math (FP in xmm, result in xmm0) ------------------------
    {
        using D1 = double (*)(double);
        using F1 = float (*)(float);
        static const std::map<std::string, D1> d1 = {
            {"sin", std::sin}, {"cos", std::cos}, {"tan", std::tan},
            {"asin", std::asin}, {"acos", std::acos},
            {"atan", std::atan}, {"sinh", std::sinh},
            {"cosh", std::cosh}, {"tanh", std::tanh},
            {"exp", std::exp}, {"log", std::log},
            {"log10", std::log10}, {"log2", std::log2},
            {"sqrt", std::sqrt}, {"ceil", std::ceil},
            {"floor", std::floor}, {"fabs", std::fabs},
            {"round", std::round}, {"trunc", std::trunc},
        };
        static const std::map<std::string, F1> f1 = {
            {"sinf", std::sin}, {"cosf", std::cos},
            {"tanf", std::tan}, {"asinf", std::asin},
            {"acosf", std::acos}, {"atanf", std::atan},
            {"sinhf", std::sinh}, {"coshf", std::cosh},
            {"tanhf", std::tanh}, {"expf", std::exp},
            {"logf", std::log}, {"log10f", std::log10},
            {"log2f", std::log2}, {"sqrtf", std::sqrt},
            {"ceilf", std::ceil}, {"floorf", std::floor},
            {"fabsf", std::fabs}, {"roundf", std::round},
            {"truncf", std::trunc},
        };
        auto dit = d1.find(sym);
        if (dit != d1.end()) {
            dret(xmm_return, dit->second(darg(xmm_args, 0)));
            return ok(0);
        }
        auto fit = f1.find(sym);
        if (fit != f1.end()) {
            fret(xmm_return, fit->second(farg(xmm_args, 0)));
            return ok(0);
        }
        if (sym == "atan2" || sym == "pow" || sym == "fmod") {
            double a = darg(xmm_args, 0), b = darg(xmm_args, 1);
            dret(xmm_return, sym == "atan2" ? std::atan2(a, b)
                             : sym == "pow" ? std::pow(a, b)
                                            : std::fmod(a, b));
            return ok(0);
        }
        if (sym == "atan2f" || sym == "powf" || sym == "fmodf") {
            float a = farg(xmm_args, 0), b = farg(xmm_args, 1);
            fret(xmm_return, sym == "atan2f" ? std::atan2(a, b)
                             : sym == "powf" ? std::pow(a, b)
                                             : std::fmod(a, b));
            return ok(0);
        }
        if (sym == "ldexp") {
            dret(xmm_return,
                 std::ldexp(darg(xmm_args, 0), int32_t(args[1])));
            return ok(0);
        }
        if (sym == "_isnan") return ok(std::isnan(darg(xmm_args, 0)));
        if (sym == "_finite")
            return ok(std::isfinite(darg(xmm_args, 0)) ? 1 : 0);
        if (sym == "__setusermatherr") return ok(0);
    }
    // ---- memory / string -----------------------------------------
    if (sym == "memset") {
        std::memset(vp(args[0]), int(args[1]), size_t(args[2]));
        return ok(args[0]);
    }
    if (sym == "memcpy" || sym == "memmove") {
        std::memmove(vp(args[0]), vp(args[1]), size_t(args[2]));
        return ok(args[0]);
    }
    if (sym == "memcmp")
        return ok(uint64_t(int64_t(std::memcmp(
            vp(args[0]), vp(args[1]), size_t(args[2])))));
    if (sym == "memchr") {
        const void* p = std::memchr(vp(args[0]), int(args[1]),
                                    size_t(args[2]));
        return ok(addr(p));
    }
    if (sym == "strlen") return ok(std::strlen(ccp(args[0])));
    if (sym == "strnlen")
        return ok(std::min<size_t>(std::strlen(ccp(args[0])),
                                   size_t(args[1])));
    if (sym == "wcslen") return ok(wide_len(args[0]));
    if (sym == "wcsnlen")
        return ok(std::min(wide_len(args[0]), size_t(args[1])));
    if (sym == "strcmp")
        return ok(uint64_t(int64_t(std::strcmp(ccp(args[0]),
                                               ccp(args[1])))));
    if (sym == "strncmp")
        return ok(uint64_t(int64_t(std::strncmp(
            ccp(args[0]), ccp(args[1]), size_t(args[2])))));
    if (sym == "_stricmp" || sym == "_strnicmp") {
        size_t limit = sym == "_stricmp" ? SIZE_MAX : size_t(args[2]);
        const char *a = ccp(args[0]), *b = ccp(args[1]);
        int r = 0;
        for (size_t i = 0; i < limit; ++i) {
            int ca = std::tolower((unsigned char)a[i]);
            int cb = std::tolower((unsigned char)b[i]);
            if (ca != cb) { r = ca < cb ? -1 : 1; break; }
            if (!ca) break;
        }
        return ok(uint64_t(int64_t(r)));
    }
    if (sym == "wcscmp" || sym == "_wcsicmp" || sym == "wcscoll" ||
        sym == "_wcsicoll")
        return ok(uint64_t(int64_t(wide_cmp(
            args[0], args[1], sym[1] == 'w' || sym == "_wcsicoll",
            SIZE_MAX))));
    if (sym == "strcpy" || sym == "strcat") {
        if (sym == "strcpy")
            std::strcpy(cp(args[0]), ccp(args[1]));
        else
            std::strcat(cp(args[0]), ccp(args[1]));
        return ok(args[0]);
    }
    if (sym == "strncpy") {
        std::strncpy(cp(args[0]), ccp(args[1]), size_t(args[2]));
        return ok(args[0]);
    }
    if (sym == "strncat") {
        std::strncat(cp(args[0]), ccp(args[1]), size_t(args[2]));
        return ok(args[0]);
    }
    if (sym == "strcpy_s" || sym == "strcat_s" || sym == "strncpy_s") {
        size_t cap = size_t(args[1]);
        const char* src = ccp(args[2]);
        size_t count = sym == "strncpy_s" ? size_t(args[3]) : SIZE_MAX;
        size_t len = std::min(std::strlen(src), count);
        size_t base = sym == "strcat_s" ? std::strlen(ccp(args[0])) : 0;
        if (!args[0] || base + len + 1 > cap) {
            if (args[0] && cap) cp(args[0])[0] = 0;
            g_errno = 22;
            return ok(22);
        }
        std::memcpy(cp(args[0]) + base, src, len);
        cp(args[0])[base + len] = 0;
        return ok(0);
    }
    if (sym == "wcscpy" || sym == "wcscat" || sym == "wcsncpy" ||
        sym == "wcsncat" || sym == "wcscpy_s" || sym == "wcscat_s" ||
        sym == "wcsncpy_s" || sym == "wcsncat_s") {
        bool safe = sym.find("_s") != std::string::npos;
        uint64_t dst = args[0];
        size_t cap = safe ? size_t(args[1]) : SIZE_MAX;
        uint64_t src = safe ? args[2] : args[1];
        size_t count = (sym == "wcsncpy" || sym == "wcsncat")
                           ? size_t(args[2])
                       : (sym == "wcsncpy_s" || sym == "wcsncat_s")
                           ? size_t(args[3])
                           : SIZE_MAX;
        bool append = sym.find("cat") != std::string::npos;
        size_t base = append ? wide_len(dst) : 0;
        size_t len = std::min(wide_len(src), count);
        if (safe && base + len + 1 > cap) {
            if (dst && cap) wp(dst)[0] = 0;
            g_errno = 22;
            return ok(22);
        }
        for (size_t i = 0; i < len; ++i)
            wp(dst)[base + i] = cwp(src)[i];
        if (sym == "wcsncpy") {
            for (size_t i = len; i < count; ++i) wp(dst)[i] = 0;
        } else {
            wp(dst)[base + len] = 0;
        }
        return ok(safe ? 0 : dst);
    }
    if (sym == "strchr" || sym == "strrchr") {
        const char* p = sym == "strchr"
            ? std::strchr(ccp(args[0]), int(args[1]))
            : std::strrchr(ccp(args[0]), int(args[1]));
        return ok(addr(p));
    }
    if (sym == "wcsrchr") {
        size_t n = wide_len(args[0]);
        for (size_t i = n + 1; i-- > 0;)
            if (cwp(args[0])[i] == uint16_t(args[1]))
                return ok(args[0] + i * 2);
        return ok(0);
    }
    if (sym == "strstr") return ok(addr(std::strstr(ccp(args[0]),
                                                   ccp(args[1]))));
    if (sym == "strpbrk")
        return ok(addr(std::strpbrk(ccp(args[0]), ccp(args[1]))));
    if (sym == "strspn")
        return ok(std::strspn(ccp(args[0]), ccp(args[1])));
    if (sym == "strcspn")
        return ok(std::strcspn(ccp(args[0]), ccp(args[1])));
    if (sym == "strtok" || sym == "strtok_s") {
        static thread_local char* save = nullptr;
        char** save_ptr = sym == "strtok_s"
            ? reinterpret_cast<char**>(uintptr_t(args[2])) : &save;
        char* start = args[0] ? cp(args[0]) : *save_ptr;
        if (!start) return ok(0);
        const char* delim = ccp(args[1]);
        start += std::strspn(start, delim);
        if (!*start) { *save_ptr = start; return ok(0); }
        char* end = start + std::strcspn(start, delim);
        if (*end) { *end = 0; *save_ptr = end + 1; }
        else *save_ptr = end;
        return ok(addr(start));
    }
    if (sym == "_strdup" || sym == "_wcsdup") {
        if (sym == "_strdup") {
            size_t n = std::strlen(ccp(args[0])) + 1;
            void* p = std::malloc(n);
            std::memcpy(p, ccp(args[0]), n);
            return ok(addr(p));
        }
        size_t n = (wide_len(args[0]) + 1) * 2;
        void* p = std::malloc(n);
        std::memcpy(p, cwp(args[0]), n);
        return ok(addr(p));
    }
    if (sym == "_strlwr") {
        for (char* p = cp(args[0]); *p; ++p)
            *p = char(std::tolower((unsigned char)*p));
        return ok(args[0]);
    }
    {
        static const std::map<std::string, int (*)(int)> ctype = {
            {"isalnum", std::isalnum}, {"isalpha", std::isalpha},
            {"isdigit", std::isdigit}, {"isspace", std::isspace},
            {"isxdigit", std::isxdigit},
        };
        auto it = ctype.find(sym);
        if (it != ctype.end())
            return ok(it->second(int(args[0])) ? 1 : 0);
        if (sym == "tolower") return ok(std::tolower(int(args[0])));
        if (sym == "toupper") return ok(std::toupper(int(args[0])));
        if (sym == "iswalpha")
            return ok(std::isalpha(int(args[0])) ? 1 : 0);
        if (sym == "iswdigit")
            return ok(std::isdigit(int(args[0])) ? 1 : 0);
        if (sym == "iswspace")
            return ok(std::isspace(int(args[0])) ? 1 : 0);
        if (sym == "towlower") return ok(std::tolower(int(args[0])));
        if (sym == "towupper") return ok(std::toupper(int(args[0])));
    }
    // ---- convert --------------------------------------------------
    if (sym == "atoi") return ok(uint64_t(int64_t(std::atoi(ccp(args[0])))));
    if (sym == "atol") return ok(uint64_t(std::atol(ccp(args[0]))));
    if (sym == "_atoi64") return ok(uint64_t(std::atoll(ccp(args[0]))));
    if (sym == "atof" || sym == "strtod") {
        char* end = nullptr;
        double d = std::strtod(ccp(args[0]), &end);
        if (sym == "strtod" && args[1])
            write_val<uint64_t>(args[1], addr(end));
        dret(xmm_return, d);
        return ok(0);
    }
    if (sym == "strtof") {
        char* end = nullptr;
        float f = std::strtof(ccp(args[0]), &end);
        if (args[1]) write_val<uint64_t>(args[1], addr(end));
        fret(xmm_return, f);
        return ok(0);
    }
    if (sym == "wcstod") {
        std::string s = read_wide(args[0]);
        char* end = nullptr;
        double d = std::strtod(s.c_str(), &end);
        if (args[1])
            write_val<uint64_t>(args[1],
                                args[0] + uint64_t(end - s.c_str()) * 2);
        dret(xmm_return, d);
        return ok(0);
    }
    if (sym == "strtol" || sym == "strtoul" || sym == "strtoull" ||
        sym == "_strtoui64" || sym == "wcstoul") {
        std::string wide_s;
        const char* text = ccp(args[0]);
        if (sym == "wcstoul") {
            wide_s = read_wide(args[0]);
            text = wide_s.c_str();
        }
        char* end = nullptr;
        int base = int32_t(args[2]);
        uint64_t v = sym == "strtol"
            ? uint64_t(std::strtol(text, &end, base))
            : std::strtoull(text, &end, base);
        if (args[1]) {
            uint64_t end_addr = sym == "wcstoul"
                ? args[0] + uint64_t(end - text) * 2 : addr(end);
            write_val<uint64_t>(args[1], end_addr);
        }
        return ok(v);
    }
    if (sym == "_itoa" || sym == "_itoa_s" || sym == "_i64toa" ||
        sym == "_i64toa_s" || sym == "_ui64toa_s" ||
        sym == "_ultoa_s") {
        bool safe = sym.find("_s") != std::string::npos;
        int64_t value = int64_t(args[0]);
        uint64_t dst = args[1];
        size_t cap = safe ? size_t(args[2]) : SIZE_MAX;
        int base = int32_t(safe ? args[3] : args[2]);
        char buf[72];
        if (base == 10 && sym.find("ui64") == std::string::npos &&
            sym.find("ultoa") == std::string::npos)
            std::snprintf(buf, sizeof buf, "%lld", (long long)value);
        else if (base == 16)
            std::snprintf(buf, sizeof buf, "%llx",
                          (unsigned long long)value);
        else if (base == 8)
            std::snprintf(buf, sizeof buf, "%llo",
                          (unsigned long long)value);
        else if (base == 2) {
            uint64_t v = uint64_t(value);
            int pos = 0;
            if (!v) buf[pos++] = '0';
            char rev[65]; int r = 0;
            while (v) { rev[r++] = char('0' + (v & 1)); v >>= 1; }
            while (r) buf[pos++] = rev[--r];
            buf[pos] = 0;
        } else
            std::snprintf(buf, sizeof buf, "%llu",
                          (unsigned long long)value);
        if (safe && std::strlen(buf) + 1 > cap) {
            if (dst && cap) cp(dst)[0] = 0;
            return ok(22);
        }
        std::strcpy(cp(dst), buf);
        return ok(safe ? 0 : dst);
    }
    if (sym == "mbstowcs_s" || sym == "mbstowcs") {
        bool safe = sym == "mbstowcs_s";
        uint64_t dst = safe ? args[1] : args[0];
        size_t cap = safe ? size_t(args[2]) : size_t(args[2]);
        const char* src = ccp(safe ? args[3] : args[1]);
        size_t count = safe ? size_t(args[4]) : cap;
        size_t len = std::min(std::strlen(src), count);
        if (dst) {
            size_t take = std::min(len, cap ? cap - 1 : 0);
            for (size_t i = 0; i < take; ++i)
                wp(dst)[i] = uint8_t(src[i]);
            if (cap) wp(dst)[take] = 0;
        }
        if (safe && args[0]) write_val<uint64_t>(args[0], len + 1);
        return ok(safe ? 0 : len);
    }
    if (sym == "wcstombs" || sym == "wcstombs_s") {
        bool safe = sym == "wcstombs_s";
        uint64_t dst = safe ? args[1] : args[0];
        size_t cap = safe ? size_t(args[2]) : size_t(args[2]);
        std::string s = read_wide(safe ? args[3] : args[1]);
        size_t count = safe ? size_t(args[4]) : cap;
        size_t len = std::min(s.size(), count);
        if (dst && cap) {
            size_t take = std::min(len, cap - 1);
            std::memcpy(cp(dst), s.data(), take);
            cp(dst)[take] = 0;
        }
        if (safe && args[0]) write_val<uint64_t>(args[0], len + 1);
        return ok(safe ? 0 : len);
    }
    // ---- heap -----------------------------------------------------
    if (sym == "malloc") return ok(addr(std::malloc(size_t(args[0]))));
    if (sym == "calloc")
        return ok(addr(std::calloc(size_t(args[0]), size_t(args[1]))));
    if (sym == "realloc")
        return ok(addr(std::realloc(vp(args[0]), size_t(args[1]))));
    if (sym == "free") { std::free(vp(args[0])); return ok(0); }
    if (sym == "_aligned_malloc") {
        void* p = nullptr;
        size_t align = size_t(args[1]);
        if (align < sizeof(void*)) align = sizeof(void*);
        size_t size = (size_t(args[0]) + align - 1) & ~(align - 1);
        if (posix_memalign(&p, align, size ? size : align) != 0)
            p = nullptr;
        return ok(addr(p));
    }
    if (sym == "_aligned_free") { std::free(vp(args[0])); return ok(0); }
    if (sym == "_set_new_mode") return ok(0);
    // ---- utility --------------------------------------------------
    if (sym == "abs") return ok(uint64_t(int64_t(std::abs(int32_t(args[0])))));
    if (sym == "labs" || sym == "llabs")
        return ok(uint64_t(std::llabs(int64_t(args[0]))));
    if (sym == "srand") { g_rand_state = uint32_t(args[0]) | 1; return ok(0); }
    if (sym == "rand") {
        // MSVC rand: state = state*214013+2531011, (state>>16)&0x7FFF
        g_rand_state = g_rand_state * 214013u + 2531011u;
        return ok((g_rand_state >> 16) & 0x7FFF);
    }
    if (sym == "qsort") {
        if (!g_guest_call) return HleCallResult::kUnimplemented;
        uint64_t base = args[0];
        size_t count = size_t(args[1]), size = size_t(args[2]);
        uint64_t cmp = args[3];
        std::vector<uint8_t> tmp(size);
        // Insertion sort: comparator is guest code, called through
        // the runner; count is small at CRT call sites we expect.
        for (size_t i = 1; i < count; ++i) {
            std::memcpy(tmp.data(), cp(base) + i * size, size);
            size_t j = i;
            while (j > 0) {
                uint64_t prev = base + (j - 1) * size;
                int64_t r = int64_t(g_guest_call(
                    cmp, prev, addr(tmp.data()), 0, 0));
                if (r <= 0) break;
                std::memcpy(cp(base) + j * size, cp(prev), size);
                --j;
            }
            std::memcpy(cp(base) + j * size, tmp.data(), size);
        }
        return ok(0);
    }
    if (sym == "div" || sym == "ldiv") {
        // div_t returned by value in rax (quot low, rem high).
        int32_t a = int32_t(args[0]), b = int32_t(args[1]);
        if (!b) return ok(0);
        uint64_t packed = uint32_t(a / b) |
                          (uint64_t(uint32_t(a % b)) << 32);
        return ok(packed);
    }
    // ---- time -----------------------------------------------------
    if (sym == "clock") {
        static auto start = std::chrono::steady_clock::now();
        auto now = std::chrono::steady_clock::now();
        return ok(uint64_t(std::chrono::duration_cast<
                           std::chrono::milliseconds>(now - start)
                               .count()));
    }
    if (sym == "_time64" || sym == "time") {
        int64_t t = int64_t(std::time(nullptr));
        if (args[0]) write_val<int64_t>(args[0], t);
        return ok(uint64_t(t));
    }
    if (sym == "_ftime64" || sym == "_ftime64_s") {
        // __timeb64: time_t time; unsigned short millitm; short
        // timezone; short dstflag (16 bytes with padding).
        auto now = std::chrono::system_clock::now();
        int64_t sec = std::chrono::duration_cast<std::chrono::seconds>(
                          now.time_since_epoch()).count();
        int ms = int(std::chrono::duration_cast<
                         std::chrono::milliseconds>(
                         now.time_since_epoch()).count() % 1000);
        if (args[0]) {
            std::memset(vp(args[0]), 0, 16);
            write_val<int64_t>(args[0], sec);
            write_val<uint16_t>(args[0] + 8, uint16_t(ms));
        }
        return ok(0);
    }
    if (sym == "_localtime64_s" || sym == "_gmtime64_s" ||
        sym == "localtime" || sym == "gmtime") {
        bool safe = sym.find("_s") != std::string::npos;
        uint64_t dst = safe ? args[0] : 0;
        int64_t t = int64_t(safe ? *reinterpret_cast<int64_t*>(
                                       uintptr_t(args[1]))
                                 : args[0]);
        std::time_t tt = std::time_t(t);
        std::tm tmv {};
        if (sym.find("gmtime") != std::string::npos)
            gmtime_r(&tt, &tmv);
        else
            localtime_r(&tt, &tmv);
        // MSVC struct tm: 9 ints (36 bytes).
        static thread_local int32_t tm_storage[9];
        int32_t* out = safe ? reinterpret_cast<int32_t*>(uintptr_t(dst))
                            : tm_storage;
        out[0] = tmv.tm_sec; out[1] = tmv.tm_min; out[2] = tmv.tm_hour;
        out[3] = tmv.tm_mday; out[4] = tmv.tm_mon; out[5] = tmv.tm_year;
        out[6] = tmv.tm_wday; out[7] = tmv.tm_yday;
        out[8] = tmv.tm_isdst;
        return ok(safe ? 0 : addr(tm_storage));
    }
    if (sym == "_mktime64" || sym == "mktime") {
        const int32_t* in =
            reinterpret_cast<const int32_t*>(uintptr_t(args[0]));
        std::tm tmv {};
        tmv.tm_sec = in[0]; tmv.tm_min = in[1]; tmv.tm_hour = in[2];
        tmv.tm_mday = in[3]; tmv.tm_mon = in[4]; tmv.tm_year = in[5];
        tmv.tm_isdst = in[8];
        return ok(uint64_t(int64_t(std::mktime(&tmv))));
    }
    if (sym == "strftime") {
        const int32_t* in =
            reinterpret_cast<const int32_t*>(uintptr_t(args[3]));
        std::tm tmv {};
        tmv.tm_sec = in[0]; tmv.tm_min = in[1]; tmv.tm_hour = in[2];
        tmv.tm_mday = in[3]; tmv.tm_mon = in[4]; tmv.tm_year = in[5];
        tmv.tm_wday = in[6]; tmv.tm_yday = in[7]; tmv.tm_isdst = in[8];
        return ok(std::strftime(cp(args[0]), size_t(args[1]),
                                ccp(args[2]), &tmv));
    }
    if (sym == "difftime") {
        dret(xmm_return, double(int64_t(args[0]) - int64_t(args[1])));
        return ok(0);
    }
    // ---- locale / environment ------------------------------------
    if (sym == "localeconv") return ok(addr(&g_lconv));
    if (sym == "_configthreadlocale") return ok(0);
    if (sym == "setlocale") {
        if (args[1]) g_locale_name = ccp(args[1]);
        return ok(addr(g_locale_name.c_str()));
    }
    if (sym == "getenv") {
        const char* v = std::getenv(ccp(args[0]));
        return ok(addr(v));
    }
    if (sym == "_strcoll")
        return ok(uint64_t(int64_t(std::strcmp(ccp(args[0]),
                                               ccp(args[1])))));
    if (sym == "_strxfrm") {
        size_t len = std::strlen(ccp(args[1]));
        if (args[0] && args[2])
            std::strncpy(cp(args[0]), ccp(args[1]),
                         std::min(len + 1, size_t(args[2])));
        return ok(len);
    }
    // ---- filesystem ----------------------------------------------
    if (sym == "_wstat64" || sym == "_stat64") {
        std::string path = sym == "_wstat64" ? read_wide(args[0])
                                             : std::string(ccp(args[0]));
        struct stat st {};
        if (::stat(map_path(path).c_str(), &st) != 0) {
            g_errno = errno;
            return ok(uint64_t(int64_t(-1)));
        }
        // _stat64 (MSVC x64): dev u32, ino u16, mode u16, nlink i16,
        // uid i16, gid i16, rdev u32, size i64, atime/mtime/ctime i64.
        uint8_t* out = reinterpret_cast<uint8_t*>(uintptr_t(args[1]));
        std::memset(out, 0, 64);
        uint16_t mode = S_ISDIR(st.st_mode) ? 0x4000 : 0x8000;
        mode |= 0x01FF;
        std::memcpy(out + 6, &mode, 2);
        int64_t size = int64_t(st.st_size);
        std::memcpy(out + 24, &size, 8);
        int64_t at = int64_t(st.st_atime), mt = int64_t(st.st_mtime),
                ct = int64_t(st.st_ctime);
        std::memcpy(out + 32, &at, 8);
        std::memcpy(out + 40, &mt, 8);
        std::memcpy(out + 48, &ct, 8);
        return ok(0);
    }
    if (sym == "_waccess" || sym == "_access") {
        std::string path = sym == "_waccess" ? read_wide(args[0])
                                             : std::string(ccp(args[0]));
        int mode = int32_t(args[1]);
        int host_mode = mode == 0 ? F_OK : mode == 2 ? W_OK
                        : mode == 4 ? R_OK : R_OK | W_OK;
        int r = ::access(map_path(path).c_str(), host_mode);
        if (r != 0) g_errno = errno;
        return ok(uint64_t(int64_t(r)));
    }
    if (sym == "_fullpath") {
        std::string rel = read_wide(args[1]);
        std::string full = map_path(rel);
        size_t cap = size_t(args[2]);
        if (full.size() + 1 > cap) return ok(0);
        for (size_t i = 0; i <= full.size(); ++i)
            wp(args[0])[i] = uint16_t(full[i]);
        return ok(args[0]);
    }
    if (sym == "_wremove" || sym == "remove" || sym == "_wrename" ||
        sym == "rename") {
        bool wide = sym[0] == '_';
        std::string a = wide ? read_wide(args[0]) : ccp(args[0]);
        if (sym.find("rename") != std::string::npos) {
            std::string b = wide ? read_wide(args[1]) : ccp(args[1]);
            int r = std::rename(map_path(a).c_str(),
                                map_path(b).c_str());
            if (r) g_errno = errno;
            return ok(uint64_t(int64_t(r)));
        }
        int r = std::remove(map_path(a).c_str());
        if (r) g_errno = errno;
        return ok(uint64_t(int64_t(r)));
    }
    if (sym == "_lock_file" || sym == "_unlock_file") return ok(0);
    // ---- stdio ----------------------------------------------------
    if (sym == "__acrt_iob_func") {
        FILE* f = args[0] == 0 ? stdin : args[0] == 1 ? stdout
                                                       : stderr;
        return ok(addr(f));
    }
    if (sym == "__p__commode") {
        static int commode = 0;
        return ok(addr(&commode));
    }
    if (sym == "_set_fmode") return ok(0);
    if (sym == "fopen" || sym == "_wfopen" || sym == "_wfsopen" ||
        sym == "fopen_s" || sym == "_wfopen_s") {
        bool safe = sym.find("_s") != std::string::npos;
        bool wide = sym.find('w') != std::string::npos;
        uint64_t path_arg = safe ? args[1] : args[0];
        uint64_t mode_arg = safe ? args[2] : args[1];
        std::string path = wide ? read_wide(path_arg)
                                : std::string(ccp(path_arg));
        std::string mode = wide ? read_wide(mode_arg)
                                : std::string(ccp(mode_arg));
        // Strip MSVC-only mode flags (c, n, S, R, T, x handled by
        // fopen on glibc/bionic mostly; drop c/n).
        std::string clean;
        for (char c : mode)
            if (c != 'c' && c != 'n') clean += c;
        FILE* f = crt_fopen(path, clean);
        if (safe) {
            write_val<uint64_t>(args[0], register_stream(f));
            return ok(f ? 0 : uint64_t(g_errno ? g_errno : 2));
        }
        return ok(register_stream(f));
    }
    if (sym == "fclose") {
        FILE* f = stream_of(args[0]);
        if (!f) return ok(uint64_t(int64_t(-1)));
        {
            std::lock_guard<std::mutex> lock(g_stream_mutex);
            g_open_streams.erase(args[0]);
        }
        return ok(uint64_t(int64_t(std::fclose(f))));
    }
    if (sym == "fread" || sym == "fwrite") {
        FILE* f = stream_of(args[3]);
        if (!f) { g_errno = 9; return ok(0); }
        size_t n = sym == "fread"
            ? std::fread(vp(args[0]), size_t(args[1]),
                         size_t(args[2]), f)
            : std::fwrite(vp(args[0]), size_t(args[1]),
                          size_t(args[2]), f);
        return ok(n);
    }
    if (sym == "fseek" || sym == "_fseeki64") {
        FILE* f = stream_of(args[0]);
        if (!f) return ok(uint64_t(int64_t(-1)));
        return ok(uint64_t(int64_t(std::fseek(
            f, long(int64_t(args[1])), int32_t(args[2])))));
    }
    if (sym == "ftell" || sym == "_ftelli64") {
        FILE* f = stream_of(args[0]);
        if (!f) return ok(uint64_t(int64_t(-1)));
        return ok(uint64_t(int64_t(std::ftell(f))));
    }
    if (sym == "rewind") {
        FILE* f = stream_of(args[0]);
        if (f) std::rewind(f);
        return ok(0);
    }
    if (sym == "fflush") {
        FILE* f = args[0] ? stream_of(args[0]) : nullptr;
        return ok(uint64_t(int64_t(std::fflush(f))));
    }
    if (sym == "fgetc") {
        FILE* f = stream_of(args[0]);
        return ok(uint64_t(int64_t(f ? std::fgetc(f) : -1)));
    }
    if (sym == "fputc") {
        FILE* f = stream_of(args[1]);
        return ok(uint64_t(int64_t(
            f ? std::fputc(int(args[0]), f) : -1)));
    }
    if (sym == "ungetc") {
        FILE* f = stream_of(args[1]);
        return ok(uint64_t(int64_t(
            f ? std::ungetc(int(args[0]), f) : -1)));
    }
    if (sym == "fgets" || sym == "fgetws") {
        FILE* f = stream_of(args[2]);
        if (!f) return ok(0);
        if (sym == "fgets")
            return ok(addr(std::fgets(cp(args[0]), int32_t(args[1]),
                                      f)));
        std::string line;
        int c;
        while ((c = std::fgetc(f)) != EOF) {
            line += char(c);
            if (c == '\n' || int(line.size()) >= int32_t(args[1]) - 1)
                break;
        }
        if (line.empty()) return ok(0);
        for (size_t i = 0; i < line.size(); ++i)
            wp(args[0])[i] = uint8_t(line[i]);
        wp(args[0])[line.size()] = 0;
        return ok(args[0]);
    }
    if (sym == "fputs" || sym == "puts" || sym == "fputws") {
        if (sym == "puts")
            return ok(uint64_t(int64_t(std::puts(ccp(args[0])))));
        FILE* f = stream_of(args[1]);
        if (!f) return ok(uint64_t(int64_t(-1)));
        std::string s = sym == "fputws" ? read_wide(args[0])
                                        : std::string(ccp(args[0]));
        return ok(uint64_t(int64_t(std::fputs(s.c_str(), f))));
    }
    if (sym == "feof" || sym == "ferror") {
        FILE* f = stream_of(args[0]);
        if (!f) return ok(0);
        return ok(sym == "feof" ? std::feof(f) : std::ferror(f));
    }
    if (sym == "clearerr") {
        FILE* f = stream_of(args[0]);
        if (f) std::clearerr(f);
        return ok(0);
    }
    if (sym == "fgetpos" || sym == "fsetpos") {
        FILE* f = stream_of(args[0]);
        if (!f || !args[1]) return ok(uint64_t(int64_t(-1)));
        if (sym == "fgetpos") {
            write_val<int64_t>(args[1], std::ftell(f));
            return ok(0);
        }
        int64_t pos = *reinterpret_cast<int64_t*>(uintptr_t(args[1]));
        return ok(uint64_t(int64_t(std::fseek(f, long(pos),
                                              SEEK_SET))));
    }
    if (sym == "setvbuf") {
        FILE* f = stream_of(args[0]);
        if (!f) return ok(uint64_t(int64_t(-1)));
        return ok(uint64_t(int64_t(std::setvbuf(
            f, args[1] ? cp(args[1]) : nullptr, int32_t(args[2]),
            size_t(args[3])))));
    }
    if (sym == "_isatty") {
        FILE* f = stream_of(args[0]);
        return ok(f && isatty(fileno(f)) ? 1 : 0);
    }
    if (sym == "_fileno") {
        FILE* f = stream_of(args[0]);
        return ok(uint64_t(int64_t(f ? fileno(f) : -1)));
    }
    if (sym == "_dup2") {
        return ok(uint64_t(int64_t(
            dup2(int32_t(args[0]), int32_t(args[1])))));
    }
    if (sym == "_get_stream_buffer_pointers") {
        // (FILE*, char** base, int* count, char** ptr)
        FILE* f = stream_of(args[0]);
        if (!f) return ok(uint64_t(int64_t(-1)));
        if (args[1]) write_val<uint64_t>(args[1], 0);
        if (args[2]) write_val<int32_t>(args[2], 0);
        if (args[3]) write_val<uint64_t>(args[3], 0);
        return ok(0);
    }
    // __stdio_common_* : (options, ...) with guest va_list last.
    if (sym.rfind("__stdio_common_v", 0) == 0 ||
        sym == "printf" || sym == "fprintf" || sym == "sprintf" ||
        sym == "snprintf") {
        bool wide = sym.find("wprintf") != std::string::npos ||
                    sym.find("wscanf") != std::string::npos;
        bool scan = sym.find("scanf") != std::string::npos;
        if (sym == "printf" || sym == "fprintf" || sym == "sprintf" ||
            sym == "snprintf") {
            // Non-variadic import form cannot occur (printf is
            // variadic; guest calls pass args in registers/stack,
            // marshalled into args[] by the stub). Rebuild a slot
            // array from args[1..] / args[2..].
            size_t fmt_index = sym == "printf" ? 0 : 1;
            if (sym == "snprintf") fmt_index = 2;
            std::string fmt = ccp(args[fmt_index]);
            uint64_t slots[8];
            for (int i = 0; i < 8; ++i)
                slots[i] = args[fmt_index + 1 + i < 12
                                    ? fmt_index + 1 + i : 11];
            // FP variadic args arrive in xmm at their position;
            // the stub's args[] already holds the integer regs,
            // and Win64 duplicates FP args into integer regs for
            // variadic calls, so slots are correct as-is.
            std::string out = guest_vformat(fmt, addr(slots), false);
            if (sym == "printf") {
                std::fputs(out.c_str(), stdout);
                return ok(out.size());
            }
            if (sym == "fprintf") {
                FILE* f = stream_of(args[0]);
                if (f) std::fputs(out.c_str(), f);
                return ok(out.size());
            }
            size_t cap = sym == "snprintf" ? size_t(args[1])
                                           : out.size() + 1;
            size_t take = std::min(out.size(), cap ? cap - 1 : 0);
            std::memcpy(cp(args[0]), out.data(), take);
            if (cap) cp(args[0])[take] = 0;
            return ok(out.size());
        }
        if (scan) {
            // vsscanf(options, input, count, fmt, locale, va)
            // vfscanf(options, stream, fmt, locale, va)
            // vswscanf(options, input, count, fmt, locale, va)
            bool from_stream = sym.find("vfscanf") != std::string::npos;
            std::string input;
            std::string fmt;
            uint64_t va_ptr;
            if (from_stream) {
                FILE* f = stream_of(args[1]);
                fmt = ccp(args[2]);
                va_ptr = args[4];
                if (!f) return ok(uint64_t(int64_t(-1)));
                int c;
                long pos = std::ftell(f);
                while ((c = std::fgetc(f)) != EOF &&
                       input.size() < 65536)
                    input += char(c);
                // Note: consumed input is not pushed back for
                // unconsumed tail; scanf-from-file in the game is
                // config parsing where the whole stream is read.
                (void)pos;
            } else {
                input = wide ? read_wide(args[1])
                             : std::string(ccp(args[1]));
                fmt = wide ? read_wide(args[3])
                           : std::string(ccp(args[3]));
                va_ptr = args[5];
            }
            return ok(uint64_t(int64_t(
                guest_vscan(input, fmt, va_ptr, wide))));
        }
        // Printf family.
        // vsprintf_s(options, buf, size, fmt, locale, va)
        // vsnprintf_s(options, buf, size, count, fmt, locale, va)
        // vswprintf(options, buf, size, fmt, locale, va)
        // vfprintf(options, stream, fmt, locale, va)
        bool to_stream = sym.find("vfprintf") != std::string::npos;
        bool counted = sym.find("vsnprintf") != std::string::npos ||
                       sym.find("vsnwprintf") != std::string::npos;
        std::string fmt;
        uint64_t va_ptr;
        if (to_stream) {
            fmt = ccp(args[2]);
            va_ptr = args[4];
        } else if (counted) {
            fmt = wide ? read_wide(args[4]) : std::string(ccp(args[4]));
            va_ptr = args[6];
        } else {
            fmt = wide ? read_wide(args[3]) : std::string(ccp(args[3]));
            va_ptr = args[5];
        }
        std::string out = guest_vformat(fmt, va_ptr, wide);
        if (to_stream) {
            FILE* f = stream_of(args[1]);
            if (f) std::fputs(out.c_str(), f);
            return ok(out.size());
        }
        size_t cap = size_t(args[2]);
        if (counted) {
            size_t count = size_t(args[3]);
            if (count != SIZE_MAX) cap = std::min(cap, count + 1);
        }
        if (wide) {
            size_t take = std::min(out.size(), cap ? cap - 1 : 0);
            for (size_t i = 0; i < take; ++i)
                wp(args[1])[i] = uint8_t(out[i]);
            if (cap) wp(args[1])[take] = 0;
        } else {
            size_t take = std::min(out.size(), cap ? cap - 1 : 0);
            std::memcpy(cp(args[1]), out.data(), take);
            if (cap) cp(args[1])[take] = 0;
        }
        return ok(out.size());
    }
    // ---- runtime startup / exit ----------------------------------
    if (sym == "_errno" || sym == "__errno")
        return ok(addr(&g_errno));
    if (sym == "_get_errno") {
        write_val<int32_t>(args[0], g_errno);
        return ok(0);
    }
    if (sym == "_set_errno") { g_errno = int32_t(args[0]); return ok(0); }
    if (sym == "_configure_narrow_argv" ||
        sym == "_initialize_narrow_environment" ||
        sym == "_set_app_type") {
        g_app_type = int32_t(args[0]);
        return ok(0);
    }
    if (sym == "_get_narrow_winmain_command_line")
        return ok(addr(g_command_line));
    if (sym == "_initialize_onexit_table") {
        if (args[0]) std::memset(vp(args[0]), 0, 24);
        std::lock_guard<std::mutex> lock(g_crt_misc_mutex);
        g_onexit_tables[args[0]].clear();
        return ok(0);
    }
    if (sym == "_register_onexit_function") {
        std::lock_guard<std::mutex> lock(g_crt_misc_mutex);
        g_onexit_tables[args[0]].push_back(args[1]);
        return ok(0);
    }
    if (sym == "_crt_atexit" || sym == "atexit") {
        std::lock_guard<std::mutex> lock(g_crt_misc_mutex);
        g_atexit_funcs.push_back(args[0]);
        return ok(0);
    }
    if (sym == "_register_thread_local_exe_atexit_callback")
        return ok(0);
    if (sym == "_cexit" || sym == "_c_exit") {
        std::vector<uint64_t> funcs;
        {
            std::lock_guard<std::mutex> lock(g_crt_misc_mutex);
            funcs = g_atexit_funcs;
            g_atexit_funcs.clear();
        }
        if (g_guest_call)
            for (auto it = funcs.rbegin(); it != funcs.rend(); ++it)
                g_guest_call(*it, 0, 0, 0, 0);
        return ok(0);
    }
    if (sym == "_initterm" || sym == "_initterm_e") {
        // Array of guest initializer pointers between args[0..1].
        if (!g_guest_call) return HleCallResult::kUnimplemented;
        for (uint64_t p = args[0]; p < args[1]; p += 8) {
            uint64_t fn = *reinterpret_cast<uint64_t*>(uintptr_t(p));
            if (!fn) continue;
            uint64_t r = g_guest_call(fn, 0, 0, 0, 0);
            if (sym == "_initterm_e" && r) return ok(r);
        }
        return ok(0);
    }
    if (sym == "exit" || sym == "_exit" || sym == "abort" ||
        sym == "terminate" ||
        sym == "_invalid_parameter_noinfo_noreturn") {
        // Guest-requested termination: unwind to the execution
        // gate boundary, never kill the host process silently.
        throw HleGuestExit{sym == "abort" || sym == "terminate" ? 3
                                                             : int(args[0])};
    }
    if (sym == "signal") {
        int sig = int32_t(args[0]);
        if (sig < 0 || sig >= 32) return ok(uint64_t(-1));
        uint64_t prev = g_signal_handlers[sig];
        g_signal_handlers[sig] = args[1];
        return ok(prev);
    }
    if (sym == "set_terminate") {
        uint64_t prev = g_terminate_handler;
        g_terminate_handler = args[0];
        return ok(prev);
    }
    if (sym == "_set_invalid_parameter_handler") {
        uint64_t prev = g_invalid_param_handler;
        g_invalid_param_handler = args[0];
        return ok(prev);
    }
    if (sym == "_seh_filter_exe") return ok(0);
    if (sym == "_control87") return ok(0x027F);
    if (sym == "_wassert") {
        std::fprintf(stderr, "ROTTR guest assert: %s (%s:%lld)\n",
                     read_wide(args[0]).c_str(),
                     read_wide(args[1]).c_str(),
                     (long long)args[2]);
        return ok(0);
    }
    if (sym == "_beginthreadex" || sym == "_beginthread") {
        if (!g_guest_call) return HleCallResult::kUnimplemented;
        uint64_t start = sym == "_beginthreadex" ? args[2] : args[0];
        uint64_t param = sym == "_beginthreadex" ? args[3] : args[2];
        static std::atomic<uint64_t> next_tid{0x20000};
        uint64_t tid = next_tid.fetch_add(0x10);
        HleGuestCallRunner runner = g_guest_call;
        std::thread([runner, start, param] {
            runner(start, param, 0, 0, 0);
        }).detach();
        if (sym == "_beginthreadex" && args[5])
            write_val<uint32_t>(args[5], uint32_t(tid));
        return ok(tid);
    }
    if (sym == "_endthreadex" || sym == "_endthread") {
        g_thread_exit_code = args[0];
        return ok(0);
    }
    if (sym == "__vcrt_initializecriticalsectionex") {
        if (args[0]) std::memset(vp(args[0]), 0, 40);
        return ok(1);
    }
    return HleCallResult::kUnimplemented;
}
}  // namespace rottr::aot
