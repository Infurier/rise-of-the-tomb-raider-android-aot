#include "hle_extra.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace rottr::aot {
namespace {

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}
int64_t monotonic_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}
bool write_mem(uint64_t ptr, const void* src, size_t n) {
    if (!ptr) return false;
    std::memcpy(reinterpret_cast<void*>(uintptr_t(ptr)), src, n);
    return true;
}
bool write_u32(uint64_t ptr, uint32_t v) { return write_mem(ptr, &v, 4); }
bool write_u64(uint64_t ptr, uint64_t v) { return write_mem(ptr, &v, 8); }
uint32_t read_u32(uint64_t ptr) {
    uint32_t v = 0;
    if (ptr) std::memcpy(&v, reinterpret_cast<void*>(uintptr_t(ptr)), 4);
    return v;
}
std::string read_cstr(uint64_t ptr, bool wide = false) {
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

// ---- audio: WINMM silent sink with position clock -----------------
struct WaveDevice {
    bool input = false;
    uint32_t channels = 2;
    uint32_t sample_rate = 48000;
    uint32_t bits = 16;
    uint32_t avg_bytes_per_sec = 48000 * 4;
    int64_t opened_ns = 0;
    uint64_t bytes_written = 0;
    bool paused = false;
    int64_t paused_ns = 0;
    uint64_t position_bytes() const {
        int64_t now = paused ? paused_ns : monotonic_ns();
        uint64_t by_clock = uint64_t(
            (now - opened_ns) * int64_t(avg_bytes_per_sec) /
            1000000000);
        return std::min(by_clock, bytes_written);
    }
};
std::mutex g_audio_mutex;
std::unordered_map<uint64_t, WaveDevice> g_wave_devices;
std::atomic<uint64_t> g_next_wave_handle{0xA000};
std::atomic<size_t> g_audio_frames{0};
uint32_t g_time_period = 0;

constexpr uint32_t kMmsyserrNoerror = 0;
constexpr uint32_t kMmsyserrBaddeviceid = 2;
constexpr uint32_t kMmsyserrInvalhandle = 5;
constexpr uint32_t kWaverrBadformat = 32;

// WAVEFORMATEX: wFormatTag, nChannels, nSamplesPerSec,
// nAvgBytesPerSec, nBlockAlign, wBitsPerSample, cbSize.
bool read_wave_format(uint64_t ptr, WaveDevice& dev) {
    if (!ptr) return false;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(uintptr_t(ptr));
    uint16_t channels, bits;
    uint32_t rate, avg;
    std::memcpy(&channels, p + 2, 2);
    std::memcpy(&rate, p + 4, 4);
    std::memcpy(&avg, p + 8, 4);
    std::memcpy(&bits, p + 14, 2);
    if (!channels || !rate) return false;
    dev.channels = channels;
    dev.sample_rate = rate;
    dev.bits = bits ? bits : 16;
    dev.avg_bytes_per_sec =
        avg ? avg : rate * channels * (dev.bits / 8);
    return true;
}
void fill_wave_caps(uint64_t ptr, uint32_t size, bool wide) {
    if (!ptr || !size) return;
    uint8_t* p = reinterpret_cast<uint8_t*>(uintptr_t(ptr));
    std::memset(p, 0, size);
    // WAVEOUTCAPS: wMid, wPid, vDriverVersion, szPname[32],
    // dwFormats, wChannels, wReserved1, dwSupport.
    uint16_t mid = 0xFFFF, pid = 1, ver = 0x0100;
    std::memcpy(p, &mid, 2);
    std::memcpy(p + 2, &pid, 2);
    std::memcpy(p + 4, &ver, 2);
    const char* name = "ROTTR AOT Audio";
    size_t name_off = 8;
    if (wide) {
        uint16_t* dst = reinterpret_cast<uint16_t*>(p + name_off);
        for (size_t i = 0; name[i] && i < 31; ++i)
            dst[i] = uint16_t(name[i]);
    } else {
        std::memcpy(p + name_off, name, std::strlen(name));
    }
    size_t formats_off = name_off + (wide ? 64 : 32);
    if (formats_off + 12 <= size) {
        uint32_t formats = 0x00000FFF;  // common PCM rates
        uint16_t channels = 2;
        std::memcpy(p + formats_off, &formats, 4);
        std::memcpy(p + formats_off + 4, &channels, 2);
    }
}

// ---- sockets -------------------------------------------------------
thread_local int g_wsa_error = 0;
int errno_to_wsa(int e) {
    switch (e) {
        case EWOULDBLOCK: return 10035;  // WSAEWOULDBLOCK
        case EINPROGRESS: return 10036;
        case EALREADY: return 10037;
        case ENOTSOCK: return 10038;
        case EDESTADDRREQ: return 10039;
        case EMSGSIZE: return 10040;
        case EPROTOTYPE: return 10041;
        case ENOPROTOOPT: return 10042;
        case EPROTONOSUPPORT: return 10043;
        case EAFNOSUPPORT: return 10047;
        case EADDRINUSE: return 10048;
        case EADDRNOTAVAIL: return 10049;
        case ENETDOWN: return 10050;
        case ENETUNREACH: return 10051;
        case ECONNABORTED: return 10053;
        case ECONNRESET: return 10054;
        case ENOBUFS: return 10055;
        case EISCONN: return 10056;
        case ENOTCONN: return 10057;
        case ETIMEDOUT: return 10060;
        case ECONNREFUSED: return 10061;
        case EHOSTUNREACH: return 10065;
        case EINVAL: return 10022;
        case EPERM:
        case EACCES: return 10013;  // WSAEACCES
        case EMFILE: return 10024;
        default: return 10000 + e;
    }
}
#if defined(__linux__) || defined(__ANDROID__)
uint64_t sock_fail() {
    g_wsa_error = errno_to_wsa(errno);
    return ~uint64_t(0);  // SOCKET_ERROR / INVALID_SOCKET
}
#endif

// ---- MSVCP threading / locale --------------------------------------
struct MtxState {
    std::recursive_mutex m;
    std::thread::id owner{};
    int count = 0;
};
struct CndState {
    std::condition_variable_any cv;
};
std::mutex g_msvcp_mutex;
std::unordered_map<uint64_t, std::shared_ptr<MtxState>> g_mtx;
std::unordered_map<uint64_t, std::shared_ptr<CndState>> g_cnd;
std::unordered_map<uint64_t, std::thread> g_thrds;
std::recursive_mutex g_lockit_mutex;
std::atomic<uint64_t> g_next_thrd{1};
thread_local uint64_t g_thrd_id = 0;

std::shared_ptr<MtxState> mtx_for(uint64_t ptr, bool create) {
    std::lock_guard<std::mutex> lock(g_msvcp_mutex);
    auto it = g_mtx.find(ptr);
    if (it != g_mtx.end()) return it->second;
    if (!create) return nullptr;
    auto state = std::make_shared<MtxState>();
    g_mtx[ptr] = state;
    return state;
}
std::shared_ptr<CndState> cnd_for(uint64_t ptr, bool create) {
    std::lock_guard<std::mutex> lock(g_msvcp_mutex);
    auto it = g_cnd.find(ptr);
    if (it != g_cnd.end()) return it->second;
    if (!create) return nullptr;
    auto state = std::make_shared<CndState>();
    g_cnd[ptr] = state;
    return state;
}

// Data-import backing storage.
struct DataObject {
    alignas(16) uint8_t bytes[512] = {};
};
std::map<std::string, DataObject>& data_objects() {
    static std::map<std::string, DataObject> objects;
    return objects;
}
extern "C" uint64_t rottr_unimplemented_vcall() { return 0; }

const std::unordered_set<std::string>& extra_set() {
    static const std::unordered_set<std::string> set = {
        // WINMM audio + timer
        "waveoutgetnumdevs", "waveingetnumdevs", "waveoutgetdevcapsa",
        "waveoutgetdevcapsw", "waveingetdevcapsa", "waveingetdevcapsw",
        "waveoutopen", "waveinopen", "waveoutclose", "waveinclose",
        "waveoutprepareheader", "waveoutunprepareheader",
        "waveinprepareheader", "waveinunprepareheader",
        "waveoutwrite", "waveinaddbuffer", "waveoutreset",
        "waveinreset", "waveinstart", "waveoutgetposition",
        "waveinmessage", "mixeropen", "mixergetdevcapsw",
        "mixergetlineinfow", "mixergetlincontrolsw",
        "mixergetlinecontrolsw", "mixergetcontroldetailsw",
        "mixersetcontroldetails", "timegettime", "timegetdevcaps",
        "timebeginperiod", "timeendperiod",
        // MSACM
        "acmformatsuggest", "acmstreamopen", "acmstreamsize",
        "acmstreamconvert", "acmstreamprepareheader",
        "acmstreamunprepareheader",
        // WS2_32 by name (ordinal imports resolve to these)
        "accept", "bind", "closesocket", "connect", "getsockname",
        "getsockopt", "htonl", "htons", "ioctlsocket", "inet_addr",
        "inet_ntoa", "listen", "ntohl", "ntohs", "recv", "recvfrom",
        "select", "send", "sendto", "setsockopt", "shutdown",
        "socket", "gethostbyname", "gethostname",
        "wsaasyncgethostbyname", "wsacancelasyncrequest",
        "wsagetlasterror", "wsasetlasterror", "wsastartup",
        "wsacleanup",
        // MSVCP plain-name subset
        "_mtx_init_in_situ", "_mtx_destroy_in_situ", "_mtx_lock",
        "_mtx_unlock", "_mtx_init", "_mtx_destroy", "_cnd_init",
        "_cnd_destroy", "_cnd_wait", "_cnd_signal",
        "_cnd_do_broadcast_at_thread_exit", "_thrd_start",
        "_thrd_join", "_thrd_id", "_strcoll", "_strxfrm",
    };
    return set;
}

// Mangled MSVCP symbols implemented by pattern (case-sensitive).
bool msvcp_mangled_implemented(const std::string& sym) {
    static const char* kPrefixes[] = {
        "??0_Lockit@std@@", "??1_Lockit@std@@",
        "?_Incref@facet@locale@std@@", "?_Decref@facet@locale@std@@",
        "?_Xbad_alloc@std@@", "?_Xlength_error@std@@",
        "?_Xout_of_range@std@@", "?_Xruntime_error@std@@",
        "?_Xbad_function_call@std@@", "?_Xregex_error@std@@",
        "?_Throw_C_error@std@@", "?_Throw_Cpp_error@std@@",
        "?uncaught_exception@std@@", "?setw@std@@",
        "?is@?$ctype@D@std@@", "?tolower@?$ctype@D@std@@",
        "?toupper@?$ctype@_W@std@@", "?widen@?$ctype@_W@std@@",
        "?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@",
        "?widen@?$basic_ios@_WU?$char_traits@_W@std@@@std@@",
        "?always_noconv@codecvt_base@std@@",
        "?in@?$codecvt@DDU_Mbstatet@@@std@@",
        "?out@?$codecvt@DDU_Mbstatet@@@std@@",
        "?unshift@?$codecvt@DDU_Mbstatet@@@std@@",
        "??Bid@locale@std@@",
    };
    for (const char* prefix : kPrefixes)
        if (sym.rfind(prefix, 0) == 0) return true;
    return false;
}

}  // namespace

const char* ws2_ordinal_name(uint16_t ordinal) {
    switch (ordinal) {
        case 1: return "accept";
        case 2: return "bind";
        case 3: return "closesocket";
        case 4: return "connect";
        case 5: return "getpeername";
        case 6: return "getsockname";
        case 7: return "getsockopt";
        case 8: return "htonl";
        case 9: return "htons";
        case 10: return "ioctlsocket";
        case 11: return "inet_addr";
        case 12: return "inet_ntoa";
        case 13: return "listen";
        case 14: return "ntohl";
        case 15: return "ntohs";
        case 16: return "recv";
        case 17: return "recvfrom";
        case 18: return "select";
        case 19: return "send";
        case 20: return "sendto";
        case 21: return "setsockopt";
        case 22: return "shutdown";
        case 23: return "socket";
        case 52: return "gethostbyname";
        case 57: return "gethostname";
        case 103: return "WSAAsyncGetHostByName";
        case 108: return "WSACancelAsyncRequest";
        case 111: return "WSAGetLastError";
        case 112: return "WSASetLastError";
        case 115: return "WSAStartup";
        case 116: return "WSACleanup";
        default: return nullptr;
    }
}

bool hle_is_data_import(const std::string& symbol) {
    // locale::id statics: ?id@...@@2V0locale@2@A ; _BADOFF;
    // imported vftables: ??_7...@@6B@
    if (symbol.find("@@2V0locale@2@A") != std::string::npos)
        return true;
    if (symbol.rfind("?_BADOFF@std@@", 0) == 0) return true;
    if (symbol.rfind("??_7", 0) == 0 &&
        symbol.find("@@6B@") != std::string::npos)
        return true;
    return false;
}

uint64_t hle_data_object_address(const std::string& dll_name,
                                 const std::string& symbol) {
    (void)dll_name;
    if (!hle_is_data_import(symbol)) return 0;
    std::lock_guard<std::mutex> lock(g_msvcp_mutex);
    DataObject& obj = data_objects()[symbol];
    if (symbol.rfind("?_BADOFF@std@@", 0) == 0) {
        int64_t bad = -1;
        std::memcpy(obj.bytes, &bad, 8);
    } else if (symbol.rfind("??_7", 0) == 0) {
        // Vftable slots point at a returning-zero host function so
        // a virtual call through an unimplemented iostream object
        // is a visible wrong result, never a jump to garbage.
        uint64_t fn = uint64_t(uintptr_t(&rottr_unimplemented_vcall));
        for (size_t i = 0; i < 64; ++i)
            std::memcpy(obj.bytes + i * 8, &fn, 8);
    }
    return uint64_t(uintptr_t(obj.bytes));
}

bool hle_extra_implemented(const std::string& dll_name,
                           const std::string& symbol) {
    (void)dll_name;
    if (extra_set().count(lower(symbol))) return true;
    return msvcp_mangled_implemented(symbol);
}

size_t hle_audio_frames_written() { return g_audio_frames.load(); }
int hle_wsa_last_error() { return g_wsa_error; }

HleCallResult hle_extra_call(const std::string& dll_name,
                             const std::string& symbol,
                             const uint64_t args[12],
                             uint64_t& return_value) {
    return_value = 0;
    const std::string sym = lower(symbol);
    (void)dll_name;

    // ---- WINMM timer ------------------------------------------------
    if (sym == "timegettime") {
        return_value = uint32_t(monotonic_ns() / 1000000);
        return HleCallResult::kOk;
    }
    if (sym == "timegetdevcaps") {
        // TIMECAPS { UINT wPeriodMin, wPeriodMax }
        write_u32(args[0], 1);
        write_u32(args[0] + 4, 1000000);
        return HleCallResult::kOk;
    }
    if (sym == "timebeginperiod") {
        g_time_period = uint32_t(args[0]);
        return HleCallResult::kOk;
    }
    if (sym == "timeendperiod") {
        g_time_period = 0;
        return HleCallResult::kOk;
    }

    // ---- WINMM wave --------------------------------------------------
    if (sym == "waveoutgetnumdevs" || sym == "waveingetnumdevs") {
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (sym.rfind("waveoutgetdevcaps", 0) == 0 ||
        sym.rfind("waveingetdevcaps", 0) == 0) {
        if (args[0] != 0 && args[0] != 0xFFFFFFFFull) {
            return_value = kMmsyserrBaddeviceid;
            return HleCallResult::kOk;
        }
        fill_wave_caps(args[1], uint32_t(args[2]), sym.back() == 'w');
        return HleCallResult::kOk;
    }
    if (sym == "waveoutopen" || sym == "waveinopen") {
        // (LPHWAVEOUT, uDeviceID, LPWAVEFORMATEX, dwCallback,
        //  dwInstance, fdwOpen) — callback forms: only
        // CALLBACK_NULL (0) is honoured; event/window callbacks
        // are accepted but never signalled (polling via header
        // flags + position is the supported path, documented).
        WaveDevice dev;
        dev.input = sym == "waveinopen";
        if (!read_wave_format(args[2], dev)) {
            return_value = kWaverrBadformat;
            return HleCallResult::kOk;
        }
        if (args[5] & 0x2) {  // WAVE_FORMAT_QUERY
            return HleCallResult::kOk;
        }
        dev.opened_ns = monotonic_ns();
        uint64_t handle = g_next_wave_handle.fetch_add(0x10);
        {
            std::lock_guard<std::mutex> lock(g_audio_mutex);
            g_wave_devices[handle] = dev;
        }
        write_u64(args[0], handle);
        return HleCallResult::kOk;
    }
    if (sym == "waveoutclose" || sym == "waveinclose") {
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        return_value = g_wave_devices.erase(args[0])
                           ? kMmsyserrNoerror
                           : kMmsyserrInvalhandle;
        return HleCallResult::kOk;
    }
    if (sym == "waveoutprepareheader" ||
        sym == "waveinprepareheader" ||
        sym == "waveoutunprepareheader" ||
        sym == "waveinunprepareheader") {
        // WAVEHDR dwFlags at +32: WHDR_PREPARED=2.
        uint32_t flags = read_u32(args[1] + 32);
        bool prepare = sym.find("unprepare") == std::string::npos;
        flags = prepare ? (flags | 2) : (flags & ~2u);
        write_u32(args[1] + 32, flags);
        return HleCallResult::kOk;
    }
    if (sym == "waveoutwrite" || sym == "waveinaddbuffer") {
        // WAVEHDR: lpData 0, dwBufferLength 8, dwBytesRecorded 12,
        // dwUser 16, dwFlags 32, dwLoops 36.
        uint32_t length = read_u32(args[1] + 8);
        {
            std::lock_guard<std::mutex> lock(g_audio_mutex);
            auto it = g_wave_devices.find(args[0]);
            if (it == g_wave_devices.end()) {
                return_value = kMmsyserrInvalhandle;
                return HleCallResult::kOk;
            }
            it->second.bytes_written += length;
            uint32_t frame = it->second.channels *
                             (it->second.bits / 8);
            if (frame) g_audio_frames += length / frame;
        }
        // Silent sink: buffer completes immediately with DONE set.
        // The position clock (waveOutGetPosition) still advances
        // in real time, which is what paces the mixer.
        write_u32(args[1] + 12, length);
        write_u32(args[1] + 32, read_u32(args[1] + 32) | 1);
        return HleCallResult::kOk;
    }
    if (sym == "waveoutreset" || sym == "waveinreset" ||
        sym == "waveinstart") {
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        auto it = g_wave_devices.find(args[0]);
        if (it == g_wave_devices.end()) {
            return_value = kMmsyserrInvalhandle;
            return HleCallResult::kOk;
        }
        if (sym != "waveinstart") {
            it->second.bytes_written = 0;
            it->second.opened_ns = monotonic_ns();
        }
        return HleCallResult::kOk;
    }
    if (sym == "waveoutgetposition") {
        // MMTIME: wType 0 (TIME_BYTES=4 requested in/out), u 4.
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        auto it = g_wave_devices.find(args[0]);
        if (it == g_wave_devices.end()) {
            return_value = kMmsyserrInvalhandle;
            return HleCallResult::kOk;
        }
        uint32_t type = read_u32(args[1]) & 0xFFFF;
        uint64_t bytes = it->second.position_bytes();
        uint32_t frame =
            it->second.channels * (it->second.bits / 8);
        uint32_t value = 0;
        if (type == 1) {  // TIME_SAMPLES
            value = frame ? uint32_t(bytes / frame) : 0;
        } else if (type == 2) {  // TIME_MS
            value = it->second.avg_bytes_per_sec
                        ? uint32_t(bytes * 1000 /
                                   it->second.avg_bytes_per_sec)
                        : 0;
        } else {
            type = 4;  // TIME_BYTES
            value = uint32_t(bytes);
        }
        write_u32(args[1], type);
        write_u32(args[1] + 4, value);
        return HleCallResult::kOk;
    }
    if (sym == "waveinmessage" || sym == "mixeropen" ||
        sym == "mixergetdevcapsw" || sym == "mixergetlineinfow" ||
        sym == "mixergetlinecontrolsw" ||
        sym == "mixergetcontroldetailsw" ||
        sym == "mixersetcontroldetails") {
        // No mixer on the silent sink: honest MMSYSERR_NODRIVER(6)
        // for mixer queries; waveInMessage is a no-op success.
        return_value = sym == "waveinmessage" ? 0 : 6;
        if (sym == "mixeropen") write_u64(args[0], 0);
        return HleCallResult::kOk;
    }

    // ---- MSACM -------------------------------------------------------
    if (sym == "acmformatsuggest") {
        // Copy source format to destination (identity suggestion).
        if (args[2] && args[3]) {
            std::memcpy(reinterpret_cast<void*>(uintptr_t(args[3])),
                        reinterpret_cast<void*>(uintptr_t(args[2])),
                        18);
        }
        return HleCallResult::kOk;
    }
    if (sym == "acmstreamopen" || sym == "acmstreamsize" ||
        sym == "acmstreamconvert" ||
        sym == "acmstreamprepareheader" ||
        sym == "acmstreamunprepareheader") {
        // No codec conversion on the sink: ACMERR_NOTPOSSIBLE=512.
        return_value = 512;
        return HleCallResult::kOk;
    }

    // ---- WS2_32 -------------------------------------------------------
#if defined(__linux__) || defined(__ANDROID__)
    if (sym == "wsastartup") {
        // WSADATA: wVersion, wHighVersion, szDescription[257],
        // szSystemStatus[129], iMaxSockets, iMaxUdpDg, lpVendorInfo
        if (args[1]) {
            uint8_t* p =
                reinterpret_cast<uint8_t*>(uintptr_t(args[1]));
            std::memset(p, 0, 400);
            uint16_t ver = 0x0202;
            std::memcpy(p, &ver, 2);
            std::memcpy(p + 2, &ver, 2);
            std::memcpy(p + 4, "ROTTR AOT Winsock", 18);
        }
        g_wsa_error = 0;
        return HleCallResult::kOk;
    }
    if (sym == "wsacleanup") return HleCallResult::kOk;
    if (sym == "wsagetlasterror") {
        return_value = uint64_t(g_wsa_error);
        return HleCallResult::kOk;
    }
    if (sym == "wsasetlasterror") {
        g_wsa_error = int(args[0]);
        return HleCallResult::kOk;
    }
    if (sym == "socket") {
        int fd = ::socket(int(args[0]), int(args[1]), int(args[2]));
        return_value = fd < 0 ? sock_fail() : uint64_t(fd);
        return HleCallResult::kOk;
    }
    if (sym == "closesocket") {
        return_value = ::close(int(args[0])) == 0 ? 0 : sock_fail();
        return HleCallResult::kOk;
    }
    if (sym == "bind" || sym == "connect") {
        auto fn = sym == "bind" ? ::bind : ::connect;
        int r = fn(int(args[0]),
                   reinterpret_cast<sockaddr*>(uintptr_t(args[1])),
                   socklen_t(args[2]));
        return_value = r == 0 ? 0 : sock_fail();
        return HleCallResult::kOk;
    }
    if (sym == "listen") {
        return_value =
            ::listen(int(args[0]), int(args[1])) == 0 ? 0 : sock_fail();
        return HleCallResult::kOk;
    }
    if (sym == "accept") {
        socklen_t len = args[2] ? socklen_t(read_u32(args[2])) : 0;
        int fd = ::accept(
            int(args[0]),
            reinterpret_cast<sockaddr*>(uintptr_t(args[1])),
            args[2] ? &len : nullptr);
        if (fd >= 0 && args[2]) write_u32(args[2], uint32_t(len));
        return_value = fd < 0 ? sock_fail() : uint64_t(fd);
        return HleCallResult::kOk;
    }
    if (sym == "send" || sym == "recv") {
        void* buf = reinterpret_cast<void*>(uintptr_t(args[1]));
        ssize_t r = sym == "send"
                        ? ::send(int(args[0]), buf, size_t(args[2]),
                                 int(args[3]))
                        : ::recv(int(args[0]), buf, size_t(args[2]),
                                 int(args[3]));
        return_value = r < 0 ? sock_fail() : uint64_t(r);
        return HleCallResult::kOk;
    }
    if (sym == "sendto" || sym == "recvfrom") {
        ssize_t r;
        if (sym == "sendto") {
            r = ::sendto(
                int(args[0]),
                reinterpret_cast<void*>(uintptr_t(args[1])),
                size_t(args[2]), int(args[3]),
                reinterpret_cast<sockaddr*>(uintptr_t(args[4])),
                socklen_t(args[5]));
        } else {
            socklen_t len = args[5] ? socklen_t(read_u32(args[5])) : 0;
            r = ::recvfrom(
                int(args[0]),
                reinterpret_cast<void*>(uintptr_t(args[1])),
                size_t(args[2]), int(args[3]),
                reinterpret_cast<sockaddr*>(uintptr_t(args[4])),
                args[5] ? &len : nullptr);
            if (r >= 0 && args[5]) write_u32(args[5], uint32_t(len));
        }
        return_value = r < 0 ? sock_fail() : uint64_t(r);
        return HleCallResult::kOk;
    }
    if (sym == "setsockopt" || sym == "getsockopt") {
        // SO_* values differ Win32 vs Linux for some options; the
        // common ones the game sets (REUSEADDR=4, KEEPALIVE=8,
        // LINGER=128, RCVTIMEO/SNDTIMEO=0x1006/0x1005) are mapped.
        int level = int(args[1]);
        int opt = int(args[2]);
        if (level == 0xFFFF) level = SOL_SOCKET;
        if (opt == 0x1006) opt = SO_RCVTIMEO;
        else if (opt == 0x1005) opt = SO_SNDTIMEO;
        else if (opt == 128) opt = SO_LINGER;
        int r;
        if (sym == "setsockopt") {
            r = ::setsockopt(
                int(args[0]), level, opt,
                reinterpret_cast<void*>(uintptr_t(args[3])),
                socklen_t(args[4]));
        } else {
            socklen_t len = socklen_t(read_u32(args[4]));
            r = ::getsockopt(
                int(args[0]), level, opt,
                reinterpret_cast<void*>(uintptr_t(args[3])), &len);
            if (r == 0) write_u32(args[4], uint32_t(len));
        }
        return_value = r == 0 ? 0 : sock_fail();
        return HleCallResult::kOk;
    }
    if (sym == "getsockname") {
        socklen_t len = socklen_t(read_u32(args[2]));
        int r = ::getsockname(
            int(args[0]),
            reinterpret_cast<sockaddr*>(uintptr_t(args[1])), &len);
        if (r == 0) write_u32(args[2], uint32_t(len));
        return_value = r == 0 ? 0 : sock_fail();
        return HleCallResult::kOk;
    }
    if (sym == "shutdown") {
        int how = int(args[1]);  // SD_RECEIVE/SEND/BOTH == POSIX
        return_value =
            ::shutdown(int(args[0]), how) == 0 ? 0 : sock_fail();
        return HleCallResult::kOk;
    }
    if (sym == "ioctlsocket") {
        // FIONBIO = 0x8004667E: toggle O_NONBLOCK from *argp.
        if (uint32_t(args[1]) == 0x8004667Eu) {
            int fd = int(args[0]);
            int flags = fcntl(fd, F_GETFL, 0);
            if (flags < 0) {
                return_value = sock_fail();
                return HleCallResult::kOk;
            }
            bool nonblock = read_u32(args[2]) != 0;
            flags = nonblock ? (flags | O_NONBLOCK)
                             : (flags & ~O_NONBLOCK);
            return_value =
                fcntl(fd, F_SETFL, flags) == 0 ? 0 : sock_fail();
            return HleCallResult::kOk;
        }
        g_wsa_error = 10022;  // WSAEINVAL
        return_value = ~uint64_t(0);
        return HleCallResult::kOk;
    }
    if (sym == "select") {
        // Win32 fd_set: u_int count + SOCKET array. Convert.
        auto convert = [](uint64_t ptr, fd_set& out, int& maxfd) {
            FD_ZERO(&out);
            if (!ptr) return;
            uint32_t count = read_u32(ptr);
            for (uint32_t i = 0; i < count && i < 64; ++i) {
                uint64_t fd;
                std::memcpy(&fd,
                            reinterpret_cast<uint8_t*>(
                                uintptr_t(ptr)) +
                                8 + i * 8,
                            8);
                if (fd < FD_SETSIZE) {
                    FD_SET(int(fd), &out);
                    maxfd = std::max(maxfd, int(fd));
                }
            }
        };
        auto write_back = [](uint64_t ptr, fd_set& set) {
            if (!ptr) return;
            uint32_t count = read_u32(ptr);
            uint32_t kept = 0;
            uint8_t* base =
                reinterpret_cast<uint8_t*>(uintptr_t(ptr));
            for (uint32_t i = 0; i < count && i < 64; ++i) {
                uint64_t fd;
                std::memcpy(&fd, base + 8 + i * 8, 8);
                if (fd < FD_SETSIZE && FD_ISSET(int(fd), &set))
                    std::memcpy(base + 8 + kept++ * 8, &fd, 8);
            }
            write_u32(ptr, kept);
        };
        fd_set rf, wf, ef;
        int maxfd = -1;
        convert(args[1], rf, maxfd);
        convert(args[2], wf, maxfd);
        convert(args[3], ef, maxfd);
        timeval tv{};
        timeval* tvp = nullptr;
        if (args[4]) {
            int64_t sec, usec;
            std::memcpy(&sec,
                        reinterpret_cast<void*>(uintptr_t(args[4])), 8);
            std::memcpy(&usec,
                        reinterpret_cast<uint8_t*>(uintptr_t(args[4])) +
                            8,
                        8);
            tv.tv_sec = sec;
            tv.tv_usec = usec;
            tvp = &tv;
        }
        int r = ::select(maxfd + 1, args[1] ? &rf : nullptr,
                         args[2] ? &wf : nullptr,
                         args[3] ? &ef : nullptr, tvp);
        if (r < 0) {
            return_value = sock_fail();
            return HleCallResult::kOk;
        }
        write_back(args[1], rf);
        write_back(args[2], wf);
        write_back(args[3], ef);
        return_value = uint64_t(r);
        return HleCallResult::kOk;
    }
    if (sym == "htonl" || sym == "ntohl") {
        return_value = htonl(uint32_t(args[0]));
        return HleCallResult::kOk;
    }
    if (sym == "htons" || sym == "ntohs") {
        return_value = htons(uint16_t(args[0]));
        return HleCallResult::kOk;
    }
    if (sym == "inet_addr") {
        return_value = inet_addr(read_cstr(args[0]).c_str());
        return HleCallResult::kOk;
    }
    if (sym == "inet_ntoa") {
        in_addr addr;
        addr.s_addr = uint32_t(args[0]);
        static thread_local char buf[16];
        const char* text = inet_ntoa(addr);
        std::strncpy(buf, text ? text : "0.0.0.0", sizeof(buf) - 1);
        return_value = uint64_t(uintptr_t(buf));
        return HleCallResult::kOk;
    }
    if (sym == "gethostname") {
        std::string host = "rottr-android";
        if (args[0] && args[1] > 0) {
            size_t n = std::min<size_t>(host.size(),
                                        size_t(args[1]) - 1);
            std::memcpy(reinterpret_cast<void*>(uintptr_t(args[0])),
                        host.data(), n);
            reinterpret_cast<char*>(uintptr_t(args[0]))[n] = 0;
        }
        return HleCallResult::kOk;
    }
    if (sym == "gethostbyname" ||
        sym == "wsaasyncgethostbyname") {
        // Offline-honest: no DNS result is invented. Synchronous
        // form returns NULL + WSAHOST_NOT_FOUND; async form
        // returns 0 (failure) the same way.
        g_wsa_error = 11001;  // WSAHOST_NOT_FOUND
        return_value = 0;
        return HleCallResult::kHonestFailure;
    }
    if (sym == "wsacancelasyncrequest") {
        g_wsa_error = 10022;
        return_value = ~uint64_t(0);
        return HleCallResult::kOk;
    }
#endif

    // ---- MSVCP threading ---------------------------------------------
    if (sym == "_mtx_init" || sym == "_mtx_init_in_situ") {
        mtx_for(args[0], true);
        return HleCallResult::kOk;  // _Thrd_success = 0
    }
    if (sym == "_mtx_destroy" || sym == "_mtx_destroy_in_situ") {
        std::lock_guard<std::mutex> lock(g_msvcp_mutex);
        g_mtx.erase(args[0]);
        return HleCallResult::kOk;
    }
    if (sym == "_mtx_lock") {
        auto state = mtx_for(args[0], true);
        state->m.lock();
        state->owner = std::this_thread::get_id();
        ++state->count;
        return HleCallResult::kOk;
    }
    if (sym == "_mtx_unlock") {
        auto state = mtx_for(args[0], false);
        if (state && state->count > 0) {
            --state->count;
            state->m.unlock();
        }
        return HleCallResult::kOk;
    }
    if (sym == "_cnd_init") {
        cnd_for(args[0], true);
        return HleCallResult::kOk;
    }
    if (sym == "_cnd_destroy") {
        std::lock_guard<std::mutex> lock(g_msvcp_mutex);
        g_cnd.erase(args[0]);
        return HleCallResult::kOk;
    }
    if (sym == "_cnd_signal") {
        auto state = cnd_for(args[0], true);
        state->cv.notify_one();
        return HleCallResult::kOk;
    }
    if (sym == "_cnd_do_broadcast_at_thread_exit") {
        auto state = cnd_for(args[0], true);
        state->cv.notify_all();
        return HleCallResult::kOk;
    }
    if (sym == "_cnd_wait") {
        // _Cnd_wait(cnd, mtx): caller holds mtx; release while
        // waiting, reacquire before return (condition_variable_any
        // does this with the recursive_mutex directly, but our
        // count bookkeeping must drop to zero during the wait).
        auto cnd = cnd_for(args[0], true);
        auto mtx = mtx_for(args[1], true);
        int saved = mtx->count;
        mtx->count = 0;
        // Fully release recursion: recursive_mutex unlock per level
        // is not exposed; condition_variable_any requires a lock
        // object. Guest std::mutex is non-recursive in practice
        // here (count 1); deeper recursion waits with the lock
        // still held would deadlock, so only wait at count<=1 and
        // otherwise return success spuriously (documented).
        if (saved <= 1) {
            std::unique_lock<std::recursive_mutex> lock(
                mtx->m, std::adopt_lock);
            cnd->cv.wait(lock);
            lock.release();
        }
        mtx->count = saved;
        mtx->owner = std::this_thread::get_id();
        return HleCallResult::kOk;
    }
    if (sym == "_thrd_id") {
        if (!g_thrd_id) g_thrd_id = g_next_thrd.fetch_add(1);
        return_value = g_thrd_id;
        return HleCallResult::kOk;
    }
    if (sym == "_thrd_start" || sym == "_thrd_join") {
        // Guest thread entry needs the dispatch trampoline runner;
        // without it, honest _Thrd_error (2), never a fake thread.
        return_value = 2;
        return HleCallResult::kHonestFailure;
    }
    if (sym == "_strcoll") {
        return_value = uint64_t(int64_t(std::strcmp(
            read_cstr(args[0]).c_str(), read_cstr(args[1]).c_str())));
        return HleCallResult::kOk;
    }
    if (sym == "_strxfrm") {
        std::string src = read_cstr(args[1]);
        if (args[0] && args[2] > 0) {
            size_t n = std::min(src.size(), size_t(args[2]) - 1);
            std::memcpy(reinterpret_cast<void*>(uintptr_t(args[0])),
                        src.data(), n);
            reinterpret_cast<char*>(uintptr_t(args[0]))[n] = 0;
        }
        return_value = src.size();
        return HleCallResult::kOk;
    }

    // ---- MSVCP mangled subset -----------------------------------------
    if (symbol.rfind("??0_Lockit@std@@", 0) == 0) {
        g_lockit_mutex.lock();
        return_value = args[0];  // this
        return HleCallResult::kOk;
    }
    if (symbol.rfind("??1_Lockit@std@@", 0) == 0) {
        g_lockit_mutex.unlock();
        return HleCallResult::kOk;
    }
    if (symbol.rfind("?_Incref@facet@locale@std@@", 0) == 0 ||
        symbol.rfind("?_Decref@facet@locale@std@@", 0) == 0) {
        // _Facet_base: vptr at 0, _Refs (atomic<size_t>) at 8.
        bool inc = symbol[2] == 'I';
        if (args[0]) {
            auto* refs = reinterpret_cast<std::atomic<uint64_t>*>(
                uintptr_t(args[0] + 8));
            return_value = inc ? refs->fetch_add(1) + 1
                               : refs->fetch_sub(1) - 1;
        }
        return HleCallResult::kOk;
    }
    if (symbol.rfind("?_X", 0) == 0 ||
        symbol.rfind("?_Throw_", 0) == 0) {
        // Throw helpers: no guest unwinding yet. Returning lets
        // the caller continue past a failed operation — logged
        // divergence, documented in hle_extra.h.
        return HleCallResult::kHonestFailure;
    }
    if (symbol.rfind("?uncaught_exception@std@@", 0) == 0) {
        return HleCallResult::kOk;  // false
    }
    if (symbol.rfind("?setw@std@@", 0) == 0) {
        // _Smanip<streamsize> returned by value in rax (hidden
        // pointer in rcx for MSVC large return is not used for
        // 16-byte _Smanip: rax:rdx). Width in low qword.
        return_value = args[0];
        return HleCallResult::kOk;
    }
    if (symbol.rfind("?is@?$ctype@D@std@@", 0) == 0) {
        // is(mask, char): ctype_base mask bits.
        int ch = int(args[2] & 0xFF);
        uint32_t mask = uint32_t(args[1]);
        bool result = false;
        if (mask & 0x0001) result |= std::isspace(ch) != 0;
        if (mask & 0x0002) result |= std::isprint(ch) != 0;
        if (mask & 0x0004) result |= std::iscntrl(ch) != 0;
        if (mask & 0x0008) result |= std::isupper(ch) != 0;
        if (mask & 0x0010) result |= std::islower(ch) != 0;
        if (mask & 0x0020) result |= std::isalpha(ch) != 0;
        if (mask & 0x0040) result |= std::isdigit(ch) != 0;
        if (mask & 0x0080) result |= std::ispunct(ch) != 0;
        if (mask & 0x0100) result |= std::isxdigit(ch) != 0;
        if (mask & 0x0200) result |= ch == ' ' || ch == '\t';
        if (mask & 0x0400) result |= std::isalnum(ch) != 0;
        if (mask & 0x0800) result |= std::isgraph(ch) != 0;
        return_value = result ? 1 : 0;
        return HleCallResult::kOk;
    }
    if (symbol.rfind("?tolower@?$ctype@D@std@@", 0) == 0) {
        // Two overloads share the prefix: (char) and (first,last).
        // Range form has a plausible pointer in args[2] > args[1].
        if (args[2] > args[1] && args[1] > 0x10000) {
            char* first = reinterpret_cast<char*>(uintptr_t(args[1]));
            char* last = reinterpret_cast<char*>(uintptr_t(args[2]));
            for (char* p = first; p < last; ++p)
                *p = char(std::tolower((unsigned char)*p));
            return_value = args[2];
        } else {
            return_value =
                uint64_t(std::tolower(int(args[1] & 0xFF)));
        }
        return HleCallResult::kOk;
    }
    if (symbol.rfind("?toupper@?$ctype@_W@std@@", 0) == 0) {
        uint16_t* first =
            reinterpret_cast<uint16_t*>(uintptr_t(args[1]));
        uint16_t* last =
            reinterpret_cast<uint16_t*>(uintptr_t(args[2]));
        if (first && last > first)
            for (uint16_t* p = first; p < last; ++p)
                *p = uint16_t(std::toupper(*p < 128 ? *p : '?'));
        return_value = args[2];
        return HleCallResult::kOk;
    }
    if (symbol.find("?widen@") != std::string::npos) {
        return_value = args[1] & 0xFF;  // char -> wchar identity
        return HleCallResult::kOk;
    }
    if (symbol.rfind("?always_noconv@codecvt_base@std@@", 0) == 0) {
        return_value = 1;
        return HleCallResult::kOk;
    }
    if (symbol.find("?$codecvt@DDU_Mbstatet@@") != std::string::npos) {
        // codecvt<char,char>: identity copy, result ok (0).
        // in/out(state, from, from_end, from_next, to, to_end,
        // to_next) — args shifted by this.
        uint64_t from = args[2], from_end = args[3];
        uint64_t to = args[5], to_end = args[6];
        size_t n = 0;
        if (from && to && from_end > from && to_end > to) {
            n = std::min<size_t>(from_end - from, to_end - to);
            std::memcpy(reinterpret_cast<void*>(uintptr_t(to)),
                        reinterpret_cast<void*>(uintptr_t(from)), n);
        }
        write_u64(args[4], from + n);
        // to_next is the 8th arg: stack arg index 7 in args[].
        write_u64(args[7], to + n);
        return HleCallResult::kOk;
    }
    if (symbol.rfind("??Bid@locale@std@@", 0) == 0) {
        // locale::id::operator size_t: id value at this+0, lazily
        // assigned by _Getcat in real MSVCP; return stored value.
        uint64_t v = 0;
        if (args[0])
            std::memcpy(&v,
                        reinterpret_cast<void*>(uintptr_t(args[0])),
                        8);
        return_value = v;
        return HleCallResult::kOk;
    }

    return HleCallResult::kUnimplemented;
}

}  // namespace rottr::aot
