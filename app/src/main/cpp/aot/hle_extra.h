// HLE batch: audio (WINMM/MSACM), sockets (WS2_32 by ordinal),
// MSVCP140 subset, and data-import objects.
//
// Audio is a silent sink with a real position clock: waveOut
// buffers are accepted and completed on schedule (WHDR_DONE +
// callback-free polling semantics) so the game's audio thread
// paces correctly, but no samples reach a speaker yet — AAudio
// output is the next step and docs say so. Faking instant
// completion would spin the mixer thread and burn the thermal
// budget the AOT design exists to save.
//
// Sockets map to POSIX sockets directly (Android/Linux host):
// guest sockaddr_in is layout-identical, fd numbers are the
// SOCKET handles, WSA errors translate from errno. This is real
// networking, not a stub — EOS/Steam stay honest offline failure
// in the stub registry regardless.
//
// MSVCP140: threading primitives (_Mtx/_Cnd/_Thrd/_Lockit),
// facet refcounts, ctype/codecvt identity conversions, locale
// plumbing that returns real objects, and the _X* throw helpers
// (logged; guest exception unwinding through translated frames is
// not implemented, so they return instead of throwing — a known
// divergence, never silent success for the operation itself).
// iostream object-layout-dependent methods (streambuf/iostream
// vtables and field offsets) are deliberately NOT guessed here:
// wrong offsets corrupt guest state silently, which is worse
// than a counted unimplemented miss. They land with a layout
// verified against the MSVC ABI headers.
#pragma once
#include <cstdint>
#include <string>

#include "hle_runtime.h"

namespace rottr::aot {

bool hle_extra_implemented(const std::string& dll_name,
                           const std::string& symbol);
HleCallResult hle_extra_call(const std::string& dll_name,
                             const std::string& symbol,
                             const uint64_t args[12],
                             uint64_t& return_value);

// WS2_32 imports are by ordinal in ROTTR.exe (29 of them). Map to
// the export name so binding/coverage/HLE see real symbols.
const char* ws2_ordinal_name(uint16_t ordinal);

// Data imports (locale::id objects, _BADOFF, imported vftables)
// must bind to real storage, not a call thunk token. Returns the
// host address of the backing object, or 0 for function imports.
uint64_t hle_data_object_address(const std::string& dll_name,
                                 const std::string& symbol);
bool hle_is_data_import(const std::string& symbol);

// Diagnostics for tests.
size_t hle_audio_frames_written();
int hle_wsa_last_error();

}  // namespace rottr::aot
