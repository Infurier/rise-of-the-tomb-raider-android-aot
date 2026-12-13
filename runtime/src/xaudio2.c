/*
 * xaudio2.c - Native XAudio2.7 COM + software stereo mixer -> SDL3 audio sink,
 * plus X3DAudio1_7 and XAPOFX1_5 for A Hat in Time (Unreal Engine 3).
 */
#define _GNU_SOURCE
#include "w64.h"
#include <math.h>
#include <pthread.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

/* Platform audio sink (defined in android_main.c; weak no-op in wasapi.c) */
extern int  w64_audio_sink_open(int rate, int channels);
extern void w64_audio_sink_write(const float *frames, int n);
extern int  w64_audio_sink_queued(void);
extern int  w64_audio_sink_dev_frames(void) __attribute__((weak));

#define XA_RATE 48000
#define XA_MAX_VOICES 128
#define XA_MAX_BUFS 64

typedef struct {
    const uint8_t *data;
    uint32_t bytes;
    uint32_t flags;
    uint32_t play_begin, play_len;
    uint32_t loop_begin, loop_len, loop_count;
    uint64_t context;
} xabuf_t;

typedef struct {
    uint64_t vptr;
    int used, kind;           /* 1 = source, 2 = submix, 3 = master */
    int playing;
    int channels, sample_rate, bits_per_sample, is_float;
    float volume;
    float freq_ratio;
    float gain_l, gain_r;
    uint64_t callback;
    uint64_t samples_played;
    xabuf_t q[XA_MAX_BUFS];
    int qh, qn;
    double cur_pos;           /* frame position in q[qh] */
    uint32_t loops_left;
} xavoice_t;

typedef struct {
    uint64_t vptr;
    int ref;
    int running;
} xa2_t;

static pthread_mutex_t g_xamu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_xacv;
static int g_xacv_ready;
static xavoice_t g_voices[XA_MAX_VOICES];
static xa2_t g_xa2;
static int g_mixer_started;
#define XA_MAX_ENG_CBS 8
static uint64_t g_eng_cbs[XA_MAX_ENG_CBS];
static int g_eng_cb_n;

static void xa_cv_init(void)
{
    if (g_xacv_ready) return;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_xacv, &attr);
    pthread_condattr_destroy(&attr);
    g_xacv_ready = 1;
}

static void xa_cv_signal_locked(void)
{
    if (g_xacv_ready) pthread_cond_signal(&g_xacv);
}

static void xa_cv_wait_ms_locked(int ms)
{
    if (!g_xacv_ready) {
        pthread_mutex_unlock(&g_xamu);
        usleep((useconds_t)ms * 1000u);
        pthread_mutex_lock(&g_xamu);
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_nsec += (long)ms * 1000000L;
    while (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&g_xacv, &g_xamu, &ts);
}
static uint64_t g_vt_xa2[20];
static uint64_t g_vt_master[24];
static uint64_t g_vt_submix[24];
static uint64_t g_vt_source[32];
static uint64_t g_vt_apo[16];
static uint64_t g_apo_obj;

static float read_sample(const xavoice_t *v, const xabuf_t *b, uint32_t frame, int ch)
{
    int nc = v->channels > 0 ? v->channels : 1;
    if (ch >= nc) ch = nc - 1;
    if (v->is_float && v->bits_per_sample == 32) {
        size_t off = ((size_t)frame * (size_t)nc + (size_t)ch) * 4;
        if (off + 4 > b->bytes) return 0.0f;
        float s; memcpy(&s, b->data + off, 4); return s;
    }
    if (v->bits_per_sample == 16) {
        size_t off = ((size_t)frame * (size_t)nc + (size_t)ch) * 2;
        if (off + 2 > b->bytes) return 0.0f;
        int16_t s; memcpy(&s, b->data + off, 2); return (float)s * (1.0f / 32768.0f);
    }
    if (v->bits_per_sample == 8) {
        size_t off = (size_t)frame * (size_t)nc + (size_t)ch;
        if (off >= b->bytes) return 0.0f;
        return ((float)b->data[off] - 128.0f) * (1.0f / 128.0f);
    }
    return 0.0f;
}

static uint32_t voice_avail_out_frames(const xavoice_t *v)
{
    int bps = (v->bits_per_sample / 8) * (v->channels > 0 ? v->channels : 1);
    if (bps <= 0 || v->qn <= 0) return 0;
    double step = ((double)(v->sample_rate > 0 ? v->sample_rate : XA_RATE) * (double)v->freq_ratio) / (double)XA_RATE;
    if (step < 0.01) step = 0.01;
    if (step > 16.0) step = 16.0;
    double in_frames = 0.0;
    for (int k = 0; k < v->qn; k++) {
        const xabuf_t *b = &v->q[(v->qh + k) % XA_MAX_BUFS];
        if (!b->data) continue;
        uint32_t total = b->bytes / (uint32_t)bps;
        uint32_t end = (b->play_len && b->play_begin + b->play_len <= total)
                       ? (b->play_begin + b->play_len) : total;
        double start = (k == 0) ? v->cur_pos : (double)b->play_begin;
        if (end > start) in_frames += (double)end - start;
        if ((k == 0 ? v->loops_left : b->loop_count) > 0) return 65536u;
    }
    if (in_frames <= 0.0) return 0;
    double out = in_frames / step;
    return out > 65536.0 ? 65536u : (uint32_t)out;
}

static int xa_voice_cb_alive(uint64_t cb)
{
    int ok = 0;
    pthread_mutex_lock(&g_xamu);
    for (int vi = 0; vi < XA_MAX_VOICES; vi++)
        if (g_voices[vi].used && g_voices[vi].callback == cb) { ok = 1; break; }
    pthread_mutex_unlock(&g_xamu);
    return ok;
}
static int xa_eng_cb_alive(uint64_t cb)
{
    int ok = 0;
    pthread_mutex_lock(&g_xamu);
    for (int ei = 0; ei < g_eng_cb_n; ei++)
        if (g_eng_cbs[ei] == cb) { ok = 1; break; }
    pthread_mutex_unlock(&g_xamu);
    return ok;
}
static void xa_fire_pass_end(CPU *cb_cpu, uint64_t *pass_eng, int n_eng, uint64_t *pass_vcb, int n_pv)
{
    if (!cb_cpu) return;
    for (int pi = 0; pi < n_pv; pi++) {
        if (!xa_voice_cb_alive(pass_vcb[pi])) continue;
        uint64_t vt = rd64(pass_vcb[pi]);
        uint64_t fn = (vt > 0x10000) ? rd64(vt + 1 * 8) : 0; /* OnVoiceProcessingPassEnd */
        if (fn > 0x10000) w64_call(cb_cpu, fn, 1, pass_vcb[pi]);
    }
    for (int ei = 0; ei < n_eng; ei++) {
        if (!xa_eng_cb_alive(pass_eng[ei])) continue;
        uint64_t vt = rd64(pass_eng[ei]);
        uint64_t fn = (vt > 0x10000) ? rd64(vt + 1 * 8) : 0; /* OnProcessingPassEnd */
        if (fn > 0x10000) w64_call(cb_cpu, fn, 1, pass_eng[ei]);
    }
}

static void *xa_mixer_thread(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -16);
    int sink_ok = w64_audio_sink_open(XA_RATE, 2) == 0;
    int dev_frames = (sink_ok && w64_audio_sink_dev_frames) ? w64_audio_sink_dev_frames() : 1024;
    if (dev_frames < 256) dev_frames = 256;
    const int N = 256;          /* 5.33 ms — exact divisor of 512/1024/2048 */
    /* Keep at least 3x device pull size queued so back-to-back AAudio/SDL3 device pulls
     * never drain g_astream below dev_frames (which causes SDL3 to zero-pad partial buffers). */
    int target_q = dev_frames * 3;
    if (target_q < 4096) target_q = 4096;
    const int LOW_Q = dev_frames + 1024;
    w64_log("[xaudio2] mixer thread started (%d Hz stereo, sink %s, dev_frames %d, target_q %d)",
            XA_RATE, sink_ok ? "SDL3" : "null", dev_frames, target_q);
    float mix[256 * 2];
    float peak = 0.0f;
    unsigned long stat_frames = 0, stat_cbs = 0, stat_waits = 0, stat_underruns = 0, stat_qlow = 0;
    int stat_q_min = 999999, stat_q_max = 0;
    struct timespec last_log;
    clock_gettime(CLOCK_MONOTONIC, &last_log);
    CPU *cb_cpu = NULL;
    struct { uint64_t cb, ctx; } done_cbs[64];
    uint64_t pass_eng[XA_MAX_ENG_CBS];
    uint64_t pass_vcb[XA_MAX_VOICES];
    uint32_t pass_vreq[XA_MAX_VOICES];
    int was_active = 0;

    for (;;) {
        int queued = sink_ok ? w64_audio_sink_queued() : 0;
        if (queued < stat_q_min) stat_q_min = queued;
        if (queued > stat_q_max) stat_q_max = queued;
        if (was_active && queued < dev_frames) stat_qlow++;
        if (sink_ok && queued >= target_q) {
            usleep(2000);
            goto maybe_log;
        }

        int ndone = 0;
        int nframes = N;
        int n_eng = 0, n_pv = 0;
        pthread_mutex_lock(&g_xamu);
        if (g_xa2.running) {
            for (int ei = 0; ei < g_eng_cb_n && n_eng < XA_MAX_ENG_CBS; ei++)
                if (g_eng_cbs[ei] > 0x10000) pass_eng[n_eng++] = g_eng_cbs[ei];
            for (int vi = 0; vi < XA_MAX_VOICES; vi++) {
                const xavoice_t *v = &g_voices[vi];
                if (!v->used || v->kind != 1 || !v->playing || v->callback <= 0x10000) continue;
                int bps = (v->bits_per_sample / 8) * (v->channels > 0 ? v->channels : 1);
                if (bps <= 0) bps = 4;
                pass_vcb[n_pv] = v->callback;
                pass_vreq[n_pv] = (uint32_t)(N * bps);
                n_pv++;
            }
        }
        pthread_mutex_unlock(&g_xamu);

        /* Fire XAudio2 processing pass start callbacks outside the mutex so Wwise/FMOD can
         * submit source buffers synchronously on each audio quantum without deadlocking. */
        if (n_eng > 0 || n_pv > 0) {
            if (!cb_cpu) {
                cb_cpu = calloc(1, sizeof(CPU));
                if (cb_cpu) w64_thread_attach(cb_cpu);
            }
            if (cb_cpu) {
                for (int ei = 0; ei < n_eng; ei++) {
                    uint64_t vt = rd64(pass_eng[ei]);
                    uint64_t fn = (vt > 0x10000) ? rd64(vt + 0 * 8) : 0; /* OnProcessingPassStart */
                    if (fn > 0x10000) w64_call(cb_cpu, fn, 1, pass_eng[ei]);
                }
                for (int pi = 0; pi < n_pv; pi++) {
                    if (!xa_voice_cb_alive(pass_vcb[pi])) continue;
                    uint64_t vt = rd64(pass_vcb[pi]);
                    uint64_t fn = (vt > 0x10000) ? rd64(vt + 0 * 8) : 0; /* OnVoiceProcessingPassStart */
                    if (fn > 0x10000) w64_call(cb_cpu, fn, 2, pass_vcb[pi], (uint64_t)pass_vreq[pi]);
                }
            }
        }

        pthread_mutex_lock(&g_xamu);

        int active_voices = 0, data_voices = 0, starved_cb = 0;
        uint32_t single_avail = 0;
        if (g_xa2.running) {
            for (int vi = 0; vi < XA_MAX_VOICES; vi++) {
                const xavoice_t *v = &g_voices[vi];
                if (!v->used || v->kind != 1 || !v->playing) continue;
                active_voices++;
                if (v->qn > 0) {
                    data_voices++;
                    uint32_t av = voice_avail_out_frames(v);
                    single_avail = av;
                    if (v->callback && av < (uint32_t)N) starved_cb = 1;
                } else if (v->callback) {
                    starved_cb = 1;
                }
            }
        }

        if (data_voices == 0) {
            /* Never inject artificial silence blocks into SDL3 when no voice has queued data. */
            if (was_active && active_voices > 0 && sink_ok && queued == 0)
                stat_underruns++;
            xa_cv_wait_ms_locked((n_eng > 0 || n_pv > 0) ? 5 : 10);
            pthread_mutex_unlock(&g_xamu);
            if (n_eng > 0 || n_pv > 0) xa_fire_pass_end(cb_cpu, pass_eng, n_eng, pass_vcb, n_pv);
            goto maybe_log;
        }

        if (starved_cb && sink_ok && queued >= LOW_Q) {
            /* Wait briefly for UE5's AudioMixerRenderThread to submit the next buffer
             * rather than draining dry and introducing silence gaps. */
            stat_waits++;
            xa_cv_wait_ms_locked(3);
            pthread_mutex_unlock(&g_xamu);
            continue;
        }

        if (data_voices == 1 && single_avail > 0 && single_avail < (uint32_t)N) {
            /* Emit exact remaining frames instead of zero-padding the tail of the block. */
            nframes = (int)single_avail;
        }

        was_active = 1;
        memset(mix, 0, (size_t)nframes * 2 * sizeof(float));

        for (int vi = 0; vi < XA_MAX_VOICES; vi++) {
            xavoice_t *v = &g_voices[vi];
            if (!v->used || v->kind != 1 || !v->playing || v->qn == 0) continue;
            int bps = (v->bits_per_sample / 8) * (v->channels > 0 ? v->channels : 1);
            if (bps <= 0) continue;
            double step = ((double)(v->sample_rate > 0 ? v->sample_rate : XA_RATE) * (double)v->freq_ratio) / (double)XA_RATE;
            if (step < 0.01) step = 0.01;
            if (step > 16.0) step = 16.0;
            float gl = v->volume * v->gain_l, gr = v->volume * v->gain_r;
            int i = 0, guard = 0;
            while (i < nframes && v->qn > 0 && guard++ < nframes + XA_MAX_BUFS * 2) {
                xabuf_t *b = &v->q[v->qh];
                uint32_t total = b->bytes / (uint32_t)bps;
                uint32_t end = (b->play_len && b->play_begin + b->play_len <= total)
                               ? (b->play_begin + b->play_len) : total;
                uint32_t fi = (uint32_t)v->cur_pos;
                if (fi >= end || !b->data) {
                    if (v->loops_left > 0 && b->data && end > b->loop_begin) {
                        if (v->loops_left < 255) v->loops_left--;
                        v->cur_pos = (double)b->loop_begin;
                        continue;
                    }
                    if (v->callback && ndone < 64) {
                        done_cbs[ndone].cb = v->callback;
                        done_cbs[ndone].ctx = b->context;
                        ndone++;
                    }
                    v->qh = (v->qh + 1) % XA_MAX_BUFS;
                    v->qn--;
                    v->cur_pos = v->qn > 0 ? (double)v->q[v->qh].play_begin : 0.0;
                    v->loops_left = v->qn > 0 ? v->q[v->qh].loop_count : 0;
                    continue;
                }
                float sl = read_sample(v, b, fi, 0);
                float sr = v->channels >= 2 ? read_sample(v, b, fi, 1) : sl;
                mix[i * 2 + 0] += sl * gl;
                mix[i * 2 + 1] += sr * gr;
                v->cur_pos += step;
                v->samples_played++;
                i++;
            }
            /* Retire any buffer completed on the exact last frame immediately so OnBufferEnd
             * wakes the producer thread without waiting for the next mix quantum. */
            while (v->qn > 0) {
                xabuf_t *b = &v->q[v->qh];
                uint32_t total = b->bytes / (uint32_t)bps;
                uint32_t end = (b->play_len && b->play_begin + b->play_len <= total)
                               ? (b->play_begin + b->play_len) : total;
                if ((uint32_t)v->cur_pos < end && b->data) break;
                if (v->loops_left > 0 && b->data && end > b->loop_begin) {
                    if (v->loops_left < 255) v->loops_left--;
                    v->cur_pos = (double)b->loop_begin;
                    break;
                }
                if (v->callback && ndone < 64) {
                    done_cbs[ndone].cb = v->callback;
                    done_cbs[ndone].ctx = b->context;
                    ndone++;
                }
                v->qh = (v->qh + 1) % XA_MAX_BUFS;
                v->qn--;
                v->cur_pos = v->qn > 0 ? (double)v->q[v->qh].play_begin : 0.0;
                v->loops_left = v->qn > 0 ? v->q[v->qh].loop_count : 0;
            }
        }
        pthread_mutex_unlock(&g_xamu);

        for (int i = 0; i < nframes * 2; i++) {
            float x = mix[i];
            if (x > 1.0f) x = 1.0f; else if (x < -1.0f) x = -1.0f;
            float ax = x < 0 ? -x : x;
            if (ax > peak) peak = ax;
            mix[i] = x;
        }
        if (sink_ok) w64_audio_sink_write(mix, nframes);
        else usleep((useconds_t)((nframes * 1000000ULL) / XA_RATE));
        stat_frames += (unsigned long)nframes;

        if (ndone > 0) {
            if (!cb_cpu) {
                cb_cpu = calloc(1, sizeof(CPU));
                if (cb_cpu) w64_thread_attach(cb_cpu);
            }
            if (cb_cpu) {
                for (int ci = 0; ci < ndone; ci++) {
                    uint64_t vt = rd64(done_cbs[ci].cb);
                    uint64_t fn = vt ? rd64(vt + 4 * 8) : 0; /* IXAudio2VoiceCallback::OnBufferEnd */
                    if (fn) w64_call(cb_cpu, fn, 2, done_cbs[ci].cb, done_cbs[ci].ctx);
                }
            }
            stat_cbs += (unsigned long)ndone;
        }
        if (n_eng > 0 || n_pv > 0) xa_fire_pass_end(cb_cpu, pass_eng, n_eng, pass_vcb, n_pv);

    maybe_log:;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double dt = (double)(now.tv_sec - last_log.tv_sec) + (double)(now.tv_nsec - last_log.tv_nsec) * 1e-9;
        if (dt >= 10.0) {
            w64_log("[xaudio2] last %.1fs: peak %.3f frames %lu (%.1fkHz) cbs %lu q %d..%d qlow %lu underruns %lu",
                    dt, peak, stat_frames, dt > 0 ? (double)stat_frames / (dt * 1000.0) : 0.0,
                    stat_cbs, stat_q_min, stat_q_max, stat_qlow, stat_underruns);
            last_log = now;
            peak = 0.0f;
            stat_frames = stat_cbs = stat_waits = stat_underruns = stat_qlow = 0;
            stat_q_min = 999999; stat_q_max = 0;
        }
    }
    return NULL;
}

static void xa_start_mixer(void)
{
    pthread_mutex_lock(&g_xamu);
    xa_cv_init();
    if (g_mixer_started) {
        pthread_mutex_unlock(&g_xamu);
        return;
    }
    g_mixer_started = 1;
    pthread_mutex_unlock(&g_xamu);
    pthread_t th;
    if (pthread_create(&th, NULL, xa_mixer_thread, NULL) == 0) pthread_detach(th);
}

/* ---- IXAudio2Voice common methods (0..18) ---- */
static void xv_GetVoiceDetails_(CPU *c)
{
    xavoice_t *v = AP(0);
    /* XAudio2.9 XAUDIO2_VOICE_DETAILS: CreationFlags +0, ActiveFlags +4, InputChannels +8, InputSampleRate +12 */
    if (A(1)) {
        wr32(A(1) + 0, 0);
        wr32(A(1) + 4, 0);
        wr32(A(1) + 8, (uint32_t)(v && v->channels ? v->channels : 2));
        wr32(A(1) + 12, (uint32_t)(v && v->sample_rate ? v->sample_rate : XA_RATE));
    }
    RETV();
}
static void xv_ok_(CPU *c) { RET(0); }
static void xv_void_(CPU *c) { RETV(); }
static void xv_SetVolume_(CPU *c)
{
    xavoice_t *v = AP(0);
    if (v) v->volume = AF(1);
    RET(0);
}
static void xv_GetVolume_(CPU *c)
{
    xavoice_t *v = AP(0);
    if (A(1)) { float vol = v ? v->volume : 1.0f; memcpy(AP(1), &vol, 4); }
    RETV();
}
static void xv_SetChannelVolumes_(CPU *c)
{
    xavoice_t *v = AP(0);
    uint32_t n = AU(1);
    const float *vols = AP(2);
    if (v && vols && n >= 1) {
        v->gain_l = vols[0];
        v->gain_r = n >= 2 ? vols[1] : vols[0];
    }
    RET(0);
}
static void xv_SetOutputMatrix_(CPU *c)
{
    /* (this, pDestVoice, SrcCh, DstCh, const float* pLevelMatrix, OperationSet) */
    xavoice_t *v = AP(0);
    uint32_t src = AU(2), dst = AU(3);
    const float *m = AP(4);
    if (v && m && src >= 1 && dst >= 1) {
        float l = 0.0f, r = 0.0f;
        for (uint32_t s = 0; s < src; s++) {
            l += m[0 * src + s];
            r += (dst >= 2) ? m[1 * src + s] : m[0 * src + s];
        }
        if (src > 1) { l /= (float)src; r /= (float)src; }
        v->gain_l = l; v->gain_r = r;
    }
    RET(0);
}
static void xv_DestroyVoice_(CPU *c)
{
    xavoice_t *v = AP(0);
    pthread_mutex_lock(&g_xamu);
    if (v) { v->playing = 0; v->qn = 0; v->used = 0; }
    pthread_mutex_unlock(&g_xamu);
    RETV();
}

/* ---- IXAudio2SourceVoice methods (19..28) ---- */
static void xsv_Start_(CPU *c) { xavoice_t *v = AP(0); pthread_mutex_lock(&g_xamu); if (v) { v->playing = 1; xa_cv_signal_locked(); } pthread_mutex_unlock(&g_xamu); RET(0); }
static void xsv_Stop_(CPU *c) { xavoice_t *v = AP(0); pthread_mutex_lock(&g_xamu); if (v) v->playing = 0; pthread_mutex_unlock(&g_xamu); RET(0); }
static void xsv_SubmitSourceBuffer_(CPU *c)
{
    xavoice_t *v = AP(0);
    uint64_t bp = A(1);
    if (!v || !bp) RET(0x80070057u);
    /* XAUDIO2_BUFFER (Win64, #pragma pack(1)): Flags 0, AudioBytes 4, pAudioData 8, PlayBegin 16, PlayLength 20, LoopBegin 24, LoopLength 28, LoopCount 32, pContext 36 */
    pthread_mutex_lock(&g_xamu);
    if (v->qn < XA_MAX_BUFS) {
        int idx = (v->qh + v->qn) % XA_MAX_BUFS;
        xabuf_t *b = &v->q[idx];
        b->flags = rd32(bp + 0);
        b->bytes = rd32(bp + 4);
        b->data = (const uint8_t *)(uintptr_t)rd64(bp + 8);
        b->play_begin = rd32(bp + 16);
        b->play_len = rd32(bp + 20);
        b->loop_begin = rd32(bp + 24);
        b->loop_len = rd32(bp + 28);
        b->loop_count = rd32(bp + 32);
        b->context = rd64(bp + 36);
        if (v->qn == 0) { v->cur_pos = (double)b->play_begin; v->loops_left = b->loop_count; }
        v->qn++;
        xa_cv_signal_locked();
    } else {
        static int ovf_log = 0;
        if (ovf_log++ < 8) w64_log("[xaudio2] SubmitSourceBuffer overflow (qn=%d)", v->qn);
    }
    pthread_mutex_unlock(&g_xamu);
    RET(0);
}
static void xsv_FlushSourceBuffers_(CPU *c)
{
    xavoice_t *v = AP(0);
    pthread_mutex_lock(&g_xamu);
    if (v) { v->qn = 0; v->qh = 0; v->cur_pos = 0; v->loops_left = 0; }
    pthread_mutex_unlock(&g_xamu);
    RET(0);
}
static void xsv_ExitLoop_(CPU *c)
{
    xavoice_t *v = AP(0);
    pthread_mutex_lock(&g_xamu);
    if (v) v->loops_left = 0;
    pthread_mutex_unlock(&g_xamu);
    RET(0);
}
static void xsv_GetState_(CPU *c)
{
    xavoice_t *v = AP(0);
    uint64_t out = A(1);
    /* XAUDIO2_VOICE_STATE (Win64, #pragma pack(1)): pCurrentBufferContext 0, BuffersQueued 8, SamplesPlayed 12 */
    if (out) {
        pthread_mutex_lock(&g_xamu);
        wr64(out + 0, (v && v->qn > 0) ? v->q[v->qh].context : 0);
        wr32(out + 8, (uint32_t)(v ? v->qn : 0));
        wr64(out + 12, v ? v->samples_played : 0);
        pthread_mutex_unlock(&g_xamu);
    }
    RETV();
}
static void xsv_SetFrequencyRatio_(CPU *c) { xavoice_t *v = AP(0); if (v) v->freq_ratio = AF(1); RET(0); }
static void xsv_GetFrequencyRatio_(CPU *c) { xavoice_t *v = AP(0); if (A(1)) { float r = v ? v->freq_ratio : 1.0f; memcpy(AP(1), &r, 4); } RETV(); }
static void xsv_SetSourceSampleRate_(CPU *c) { xavoice_t *v = AP(0); if (v) v->sample_rate = (int)AU(1); RET(0); }

/* ---- IXAudio2 (2.7) methods ---- */
static void xa2_QI_(CPU *c) { wr64(A(2), A(0)); RET(0); }
static void xa2_AddRef_(CPU *c) { RET(++g_xa2.ref); }
static void xa2_Release_(CPU *c) { RET(g_xa2.ref > 1 ? --g_xa2.ref : 1); }
static void xa2_GetDeviceCount_(CPU *c) { if (A(1)) wr32(A(1), 1); RET(0); }
static void xa2_GetDeviceDetails_(CPU *c)
{
    /* XAUDIO2_DEVICE_DETAILS (Win64, 1080 bytes):
     *   0: WCHAR DeviceID[256] (512 bytes)
     * 512: WCHAR DisplayName[256] (512 bytes)
     * 1024: XAUDIO2_DEVICE_ROLE Role (4 bytes = 0xF GlobalDefault)
     * 1028: WAVEFORMATEXTENSIBLE OutputFormat (40 bytes) */
    uint8_t *d = AP(2);
    if (!d) RET(0x80070057u);
    memset(d, 0, 1080);
    utf8_to_w16("default", (uint16_t *)(d + 0), 256);
    utf8_to_w16("Android Audio", (uint16_t *)(d + 512), 256);
    uint32_t role = 0xFu; memcpy(d + 1024, &role, 4);
    uint16_t fmt = 0xFFFEu, ch = 2, align = 4, bits = 16, cb = 22, vbits = 16;
    uint32_t rate = XA_RATE, avg = XA_RATE * 4, cmask = 3; /* KSAUDIO_SPEAKER_STEREO */
    memcpy(d + 1028 + 0, &fmt, 2);
    memcpy(d + 1028 + 2, &ch, 2);
    memcpy(d + 1028 + 4, &rate, 4);
    memcpy(d + 1028 + 8, &avg, 4);
    memcpy(d + 1028 + 12, &align, 2);
    memcpy(d + 1028 + 14, &bits, 2);
    memcpy(d + 1028 + 16, &cb, 2);
    memcpy(d + 1028 + 18, &vbits, 2);
    memcpy(d + 1028 + 20, &cmask, 4);
    static const uint8_t pcm_guid[16] = { 1,0,0,0, 0,0, 0x10,0, 0x80,0, 0,0xAA,0,0x38,0x9B,0x71 };
    memcpy(d + 1028 + 24, pcm_guid, 16);
    RET(0);
}
static void xa2_Initialize_(CPU *c)
{
    g_xa2.running = 1;
    xa_start_mixer();
    w64_log("[xaudio2] IXAudio2::Initialize");
    RET(0);
}
static xavoice_t *alloc_voice(int kind, uint64_t *vt)
{
    pthread_mutex_lock(&g_xamu);
    for (int i = 0; i < XA_MAX_VOICES; i++) {
        if (!g_voices[i].used) {
            xavoice_t *v = &g_voices[i];
            memset(v, 0, sizeof *v);
            v->vptr = (uint64_t)(uintptr_t)vt;
            v->used = 1; v->kind = kind;
            v->channels = 2; v->sample_rate = XA_RATE; v->bits_per_sample = 16;
            v->volume = 1.0f; v->freq_ratio = 1.0f; v->gain_l = 1.0f; v->gain_r = 1.0f;
            pthread_mutex_unlock(&g_xamu);
            return v;
        }
    }
    pthread_mutex_unlock(&g_xamu);
    return NULL;
}
static void xa2_CreateSourceVoice_(CPU *c)
{
    uint64_t pp = A(1), wfx = A(2);
    xavoice_t *v = alloc_voice(1, g_vt_source);
    if (!v) RET(0x8007000Eu);
    if (wfx) {
        uint16_t tag = rd16(wfx + 0);
        v->channels = rd16(wfx + 2);
        v->sample_rate = (int)rd32(wfx + 4);
        v->bits_per_sample = rd16(wfx + 14);
        v->is_float = (tag == 3) || (tag == 0xFFFE && rd32(wfx + 24) == 3);
    }
    v->callback = A(5);
    static int sv_log = 0;
    if (sv_log++ < 8)
        w64_log("[xaudio2] CreateSourceVoice %d ch %d Hz %d-bit %s cb=%#llx",
                v->channels, v->sample_rate, v->bits_per_sample, v->is_float ? "float" : "pcm",
                (unsigned long long)v->callback);
    wr64(pp, (uint64_t)(uintptr_t)v);
    RET(0);
}
static void xa2_CreateSubmixVoice_(CPU *c)
{
    xavoice_t *v = alloc_voice(2, g_vt_submix);
    if (!v) RET(0x8007000Eu);
    v->channels = (int)AU(2);
    v->sample_rate = (int)AU(3);
    wr64(A(1), (uint64_t)(uintptr_t)v);
    RET(0);
}
static void xa2_CreateMasteringVoice_(CPU *c)
{
    xavoice_t *v = alloc_voice(3, g_vt_master);
    if (!v) RET(0x8007000Eu);
    v->channels = AU(2) ? (int)AU(2) : 2;
    v->sample_rate = AU(3) ? (int)AU(3) : XA_RATE;
    wr64(A(1), (uint64_t)(uintptr_t)v);
    w64_log("[xaudio2] CreateMasteringVoice (%d ch, %d Hz)", v->channels, v->sample_rate);
    RET(0);
}
static uint64_t g_vt_xa2_9[16];
static uint64_t g_vt_master_9[20];
static struct { uint64_t vptr; int ref; int running; } g_xa2_9;
static void xm_GetChannelMask_(CPU *c) { if (A(1)) wr32(A(1), 0x3 /* SPEAKER_STEREO */); RET(0); }
static void xa2_CreateMasteringVoice9_(CPU *c)
{
    xavoice_t *v = alloc_voice(3, g_vt_master_9);
    if (!v) RET(0x8007000Eu);
    v->channels = AU(2) ? (int)AU(2) : 2;
    v->sample_rate = AU(3) ? (int)AU(3) : XA_RATE;
    wr64(A(1), (uint64_t)(uintptr_t)v);
    g_xa2.running = 1;
    xa_start_mixer();
    w64_log("[xaudio2.9] CreateMasteringVoice (%d ch, %d Hz)", v->channels, v->sample_rate);
    RET(0);
}
static void xa2_RegisterForCallbacks_(CPU *c)
{
    uint64_t cb = A(1);
    if (cb > 0x10000) {
        pthread_mutex_lock(&g_xamu);
        int found = 0;
        for (int i = 0; i < g_eng_cb_n; i++) if (g_eng_cbs[i] == cb) { found = 1; break; }
        if (!found && g_eng_cb_n < XA_MAX_ENG_CBS) g_eng_cbs[g_eng_cb_n++] = cb;
        xa_cv_signal_locked();
        pthread_mutex_unlock(&g_xamu);
    }
    RET(0);
}
static void xa2_UnregisterForCallbacks_(CPU *c)
{
    uint64_t cb = A(1);
    pthread_mutex_lock(&g_xamu);
    for (int i = 0; i < g_eng_cb_n; i++) {
        if (g_eng_cbs[i] == cb) {
            g_eng_cbs[i] = g_eng_cbs[--g_eng_cb_n];
            break;
        }
    }
    pthread_mutex_unlock(&g_xamu);
    RETV();
}
static void xa2_StartEngine_(CPU *c) { pthread_mutex_lock(&g_xamu); g_xa2.running = 1; xa_cv_signal_locked(); pthread_mutex_unlock(&g_xamu); xa_start_mixer(); RET(0); }
static void xa2_StopEngine_(CPU *c) { g_xa2.running = 0; RETV(); }
static void xa2_GetPerformanceData_(CPU *c) { if (A(1)) memset(AP(1), 0, 64); RETV(); }

static void xa2_init_vtables(void)
{
    static int done;
    if (done) return;
    done = 1;
    g_vt_xa2[0] = w64_hostfn("IXAudio2::QI", xa2_QI_);
    g_vt_xa2[1] = w64_hostfn("IXAudio2::AddRef", xa2_AddRef_);
    g_vt_xa2[2] = w64_hostfn("IXAudio2::Release", xa2_Release_);
    g_vt_xa2[3] = w64_hostfn("IXAudio2::GetDeviceCount", xa2_GetDeviceCount_);
    g_vt_xa2[4] = w64_hostfn("IXAudio2::GetDeviceDetails", xa2_GetDeviceDetails_);
    g_vt_xa2[5] = w64_hostfn("IXAudio2::Initialize", xa2_Initialize_);
    g_vt_xa2[6] = w64_hostfn("IXAudio2::RegisterForCallbacks", xa2_RegisterForCallbacks_);
    g_vt_xa2[7] = w64_hostfn("IXAudio2::UnregisterForCallbacks", xa2_UnregisterForCallbacks_);
    g_vt_xa2[8] = w64_hostfn("IXAudio2::CreateSourceVoice", xa2_CreateSourceVoice_);
    g_vt_xa2[9] = w64_hostfn("IXAudio2::CreateSubmixVoice", xa2_CreateSubmixVoice_);
    g_vt_xa2[10] = w64_hostfn("IXAudio2::CreateMasteringVoice", xa2_CreateMasteringVoice_);
    g_vt_xa2[11] = w64_hostfn("IXAudio2::StartEngine", xa2_StartEngine_);
    g_vt_xa2[12] = w64_hostfn("IXAudio2::StopEngine", xa2_StopEngine_);
    g_vt_xa2[13] = w64_hostfn("IXAudio2::CommitChanges", xv_ok_);
    g_vt_xa2[14] = w64_hostfn("IXAudio2::GetPerformanceData", xa2_GetPerformanceData_);
    g_vt_xa2[15] = w64_hostfn("IXAudio2::SetDebugConfiguration", xv_void_);

    g_vt_xa2_9[0] = w64_hostfn("IXAudio2_9::QI", xa2_QI_);
    g_vt_xa2_9[1] = w64_hostfn("IXAudio2_9::AddRef", xa2_AddRef_);
    g_vt_xa2_9[2] = w64_hostfn("IXAudio2_9::Release", xa2_Release_);
    g_vt_xa2_9[3] = w64_hostfn("IXAudio2_9::RegisterForCallbacks", xa2_RegisterForCallbacks_);
    g_vt_xa2_9[4] = w64_hostfn("IXAudio2_9::UnregisterForCallbacks", xa2_UnregisterForCallbacks_);
    g_vt_xa2_9[5] = w64_hostfn("IXAudio2_9::CreateSourceVoice", xa2_CreateSourceVoice_);
    g_vt_xa2_9[6] = w64_hostfn("IXAudio2_9::CreateSubmixVoice", xa2_CreateSubmixVoice_);
    g_vt_xa2_9[7] = w64_hostfn("IXAudio2_9::CreateMasteringVoice", xa2_CreateMasteringVoice9_);
    g_vt_xa2_9[8] = w64_hostfn("IXAudio2_9::StartEngine", xa2_StartEngine_);
    g_vt_xa2_9[9] = w64_hostfn("IXAudio2_9::StopEngine", xa2_StopEngine_);
    g_vt_xa2_9[10] = w64_hostfn("IXAudio2_9::CommitChanges", xv_ok_);
    g_vt_xa2_9[11] = w64_hostfn("IXAudio2_9::GetPerformanceData", xa2_GetPerformanceData_);
    g_vt_xa2_9[12] = w64_hostfn("IXAudio2_9::SetDebugConfiguration", xv_void_);

    uint64_t base[19] = {
        w64_hostfn("IXAVoice::GetVoiceDetails", xv_GetVoiceDetails_),
        w64_hostfn("IXAVoice::SetOutputVoices", xv_ok_),
        w64_hostfn("IXAVoice::SetEffectChain", xv_ok_),
        w64_hostfn("IXAVoice::EnableEffect", xv_ok_),
        w64_hostfn("IXAVoice::DisableEffect", xv_ok_),
        w64_hostfn("IXAVoice::GetEffectState", xv_void_),
        w64_hostfn("IXAVoice::SetEffectParameters", xv_ok_),
        w64_hostfn("IXAVoice::GetEffectParameters", xv_ok_),
        w64_hostfn("IXAVoice::SetFilterParameters", xv_ok_),
        w64_hostfn("IXAVoice::GetFilterParameters", xv_void_),
        w64_hostfn("IXAVoice::SetOutputFilterParameters", xv_ok_),
        w64_hostfn("IXAVoice::GetOutputFilterParameters", xv_void_),
        w64_hostfn("IXAVoice::SetVolume", xv_SetVolume_),
        w64_hostfn("IXAVoice::GetVolume", xv_GetVolume_),
        w64_hostfn("IXAVoice::SetChannelVolumes", xv_SetChannelVolumes_),
        w64_hostfn("IXAVoice::GetChannelVolumes", xv_void_),
        w64_hostfn("IXAVoice::SetOutputMatrix", xv_SetOutputMatrix_),
        w64_hostfn("IXAVoice::GetOutputMatrix", xv_void_),
        w64_hostfn("IXAVoice::DestroyVoice", xv_DestroyVoice_),
    };
    memcpy(g_vt_master, base, sizeof base);
    memcpy(g_vt_master_9, base, sizeof base);
    g_vt_master_9[19] = w64_hostfn("IXAMaster::GetChannelMask", xm_GetChannelMask_);
    memcpy(g_vt_submix, base, sizeof base);
    memcpy(g_vt_source, base, sizeof base);
    g_vt_source[19] = w64_hostfn("IXASource::Start", xsv_Start_);
    g_vt_source[20] = w64_hostfn("IXASource::Stop", xsv_Stop_);
    g_vt_source[21] = w64_hostfn("IXASource::SubmitSourceBuffer", xsv_SubmitSourceBuffer_);
    g_vt_source[22] = w64_hostfn("IXASource::FlushSourceBuffers", xsv_FlushSourceBuffers_);
    g_vt_source[23] = w64_hostfn("IXASource::Discontinuity", xv_ok_);
    g_vt_source[24] = w64_hostfn("IXASource::ExitLoop", xsv_ExitLoop_);
    g_vt_source[25] = w64_hostfn("IXASource::GetState", xsv_GetState_);
    g_vt_source[26] = w64_hostfn("IXASource::SetFrequencyRatio", xsv_SetFrequencyRatio_);
    g_vt_source[27] = w64_hostfn("IXASource::GetFrequencyRatio", xsv_GetFrequencyRatio_);
    g_vt_source[28] = w64_hostfn("IXASource::SetSourceSampleRate", xsv_SetSourceSampleRate_);

    for (int i = 0; i < 16; i++) g_vt_apo[i] = w64_hostfn("IXAPO::stub", xv_ok_);
    g_vt_apo[0] = w64_hostfn("IXAPO::QI", xa2_QI_);
    g_vt_apo[1] = w64_hostfn("IXAPO::AddRef", xa2_AddRef_);
    g_vt_apo[2] = w64_hostfn("IXAPO::Release", xa2_Release_);
    g_apo_obj = (uint64_t)(uintptr_t)g_vt_apo;
    g_xa2.vptr = (uint64_t)(uintptr_t)g_vt_xa2;
    g_xa2.ref = 1;
    g_xa2_9.vptr = (uint64_t)(uintptr_t)g_vt_xa2_9;
    g_xa2_9.ref = 1;
}

static void XAudio2Create_(CPU *c)
{
    xa2_init_vtables();
    g_xa2.running = 1;
    xa_start_mixer();
    if (A(0)) wr64(A(0), (uint64_t)(uintptr_t)&g_xa2_9);
    w64_log("[xaudio2.9] XAudio2Create -> %p", (void *)&g_xa2_9);
    RET(0);
}

/* Called from CoCreateInstance_ in wasapi.c */
uint64_t hat_xaudio2_create(const uint8_t *clsid, const uint8_t *iid)
{
    /* CLSID_XAudio2 (2.7): 5a508685-a254-4fba-9b82-9a24b00306af
     * CLSID_XAudio2_Debug: db05ea35-0329-4d4b-a53a-6dead03d3852
     * CLSID_AudioReverb:   6a93130e-1d53-41d1-a9cf-e758800bb179
     * CLSID_AudioVolumeMeter: cac1105f-619b-4d04-831a-44e1cbf12d57 */
    static const uint8_t clsid_xa2[16]  = { 0x85,0x86,0x50,0x5a, 0x54,0xa2, 0xba,0x4f, 0x9b,0x82, 0x9a,0x24,0xb0,0x03,0x06,0xaf };
    static const uint8_t clsid_xa2d[16] = { 0x35,0xea,0x05,0xdb, 0x29,0x03, 0x4b,0x4d, 0xa5,0x3a, 0x6d,0xea,0xd0,0x3d,0x38,0x52 };
    static const uint8_t iid_xa2[16]    = { 0x58,0x1f,0xcf,0x8b, 0xe7,0x9f, 0x83,0x45, 0x8a,0xc6, 0xe2,0xad,0xc4,0x65,0xc8,0xbb };
    static const uint8_t clsid_rev[16]  = { 0x0e,0x13,0x93,0x6a, 0x53,0x1d, 0xd1,0x41, 0xa9,0xcf, 0xe7,0x58,0x80,0x0b,0xb1,0x79 };
    static const uint8_t clsid_vm[16]   = { 0x5f,0x10,0xc1,0xca, 0x9b,0x61, 0x04,0x4d, 0x83,0x1a, 0x44,0xe1,0xcb,0xf1,0x2d,0x57 };
    xa2_init_vtables();
    if (!memcmp(clsid, clsid_xa2, 16) || !memcmp(clsid, clsid_xa2d, 16) || (iid && !memcmp(iid, iid_xa2, 16))) {
        w64_log("[xaudio2] CoCreateInstance(CLSID_XAudio2) -> %p", (void *)&g_xa2);
        return (uint64_t)(uintptr_t)&g_xa2;
    }
    if (!memcmp(clsid, clsid_rev, 16) || !memcmp(clsid, clsid_vm, 16)) {
        return (uint64_t)(uintptr_t)&g_apo_obj;
    }
    return 0;
}

/* ---- X3DAudio1_7.dll & XAPOFX1_5.dll ---- */
static void X3DAudioInitialize_(CPU *c)
{
    uint8_t *h = AP(2);
    if (h) { memset(h, 0, 20); uint32_t m = AU(0); memcpy(h, &m, 4); }
    RETV();
}
static void X3DAudioCalculate_(CPU *c)
{
    /* (Instance, pListener, pEmitter, Flags, pDSPSettings)
     * X3DAUDIO_LISTENER: OrientFront(0..11), OrientTop(12..23), Position(24..35)
     * X3DAUDIO_EMITTER:  pCone(0), OrientFront(8..19), OrientTop(20..31), Position(32..43), ... CurveDistanceScaler(88)
     * X3DAUDIO_DSP_SETTINGS (Win64): pMatrixCoefficients(0), pDelayTimes(8), SrcChannelCount(16), DstChannelCount(20), ... DopplerFactor(36), EmitterToListenerDistance(40) */
    const uint8_t *lis = AP(1), *em = AP(2);
    uint8_t *dsp = AP(4);
    if (!dsp) RETV();
    float *mat = (float *)(uintptr_t)rd64((uint64_t)(uintptr_t)dsp + 0);
    uint32_t src = rd32((uint64_t)(uintptr_t)dsp + 16);
    uint32_t dst = rd32((uint64_t)(uintptr_t)dsp + 20);
    float dist = 1.0f, pan = 0.0f, atten = 1.0f;
    if (lis && em) {
        float lf[3], lt[3], lp[3], ep[3];
        memcpy(lf, lis + 0, 12); memcpy(lt, lis + 12, 12); memcpy(lp, lis + 24, 12);
        memcpy(ep, em + 32, 12);
        float dx = ep[0] - lp[0], dy = ep[1] - lp[1], dz = ep[2] - lp[2];
        dist = sqrtf(dx*dx + dy*dy + dz*dz);
        float rx = lt[1]*lf[2] - lt[2]*lf[1], ry = lt[2]*lf[0] - lt[0]*lf[2], rz = lt[0]*lf[1] - lt[1]*lf[0];
        if (dist > 0.001f) pan = (dx*rx + dy*ry + dz*rz) / dist;
        if (pan < -1.0f) pan = -1.0f; if (pan > 1.0f) pan = 1.0f;
        float scale = 1.0f; memcpy(&scale, em + 88, 4);
        if (scale <= 0.0f) scale = 1.0f;
        atten = scale / (scale + dist);
    }
    if (mat && src > 0 && dst > 0) {
        float gl = atten * sqrtf(0.5f * (1.0f - pan));
        float gr = atten * sqrtf(0.5f * (1.0f + pan));
        for (uint32_t d = 0; d < dst; d++)
            for (uint32_t s = 0; s < src; s++)
                mat[d * src + s] = (dst == 1) ? atten : (d == 0 ? gl : (d == 1 ? gr : 0.0f));
    }
    float dop = 1.0f;
    memcpy(dsp + 36, &dop, 4);
    memcpy(dsp + 40, &dist, 4);
    RETV();
}
static void CreateFX_(CPU *c)
{
    xa2_init_vtables();
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)&g_apo_obj);
    RET(0);
}

static const w64_export_t xaudio2_exports[] = {
    { "XAudio2_9Redist.dll", "#1", XAudio2Create_ },
    { "XAudio2_9Redist.dll", "XAudio2Create", XAudio2Create_ },
    { "XAudio2_9Redist.dll", "XAudio2CreateWithVersionInfo", XAudio2Create_ },
    { "xaudio2_9.dll", "#1", XAudio2Create_ },
    { "xaudio2_9.dll", "XAudio2Create", XAudio2Create_ },
    { "X3DAudio1_7.dll", "X3DAudioInitialize", X3DAudioInitialize_ },
    { "X3DAudio1_7.dll", "X3DAudioCalculate", X3DAudioCalculate_ },
    { "XAPOFX1_5.dll", "CreateFX", CreateFX_ },
    { 0 }
};
__attribute__((constructor(102))) static void xaudio2_init(void) { w64_register(xaudio2_exports); }
