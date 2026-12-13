/*
 * modules_lazy.c - Clean-room module layout table for Rise of the Tomb Raider Lazy JIT builds.
 * Loads ROTTR.exe from the user's PC copy at runtime.
 */
#ifdef W64_LAZY_JIT
#include "w64_gen.h"

static const uint32_t k_zero_disp = 0;

const w64_modspec_t w64_modspecs[] = {
    { "rottr", "ROTTR.exe", 0x140000000ull, NULL, &k_zero_disp, NULL, 0 },
};

const int w64_nmodspecs = (int)(sizeof(w64_modspecs) / sizeof(w64_modspecs[0]));
#endif /* W64_LAZY_JIT */
