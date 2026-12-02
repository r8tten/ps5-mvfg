/* menu_draw.h - the in-game menu's look and its compositing, with no console dependencies: menu.inc runs it on the
 * console, menu_preview.cpp on a PC (the same code, so a preview shows what the TV will).
 *
 * The menu owns a 1024 x 1408 region at the right of the screen, 8 x 11 of the display buffers' 64KB_R_X tiles
 * (128 x 128 texels each, 64 KiB contiguous; a texel's byte offset in its tile is dx(x) ^ dy(y)).
 *   md_render:     draws the menu into a canvas (premultiplied RGBA, 16 bits a channel).
 *   md_convert:    the canvas -> the region in tile order, premultiplied, in the display format: RGBA8 (alpha in the
 *                  top byte) for SDR; packed 2:10:10:10 PQ BT.2020 (1.0 = 203 cd/m2) plus an alpha byte a texel for HDR.
 *   md_copy_frame: a whole frame copied into a display buffer (streaming stores), the region's tiles blended with the
 *                  menu on the way (dst = menu + frame * (1 - alpha)); the display buffer itself is never read.
 * The design follows the approved mock-up (a neon panel: magenta -> violet -> cyan border, glowing selection, pills).
 * Text: DejaVu Sans (menu_font.h, gen_menu_font.py; license third_party/dejavu-fonts/LICENSE). */
#pragma once
#include <immintrin.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "menu_font.h"

#define MD_W 1024
#define MD_H 1408
#define MD_INSET 34
#define MD_RAD 46
#define MD_L (MD_INSET + 54)
#define MD_ROW_H 98
#define MD_Y0 (MD_INSET + 272)
#define MD_TX0 20u /* the region's first tile column (x 2560) */
#define MD_TY0 3u  /* its first tile row (y 384) */
#define MD_TW 8u
#define MD_TH 11u
#define MD_TILES (MD_TW * MD_TH)
#define MD_TILE_TEXELS 16384u
#define MD_BUF_TPR 30u /* tiles in a display-buffer row (3840 / 128) */
#ifndef MD_VERSION
#define MD_VERSION "PERSONAL BETA"
#endif
#ifndef G6_FSR3
#define G6_FSR3 1 /* PC menu_preview.cpp builds without g6_build_config.h */
#endif

/* ---- the items: each one maps to /data/ps5-fg-* switches (menu.inc) ---- */
enum
{
    MI_GEN,
    MI_ENGINE,
    MI_RCAS,
    MI_HUDBOX,
    MI_STALE,
    MI_CUT,
    MI_HUDRECT,
    MI_LSFGHDR,
    MI_FLOW,
    MI_PATCHES, /* -> the game patches page */
    MI_GUARD,
    MI_COUNT
};
/* the overlay & patches page: the stats overlay (/data/ps5-fg-stats, at once), then /data/ps5-fg-patch-* (the one
 * payload applies them at launch, native/one/patches.inc) */
enum
{
    PI_STATS,
    PI_COLOR,
    PI_FPS,
    PI_120HZ,
    PI_BLUR,
    PI_FPSCOUNTER,
    PI_GPUMEM,
    PI_SKIPINTRO,
    PI_CLOSEFIX,
    PI_XML, /* -> the players' own XML patches (page 2) */
    PI_BACK,
    PI_COUNT
};
#define MD_MAX_ITEMS 11
struct md_item
{
    const char *icon, *label;
    int nvals; /* 0: an action row (a chevron unless it goes back) */
    const char *vals[4];
    const char *help; /* one or two lines ('\n') */
    bool info = false; /* an action row that only tells something: no chevron */
};
static const md_item MD_PITEMS[PI_COUNT] = {
    {"▣", "Stats overlay", 2, {"OFF", "ON"},
     "Top left: real and total fps, CPU and GPU temperature,\nCPU use, GPU clock, fan and power. Applies at once."},
    {"☀", "Color & contrast", 4, {"OFF", "SUBTLE", "VIVID", "CINEMA"},
     "Vibrance & highlight-safe contrast in the RCAS pass.\nApplies at once (SDR + HDR; free when RCAS is on)."},
    {"◷", "Frame rate", 4, {"OFF", "UNLOCKED", "40 LOCK", "FULL"},
     "UNLOCKED lifts the 30 cap. 40 LOCK needs 120 Hz output\n(a 120 Hz screen). Applies at the next launch."},
    {"↻", "120 Hz output", 2, {"AUTO", "FORCED"},
     "FORCED asks for 120 Hz output (a 120 Hz screen), at once\nand at every launch; Frame rate OFF then gets 40 LOCK."},
    {"≈", "Motion blur", 2, {"ON", "OFF"}, "OFF: no blur smearing the generated frames.\nApplies at the next launch."},
    {"▤", "FPS counter", 2, {"OFF", "ON"}, "The game’s own FPS / CPU / GPU counter, fixed.\nApplies at the next launch."},
    {"▦", "GPU memory", 2, {"STOCK", "-1 GIB"},
     "Base PS5: applied by itself (1 GiB less for the game,\nroom for frame generation). Not used on a PS5 Pro."},
    {"⇥", "Skip intro logos", 2, {"OFF", "ON"},
     "Skips the logo movie at startup (ZiZc3’s patch).\nApplies at the next launch."},
    {"⊗", "Close game fix", 2, {"OFF", "ON"},
     "No hang / CE-108255-1 when closing from the PS menu\nafter loading a save (Eizovoid’s patch). Next launch."},
    {"⚙", "Your XML patches", 0, {},
     "Your own patches in the PS Patch System's XML format,\nfrom /data/ps5-fg-patches/ or its xml_prospero folder."},
    {"←", "Back", 0, {}, "Circle goes back too."},
};
static const md_item MD_ITEMS[MI_COUNT] = {
    {"⚡", "Frame generation", 3, {"AUTO", "1×", "OFF"},
     "AUTO matches the screen: 2 generated frames per real one\nat 120 Hz, 1 at 60 Hz. OFF shows real frames only."},
#if G6_FSR3
    {"✦", "Generator", 3, {"MOTION", "LSFG", "FSR3"},
     "MOTION: game MVs. LSFG: Lossless Scaling.\nFSR3: AMD FidelityFX FSR 3.1 (HDR-native, fast)."},
#else
    {"✦", "Generator", 2, {"MOTION", "LSFG"},
     "MOTION uses the game’s own motion vectors: sharper.\nLSFG: Lossless Scaling’s frame generation."},
#endif
    {"◈", "Sharpness (RCAS)", 4, {"OFF", "LOW", "MED", "HIGH"},
     "FidelityFX RCAS sharpening on real & generated frames.\nSkips HUD elements. Applies at once (SDR + HDR)."},
    {"▣", "HUD boxes", 2, {"ALWAYS", "DETECT"},
     "ALWAYS keeps the minimap and HUD boxes from the real\nframe. DETECT does it only while they are seen."},
    {"☰", "Menus & pauses", 2, {"REAL", "BLEND"},
     "Menus and pauses have no new motion: REAL repeats the\nreal frame, BLEND generates frames anyway."},
    {"✂", "Camera cuts", 2, {"REAL", "BLEND"},
     "On a camera cut REAL shows the real frame instead of\nblending two different shots."},
    {"◉", "HUD edges", 2, {"SHARP", "BLEND"},
     "SHARP keeps the HUD rectangles from the real frame;\nBLEND generates them with the rest."},
    {"☀", "LSFG in HDR", 2, {"OFF", "ON"},
     "Lets LSFG run with HDR output.\nExperimental: tested on a base PS5 only."},
    {"≋", "LSFG flow scale", 4, {"AUTO", "50%", "75%", "100%"},
     "LSFG’s optical-flow resolution: lower is faster.\nApplies at the next launch."},
    {"⚙", "Overlay & patches", 0, {},
     "The stats overlay, and the game patches (frame rate, 120 Hz,\nmotion blur...): no PS Patch System needed."},
    {"◉", "Character guard", 2, {"ON", "OFF"},
     "The player is taken from the real frame inside her outline.\nSDR only; applies at once (MOTION and LSFG)."},
};

/* page 2, the players' own XML patches: rows built at run time from the list the payload writes at launch (menu.inc
 * mx_build_rows; menu_preview.cpp fills samples). Every vals[] slot always points at a string. */
static md_item g_md_xitems[MD_MAX_ITEMS];
static volatile int g_md_xcount = 0;

/* what one picture of the menu shows */
struct md_view
{
    int page; /* 0 the main page, 1 game patches, 2 your XML patches */
    int sel;
    int vals[MD_MAX_ITEMS]; /* the page's values */
    int real_fps, gen_fps;  /* < 0: still measuring */
    bool hdr;
};
static inline const md_item *md_page_items(int page, int *count)
{
    if (page == 2)
    {
        *count = g_md_xcount;
        return g_md_xitems;
    }
    *count = page ? (int)PI_COUNT : (int)MI_COUNT;
    return page ? MD_PITEMS : MD_ITEMS;
}

/* ---- small maths without libm ---- */
struct md_rgb
{
    float r, g, b;
};
static const md_rgb MD_MAG = {255, 47, 214}, MD_CYAN = {46, 230, 255}, MD_VIOLET = {150, 90, 255};
static const md_rgb MD_WHITE = {255, 255, 255};

static inline float md_clip01(float v)
{
    return v < 0.f ? 0.f : v > 1.f ? 1.f : v;
}
static inline float md_abs(float v)
{
    return v < 0.f ? -v : v;
}
static inline float md_max(float a, float b)
{
    return a > b ? a : b;
}
static inline float md_min(float a, float b)
{
    return a < b ? a : b;
}
static inline float md_sqrt(float v)
{
    return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(v)));
}
/* e^x for x <= 0 (0 below -30): 2^(x log2 e), a degree-5 polynomial for the fraction */
static inline float md_exp(float x)
{
    if (x < -30.f)
        return 0.f;
    const float t = x * 1.44269504f;
    int i = (int)t;
    if ((float)i > t)
        i--;
    const float f = t - (float)i;
    const float p =
        1.f + f * (0.69314718f + f * (0.24022651f + f * (0.05550411f + f * (0.00961813f + f * 0.00133336f))));
    union
    {
        uint32_t u;
        float v;
    } s;
    s.u = (uint32_t)(i + 127) << 23;
    return p * s.v;
}
static inline md_rgb md_mix(md_rgb a, md_rgb b, float t)
{
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}
/* the canvas being drawn: the menu's (MD_W x MD_H) or the stats overlay's (MS_W x MS_H); one drawing thread */
static int g_md_cw = MD_W, g_md_ch = MD_H;
/* signed distance to a rounded rectangle (centre, half extents, corner radius) */
static inline float md_sd_rrect(float px, float py, float cx, float cy, float hw, float hh, float r)
{
    const float qx = md_abs(px - cx) - (hw - r), qy = md_abs(py - cy) - (hh - r);
    const float ox = md_max(qx, 0.f), oy = md_max(qy, 0.f);
    return md_sqrt(ox * ox + oy * oy) + md_min(md_max(qx, qy), 0.f) - r;
}
/* the border gradient: magenta top-left -> violet -> cyan bottom-right */
static inline md_rgb md_grad(float px, float py)
{
    const float t = md_clip01(px / (float)g_md_cw * 0.55f + py / (float)g_md_ch * 0.45f);
    return t < 0.5f ? md_mix(MD_MAG, MD_VIOLET, t / 0.5f) : md_mix(MD_VIOLET, MD_CYAN, (t - 0.5f) / 0.5f);
}

/* ---- the canvas: MD_W x MD_H, premultiplied RGBA, 0..65535 = 0..1 ---- */
static inline void md_over(uint16_t *c, md_rgb k, float a)
{
    if (!(a > 0.0004f))
        return;
    if (a > 1.f)
        a = 1.f;
    const float s = a * (65535.f / 255.f), t = 1.f - a;
    c[0] = (uint16_t)(k.r * s + (float)c[0] * t + 0.5f);
    c[1] = (uint16_t)(k.g * s + (float)c[1] * t + 0.5f);
    c[2] = (uint16_t)(k.b * s + (float)c[2] * t + 0.5f);
    c[3] = (uint16_t)(a * 65535.f + (float)c[3] * t + 0.5f);
}
static inline uint16_t *md_px(uint16_t *cv, int x, int y)
{
    return cv + ((size_t)y * (size_t)g_md_cw + (size_t)x) * 4u;
}
static inline void md_box(int &x0, int &y0, int &x1, int &y1)
{
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > g_md_cw)
        x1 = g_md_cw;
    if (y1 > g_md_ch)
        y1 = g_md_ch;
}

/* ---- text ---- */
static uint32_t md_utf8(const char *&s)
{
    const uint8_t c = (uint8_t)*s++;
    if (c < 0x80)
        return c;
    int more = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
    uint32_t cp = more == 1 ? (c & 0x1Fu) : more == 2 ? (c & 0x0Fu) : (c & 0x07u);
    while (more-- > 0 && (*s & 0xC0) == 0x80)
        cp = (cp << 6) | ((uint8_t)*s++ & 0x3Fu);
    return cp;
}
static const mf_glyph *md_glyph(int font, uint32_t cp)
{
    const mf_font &f = g_mf_fonts[font];
    for (uint32_t i = f.first; i < (uint32_t)f.first + f.count; i++)
        if (g_mf_glyphs[i].cp == cp)
            return &g_mf_glyphs[i];
    return nullptr;
}
/* a string's width: advances plus the letter spacing between them (one line) */
static float md_text_w(int font, const char *s, float sp)
{
    float w = 0.f;
    int n = 0;
    while (*s && *s != '\n')
    {
        const mf_glyph *g = md_glyph(font, md_utf8(s));
        if (g)
            w += g->adv, n++;
    }
    return w + (n > 1 ? sp * (float)(n - 1) : 0.f);
}
/* s if it fits w px (one line, no letter spacing), else its start with "..." in out (cut between characters) */
static const char *md_fit(int font, const char *s, float w, char *out, size_t cap)
{
    if (md_text_w(font, s, 0.f) <= w)
        return s;
    size_t n = strlen(s);
    while (n > 0)
    {
        do /* back to a character's first byte */
            n--;
        while (n > 0 && ((unsigned char)s[n] & 0xc0) == 0x80);
        if (n + 4 > cap)
            continue;
        memcpy(out, s, n);
        memcpy(out + n, "...", 4);
        if (md_text_w(font, out, 0.f) <= w)
            return out;
    }
    return "...";
}
enum
{
    MD_PLAIN,
    MD_TITLE_GRAD /* white -> pink downwards (the title) */
};
static float g_md_text_a = 1.f; /* text opacity (md_stext's shadow) */
static void md_glyph_blit(uint16_t *cv, const mf_glyph *g, int ox, int oy, md_rgb k, int style)
{
    for (int j = 0; j < g->h; j++)
    {
        const int y = oy + g->yoff + j;
        if (y < 0 || y >= g_md_ch)
            continue;
        md_rgb kk = k;
        if (style == MD_TITLE_GRAD)
            kk = md_mix(MD_WHITE, md_rgb{255, 170, 235}, md_clip01(((float)y + 0.5f - (MD_INSET + 50)) / 80.f));
        for (int i = 0; i < g->w; i++)
        {
            const int x = ox + g->xoff + i;
            if (x < 0 || x >= g_md_cw)
                continue;
            const uint32_t n = (uint32_t)(j * g->w + i);
            const uint32_t v = (g_mf_bits[g->off + (n >> 1)] >> ((n & 1u) * 4u)) & 15u;
            if (v)
                md_over(md_px(cv, x, y), kk, (float)v * (g_md_text_a / 15.f));
        }
    }
}
/* one line of text with its pen at (x, y) (left, ascender); returns the pen's end */
static float md_text(uint16_t *cv, int font, float x, float y, const char *s, md_rgb k, float sp, int style = MD_PLAIN)
{
    float pen = x;
    while (*s && *s != '\n')
    {
        const mf_glyph *g = md_glyph(font, md_utf8(s));
        if (!g)
            continue;
        if (g->w)
            md_glyph_blit(cv, g, (int)(pen + 0.5f), (int)(y + 0.5f), k, style);
        pen += g->adv + sp;
    }
    return pen;
}
static void md_image(uint16_t *cv, const mf_image &im, int x, int y, md_rgb k, float amul)
{
    for (int j = 0; j < im.h; j++)
    {
        const int py = y + im.yoff + j;
        if (py < 0 || py >= g_md_ch)
            continue;
        for (int i = 0; i < im.w; i++)
        {
            const int px = x + im.xoff + i;
            const uint8_t v = im.a[j * im.w + i];
            if (v && px >= 0 && px < g_md_cw)
                md_over(md_px(cv, px, py), k, (float)v * (amul / 255.f));
        }
    }
}

/* ---- shapes ---- */
static void md_dot(uint16_t *cv, float cx, float cy, md_rgb k, float r)
{
    int x0 = (int)(cx - r - 2), y0 = (int)(cy - r - 2), x1 = (int)(cx + r + 3), y1 = (int)(cy + r + 3);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float dx = (float)x + 0.5f - cx, dy = (float)y + 0.5f - cy;
            md_over(md_px(cv, x, y), k, md_clip01(r + 0.5f - md_sqrt(dx * dx + dy * dy)));
        }
}
/* a horizontal hairline at y (anti-aliased over w px), between x0 and x1 (exclusive, pixel centres) */
static void md_hline(uint16_t *cv, float yl, float w, float xa, float xb, md_rgb k, float amul, bool grad)
{
    int x0 = (int)xa, y0 = (int)(yl - w - 1), x1 = (int)xb + 1, y1 = (int)(yl + w + 2);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
    {
        const float a = md_clip01(1.f - md_abs((float)y + 0.5f - yl) / w) * amul;
        if (a <= 0.f)
            continue;
        for (int x = x0; x < x1; x++)
        {
            const float px = (float)x + 0.5f;
            if (px > xa && px < xb)
                md_over(md_px(cv, x, y), grad ? md_grad(px, (float)y + 0.5f) : k, a);
        }
    }
}
/* a rounded "pill" shape: outer glow (glow_a * e^(-d / glow_r)), fill, stroke - each optional (0) */
static void md_capsule(uint16_t *cv, float cx, float cy, float hw, float hh, float r, md_rgb k, float glow_a,
                       float glow_r, float fill_a, float stroke_a, float stroke_w)
{
    const float m = glow_a > 0.f ? glow_r * 7.f : 3.f;
    int x0 = (int)(cx - hw - m), y0 = (int)(cy - hh - m), x1 = (int)(cx + hw + m + 1), y1 = (int)(cy + hh + m + 1);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float d = md_sd_rrect((float)x + 0.5f, (float)y + 0.5f, cx, cy, hw, hh, r);
            uint16_t *c = md_px(cv, x, y);
            if (glow_a > 0.f && d > 0.f)
                md_over(c, k, glow_a * md_exp(-d / glow_r));
            if (fill_a > 0.f)
                md_over(c, k, md_clip01(0.5f - d) * fill_a);
            if (stroke_a > 0.f)
                md_over(c, k, md_clip01(1.f - md_abs(d + stroke_w) / stroke_w) * stroke_a);
        }
}

/* ---- the menu ---- */
static void md_render(uint16_t *cv, const md_view &v)
{
    /* the panel, in one pass from transparent: outer glow, translucent body, top sheen, gradient border */
    g_md_cw = MD_W, g_md_ch = MD_H;
    const float cx = MD_W / 2.f, cy = MD_H / 2.f, hw = MD_W / 2.f - MD_INSET, hh = MD_H / 2.f - MD_INSET;
    const md_rgb BODY0 = {27, 15, 51}, BODY1 = {10, 18, 34};
    for (int y = 0; y < MD_H; y++)
    {
        const float py = (float)y + 0.5f;
        const md_rgb body = md_mix(BODY0, BODY1, py / MD_H);
        const float sheen = md_clip01(1.f - (py - MD_INSET) / 220.f) * 0.05f;
        /* well inside the border (d < -3.5: no glow, no stroke) a row is one colour: worked out once */
        uint16_t in[4] = {0, 0, 0, 0};
        md_over(in, body, 0.88f);
        md_over(in, MD_WHITE, sheen);
        uint16_t *c = md_px(cv, 0, y);
        for (int x = 0; x < MD_W; x++, c += 4)
        {
            const float px = (float)x + 0.5f;
            const float d = md_sd_rrect(px, py, cx, cy, hw, hh, MD_RAD);
            if (d < -3.5f)
            {
                memcpy(c, in, 8);
                continue;
            }
            c[0] = c[1] = c[2] = c[3] = 0;
            if (d > 100.f)
                continue;
            const md_rgb gr = md_grad(px, py);
            if (d > 0.f)
                md_over(c, gr, 0.55f * md_exp(-d / 11.f));
            const float inside = md_clip01(0.5f - d);
            if (inside > 0.f)
            {
                md_over(c, body, inside * 0.88f);
                md_over(c, MD_WHITE, inside * sheen);
            }
            md_over(c, gr, md_clip01(1.f - md_abs(d + 1.5f) / 1.5f));
        }
    }

    /* header: title, subtitle, sparkle */
    const float L = MD_L;
    md_text(cv, MF_TITLE, L, MD_INSET + 34, "FRAME GEN", MD_WHITE, 3.f, MD_TITLE_GRAD);
    md_text(cv, MF_SUB, L + 2, MD_INSET + 136,
            v.page == 2 ? "YOUR XML PATCHES" : v.page ? "OVERLAY & PATCHES" : "PS5-MVFG  ·  " MD_VERSION, MD_MAG, 7.f);
    const int sx = MD_W - MD_INSET - 150, sy = MD_INSET + 26;
    md_image(cv, g_mf_glow, sx, sy, MD_MAG, 0.9f);
    md_text(cv, MF_SPARK, (float)sx, (float)sy, "✦", md_rgb{255, 120, 230}, 0.f);

    /* status chips: real fps, generated fps, the output format */
    {
        const float y = MD_INSET + 196;
        char s[32];
        float x = L;
        md_dot(cv, x + 8, y + 15, MD_CYAN, 7);
        if (v.real_fps >= 0)
            snprintf(s, sizeof(s), "%d REAL", v.real_fps);
        else
            snprintf(s, sizeof(s), "-- REAL");
        x = md_text(cv, MF_STAT, x + 26, y, s, md_rgb{200, 230, 245}, 2.f) + 44.f;
        md_dot(cv, x + 8, y + 15, MD_MAG, 7);
        if (v.gen_fps >= 0)
            snprintf(s, sizeof(s), "%d GEN", v.gen_fps);
        else
            snprintf(s, sizeof(s), "-- GEN");
        x = md_text(cv, MF_STAT, x + 26, y, s, md_rgb{245, 205, 235}, 2.f) + 56.f;
        md_text(cv, MF_STAT, x, y, v.hdr ? "HDR 10-BIT" : "SDR 8-BIT", md_rgb{150, 158, 190}, 2.f);
    }
    md_hline(cv, MD_INSET + 252, 1.2f, L - 10, MD_W - L + 10, MD_WHITE, 0.7f, true);

    /* the rows (eleven fit at 82 px a row, ten at 90, nine at the mock-up's 98) */
    int count = 0;
    const md_item *items = md_page_items(v.page, &count);
    if (count > MD_MAX_ITEMS)
        count = MD_MAX_ITEMS;
    const float row_h = count > 10 ? 82.f : count > 9 ? 90.f : (float)MD_ROW_H;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = MD_Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        if (sel) /* a glowing magenta capsule */
        {
            const float chw = MD_W / 2.f - MD_INSET - 22, chh = row_h / 2.f - 8, cr = (row_h - 16) / 2.f;
            md_capsule(cv, MD_W / 2.f, rc, chw, chh, cr, MD_MAG, 0.45f, 8.f, 0.f, 0.f, 1.f);
            md_capsule(cv, MD_W / 2.f, rc, chw, chh, cr, MD_MAG, 0.f, 1.f, 0.16f, 1.f, 1.f);
        }
        else if (i < count - 1) /* separators */
            md_hline(cv, ry + row_h, 0.8f, L, MD_W - L, MD_WHITE, 0.07f, false);
        const md_rgb ic = sel ? MD_MAG : (i % 2 == 0 ? md_rgb{120, 200, 255} : md_rgb{200, 140, 255});
        md_text(cv, MF_ICON, L + 4, rc - 30, it.icon, ic, 0.f);
        const int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = sel ? MD_WHITE : md_rgb{226, 230, 242};
        const float rx_end = MD_W - L + 6, lx = L + 82;
        char cut[128];
        if (!it.nvals)
        {
            const bool chev = !it.info && strcmp(it.icon, "←") != 0; /* "Back" and information rows have none */
            md_text(cv, lf, lx, rc - 26, md_fit(lf, it.label, rx_end - (chev ? 48.f : 0.f) - lx, cut, sizeof(cut)), lc,
                    0.f);
            if (chev)
                md_text(cv, MF_CHEV, rx_end - 28, rc - 34, "›", md_rgb{220, 226, 240}, 0.f);
            continue;
        }
        int vi = v.vals[i];
        if (vi < 0 || vi >= it.nvals)
            vi = 0;
        const char *s = it.vals[vi] ? it.vals[vi] : "";
        const bool on = strcmp(s, "OFF") != 0 && strcmp(s, "UNAVAILABLE") != 0;
        const md_rgb col = on ? MD_CYAN : md_rgb{138, 144, 168};
        const float tw = md_text_w(MF_PILL, s, 2.f);
        float pw = (float)(int)(tw + 70.f + (sel ? 36.f : 0.f));
        if (pw < 150.f)
            pw = 150.f;
        const float pcx = rx_end - pw / 2.f;
        md_text(cv, lf, lx, rc - 26, md_fit(lf, it.label, rx_end - pw - 20.f - lx, cut, sizeof(cut)), lc, 0.f);
        md_capsule(cv, pcx, rc, pw / 2.f, 30.f, 30.f, col, on ? 0.35f : 0.f, 7.f, on ? 0.14f : 0.06f, 1.f, 1.f);
        float tx;
        if (sel) /* the knob */
        {
            md_capsule(cv, pcx, rc, pw / 2.f, 30.f, 30.f, MD_MAG, 0.f, 1.f, 0.22f, 0.f, 1.f);
            md_dot(cv, pcx - pw / 2.f + 30.f, rc, MD_MAG, 13.f);
            tx = pcx - pw / 2.f + 56.f;
        }
        else
            tx = pcx - tw / 2.f;
        md_text(cv, MF_PILL, tx, rc - 19, s, on ? md_rgb{235, 252, 255} : col, 2.f);
    }

    /* help (up to two lines), footer: credit with the X logo, the shortcut */
    {
        const char *h = (v.sel >= 0 && v.sel < count && items[v.sel].help) ? items[v.sel].help : "";
        float y = MD_Y0 + (float)count * row_h + (count > 9 ? 20.f : 26.f);
        for (int line = 0; line < 2 && *h; line++, y += 36.f)
        {
            md_text(cv, MF_HELP, L, y, h, md_rgb{154, 163, 192}, 0.f);
            while (*h && *h != '\n')
                h++;
            if (*h == '\n')
                h++;
        }
    }
    const float yf = MD_H - MD_INSET - 62;
    const md_rgb FOOT = {125, 132, 163};
    const float xl = L + md_text_w(MF_FOOT, "MENU BY", 4.f) + 18.f;
    md_text(cv, MF_FOOT, L, yf, "MENU BY", FOOT, 4.f);
    md_image(cv, g_mf_xlogo, (int)(xl + 0.5f), (int)yf + 3, md_rgb{200, 206, 225}, 1.f);
    md_text(cv, MF_FOOT, xl + MF_XLOGO_BOX + 14, yf, "@SWORD_PDF", md_rgb{190, 196, 220}, 3.f);
    const char *hint = "L1 + R1 + TOUCHPAD";
    const float hw_ = md_text_w(MF_FOOT, hint, 2.f) + 36.f;
    md_capsule(cv, MD_W - L - hw_ / 2.f + 6.f, yf + 14.f, hw_ / 2.f, 22.f, 22.f, FOOT, 0.f, 1.f, 0.f, 0.8f, 0.8f);
    md_text(cv, MF_FOOT, MD_W - L - hw_ + 24.f, yf, hint, md_rgb{160, 168, 196}, 2.f);
}

/* ---- the stats overlay (top left): small text only - real and total fps, CPU temperature and use, GPU temperature
 * and clock, fan. The sensors are read the way PrefBar (X1NONs/PrefBar, GPL-3.0) reads them (menu.inc); the fps are
 * our own counts: real = the game's frames shown, total = everything shown (real + generated). ---- */
#define MS_W 384
#define MS_H 256
#define MS_TX0 0u /* the region's first tile: the top-left corner */
#define MS_TY0 0u
#define MS_TW (MS_W / 128u)
#define MS_TH (MS_H / 128u)
struct md_stats_view
{
    int real_fps, total_fps; /* < 0: measuring */
    int cpu_c, gpu_c;        /* temperatures (C); < 0: not available */
    int cpu_pct;             /* CPU use over all 8 cores; < 0: not available */
    int gpu_mhz;             /* GPU clock; < 0: not available */
    int fan_pct;             /* fan duty; < 0: not available */
    int power_w;             /* SoC power; < 0: not available (not shown) */
};
/* white, amber when warm, red when hot */
static md_rgb md_level_col(int v, int warn, int hot)
{
    return v >= hot ? md_rgb{255, 92, 110} : v >= warn ? md_rgb{255, 196, 96} : md_rgb{242, 244, 250};
}
static void md_num(char *s, size_t n, int v, const char *unit)
{
    if (v < 0)
        snprintf(s, n, "--");
    else
        snprintf(s, n, "%d%s", v, unit);
}
/* text with a soft dark shadow (readable over bright scenes); returns the pen's end */
static float md_stext(uint16_t *cv, float x, float y, const char *s, md_rgb k)
{
    g_md_text_a = 0.55f;
    md_text(cv, MF_STAT, x + 2.f, y + 2.f, s, md_rgb{0, 0, 0}, 1.f);
    g_md_text_a = 1.f;
    return md_text(cv, MF_STAT, x, y, s, k, 1.f);
}
static void md_render_stats(uint16_t *cv, const md_stats_view &v)
{
    g_md_cw = MS_W, g_md_ch = MS_H;
    memset(cv, 0, (size_t)MS_W * MS_H * 8u);
    const md_rgb LABEL = {176, 182, 204}, VAL = {242, 244, 250};
    const float x0 = 24.f, gap = 9.f, line = 34.f; /* a small margin from the screen's corner */
    char s[32];
    float y = 18.f;
    /* 40 REAL   120 TOTAL */
    md_num(s, sizeof(s), v.real_fps, "");
    float x = md_stext(cv, x0, y, s, VAL) + gap;
    x = md_stext(cv, x, y, "REAL", LABEL) + 3.f * gap;
    md_num(s, sizeof(s), v.total_fps, "");
    x = md_stext(cv, x, y, s, VAL) + gap;
    md_stext(cv, x, y, "TOTAL", LABEL);
    /* the rows in three columns: label, temperature / duty, use / clock */
    const float c1 = x0 + 80.f, c2 = c1 + 96.f;
    /* CPU 63°C 47% */
    y += line;
    md_stext(cv, x0, y, "CPU", LABEL);
    md_num(s, sizeof(s), v.cpu_c, "°C");
    md_stext(cv, c1, y, s, v.cpu_c < 0 ? LABEL : md_level_col(v.cpu_c, 70, 85));
    md_num(s, sizeof(s), v.cpu_pct, "%");
    md_stext(cv, c2, y, s, VAL);
    /* GPU 71°C 2230 MHZ */
    y += line;
    md_stext(cv, x0, y, "GPU", LABEL);
    md_num(s, sizeof(s), v.gpu_c, "°C");
    md_stext(cv, c1, y, s, v.gpu_c < 0 ? LABEL : md_level_col(v.gpu_c, 70, 85));
    md_num(s, sizeof(s), v.gpu_mhz, " MHZ");
    md_stext(cv, c2, y, s, VAL);
    /* FAN 38% */
    y += line;
    md_stext(cv, x0, y, "FAN", LABEL);
    md_num(s, sizeof(s), v.fan_pct, "%");
    md_stext(cv, c1, y, s, v.fan_pct < 0 ? LABEL : md_level_col(v.fan_pct, 70, 90));
}

/* ---- the display layout ---- */
static uint32_t g_md_dx[128], g_md_dy[128];
static void md_init_tiling(void)
{
    for (uint32_t i = 0; i < 128; i++)
    {
        g_md_dx[i] = ((i << 2) & 0x0Cu) ^ ((i << 5) & 0x380u) ^ ((i << 4) & 0x400u) ^ ((i << 6) & 0x800u) ^
                     ((i << 9) & 0xA000u);
        g_md_dy[i] = ((i << 4) & 0x70u) ^ ((i << 5) & 0xF00u) ^ ((i << 9) & 0x1000u) ^ ((i << 8) & 0x4000u);
    }
}
/* a region texel's index in tile-ordered picture arrays (tw tiles a row, MD_TILE_TEXELS each) */
static inline uint32_t md_tile_index(uint32_t x, uint32_t y, uint32_t tw)
{
    return ((y >> 7) * tw + (x >> 7)) * MD_TILE_TEXELS + ((g_md_dx[x & 127] ^ g_md_dy[y & 127]) >> 2);
}
/* a picture blended into the display buffers: its tiles, and its arrays in the display format (md_convert) */
struct md_layer
{
    uint32_t tx0, ty0, tw, th; /* its first tile and tile counts in the display buffer (30 tiles a row) */
    const uint32_t *col;
    const uint8_t *alpha;
    bool hdr;
};

/* the canvas -> the menu arrays in the display format. col: MD_TILES * MD_TILE_TEXELS texels; alpha: as many bytes
 * (HDR only; SDR keeps alpha in the texel's top byte) */
static void md_convert(const uint16_t *cv, uint32_t *col, uint8_t *alpha, bool hdr, uint32_t w = MD_W,
                       uint32_t h = MD_H)
{
    const uint32_t tw = w / 128u;
    for (uint32_t y = 0; y < h; y++)
    {
        const uint16_t *c = cv + (size_t)y * w * 4u;
        uint64_t last_key = ~0ull; /* the previous texel of the row: most of the panel repeats along a row */
        uint32_t last_col = 0;
        uint8_t last_a = 0;
        for (uint32_t x = 0; x < w; x++, c += 4)
        {
            const uint32_t idx = md_tile_index(x, y, tw);
            if (hdr)
            {
                uint64_t key;
                memcpy(&key, c, 8);
                if (key == last_key)
                {
                    col[idx] = last_col;
                    alpha[idx] = last_a;
                    continue;
                }
                last_key = key;
            }
            const uint32_t a8 = ((uint32_t)c[3] * 255u + 32767u) / 65535u;
            if (!hdr)
            {
                uint32_t r = ((uint32_t)c[0] * 255u + 32767u) / 65535u, g = ((uint32_t)c[1] * 255u + 32767u) / 65535u,
                         b = ((uint32_t)c[2] * 255u + 32767u) / 65535u;
                col[idx] = r | (g << 8) | (b << 16) | (a8 << 24);
                continue;
            }
            if (!a8)
            {
                col[idx] = last_col = 0;
                alpha[idx] = last_a = 0;
                continue;
            }
            /* unpremultiply -> sRGB code -> linear -> BT.2020 -> PQ code, premultiplied again */
            const float inv = 255.f / (float)c[3];
            float lin[3];
            for (int k = 0; k < 3; k++)
            {
                int code = (int)((float)c[k] * inv + 0.5f);
                lin[k] = g_mf_srgb_lin[code < 0 ? 0 : code > 255 ? 255 : code];
            }
            const float l2020[3] = {0.6274f * lin[0] + 0.3293f * lin[1] + 0.0433f * lin[2],
                                    0.0691f * lin[0] + 0.9195f * lin[1] + 0.0114f * lin[2],
                                    0.0164f * lin[0] + 0.0880f * lin[1] + 0.8956f * lin[2]};
            uint32_t pq[3];
            for (int k = 0; k < 3; k++)
            {
                const int i = (int)(md_sqrt(md_clip01(l2020[k])) * 4095.f + 0.5f);
                pq[k] = (uint32_t)g_mf_pq[i > 4095 ? 4095 : i] * a8 / 255u;
            }
            col[idx] = last_col = pq[0] | (pq[1] << 10) | (pq[2] << 20);
            alpha[idx] = last_a = (uint8_t)a8;
        }
    }
}

/* one tile: dst = menu + src * (1 - alpha), 8 texels at a time, streaming stores */
__attribute__((target("avx2"))) static void md_blend_tile_sdr(uint8_t *dst, const uint8_t *src, const uint32_t *col)
{
    const __m256i z = _mm256_setzero_si256(), k256 = _mm256_set1_epi16(256);
    for (uint32_t i = 0; i < MD_TILE_TEXELS; i += 8)
    {
        const __m256i d = _mm256_load_si256((const __m256i *)(src + i * 4u));
        const __m256i s = _mm256_load_si256((const __m256i *)(col + i));
        if (_mm256_testz_si256(s, s)) /* nothing of the menu here */
        {
            _mm256_stream_si256((__m256i *)(dst + i * 4u), d);
            continue;
        }
        const __m256i slo = _mm256_unpacklo_epi8(s, z), shi = _mm256_unpackhi_epi8(s, z);
        __m256i alo = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(slo, 0xFF), 0xFF);
        __m256i ahi = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(shi, 0xFF), 0xFF);
        alo = _mm256_sub_epi16(_mm256_sub_epi16(k256, alo), _mm256_srli_epi16(alo, 7)); /* 256 - a - a/128 */
        ahi = _mm256_sub_epi16(_mm256_sub_epi16(k256, ahi), _mm256_srli_epi16(ahi, 7));
        const __m256i dlo = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_unpacklo_epi8(d, z), alo), 8);
        const __m256i dhi = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_unpackhi_epi8(d, z), ahi), 8);
        _mm256_stream_si256((__m256i *)(dst + i * 4u), _mm256_adds_epu8(_mm256_packus_epi16(dlo, dhi), s));
    }
}
__attribute__((target("avx2"))) static void md_blend_tile_hdr(uint8_t *dst, const uint8_t *src, const uint32_t *col,
                                                               const uint8_t *alpha)
{
    const __m256i m10 = _mm256_set1_epi32(0x3ff), k256 = _mm256_set1_epi32(256),
                  top = _mm256_set1_epi32((int)0xC0000000u);
    for (uint32_t i = 0; i < MD_TILE_TEXELS; i += 8)
    {
        const __m256i d = _mm256_load_si256((const __m256i *)(src + i * 4u));
        const __m256i a = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(alpha + i)));
        if (_mm256_testz_si256(a, a))
        {
            _mm256_stream_si256((__m256i *)(dst + i * 4u), d);
            continue;
        }
        const __m256i s = _mm256_load_si256((const __m256i *)(col + i));
        const __m256i ia = _mm256_sub_epi32(_mm256_sub_epi32(k256, a), _mm256_srli_epi32(a, 7));
        __m256i out = _mm256_and_si256(d, top);
        for (int sh = 0; sh < 30; sh += 10)
        {
            const __m256i dc = _mm256_and_si256(_mm256_srli_epi32(d, sh), m10);
            const __m256i sc = _mm256_and_si256(_mm256_srli_epi32(s, sh), m10);
            const __m256i c =
                _mm256_min_epu32(_mm256_add_epi32(_mm256_srli_epi32(_mm256_mullo_epi32(dc, ia), 8), sc), m10);
            out = _mm256_or_si256(out, _mm256_slli_epi32(c, sh));
        }
        _mm256_stream_si256((__m256i *)(dst + i * 4u), out);
    }
}
__attribute__((target("avx2"))) static void md_copy_tile(uint8_t *dst, const uint8_t *src)
{
    for (uint32_t o = 0; o < 65536u; o += 128)
    {
        const __m256i a = _mm256_load_si256((const __m256i *)(src + o));
        const __m256i b = _mm256_load_si256((const __m256i *)(src + o + 32));
        const __m256i c = _mm256_load_si256((const __m256i *)(src + o + 64));
        const __m256i e = _mm256_load_si256((const __m256i *)(src + o + 96));
        _mm256_stream_si256((__m256i *)(dst + o), a);
        _mm256_stream_si256((__m256i *)(dst + o + 32), b);
        _mm256_stream_si256((__m256i *)(dst + o + 64), c);
        _mm256_stream_si256((__m256i *)(dst + o + 96), e);
    }
}
/* a whole frame (bytes: whole tiles, 30 to a row) into a display buffer, each layer blended into its tiles on the way
 * (layers do not overlap) */
static void md_copy_frame(void *dst, const void *src, size_t bytes, const md_layer *ly, int nly)
{
    const size_t tiles = bytes / 65536u;
    for (size_t t = 0; t < tiles; t++)
    {
        uint8_t *d = (uint8_t *)dst + t * 65536u;
        const uint8_t *s = (const uint8_t *)src + t * 65536u;
        const uint32_t tx = (uint32_t)(t % MD_BUF_TPR), ty = (uint32_t)(t / MD_BUF_TPR);
        const md_layer *l = nullptr;
        for (int i = 0; i < nly && !l; i++)
            if (ly[i].col && tx >= ly[i].tx0 && tx < ly[i].tx0 + ly[i].tw && ty >= ly[i].ty0 &&
                ty < ly[i].ty0 + ly[i].th)
                l = &ly[i];
        if (l)
        {
            const size_t k = (size_t)(ty - l->ty0) * l->tw + (tx - l->tx0);
            if (l->hdr)
                md_blend_tile_hdr(d, s, l->col + k * MD_TILE_TEXELS, l->alpha + k * MD_TILE_TEXELS);
            else
                md_blend_tile_sdr(d, s, l->col + k * MD_TILE_TEXELS);
        }
        else
            md_copy_tile(d, s);
    }
    if (tiles * 65536u < bytes)
        memcpy((uint8_t *)dst + tiles * 65536u, (const uint8_t *)src + tiles * 65536u, bytes - tiles * 65536u);
    _mm_sfence();
}
