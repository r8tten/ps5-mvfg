/* loop_label_inline.inc (from loop_label_multi_3thread.inc) - the frame loop with 1 or 2 generated frames per real frame (2026-11-28, "40->120").
 * Staged as /tmp/loop_label.inc by setup.sh when G6_MULTIGEN=1; loop_label_paced.inc (item 15, the proven
 * 30->60 loop) stays the default. Same design as the paced loop (HANDOFF items 11-15), generalised:
 *  - before arming, module_start times the display's vblank on the game's handle (measure_refresh):
 *    ~120 Hz -> 2 generated per real (t = 1/3, 2/3) at a 40 fps base; ~60 Hz -> 1 (t = 1/2) at 30 fps.
 *    The hook's limiter period is (gens + 1) vblanks, so each real frame and each generated one is on
 *    screen for exactly one vblank: gen 1/3, gen 2/3, real (or gen 1/2, real). Never shorter than the frame the
 *    game is timed for (game_fps_read, 2026-12-01): as shipped that is 30 fps, and faster it ran too fast.
 *  - the SetFlip hook keeps the limiter + display back-pressure (VideoOut holding > gens + 1 of our flips)
 *    and replaces the game's flip with a colour flush + a "frame N rendered" label in its own DCB.
 *  - THE GATE (gens 2): the hook holds the game's NEXT frame (its DCB is submitted after the hook returns)
 *    until the worker has submitted the chain for the previous frame, so our chain runs on the GPU right
 *    after that frame instead of queueing ~20 ms behind the next one (the "chain ~22 ms" of items 12-15).
 *    Bounded (12 ms); 8 timeouts in a row turn it off for the session (counted).
 *  - the worker records the chain BEFORE the label arrives (Record touches no pixels), so after the label
 *    only the copy-in and the submit stand between the game's frame and our chain.
 *  - presentation: our 4 registered buffers in rotation; before writing one, wait until VideoOut shows
 *    neither it nor a queued flip of it (the per-buffer guard: its last flip must be older than the one on
 *    screen). 3 flips per frame need that; the paced loop's two fixed pairs only fit 2.
 *  - pause/stop restore the game's own flip rate (the period's vblanks - 1: 1 = 30 at 60 Hz, 2 = 40 at 120 Hz). */

#include <sys/stat.h>

#define FLIP_RING 16
struct label_slot
{
    uint64_t handle, buf, mode, arg;
    uint32_t label;
};
static label_slot g_lslots[FLIP_RING];
static volatile uint64_t g_worker_done = 0; /* the last seq the worker finished (worker writes) */
static volatile uint32_t *g_label = nullptr; /* GPU-written: seq of the latest fully rendered frame */
static uint64_t g_label_wait_ns = 0, g_label_timeouts = 0, g_real_flips = 0, g_real_only = 0;
static uint64_t g_label_fallbacks = 0;
static int32_t g_last_real_rc = 0;
static uint64_t g_arms = 1, g_pauses = 0, g_real_fallback_flips = 0;
/* diagnostic (final-1160 build 11): a trace of the pacing anomalies behind the dropped frames, with times, in
 * /data/ps5-fg-events.txt (at most 4000 lines a session; nothing is written while all is well) */
static uint64_t g_ev_n = 0, g_late_blocks = 0;
static uint64_t ev_ms(void) { return g_loop_start_tsc ? TSC_NS(g_loop_start_tsc, tsc()) / 1000000ull : 0; }
#define EV(...)                                                                                                        \
    do                                                                                                                 \
    {                                                                                                                  \
        if (g_ev_n < 4000)                                                                                             \
        {                                                                                                              \
            g_ev_n++;                                                                                                  \
            flog("/data/ps5-fg-events.txt", __VA_ARGS__);                                                              \
        }                                                                                                              \
    } while (0)

/* ---- display pacing (items 14-15) + the multi-generation settings ---- */
extern "C" int32_t sceVideoOutGetFlipStatus(int32_t handle, uint64_t status[16]);
extern "C" int32_t sceVideoOutWaitVblank(int32_t handle);
extern "C" uint64_t sceKernelGetTscFrequency(void);
#define VO_FLIP_QUEUE_FULL ((int32_t)0x80290012)
static uint64_t g_tsc_hz = 1596300119ull;       /* replaced by the kernel's figure */
static uint64_t g_period_ticks = 53210004ull;   /* the base frame period; measure_refresh sets it */
static uint64_t g_vblank_ticks = 26605002ull;   /* one vblank, measured */
static volatile uint32_t g_gens = 1;            /* generated frames per real frame: 1 or 2 */
static int32_t g_refresh_rc = -99;              /* sceVideoOutWaitVblank's rc during the measurement */
static uint64_t g_bp_waits = 0, g_bp_wait_ns = 0;        /* hook back-pressure */
static uint64_t g_guard_waits = 0, g_guard_timeouts = 0; /* worker per-buffer guard */
static uint64_t g_flip_retries = 0;
static int64_t g_pending_max = 0;
/* the gate */
static volatile uint64_t g_chain_gate = 0; /* the last seq whose chain is submitted (or that has none) */
/* off by default since run fg120-run2: with the GPU saturated it never opened in time (40 waits, 40 timeouts)
 * and only cost the game 12 ms per try; the directory /data/ps5-fg-gate turns it on (polled live) */
static volatile bool g_gate_on = false;
static bool g_gate_wanted = false;
/* the live generation count: /data/ps5-fg-gens0|gens1 override measure_refresh's choice (g_gens_auto) */
static uint32_t g_gens_auto = 1;
static uint64_t g_gens_changes = 0;
extern "C" void ps5vk_ps5_set_flags(VkDevice device, uint32_t flags); /* patch_driver_ps5flags.py */
static uint32_t g_driver_flags = 0;
/* the live A/B /data/ps5-fg-hidegens: the chains keep running inline, only the real frames are shown - artifacts
 * that stay come from the inline chain disturbing the game, artifacts that go are LSFG's interpolation */
static volatile bool g_hide_gens = false;
/* the frame capture: when /data/ps5-fg-capture appears, the present thread writes everything it shows for the next
 * CAPTURE_FRAMES frames (gen 1/3, gen 2/3, real - as tiled 64KB_R_X RGBA8, the display layout) to
 * /data/ps5-cap-NN-<seq>-<kind>.raw, with /data/ps5-cap-index.txt; native/tools/detile_frames.py turns them
 * into PNGs. Once per appearance of the flag (remove it and make it again for another capture). */
#define CAPTURE_FRAMES 3
static volatile int g_capture_left = 0;
static bool g_capture_flag_seen = false;
static uint64_t g_capture_index = 0;
static uint64_t g_gate_waits = 0, g_gate_wait_ns = 0, g_gate_timeouts = 0, g_gate_run = 0;
/* 8 timeouts in a row turn the gate off for 2 s, then it tries again (run fg120-run1: it timed out on the
 * first 8 frames, while the GPU was saturated, and stayed off for the rest of the session) */
static uint64_t g_gate_off_until = 0, g_gate_rearms = 0;
/* the per-buffer guard */
static uint64_t g_vo_flips = 0;                              /* flips we submitted (ok) while armed */
static int64_t g_buf_last[4] = {-1000, -1000, -1000, -1000}; /* the flip number that last showed each buffer */
static uint32_t g_rr = 0;
static uint64_t g_gen_made[3] = {0, 0, 0}; /* frames by how many generated frames they showed */

/* item 50: ONE COMMAND BUFFER PER BLOCK IN FLIGHT. ps5vk writes each dispatch's descriptor tables into the command
 * buffer's table chunks, and a reset starts the next recording at the first chunk again ("submission is
 * synchronous", ps5vk_cmd_buffer.c). An inline block is not: block k runs on the GPU after the game's frame k+1, long
 * after the worker re-recorded the single g_cmd for frame k+1 - so block k ran with block k+1's TABLES (the wrong ring
 * images for LSFG; mvcalib's slot 0 never written and its frames off by one, item 48). With a ring of CMD_RING, block
 * k's command buffer is reset only for block k + CMD_RING, after the ring waits have seen block k's marker.
 * /data/ps5-fg-onecmd goes back to the single g_cmd (the A/B, live). */
#define CMD_RING 8
static VkCommandBuffer g_cmds[CMD_RING] = {};
static bool g_cmd_ring_ok = false;
static volatile bool g_cmd_ring_on = true;
static uint64_t g_cmd_ring_switches = 0;

#if G6_MVVIEW
#include "mvview.inc" /* the motion-vector view (item 45): the game's motion/depth read through its own descriptors */
#endif
#if G6_MVFG
#include "mvfg.inc" /* motion-vector frame generation (item 51), the default generator; /data/ps5-fg-lsfg picks LSFG */
#if G6_FSR3
#include "fsr3.inc" /* AMD FidelityFX FSR 3.1 (OF + Frame Interpolation); /data/ps5-fg-fsr3 or menu Generator -> FSR3 */
#endif
#include "lsfg_hdr.inc" /* LSFG with 10-bit (HDR) display buffers: its views read/written as 2_10_10_10 per block */
#include "post_rcas.inc" /* FidelityFX RCAS sharpening + optional color/contrast polish (SDR + 10-bit HDR) */
#endif
#include "padhook.inc" /* remote camera control for unattended testing (/data/ps5-fg-pad.txt) */

static int64_t vo_pending(int32_t handle)
{
    uint64_t st[16] = {0};
    if (sceVideoOutGetFlipStatus(handle, st) != 0)
        return -1;
    const int64_t p = (int32_t)(st[6] >> 32);
    if (p > g_pending_max)
        g_pending_max = p;
    return p;
}

/* a flip, retried a vblank at a time while VideoOut's queue is full */
static int32_t flip_retry(int32_t handle, int32_t index, int32_t mode, int64_t arg, int tries)
{
    int32_t rc = sceVideoOutSubmitFlip(handle, index, mode, arg);
    for (int i = 0; rc == VO_FLIP_QUEUE_FULL && i < tries; i++)
    {
        g_flip_retries++;
        (void)sceVideoOutWaitVblank(handle);
        rc = sceVideoOutSubmitFlip(handle, index, mode, arg);
    }
    return rc;
}

/* the next of our 4 buffers, once VideoOut neither shows it nor holds a flip of it. With p flips still
 * queued the one on screen is flip number (g_vo_flips - p - 1); a buffer is free once its last flip is
 * older than that. A vblank at a time, up to 16 (~133 ms at 120 Hz). */
static uint32_t take_buffer(int32_t handle)
{
    const uint32_t b = g_rr;
    g_rr = (g_rr + 1) & 3;
    for (int i = 0; i < 16; i++)
    {
        const int64_t p = vo_pending(handle);
        if (p >= 0 && g_buf_last[b] < (int64_t)g_vo_flips - p - 1)
            return b;
        if (i == 0)
            g_guard_waits++;
        (void)sceVideoOutWaitVblank(handle);
    }
    g_guard_timeouts++;
    return b;
}

/* a 4K frame copied with non-temporal stores: they bypass the CPU cache, so the GPU and the display read the
 * result with nothing flushed after, and the copy doesn't evict the game's working set. A source the GPU
 * wrote (the game's buffer, an LSFG output) has its CPU-cached lines dropped first (gpu_src): a line kept
 * from our read of the same memory frames ago would be stale (the zero-copy build's nt_copy, item 16). */
#include <immintrin.h>
extern "C" void ps5vk_flush_cpu_cache_nofence(const void *address, size_t bytes); /* the driver's, no fence */
static uint64_t g_flush_ns = 0, g_ntcopy_ns = 0, g_copies = 0;
__attribute__((target("avx2,clflushopt"))) static void frame_copy(void *dst, const void *src, size_t bytes, bool gpu_src)
{
    const uint64_t t0 = tsc();
    if (gpu_src)
    {
        /* Zen 2 non-serializing CLFLUSHOPT across the buffer, ordered once by MFENCE */
        const char *p = (const char *)((uintptr_t)src & ~(uintptr_t)63);
        const char *const end = (const char *)src + bytes;
        for (; p < end; p += 64)
            _mm_clflushopt(p);
        _mm_mfence();
    }
    const uint64_t t1 = tsc();
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    const size_t n = bytes / 128;
    for (size_t i = 0; i < n; i++, s += 128, d += 128)
    {
        _mm_prefetch((const char *)(s + 512), _MM_HINT_NTA);
        _mm_prefetch((const char *)(s + 576), _MM_HINT_NTA);
        const __m256i a = _mm256_load_si256((const __m256i *)(s));
        const __m256i b = _mm256_load_si256((const __m256i *)(s + 32));
        const __m256i c = _mm256_load_si256((const __m256i *)(s + 64));
        const __m256i e = _mm256_load_si256((const __m256i *)(s + 96));
        _mm256_stream_si256((__m256i *)(d), a);
        _mm256_stream_si256((__m256i *)(d + 32), b);
        _mm256_stream_si256((__m256i *)(d + 64), c);
        _mm256_stream_si256((__m256i *)(d + 96), e);
    }
    if (n * 128 < bytes)
        memcpy(d, s, bytes - n * 128);
    _mm_sfence();
    const uint64_t t2 = tsc();
    g_flush_ns += TSC_NS(t0, t1);
    g_ntcopy_ns += TSC_NS(t1, t2);
    g_copies++;
}

#include "menu.inc" /* the in-game menu: pad hook, the /data switches, blended into every shown frame while open */

/* our buffer b, filled from src, flipped; true when VideoOut took it */
static bool show(int32_t handle, uint32_t b, const void *src, bool gpu_src, int32_t mode, int64_t arg, int tries,
                 int32_t *rc_out)
{
    menu_frame_copy((void *)(uintptr_t)g_our_bufs[b], src, (size_t)g_buf_bytes, gpu_src); /* frame_copy (+ the menu) */
    const int32_t rc = flip_retry(handle, (int32_t)(g_our_start + b), mode, arg, tries);
    if (rc_out)
        *rc_out = rc;
    if (rc != 0)
        return false;
    g_buf_last[b] = (int64_t)g_vo_flips;
    g_vo_flips++;
    return true;
}

/* ---- before arming: how fast is the display? (the game's handle, from m2inj's struct) ---- */
/* build 30: the vblank period by a least-squares line through n vblank times. Before: (t[9] - t[1]) / 8 - eight
 * intervals, so one late wake-up of 0.5 ms moved the answer by 0.75 %: sessions on one console read 119.88, 120.06,
 * 120.19, 120.86 and 121.15 Hz. The limiter then ran the game at up to 40.38 fps against a 40.0 fps display; the
 * frames piled up and every few seconds three in a row lost their generated frames (the trace on 11.60: every
 * 4.7 s at 121.15 Hz, every 6.3 s or a multiple at ~120.4). 0 when a wait fails. */
/* the line's slope through the samples, each numbered by its vblank: the gap before it counted in units, rounded */
static double fit_slope(const uint64_t *t, int n, double unit)
{
    double sx = 0, sy = 0, sxx = 0, sxy = 0, x = 0;
    for (int i = 1; i <= n; i++)
    {
        x += (double)(uint64_t)((double)(t[i] - t[i - 1]) / unit + 0.5);
        const double y = (double)(t[i] - t[0]);
        sx += x, sy += y, sxx += x * x, sxy += x * y;
    }
    const double den = (double)n * sxx - sx * sx;
    return den > 0 ? ((double)n * sxy - sx * sy) / den : 0.0;
}
static uint64_t fit_vblank(int32_t handle, int n, int32_t *rc_out)
{
    uint64_t t[241]; /* per call: the bring-up, the menu's 120 Hz and the writer thread's tracking can each measure */
    int32_t rc = 0;
    uint64_t dmin = 0;
    const uint64_t floor_ticks = g_tsc_hz / 400; /* a gap under 2.5 ms is no refresh of a screen */
    if (n > 240)
        n = 240;
    (void)sceVideoOutWaitVblank(handle); /* the first wait lands at a random point of a vblank */
    t[0] = tsc();
    for (int i = 1; i <= n; i++)
    {
        const int32_t r = sceVideoOutWaitVblank(handle);
        if (r != 0)
            rc = r;
        t[i] = tsc();
        const uint64_t d = t[i] - t[i - 1];
        if (d >= floor_ticks && (!dmin || d < dmin))
            dmin = d;
    }
    if (rc_out)
        *rc_out = rc;
    /* #100 (unsuns06): x = the vblank's number, not the wait's. A wait that misses vblanks (the game busy at launch,
     * the thread preempted) spans k periods and counts k; with x = the wait's number, 5.50 on a base PS5 read 52-95 Hz
     * at 120 Hz and kept one generated frame. The first pass counts each gap in shortest gaps; a late wake-up makes
     * the shortest gap short, so the second pass counts again in the first pass's period. */
    if (rc != 0 || !dmin)
        return 0;
    const double p1 = fit_slope(t, n, (double)dmin);
    const double p2 = p1 > (double)dmin * 0.5 ? fit_slope(t, n, p1) : 0.0;
    return p2 > 0.0 ? (uint64_t)(p2 + 0.5) : 0;
}
/* ---- the frame rate the game is timed for (the game-speed fix, 2026-12-01) ----
 * As shipped, the game moves its world on by a fixed step per frame: it is timed for 30 fps (its own flip rate holds
 * it there). Our limiter took over that pacing at refresh / (generated + 1) - 40 fps at 120 Hz, and up to the refresh
 * with frame generation OFF - so with no frame-rate patch the game ran fast (Peynirli's report; reproduced on the
 * owner's Pro 13.00 at 120 Hz with no lock: "seems faster" at 40, "clearly fast" with frame generation OFF). Every
 * frame-rate patch (the built-in UNLOCKED / 40 LOCK / FULL, the PS Patch System's 60 FPS / 40 FPS) rewrites the
 * game's 1/30 s step (a variable in its data, at 0x0afab4a0) and takes out the code that forces it, and the game then
 * measures its frame time: any rate is the right speed, and only a lock (40) is kept. That variable is read here at
 * bring-up, so it holds whoever applied the patch - the game's code itself cannot be read from inside the game (its
 * text is execute-only). The real-frame period is then never shorter than the game's frame: frame generation OFF
 * keeps the game's pace. */
#define GT_STEP ((const volatile uint32_t *)(uintptr_t)0x0afab4a0ull) /* the game's frame step (data, RW segment) */
#define GT_STEP_STOCK 0x3d088889u   /* 1/30 s: as shipped */
#define GT_STEP_PATCHED 0x39aec33eu /* what every frame-rate patch writes there (game_patches.h, the XML's) */
static uint32_t g_game_fps = 0; /* the game's frame rate to keep; 0 = free (no cap of ours) */
static const char *g_game_fps_why = "not read yet";
static uint32_t g_game_step = 0;
static bool data_flag(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}
static void game_fps_read(void)
{
    g_game_step = *GT_STEP;
    if (g_game_step == GT_STEP_STOCK)
        g_game_fps = 30, g_game_fps_why = "no frame-rate patch: the game steps its world per frame, timed for 30 fps";
    else if (g_game_step != GT_STEP_PATCHED)
        g_game_fps = 0, g_game_fps_why = "its frame step holds a value this build does not know - no cap of ours";
    else if (data_flag("/data/ps5-fg-patch-fps-40"))
        g_game_fps = 40, g_game_fps_why = "40 LOCK: the game measures its frame time, kept at 40";
    else if (data_flag("/data/ps5-fg-patch-120hz") && !data_flag("/data/ps5-fg-patch-fps-unlock") &&
             !data_flag("/data/ps5-fg-patch-fps-full"))
        g_game_fps = 40, g_game_fps_why = "120 Hz FORCED: 40 LOCK (the launcher's own, on by itself, or a frame-rate "
                                          "patch of your XML) - the game measures its frame time, kept at 40";
    else
        g_game_fps = 0, g_game_fps_why = "a frame-rate patch (UNLOCKED / FULL / the PS Patch System's): the game "
                                         "measures its frame time - any rate is its speed";
}
/* how many vblanks one game frame needs (0 = no need): a 2 % margin keeps 40 fps at 119.88 Hz three vblanks */
static uint64_t game_vblanks(uint64_t vb)
{
    if (!g_game_fps || !vb)
        return 0;
    const double need = (double)g_tsc_hz / (double)g_game_fps / (double)vb - 0.02;
    uint64_t k = need > 0.0 ? (uint64_t)need : 0;
    if ((double)k < need)
        k++;
    return k;
}
/* the limiter's period for a generated count: (gens + 1) vblanks - each frame on screen for one - and never shorter
 * than the game's frame */
static uint64_t period_for(uint32_t gens, uint64_t vb)
{
    const uint64_t k = game_vblanks(vb);
    return vb * (k > gens + 1 ? k : (uint64_t)gens + 1);
}
static void measure_refresh(int32_t handle)
{
    int32_t rc = 0;
    const uint64_t vb = fit_vblank(handle, 240, &rc);
    g_refresh_rc = rc;
    const double hz = vb ? (double)g_tsc_hz / (double)vb : 0.0;
    game_fps_read();
    uint32_t gens = 1;
    if (rc == 0 && hz > 20.0 && hz < 300.0)
    {
        gens = hz >= 100.0 ? 2u : 1u;
        /* the game's frame decides it when known: 30 fps at 60 Hz -> 1, 40 at 120 Hz -> 2, 60 at 60 Hz -> 0 */
        const uint64_t k = game_vblanks(vb);
        if (k)
            gens = k - 1 < 2 ? (uint32_t)(k - 1) : 2u;
        g_vblank_ticks = vb;
    }
    /* the owner can force one generated frame at 120 Hz (e.g. 60 fps base): the file's existence */
    {
        struct stat st;
        if (stat("/data/ps5-fg-x2", &st) == 0)
            gens = 1;
    }
    g_period_ticks = period_for(gens, g_vblank_ticks);
    g_gens = gens;
    g_gens_auto = gens;
    /* the game's own rate for this period when we stop (interval = vblanks per real frame; VideoOut's rates go to 2) */
    {
        const uint64_t iv = g_vblank_ticks ? g_period_ticks / g_vblank_ticks : 2;
        g_game_flip_rate = (int32_t)(iv > 3 ? 2 : iv ? iv - 1 : 0);
    }
    if (g_game_fps)
        flog("/data/ps5-worker.txt", "game frame rate: %u fps (step %08x) - %s\n", g_game_fps, g_game_step,
             g_game_fps_why);
    else
        flog("/data/ps5-worker.txt", "game frame rate: free (step %08x) - %s\n", g_game_step, g_game_fps_why);
    if (g_game_fps && game_vblanks(g_vblank_ticks) > (uint64_t)gens + 1)
        flog("/data/ps5-worker.txt",
             "game frame rate: %u fps does not fill %.2f Hz with %u generated per real frame - the game is kept at %u "
             "(its right speed) and some frames stay on screen longer; Frame rate -> 40 LOCK gives an even 40 -> 120\n",
             g_game_fps, hz, gens, g_game_fps);
    flog("/data/ps5-worker.txt",
         "refresh: handle %d wait rc 0x%08x vblank %.3f ms (%.2f Hz) -> %u generated per real frame, base %.2f fps, "
         "limiter %llu ticks, restore flip rate %d\n",
         (int)handle, (unsigned)rc, vb ? (double)vb * 1000.0 / (double)g_tsc_hz : 0.0, hz, gens,
         g_period_ticks ? (double)g_tsc_hz / (double)g_period_ticks : 0.0, (unsigned long long)g_period_ticks,
         (int)g_game_flip_rate);
}

/* ---- the owner's toggle: the directory /data/ps5-fg-off means off (native/tools/fg_toggle.py) ---- */
#define FG_OFF_FLAG "/data/ps5-fg-off"
static bool fg_wanted(void)
{
    struct stat st;
#if G6_MVFG
    if (g_fg_fmt_block)
        return false; /* mvfg.inc: the game's display format no longer matches our registered buffers */
#endif
    return stat(FG_OFF_FLAG, &st) != 0;
}
/* why fg_wanted() said no, for the pause's counters line */
static const char *fg_off_reason(void)
{
#if G6_MVFG
    if (g_fg_fmt_block)
        return "paused: display format changed (HDR switched in-game)";
#endif
    return "toggled off";
}

/* the live switches, read with the toggle (twice a second): how many generated frames per real one
 * (gens0 = none: the game's own cost alone; gens1 = one), and the gate. A changed count retimes the
 * limiter to (gens + 1) vblanks, never shorter than the game's frame (so OFF keeps the game's own pace, not the
 * refresh); going from none back to some restarts LSFG's history (Reset), so it
 * never interpolates across the frames it skipped. */
static void poll_live_switches(void)
{
    struct stat st;
    menu_poll(); /* the menu's changed values -> the switches read below (they apply at once) */
    uint32_t want = g_gens_auto;
    if (stat("/data/ps5-fg-gens0", &st) == 0)
        want = 0;
    else if (stat("/data/ps5-fg-gens1", &st) == 0)
        want = 1;
    if (want != g_gens)
    {
        const uint32_t was = g_gens;
        g_period_ticks = period_for(want, g_vblank_ticks); /* never faster than the game's frame (game_fps_read) */
        g_gens = want;
        g_gens_changes++;
        if (was == 0 && g_backend)
            g_backend->Reset();
        flog("/data/ps5-worker.txt", "live: %u -> %u generated per real frame (limiter %llu ticks = %.2f fps base)\n",
             was, want, (unsigned long long)g_period_ticks,
             g_period_ticks ? (double)g_tsc_hz / (double)g_period_ticks : 0.0);
    }
    /* the driver's two live switches (patch_driver_ps5flags.py): no suspend point per submission step, no
     * in-stream barrier per compute dispatch - A/B levers for the ~10 ms the game loses per frame (item 39) */
    {
        const uint32_t flags = (stat("/data/ps5-fg-nosuspend", &st) == 0 ? 1u : 0u) |
                               (stat("/data/ps5-fg-nobarrier", &st) == 0 ? 2u : 0u);
        if (flags != g_driver_flags && g_vkdevice)
        {
            ps5vk_ps5_set_flags(g_vkdevice, flags);
            flog("/data/ps5-worker.txt", "live: driver suspend points per step %s, compute barrier %s\n",
                 (flags & 1u) ? "OFF" : "on", (flags & 2u) ? "OFF" : "on");
            g_driver_flags = flags;
        }
    }
    {
        const bool cap = stat("/data/ps5-fg-capture", &st) == 0;
        if (cap && !g_capture_flag_seen)
        {
            g_capture_index = 0;
            int fd = open("/data/ps5-cap-index.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
            if (fd >= 0)
                close(fd);
            __atomic_store_n(&g_capture_left, CAPTURE_FRAMES, __ATOMIC_RELEASE);
            flog("/data/ps5-worker.txt", "live: capture armed (%d frames)\n", CAPTURE_FRAMES);
        }
        g_capture_flag_seen = cap;
    }
    {
        const bool ring = stat("/data/ps5-fg-onecmd", &st) != 0;
        if (ring != g_cmd_ring_on)
        {
            g_cmd_ring_on = ring;
            g_cmd_ring_switches++;
            flog("/data/ps5-worker.txt", "live: %s\n",
                 ring ? "command buffer ring ON (each block keeps its own tables)"
                      : "ONE command buffer (the old way: a block runs with the next block's tables)");
        }
    }
    {
        const bool hide = stat("/data/ps5-fg-hidegens", &st) == 0;
        if (hide != g_hide_gens)
        {
            g_hide_gens = hide;
            flog("/data/ps5-worker.txt", "live: generated frames %s\n", hide ? "HIDDEN (chains still inline)" : "shown");
        }
    }
    const bool gate = stat("/data/ps5-fg-gate", &st) == 0;
    if (gate != g_gate_wanted)
    {
        g_gate_wanted = gate;
        g_gate_on = gate;
        g_gate_run = 0;
        g_gate_off_until = 0;
        flog("/data/ps5-worker.txt", "live: gate %s\n", gate ? "on" : "off");
    }
#if G6_MVVIEW
    mvview_poll();
#endif
#if G6_FSR3
    fsr3_poll(); /* first: mvfg_poll follows its answer in the same poll (FSR3 off -> MOTION at once, never LSFG between) */
#endif
#if G6_MVFG
    mvfg_poll();
    post_rcas_poll();
#endif
    padhook_poll();
}

/* a pause, not an error: the hook forwards the game's own flips again, the worker drains what was
 * published, the handle goes back to the game's own rate; the toggle can re-arm */
static void fg_pause(const char *why)
{
    if (g_stopped)
        return;
    g_stopped = true;
    g_pauses++;
    EV("%llu ms: PAUSE (%s) flip seq %llu worker done %llu\n", (unsigned long long)ev_ms(), why,
       (unsigned long long)g_flip_seq, (unsigned long long)g_worker_done);
    g_loop_end_tsc = tsc();
    if (g_handle >= 0)
        g_rate_restore_rc = sceVideoOutSetFlipRate((int32_t)g_handle, g_game_flip_rate);
    write_counters(why);
}

extern "C" uint32_t ps5vk_debug_compute_barrier(VkDevice device);

/* the pipeline's counters (the pipeline itself is further down) */
static uint64_t g_present_last_ns = 0, g_present_jobs = 0, g_torn_skips = 0;
static uint64_t g_ring_waits = 0, g_ring_wait_ns = 0, g_queue_max = 0, g_direct_frames = 0;
static bool g_present_thread_ok = false;
static void inline_counters_append(void); /* the inline pipeline's line (defined below) */
static void label_counters_append(void)
{
    inline_counters_append();
    flog("/data/ps5-lsfg-run.txt",
         "pipeline: present thread %s jobs %llu torn_skips %llu ring_waits %llu (%llu ms) queue_max %llu direct %llu "
         "last_present_us %llu | copies %llu flush_ms %llu stream_ms %llu\n",
         g_present_thread_ok ? "on" : "OFF", (unsigned long long)g_present_jobs, (unsigned long long)g_torn_skips,
         (unsigned long long)g_ring_waits, (unsigned long long)(g_ring_wait_ns / 1000000ull),
         (unsigned long long)g_queue_max, (unsigned long long)g_direct_frames,
         (unsigned long long)(g_present_last_ns / 1000), (unsigned long long)g_copies,
         (unsigned long long)(g_flush_ns / 1000000ull), (unsigned long long)(g_ntcopy_ns / 1000000ull));
    flog("/data/ps5-lsfg-run.txt",
         "multi: gens %u vblank_us %llu period_ticks %llu refresh_rc 0x%08x restore_rate %d | made by gens: 0:%llu 1:%llu "
         "2:%llu | gate %s waits %llu wait_ms %llu timeouts %llu rearms %llu | gens changes %llu\n"
         "pacing: tsc_hz %llu pending_now %lld pending_max %lld bp_waits %llu bp_wait_ms %llu guard_waits %llu "
         "guard_timeouts %llu flip_retries %llu vo_flips %llu\n"
         "label loop: state %s arms %llu pauses %llu real_fallback_flips %llu | compute_barrier %u published %llu "
         "worker_done %llu real_flips %llu (last rc %d) real_only %llu label_wait_ms %llu label_timeouts %llu "
         "fallbacks %llu label_now %u\n",
         (unsigned)g_gens, (unsigned long long)(g_vblank_ticks * 1000000ull / (g_tsc_hz ? g_tsc_hz : 1)),
         (unsigned long long)g_period_ticks, (unsigned)g_refresh_rc, (int)g_game_flip_rate,
         (unsigned long long)g_gen_made[0], (unsigned long long)g_gen_made[1], (unsigned long long)g_gen_made[2],
         g_gens < 2 ? "n/a" : (g_gate_on ? "on" : "off (cooling down)"), (unsigned long long)g_gate_waits,
         (unsigned long long)(g_gate_wait_ns / 1000000ull), (unsigned long long)g_gate_timeouts,
         (unsigned long long)g_gate_rearms, (unsigned long long)g_gens_changes,
         (unsigned long long)g_tsc_hz, (long long)(g_handle >= 0 ? vo_pending((int32_t)g_handle) : -9),
         (long long)g_pending_max, (unsigned long long)g_bp_waits, (unsigned long long)(g_bp_wait_ns / 1000000ull),
         (unsigned long long)g_guard_waits, (unsigned long long)g_guard_timeouts, (unsigned long long)g_flip_retries,
         (unsigned long long)g_vo_flips, g_fatal ? "STOPPED (error)" : g_stopped ? "off" : "ON",
         (unsigned long long)g_arms, (unsigned long long)g_pauses, (unsigned long long)g_real_fallback_flips,
         g_vkdevice ? ps5vk_debug_compute_barrier(g_vkdevice) : 9u, (unsigned long long)g_flip_seq,
         (unsigned long long)g_worker_done, (unsigned long long)g_real_flips, (int)g_last_real_rc,
         (unsigned long long)g_real_only, (unsigned long long)(g_label_wait_ns / 1000000ull),
         (unsigned long long)g_label_timeouts, (unsigned long long)g_label_fallbacks, g_label ? (unsigned)*g_label : 0u);
}

extern "C" uint32_t *sceAgcCbReleaseMem(void *buffer, uint8_t event, int16_t control, uint64_t a, int8_t b,
                                        void *c, uint32_t d, uint64_t e, uint16_t f, uint16_t g, int8_t h,
                                        int32_t i);

/* wait until the GPU has written a label >= seq (frames complete in order) */
static bool wait_label(uint32_t seq)
{
    const uint64_t t0 = tsc();
    for (uint32_t spin = 0;; spin++)
    {
        ps5vk_flush_cpu_cache((const void *)g_label, 4);
        if ((int32_t)(*g_label - seq) >= 0)
        {
            g_label_wait_ns += TSC_NS(t0, tsc());
            return true;
        }
        if (TSC_NS(t0, tsc()) > 500000000ull) /* 0.5 s: something is wrong; flip anyway */
        {
            g_label_wait_ns += TSC_NS(t0, tsc());
            g_label_timeouts++;
            return false;
        }
        if (spin < 2000)
            __asm__ volatile("pause");
        else
            usleep(100);
    }
}

/* the chain: submit, open the gate for this frame, then wait for it */
static bool submit_gate_wait(VkCommandBuffer cmd, uint64_t seq)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const VkResult r = vkQueueSubmit(g_queue, 1, &si, VK_NULL_HANDLE);
    __atomic_store_n(&g_chain_gate, seq, __ATOMIC_RELEASE);
    if (r != VK_SUCCESS)
    {
        g_last_submit_rc = (int64_t)r;
        stop_loop("vkQueueSubmit failed (chain)");
        return false;
    }
    if (vkQueueWaitIdle(g_queue) != VK_SUCCESS)
    {
        stop_loop("vkQueueWaitIdle failed (chain)");
        return false;
    }
    return true;
}

/* ---- the chain INSIDE THE GAME'S COMMAND STREAM (2026-11-28, HANDOFF item 42) ----
 * worker (frame_worker): when frame k is published it records k's chain and has the driver turn it into an inline
 *         block (ps5vk_ps5_build_inline: wait for "frame k copied", the chain, ps5vk's end packets writing the chain
 *         marker = k) - CPU only - then, when the game has rendered k (its label), copies k into LSFG's 3-frame ring
 *         and raises the copy flag to k.
 * hook    (flip_hook, frame k+1): after k+1's label it copies k's block INTO THE GAME'S DCB (space from sceAgcCbNop),
 *         so chain k runs on the GPU right after the game's frame k+1 - one chain per game frame, no ps5vk submission,
 *         no suspend point, nothing to queue behind. Copied, not called: an INDIRECT_BUFFER into the title's memory
 *         faults the GPU (ps5vk docs/M5_REFERENCE.md, B8).
 * present (present_thread): frame by frame, in order: once the hook of k+1 has taken k's block (or missed it), waits
 *         for the chain marker and shows gen 1/3, gen 2/3, real k - or k real-only when its chain did not run.
 * The GPU's wait for the copy flag sits in frame k+1's DCB, ahead of frame k+2 on the same ring, so the game cannot
 * render k+2 into the buffer being copied: no torn copies by construction. The copy flag is ALWAYS raised (even
 * after a label timeout), and a fatal stop raises it to the top, so the game's stream never waits on us forever. */
extern "C" uint32_t ps5vk_ps5_build_inline(VkCommandBuffer cmd, uint32_t *dst, uint32_t max_words,
                                            const void *wait_address, uint32_t wait_value, uint32_t *marker,
                                            uint32_t marker_value); /* patch_driver_ps5inline.py */
/* weak: if the loader could not resolve it, the address is 0 and nothing is inlined (real frames only) */
extern "C" uint32_t *sceAgcCbNop(void *cb, uint32_t dwords) __attribute__((weak));
/* the AGC command buffer's head (ps5vk_private.h, struct ps5vk_agc_command_buffer) */
struct agc_cb_head
{
    uint32_t *bottom, *top, *up, *down;
};
#define INLINE_MAX_WORDS (48u * 1024u)
enum
{
    SLOT_NONE = 0,
    SLOT_READY = 1,
    SLOT_CALLED = 2,
    SLOT_MISSED = 3
};
struct chain_slot
{
    volatile int state;
    uint64_t seq;
    uint32_t words;
    uint32_t gens; /* generated frames the chain writes (0: LSFG still building its history) */
    uint32_t buf[INLINE_MAX_WORDS];
};
static chain_slot g_slots[3];
static volatile bool g_inline_on = true;
static bool g_layout_checked = false;
static volatile uint64_t *g_copy_flag = nullptr; /* CPU-written, GPU-waited: the last frame copied into the ring */
static volatile uint32_t *g_chain_marker = nullptr; /* GPU-written: the last chain that finished */
static uint64_t g_inline_calls = 0, g_inline_misses = 0, g_inline_bad = 0, g_build_fails = 0, g_inline_words = 0;
static uint64_t g_marker_timeouts = 0, g_marker_wait_ns = 0;
static int64_t g_nop_delta = 0; /* what sceAgcCbNop moved the write pointer by, the first time */

static void raise_copy_flag(uint64_t seq)
{
    if (!g_copy_flag)
        return;
    if ((int64_t)(seq - *g_copy_flag) > 0 || seq == UINT64_C(0xfffffff0))
        *g_copy_flag = seq;
    ps5vk_flush_cpu_cache((const void *)g_copy_flag, 8);
}

/* the hook, on the game's flip thread: frame prev's block after this frame's label (`label` = that packet) */
static void inline_chain_into(void *cb, const uint32_t *label, uint64_t prev)
{
    if (!g_inline_on || prev == 0 || cb == nullptr || !sceAgcCbNop)
        return;
    chain_slot &s = g_slots[prev % 3];
    int ready = SLOT_READY;
    if (s.seq != prev || !__atomic_compare_exchange_n(&s.state, &ready, SLOT_CALLED, false, __ATOMIC_ACQ_REL,
                                                      __ATOMIC_ACQUIRE))
    {
        g_inline_misses++;
        EV("%llu ms: miss in the hook: block %llu not ready (slot seq %llu state %d, worker done %llu)\n",
           (unsigned long long)ev_ms(), (unsigned long long)prev, (unsigned long long)s.seq, (int)s.state,
           (unsigned long long)g_worker_done);
        return;
    }
    agc_cb_head *const c = (agc_cb_head *)cb;
    if (!g_layout_checked)
    {
        /* the label packet sceAgcCbReleaseMem just wrote is 8 words and ends at the write pointer */
        g_layout_checked = true;
        if (c->up != label + 8 || c->bottom > c->up || c->up > c->down)
        {
            g_inline_on = false;
            g_inline_bad++;
            __atomic_store_n(&s.state, SLOT_MISSED, __ATOMIC_RELEASE);
            return;
        }
    }
    uint32_t *const p = sceAgcCbNop(cb, s.words);
    const int64_t delta = p ? (int64_t)(c->up - p) : -1;
    if (g_nop_delta == 0)
        g_nop_delta = delta;
    if (!p || (delta != (int64_t)s.words && delta != (int64_t)s.words + 1))
    {
        /* not what this code expects of sceAgcCbNop: leave its NOP (harmless) and stop inlining */
        g_inline_on = false;
        g_inline_bad++;
        __atomic_store_n(&s.state, SLOT_MISSED, __ATOMIC_RELEASE);
        return;
    }
    memcpy(p, s.buf, (size_t)s.words * sizeof(uint32_t));
    if (delta == (int64_t)s.words + 1)
        p[s.words] = 0xffff1000u; /* a one-word type-3 NOP for the extra word */
    g_inline_calls++;
    g_inline_words += s.words;
}

static void inline_counters_append(void)
{
    flog("/data/ps5-lsfg-run.txt",
         "inline: %s cmd_ring %s (switches %llu) calls %llu misses %llu bad %llu build_fails %llu avg_words %llu "
         "nop_delta %lld | marker_wait_ms %llu marker_timeouts %llu | copy_flag %llu chain_marker %u\n",
         g_inline_on ? "on" : "OFF", g_cmd_ring_ok && g_cmd_ring_on ? "on" : "OFF",
         (unsigned long long)g_cmd_ring_switches, (unsigned long long)g_inline_calls, (unsigned long long)g_inline_misses,
         (unsigned long long)g_inline_bad, (unsigned long long)g_build_fails,
         (unsigned long long)(g_inline_calls ? g_inline_words / g_inline_calls : 0), (long long)g_nop_delta,
         (unsigned long long)(g_marker_wait_ns / 1000000ull), (unsigned long long)g_marker_timeouts,
         (unsigned long long)(g_copy_flag ? *g_copy_flag : 0), g_chain_marker ? (unsigned)*g_chain_marker : 0u);
#if G6_MVFG
    flog("/data/ps5-lsfg-run.txt",
         "mvfg: %s ready %d switches %llu blocks %llu generating %llu | stale %s blocks %llu (no new motion: menus) "
         "upscaler calls %llu, per block 0:%llu 1:%llu 2:%llu 3+:%llu | cuts %s %llu (flag %llu, fov %llu) blocks %llu | "
         "display %s, ours registered %s, format pauses %llu%s\n",
         g_fg_on ? "ON" : "off (LSFG)", (int)g_fg_ready, (unsigned long long)g_fg_switches,
         (unsigned long long)g_fg_blocks, (unsigned long long)g_fg_gen_blocks, g_fg_stale_on ? "on" : "OFF",
         (unsigned long long)g_fg_stale_blocks, (unsigned long long)g_mv_calls,
         (unsigned long long)g_fg_call_hist[0], (unsigned long long)g_fg_call_hist[1],
         (unsigned long long)g_fg_call_hist[2], (unsigned long long)g_fg_call_hist[3], g_fg_cut_on ? "on" : "OFF",
         (unsigned long long)g_mv_cuts, (unsigned long long)g_mv_cuts_flag, (unsigned long long)g_mv_cuts_fov,
         (unsigned long long)g_fg_cut_blocks, g_fg_hdr ? "10-bit" : "8-bit",
         g_fg_reg_fmt < 0 ? "not known yet" : g_fg_reg_fmt ? "10-bit" : "8-bit", (unsigned long long)g_fg_fmt_blocks,
         g_fg_fmt_block ? " (PAUSED now)" : "");
    lsfg_hdr_counters_append();
#if G6_FSR3
    flog("/data/ps5-lsfg-run.txt",
         "fsr3: %s (%s) ready %d fi_ready %d switches %llu blocks %llu generating %llu | luma %ux%u levels %d\n",
         g_fsr3_on ? "ON" : "off", g_fsr3_fi_ready ? "FI+OF" : "OF-only",
         (int)g_fsr3_ready, (int)g_fsr3_fi_ready, (unsigned long long)g_fsr3_switches,
         (unsigned long long)g_fsr3_blocks, (unsigned long long)g_fsr3_gen_blocks, FSR3_LW, FSR3_LH, FSR3_LEVELS);
#endif
    post_rcas_counters_append();
#endif
}

/* ---- presentation, in order ---- */
struct present_job
{
    label_slot f;
    uint64_t seq;
    uint32_t gens;   /* generated frames to show (0 = real only) */
    uint32_t target; /* LSFG's output set holding them */
    const void *real;
    bool real_gpu;   /* the real frame's source is GPU-written (the game's buffer): flush before the copy */
};
static volatile uint64_t g_present_done = 0;    /* the last seq fully shown */
static volatile uint64_t g_present_started = 0; /* the last seq whose chain is over (it ran, or was missed) */

/* one shown image to /data (the frame capture): its bytes as shown, tiled; and a line in the index */
static void capture_image(const void *image, uint64_t seq, const char *kind, uint32_t gens, uint32_t target)
{
    char path[96];
    snprintf(path, sizeof(path), "/data/ps5-cap-%02llu-%llu-%s.raw", (unsigned long long)g_capture_index,
             (unsigned long long)seq, kind);
    const uint64_t t0 = tsc();
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    int64_t written = -1;
    if (fd >= 0)
    {
        written = 0;
        const uint8_t *p = (const uint8_t *)image;
        size_t left = (size_t)g_buf_bytes;
        while (left > 0)
        {
            const size_t chunk = left < (4u << 20) ? left : (4u << 20);
            const ssize_t w = write(fd, p, chunk);
            if (w <= 0)
                break;
            written += w;
            p += w;
            left -= (size_t)w;
        }
        close(fd);
    }
    flog("/data/ps5-cap-index.txt", "%02llu seq %llu %s gens %u target %u bytes %lld write_ms %llu\n",
         (unsigned long long)g_capture_index, (unsigned long long)seq, kind, gens, target, (long long)written,
         (unsigned long long)(TSC_NS(t0, tsc()) / 1000000ull));
    g_capture_index++;
}

static void present_now(const present_job &j)
{
    const uint64_t t0 = tsc();
    const int32_t h = (int32_t)j.f.handle;
    uint32_t shown = 0;
    const bool capture = __atomic_load_n(&g_capture_left, __ATOMIC_ACQUIRE) > 0;
    for (uint32_t g = 0; g < j.gens; g++)
    {
        void *out = g_backend->OutputMapped(g, j.target);
        if (!out)
            break;
        const uint32_t b = take_buffer(h);
        /* a generated frame is worth 2 vblanks of retrying, no more; the output is GPU-written */
        g_submitted++;
        if (show(h, b, out, true, (int32_t)j.f.mode, (int64_t)j.f.arg, 2, nullptr))
        {
            g_submit_ok++;
            shown++;
        }
        else
            g_last_rc = -1;
        if (capture) /* after show(): its copy flushed the output's CPU cache lines, so these bytes are fresh */
            capture_image(out, j.seq, g == 0 ? "gen1of3" : "gen2of3", j.gens, j.target);
    }
    g_gen_made[shown < 3 ? shown : 2]++;
    if (shown)
        g_generated++;
    else
        g_real_only++;
    if (j.real)
    {
        const uint32_t b = take_buffer(h);
        int32_t rc = 0;
        (void)show(h, b, j.real, j.real_gpu, (int32_t)j.f.mode, (int64_t)j.f.arg, 30, &rc);
        if (capture)
            capture_image(j.real, j.seq, "real", j.gens, j.target);
        g_last_real_rc = rc;
        g_real_flips++;
        if (rc != 0)
        {
            if (flip_retry(h, (int32_t)j.f.buf, (int32_t)j.f.mode, (int64_t)j.f.arg, 30) == 0)
                g_vo_flips++;
            g_real_fallback_flips++;
            stop_loop("a real flip into our buffers failed");
        }
    }
    menu_status(g_real_flips, g_submit_ok);
    g_present_last_ns = TSC_NS(t0, tsc());
    g_copyout_ns += g_present_last_ns;
    g_present_jobs++;
    if (capture && __atomic_sub_fetch(&g_capture_left, 1, __ATOMIC_ACQ_REL) == 0)
        flog("/data/ps5-worker.txt", "live: capture done (%llu images)\n", (unsigned long long)g_capture_index);
    __atomic_store_n(&g_present_done, j.seq, __ATOMIC_RELEASE);
}

/* the jobs the worker queues for the present thread: a frame, its ring image, and its chain slot */
struct frame_job
{
    label_slot f;
    uint64_t seq;
    uint32_t target;
    const void *frame;  /* LSFG's ring image with this frame (the real one) */
    bool chained;       /* a block was built for it (its slot holds the decision) */
    bool post_real;     /* the block ran post_rcas into g_post_real[target] */
};
#define FJOB_RING 8
static frame_job g_fjobs[FJOB_RING];
static volatile uint64_t g_fjobs_pushed = 0, g_fjobs_taken = 0;

static bool marker_reached(uint64_t seq)
{
    ps5vk_flush_cpu_cache((const void *)g_chain_marker, 4);
    return (int32_t)(*g_chain_marker - (uint32_t)seq) >= 0;
}

static void present_frame_job(const frame_job &j)
{
    uint32_t gens = 0;
    bool chain_ran = false; /* its marker was reached: everything in the block ran */
    if (j.chained)
    {
        chain_slot &s = g_slots[j.seq % 3];
        /* the hook of seq+1 takes the block or not; with no next frame for 1.5 periods (a pause), it is missed */
        const uint64_t w0 = tsc();
        for (;;)
        {
            const int st = __atomic_load_n(&s.state, __ATOMIC_ACQUIRE);
            if (st != SLOT_READY || s.seq != j.seq)
                break;
            /* build 12: the hook of seq+1 has already run and did not take the block (it became ready too late):
             * nobody will take it now, so it is missed at once. Waiting the 1.5 periods below for it made the present
             * thread late, the worker waited for the present thread, the next block was late too - one late block
             * turned into a second of dropped frames and a pause (the trace on 11.60). */
            if ((int64_t)(__atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE) - j.seq) > 0)
            {
                int ready = SLOT_READY;
                if (__atomic_compare_exchange_n(&s.state, &ready, SLOT_MISSED, false, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE))
                {
                    g_late_blocks++;
                    EV("%llu ms: block %llu was ready after the hook had passed: shown real-only, no wait\n",
                       (unsigned long long)ev_ms(), (unsigned long long)j.seq);
                }
                break;
            }
            if (TSC_NS(w0, tsc()) > TSC_NS(0, g_period_ticks + g_period_ticks / 2))
            {
                int ready = SLOT_READY;
                if (__atomic_compare_exchange_n(&s.state, &ready, SLOT_MISSED, false, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE))
                {
                    g_inline_misses++;
                    EV("%llu ms: miss in present: no next game frame for 1.5 periods after %llu\n",
                       (unsigned long long)ev_ms(), (unsigned long long)j.seq);
                }
                break;
            }
            usleep(100);
        }
        if (s.seq == j.seq && __atomic_load_n(&s.state, __ATOMIC_ACQUIRE) == SLOT_CALLED)
        {
            /* the chain runs after the game's next frame: wait for its marker (up to 300 ms) */
            const uint64_t m0 = tsc();
            bool reached = false;
            while (!(reached = marker_reached(j.seq)))
            {
                if (TSC_NS(m0, tsc()) > 300000000ull)
                    break;
                usleep(100);
            }
            g_marker_wait_ns += TSC_NS(m0, tsc());
            if (TSC_NS(m0, tsc()) > 30000000ull)
                EV("%llu ms: chain %llu took %llu ms to reach its marker (reached %d)\n", (unsigned long long)ev_ms(),
                   (unsigned long long)j.seq, (unsigned long long)(TSC_NS(m0, tsc()) / 1000000ull), (int)reached);
            chain_ran = reached;
            if (reached)
                gens = g_hide_gens ? 0 : s.gens; /* the A/B: chains still run in the game's stream, real frames only */
            else
                g_marker_timeouts++;
        }
    }
    /* this frame's chain is over (it ran, or it was missed): the worker may copy into the ring image it read */
    __atomic_store_n(&g_present_started, j.seq, __ATOMIC_RELEASE);
#if G6_MVVIEW
    /* the calibration copies this frame's ring image BEFORE it is presented: once it is, the worker may refill it */
    cal_after_present(j.seq, chain_ran, j.frame);
#endif
#if G6_MVFG
    const bool use_post = chain_ran && j.post_real && g_post_real_mapped[j.target & 1u] != nullptr;
    present_now(present_job{j.f, j.seq, gens, j.target, use_post ? g_post_real_mapped[j.target & 1u] : j.frame, use_post});
#else
    present_now(present_job{j.f, j.seq, gens, j.target, j.frame, false});
#endif
#if G6_MVVIEW
    /* after the frame is on screen; the save itself runs on mvview's writer thread */
    mvview_after_chain(j.seq, chain_ran, j.chained,
                       j.chained ? __atomic_load_n(&g_slots[j.seq % 3].state, __ATOMIC_ACQUIRE) : -1, g_inline_misses);
#endif
}

static void *present_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        const uint64_t taken = g_fjobs_taken;
        if (taken == __atomic_load_n(&g_fjobs_pushed, __ATOMIC_ACQUIRE))
        {
            usleep(100);
            continue;
        }
        const frame_job j = g_fjobs[taken % FJOB_RING];
        present_frame_job(j);
        __atomic_store_n(&g_fjobs_taken, taken + 1, __ATOMIC_RELEASE);
    }
    return nullptr;
}

/* everything queued has reached the screen */
static void drain_presents(void)
{
    while (__atomic_load_n(&g_fjobs_taken, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_fjobs_pushed, __ATOMIC_ACQUIRE))
        usleep(100);
}

alignas(0x4000) static uint8_t g_present_stack[512u * 1024u];
static void start_present_thread(void)
{
    pthread_attr_t attr;
    pthread_t th = {};
    int rc_set = -99, rc_create = -99;
    if (pthread_attr_init(&attr) == 0)
    {
        rc_set = pthread_attr_setstack(&attr, g_present_stack, sizeof(g_present_stack));
        if (rc_set == 0)
            rc_create = pthread_create(&th, &attr, present_thread, nullptr);
        pthread_attr_destroy(&attr);
    }
    g_present_thread_ok = rc_create == 0;
    {
        /* item 50: the command buffer ring */
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = CMD_RING;
        const VkResult r = g_vkdevice && g_pool ? vkAllocateCommandBuffers(g_vkdevice, &ai, g_cmds) : VK_ERROR_UNKNOWN;
        g_cmd_ring_ok = r == VK_SUCCESS;
        flog("/data/ps5-worker.txt", "inline: command buffer ring of %d -> %d (%s)\n", CMD_RING, (int)r,
             g_cmd_ring_ok ? "each block keeps its own tables" : "single command buffer");
    }
    /* the copy flag and the chain marker share the frame label's GPU-visible page (zeroed at allocation) */
    g_copy_flag = (volatile uint64_t *)((volatile uint8_t *)g_label + 64);
    g_chain_marker = (volatile uint32_t *)((volatile uint8_t *)g_label + 128);
    flog("/data/ps5-worker.txt", "inline: present thread setstack %d create %d; copy flag %p, chain marker %p\n",
         rc_set, rc_create, (void *)g_copy_flag, (void *)g_chain_marker);
}

/* a frame shown straight from the game's buffer, after everything before it (the first frame after arming, gens 0) */
static void direct_frame(const label_slot &f, uint64_t seq)
{
    drain_presents();
    if (f.label)
        (void)wait_label(f.label);
    raise_copy_flag(seq);
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    g_direct_frames++;
    __atomic_store_n(&g_present_started, seq, __ATOMIC_RELEASE);
    present_now(present_job{f, seq, 0, 0, src, true});
}

static void queue_frame_job(const frame_job &j)
{
    if (!g_present_thread_ok)
    {
        present_frame_job(j);
        return;
    }
    while (__atomic_load_n(&g_fjobs_pushed, __ATOMIC_ACQUIRE) - __atomic_load_n(&g_fjobs_taken, __ATOMIC_ACQUIRE) >=
           FJOB_RING)
        usleep(100);
    g_fjobs[g_fjobs_pushed % FJOB_RING] = j;
    __atomic_store_n(&g_fjobs_pushed, g_fjobs_pushed + 1, __ATOMIC_RELEASE);
    const uint64_t depth = g_fjobs_pushed - __atomic_load_n(&g_fjobs_taken, __ATOMIC_ACQUIRE);
    if (depth > g_queue_max)
        g_queue_max = depth;
}

static void worker_frame(const label_slot &f, uint64_t seq, bool first)
{
    g_flips++;
    const int32_t h = (int32_t)f.handle;
    if (!g_stopped)
    {
        /* every vblank on the handle while we run (the hook holds the game at its base rate) */
        g_handle = (int64_t)h;
        g_rate_rc = sceVideoOutSetFlipRate(h, 0);
        g_rate_calls++;
    }
    const uint32_t gens = g_gens;
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    /* run 230716: the first frame after arming goes out real-only, straight; LSFG starts its history over */
    if (first || gens == 0 || !g_inline_on || !sceAgcCbNop || !src || !g_backend->FrameMapped() || !g_copy_flag)
    {
        g_slots[seq % 3].state = SLOT_NONE;
        direct_frame(f, seq);
        if (first && g_backend)
            g_backend->Reset();
        return;
    }

    /* 1. the chain, recorded and built into this frame's slot AT ONCE: it touches no pixels, so it waits for
     *    nothing - the block is ready long before the hook of seq+1 looks for it (waiting here first, for the ring
     *    image, made the hook miss blocks whenever the GPU was busy: 116 of 720 at flow 1.0). The block slot was
     *    seq-3's, copied into the game's DCB at hook seq-2. */
    chain_slot &s = g_slots[seq % 3];
    __atomic_store_n(&s.state, SLOT_NONE, __ATOMIC_RELEASE);
#if G6_MVFG
    /* LSFG with 10-bit display buffers (lsfg_hdr.inc): this block's view descriptors, and LSFG's history restart when
     * they change - before the ring image is taken, like every other Reset */
    const bool lh_ok = lsfg_hdr_prepare(gens, (uint32_t)(seq & 1));
#endif
    void *frame = g_backend->FrameMapped(); /* this frame's ring image, before Record moves on */
#if G6_MVFG
    const int ring_idx = post_rcas_ring_slot(frame);
#endif
    const uint32_t target = (uint32_t)(seq & 1);
    bool built = false;
    bool post_real = false;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    /* item 50: this block's own command buffer, so its tables outlive the next recordings until it has run */
    VkCommandBuffer const cmd = g_cmd_ring_ok && g_cmd_ring_on ? g_cmds[seq % CMD_RING] : g_cmd;
    if (vkResetCommandBuffer(cmd, 0) == VK_SUCCESS && vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS)
    {
#if G6_MVFG
        /* item 51: the motion-vector generator in place of LSFG's chain, on the same ring and output images.
         * g_fg_copy: no trusted format yet or generation blocked - write the real frame through so our display
         * buffers never hold an old generated frame (the game keeps presenting them).
         * lh_ok false: 10-bit buffers with no 10-bit path for LSFG - the chain keeps its history, real frames shown */
#if G6_FSR3
        const bool has_gens = (g_fsr3_on && g_fsr3_ready)
                                  ? (fsr3_record(cmd, seq, gens, target) && (g_fg_copy || lh_ok))
                                  : (g_fg_ready && g_fg_copy
                                         ? mvfg_record(cmd, seq, gens, target)
                                         : (g_fg_on ? mvfg_record(cmd, seq, gens, target)
                                                    : (g_backend->Record(cmd, gens, target) && lh_ok)));
        /* LSFG generated (or tried): the game's motion snapshot, and the Guard on its frames (mvfg.inc) */
        if (!(g_fsr3_on && g_fsr3_ready) && !(g_fg_ready && g_fg_copy) && !g_fg_on)
            lsfg_guard_record(cmd, seq, gens, target, has_gens);
#else
        const bool has_gens = g_fg_ready && g_fg_copy
                                  ? mvfg_record(cmd, seq, gens, target)
                                  : (g_fg_on ? mvfg_record(cmd, seq, gens, target)
                                             : (g_backend->Record(cmd, gens, target) && lh_ok));
        if (!(g_fg_ready && g_fg_copy) && !g_fg_on)
            lsfg_guard_record(cmd, seq, gens, target, has_gens);
#endif
        post_real = post_rcas_record(cmd, seq, ring_idx, has_gens ? gens : 0u, target);
#else
        const bool has_gens = g_backend->Record(cmd, gens, target);
#endif
#if G6_MVVIEW
        mvview_record(cmd, seq, g_inline_misses); /* a capture's one dispatch, after the chain, in the same block */
#endif
        if (vkEndCommandBuffer(cmd) == VK_SUCCESS)
        {
            const uint32_t n = ps5vk_ps5_build_inline(cmd, s.buf, INLINE_MAX_WORDS, (const void *)g_copy_flag,
                                                       (uint32_t)seq, (uint32_t *)g_chain_marker, (uint32_t)seq);
            if (n != 0)
            {
                s.seq = seq;
                s.words = n;
                s.gens = has_gens ? gens : 0;
                __atomic_store_n(&s.state, SLOT_READY, __ATOMIC_RELEASE);
                built = true;
                if (g_flips < 8)
                    flog("/data/ps5-worker.txt", "inline: frame %llu block %u words (gens %u)\n",
                         (unsigned long long)seq, n, s.gens);
            }
            else
                g_build_fails++;
        }
    }

    /* 2. the game rendered it: into the ring - this frame's ring image was frame seq-3's, so chain seq-2 (which
     *    samples it) must be over and present seq-3 (which shows it) done (normally long since) */
    if (f.label)
        (void)wait_label(f.label);
    const uint64_t w0 = tsc();
    bool waited = false;
    /* 2026-12-01: while the frame capture writes (~300 ms an image on the present thread), the worker must not refill
     * the ring image or let a chain overwrite the output image being saved: torn captures otherwise (a real frame
     * from two frames, seen at 25478). The game stalls for the capture either way; wait for it (up to 4 s). */
    const bool capturing = __atomic_load_n(&g_capture_left, __ATOMIC_ACQUIRE) > 0;
    while ((int64_t)(__atomic_load_n(&g_present_started, __ATOMIC_ACQUIRE) - (seq - 2)) < 0 ||
           (int64_t)(__atomic_load_n(&g_present_done, __ATOMIC_ACQUIRE) - (seq - 3)) < 0)
    {
        waited = true;
        if (TSC_NS(w0, tsc()) > (capturing ? 4000000000ull : 500000000ull))
            break; /* something is stuck: carry on (counted) */
        usleep(100);
    }
    const uint64_t w1 = tsc();
    if (waited)
    {
        g_ring_waits++;
        g_ring_wait_ns += TSC_NS(w0, w1);
        if (TSC_NS(w0, w1) > 5000000ull)
            EV("%llu ms: worker frame %llu waited %llu ms for the present thread (started %llu done %llu)\n",
               (unsigned long long)ev_ms(), (unsigned long long)seq, (unsigned long long)(TSC_NS(w0, w1) / 1000000ull),
               (unsigned long long)g_present_started, (unsigned long long)g_present_done);
    }
    const uint64_t t0 = tsc();
    frame_copy(frame, src, (size_t)g_buf_bytes, true);
    const uint64_t t1 = tsc();
    g_copyin_ns += TSC_NS(t0, t1);

    /* 3. the flag the GPU waits for. This frame's chain writes LSFG's output set seq & 1, which present seq-2 reads:
     *    normally shown long ago; if the presentation lags, hold the GPU (at most 30 ms) rather than let the chain
     *    write over a frame being shown */
    {
        const uint64_t o0 = tsc();
        while ((int64_t)(__atomic_load_n(&g_present_done, __ATOMIC_ACQUIRE) - (seq - 2)) < 0 &&
               TSC_NS(o0, tsc()) < (__atomic_load_n(&g_capture_left, __ATOMIC_ACQUIRE) > 0 ? 4000000000ull : 30000000ull))
            usleep(100);
    }
#if G6_MVFG
    lsfg_hdr_check(g_flips, seq, target, frame); /* every 600 frames: the generated frame's top bytes vs the real's */
#endif
    raise_copy_flag(seq);

    /* 4. to the present thread */
    queue_frame_job(frame_job{f, seq, target, frame, built, post_real});

    if (g_flips <= 60 || (g_flips % 6000) == 0) /* build 12: rarely - a file write on the frame worker */
        flog("/data/ps5-timing.txt",
             "frame %llu gens %u built %d: ring-wait %llu us, copyin %llu us | inline calls %llu misses %llu bad %llu "
             "build fails %llu avg words %llu | marker wait %llu ms timeouts %llu | queue max %llu shown %llu real-only "
             "%llu\n",
             (unsigned long long)g_flips, gens, built ? 1 : 0, (unsigned long long)(waited ? TSC_NS(w0, w1) / 1000 : 0),
             (unsigned long long)(TSC_NS(t0, t1) / 1000), (unsigned long long)g_inline_calls,
             (unsigned long long)g_inline_misses, (unsigned long long)g_inline_bad, (unsigned long long)g_build_fails,
             (unsigned long long)(g_inline_calls ? g_inline_words / g_inline_calls : 0),
             (unsigned long long)(g_marker_wait_ns / 1000000ull), (unsigned long long)g_marker_timeouts,
             (unsigned long long)g_queue_max, (unsigned long long)g_present_done, (unsigned long long)g_real_only);
    if ((g_flips % 120) == 0)
    {
#if G6_MVVIEW
        if (g_mv_writer_ok)
            g_counters_req = true; /* build 12: written by the writer thread (file I/O off the frame worker) */
        else
#endif
            write_counters("running");
    }
    if (!g_stopped && g_burst_left > 0 && --g_burst_left == 0)
        stop_loop("burst complete");
}

typedef uint64_t (*fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static uint64_t flip_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (g_loop_ready && !g_stopped)
    {
        /* our base-rate lock (the handle's flip rate is every vblank while the loop runs) */
        const uint64_t now = tsc();
        if (g_loop_start_tsc == 0)
            g_loop_start_tsc = now;
        {
            static uint64_t prev_entry = 0;
            if (prev_entry != 0 && (now - prev_entry) > g_period_ticks + g_period_ticks * 2 / 5)
                EV("%llu ms: game gap %llu ms before flip %llu (worker done %llu)\n", (unsigned long long)ev_ms(),
                   (unsigned long long)(TSC_NS(prev_entry, now) / 1000000ull), (unsigned long long)(g_flip_seq + 1),
                   (unsigned long long)g_worker_done);
            prev_entry = now;
        }
        if (g_last_flip_tsc != 0)
        {
            const uint64_t due = g_last_flip_tsc + g_period_ticks;
            if (now < due)
            {
                for (;;)
                {
                    const uint64_t t = tsc();
                    if (t >= due)
                        break;
                    const uint64_t left_ns = TSC_NS(t, due);
                    if (left_ns > 1500000ull)
                        usleep((unsigned)((left_ns - 1000000ull) / 1000ull));
                    else
                        __asm__ volatile("pause");
                }
                g_limit_wait_ns += TSC_NS(now, tsc());
                g_limited++;
                g_last_flip_tsc = due;
            }
            else
                /* build 13: a frame that is a little late keeps its place on the 40 fps grid, so the next one may come
                 * sooner and the average stays 40 while the game has time to spare (before, every late frame moved the
                 * grid: 39.2 fps with 5 ms to spare). More than half a period late: start a new grid. */
                g_last_flip_tsc = (now - due) < g_period_ticks / 2 ? due : now;
        }
        else
            g_last_flip_tsc = now;

        /* back-pressure from the display: while VideoOut still holds more than one frame's flips */
        {
            const int64_t limit = (int64_t)g_gens + 1;
            const uint64_t w0 = tsc();
            int64_t p = vo_pending((int32_t)b);
            int spins = 0;
            while (p > limit && spins < 200)
            {
                usleep(500);
                p = vo_pending((int32_t)b);
                spins++;
            }
            if (spins)
            {
                g_bp_waits++;
                g_bp_wait_ns += TSC_NS(w0, tsc());
            }
        }
        /* the gate: this frame's DCB goes to the GPU when we return, so hold it until the previous frame's
         * chain is queued - at most 12 ms; 8 timeouts in a row turn it off for 2 s */
        if (!g_gate_on && g_gate_off_until != 0 && tsc() >= g_gate_off_until)
        {
            g_gate_on = true;
            g_gate_run = 0;
            g_gate_rearms++;
        }
        if (g_gens >= 2 && g_gate_on && g_flip_seq != 0)
        {
            const uint64_t want = g_flip_seq;
            if ((int64_t)(__atomic_load_n(&g_chain_gate, __ATOMIC_ACQUIRE) - want) < 0)
            {
                const uint64_t w0 = tsc();
                bool opened = false;
                g_gate_waits++;
                for (;;)
                {
                    if ((int64_t)(__atomic_load_n(&g_chain_gate, __ATOMIC_ACQUIRE) - want) >= 0)
                    {
                        opened = true;
                        break;
                    }
                    if (TSC_NS(w0, tsc()) > 12000000ull || g_stopped)
                        break;
                    __asm__ volatile("pause");
                }
                g_gate_wait_ns += TSC_NS(w0, tsc());
                if (opened)
                    g_gate_run = 0;
                else
                {
                    g_gate_timeouts++;
                    if (++g_gate_run >= 8)
                    {
                        g_gate_on = false;
                        g_gate_off_until = tsc() + 2ull * g_tsc_hz;
                    }
                }
            }
        }
        /* the loop can stop during the waits above; a frame published after the worker has exited would
         * lose its flip - so check again, and let the game flip it itself */
        if (g_stopped)
            return ((fn6)g_orig_setflip)(a, b, c, d, e, f);
        /* the label instead of the flip, unless the worker is too far behind to take more */
        const uint64_t n = g_flip_seq + 1;
        if (n - g_worker_done < FLIP_RING - 2)
        {
            uint32_t *const flush = sceAgcCbReleaseMem((void *)a, 45, 12, 1, 0, nullptr, 0, 0, 0, 1, 0, 0);
            uint32_t *const done = flush ? sceAgcCbReleaseMem((void *)a, 40, 0x30c, 0, 0, (void *)g_label, 1,
                                                              (uint64_t)(uint32_t)n, 0, 0, 0, 0)
                                         : nullptr;
            if (done)
            {
                /* frame n-1's chain, inline in the game's DCB after frame n's label (item 42) */
                inline_chain_into((void *)a, done, g_flip_seq);
                label_slot *const slot = &g_lslots[n % FLIP_RING];
                slot->handle = b;
                slot->buf = c;
                slot->mode = d;
                slot->arg = e;
                slot->label = (uint32_t)n;
#if G6_MVVIEW
                mvview_on_flip(n); /* frame n's inputs (its apply ran earlier in this frame), for the calibration */
#endif
                __atomic_store_n(&g_flip_seq, n, __ATOMIC_RELEASE);
                g_hook_calls++;
                return (uint64_t)(uintptr_t)done;
            }
        }
        g_label_fallbacks++;
        if (n - g_worker_done >= FLIP_RING - 2)
            fg_pause("worker too far behind");
        else
            stop_loop("AGC refused the label");
    }
    return ((fn6)g_orig_setflip)(a, b, c, d, e, f);
}

/* the frame worker: every published frame, in order (each one's flip is ours to do) - it records, builds and copies;
 * the hook puts the chains into the game's stream and the present thread shows the frames (the block above) */
static uint64_t g_poll_ns = 0, g_polls = 0;
/* build 30: and kept in step while it runs (the writer thread, every 20 s, 1 s of vblanks): the limiter's period
 * follows the display's clock instead of one reading at the start. A reading more than 1 % off is not believed. */
static void refresh_track(void)
{
    static uint64_t next = 0;
    static int logged = 0;
    const uint64_t now = tsc();
    if (g_handle < 0 || g_stopped || !g_loop_ready || now < next)
        return;
    next = now + NS_TO_TSC(20000000000ull);
    int32_t rc = 0;
    const uint64_t vb = fit_vblank((int32_t)g_handle, 120, &rc);
    const uint64_t cur = g_vblank_ticks;
    if (!vb || !cur || vb > cur + cur / 100 || vb + cur / 100 < cur)
        return;
    const uint64_t nv = (cur * 3 + vb) / 4; /* a quarter of the way: steady against one noisy reading */
    g_vblank_ticks = nv;
    g_period_ticks = period_for(g_gens, nv);
    if (logged < 12)
    {
        logged++;
        flog("/data/ps5-worker.txt", "refresh: tracked %.4f ms (%.3f Hz), limiter now %.4f fps\n",
             (double)vb * 1000.0 / (double)g_tsc_hz, (double)g_tsc_hz / (double)vb,
             (double)g_tsc_hz / (double)g_period_ticks);
    }
}
static void *frame_worker(void *arg)
{
    (void)arg;
    menu_install(); /* hook the pad for the in-game menu (menu.inc) */
    uint64_t done = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
    g_worker_done = done;
    __atomic_store_n(&g_chain_gate, done, __ATOMIC_RELEASE);
    __atomic_store_n(&g_present_done, done, __ATOMIC_RELEASE);
    __atomic_store_n(&g_present_started, done, __ATOMIC_RELEASE);
    /* run 230716: the first frame after arming goes real-only (the game's own buffer leaves the screen) */
    bool first = true;
    bool want = true;
    uint64_t next_poll = 0;
    uint64_t idle_since = 0;
    for (;;)
    {
        const uint64_t now = tsc();
        /* build 29: the switches are polled right after a frame's work is done (below), when the worker has the most
         * time before the next frame. Polled here, at any moment, the poll (some twenty stat() calls, ~2.5 ms) now and
         * then landed just as a frame arrived and made its block late: three frames without their generated frames,
         * every 6.3 s or a multiple (the poll's 502.6 ms against the 25 ms frame: the trace on 11.60, 126 times in 43
         * minutes). Here only while no frames flow (paused, stopped, or nothing for a second). */
        if (now >= next_poll && (g_stopped || now >= next_poll + NS_TO_TSC(1000000000ull)))
        {
            want = fg_wanted();
            poll_live_switches();
            next_poll = now + NS_TO_TSC(500000000ull);
        }
        if (g_fatal)
            raise_copy_flag(UINT64_C(0xfffffff0)); /* an error stop: no chain in the game's stream may wait on us */
        const uint64_t s = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
        if (s != done)
        {
            idle_since = 0;
            const uint64_t next = done + 1;
            const label_slot slot = g_lslots[next % FLIP_RING];
            worker_frame(slot, next, first || g_stopped);
            first = false;
            done = next;
            g_worker_done = done;
            if (tsc() >= next_poll)
            {
                const uint64_t p0 = tsc();
                want = fg_wanted();
                poll_live_switches();
                next_poll = p0 + NS_TO_TSC(500000000ull);
                g_poll_ns += TSC_NS(p0, tsc());
                if (++g_polls == 40)
                    flog("/data/ps5-worker.txt", "worker: a switches poll takes %llu us on average (40 polls)\n",
                         (unsigned long long)(g_poll_ns / 40ull / 1000ull));
            }
            continue;
        }
        if (!g_stopped)
        {
            if (!want)
                fg_pause(fg_off_reason());
            usleep(250);
            continue;
        }
        drain_presents(); /* paused or stopped: everything queued reaches the screen */
        if (want && !g_fatal)
        {
            if (idle_since == 0)
                idle_since = tsc();
            else if (TSC_NS(idle_since, tsc()) > 100000000ull)
            {
                first = true;
                g_last_flip_tsc = 0;
                g_loop_end_tsc = 0;
                g_arms++;
                g_stopped = false;
                idle_since = 0;
                write_counters("armed (toggle on, or the display format matches again)");
            }
            usleep(1000);
            continue;
        }
        idle_since = 0;
        usleep(20000);
    }
    return nullptr;
}
