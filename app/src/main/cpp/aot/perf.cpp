#include "perf.h"

#include <algorithm>
#include <cstdio>

namespace rottr::aot {

PerfConfig preset_fastest() {
    PerfConfig c;
    c.display_hz = 120;
    c.fps_cap = 120;
    c.zerofg = ZeroFg::kOff;
    c.resolution_scale_pct = 75;
    c.texture_low = true;
    c.shadow_low = true;
    c.contact_shadows_off = true;
    c.ambient_occlusion_off = true;
    c.smaa_no_msaa = true;
    c.anisotropic_trilinear = true;
    c.cas_sharpening = true;
    c.volumetric_off = true;
    c.tessellation_off = true;
    c.screen_reflections_off = true;
    c.lod_low = true;
    return c;
}

PerfConfig preset_balanced() {
    PerfConfig c;
    c.display_hz = 120;
    c.fps_cap = 90;
    c.zerofg = ZeroFg::kOff;
    c.resolution_scale_pct = 100;
    c.contact_shadows_off = true;
    c.smaa_no_msaa = true;
    return c;
}

PerfConfig preset_quality() {
    PerfConfig c;
    c.display_hz = 120;
    c.fps_cap = 60;
    c.zerofg = ZeroFg::kOff;
    c.resolution_scale_pct = 100;
    c.contact_shadows_off = false;
    c.smaa_no_msaa = false;
    return c;
}

std::string perf_config_text(const PerfConfig& c) {
    char buf[1024];
    std::snprintf(
        buf, sizeof buf,
        "# ROTTR AOT perf config (com.rottr.android) - DX11 forced, no JIT\n"
        "display_hz=%d\nfps_cap=%d\nzerofg=%d\n"
        "resolution_scale_pct=%d\ntexture_low=%d\nshadow_low=%d\n"
        "contact_shadows_off=%d\nambient_occlusion_off=%d\n"
        "smaa_no_msaa=%d\nanisotropic_trilinear=%d\ncas_sharpening=%d\n"
        "volumetric_off=%d\ntessellation_off=%d\n"
        "screen_reflections_off=%d\nlod_low=%d\n",
        c.display_hz, c.fps_cap, int(c.zerofg), c.resolution_scale_pct,
        c.texture_low, c.shadow_low, c.contact_shadows_off,
        c.ambient_occlusion_off, c.smaa_no_msaa, c.anisotropic_trilinear,
        c.cas_sharpening, c.volumetric_off, c.tessellation_off,
        c.screen_reflections_off, c.lod_low);
    return buf;
}

ZeroFg zerofg_recommended(int base_fps, int display_hz) {
    if (base_fps <= 0 || display_hz <= 0) return ZeroFg::kOff;
    if (base_fps * 2 >= display_hz) return ZeroFg::kOff;  // 60+ on 120 Hz
    if (base_fps * 3 >= display_hz) return ZeroFg::kX2;
    if (base_fps * 4 >= display_hz) return ZeroFg::kX3;
    return ZeroFg::kX4;
}

int64_t FramePacer::interval_ns() const {
    int hz = cfg.display_hz > 0 ? cfg.display_hz : 60;
    int cap = cfg.fps_cap > 0 ? std::min(cfg.fps_cap, hz) : hz;
    int mult = cfg.zerofg == ZeroFg::kX2 ? 2
               : cfg.zerofg == ZeroFg::kX3 ? 3
               : cfg.zerofg == ZeroFg::kX4 ? 4 : 1;
    // Generated frames subdivide the base interval, but presenting
    // faster than the panel grid only drops frames.
    int64_t base = int64_t(1000000000) / cap;
    int64_t grid = int64_t(1000000000) / hz;
    return std::max(base / mult, grid);
}

int64_t FramePacer::next_deadline_ns(int64_t last_present_ns,
                                     int64_t now_ns) const {
    int64_t interval = interval_ns();
    int64_t earliest = last_present_ns + interval;
    int64_t target = std::max(earliest, now_ns);
    // Align up to the vsync grid (multiples of the grid interval).
    int hz = cfg.display_hz > 0 ? cfg.display_hz : 60;
    int64_t grid = int64_t(1000000000) / hz;
    if (grid > 0 && target % grid != 0)
        target += grid - (target % grid);
    return target;
}

}  // namespace rottr::aot
