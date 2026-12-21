/*
 * rottr_compat.c - Rise of the Tomb Raider (Win64, DX11) compatibility exports.
 *
 * Compatibility stubs from the ROTTR.exe import census
 * (27.6 MB, 72,050 .pdata functions, 912 imports; docs/CENSUS.md).
 * Offline/failure semantics only: EOS, NVIDIA Highlights/Ansel, XeSS,
 * Tobii and Bink report unavailable so the game takes its offline /
 * no-movie paths. These are NOT implementations; Bink video decode
 * remains open work (see ROTTR-ADAPTATION.md). EOS async calls queue a
 * failure completion delivered from EOS_Platform_Tick, like the real SDK.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>

extern void w64_reg_default(const char *key, const char *name, uint32_t type,
                            const void *data, uint32_t size);
extern void w64_reg_force(const char *key, const char *name, uint32_t type,
                          const void *data, uint32_t size);

/* core-only-v1 (2026-12-14, user: remove extra features): the graphics
 * compression switches forced 12 game registry DWORDs every launch --
 * even with every switch off they wrote the "off" values, and w64_reg_force
 * persists them, so simply not forcing would leave stale forced settings
 * in the registry file. One-time purge of exactly those 12 values (marker
 * in userdir); the game then writes/uses its own defaults and in-game
 * changes persist normally. Resolution/preset/FPS cap stay core. */
extern int w64_reg_delete(const char *key, const char *name);
void rottr_purge_forced_gfx(void)
{
    char marker[1400];
    snprintf(marker, sizeof marker, "%s/.core_gfx_purge_v1", w64_userdir);
    if (access(marker, F_OK) == 0) {
        w64_log_error("[core] core-only-v1: no forced graphics registry values");
        return;
    }
    const char *k = "hkcu\\software\\crystal dynamics\\rise of the tomb raider\\graphics";
    static const char *const names[] = {
        "ResolutionModifier", "TextureQuality", "TextureFiltering",
        "ShadowQuality", "ScreenSpaceContactShadows", "AmbientOcclusionQuality",
        "AA", "CAS", "VolumetricLighting", "Tessellation",
        "ScreenSpaceReflections", "LevelOfDetail",
    };
    int n = 0;
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) n += w64_reg_delete(k, names[i]);
    FILE *m = fopen(marker, "wb"); if (m) fclose(m);
    w64_log_error("[core] core-only-v1: purged %d previously forced graphics registry values", n);
}

/* gfx-real-v3: launcher preset -> the game's REAL registry.
 *
 * Evidence, no exe analysis: the launcher used to seed an RE Engine INI
 * with no proven ROTTR consumer, while device logs show the game reading
 * these exact DWORDs. The game's own in-game preset writes in the
 * 2026-12-15 device log prove the direction and 0-based low end
 * (Low writes Texture/Filtering/DOF/Motion/Vignette/Foliage/SSR/TressFX
 * 0, LOD 1; the next step writes 1s and LOD 2; the game default was
 * Texture 2, Filtering 2, Shadow 2, SoftShadow 1, Tessellation 1).
 * The 2026-12-20 [gfxreg] live snapshot on Adreno 740 additionally
 * verified AmbientOcclusionQuality (1/2), SpecularReflectionQuality (0),
 * ScreenEffects (1), Bloom (0/1), LensFlares (1) and HighPrecisionRT (1).
 * ScreenSpaceContactShadows was NOT queried by ROTTR.exe and is omitted.
 *
 * Menu lists (PC Gamer / Custom PC Review / NVIDIA guide): Texture
 * Low/Medium/High/Very High, Filtering Trilinear/2x/4x/8x/16x, LOD
 * Low/Medium/High/Very High, Foliage Low/Medium/High, AA one selector
 * Off/FXAA/SMAA/SSAA. Every value below is inside those menu ranges.
 * FilmGrain/VignetteBlur are clarity-hurting post effects and are off
 * in every preset.
 *
 * perfplus (Feral-style Performance+): turns off AA, AO, SSR, specular
 * reflections, screen effects, bloom, lens flares, DOF, motion blur,
 * vignette, film grain, soft shadows, dynamic foliage, tessellation,
 * PureHair, volumetric lighting and HighPrecisionRT, with LOD=0,
 * TextureQuality=0 and ShadowQuality=1, while keeping TextureFiltering=4
 * (16x AF is cheap on Adreno 740 and keeps ground/rock detail sharp).
 *
 * gfx-clarity-v1 (2026-12-15, shimmering+blurry is the blocker): AA,
 * MotionBlur and DOFQuality moved to their own authoritative launcher
 * rows, applied after the preset table below (whose FXAA/SMAA rows it
 * overwrites) whenever the clarity settings or the preset changed;
 * absent marker = defaults once. On perfplus they are forced off.
 * In-game changes persist between launcher changes.
 *
 * Applied only when the launcher preset (or this table version)
 * changes, so in-game changes persist until the preset is switched.
 * Fullscreen size + ResolutionModifier=1000 sync every launch so the
 * launcher resolution is unambiguous (registry had stale 800x600). */
void rottr_apply_gfx_preset(const char *preset, int sw, int sh)
{
    const char *k = "hkcu\\software\\crystal dynamics\\rise of the tomb raider\\graphics";
    if (!preset || (strcmp(preset, "perfplus") && strcmp(preset, "low") && strcmp(preset, "high")))
        preset = "balanced";
    int perfplus = !strcmp(preset, "perfplus");
    int low = !strcmp(preset, "low"), high = !strcmp(preset, "high");
    /* GMEM-safe defaults locked across ALL presets (perfplus / low / balanced / high):
     * Tessellation=0, TressFX=0, VolumetricLighting=0 so Adreno 740 stays in
     * fast GMEM binning mode instead of falling back to slow direct mode. */
    /*                                  perfplus low balanced high */
    struct { const char *n; uint32_t v[4]; } t[] = {
        { "TextureQuality",            { 0, 1, 2, 3 } }, /* Low / Medium / High / Very High */
        { "TextureFiltering",          { 4, 2, 4, 4 } }, /* 16x / 4x / 16x / 16x (never clamped in perfplus) */
        { "LevelOfDetail",             { 0, 1, 2, 3 } },
        { "ShadowQuality",             { 1, 1, 2, 2 } }, /* safe low 1 in perfplus & low; 3 unproven cost */
        { "SoftShadowQuality",         { 0, 0, 1, 1 } },
        { "DynamicFoliage",            { 0, 0, 1, 2 } },
        { "Tessellation",              { 0, 0, 0, 0 } },
        { "ScreenSpaceReflections",    { 0, 0, 1, 1 } },
        { "TressFX",                   { 0, 0, 0, 0 } },
        { "VolumetricLighting",        { 0, 0, 0, 0 } },
        { "AmbientOcclusionQuality",   { 0, 0, 1, 1 } }, /* verified [gfxreg]: 0=Off, 1=On (2=HBAO+ left manual) */
        { "SpecularReflectionQuality", { 0, 0, 0, 0 } }, /* verified [gfxreg]: 0 observed on device */
        { "ScreenEffects",             { 0, 1, 1, 1 } }, /* verified [gfxreg]: 1 observed on device */
        { "Bloom",                     { 0, 1, 1, 1 } }, /* verified [gfxreg]: 0/1 observed on device */
        { "LensFlares",                { 0, 1, 1, 1 } }, /* verified [gfxreg]: 1 observed on device */
        { "HighPrecisionRT",           { 0, 1, 1, 1 } }, /* verified [gfxreg]: 1; Feral keeps 1 except perfplus */
        { "FXAA",                      { 0, 1, 0, 0 } },
        { "SMAA",                      { 0, 0, 1, 1 } },
        { "SSAAQuality",               { 0, 0, 0, 0 } },
        { "FilmGrain",                 { 0, 0, 0, 0 } },
        { "VignetteBlur",              { 0, 0, 0, 0 } },
    };
    int col = perfplus ? 0 : low ? 1 : high ? 3 : 2;
    char marker[1400], want[96], have[96] = "";
    snprintf(marker, sizeof marker, "%s/.gfx_real_v3", w64_userdir);
    snprintf(want, sizeof want, "gfx-real-v3:%s:t=0:h=0:v=0\n", preset);
    FILE *mf = fopen(marker, "rb");
    if (mf) { size_t n = fread(have, 1, sizeof have - 1, mf); have[n] = 0; fclose(mf); }
    int applied = strcmp(have, want) != 0;
    if (applied) {
        for (size_t i = 0; i < sizeof t / sizeof *t; i++)
            w64_reg_force(k, t[i].n, 4, &t[i].v[col], 4);
        mf = fopen(marker, "wb");
        if (mf) { fputs(want, mf); fclose(mf); }
    }
    /* gfx-clarity-v1: second marker, applied after the preset.
     * perfplus forces AA, MotionBlur and DOF off regardless of launcher row. */
    const char *aa = getenv("W64_AA_MODE");
    if (!aa || (strcmp(aa, "off") && strcmp(aa, "fxaa"))) aa = "smaa";
    const char *mbe = getenv("W64_MOTION_BLUR"), *dofe = getenv("W64_DOF");
    if (perfplus) aa = "off";
    uint32_t mb = perfplus ? 0 : (mbe && !strcmp(mbe, "1") ? 1 : 0);
    uint32_t dof = perfplus ? 0 : (dofe && !strcmp(dofe, "1") ? 1 : 0);
    char cmarker[1400], cwant[96], chave[96] = "";
    snprintf(cmarker, sizeof cmarker, "%s/.gfx_clarity_v1", w64_userdir);
    snprintf(cwant, sizeof cwant, "gfx-clarity-v1:aa=%s,mb=%u,dof=%u\n", aa, mb, dof);
    mf = fopen(cmarker, "rb");
    if (mf) { size_t n = fread(chave, 1, sizeof chave - 1, mf); chave[n] = 0; fclose(mf); }
    int clarity_applied = applied || strcmp(chave, cwant) != 0;
    if (clarity_applied) {
        uint32_t fxaa = !strcmp(aa, "fxaa") ? 1 : 0;
        uint32_t smaa = !strcmp(aa, "smaa") ? 1 : 0;
        uint32_t ssaa = 0;
        w64_reg_force(k, "FXAA", 4, &fxaa, 4);
        w64_reg_force(k, "SMAA", 4, &smaa, 4);
        w64_reg_force(k, "SSAAQuality", 4, &ssaa, 4);
        w64_reg_force(k, "MotionBlur", 4, &mb, 4);
        w64_reg_force(k, "DOFQuality", 4, &dof, 4);
        mf = fopen(cmarker, "wb");
        if (mf) { fputs(cwant, mf); fclose(mf); }
    }
    /* cull-tab-v1: engine-safe shadow-atlas and distant-geometry/foliage caps.
     * Writes through ROTTR's real registry keys so UVs/cascades stay valid,
     * and restores the active preset values cleanly when reset to "off". */
    const char *cs = getenv("ROTTR_CULL_SHADOW_CAP");
    const char *cg = getenv("ROTTR_CULL_DISTANT_GEO");
    if (!cs || (strcmp(cs, "medium") && strcmp(cs, "low"))) cs = "off";
    if (!cg || (strcmp(cg, "foliage") && strcmp(cg, "lod") && strcmp(cg, "both"))) cg = "off";
    char umarker[1400], uwant[96], uhave[96] = "";
    snprintf(umarker, sizeof umarker, "%s/.gfx_cull_v1", w64_userdir);
    snprintf(uwant, sizeof uwant, "gfx-cull-v1:sh=%s,geo=%s\n", cs, cg);
    mf = fopen(umarker, "rb");
    if (mf) { size_t n = fread(uhave, 1, sizeof uhave - 1, mf); uhave[n] = 0; fclose(mf); }
    if (applied || strcmp(uhave, uwant) != 0) {
        uint32_t sh_q = t[3].v[col], sh_s = t[4].v[col], fol = t[5].v[col], lod = t[2].v[col];
        if (!strcmp(cs, "medium")) { if (sh_q > 1) sh_q = 1; sh_s = 0; }
        else if (!strcmp(cs, "low")) { sh_q = 0; sh_s = 0; }
        if (!strcmp(cg, "foliage") || !strcmp(cg, "both")) fol = 0;
        if (!strcmp(cg, "lod") || !strcmp(cg, "both")) lod = 0;
        w64_reg_force(k, "ShadowQuality", 4, &sh_q, 4);
        w64_reg_force(k, "SoftShadowQuality", 4, &sh_s, 4);
        w64_reg_force(k, "DynamicFoliage", 4, &fol, 4);
        w64_reg_force(k, "LevelOfDetail", 4, &lod, 4);
        mf = fopen(umarker, "wb");
        if (mf) { fputs(uwant, mf); fclose(mf); }
    }
    uint32_t w = (uint32_t)sw, h = (uint32_t)sh, mod = 1000;
    w64_reg_force(k, "FullscreenWidth", 4, &w, 4);
    w64_reg_force(k, "FullscreenHeight", 4, &h, 4);
    w64_reg_force(k, "ResolutionModifier", 4, &mod, 4);
    /* stale fake RE Engine INI from older builds: remove once, keep the
     * generic overlay mechanism itself */
    char stale[1500];
    snprintf(stale, sizeof stale, "%s/game_overlay/rottr_config.ini", w64_userdir); unlink(stale);
    snprintf(stale, sizeof stale, "%s/.cfg_rottr_v9", w64_userdir); unlink(stale);
    w64_log_error("[gfx] gfx-real-v3 preset=%s applied=%d gfx-clarity-v1 clarity_applied=%d aa=%s motionblur=%u dof=%u ssaa=0 render=%dx%d tex=%u filt=%u lod=%u shadow=%u soft=%u foliage=%u ao=%u ssr=%u spec=%u sfx=%u bloom=%u flare=%u hprt=%u tess=%u hair=%u vol=0 grain=0 vignette=0 resmod=1000",
                   preset, applied, clarity_applied, aa, mb, dof, sw, sh,
                   t[0].v[col], t[1].v[col], t[2].v[col], t[3].v[col],
                   t[4].v[col], t[5].v[col], t[10].v[col], t[7].v[col],
                   t[11].v[col], t[12].v[col], t[13].v[col], t[14].v[col],
                   t[15].v[col], t[6].v[col], t[8].v[col]);
}

static void ret_zero_(CPU *c) { RET(0); }
static void ret_null_(CPU *c) { RET(0); }
static void ret_void_(CPU *c) { RETV(); }
static void ret_one_(CPU *c) { RET(1); }

/* ---- EOSSDK-Win64-Shipping.dll: offline stub ----
 * EOS_EResult: 0 = EOS_Success, 1 = EOS_NoConnection, 10 =
 * EOS_InvalidParameters (generic "not configured" failure; exact codes
 * unverified against the game), 16 = EOS_NoChange. */
static void eos_ok_(CPU *c) { RET(0); }
static void eos_init_(CPU *c) { w64_log("[rottr] EOS_Initialize -> failure (offline, no platform)"); RET(10); }
static void eos_create_(CPU *c) { w64_log("[rottr] EOS_Platform_Create -> NULL"); RET(0); }
static void eos_fail_(CPU *c) { RET(10); }
static void eos_tostring_(CPU *c) { static const char *s = "EOS_NotConfigured"; RET((uintptr_t)s); }
/* EOS_Success here means "restart via the Epic launcher, exit now";
 * EOS_NoChange means "already launched correctly, keep running". */
static void eos_no_restart_(CPU *c) { RET(16); }

/* Async completions: every EOS async entry registered below has the shape
 * (handle, options, clientData, completionDelegate) and its callback-info
 * struct starts { EOS_EResult ResultCode; void *ClientData; ... }. Queue a
 * failure completion and deliver it from EOS_Platform_Tick (the real SDK
 * never calls back synchronously), so a game waiting on the callback with
 * EOS enabled cannot hang forever. The rest of the info struct is zeroed,
 * which is the correct empty value for the id/count fields that follow. */
#define EOS_MAX_PENDING 64
static struct { uint64_t cb, client; } g_eos_pending[EOS_MAX_PENDING];
static int g_eos_npending;
static pthread_mutex_t g_eos_mu = PTHREAD_MUTEX_INITIALIZER;

static void eos_fire(CPU *c, uint64_t cb, uint64_t client)
{
    uint8_t info[128];
    memset(info, 0, sizeof info);
    uint32_t result = 1; /* EOS_NoConnection */
    memcpy(info, &result, 4);
    memcpy(info + 8, &client, 8);
    w64_call(c, cb, 1, (uint64_t)(uintptr_t)info);
}
static void eos_async_void_(CPU *c)
{
    uint64_t client = A(2), cb = A(3);
    if (cb < 0x10000) RETV(); /* no delegate: nothing to complete */
    pthread_mutex_lock(&g_eos_mu);
    if (g_eos_npending < EOS_MAX_PENDING) {
        g_eos_pending[g_eos_npending].cb = cb;
        g_eos_pending[g_eos_npending].client = client;
        g_eos_npending++;
        pthread_mutex_unlock(&g_eos_mu);
        RETV();
    }
    pthread_mutex_unlock(&g_eos_mu);
    w64_log("[rottr] EOS async queue full, completing inline");
    eos_fire(c, cb, client);
    RETV();
}
static void eos_tick_(CPU *c)
{
    for (int guard = 0; guard < EOS_MAX_PENDING * 4; guard++) { /* retry-queuing callbacks wait for the next Tick */
        pthread_mutex_lock(&g_eos_mu);
        if (!g_eos_npending) { pthread_mutex_unlock(&g_eos_mu); break; }
        uint64_t cb = g_eos_pending[0].cb, client = g_eos_pending[0].client;
        memmove(&g_eos_pending[0], &g_eos_pending[1],
                sizeof g_eos_pending[0] * (size_t)(--g_eos_npending));
        pthread_mutex_unlock(&g_eos_mu);
        eos_fire(c, cb, client); /* may queue more; loop drains those too */
    }
    RETV();
}
/* EOS_Lobby_CreateLobbySearch(handle, options, outHandle*) is synchronous,
 * not async: fail it and clear the out handle instead of queueing a
 * "callback" at whatever pointer happens to be in the 4th slot. */
static void eos_create_lobby_search_(CPU *c) { if (A(2)) wr64(A(2), 0); RET(10); }

/* ---- bink2w64.dll: no decoder yet; BinkOpen fails, movies are skipped ---- */
static void bink_open_(CPU *c)
{
    /* Loud: movies happen after first Present, when verbose logging is off,
     * so the old w64_log line never appeared in a device export. A freeze
     * on a movie gate must name the movie. Arg may be a filename or a
     * memory pointer (BINKFROMMEMORY flag), so only print printable text. */
    const char *a = AS(0); char name[160] = "?";
    if (a) { size_t i = 0; for (; i < sizeof name - 1 && a[i] >= 32 && a[i] < 127; i++) name[i] = a[i];
             name[i] = 0; if (i < 3) snprintf(name, sizeof name, "ptr=%#llx", (unsigned long long)A(0)); }
    w64_log_error("[bink] BinkOpen(%s, flags=%#x) -> NULL (no decoder, movie skipped)", name, AU(1));
    RET(0);
}
static void bink_should_skip_(CPU *c) { RET(1); }

/* ---- AnselSDK64.dll (delay): report unavailable ---- */
static void ansel_available_(CPU *c) { RET(0); }

/* ---- D3DCOMPILER_43/47.dll ----
 * The game statically imports D3DGetInputSignatureBlob and dereferences
 * the returned ID3DBlob without checking the HRESULT (0x140337776:
 * GetBufferSize on a NULL blob after our old E_FAIL stub). Implement the
 * real thing: parse the DXBC container, extract the signature chunk(s)
 * and hand back a valid ID3DBlob. The blob holds a minimal DXBC
 * container wrapping just the signature chunk(s), because the consumer
 * is ID3D11Device::CreateInputLayout, which (in DXVK) parses a DXBC
 * container and looks up ISGN; a raw signature chunk is rejected there.
 * Related entry points the game may resolve dynamically from
 * d3dcompiler_47.dll are batched here: blob creation, blob parts,
 * strip, reflection over RDEF/ISGN/OSGN, and honest compile/disassemble
 * failure with a valid error blob (no HLSL compiler in the runtime). */
#define D3DC_S_OK        0u
#define D3DC_E_FAIL      0x80004005u
#define D3DC_E_NOINTERFACE 0x80004002u
#define D3DC_E_INVALIDARG  0x80070057u
#define D3DC_E_OUTOFMEMORY 0x8007000eu

typedef struct d3d_blob {
    uint64_t vtbl;
    int32_t refs;
    uint32_t size;
    uint8_t data[];
} d3d_blob_t;

static uint32_t d3dc_rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void d3dc_wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static int d3dc_guid_eq(uint64_t p, const uint8_t g[16])
{ return p && !memcmp((const void *)(uintptr_t)p, g, 16); }
static const uint8_t d3dc_iid_unknown[16] =
    { 0,0,0,0, 0,0, 0,0, 0xC0,0,0,0,0,0,0,0x46 };
static const uint8_t d3dc_iid_blob[16] = /* ID3DBlob {8BA5FB08-5195-40E2-AC58-0D989C3A0102} */
    { 0x08,0xFB,0xA5,0x8B, 0x95,0x51, 0xE2,0x40, 0xAC,0x58,0x0D,0x98,0x9C,0x3A,0x01,0x02 };
static const uint8_t d3dc_iid_refl[16] = /* ID3D11ShaderReflection {0A233719-3960-4578-9D7C-203B8B1D9CC1} */
    { 0x19,0x37,0x23,0x0A, 0x60,0x39, 0x78,0x45, 0x9D,0x7C,0x20,0x3B,0x8B,0x1D,0x9C,0xC1 };

static void blob_qi_(CPU *c)
{
    d3d_blob_t *b = AP(0);
    if (d3dc_guid_eq(A(1), d3dc_iid_unknown) || d3dc_guid_eq(A(1), d3dc_iid_blob)) {
        __atomic_add_fetch(&b->refs, 1, __ATOMIC_RELAXED);
        if (A(2)) wr64(A(2), (uint64_t)(uintptr_t)b);
        RET(D3DC_S_OK);
    }
    if (A(2)) wr64(A(2), 0);
    RET(D3DC_E_NOINTERFACE);
}
static void blob_addref_(CPU *c)
{ d3d_blob_t *b = AP(0); RET((uint32_t)__atomic_add_fetch(&b->refs, 1, __ATOMIC_RELAXED)); }
static void blob_release_(CPU *c)
{
    d3d_blob_t *b = AP(0);
    int r = __atomic_sub_fetch(&b->refs, 1, __ATOMIC_RELAXED);
    if (r <= 0) { free(b); RET(0); }
    RET((uint32_t)r);
}
static void blob_ptr_(CPU *c) { d3d_blob_t *b = AP(0); RET((uint64_t)(uintptr_t)b->data); }
static void blob_size_(CPU *c) { d3d_blob_t *b = AP(0); RET(b->size); }

static uint64_t d3dc_blob_vtbl(void)
{
    static uint64_t vtbl;
    if (!vtbl) {
        static const char *names[] = { "ID3DBlob::QueryInterface", "ID3DBlob::AddRef",
            "ID3DBlob::Release", "ID3DBlob::GetBufferPointer", "ID3DBlob::GetBufferSize" };
        w64_fn fns[] = { blob_qi_, blob_addref_, blob_release_, blob_ptr_, blob_size_ };
        uint64_t *v = calloc(5, 8);
        for (int i = 0; i < 5; i++) v[i] = w64_hostfn(names[i], fns[i]);
        vtbl = (uint64_t)(uintptr_t)v;
    }
    return vtbl;
}
static d3d_blob_t *d3dc_mkblob(const void *data, uint32_t size)
{
    d3d_blob_t *b = malloc(sizeof *b + (size ? size : 1));
    if (!b) return NULL;
    b->vtbl = d3dc_blob_vtbl(); b->refs = 1; b->size = size;
    if (data && size) memcpy(b->data, data, size);
    else if (size) memset(b->data, 0, size);
    return b;
}
/* Write blob to *out (guest ptr in arg idx); returns HRESULT. */
static uint32_t d3dc_out_blob(CPU *c, int idx, const void *data, uint32_t size)
{
    if (!A(idx)) return D3DC_E_INVALIDARG;
    d3d_blob_t *b = d3dc_mkblob(data, size);
    if (!b) { wr64(A(idx), 0); return D3DC_E_OUTOFMEMORY; }
    wr64(A(idx), (uint64_t)(uintptr_t)b);
    return D3DC_S_OK;
}

/* ---- DXBC container parsing ---- */
typedef struct { const uint8_t *data; uint32_t size; char fourcc[5]; } dxbc_chunk_t;

static int dxbc_is_container(const uint8_t *src, uint32_t size)
{ return src && size >= 32 && !memcmp(src, "DXBC", 4); }

static int dxbc_find_chunk(const uint8_t *src, uint32_t size, const char *fourcc,
                           dxbc_chunk_t *out)
{
    if (!dxbc_is_container(src, size)) return 0;
    uint32_t total = d3dc_rd32(src + 24), n = d3dc_rd32(src + 28);
    if (total > size || n > 64 || 32 + n * 4 > size) return 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t off = d3dc_rd32(src + 32 + i * 4);
        if (off + 8 > size) continue;
        uint32_t csz = d3dc_rd32(src + off + 4);
        if (off + 8 + csz > size) continue;
        if (!memcmp(src + off, fourcc, 4)) {
            out->data = src + off + 8; out->size = csz;
            memcpy(out->fourcc, fourcc, 5);
            return 1;
        }
    }
    return 0;
}
/* Signature chunk, accepting the SM5.1 variants too. */
static int dxbc_find_sig(const uint8_t *src, uint32_t size, int output, dxbc_chunk_t *out)
{
    return dxbc_find_chunk(src, size, output ? "OSGN" : "ISGN", out) ||
           dxbc_find_chunk(src, size, output ? "OSG1" : "ISG1", out);
}
/* Minimal DXBC container wrapping the given chunks (checksum zeroed;
 * DXVK's container parser does not verify it). */
static uint32_t dxbc_wrap_blob(CPU *c, int idx, const dxbc_chunk_t *chunks, int n)
{
    uint32_t total = 32 + (uint32_t)n * 4;
    for (int i = 0; i < n; i++) total += 8 + chunks[i].size;
    uint8_t *buf = calloc(1, total);
    if (!buf) return D3DC_E_OUTOFMEMORY;
    memcpy(buf, "DXBC", 4);
    d3dc_wr32(buf + 20, 1); /* container version */
    d3dc_wr32(buf + 24, total);
    d3dc_wr32(buf + 28, (uint32_t)n);
    uint32_t off = 32 + (uint32_t)n * 4;
    for (int i = 0; i < n; i++) {
        d3dc_wr32(buf + 32 + i * 4, off);
        memcpy(buf + off, chunks[i].fourcc, 4);
        d3dc_wr32(buf + off + 4, chunks[i].size);
        memcpy(buf + off + 8, chunks[i].data, chunks[i].size);
        off += 8 + chunks[i].size;
    }
    uint32_t hr = d3dc_out_blob(c, idx, buf, total);
    free(buf);
    return hr;
}
static void d3dc_sig_blob(CPU *c, int want_in, int want_out, int patch)
{
    const uint8_t *src = AP(0);
    uint32_t size = (uint32_t)A(1);
    if (!src || !A(2)) RET(D3DC_E_INVALIDARG);
    wr64(A(2), 0);
    if (!dxbc_is_container(src, size)) {
        /* Already a raw signature: hand it back unchanged. */
        if (size >= 8) RET(d3dc_out_blob(c, 2, src, size));
        RET(D3DC_E_FAIL);
    }
    dxbc_chunk_t chunks[3]; int n = 0;
    if (want_in && dxbc_find_sig(src, size, 0, &chunks[n])) n++;
    if (want_out && dxbc_find_sig(src, size, 1, &chunks[n])) n++;
    if (patch && dxbc_find_chunk(src, size, "PSG1", &chunks[n])) n++;
    if (!n) {
        w64_log("[d3dcompiler] signature blob: no %s chunk in %u-byte shader",
                want_in ? "ISGN" : "OSGN", size);
        RET(D3DC_E_FAIL);
    }
    uint32_t hr = dxbc_wrap_blob(c, 2, chunks, n);
    static unsigned nsig; if (nsig++ < 20)
    w64_log("[d3dcompiler] signature blob: %d chunk(s), first %s %u bytes -> hr 0x%x",
            n, chunks[0].fourcc, chunks[0].size, hr);
    RET(hr);
}
static void d3d_get_input_sig_(CPU *c)  { d3dc_sig_blob(c, 1, 0, 0); }
static void d3d_get_output_sig_(CPU *c) { d3dc_sig_blob(c, 0, 1, 0); }
static void d3d_get_inout_sig_(CPU *c)  { d3dc_sig_blob(c, 1, 1, 1); }

static void d3d_create_blob_(CPU *c) /* (size, ppBlob) */
{
    if (!A(1)) RET(D3DC_E_INVALIDARG);
    wr64(A(1), 0);
    RET(d3dc_out_blob(c, 1, NULL, (uint32_t)A(0)));
}

/* D3D_BLOB_PART -> chunk fourcc (NULL = signature handling above). */
static const char *d3dc_part_fourcc(uint32_t part)
{
    switch (part) {
    case 5:  return "STAT"; /* DEBUG_INFO (legacy) */
    case 6:  return "SHDR"; /* LEGACY_SHADER */
    case 9:  return "SPDB"; /* PDB */
    case 10: return "PRIV"; /* PRIVATE_DATA */
    case 11: return "RTS0"; /* ROOT_SIGNATURE */
    case 12: return "ILDN"; /* DEBUG_NAME */
    default: return NULL;
    }
}
static void d3d_get_blob_part_(CPU *c) /* (data, size, part, flags, ppBlob) */
{
    const uint8_t *src = AP(0);
    uint32_t size = (uint32_t)A(1), part = (uint32_t)A(2);
    if (!src || !A(4)) RET(D3DC_E_INVALIDARG);
    wr64(A(4), 0);
    if (part <= 4) { /* input/output/patch/all signatures */
        dxbc_chunk_t chunks[3]; int n = 0;
        if ((part == 0 || part == 2 || part == 4) && dxbc_find_sig(src, size, 0, &chunks[n])) n++;
        if ((part == 1 || part == 2 || part == 4) && dxbc_find_sig(src, size, 1, &chunks[n])) n++;
        if ((part == 3 || part == 4) && dxbc_find_chunk(src, size, "PSG1", &chunks[n])) n++;
        if (!n) RET(D3DC_E_FAIL);
        RET(dxbc_wrap_blob(c, 4, chunks, n));
    }
    const char *fcc = d3dc_part_fourcc(part);
    dxbc_chunk_t ch;
    if (!fcc || !dxbc_find_chunk(src, size, fcc, &ch)) RET(D3DC_E_FAIL);
    RET(d3dc_out_blob(c, 4, ch.data, ch.size));
}
static void d3d_set_blob_part_(CPU *c) /* (data, size, part, flags, partData, partSize, ppBlob) */
{
    const uint8_t *src = AP(0), *pdata = AP(4);
    uint32_t size = (uint32_t)A(1), part = (uint32_t)A(2), psize = (uint32_t)A(5);
    if (!src || !A(6) || !dxbc_is_container(src, size)) RET(D3DC_E_INVALIDARG);
    wr64(A(6), 0);
    const char *fcc = part == 0 ? "ISGN" : part == 1 ? "OSGN" : part == 3 ? "PSG1"
                      : d3dc_part_fourcc(part);
    if (!fcc) RET(D3DC_E_FAIL);
    /* Rebuild: keep every chunk, replacing (or appending) the part chunk.
     * pdata may be a wrapped container from GetBlobPart; unwrap it. */
    dxbc_chunk_t repl;
    if (pdata && dxbc_find_chunk(pdata, psize, fcc, &repl)) { pdata = repl.data; psize = repl.size; }
    uint32_t n = d3dc_rd32(src + 28);
    if (n > 64) RET(D3DC_E_FAIL);
    dxbc_chunk_t chunks[65]; int m = 0, replaced = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t off = d3dc_rd32(src + 32 + i * 4);
        if (off + 8 > size) continue;
        uint32_t csz = d3dc_rd32(src + off + 4);
        if (off + 8 + csz > size) continue;
        memcpy(chunks[m].fourcc, src + off, 4); chunks[m].fourcc[4] = 0;
        if (!memcmp(src + off, fcc, 4) && pdata) {
            chunks[m].data = pdata; chunks[m].size = psize; replaced = 1;
        } else { chunks[m].data = src + off + 8; chunks[m].size = csz; }
        m++;
    }
    if (!replaced && pdata) {
        memcpy(chunks[m].fourcc, fcc, 5); chunks[m].data = pdata; chunks[m].size = psize; m++;
    }
    RET(dxbc_wrap_blob(c, 6, chunks, m));
}
static void d3d_strip_shader_(CPU *c) /* (data, size, flags, ppBlob) */
{
    const uint8_t *src = AP(0);
    uint32_t size = (uint32_t)A(1), flags = (uint32_t)A(2);
    if (!src || !A(3) || !dxbc_is_container(src, size)) RET(D3DC_E_INVALIDARG);
    wr64(A(3), 0);
    uint32_t n = d3dc_rd32(src + 28);
    if (n > 64) RET(D3DC_E_FAIL);
    dxbc_chunk_t chunks[64]; int m = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t off = d3dc_rd32(src + 32 + i * 4);
        if (off + 8 > size) continue;
        uint32_t csz = d3dc_rd32(src + off + 4);
        if (off + 8 + csz > size) continue;
        const char *f = (const char *)src + off;
        if ((flags & 1) && !memcmp(f, "RDEF", 4)) continue;  /* REFLECTION_DATA */
        if ((flags & 2) && !memcmp(f, "STAT", 4)) continue;  /* DEBUG_INFO */
        if ((flags & 8) && !memcmp(f, "PRIV", 4)) continue;  /* PRIVATE_DATA */
        if ((flags & 0x10) && !memcmp(f, "RTS0", 4)) continue; /* ROOT_SIGNATURE */
        memcpy(chunks[m].fourcc, f, 4); chunks[m].fourcc[4] = 0;
        chunks[m].data = src + off + 8; chunks[m].size = csz; m++;
    }
    RET(dxbc_wrap_blob(c, 3, chunks, m));
}

/* No HLSL compiler / disassembler in the runtime: fail honestly but
 * always leave a valid error blob so unchecked derefs cannot crash. */
static void d3d_compile_(CPU *c)
{   /* (src, len, name, defines, include, entry, target, flags1, flags2, ppCode, ppErrors) */
    w64_log("[d3dcompiler] D3DCompile(%s, %s) unsupported",
            A(5) ? AS(5) : "?", A(6) ? AS(6) : "?");
    if (A(9)) wr64(A(9), 0);
    static const char msg[] = "D3DCompile is not available in this runtime\n";
    if (A(10)) d3dc_out_blob(c, 10, msg, sizeof msg);
    RET(D3DC_E_FAIL);
}
static void d3d_disassemble_(CPU *c) /* (data, size, flags, comments, ppBlob) */
{
    static const char msg[] = "// D3DDisassemble is not available in this runtime\n";
    if (!A(4)) RET(D3DC_E_INVALIDARG);
    RET(d3dc_out_blob(c, 4, msg, sizeof msg));
}
static void d3d_preprocess_(CPU *c) /* (src, len, name, defines, include, ppText, ppErrors) */
{
    if (A(5)) wr64(A(5), 0);
    static const char msg[] = "D3DPreprocess is not available in this runtime\n";
    if (A(6)) d3dc_out_blob(c, 6, msg, sizeof msg);
    RET(D3DC_E_FAIL);
}

/* ---- ID3D11ShaderReflection over RDEF/ISGN/OSGN ---- */
typedef struct d3d_refl {
    uint64_t vtbl;
    int32_t refs;
    uint32_t size;
    uint8_t data[]; /* owned copy of the shader bytecode */
} d3d_refl_t;
typedef struct { uint64_t vtbl; int32_t refs; d3d_refl_t *refl; int32_t index, var; } d3d_sub_t;

static const uint8_t *refl_chunk(d3d_refl_t *r, const char *fcc, uint32_t *size)
{
    dxbc_chunk_t ch;
    if (!dxbc_find_chunk(r->data, r->size, fcc, &ch)) return NULL;
    if (size) *size = ch.size;
    return ch.data;
}
static const char *refl_str(const uint8_t *chunk, uint32_t csize, uint32_t off)
{
    if (!chunk || off >= csize) return "";
    return (const char *)chunk + off;
}
static void refl_qi_(CPU *c)
{
    d3d_refl_t *r = AP(0);
    if (d3dc_guid_eq(A(1), d3dc_iid_unknown) || d3dc_guid_eq(A(1), d3dc_iid_refl)) {
        __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED);
        if (A(2)) wr64(A(2), (uint64_t)(uintptr_t)r);
        RET(D3DC_S_OK);
    }
    if (A(2)) wr64(A(2), 0);
    RET(D3DC_E_NOINTERFACE);
}
static void refl_addref_(CPU *c)
{ d3d_refl_t *r = AP(0); RET((uint32_t)__atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED)); }
static void refl_release_(CPU *c)
{
    d3d_refl_t *r = AP(0);
    int n = __atomic_sub_fetch(&r->refs, 1, __ATOMIC_RELAXED);
    if (n <= 0) { free(r); RET(0); }
    RET((uint32_t)n);
}
static uint32_t sig_count(const uint8_t *chunk, uint32_t csize)
{ return chunk && csize >= 8 ? d3dc_rd32(chunk) : 0; }

static void refl_get_desc_(CPU *c) /* (this, D3D11_SHADER_DESC*) */
{
    d3d_refl_t *r = AP(0);
    uint64_t d = A(1);
    if (!d) RET(D3DC_E_INVALIDARG);
    memset((void *)(uintptr_t)d, 0, 160);
    uint32_t rsz = 0, isz = 0, osz = 0, ssz = 0;
    const uint8_t *rdef = refl_chunk(r, "RDEF", &rsz);
    const uint8_t *isgn = refl_chunk(r, "ISGN", &isz);
    if (!isgn) isgn = refl_chunk(r, "ISG1", &isz);
    const uint8_t *osgn = refl_chunk(r, "OSGN", &osz);
    if (!osgn) osgn = refl_chunk(r, "OSG1", &osz);
    const uint8_t *shdr = refl_chunk(r, "SHDR", &ssz);
    if (!shdr) shdr = refl_chunk(r, "SHEX", &ssz);
    if (shdr && ssz >= 4) wr32(d + 0, d3dc_rd32(shdr));       /* Version */
    static const char creator[] = "";
    wr64(d + 8, (uint64_t)(uintptr_t)creator);                 /* Creator */
    if (rdef && rsz >= 16) {
        wr32(d + 20, d3dc_rd32(rdef + 0));                     /* ConstantBuffers */
        wr32(d + 24, d3dc_rd32(rdef + 8));                     /* BoundResources */
    }
    wr32(d + 28, sig_count(isgn, isz));                        /* InputParameters */
    wr32(d + 32, sig_count(osgn, osz));                        /* OutputParameters */
    RET(D3DC_S_OK);
}
static uint64_t d3dc_sub_vtbl(int kind); /* 0 cbuffer, 1 variable, 2 type */
static void *refl_sub(d3d_refl_t *r, int kind, int32_t index, int32_t var)
{
    d3d_sub_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->vtbl = d3dc_sub_vtbl(kind); s->refs = 1; s->refl = r; s->index = index; s->var = var;
    return s;
}
static void sub_qi_(CPU *c)
{
    d3d_sub_t *s = AP(0);
    if (d3dc_guid_eq(A(1), d3dc_iid_unknown)) {
        __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);
        if (A(2)) wr64(A(2), (uint64_t)(uintptr_t)s);
        RET(D3DC_S_OK);
    }
    if (A(2)) wr64(A(2), 0);
    RET(D3DC_E_NOINTERFACE);
}
static void sub_addref_(CPU *c)
{ d3d_sub_t *s = AP(0); RET((uint32_t)__atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED)); }
static void sub_release_(CPU *c)
{
    d3d_sub_t *s = AP(0);
    int n = __atomic_sub_fetch(&s->refs, 1, __ATOMIC_RELAXED);
    if (n <= 0) { free(s); RET(0); }
    RET((uint32_t)n);
}
/* RDEF constant-buffer descriptor (24 bytes) or NULL. */
static const uint8_t *rdef_cb(d3d_refl_t *r, int32_t index, uint32_t *rsz_out)
{
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(r, "RDEF", &rsz);
    if (rsz_out) *rsz_out = rsz;
    if (!rdef || rsz < 16 || index < 0 || (uint32_t)index >= d3dc_rd32(rdef)) return NULL;
    uint32_t off = d3dc_rd32(rdef + 4) + (uint32_t)index * 24;
    if (off + 24 > rsz) return NULL;
    return rdef + off;
}
static void refl_cb_by_index_(CPU *c)
{
    d3d_refl_t *r = AP(0);
    RET((uint64_t)(uintptr_t)refl_sub(r, 0, AI(1), 0));
}
static void refl_cb_by_name_(CPU *c)
{
    d3d_refl_t *r = AP(0);
    const char *name = AS(1);
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(r, "RDEF", &rsz);
    if (rdef && name && rsz >= 16)
        for (uint32_t i = 0; i < d3dc_rd32(rdef); i++) {
            const uint8_t *cb = rdef_cb(r, (int32_t)i, NULL);
            if (cb && !strcmp(refl_str(rdef, rsz, d3dc_rd32(cb)), name))
                RET((uint64_t)(uintptr_t)refl_sub(r, 0, (int32_t)i, 0));
        }
    RET((uint64_t)(uintptr_t)refl_sub(r, 0, -1, 0)); /* invalid cbuffer, desc fails */
}
static void cb_get_desc_(CPU *c) /* D3D11_SHADER_BUFFER_DESC: name,type,variables,size,flags */
{
    d3d_sub_t *s = AP(0);
    uint64_t d = A(1);
    if (!d) RET(D3DC_E_INVALIDARG);
    memset((void *)(uintptr_t)d, 0, 24);
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(s->refl, "RDEF", &rsz);
    const uint8_t *cb = rdef_cb(s->refl, s->index, NULL);
    if (!cb) RET(D3DC_E_FAIL);
    wr64(d + 0, (uint64_t)(uintptr_t)refl_str(rdef, rsz, d3dc_rd32(cb)));
    wr32(d + 8, d3dc_rd32(cb + 20));   /* Type */
    wr32(d + 12, d3dc_rd32(cb + 4));   /* Variables */
    wr32(d + 16, d3dc_rd32(cb + 12));  /* Size */
    wr32(d + 20, d3dc_rd32(cb + 16));  /* Flags */
    RET(D3DC_S_OK);
}
static void cb_var_by_index_(CPU *c)
{
    d3d_sub_t *s = AP(0);
    RET((uint64_t)(uintptr_t)refl_sub(s->refl, 1, s->index, AI(1)));
}
static void cb_var_by_name_(CPU *c)
{
    d3d_sub_t *s = AP(0);
    const char *name = AS(1);
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(s->refl, "RDEF", &rsz);
    const uint8_t *cb = rdef_cb(s->refl, s->index, NULL);
    if (cb && name) {
        uint32_t vars = d3dc_rd32(cb + 4), voff = d3dc_rd32(cb + 8);
        for (uint32_t i = 0; i < vars && voff + i * 24 + 24 <= rsz; i++)
            if (!strcmp(refl_str(rdef, rsz, d3dc_rd32(rdef + voff + i * 24)), name))
                RET((uint64_t)(uintptr_t)refl_sub(s->refl, 1, s->index, (int32_t)i));
    }
    RET((uint64_t)(uintptr_t)refl_sub(s->refl, 1, s->index, -1));
}
/* RDEF variable descriptor (24 bytes) or NULL. */
static const uint8_t *rdef_var(d3d_sub_t *s, uint32_t *rsz_out)
{
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(s->refl, "RDEF", &rsz);
    if (rsz_out) *rsz_out = rsz;
    const uint8_t *cb = rdef_cb(s->refl, s->index, NULL);
    if (!cb || s->var < 0 || (uint32_t)s->var >= d3dc_rd32(cb + 4)) return NULL;
    uint32_t off = d3dc_rd32(cb + 8) + (uint32_t)s->var * 24;
    if (off + 24 > rsz) return NULL;
    return rdef + off;
}
static void var_get_desc_(CPU *c) /* D3D11_SHADER_VARIABLE_DESC (40 bytes) */
{
    d3d_sub_t *s = AP(0);
    uint64_t d = A(1);
    if (!d) RET(D3DC_E_INVALIDARG);
    memset((void *)(uintptr_t)d, 0, 40);
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(s->refl, "RDEF", &rsz);
    const uint8_t *v = rdef_var(s, NULL);
    if (!v) RET(D3DC_E_FAIL);
    wr64(d + 0, (uint64_t)(uintptr_t)refl_str(rdef, rsz, d3dc_rd32(v)));
    wr32(d + 8, d3dc_rd32(v + 4));    /* StartOffset */
    wr32(d + 12, d3dc_rd32(v + 8));   /* Size */
    wr32(d + 16, d3dc_rd32(v + 12));  /* Flags */
    RET(D3DC_S_OK);
}
static void var_get_type_(CPU *c)
{
    d3d_sub_t *s = AP(0);
    RET((uint64_t)(uintptr_t)refl_sub(s->refl, 2, s->index, s->var));
}
static void var_get_buffer_(CPU *c)
{
    d3d_sub_t *s = AP(0);
    RET((uint64_t)(uintptr_t)refl_sub(s->refl, 0, s->index, 0));
}
static void type_get_desc_(CPU *c) /* D3D11_SHADER_TYPE_DESC (40 bytes) */
{
    d3d_sub_t *s = AP(0);
    uint64_t d = A(1);
    if (!d) RET(D3DC_E_INVALIDARG);
    memset((void *)(uintptr_t)d, 0, 40);
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(s->refl, "RDEF", &rsz);
    const uint8_t *v = rdef_var(s, NULL);
    if (!v) RET(D3DC_E_FAIL);
    uint32_t toff = d3dc_rd32(v + 16);
    if (toff + 16 > rsz) RET(D3DC_E_FAIL);
    const uint8_t *t = rdef + toff; /* u16 class,type,rows,columns,elements,members */
    for (int i = 0; i < 6; i++) {
        uint16_t f; memcpy(&f, t + i * 2, 2);
        wr32(d + i * 4, f);
    }
    static const char empty[] = "";
    wr64(d + 32, (uint64_t)(uintptr_t)empty); /* Name */
    RET(D3DC_S_OK);
}
static void type_member_by_index_(CPU *c)
{   /* member types share the variable slot; desc via type_get_desc_ is approximate */
    d3d_sub_t *s = AP(0);
    RET((uint64_t)(uintptr_t)refl_sub(s->refl, 2, s->index, s->var));
}
static void type_member_by_name_(CPU *c) { type_member_by_index_(c); }
static void type_member_name_(CPU *c)
{
    d3d_sub_t *s = AP(0);
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(s->refl, "RDEF", &rsz);
    const uint8_t *v = rdef_var(s, NULL);
    if (v) {
        uint32_t toff = d3dc_rd32(v + 16);
        if (toff + 16 <= rsz) {
            uint16_t members; memcpy(&members, rdef + toff + 10, 2);
            uint32_t moff = d3dc_rd32(rdef + toff + 12);
            if (AI(1) >= 0 && AI(1) < members && moff + (uint32_t)AI(1) * 12 + 12 <= rsz)
                RET((uint64_t)(uintptr_t)refl_str(rdef, rsz,
                        d3dc_rd32(rdef + moff + (uint32_t)AI(1) * 12)));
        }
    }
    static const char empty[] = "";
    RET((uint64_t)(uintptr_t)empty);
}
static uint64_t d3dc_sub_vtbl(int kind)
{
    static uint64_t vtbl[3];
    if (!vtbl[kind]) {
        const char *names[7];
        w64_fn fns[7];
        int n;
        names[0] = "ID3D11ShaderReflectionSub::QueryInterface";
        names[1] = "ID3D11ShaderReflectionSub::AddRef";
        names[2] = "ID3D11ShaderReflectionSub::Release";
        fns[0] = sub_qi_; fns[1] = sub_addref_; fns[2] = sub_release_;
        if (kind == 0) {
            names[3] = "ID3D11ShaderReflectionConstantBuffer::GetDesc";
            names[4] = "ID3D11ShaderReflectionConstantBuffer::GetVariableByIndex";
            names[5] = "ID3D11ShaderReflectionConstantBuffer::GetVariableByName";
            fns[3] = cb_get_desc_; fns[4] = cb_var_by_index_; fns[5] = cb_var_by_name_; n = 6;
        } else if (kind == 1) {
            names[3] = "ID3D11ShaderReflectionVariable::GetDesc";
            names[4] = "ID3D11ShaderReflectionVariable::GetType";
            names[5] = "ID3D11ShaderReflectionVariable::GetBuffer";
            names[6] = "ID3D11ShaderReflectionVariable::GetInterfaceSlot";
            fns[3] = var_get_desc_; fns[4] = var_get_type_; fns[5] = var_get_buffer_;
            fns[6] = ret_zero_; n = 7;
        } else {
            names[3] = "ID3D11ShaderReflectionType::GetDesc";
            names[4] = "ID3D11ShaderReflectionType::GetMemberTypeByIndex";
            names[5] = "ID3D11ShaderReflectionType::GetMemberTypeByName";
            names[6] = "ID3D11ShaderReflectionType::GetMemberTypeName";
            fns[3] = type_get_desc_; fns[4] = type_member_by_index_;
            fns[5] = type_member_by_name_; fns[6] = type_member_name_; n = 7;
        }
        uint64_t *v = calloc((size_t)n, 8);
        for (int i = 0; i < n; i++) v[i] = w64_hostfn(names[i], fns[i]);
        vtbl[kind] = (uint64_t)(uintptr_t)v;
    }
    return vtbl[kind];
}
static void refl_resource_desc_(CPU *c) /* (this, index, D3D11_SHADER_INPUT_BIND_DESC*) */
{
    d3d_refl_t *r = AP(0);
    uint64_t d = A(2);
    if (!d) RET(D3DC_E_INVALIDARG);
    memset((void *)(uintptr_t)d, 0, 40);
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(r, "RDEF", &rsz);
    if (!rdef || rsz < 16 || AI(1) < 0 || (uint32_t)AI(1) >= d3dc_rd32(rdef + 8))
        RET(D3DC_E_FAIL);
    uint32_t off = d3dc_rd32(rdef + 12) + (uint32_t)AI(1) * 32;
    if (off + 32 > rsz) RET(D3DC_E_FAIL);
    const uint8_t *b = rdef + off; /* name,type,return,dimension,samples,bind,count,flags */
    wr64(d + 0, (uint64_t)(uintptr_t)refl_str(rdef, rsz, d3dc_rd32(b)));
    wr32(d + 8, d3dc_rd32(b + 4));    /* Type */
    wr32(d + 12, d3dc_rd32(b + 20));  /* BindPoint */
    wr32(d + 16, d3dc_rd32(b + 24));  /* BindCount */
    wr32(d + 20, d3dc_rd32(b + 28));  /* Flags */
    wr32(d + 24, d3dc_rd32(b + 8));   /* ReturnType */
    wr32(d + 28, d3dc_rd32(b + 12));  /* Dimension */
    wr32(d + 32, d3dc_rd32(b + 16));  /* NumSamples */
    RET(D3DC_S_OK);
}
static void refl_resource_by_name_(CPU *c) /* (this, name, desc*) */
{
    d3d_refl_t *r = AP(0);
    const char *name = AS(1);
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(r, "RDEF", &rsz);
    if (rdef && name && rsz >= 16)
        for (uint32_t i = 0; i < d3dc_rd32(rdef + 8); i++) {
            uint32_t off = d3dc_rd32(rdef + 12) + i * 32;
            if (off + 32 <= rsz && !strcmp(refl_str(rdef, rsz, d3dc_rd32(rdef + off)), name)) {
                uint64_t desc = A(2); /* reuse resource_desc with index in rdx */
                c->rdx = i; c->r8 = desc;
                refl_resource_desc_(c);
                return;
            }
        }
    RET(D3DC_E_FAIL);
}
static void refl_param_desc(CPU *c, int output)
{
    d3d_refl_t *r = AP(0);
    uint64_t d = A(2);
    if (!d) RET(D3DC_E_INVALIDARG);
    memset((void *)(uintptr_t)d, 0, 40);
    uint32_t csz = 0;
    const uint8_t *chunk = refl_chunk(r, output ? "OSGN" : "ISGN", &csz);
    int elem = 24;
    if (!chunk) { chunk = refl_chunk(r, output ? "OSG1" : "ISG1", &csz); elem = 32; }
    if (!chunk || AI(1) < 0 || (uint32_t)AI(1) >= sig_count(chunk, csz)) RET(D3DC_E_FAIL);
    uint32_t off = d3dc_rd32(chunk + 4) + (uint32_t)AI(1) * (uint32_t)elem;
    if (off + 24 > csz) RET(D3DC_E_FAIL);
    const uint8_t *e = chunk + off;
    wr64(d + 0, (uint64_t)(uintptr_t)refl_str(chunk, csz, d3dc_rd32(e)));
    wr32(d + 8, d3dc_rd32(e + 4));    /* SemanticIndex */
    wr32(d + 12, d3dc_rd32(e + 16));  /* Register */
    wr32(d + 16, d3dc_rd32(e + 8));   /* SystemValueType */
    wr32(d + 20, d3dc_rd32(e + 12));  /* ComponentType */
    *(uint8_t *)(uintptr_t)(d + 24) = e[20]; /* Mask */
    *(uint8_t *)(uintptr_t)(d + 25) = e[21]; /* ReadWriteMask */
    if (elem == 32 && off + 32 <= csz) {
        wr32(d + 28, d3dc_rd32(e + 24)); /* Stream */
        wr32(d + 32, d3dc_rd32(e + 28)); /* MinPrecision */
    }
    RET(D3DC_S_OK);
}
static void refl_input_desc_(CPU *c)  { refl_param_desc(c, 0); }
static void refl_output_desc_(CPU *c) { refl_param_desc(c, 1); }
static void refl_patch_desc_(CPU *c)  { refl_param_desc(c, 1); }
static void refl_var_by_name_(CPU *c) /* search all constant buffers */
{
    d3d_refl_t *r = AP(0);
    const char *name = AS(1);
    uint32_t rsz = 0;
    const uint8_t *rdef = refl_chunk(r, "RDEF", &rsz);
    if (rdef && name && rsz >= 16)
        for (uint32_t i = 0; i < d3dc_rd32(rdef); i++) {
            const uint8_t *cb = rdef_cb(r, (int32_t)i, NULL);
            if (!cb) continue;
            uint32_t vars = d3dc_rd32(cb + 4), voff = d3dc_rd32(cb + 8);
            for (uint32_t v = 0; v < vars && voff + v * 24 + 24 <= rsz; v++)
                if (!strcmp(refl_str(rdef, rsz, d3dc_rd32(rdef + voff + v * 24)), name))
                    RET((uint64_t)(uintptr_t)refl_sub(r, 1, (int32_t)i, (int32_t)v));
        }
    RET((uint64_t)(uintptr_t)refl_sub(r, 1, -1, -1));
}
static void refl_min_feature_(CPU *c) /* (this, D3D_FEATURE_LEVEL*) */
{
    if (A(1)) wr32(A(1), 0xb000); /* 11_0 */
    RET(D3DC_S_OK);
}
static void refl_thread_group_(CPU *c) /* (this, x*, y*, z*) */
{
    if (A(1)) wr32(A(1), 1);
    if (A(2)) wr32(A(2), 1);
    if (A(3)) wr32(A(3), 1);
    RET(D3DC_S_OK);
}
static uint64_t d3dc_refl_vtbl(void)
{
    static uint64_t vtbl;
    if (!vtbl) {
        static const char *names[] = {
            "ID3D11ShaderReflection::QueryInterface", "ID3D11ShaderReflection::AddRef",
            "ID3D11ShaderReflection::Release", "ID3D11ShaderReflection::GetDesc",
            "ID3D11ShaderReflection::GetConstantBufferByIndex",
            "ID3D11ShaderReflection::GetConstantBufferByName",
            "ID3D11ShaderReflection::GetResourceBindingDesc",
            "ID3D11ShaderReflection::GetInputParameterDesc",
            "ID3D11ShaderReflection::GetOutputParameterDesc",
            "ID3D11ShaderReflection::GetPatchConstantParameterDesc",
            "ID3D11ShaderReflection::GetFunctionParameterDesc",
            "ID3D11ShaderReflection::GetVariableByName",
            "ID3D11ShaderReflection::GetResourceBindingDescByName",
            "ID3D11ShaderReflection::GetMovInstructionCount",
            "ID3D11ShaderReflection::GetMovcInstructionCount",
            "ID3D11ShaderReflection::GetConversionInstructionCount",
            "ID3D11ShaderReflection::GetBitwiseInstructionCount",
            "ID3D11ShaderReflection::GetMinFeatureLevel",
            "ID3D11ShaderReflection::GetThreadGroupSize",
            "ID3D11ShaderReflection::GetRequiresFlags" };
        w64_fn fns[] = { refl_qi_, refl_addref_, refl_release_, refl_get_desc_,
            refl_cb_by_index_, refl_cb_by_name_, refl_resource_desc_,
            refl_input_desc_, refl_output_desc_, refl_patch_desc_, refl_input_desc_,
            refl_var_by_name_, refl_resource_by_name_, ret_zero_, ret_zero_, ret_zero_,
            ret_zero_, refl_min_feature_, refl_thread_group_, ret_zero_ };
        uint64_t *v = calloc(20, 8);
        for (int i = 0; i < 20; i++) v[i] = w64_hostfn(names[i], fns[i]);
        vtbl = (uint64_t)(uintptr_t)v;
    }
    return vtbl;
}
static void d3d_reflect_(CPU *c) /* (data, size, iid, ppReflector) */
{
    const uint8_t *src = AP(0);
    uint32_t size = (uint32_t)A(1);
    if (!src || !A(3)) RET(D3DC_E_INVALIDARG);
    wr64(A(3), 0);
    if (!dxbc_is_container(src, size)) RET(D3DC_E_FAIL);
    d3d_refl_t *r = malloc(sizeof *r + size);
    if (!r) RET(D3DC_E_OUTOFMEMORY);
    r->vtbl = d3dc_refl_vtbl(); r->refs = 1; r->size = size;
    memcpy(r->data, src, size);
    wr64(A(3), (uint64_t)(uintptr_t)r);
    w64_log("[d3dcompiler] D3DReflect %u bytes -> reflection object", size);
    RET(D3DC_S_OK);
}


/* ---- ROTTR-only imports that were unimplemented (55 vs exe census,
 * 2026-12-13): unimplemented imports return 0, which fakes success for
 * Tobii (0 = TOBII_ERROR_NO_ERROR), _endthreadex, waveOut, OpenVR...
 * Honest unavailable semantics for each, so the game takes its
 * no-device / offline paths instead of waiting on a phantom. ---- */
static void mmsys_baddev_(CPU *c) { RET(2); }        /* MMSYSERR_BADDEVICEID */
static void acm_notsup_(CPU *c) { RET(8); }           /* MMSYSERR_NOTSUPPORTED */
static void tobii_unavail_(CPU *c) { RET(4); }        /* TOBII_ERROR_NOT_AVAILABLE */
static void tobii_context_create_(CPU *c) { if (A(0)) wr64(A(0), 0); RET(4); }
static void vr_init_(CPU *c)                          /* VR_InitInternal(&err, type) -> token 0 */
{ if (A(0)) wr32(A(0), 108); RET(0); }                /* VRInitError_Init_HmdNotFound */
static void vr_generic_(CPU *c)                       /* VR_GetGenericInterface(name, &err) */
{ if (A(1)) wr32(A(1), 105); RET(0); }                /* VRInitError_Init_InterfaceNotFound */
static void vr_err_desc_(CPU *c) { static const char *s = "Hmd Not Found"; RET((uintptr_t)s); }
static void strcoll_(CPU *c) { RET((uint32_t)strcmp(AS(0) ? AS(0) : "", AS(1) ? AS(1) : "")); }
static void strxfrm_(CPU *c)                          /* _Strxfrm(dst, src, size, locale) */
{
    const char *src = AS(1) ? AS(1) : "";
    size_t n = strlen(src);
    if (A(0) && A(2)) { size_t cap = (size_t)A(2) - 1; size_t m = n < cap ? n : cap; memcpy(AP(0), src, m); ((char *)AP(0))[m] = 0; }
    RET(n);
}
static void char_lower_buff_a_(CPU *c)                /* CharLowerBuffA(buf, len) -> len */
{
    char *s = AP(0);
    uint32_t n = AU(1);
    if (!s) RET(0);
    if (!n) n = (uint32_t)strlen(s);
    for (uint32_t i = 0; i < n && s[i]; i++) s[i] = (char)tolower((unsigned char)s[i]);
    RET(n);
}
static void clsid_from_string_(CPU *c)                /* CLSIDFromString(wstr, clsid*) -> HRESULT */
{
    if (!A(0) || !A(1)) RET(0x80070057u);
    char *u = w16_to_utf8(AW(0), -1);
    unsigned d1, d2, d3, b[8];
    int ok = u && sscanf(u, "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}",
                         &d1, &d2, &d3, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]) == 11;
    free(u);
    if (!ok) RET(0x800401f3u);                        /* CO_E_CLASSSTRING */
    uint8_t *o = AP(1);
    memcpy(o, &d1, 4); uint16_t h;
    h = (uint16_t)d2; memcpy(o + 4, &h, 2);
    h = (uint16_t)d3; memcpy(o + 6, &h, 2);
    for (int i = 0; i < 8; i++) o[8 + i] = (uint8_t)b[i];
    RET(0);
}
static void search_path_w_(CPU *c)  /* SearchPathW(path, name, ext, buflen, buf, &filepart) */
{
    if (!A(1)) { w64_set_last_error(87); RET(0); }
    char *name = w16_to_utf8(AW(1), -1);
    char *ext = A(2) ? w16_to_utf8(AW(2), -1) : NULL;
    char cand[1200], host[1200];
    const char *dirs[3];
    char *path = A(0) ? w16_to_utf8(AW(0), -1) : NULL;
    dirs[0] = path; dirs[1] = w64_gamedir; dirs[2] = ".";
    uint32_t ret = 0;
    for (int i = 0; i < 3 && !ret; i++) {
        if (!dirs[i] || !*dirs[i]) continue;
        for (int e = 0; e < 2 && !ret; e++) {
            if (e && (!ext || strchr(name, '.'))) continue;
            snprintf(cand, sizeof cand, "%s\\%s%s", dirs[i], name, e ? ext : "");
            w64_host_path(cand, host, sizeof host);
            if (access(host, F_OK) != 0) continue;
            int need = utf8_to_w16(cand, NULL, 0) - 1;   /* chars excl. NUL */
            if (A(4) && AU(3) > (uint32_t)need) {
                utf8_to_w16(cand, (uint16_t *)AP(4), (int)AU(3));
                if (A(5)) {
                    const char *slash = strrchr(cand, '\\');
                    size_t pre = slash ? (size_t)(slash - cand) + 1 : 0;
                    wr64(A(5), A(4) + pre * 2);
                }
            }
            ret = (uint32_t)need;
        }
    }
    if (!ret) w64_set_last_error(2);                  /* ERROR_FILE_NOT_FOUND */
    free(name); free(ext); free(path);
    RET(ret);
}
static void open_file_(CPU *c)      /* OpenFile(name, OFSTRUCT*, style) -> HFILE_ERROR */
{
    w64_log("[kernel32] OpenFile %s -> HFILE_ERROR (legacy API unsupported)", AS(0) ? AS(0) : "?");
    if (A(1)) { uint8_t *o = AP(1); o[0] = 136; o[2] = 2; o[3] = 0; } /* cBytes, nErrCode */
    w64_set_last_error(2);
    RET((uint64_t)-1);
}
static void get_ip_forward_table_(CPU *c) /* (table, &size, order): no routes */
{
    if (!A(1)) RET(87);
    if (A(0) && rd32(A(1)) >= 4) { wr32(A(0), 0); wr32(A(1), 4); RET(0); }
    wr32(A(1), 4);
    RET(122);                                         /* ERROR_INSUFFICIENT_BUFFER */
}
static void shreg_get_us_value_a_(CPU *c) { RET(2); } /* ERROR_FILE_NOT_FOUND */
static void internet_open_url_a_(CPU *c) { w64_set_last_error(12007); RET(0); }
static void cert_create_ctx_(CPU *c) { w64_set_last_error(87); RET(0); }
static void wsacancel_blocking_(CPU *c) { RET(0); }   /* WS2_32 #103: no blocking call in flight */

#define R(dll, fn, impl) { dll, fn, impl }
static const w64_export_t rottr_compat_exports[] = {
    /* EOSSDK-Win64-Shipping.dll (107) */
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetUserInfoInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetLobbyInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetFriendsInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_Tick", eos_tick_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Achievements_PlayerAchievement_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_Create", eos_create_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Shutdown", eos_ok_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Initialize", eos_init_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Stats_Stat_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_ProductUserId_FromString", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_ProductUserId_ToString", eos_tostring_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetAchievementsInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_EResult_ToString", eos_tostring_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetStatsInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetLeaderboardsInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_CheckForLauncherAndRestart", eos_no_restart_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Achievements_QueryPlayerAchievements", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Achievements_UnlockAchievements", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Achievements_AddNotifyAchievementsUnlockedV2", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Achievements_RemoveNotifyAchievementsUnlocked", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Leaderboards_QueryLeaderboardRanks", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Leaderboards_QueryLeaderboardUserScores", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Stats_IngestStat", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Stats_QueryStats", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Stats_CopyStatByName", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Friends_QueryFriends", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_UserInfo_QueryUserInfo", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Logging_SetLogLevel", eos_ok_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Logging_SetCallback", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_EpicAccountId_ToString", eos_tostring_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Achievements_CopyPlayerAchievementByAchievementId", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_ProductUserId_IsValid", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_Attribute_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyDetails_GetLobbyOwner", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyDetails_CopyAttributeByKey", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_ByteArray_ToString", eos_tostring_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_EpicAccountId_IsValid", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Friends_GetFriendAtIndex", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Friends_GetFriendsCount", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_CopyProductUserExternalAccountByAccountType", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_GetExternalAccountMapping", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_QueryExternalAccountMappings", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_P2P_AcceptConnection", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_P2P_RemoveNotifyPeerConnectionRequest", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_P2P_AddNotifyPeerConnectionRequest", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_P2P_ReceivePacket", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_UserInfo_QueryUserInfoByExternalAccount", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetP2PInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetPresenceInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_PresenceModification_SetJoinInfo", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Presence_RemoveNotifyJoinGameAccepted", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Presence_AddNotifyJoinGameAccepted", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Presence_SetPresence", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Presence_CreatePresenceModification", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_PresenceModification_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbySearch_CopySearchResultByIndex", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbySearch_GetSearchResultCount", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbySearch_SetParameter", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbySearch_SetLobbyId", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbySearch_Find", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyDetails_GetMemberByIndex", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyDetails_GetMemberCount", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyDetails_CopyInfo", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyModification_AddAttribute", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyModification_SetInvitesAllowed", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyModification_SetMaxMembers", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyModification_SetPermissionLevel", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_CopyLobbyDetailsHandle", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_CopyLobbyDetailsHandleByInviteId", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_RemoveNotifyLobbyInviteAccepted", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_AddNotifyLobbyInviteAccepted", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_CreateLobbySearch", eos_create_lobby_search_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_SendInvite", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_AddNotifyLobbyMemberStatusReceived", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_UpdateLobby", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_UpdateLobbyModification", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_LeaveLobby", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_JoinLobby", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Lobby_CreateLobby", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyDetails_Info_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbySearch_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyDetails_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_LobbyModification_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Auth_RemoveNotifyLoginStatusChanged", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Auth_AddNotifyLoginStatusChanged", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Auth_CopyUserAuthToken", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Auth_GetLoginStatus", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Auth_Login", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_UserInfo_CopyUserInfo", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetConnectInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Platform_GetAuthInterface", ret_null_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_RemoveNotifyLoginStatusChanged", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_AddNotifyLoginStatusChanged", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_RemoveNotifyAuthExpiration", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_AddNotifyAuthExpiration", ret_zero_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_CopyProductUserExternalAccountByIndex", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_GetProductUserExternalAccountCount", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_GetProductUserIdMapping", eos_fail_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_QueryProductUserIdMappings", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_CreateUser", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_Login", eos_async_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Connect_ExternalAccountInfo_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_UserInfo_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_Auth_Token_Release", ret_void_),
    R("EOSSDK-Win64-Shipping.dll", "EOS_P2P_SendPacket", eos_fail_),
    /* bink2w64.dll (19) */
    R("bink2w64.dll", "BinkSetMemory", ret_void_),
    R("bink2w64.dll", "BinkDoFrameAsyncWait", ret_zero_),
    R("bink2w64.dll", "BinkClose", ret_void_),
    R("bink2w64.dll", "BinkWait", ret_zero_),
    R("bink2w64.dll", "BinkNextFrame", ret_void_),
    R("bink2w64.dll", "BinkRequestStopAsyncThreadsMulti", ret_zero_),
    R("bink2w64.dll", "BinkDoFrameAsync", ret_zero_),
    R("bink2w64.dll", "BinkWaitStopAsyncThreadsMulti", ret_zero_),
    R("bink2w64.dll", "BinkSetSoundTrack", ret_void_),
    R("bink2w64.dll", "BinkSetSoundSystem", ret_zero_),
    R("bink2w64.dll", "BinkStartAsyncThread", ret_zero_),
    R("bink2w64.dll", "BinkGetFrameBuffersInfo", ret_zero_),
    R("bink2w64.dll", "BinkPause", ret_void_),
    R("bink2w64.dll", "BinkOpenDirectSound", ret_zero_),
    R("bink2w64.dll", "BinkOpen", bink_open_),
    R("bink2w64.dll", "BinkDoFrameAsyncMulti", ret_zero_),
    R("bink2w64.dll", "BinkGetRects", ret_zero_),
    R("bink2w64.dll", "BinkSetSpeakerVolumes", ret_void_),
    R("bink2w64.dll", "BinkShouldSkip", bink_should_skip_),
    /* GfeSDK.dll (13): NVIDIA Highlights unavailable */
    R("GfeSDK.dll", "NVGSDK_Highlights_GetNumberOfHighlightsAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Release", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Poll", ret_one_),
    R("GfeSDK.dll", "NVGSDK_RequestPermissionsAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_GetUILanguageAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Highlights_ConfigureAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Highlights_GetUserSettingsAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Highlights_OpenGroupAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Highlights_CloseGroupAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Highlights_SetScreenshotHighlightAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Highlights_SetVideoHighlightAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Highlights_OpenSummaryAsync", ret_one_),
    R("GfeSDK.dll", "NVGSDK_Create", ret_one_),
    /* AnselSDK64.dll delay imports (8) */
    R("AnselSDK64.dll", "?markBufferBind@ansel@@YAXW4BufferType@1@W4HintType@1@_K@Z", ret_void_),
    R("AnselSDK64.dll", "?markBufferFinished@ansel@@YAXW4BufferType@1@_K@Z", ret_void_),
    R("AnselSDK64.dll", "?startSession@ansel@@YAXXZ", ret_void_),
    R("AnselSDK64.dll", "?stopSession@ansel@@YAXXZ", ret_void_),
    R("AnselSDK64.dll", "?setConfiguration@ansel@@YA?AW4SetConfigurationStatus@1@AEBUConfiguration@1@@Z", ret_one_),
    R("AnselSDK64.dll", "?isAnselAvailable@ansel@@YA_NXZ", ansel_available_),
    R("AnselSDK64.dll", "?updateCamera@ansel@@YAXAEAUCamera@1@@Z", ret_void_),
    R("AnselSDK64.dll", "?rotationMatrixVectorsToQuaternion@ansel@@YAXAEBUVec3@nv@@00AEAUQuat@3@@Z", ret_void_),
    /* libxess.dll delay imports (7): D3D12-only, DX11 mode must not use it */
    R("libxess.dll", "xessGetInputResolution", ret_one_),
    R("libxess.dll", "xessDestroyContext", ret_one_),
    R("libxess.dll", "xessD3D12CreateContext", ret_one_),
    R("libxess.dll", "xessD3D12Init", ret_one_),
    R("libxess.dll", "xessD3D12Execute", ret_one_),
    R("libxess.dll", "xessStartDump", ret_one_),
    R("libxess.dll", "xessGetVersion", ret_one_),
    /* tobii_gameintegration_x64.dll (1): eye tracking unavailable */
    R("tobii_gameintegration_x64.dll", "GetApi", ret_null_),
    /* amd_ags_x64.dll: the one AGS entry engine compat does not register */
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_SetMaxAsyncCompileThreadCount", ret_one_),

    /* ROTTR-only imports (55) that were unimplemented: honest unavailable */
    R("KERNEL32.dll", "SearchPathW", search_path_w_),
    R("KERNEL32.dll", "OpenFile", open_file_),
    R("USER32.dll", "CharLowerBuffA", char_lower_buff_a_),
    R("ole32.dll", "CLSIDFromString", clsid_from_string_),
    R("WS2_32.dll", "#103", wsacancel_blocking_),
    R("bink2w64.dll", "BinkDoFrame", ret_zero_),
    R("bink2w64.dll", "BinkGetTrackID", ret_zero_),
    R("bink2w64.dll", "BinkSetVolume", ret_void_),
    R("WINMM.dll", "waveOutClose", mmsys_baddev_),
    R("WINMM.dll", "waveOutPrepareHeader", mmsys_baddev_),
    R("WINMM.dll", "waveOutUnprepareHeader", mmsys_baddev_),
    R("WINMM.dll", "waveOutWrite", mmsys_baddev_),
    R("WINMM.dll", "waveOutReset", mmsys_baddev_),
    R("WINMM.dll", "waveOutGetPosition", mmsys_baddev_),
    R("WINMM.dll", "waveInClose", mmsys_baddev_),
    R("WINMM.dll", "waveInAddBuffer", mmsys_baddev_),
    R("WINMM.dll", "waveInPrepareHeader", mmsys_baddev_),
    R("WINMM.dll", "waveInUnprepareHeader", mmsys_baddev_),
    R("WINMM.dll", "waveInStart", mmsys_baddev_),
    R("WINMM.dll", "waveInReset", mmsys_baddev_),
    R("openvr_api.dll", "VR_IsHmdPresent", ret_zero_),
    R("openvr_api.dll", "VR_IsInterfaceVersionValid", ret_zero_),
    R("openvr_api.dll", "VR_GetInitToken", ret_zero_),
    R("openvr_api.dll", "VR_InitInternal", vr_init_),
    R("openvr_api.dll", "VR_GetGenericInterface", vr_generic_),
    R("openvr_api.dll", "VR_GetVRInitErrorAsEnglishDescription", vr_err_desc_),
    R("openvr_api.dll", "VR_ShutdownInternal", ret_void_),
    R("stream_engine.dll", "tobii_context_create", tobii_context_create_),
    R("stream_engine.dll", "tobii_context_destroy", tobii_unavail_),
    R("stream_engine.dll", "tobii_enumerate_local_device_urls", tobii_unavail_),
    R("stream_engine.dll", "tobii_initialize", tobii_unavail_),
    R("stream_engine.dll", "tobii_terminate", tobii_unavail_),
    R("stream_engine.dll", "tobii_process_callbacks", tobii_unavail_),
    R("stream_engine.dll", "tobii_gaze_point_subscribe", tobii_unavail_),
    R("stream_engine.dll", "tobii_head_pose_subscribe", tobii_unavail_),
    R("stream_engine.dll", "tobii_user_presence_subscribe", tobii_unavail_),
    R("MSVCP140.dll", "_Strcoll", strcoll_),
    R("MSVCP140.dll", "_Strxfrm", strxfrm_),
    R("SHLWAPI.dll", "SHRegGetUSValueA", shreg_get_us_value_a_),
    R("WININET.dll", "InternetOpenUrlA", internet_open_url_a_),
    R("IPHLPAPI.DLL", "GetIpForwardTable", get_ip_forward_table_),
    R("CRYPT32.dll", "CertCreateCertificateContext", cert_create_ctx_),
    R("MSACM32.dll", "acmFormatSuggest", acm_notsup_),
    R("MSACM32.dll", "acmStreamOpen", acm_notsup_),
    R("MSACM32.dll", "acmStreamSize", acm_notsup_),
    R("MSACM32.dll", "acmStreamConvert", acm_notsup_),
    R("MSACM32.dll", "acmStreamPrepareHeader", acm_notsup_),
    R("MSACM32.dll", "acmStreamUnprepareHeader", acm_notsup_),
    R("D3DCOMPILER_43.dll", "D3DGetInputSignatureBlob", d3d_get_input_sig_),
    R("D3DCOMPILER_43.dll", "D3DGetOutputSignatureBlob", d3d_get_output_sig_),
    R("D3DCOMPILER_43.dll", "D3DGetInputAndOutputSignatureBlob", d3d_get_inout_sig_),
    R("D3DCOMPILER_43.dll", "D3DCreateBlob", d3d_create_blob_),
    R("D3DCOMPILER_43.dll", "D3DGetBlobPart", d3d_get_blob_part_),
    R("D3DCOMPILER_43.dll", "D3DSetBlobPart", d3d_set_blob_part_),
    R("D3DCOMPILER_43.dll", "D3DStripShader", d3d_strip_shader_),
    R("D3DCOMPILER_43.dll", "D3DCompile", d3d_compile_),
    R("D3DCOMPILER_43.dll", "D3DCompile2", d3d_compile_),
    R("D3DCOMPILER_43.dll", "D3DDisassemble", d3d_disassemble_),
    R("D3DCOMPILER_43.dll", "D3DPreprocess", d3d_preprocess_),
    R("D3DCOMPILER_43.dll", "D3DReflect", d3d_reflect_),
    R("d3dcompiler_47.dll", "D3DGetInputSignatureBlob", d3d_get_input_sig_),
    R("d3dcompiler_47.dll", "D3DGetOutputSignatureBlob", d3d_get_output_sig_),
    R("d3dcompiler_47.dll", "D3DGetInputAndOutputSignatureBlob", d3d_get_inout_sig_),
    R("d3dcompiler_47.dll", "D3DCreateBlob", d3d_create_blob_),
    R("d3dcompiler_47.dll", "D3DGetBlobPart", d3d_get_blob_part_),
    R("d3dcompiler_47.dll", "D3DSetBlobPart", d3d_set_blob_part_),
    R("d3dcompiler_47.dll", "D3DStripShader", d3d_strip_shader_),
    R("d3dcompiler_47.dll", "D3DCompile", d3d_compile_),
    R("d3dcompiler_47.dll", "D3DCompile2", d3d_compile_),
    R("d3dcompiler_47.dll", "D3DDisassemble", d3d_disassemble_),
    R("d3dcompiler_47.dll", "D3DPreprocess", d3d_preprocess_),
    R("d3dcompiler_47.dll", "D3DReflect", d3d_reflect_),
    R("UxTheme.dll", "EnableThemeDialogTexture", ret_zero_),
    { NULL, NULL, NULL }
};

__attribute__((constructor(104))) static void rottr_compat_init(void)
{
    w64_register(rottr_compat_exports);
    /* Skip the Nixxes launcher popup; force the DX11 path. */
    if (!getenv("W64_ARGS")) setenv("W64_ARGS", "-nolauncher", 1);
    /* Watchdog/input logging OFF by default (release = errors-only, FPS/heat);
     * opt back in with W64_WATCH=<s> / W64_INPUT_LOG=1 / W64_LOG=1. */
    /* Registry defaults are NOT seeded here: this constructor runs before
     * SDL_main sets w64_userdir, and reg_load() latched "done" on the
     * placeholder ./user, so the real registry.dat was never loaded and
     * in-game settings could not persist. rottr_reg_defaults() is called
     * after the user dir is known. */
}

void rottr_reg_defaults(void)
{
    static int done;
    if (done) return;
    done = 1;
    /* DX11 selection lives under the Eidos Montreal registry key (string
     * verified in ROTTR.exe). Value name is unverified: seed both the
     * plain and $-prefixed spellings seen in the binary, DWORD 0 = DX11. */
    static const uint32_t dx12_off = 0;
    w64_reg_default("hkcu\\software\\crystal dynamics\\rise of the tomb raider",
                    "DirectX12", 4 /* REG_DWORD */, &dx12_off, 4);
    w64_reg_default("hkcu\\software\\crystal dynamics\\rise of the tomb raider",
                    "$DIRECTX12", 4 /* REG_DWORD */, &dx12_off, 4);
    /* After the SetupDi HardwareID match the game opens
     * HKLM\SYSTEM\CurrentControlSet\Control\Class\{display-guid}\0000
     * (SPDRP_DRIVER) and reads DriverVersion (0x140fe2908-0x140fe2b33).
     * Seed it so that path succeeds instead of logging driver-info failure. */
    static const uint16_t drv_ver[] = {'3','2','.','0','.','1','5','.','0',0};
    static const uint16_t drv_desc[] = {'A','d','r','e','n','o',' ','(','T','M',')',' ','8','2','5',0};
    static const uint16_t drv_date[] = {'1','-','1','-','2','0','2','6',0};
    const char *cls = "hklm\\system\\currentcontrolset\\control\\class\\"
                      "{4d36e968-e325-11ce-bfc1-08002be10318}\\0000";
    w64_reg_default(cls, "DriverVersion", 1 /* REG_SZ */, drv_ver, sizeof drv_ver);
    w64_reg_default(cls, "DriverDesc", 1, drv_desc, sizeof drv_desc);
    w64_reg_default(cls, "DriverDate", 1, drv_date, sizeof drv_date);
}

