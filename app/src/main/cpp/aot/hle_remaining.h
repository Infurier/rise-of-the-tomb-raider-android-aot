// Remaining-import HLE batch: kernel32 time/locale/console/SRW,
// user32 display/clipboard/menu/dialog-state, GDI32 software-DC
// model, ADVAPI32 crypto-random, ole32, dbghelp, Bink (honest
// no-decoder), SetupAPI/HID (honest empty device set), shell32,
// wininet/crypt32 (honest offline failure), UxTheme, COMDLG32,
// IPHLPAPI, faultrep.
//
// Honesty rules unchanged: APIs whose real work cannot be done
// here return that API's own documented failure value (BinkOpen
// NULL, CoCreateInstance CLASS_E_CLASSNOTAVAILABLE, InternetOpen
// NULL, CertOpenStore NULL, SetupDi enumeration over an empty
// device set, HidD_* FALSE with no device). Guest exception
// unwinding (RaiseException, __CxxFrameHandler3,
// __C_specific_handler, _CxxThrowException, setjmp/longjmp) and
// DialogBoxParamW stay counted unimplemented misses: a fake
// return there corrupts guest state silently.
#pragma once
#include <cstdint>
#include <string>

#include "hle_runtime.h"

namespace rottr::aot {

bool hle_remaining_implemented(const std::string& dll_name,
                               const std::string& symbol);
HleCallResult hle_remaining_call(const std::string& dll_name,
                                 const std::string& symbol,
                                 const uint64_t args[12],
                                 uint64_t& return_value);

}  // namespace rottr::aot
