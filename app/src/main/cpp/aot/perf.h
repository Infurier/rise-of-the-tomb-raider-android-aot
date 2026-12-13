// Performance model: frame pacing, graphics switches, optional
// ZeroFG. Benchmark target (owner-reported, GameHub on the same
// device): ROTTR 80-100 FPS stable, 120 peak. That is the bar this
// AOT port aims to beat — native ARM64 with no JIT compile bursts,
// no interpreter dispatch, direct patched branches, guest registers
// pinned — but it is a target, not a claim, until a device log and
// HUD screenshot prove it on this build.
//
// Pacing design for a 120 Hz panel: present on the vsync grid, cap
// selectable (30/60/90/120/uncapped), never sleep past the next grid
// point. At 80-100 FPS base the right choice is a 90 or 120 cap with
// ZeroFG OFF (frame generation adds a frame of latency and GPU work
// the base rate does not need); ZeroFG x2 is for when a heavy area
// drops toward 30-45, and it is optional and off by default.
#pragma once
#include <cstdint>
#include <string>

namespace rottr::aot {

enum class ZeroFg { kOff, kX2, kX3, kX4 };

struct PerfConfig {
    int display_hz = 120;
    int fps_cap = 120;              // 0 = uncapped (grid still applies)
    ZeroFg zerofg = ZeroFg::kOff;   // optional, off by default
    // Graphics switches (each individually on/off in the launcher).
    // Values are the launcher-side model; binding them to the game's
    // own DX11 config keys is verified against the game files before
    // any switch is claimed to take effect in game.
    int resolution_scale_pct = 100; // 50 / 75 / 100
    bool texture_low = false;
    bool shadow_low = false;
    bool contact_shadows_off = true;
    bool ambient_occlusion_off = false;
    bool smaa_no_msaa = true;       // MSAA is the expensive path
    bool anisotropic_trilinear = false;
    bool cas_sharpening = false;    // pair with resolution scale <100
    bool volumetric_off = false;
    bool tessellation_off = false;
    bool screen_reflections_off = false;
    bool lod_low = false;
};

// Presets: fastest = GameHub-beating attempt (scale 75 + CAS, cheap
// passes off, 120 cap, ZeroFG off); balanced; quality.
PerfConfig preset_fastest();
PerfConfig preset_balanced();
PerfConfig preset_quality();

// Serialize switches as key=value lines (launcher config file).
std::string perf_config_text(const PerfConfig& cfg);

// ZeroFG advice: recommend a multiplier only when the measured base
// rate leaves grid headroom; at >=60 base on 120 Hz, off wins on
// latency and heat.
ZeroFg zerofg_recommended(int base_fps, int display_hz);

struct FramePacer {
    PerfConfig cfg;
    // Present interval in ns after cap + ZeroFG multiplier.
    int64_t interval_ns() const;
    // Next present deadline on the vsync grid at/after `now_ns`,
    // at least one interval after `last_present_ns`. Sleep is
    // deadline-now (never negative, never past the grid point).
    int64_t next_deadline_ns(int64_t last_present_ns,
                             int64_t now_ns) const;
};

}  // namespace rottr::aot
