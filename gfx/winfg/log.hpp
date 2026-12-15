// win-fg — logging. loggers-off-v2 (ROTTR): every engine diagnostic
// (init/resize/C1/C2 periodic lines and fail-open errors) is off by
// default, dropped before arguments are evaluated or formatted.
// W64_LOG=1 opts back in (logcat + stderr on Android).
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
inline bool wfg_log_enabled() {
  static int on = -1;
  if (on < 0) { const char* e = std::getenv("W64_LOG"); on = e && *e && std::strcmp(e, "0") ? 1 : 0; }
  return on != 0;
}
#if defined(__ANDROID__)
  #include <android/log.h>
  #define WFG_LOGI(...) do { if (wfg_log_enabled()) { __android_log_print(ANDROID_LOG_INFO, "win-fg", __VA_ARGS__); \
      std::fprintf(stderr, "[WinFG] " __VA_ARGS__); std::fprintf(stderr, "\n"); std::fflush(stderr); } } while(0)
  #define WFG_LOGE(...) do { if (wfg_log_enabled()) { __android_log_print(ANDROID_LOG_ERROR, "win-fg", __VA_ARGS__); \
      std::fprintf(stderr, "[WinFG][E] " __VA_ARGS__); std::fprintf(stderr, "\n"); std::fflush(stderr); } } while(0)
#else
  #define WFG_LOGI(...) do { if (wfg_log_enabled()) { std::fprintf(stderr, "[win-fg] " __VA_ARGS__); std::fprintf(stderr, "\n"); } } while(0)
  #define WFG_LOGE(...) do { if (wfg_log_enabled()) { std::fprintf(stderr, "[win-fg][E] " __VA_ARGS__); std::fprintf(stderr, "\n"); } } while(0)
#endif
#define WFG_LOGD(cond, ...) do { if (cond) WFG_LOGI(__VA_ARGS__); } while(0)
