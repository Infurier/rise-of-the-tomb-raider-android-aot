// CRT (api-ms-win-crt-* / ucrtbase) + VCRUNTIME140 + MSVCP140
// iostream/locale HLE.
//
// Float ABI: Win64 passes FP args in xmm0..xmm3 at the argument
// position and returns float/double in xmm0. The import stub
// marshals xmm0..xmm3 into xmm_args[0..3] (low 64 bits each) and
// takes xmm_return back into guest xmm0, so math/convert functions
// are dispatched through hle_crt_call_fp, never the integer-only
// path. Integer/pointer results still return in rax.
//
// MSVCP streambuf: guest inline code (setg/setp/sbumpc/sputc in
// MSVC headers) writes the protected fields directly, so the
// object layout must be the real MSVC x64 layout:
//   +0 vtable, +8 _Gfirst, +16 _Gnext, +24 _Gcount (int),
//   +32 _Pfirst, +40 _Pnext, +48 _Pcount (int), +56 _Plocale
// (locale is one _Locimp*). ios_base state that guest code only
// reaches through imported methods (good/bad/setstate/getloc) is
// kept in a side table keyed by the object address; the streambuf
// pointer for basic_ios/basic_ostream/basic_istream is likewise
// recorded at construction. xsgetn/xsputn follow the SOTTR lesson:
// an empty get area must pull through uflow, never report EOF
// while the underlying file still has bytes.
#pragma once
#include <cstdint>
#include <string>

#include "hle_runtime.h"

namespace rottr::aot {

bool hle_crt_implemented(const std::string& dll_name,
                         const std::string& symbol);
// xmm_args[0..3]: low 64 bits of guest xmm0..xmm3. xmm_return:
// low 64 bits written back to guest xmm0 (float in low 32).
HleCallResult hle_crt_call_fp(const std::string& dll_name,
                              const std::string& symbol,
                              const uint64_t args[12],
                              const uint64_t xmm_args[4],
                              uint64_t& return_value,
                              uint64_t& xmm_return);

// Thrown by exit/abort/terminate HLE; the execution gate catches
// it at the guest-entry boundary (guest-requested quit).
struct HleGuestExit { int code; };

// Guest-call runner for CRT callbacks into translated code
// (qsort comparator). Without it qsort is an honest miss.
using HleGuestCallRunner = uint64_t (*)(uint64_t guest_va,
                                        uint64_t a, uint64_t b,
                                        uint64_t c, uint64_t d);
void hle_crt_set_guest_call_runner(HleGuestCallRunner runner);
HleGuestCallRunner hle_crt_guest_call_runner();
void hle_crt_set_game_root(const std::string& host_dir);

// Diagnostics for tests.
int hle_crt_errno();
size_t hle_crt_open_streams();

}  // namespace rottr::aot
