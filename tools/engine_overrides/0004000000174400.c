#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* what the record pass changes of its own state is put back before each image's record pass as the step's own found
 * it, and after the last as the step left it: the 2D sprites' count (0x009567E0), nngx's state (0x00AC9FE0, its
 * list-running flag aside: the interrupts' thread clears it) and the display object. Nothing else of the static data:
 * other threads' stacks and the interrupts' counters live there, and in real time those threads run meanwhile (put
 * back whole, a thread's stack was overwritten, its PC in the data: the game froze); nor nngx's critical section
 * 0x00AE4740, held by the step before's list run while the record pass began (put back, the next pass waited for it
 * forever) */
enum { PMD_DISPLAY_PTR = 0x00956934u, PMD_DISPLAY_SIZE = 0x0003C000u, PMD_REGIONS = 3, PMD_SNAP = 4u + 0x300u + PMD_DISPLAY_SIZE,
       PMD_SPANS = 1024, PMD_RUNNING_AT = 4u + 0x11u };
static uint32_t g_pmd_region[PMD_REGIONS][2] = {{0x009567E0u, 4u}, {0x00AC9FE0u, 0x300u}, {0u, PMD_DISPLAY_SIZE}}; /* the display object's: set each step */
static uint8_t g_pmd_before[PMD_SNAP], g_pmd_after[PMD_SNAP];
static uint32_t g_pmd_span[PMD_SPANS][2], g_pmd_nspans = 0u, g_pmd_spans_ok = 0u;
static void pmd_snap(Context *ctx, uint8_t *snap) { /* the regions laid end to end */
    for (uint32_t r = 0, at = 0; r < PMD_REGIONS; at += g_pmd_region[r][1], ++r)
        memcpy(snap + at, FASTMEM(ctx) + g_pmd_region[r][0], g_pmd_region[r][1]);
}
/* the bytes changed since the record pass began, by spans: the record pass's writes and the frame's (it clears what
 * the step's logic set for the draw, a layer's parts among them) */
static void pmd_spans(void) {
    g_pmd_nspans = 0u;
    for (uint32_t i = 0; i < PMD_SNAP && g_pmd_spans_ok; ++i) {
        if (g_pmd_after[i] == g_pmd_before[i] || i == PMD_RUNNING_AT) continue;
        if (g_pmd_nspans && i - g_pmd_span[g_pmd_nspans - 1u][1] <= 16u) { g_pmd_span[g_pmd_nspans - 1u][1] = i + 1u; continue; }
        if (g_pmd_nspans == PMD_SPANS) g_pmd_spans_ok = 0u;
        else g_pmd_span[g_pmd_nspans][0] = i, g_pmd_span[g_pmd_nspans][1] = i + 1u, ++g_pmd_nspans;
    }
}
static uint8_t *pmd_at(Context *ctx, uint32_t i) { /* snapshot offset -> the game's byte */
    uint32_t r = 0;
    while (i >= g_pmd_region[r][1]) i -= g_pmd_region[r][1], ++r;
    return FASTMEM(ctx) + g_pmd_region[r][0] + i;
}

/*
 * Pokemon Super Mystery Dungeon (EUR, 0004000000174400) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * Spike Chunsoft's engine over nngx (SDK 2012, Mario Tennis Open's): one step (30 a second) of the main tick f_006D7550:
 * the scene's record pass f_006502F4 (called at 0x006D76A0) writes the scene's parts into the bound list (nngx state
 * 0x00AC9FE0, +0x9C), each saved (nngxStartCmdlistSave 0x00790734); then the frame f_0066C5A4 (through f_00650398)
 * composes the step's list: f_00665BE4, then layer by layer f_00665610 (the saved parts copied in their order, the
 * camera's matrices), f_0066665C (the screens' transfers), and ends the step in f_00665ECC (called at 0x0066C7DC on
 * every path): the list before waited for (nngxWaitCmdlistDone 0x0024E154), the pictures swapped, the refreshes waited,
 * the step's list run (nngxRunCmdlist 0x00790248, at 0x00666174), the other list bound.
 *
 * Here the record pass runs once per image shown. The step's own image first, where the console draws it, the calls the
 * frame makes from its begin f_00665BE4 to its end kept (function, r0-r3); then, at the step end, the images before
 * it: the record pass and those calls again by nested calls, each image after the one before in the list's command
 * buffer, its requests after the step's own (kept, then left out of the list); then all put back as the step's own
 * draw left it (the list's header, the command cursor 0x00941B74, nngx's flags). At the step's run, past the game's wait
 * for the display's refresh, the images before the last are run from their requests (native 80: none of their
 * interrupts given to the game, as the console never drew them) and shown through the host's queue (native 54, r0 7);
 * the step's own picture is shown (without waiting: its list waited for at the step end, where the game waits for it,
 * the game's own wait then left out) when the next step's draw begins. The 2D is drawn once a step (the text it builds
 * is the step's own pass's, its fades move on at each draw): in the images before the last, none is drawn and the 2D
 * layers (0xA top, 0x12 bottom) are the step's own requests; so is any layer that gives nothing in them (the intro's
 * light, layers 0xD, 5, 0x11: the game records them once a step). The host places each matrix the
 * game sends (natives 21 and 22) where it is at the image's time, and blends what the list holds besides (mode 10).
 * Before (bench-ref/avant-manques/0004000000174400.c.avant-redessin-smd): the finished list replayed (mode 3).
 *
 * shortcut: the frame's calls are replayed with their registers only: a value the frame stores between two calls is
 * seen at its last value by both (the frame's second path, 0x0066C8C4, sets its layers' colours so).
 * In an image before the last: every request but the bottom screen's transfer (the last bottom picture made is shown,
 * native 75; the right eye's transfer the host leaves out with the 3D slider down).
 */

enum {
    PMD_G_NNGX = 0x00AC9FE0u, PMD_CURSOR = 0x00941B74u, PMD_RECORD = 0x006502F4u, PMD_RECORD_LR = 0x006D76A4u,
    PMD_FRAME = 0x0066C5A4u, PMD_FRAME_END = 0x0066CC30u, PMD_STEP_END_LR = 0x0066C7E0u, PMD_RUN_LR = 0x00666178u,
    PMD_WAIT = 0x0024E154u, PMD_SENTINEL = 0x0066C9F8u, PMD_REQS = 64, PMD_REQ_WORDS = 7, PMD_HEADER = 0x60,
    PMD_IMAGES = 8, PMD_CALLS = 64
};

static uint32_t g_pmd_shown = 1u; /* the step's own picture shown (at the wait for its run) */
static uint32_t g_pmd_waited = 0u; /* the step before's list waited for by the step end's override */
static uint32_t g_pmd_inner = 0u; /* the override's own calls: the game's code runs as it is */
static uint32_t g_pmd_draw = 0u;  /* a draw is under way: the matrices sent are the host's to place */
static uint32_t g_pmd_gen = 0u;   /* the draw's number: the ranks below start again at each */
static uint32_t g_pmd_step = 0u;  /* the step's own draw done by the override: its images to add at the step end */
static uint32_t g_pmd_log = 0u;   /* the frame's calls being kept */
static uint32_t g_pmd_off = 2u;   /* SMD_OFF=1: no image added (the step's own as before; to compare) */
static uint32_t g_pmd_rec[2], g_pmd_count = 1u;
static uint32_t g_pmd_calls[PMD_CALLS][5], g_pmd_ncalls = 0u, g_pmd_lost = 0u;
static uint32_t g_pmd_callreq[PMD_CALLS + 1]; /* the list's requests before each of the frame's calls (the step's own) */

static inline int pmd_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = PMD_SENTINEL;
    ctx->thumb = entry & 1u;
    ctx->r[15] = entry & (ctx->thumb ? ~1u : ~3u);
    for (;;) {
        ctx->exit = 0;
        recomp_call(ctx);
        if (ctx->exit == EXIT_BUDGET) {
            ctx->exit = 0;
            ctx->host->svc(ctx, 0xFFu);
            if (ctx->exit) return 0;
            gone = 1;
            continue;
        }
        if (ctx->r[15] == PMD_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            if (gone) ctx->host->svc(ctx, 0xFEu);
            return 1;
        }
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) {
            gone = 1;
            ctx->host->svc(ctx, 0xFEu);
            continue;
        }
        if (ctx->exit) return 0;
        if (gone) ctx->host->svc(ctx, 0xFEu);
    }
}

/* the GX flags of a transfer request, as nngx's list processor makes them from its word r[5] and the two dimensions
 * (Puzzle & Dragons Z's f_001A9E7C) */
static uint32_t pmd_flags(const uint32_t *r) {
    const uint32_t w = r[5], in = r[3], out = r[4];
    uint32_t f = (w >> 6) & 1u;
    if ((out & 0xFFFFu) < (in & 0xFFFFu) || (out >> 16) < (in >> 16)) f |= 4u; else f &= ~4u;
    f = (f & ~0x700u) | ((w << 8) & 0x700u);
    f = (f & ~0x7000u) | ((w << 9) & 0x7000u);
    f = (f & ~0x3000000u) | ((w << 17) & 0x3000000u);
    f = (f & ~0x10000u) | ((w << 7) & 0x10000u);
    f = (f & ~2u) | ((w >> 9) & 2u);
    f = (f & ~0x20u) | ((w >> 6) & 0x20u);
    return f;
}

/* a request of the list as the GPU queue's own (id, its 7 words); 0: not one of the known ones */
static int pmd_job(const uint32_t *r, uint32_t *j) {
    for (uint32_t w = 0; w < 8u; ++w) j[w] = 0u;
    switch (r[0] & 0xFFu) {
    case 1u:
        j[0] = 0x01u, j[1] = r[1], j[2] = r[2];
        return 1;
    case 2u:
        j[0] = 0x02u;
        j[1] = r[1], j[2] = r[2], j[3] = r[1] ? r[1] + (r[3] & 0x7FFFFFu) : 0u;
        j[4] = r[4], j[5] = r[5], j[6] = r[4] ? r[4] + (r[6] & 0x7FFFFFu) : 0u;
        j[7] = (r[1] ? 1u | (r[3] >> 23) << 8 : 0u) | (r[4] ? 1u | (r[6] >> 23) << 8 : 0u) << 16;
        return 1;
    case 3u:
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = pmd_flags(r);
        return 1;
    }
    return 0;
}

/* the images before the last, drawn into the list's command buffer past the step's own commands, their requests
 * kept here until the step's list starts */
static uint32_t g_pmd_kept[PMD_IMAGES][PMD_REQS * PMD_REQ_WORDS], g_pmd_kept_n[PMD_IMAGES];
static uint32_t g_pmd_pending = 0u;

/* the jobs of an image before the last: its requests, every one but the bottom screen's transfer; 0: not the kind laid
 * out, or no top screen's picture (a loading) */
static uint32_t g_pmd_jobs[PMD_REQS][8];
static uint32_t pmd_jobs(const uint32_t *reqs, uint32_t n) {
    uint32_t nj = 0u, tops = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = reqs + i * PMD_REQ_WORDS;
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) continue; /* the bottom screen's */
        if (!pmd_job(r, g_pmd_jobs[nj])) return 0u;
        ++nj;
        tops += top;
    }
    return tops ? nj : 0u;
}

/* the matrices a draw writes into the list (tools/ctrn.py's natives 21 and 22), given to the host while a draw is
 * under way: a 3x4 and a 4x4 matrix written after their index command (r0 the list's place, r1 the matrix, r2 the
 * command). A matrix copied on the stack has no address of its own: named by the call that sends it and its rank
 * among that call's in this draw. shortcut: an object appearing or leaving shifts the ranks of its call site. */
enum { PMD_NAMES = 1024 };
static uint32_t g_pmd_call_lr[PMD_NAMES], g_pmd_call_gen[PMD_NAMES], g_pmd_call_n[PMD_NAMES];
static uint32_t pmd_stack_name(uint32_t lr) {
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (PMD_NAMES - 1u)) {
        if (g_pmd_call_gen[h] != g_pmd_gen) g_pmd_call_gen[h] = g_pmd_gen, g_pmd_call_lr[h] = lr, g_pmd_call_n[h] = 0u;
        else if (g_pmd_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_pmd_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}
static void pmd_matrix(Context *ctx, uint32_t pc, uint32_t native) {
    if (g_pmd_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? pmd_stack_name(ctx->r[14]) : 0u;
        if (key && native == 22u) { /* no keyed 4x4 native (77 writes a 3x4): the game's own copy, not placed */
            CALL(RECOMP_ORIGINAL(0x00318E0C));
            return;
        }
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : native;
        SVC(pc, 0xF0u);
        if (ctx->r[12] != 0) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    if (pc == 0x00318DD0u) CALL(RECOMP_ORIGINAL(0x00318DD0));
    else CALL(RECOMP_ORIGINAL(0x00318E0C));
}
RECOMP_OVERRIDE(0x00318DD0) { pmd_matrix(ctx, 0x00318DD0u, 21u); }
RECOMP_OVERRIDE(0x00318E0C) { pmd_matrix(ctx, 0x00318E0Cu, 22u); }

/* the frame's calls from its begin to its step end, kept with their registers (the step's own draw only) */
static void pmd_keep(Context *ctx, uint32_t fn) {
    const uint32_t lr = ctx->r[14];
    if (fn == 0x00665BE4u && g_pmd_step && !g_pmd_inner && lr > PMD_FRAME && lr < PMD_FRAME_END) g_pmd_log = 1u, g_pmd_ncalls = 0u;
    if (!g_pmd_log || g_pmd_inner || lr <= PMD_FRAME || lr >= PMD_FRAME_END) return;
    if (g_pmd_ncalls == PMD_CALLS) {
        g_pmd_lost = 1u;
        return;
    }
    uint32_t *c = g_pmd_calls[g_pmd_ncalls++];
    c[0] = fn, c[1] = ctx->r[0], c[2] = ctx->r[1], c[3] = ctx->r[2], c[4] = ctx->r[3];
    const uint32_t l = mem_read32(ctx, PMD_G_NNGX + 0x9Cu);
    g_pmd_callreq[g_pmd_ncalls - 1u] = l ? mem_read32(ctx, l + 0x20u) : 0u;
}
RECOMP_OVERRIDE(0x00665BE4) { pmd_keep(ctx, 0x00665BE4u); CALL(RECOMP_ORIGINAL(0x00665BE4)); }
RECOMP_OVERRIDE(0x006E81AC) { pmd_keep(ctx, 0x006E81ACu); CALL(RECOMP_ORIGINAL(0x006E81AC)); }
RECOMP_OVERRIDE(0x006E81B8) { pmd_keep(ctx, 0x006E81B8u); CALL(RECOMP_ORIGINAL(0x006E81B8)); }
RECOMP_OVERRIDE(0x00665610) { pmd_keep(ctx, 0x00665610u); CALL(RECOMP_ORIGINAL(0x00665610)); }
RECOMP_OVERRIDE(0x00665C4C) { pmd_keep(ctx, 0x00665C4Cu); CALL(RECOMP_ORIGINAL(0x00665C4C)); }
RECOMP_OVERRIDE(0x0066665C) { pmd_keep(ctx, 0x0066665Cu); CALL(RECOMP_ORIGINAL(0x0066665C)); }
RECOMP_OVERRIDE(0x00790474) { pmd_keep(ctx, 0x00790474u); CALL(RECOMP_ORIGINAL(0x00790474)); }
RECOMP_OVERRIDE(0x0066DD0C) { pmd_keep(ctx, 0x0066DD0Cu); CALL(RECOMP_ORIGINAL(0x0066DD0C)); }
RECOMP_OVERRIDE(0x0066DD1C) { pmd_keep(ctx, 0x0066DD1Cu); CALL(RECOMP_ORIGINAL(0x0066DD1C)); }
RECOMP_OVERRIDE(0x0066DD2C) { pmd_keep(ctx, 0x0066DD2Cu); CALL(RECOMP_ORIGINAL(0x0066DD2C)); }
RECOMP_OVERRIDE(0x0066DCDC) { pmd_keep(ctx, 0x0066DCDCu); CALL(RECOMP_ORIGINAL(0x0066DCDC)); }
RECOMP_OVERRIDE(0x0066737C) { pmd_keep(ctx, 0x0066737Cu); CALL(RECOMP_ORIGINAL(0x0066737C)); }
RECOMP_OVERRIDE(0x0066765C) { pmd_keep(ctx, 0x0066765Cu); CALL(RECOMP_ORIGINAL(0x0066765C)); }


/* The step's 2D requests (queued by the game's logic in its 2D object [0x00956914+0x1C], their count at +0x100C, each
 * at +0xC + 4 i) are released at the end of the record pass by f_0065361C (its tail jump, inside the same translated
 * block: no override there): each one's f_00247250(request, 1) (at 0x0065364C), then the count set to 0. While the
 * override draws, those releases are held back and the count put back, so that every image draws the same requests;
 * once the step's images are drawn, f_0065361C releases them. */
enum { PMD_2D = 0x00956914u + 0x1Cu, PMD_2D_COUNT = 0x100Cu, PMD_2D_RELEASE_LR = 0x00653650u };
static uint32_t g_pmd_2d = 0u, g_pmd_2d_n = 0u; /* the 2D object and its requests' count, while held back */
RECOMP_OVERRIDE(0x00247250) {
    if (g_pmd_inner && ctx->r[14] == PMD_2D_RELEASE_LR) {
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x00247250));
}
static void pmd_2d_keep(Context *ctx) { /* before a record pass by the override: the requests as the logic left them */
    if (g_pmd_2d) mem_write32(ctx, g_pmd_2d + PMD_2D_COUNT, g_pmd_2d_n);
}
static int pmd_released(Context *ctx) {
    if (!g_pmd_2d) return 1;
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], lr = ctx->r[14];
    mem_write32(ctx, g_pmd_2d + PMD_2D_COUNT, g_pmd_2d_n);
    ctx->r[0] = g_pmd_2d;
    g_pmd_2d = 0u;
    const int ok = pmd_call_arm(ctx, 0x0065361Cu);
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[14] = lr;
    return ok;
}

/* the scene's record pass (the main tick calls it at 0x006D76A0): the step's own image, drawn where the console draws
 * it, as the first of the step's */
enum { PMD_FX = 8 };
static uint32_t g_pmd_fx[PMD_FX][2], g_pmd_nfx = 0u, g_pmd_adding = 0u;
/* the lights the step's logic sets (f_0066C44C: the light's parameters, a word then 20 floats, copied into its slot,
 * its flag at +0x3C74 set), which the frame's end clears once drawn: a layer of lights (kind 0xF, f_006738C4) draws
 * nothing without them. Set again before each image's record pass, their floats where they are at the image's time
 * (between the step before's and the step's, as the host places the matrices; a light the step before did not set:
 * the step's), and as the step left them after the last */
enum { PMD_LIGHTS = 8, PMD_LIGHT_FLAG = 0x3C74u, PMD_LIGHT_SLOT = 0x3BCCu, PMD_LIGHT_WORDS = 21 };
static uint32_t g_pmd_light[PMD_LIGHTS][2], g_pmd_nlights = 0u, g_pmd_lit_before[PMD_LIGHTS], g_pmd_nlit_before = 0u;
static float g_pmd_light_from[PMD_LIGHTS][PMD_LIGHT_WORDS], g_pmd_light_to[PMD_LIGHTS][PMD_LIGHT_WORDS];
static uint8_t g_pmd_light_moves[PMD_LIGHTS];
static float pmd_f(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }
static uint32_t pmd_bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
static void pmd_lights(Context *ctx, uint8_t on, float alpha) { /* alpha < 0: as the step left them */
    for (uint32_t k = 0; k < g_pmd_nlights; ++k) {
        mem_write8(ctx, g_pmd_light[k][0], on);
        for (uint32_t w = 1; w < PMD_LIGHT_WORDS; ++w) {
            const float a = g_pmd_light_from[k][w], b = g_pmd_light_to[k][w];
            mem_write32(ctx, g_pmd_light[k][1] + w * 4u, pmd_bits(alpha >= 0.0f && g_pmd_light_moves[k] ? a + (b - a) * alpha : b));
        }
    }
}
static void pmd_lights_done(void) { /* the step's lights: the step before's for the next; its effects forgotten */
    g_pmd_nfx = 0u;
    for (uint32_t k = 0; k < g_pmd_nlights; ++k) g_pmd_lit_before[k] = g_pmd_light[k][0];
    g_pmd_nlit_before = g_pmd_nlights, g_pmd_nlights = 0u;
}
RECOMP_OVERRIDE(0x0066C44C) {
    const uint32_t flag = ctx->r[0] + PMD_LIGHT_FLAG + ctx->r[2], slot = ctx->r[0] + PMD_LIGHT_SLOT + ctx->r[2] * PMD_LIGHT_WORDS * 4u;
    uint32_t k = 0;
    while (k < g_pmd_nlights && g_pmd_light[k][0] != flag) ++k;
    const int mine = !g_pmd_inner && k < PMD_LIGHTS;
    if (mine) {
        if (k == g_pmd_nlights) {
            g_pmd_light[k][0] = flag, g_pmd_light[k][1] = slot, ++g_pmd_nlights;
            for (uint32_t w = 0; w < PMD_LIGHT_WORDS; ++w) g_pmd_light_from[k][w] = pmd_f(mem_read32(ctx, slot + w * 4u));
            g_pmd_light_moves[k] = 0u;
            for (uint32_t b = 0; b < g_pmd_nlit_before; ++b) g_pmd_light_moves[k] |= g_pmd_lit_before[b] == flag;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0066C44C));
    if (mine)
        for (uint32_t w = 0; w < PMD_LIGHT_WORDS; ++w) g_pmd_light_to[k][w] = pmd_f(mem_read32(ctx, slot + w * 4u));
}

/* the effects' manager ([0x009674D8]) keeps for each of its renderers the items the step's logic gave it to draw (a
 * list at +0x50 + n * 12: begin, end), which f_00193D34 draws and then empties (end = begin, the items left as they
 * are): the intro's halo (layers 5 and 0x11). In an image before the last, the list as the step's draw found it */
RECOMP_OVERRIDE(0x00193D34) {
    const uint32_t list = ctx->r[0] + ctx->r[1] * 12u + 0x50u;
    uint32_t k = 0;
    while (k < g_pmd_nfx && g_pmd_fx[k][0] != list) ++k;
    if (!g_pmd_adding && k < PMD_FX) {
        g_pmd_fx[k][0] = list, g_pmd_fx[k][1] = mem_read32(ctx, list + 4u);
        if (k == g_pmd_nfx) ++g_pmd_nfx;
    } else if (g_pmd_adding && k < g_pmd_nfx && mem_read32(ctx, list + 4u) == mem_read32(ctx, list))
        mem_write32(ctx, list + 4u, g_pmd_fx[k][1]);
    CALL(RECOMP_ORIGINAL(0x00193D34));
}

/* the effects' particles: f_007D8500 and f_007D8308 build a particle's four corners (r2) at each draw, from what the
 * step's logic left in it once a step: its age (+0x14, 16.16), life left, scale, turn (+0x5C), places and alphas, from
 * +0x18 to +0x1D0 (its last word: the colours' scale, f_007D6824). A particle keeps its slot from a step to the next (the intro's halo: 18 to 25 of them, turning). In
 * an image before the last, each one the step before drew too (its age one step older) has each of its floats that
 * moved put where it was at the image's time, between the step before's and the step's, then given back (a word that
 * is no float of a sane size, a pointer or a count, left as it is); one born this step is drawn as the step left it */
/* +0xFC: its texture's pattern, a float that wraps (the halo's: 4 patterns, 0.833 back a step), left as the step left it:
 * the pattern changes once a step, as on the console */
enum { PMD_PTCL = 1024, PMD_PTCL_AGE = 0x14u, PMD_PTCL_FROM = 0x18u, PMD_PTCL_F = (0x1D4 - 0x18) / 4, PMD_PTCL_TURN = 0x5Cu,
       PMD_PTCL_PATTERN = 0xFCu };
#define g_pmd_ptcl_at(f) (PMD_PTCL_FROM + (f) * 4u)
static int pmd_sane(float x) { const float m = fabsf(x); return x == 0.0f || (m >= 1e-6f && m <= 1e5f); }
struct pmd_ptcl { uint32_t addr, step[2], age[2], v[2][PMD_PTCL_F]; }; /* [1]: the step's, [0]: the step before's */
static struct pmd_ptcl g_pmd_ptcl[PMD_PTCL];
static uint32_t g_pmd_stepno = 0u;
static float g_pmd_alpha = 1.0f, g_pmd_own_alpha = 1.0f; /* the image's place; the step's own image's (the host shows it
                                                          * before the step's time when the step's images do not fill it) */
/* before the build: the particle's values kept (the step's own draw) or placed at the image's time; 1: to give back */
static int pmd_ptcl_in(Context *ctx, struct pmd_ptcl **out) {
    const uint32_t p = ctx->r[2], age = mem_read32(ctx, p + PMD_PTCL_AGE);
    struct pmd_ptcl *e = *out = &g_pmd_ptcl[(p >> 7) & (PMD_PTCL - 1u)];
    if (!g_pmd_adding) { /* the step's own draw: its values kept, the step before's moved down */
        if (e->addr != p) memset(e, 0, sizeof *e), e->addr = p;
        if (e->step[1] != g_pmd_stepno) {
            e->step[0] = e->step[1], e->age[0] = e->age[1];
            memcpy(e->v[0], e->v[1], sizeof e->v[0]);
        }
        e->step[1] = g_pmd_stepno, e->age[1] = age;
        for (uint32_t f = 0; f < PMD_PTCL_F; ++f) e->v[1][f] = mem_read32(ctx, p + g_pmd_ptcl_at(f));
        if (g_pmd_own_alpha >= 0.999f) return 0;
    }
    if (e->addr != p || e->step[1] != g_pmd_stepno || e->age[1] != age) return 0;
    const float t = g_pmd_adding ? g_pmd_alpha : g_pmd_own_alpha;
    if (e->step[0] + 1u != g_pmd_stepno || age <= e->age[0] || age - e->age[0] > 0x40000u) {
        /* born since the step before (young, no place a step ago): faded in over the step's images, its corners'
         * alphas (+0xC4, +0xD4, +0xE4, +0xF4, f_007D6824) at the image's place, not all there from the step's first */
        if (age > 0x20000u) return 0;
        for (uint32_t a = 0xC4u; a <= 0xF4u; a += 0x10u) {
            const float v = pmd_f(mem_read32(ctx, p + a));
            if (pmd_sane(v)) mem_write32(ctx, p + a, pmd_bits(v * t));
        }
        return 1;
    }
    /* its age too (16.16): what the game takes its animations from (scale, colour, texture) */
    mem_write32(ctx, p + PMD_PTCL_AGE, e->age[0] + (uint32_t)((float)(age - e->age[0]) * t + 0.5f));
    for (uint32_t f = 0; f < PMD_PTCL_F; ++f) {
        const float a = pmd_f(e->v[0][f]), b = pmd_f(e->v[1][f]);
        if (e->v[0][f] != e->v[1][f] && g_pmd_ptcl_at(f) != PMD_PTCL_PATTERN && pmd_sane(a) && pmd_sane(b) && fabsf(b - a) < (g_pmd_ptcl_at(f) == PMD_PTCL_TURN ? 3.0f : 64.0f))
            mem_write32(ctx, p + g_pmd_ptcl_at(f), pmd_bits(a + (b - a) * t));
    }
    return 1;
}
static void pmd_ptcl_out(Context *ctx, const struct pmd_ptcl *e) {
    mem_write32(ctx, e->addr + PMD_PTCL_AGE, e->age[1]);
    for (uint32_t f = 0; f < PMD_PTCL_F; ++f) mem_write32(ctx, e->addr + g_pmd_ptcl_at(f), e->v[1][f]);
}
/* a particle's six vertices (36 bytes each) go to one of two buffers, the other one at each image: the step's images all
 * run at its end (f_00790248), so the images drawn after one take its buffer again. The vertices each image wrote, kept
 * (slot 0: the step's own, 1 + k: the k-th image before it), put back just before its list runs */
enum { PMD_VALLOC = 0x00967448u, PMD_VIMG = 10, PMD_VBLK = 1024, PMD_VBYTES = 0x40000 };
struct pmd_vimg { uint32_t gen, n, used, at[PMD_VBLK], len[PMD_VBLK]; uint8_t bytes[PMD_VBYTES]; };
static struct pmd_vimg g_pmd_vimg[PMD_VIMG];
static uint32_t g_pmd_vslot = 0u, g_pmd_vout = 0u, g_pmd_vstride = 0u, g_pmd_vgen[PMD_VIMG];
RECOMP_OVERRIDE(0x007D8224) { /* the corners written: where, and the vertices' size */
    if (!g_pmd_vout) g_pmd_vout = ctx->r[1], g_pmd_vstride = mem_read32(ctx, ctx->r[13] + 0xCu);
    CALL(RECOMP_ORIGINAL(0x007D8224));
}
static void pmd_vkeep(Context *ctx) {
    struct pmd_vimg *v = &g_pmd_vimg[g_pmd_vslot];
    if (v->gen != g_pmd_gen) v->gen = g_pmd_gen, v->n = v->used = 0u;
    const uint32_t len = 6u * g_pmd_vstride;
    if (!g_pmd_vout || g_pmd_vstride < 12u || g_pmd_vstride > 64u || v->n == PMD_VBLK || v->used + len > PMD_VBYTES) return;
    v->at[v->n] = g_pmd_vout, v->len[v->n++] = len, v->used += len;
}
/* the vertices as the image's draw left them: its colours and texture places are written after the corners */
static void pmd_vsnap(Context *ctx, uint32_t slot, uint32_t gen) {
    struct pmd_vimg *v = &g_pmd_vimg[slot];
    if (v->gen != gen) return;
    for (uint32_t b = 0, o = 0; b < v->n; o += v->len[b++])
        for (uint32_t i = 0; i < v->len[b]; ++i) v->bytes[o + i] = mem_read8(ctx, v->at[b] + i);
}
/* put back; the words for a quiet job 0x108 (FlushDataCache: the GPU's copy of the bytes taken again, as the game asks
 * after writing them) in job[8], 0: nothing put back */
static uint32_t pmd_vput(Context *ctx, uint32_t slot, uint32_t gen, uint32_t *job) {
    const struct pmd_vimg *v = &g_pmd_vimg[slot];
    if (slot >= PMD_VIMG || v->gen != gen || !v->n) return 0u;
    uint32_t lo = 0xFFFFFFFFu, hi = 0u;
    for (uint32_t b = 0, o = 0; b < v->n; o += v->len[b++]) {
        for (uint32_t i = 0; i < v->len[b]; ++i) mem_write8(ctx, v->at[b] + i, v->bytes[o + i]);
        if (v->at[b] < lo) lo = v->at[b];
        if (v->at[b] + v->len[b] > hi) hi = v->at[b] + v->len[b];
    }
    if (lo < 0x14000000u || hi > 0x1C000000u) return 0u; /* the linear heap only: its physical place known */
    memset(job, 0, 8u * 4u);
    job[0] = 0x108u, job[1] = 0x20000000u + (lo - 0x14000000u), job[2] = hi - lo;
    return 1u;
}
RECOMP_OVERRIDE(0x007D8500) {
    struct pmd_ptcl *e;
    const int back = pmd_ptcl_in(ctx, &e);
    CALL(RECOMP_ORIGINAL(0x007D8500));
    if (back) pmd_ptcl_out(ctx, e);
}
RECOMP_OVERRIDE(0x007D8308) {
    struct pmd_ptcl *e;
    const int back = pmd_ptcl_in(ctx, &e);
    CALL(RECOMP_ORIGINAL(0x007D8308));
    if (back) pmd_ptcl_out(ctx, e);
}
/* its colours and texture coordinates (f_007D6EA4, f_007D6F24) and what follows them (f_007D50DC): written from the same
 * values after its corners, at the same place */
RECOMP_OVERRIDE(0x007D6EA4) {
    struct pmd_ptcl *e;
    const int back = pmd_ptcl_in(ctx, &e);
    CALL(RECOMP_ORIGINAL(0x007D6EA4));
    if (back) pmd_ptcl_out(ctx, e);
}
RECOMP_OVERRIDE(0x007D6F24) {
    struct pmd_ptcl *e;
    const int back = pmd_ptcl_in(ctx, &e);
    CALL(RECOMP_ORIGINAL(0x007D6F24));
    if (back) pmd_ptcl_out(ctx, e);
}
RECOMP_OVERRIDE(0x007D50DC) {
    struct pmd_ptcl *e;
    const int back = pmd_ptcl_in(ctx, &e);
    CALL(RECOMP_ORIGINAL(0x007D50DC));
    if (back) pmd_ptcl_out(ctx, e);
}
/* f_007DAA40 / f_007DAA8C: a particle's corners built (f_007D8308 / f_007D8500), its last two vertices copied from
 * them (f_007DA9FC): its six vertices as the image leaves them */
RECOMP_OVERRIDE(0x007DAA40) {
    g_pmd_vout = 0u;
    CALL(RECOMP_ORIGINAL(0x007DAA40));
    pmd_vkeep(ctx);
}
RECOMP_OVERRIDE(0x007DAA8C) {
    g_pmd_vout = 0u;
    CALL(RECOMP_ORIGINAL(0x007DAA8C));
    pmd_vkeep(ctx);
}

RECOMP_OVERRIDE(0x006502F4) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], saved_lr = ctx->r[14];
    if (g_pmd_inner || saved_lr != PMD_RECORD_LR) {
        CALL(RECOMP_ORIGINAL(0x006502F4));
        return;
    }
    if (g_pmd_off == 2u) {
        const char *off = getenv("SMD_OFF");
        g_pmd_off = off && off[0] == '1';
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x006502F4u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[14] = saved_lr;
    if (!pmd_released(ctx)) return;
    g_pmd_step = 0u, g_pmd_log = 0u, g_pmd_draw = 0u;
    if (!enabled || !mem_read32(ctx, PMD_G_NNGX + 0x9Cu)) {
        CALL(RECOMP_ORIGINAL(0x006502F4));
        return;
    }
    /* the step before's list waited for and its picture shown before this step's images begin (the game waits for it at
     * the step end, after this draw): the host reads that list as the step's last, not as one of this step's images */
    if (!g_pmd_shown) {
        g_pmd_shown = 1u;
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x006502F4u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x006502F4u, 0xF0u);
    }
    ctx->r[0] = 10u; /* the game draws every image, the host blends what the list holds but the matrices it placed */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x006502F4u, 0xF0u);
    g_pmd_count = ctx->r[0] ? (ctx->r[0] < PMD_IMAGES ? ctx->r[0] : PMD_IMAGES) : 1u;
    if (g_pmd_off) g_pmd_count = 1u;
    ctx->r[0] = g_pmd_count - 1u;
    ctx->r[1] = g_pmd_count;
    ctx->r[12] = 52u;
    SVC(0x006502F4u, 0xF0u);
    g_pmd_own_alpha = g_pmd_count > 1u ? pmd_f(ctx->r[0]) : 1.0f; /* the step's own image's place: its particles there too */
    if (!(g_pmd_own_alpha > 0.0f && g_pmd_own_alpha < 1.0f)) g_pmd_own_alpha = 1.0f;
    ++g_pmd_gen, ++g_pmd_stepno;
    g_pmd_inner = 1u, g_pmd_draw = 1u;
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = ctx->r[3] = 0u;
    g_pmd_region[2][0] = mem_read32(ctx, PMD_DISPLAY_PTR);
    if (g_pmd_count > 1u && g_pmd_region[2][0]) pmd_snap(ctx, g_pmd_before);
    g_pmd_2d = mem_read32(ctx, PMD_2D);
    g_pmd_2d_n = g_pmd_2d ? mem_read32(ctx, g_pmd_2d + PMD_2D_COUNT) : 0u;
    const int recorded = pmd_call_arm(ctx, PMD_RECORD);
    g_pmd_own_alpha = 1.0f; /* any other draw: as the step left its particles */
    if (!recorded) return;
    g_pmd_inner = 0u;
    pmd_2d_keep(ctx);
    g_pmd_spans_ok = g_pmd_count > 1u && g_pmd_region[2][0];
    g_pmd_rec[0] = a0, g_pmd_rec[1] = a1;
    if (g_pmd_count < 2u && !pmd_released(ctx)) return;
    g_pmd_step = 1u; /* the frame composes the step's list now (its matrices placed too), its calls kept */
    RETURN_TO(saved_lr);
}

/* the 2D layers: the top screen's 0xA (f_00665610, or f_00665C4C on the frame's second path), the bottom's 0x12
 * (f_0066765C) */
static int pmd_layer_2d(const uint32_t *call) {
    return ((call[0] == 0x00665610u || call[0] == 0x00665C4Cu) && call[2] == 0xAu) || (call[0] == 0x0066765Cu && call[2] == 0x12u);
}

/* the step end (called by the frame at 0x0066C7DC): the step's own list composed; the images before it drawn after it */
RECOMP_OVERRIDE(0x00665ECC) {
    const uint32_t saved_lr = ctx->r[14];
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
    const uint32_t step = g_pmd_step && g_pmd_log && !g_pmd_lost && g_pmd_spans_ok && saved_lr == PMD_STEP_END_LR && !g_pmd_inner;
    g_pmd_step = 0u, g_pmd_log = 0u, g_pmd_lost = 0u, g_pmd_draw = 0u, g_pmd_pending = 0u;
    const uint32_t list = mem_read32(ctx, PMD_G_NNGX + 0x9Cu);
    if (!step || g_pmd_count < 2u || !list) {
        pmd_lights_done();
        if (!pmd_released(ctx)) return;
        CALL(RECOMP_ORIGINAL(0x00665ECC));
        return;
    }
    const uint32_t count = g_pmd_count;
    /* the step before's list waited for here, where the game waits for it (0x00665F50), its own wait then left out:
     * the images drawn below take buffers it may still be reading */
    if (!pmd_call_arm(ctx, PMD_WAIT)) return;
    g_pmd_waited = 1u;
    uint32_t header[PMD_HEADER / 4u];
    for (uint32_t w = 0; w < PMD_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t cursor = mem_read32(ctx, PMD_CURSOR), base = header[1], room = header[2], own_n = header[8];
    const uint8_t n11 = mem_read8(ctx, PMD_G_NNGX + 0x11u), n12 = mem_read8(ctx, PMD_G_NNGX + 0x12u),
                  n18 = mem_read8(ctx, PMD_G_NNGX + 0x18u);
    uint32_t at = (header[3] + 0xFFu) & ~0xFFu; /* where the next image writes its commands */
    uint32_t need = header[3] + 0x100u; /* room for an image: the biggest seen (the step's own first), and some */
    g_pmd_callreq[g_pmd_ncalls] = own_n;
    if (mem_read32(ctx, PMD_DISPLAY_PTR) != g_pmd_region[2][0]) g_pmd_spans_ok = 0u; /* never seen */
    pmd_snap(ctx, g_pmd_after);
    pmd_spans();
    g_pmd_vgen[0] = g_pmd_gen;
    /* the allocator of the effects' vertices ([0x00967448]) gives each image the other of its two halves (+0x14,
     * +0x18): as the step left it after the images below, so that the next step's own takes the half the step's own
     * list (run later, by the GPU's thread) does not read, as on the console */
    const uint32_t valloc = mem_read32(ctx, PMD_VALLOC), vhalf[2] = {valloc ? mem_read32(ctx, valloc + 0x14u) : 0u,
                                                                     valloc ? mem_read32(ctx, valloc + 0x18u) : 0u};
    pmd_vsnap(ctx, 0u, g_pmd_gen);
    g_pmd_adding = 1u;
    for (uint32_t sub = 0; sub + 1u < count && g_pmd_spans_ok && at + need <= room && header[3] == header[5]; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x00665ECCu, 0xF0u);
        const float alpha = pmd_f(ctx->r[0]); /* the image's place between the step before and the step */
        g_pmd_alpha = alpha;
        for (uint32_t k = 0; k < g_pmd_nspans; ++k)
            for (uint32_t i = g_pmd_span[k][0]; i < g_pmd_span[k][1]; ++i)
                *pmd_at(ctx, i) = g_pmd_before[i];
        mem_write32(ctx, list + 0xCu, at), mem_write32(ctx, list + 0x14u, at);
        mem_write32(ctx, PMD_CURSOR, base + at);
        ++g_pmd_gen;
        g_pmd_vslot = 1u + g_pmd_pending < PMD_VIMG - 1u ? 1u + g_pmd_pending : PMD_VIMG - 1u; /* the last: never put back */
        if (g_pmd_vslot < PMD_VIMG - 1u) g_pmd_vgen[g_pmd_vslot] = g_pmd_gen;
        g_pmd_inner = 1u, g_pmd_draw = 1u;
        /* no 2D drawn: its layers are the step's own (below), and its drawing moves the text's fades on */
        if (g_pmd_2d) mem_write32(ctx, g_pmd_2d + PMD_2D_COUNT, 0u);
        pmd_lights(ctx, 1u, alpha);
        ctx->r[0] = g_pmd_rec[0], ctx->r[1] = g_pmd_rec[1], ctx->r[2] = ctx->r[3] = 0u;
        int ok = pmd_call_arm(ctx, PMD_RECORD);
        for (uint32_t c = 0; c < g_pmd_ncalls && ok; ++c) {
            const uint32_t before = mem_read32(ctx, list + 0x20u);
            ctx->r[0] = g_pmd_calls[c][1], ctx->r[1] = g_pmd_calls[c][2], ctx->r[2] = g_pmd_calls[c][3], ctx->r[3] = g_pmd_calls[c][4];
            ok = pmd_call_arm(ctx, g_pmd_calls[c][0]);
            /* a 2D layer: the step's own requests (its recorded 2D list, drawn once a step: the 2D text the game builds
             * for it is gone after the step's own record pass) */
            const uint32_t after = mem_read32(ctx, list + 0x20u), own = g_pmd_callreq[c], n2 = g_pmd_callreq[c + 1u] - own;
            /* a layer the game records once a step (the 2D, its text built for the step's own pass; the intro's light,
             * layers 0xD, 5 and 0x11, nothing in an image after the step's own): the step's own requests */
            if (ok && (pmd_layer_2d(g_pmd_calls[c]) || after == before) && before + n2 <= header[7]) {
                const uint32_t arr = mem_read32(ctx, list + 0x18u);
                for (uint32_t w = 0; w < n2 * PMD_REQ_WORDS; ++w)
                    mem_write32(ctx, arr + (before * PMD_REQ_WORDS + w) * 4u, mem_read32(ctx, arr + (own * PMD_REQ_WORDS + w) * 4u));
                mem_write32(ctx, list + 0x20u, before + n2);
            }
        }
        if (g_pmd_vslot < PMD_VIMG - 1u) pmd_vsnap(ctx, g_pmd_vslot, g_pmd_gen);
        g_pmd_draw = 0u, g_pmd_inner = 0u, g_pmd_vslot = 0u;
        if (!ok) return;
        const uint32_t n = mem_read32(ctx, list + 0x20u), arr = mem_read32(ctx, list + 0x18u), end = mem_read32(ctx, list + 0xCu);
        const uint32_t mine = n > own_n ? n - own_n : 0u;
        uint32_t *kept = g_pmd_kept[g_pmd_pending];
        for (uint32_t i = 0; i < mine && mine <= PMD_REQS; ++i)
            for (uint32_t w = 0; w < PMD_REQ_WORDS; ++w)
                kept[i * PMD_REQ_WORDS + w] = mem_read32(ctx, arr + ((own_n + i) * PMD_REQ_WORDS + w) * 4u);
        mem_write32(ctx, list + 0x20u, own_n);
        mem_write8(ctx, PMD_G_NNGX + 0x12u, n12), mem_write8(ctx, PMD_G_NNGX + 0x18u, n18);
        if (!mine || mine > PMD_REQS || end >= room || !pmd_jobs(kept, mine))
            break; /* not a list laid out as this game's: the images before the last left out */
        g_pmd_kept_n[g_pmd_pending++] = mine;
        if (end - at + 0x100u > need) need = end - at + 0x100u;
        at = (end + 0xFFu) & ~0xFFu;
    }
    /* the bytes the step's record pass changed, as the step left them; nothing else: the other threads (their stacks,
     * the interrupts' counters, in the same region) went on meanwhile */
    for (uint32_t k = 0; k < g_pmd_nspans; ++k)
        for (uint32_t i = g_pmd_span[k][0]; i < g_pmd_span[k][1]; ++i)
            *pmd_at(ctx, i) = g_pmd_after[i];
    g_pmd_adding = 0u;
    if (valloc && mem_read32(ctx, PMD_VALLOC) == valloc)
        mem_write32(ctx, valloc + 0x14u, vhalf[0]), mem_write32(ctx, valloc + 0x18u, vhalf[1]);
    pmd_lights(ctx, 0u, -1.0f);
    pmd_lights_done();
    for (uint32_t w = 0; w < PMD_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
    mem_write32(ctx, PMD_CURSOR, cursor);
    mem_write8(ctx, PMD_G_NNGX + 0x12u, n12), mem_write8(ctx, PMD_G_NNGX + 0x18u, n18);
    if (!pmd_released(ctx)) return;
    ctx->r[0] = count - 1u; /* the host told again: the step's own image is the one under way */
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x00665ECCu, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[14] = saved_lr;
    CALL(RECOMP_ORIGINAL(0x00665ECC));
}

/* nngxRunCmdlist(): the step's list started by the step end (return 0x00666178), past the game's wait for the display's
 * refresh: the images before the step's last run and shown first, then the step's own, its picture shown at the wait
 * for it */
RECOMP_OVERRIDE(0x00790248) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr == PMD_RUN_LR && g_pmd_pending) {
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
        const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
        const uint32_t pending = g_pmd_pending;
        g_pmd_pending = 0u;
        for (uint32_t k = 0; k < pending; ++k) {
            ctx->r[0] = k;
            ctx->r[1] = g_pmd_count;
            ctx->r[12] = 52u;
            SVC(0x00790248u, 0xF0u);
            const uint32_t nj = pmd_jobs(g_pmd_kept[k], g_pmd_kept_n[k]);
            if (1u + k < PMD_VIMG - 1u) { /* its particles' vertices, the lists before run first (a quiet job 0x101) */
                for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, w ? 0u : 0x101u);
                ctx->r[0] = scratch, ctx->r[12] = 80u;
                SVC(0x00790248u, 0xF0u);
                uint32_t job[8];
                if (pmd_vput(ctx, 1u + k, g_pmd_vgen[1u + k], job)) {
                    for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, job[w]);
                    ctx->r[0] = scratch, ctx->r[12] = 80u;
                    SVC(0x00790248u, 0xF0u);
                }
            }
            ctx->r[12] = 75u; /* the bottom screen: the last picture made */
            SVC(0x00790248u, 0xF0u);
            for (uint32_t j = 0; j < nj; ++j) {
                for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_pmd_jobs[j][w]);
                ctx->r[0] = scratch;
                ctx->r[12] = 80u;
                SVC(0x00790248u, 0xF0u);
            }
            ctx->r[12] = 53u; /* subframe_end */
            SVC(0x00790248u, 0xF0u);
            ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
            ctx->r[12] = 54u;
            SVC(0x00790248u, 0xF0u);
        }
        for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, w ? 0u : 0x101u);
        ctx->r[0] = scratch, ctx->r[12] = 80u;
        SVC(0x00790248u, 0xF0u);
        uint32_t job[8];
        if (pmd_vput(ctx, 0u, g_pmd_vgen[0], job)) {
            for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, job[w]);
            ctx->r[0] = scratch, ctx->r[12] = 80u;
            SVC(0x00790248u, 0xF0u);
        }
        ctx->r[0] = g_pmd_count - 1u; /* the step's own image again */
        ctx->r[1] = g_pmd_count;
        ctx->r[12] = 52u;
        SVC(0x00790248u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[14] = saved_lr;
    }
    CALL(RECOMP_ORIGINAL(0x00790248));
    if (saved_lr == PMD_RUN_LR) g_pmd_shown = 0u, g_pmd_waited = 0u;
}

/* nngxWaitCmdlistDone(): the game waits for the step's list in the next step end (return 0x00665F54): its picture is
 * made, shown now (when the record pass has not shown it already) */
RECOMP_OVERRIDE(0x0024E154) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr == 0x00665F54u && g_pmd_waited) g_pmd_waited = 0u;
    else CALL(RECOMP_ORIGINAL(0x0024E154));
    if (saved_lr == 0x00665F54u && !g_pmd_shown) {
        g_pmd_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0024E154u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0024E154u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}
