#include "overrides.h"
#include <stdlib.h>

/* The bottom screen drawn at every image (zero judder: its maps, menus and scrolling backgrounds moved 30 times a
 * second); CTRN_BAS_PAR_PAS=1, and on Android, at the step's last image only, as before (the GPU's cost) */
static int ctrn_bottom_every(void) {
    static int every = -1;
#if defined(__ANDROID__)
    if (every < 0) every = getenv("CTRN_BAS_PAR_PAS") ? atoi(getenv("CTRN_BAS_PAR_PAS")) == 0 : 0;
#else
    if (every < 0) every = !(getenv("CTRN_BAS_PAR_PAS") && atoi(getenv("CTRN_BAS_PAR_PAS")) != 0);
#endif
    return every;
}

/*
 * Luigi's Mansion (EUR, 00040000001D1A00) - the game draws every image itself (Super Mario 3D Land's way), as Ocarina
 * of Time 3D and Majora's Mask 3D
 *
 * Grezzo's gzw: a step (30 a second, the loop f_00105C60) makes the cameras, gives the 2D to the scene (f_00116168),
 * draws the scene, both screens, in one call (f_00115E6C), then calls SwapAndWaitVSync f_002D9F74.
 * Here f_00115E6C is called once per image shown: each but the last is run, waited for and shown at once, the list
 * emptied, the 2D given again; the last is the one the swap shows, after which it does what the game's own does. Each
 * matrix and value sent is put where it is at the image's time while the game reads it.
 * The marks of what is made once a step (models, lights) are taken off for the images after the first, and the actors
 * to draw are forgotten after the last one only.
 * nngx (found by their first words in Mario Party: Island Tour's): state 0x00507318, nngxRunCmdlist 0x00123254,
 * nngxWaitCmdlistDone 0x0011A348, nngxBindCmdlist 0x002D5E98, nngxActiveDisplay 0x002D6448,
 * nngxBindDisplaybuffer 0x002D631C.
 * A step with nothing to place (engine mode off, no list bound) is the game's own image, once.
 */
static inline int lm_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = 0x002D9F78u;
    ctx->r[14] = sentinel;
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
        if (ctx->r[15] == sentinel && !ctx->thumb) {
            ctx->exit = 0;
            if (gone) ctx->host->svc(ctx, 0xFEu);
            return 1;
        }
        /* the translated code came all the way back for the host to carry on from r15 (calls nested too deep, say):
         * carried on here. Returning to the game's loop instead, it ran the rest outside this override and came back
         * to the sentinel, which is no code (New Super Mario Bros. 2 stopped on half its courses that way). */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) {
            gone = 1;
            ctx->host->svc(ctx, 0xFEu);
            continue;
        }
        if (ctx->exit) return 0;
        if (gone) ctx->host->svc(ctx, 0xFEu);
    }
}

/* the nested call spends the caller's budget: at each exit the kernel charges the slice and gives a new one
 * (svc 0xFF); past it, each return comes back here as it would to the host's run loop, which gives it a new
 * slice, uncharged (svc 0xFE): charged, Mario Kart 7's race loading took 0.5 s longer at 144 than with the
 * mode off. An added image's work costs the game's time nothing (set_time_still) */
static inline int lm_call_arm(Context *ctx, uint32_t entry) { return lm_call_arm_inner(ctx, entry); }

/* a display buffer object (app + 0x24 top left, + 0x50 top right, + 0x7C bottom): byte +1 the index, +4 the ids */
static inline int lm_bind(Context *ctx, uint32_t display, uint32_t obj) {
    const int8_t idx = (int8_t)mem_read8(ctx, obj + 1u);
    const uint32_t id = mem_read32(ctx, obj + 4u + (uint32_t)idx * 4u);
    ctx->r[0] = display;
    if (!lm_call_arm(ctx, 0x002D6448u)) return 0; /* nngxActiveDisplay */
    ctx->r[0] = id;
    return lm_call_arm(ctx, 0x002D631Cu);          /* nngxBindDisplaybuffer */
}

static inline int lm_call_vt(Context *ctx, uint32_t app, uint32_t slot) {
    const uint32_t fn = mem_read32(ctx, mem_read32(ctx, app) + slot);
    ctx->r[0] = app;
    return lm_call_arm(ctx, fn);
}

/* ---- the step's images drawn by the game ---- */
enum { LM_SENTINEL = 0x002D9F78u, LM_RENDER = 0x00115E6Cu, LM_G_APP = 0x004BF284u, LM_G_NNGX = 0x00507318u,
       LM_CURSOR = 0x004BF73Cu, LM_PRE = 256u };
static uint32_t g_gzw_draw, g_gzw_sub, g_gzw_count, g_gzw_last; /* between a step's first image and its swap */
static struct {
    uint32_t pre[LM_PRE], pre_n; /* what it wrote into the list before */
    uint8_t list_on;              /* nngx's +0x18 */
} g_gzw_at;

static void gzw_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
}
/* 0x00115E6C: the first image begins, or a further one */
static void gzw_begin(Context *ctx) {
    const uint32_t app = mem_read32(ctx, LM_G_APP);
    if (!g_gzw_draw) {
        const uint32_t cl = mem_read32(ctx, LM_G_NNGX + 0x9Cu);
        gzw_host(ctx, 50u, 0u, 0u); /* engine mode on? (marks it used by the game) */
        if (!(ctx->r[12] && ctx->r[0]) || !mem_read8(ctx, app + 4u) || !cl) return;
        /* the words since the list's last request (+0x14): what it asked before is done by the first image */
        const uint32_t from = mem_read32(ctx, cl + 4u) + mem_read32(ctx, cl + 0x14u);
        g_gzw_at.pre_n = (mem_read32(ctx, LM_CURSOR) - from) / 4u;
        if (g_gzw_at.pre_n > LM_PRE) return; /* never seen: the game's own image, once */
        gzw_host(ctx, 51u, 12u, 0u); /* the game draws every image, one per refresh of the display */
        g_gzw_count = ctx->r[0] ? ctx->r[0] : 1u;
        gzw_host(ctx, 75u, 0u, 0u); /* the host shows the last bottom picture made */
        g_gzw_draw = 1u, g_gzw_sub = 0u;
        for (uint32_t w = 0; w < g_gzw_at.pre_n; ++w) g_gzw_at.pre[w] = mem_read32(ctx, from + w * 4u);
        g_gzw_at.list_on = mem_read8(ctx, LM_G_NNGX + 0x18u);
    }
    gzw_host(ctx, 52u, g_gzw_sub, g_gzw_count);
    g_gzw_last = ctx->r[1];
}

/* the swap of a drawn image, its list closed and bound: run, waited for and shown. 1: the next one is to be drawn, 0: it was the step's last, -1: the thread stopped */
static int gzw_image(Context *ctx, uint32_t cl, uint32_t cl_id, uint32_t swap, uint32_t mask) {
    mem_write8(ctx, LM_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, LM_G_NNGX + 0x12u, 0u);
    if (!lm_call_arm(ctx, 0x00123254u) || !lm_call_arm(ctx, 0x0011A348u)) return -1; /* nngxStartCmdlist, its end waited for */
    gzw_host(ctx, 53u, 0u, 0u);
    const uint32_t swap0 = mem_read32(ctx, swap + 0x14Cu), swap1 = mem_read32(ctx, swap + 0x150u);
    ctx->r[0] = mask;
    if (!lm_call_arm(ctx, 0x0011A1B0u)) return -1; /* nngxSwapbuffers */
    if (!g_gzw_last) mem_write32(ctx, swap + 0x14Cu, swap0), mem_write32(ctx, swap + 0x150u, swap1);
    gzw_host(ctx, 54u, 5u, 0u); /* into the host's queue */
    if (g_gzw_last) {
        g_gzw_draw = 0u;
        return 0;
    }
    gzw_host(ctx, 63u, 0u, 0u); /* the time left before the next image, or straight to the last one when late */
    const uint32_t late = ctx->r[2];
    if (!late && (ctx->r[0] || ctx->r[1])) {
        ctx->host->svc(ctx, 0x0Au); /* svcSleepThread */
        if (ctx->exit) return -1;
    }
    g_gzw_sub = late && g_gzw_sub + 1u < g_gzw_count - 1u ? g_gzw_count - 1u : g_gzw_sub + 1u;
    /* the list emptied, the part written before the images put back */
    mem_write8(ctx, LM_G_NNGX + 0x18u, g_gzw_at.list_on);
    ctx->r[0] = cl_id;
    if (!lm_call_arm(ctx, 0x002D5E98u) || !lm_call_arm(ctx, 0x002D1330u)) return -1;
    const uint32_t from = mem_read32(ctx, cl + 4u);
    for (uint32_t w = 0; w < g_gzw_at.pre_n; ++w) mem_write32(ctx, from + w * 4u, g_gzw_at.pre[w]);
    mem_write32(ctx, LM_CURSOR, from + g_gzw_at.pre_n * 4u);
    return 1;
}

/* the image the game has just drawn, shown; as gzw_image() */
static int lm_show(Context *ctx, uint32_t app, uint32_t mask) {
    const uint32_t pair = app + 0xACu, g_nngx = LM_G_NNGX;
    /* 1. split the current list, wait for and clear the other one, bind the current one again; the frees due */
    ctx->r[0] = pair;
    if (!lm_call_arm(ctx, 0x00113EC0u)) return -1;
    ctx->r[0] = app;
    if (g_gzw_last && !lm_call_arm(ctx, 0x002D7EE8u)) return -1;

    /* 2. the display buffers the current list transfers into (not flipped yet), as app->vt[0x0C]/[0x10] bind them */
    {
        const uint32_t right = (mem_read8(ctx, app + 0xC5u) && (int8_t)mem_read8(ctx, app + 0xC6u) <= 0) ? 0x50u : 0x24u;
        if (!lm_bind(ctx, 0x400u, app + 0x24u)) return -1;
        if (!lm_bind(ctx, 0x410u, app + right)) return -1;
        if (!lm_bind(ctx, 0x401u, app + 0x7Cu)) return -1;
    }

    const uint32_t cur_cl_idx = mem_read32(ctx, pair);
    const uint32_t cur_cl = mem_read32(ctx, g_nngx + 0x9Cu);
    return gzw_image(ctx, cur_cl, mem_read32(ctx, pair + 4u + cur_cl_idx * 4u), g_nngx, mask);
}

/* SwapAndWaitVSync(r0 = app, r1 = display mask (0x402), r2 = wait for the refresh (1)) */
RECOMP_OVERRIDE(0x002D9F74) {
    if (!g_gzw_draw) { /* a step with nothing to place: the game's own image, once */
        CALL(RECOMP_ORIGINAL(0x002D9F74));
        return;
    }
    const uint32_t app = ctx->r[0];
    const uint32_t mask = ctx->r[1];
    const uint32_t saved_lr = ctx->r[14];

    const uint32_t pair = app + 0xACu;
    const uint32_t g_nngx = 0x00507318u; /* literal of nngxRunCmdlist (0x001232B0), also nngxSwapBuffers' state */

    /* the step's last image run and shown */
    const uint32_t cur_cl_idx = mem_read32(ctx, pair);
    if (lm_show(ctx, app, mask) < 0) return;

    /* 3. the game's 3D slider, then its display buffers flipped and bound for the next step (app->vt[0x14], [0x0C], [0x10]) */
    if (!lm_call_vt(ctx, app, 0x14u)) return;
    if (!lm_call_vt(ctx, app, 0x0Cu)) return;
    if (!lm_call_vt(ctx, app, 0x10u)) return;

    /* 4. the wait for the refresh and its counters (0x002DA00C..0x002DA074) */
    {
        const uint32_t vbl = 0x004BECB4u; /* the refreshes counted; + 0x0C the step's own */
        for (;;) {
            /* about to wait for the refresh: the host may send the one it held back for the step's last image
             * (r0: the refreshes the game counted since its last step, of the 2 a step takes) */
            const int32_t due = (int32_t)mem_read32(ctx, app + 0xD4u);
            const int32_t now = (int32_t)mem_read32(ctx, vbl);
            ctx->r[0] = now - (due - 2) > 0 ? (uint32_t)(now - (due - 2)) : 0u;
            ctx->r[1] = 2u;
            ctx->r[12] = 74u;
            SVC(0x002D9F74u, 0xF0u);
            ctx->r[0] = mask;
            if (!lm_call_arm(ctx, 0x0011A3E4u)) return; /* WaitVBlank */
            if (!((int32_t)mem_read32(ctx, app + 0xD4u) > (int32_t)mem_read32(ctx, vbl))) break;
        }
        uint32_t r0 = mem_read32(ctx, app + 0xD0u);
        r0 += mem_read32(ctx, vbl) - mem_read32(ctx, app + 0xD4u) + mem_read32(ctx, vbl + 0x0Cu);
        const int32_t cap = (int32_t)mem_read32(ctx, app + 0xCCu);
        if ((int32_t)r0 > cap) r0 = (uint32_t)cap;
        mem_write32(ctx, app + 0xD0u, r0);

        uint8_t fade = mem_read8(ctx, app + 0x05u);
        if (fade) {
            fade = (uint8_t)(fade - 1u);
            mem_write8(ctx, app + 0x05u, fade);
            if (!fade) {
                ctx->r[0] = 0u;
                if (!lm_call_arm(ctx, 0x0011CA90u)) return;
            }
        }
    }

    /* 5. f_00140B38(pair) but the run (done above): the list run noted, the pair flipped, the other list bound */
    mem_write32(ctx, 0x004BF6ACu, cur_cl_idx);
    const uint32_t next_cl_idx = 1u - cur_cl_idx;
    mem_write32(ctx, pair, next_cl_idx);
    ctx->r[0] = mem_read32(ctx, pair + 0x04u + next_cl_idx * 4u);
    if (!lm_call_arm(ctx, 0x002D5E98u)) return; /* nngxBindCmdlist */
    ctx->r[0] = 0x7FFFFFFFu;
    if (!lm_call_arm(ctx, 0x002D81F4u)) return;

    /* 6. the game's tail call app->vt[0x18](app) */
    if (!lm_call_vt(ctx, app, 0x18u)) return;

    RETURN_TO(saved_lr);
}

/* native 68 (matrices: register, vec4s, where, name) or 82 (values: where, words, kind, name), ended by 69 */
static void gzw_place(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t name) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], a12 = ctx->r[12], lr = ctx->r[14];
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = name, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[12] = a12, ctx->r[14] = lr;
}

static uint32_t g_gzw_dones, g_lm_2d;
/* f_00116168(the 2D of the two screens): put in the scene's lists, emptied as it is drawn: again for each image */
RECOMP_OVERRIDE(0x00116168) {
    g_lm_2d = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x00116168));
}

/* f_00115E6C(scene): draws the step's picture, both screens. Here the step's images but the last, each shown as soon as
 * drawn; the last is the game's own call, shown by the swap: between the two the game works on (a file read and waited
 * for, its time held by an image added: the wait never ended) */
RECOMP_OVERRIDE(0x00115E6C) {
    const uint32_t scene = ctx->r[0], back = ctx->r[14];
    if (back == LM_SENTINEL) { CALL(RECOMP_ORIGINAL(0x00115E6C)); return; }
    gzw_begin(ctx);
    if (g_gzw_draw) g_gzw_dones = 0u;
    while (g_gzw_draw && !g_gzw_last) {
        ctx->r[0] = scene;
        if (!lm_call_arm(ctx, LM_RENDER) || lm_show(ctx, mem_read32(ctx, LM_G_APP), 0x402u) < 0) return;
        /* what the loop takes back after the scene (0x0010E418..0x0010E430): the shadows' count, else the last image of
         * the step was without its 19th; the other is as short */
        ctx->r[0] = scene + 0x18F0u;
        if (!lm_call_arm(ctx, 0x00115E50u)) return;
        ctx->r[0] = scene + 0x2850u;
        if (!lm_call_arm(ctx, 0x00117DCCu)) return;
        gzw_begin(ctx);
        ctx->r[0] = g_lm_2d;
        if (!lm_call_arm(ctx, 0x00116168u)) return;
    }
    ctx->r[0] = scene, ctx->r[14] = back;
    CALL(RECOMP_ORIGINAL(0x00115E6C));
}

/* f_00303978(layer): what it was given to draw in the step, forgotten once drawn: after the step's last image */
RECOMP_OVERRIDE(0x00303978) {
    if (g_gzw_draw && !g_gzw_last) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00303978));
}

/* the game's function with `n` things placed around it, then as it was; the cameras are put back by the frame, so
 * nothing else is placed around one of these (a matrix that stayed still leaves nothing to put back: an end too many
 * would take the one around it) */
enum { GZW_SENTINEL = LM_SENTINEL };
#define GZW_BEGIN(address) \
    const uint32_t back = ctx->r[14]; \
    if (!g_gzw_draw || back == GZW_SENTINEL) { CALL(RECOMP_ORIGINAL(address)); return; }
#define GZW_END(address, n) do { \
    const int done = lm_call_arm(ctx, (address)); \
    for (uint32_t k = (n); k; --k) gzw_place(ctx, 69u, 0u, 0u, 0u, 0u); \
    if (!done) return; \
    RETURN_TO(back); \
} while (0)

/* What the game works out for a model at its first drawing in a step, and keeps for the step (the second eye, a second
 * pass): its bones and its lights by the view. Worked out again at each image's first drawing, from where the game was
 * before the step's first one. */
typedef struct { uint32_t at, image; uint8_t was[7]; } GzwDone;
static GzwDone g_gzw_done[1024]; /* the step's models and lights; shortcut: one past the table keeps the first image's */
/* what is known of something worked out once a step: *how 2 at the step's first time, 1 at another image's first, else 0 */
static GzwDone *gzw_done(uint32_t at, int first, int *how) {
    GzwDone *d = NULL;
    *how = 0;
    for (uint32_t i = 0; i < g_gzw_dones && !d; ++i) if (g_gzw_done[i].at == at) d = g_gzw_done + i;
    if (d) *how = d->image != g_gzw_sub;
    else if (first && g_gzw_dones < sizeof g_gzw_done / sizeof *g_gzw_done) d = g_gzw_done + g_gzw_dones++, d->at = at, *how = 2;
    if (d) d->image = g_gzw_sub;
    return d;
}

/* f_002FC1A8, f_002FD7D0(model): once a step (model + 0x1B4) */
static void gzw_model(Context *ctx, uint32_t done) {
    int how;
    if (g_gzw_draw && gzw_done(done, !mem_read8(ctx, done), &how) && how == 1) mem_write8(ctx, done, 0u);
}
RECOMP_OVERRIDE(0x002FC1A8) {
    gzw_model(ctx, ctx->r[0] + 0x1B4u);
    CALL(RECOMP_ORIGINAL(0x002FC1A8));
}
RECOMP_OVERRIDE(0x002FD7D0) {
    gzw_model(ctx, ctx->r[0] + 0x1B4u);
    CALL(RECOMP_ORIGINAL(0x002FD7D0));
}

/* f_00267338(lights, view): four lights, 0x118 bytes each, by the view; what changed
 * since the last drawing is noted (+ 0x6D, + 0x4F9, + 0x4FA, each light's + 0x115) */
static void gzw_lights(Context *ctx, int once) {
    static const uint16_t at[7] = {0x6D, 0x4F9, 0x4FA, 0x185, 0x29D, 0x3B5, 0x4CD};
    const uint32_t lights = ctx->r[0];
    int how;
    if (!g_gzw_draw) return;
    GzwDone *d = gzw_done(lights, !once || !mem_read8(ctx, lights + 0x6Fu), &how);
    for (uint32_t i = 0; d && i < 7u; ++i) {
        if (how == 2) d->was[i] = mem_read8(ctx, lights + at[i]);
        if (how == 1) mem_write8(ctx, lights + at[i], d->was[i]);
    }
    if (d && how == 1 && once) mem_write8(ctx, lights + 0x6Fu, 0u);
}
RECOMP_OVERRIDE(0x00267338) {
    gzw_lights(ctx, 0);
    CALL(RECOMP_ORIGINAL(0x00267338));
}

/* f_0011DD68: the bottom screen: in the step's last image alone when it costs a drawing for nothing */
RECOMP_OVERRIDE(0x0011DD68) {
    if (g_gzw_draw && !g_gzw_last && !ctrn_bottom_every()) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0011DD68));
}

/* where a view (3x4) looks from, turned round: what the models are drawn from is this, kept apart (+ 0x174) */
static void lm_from(Context *ctx, uint32_t view, float out[3]) {
    float m[12];
    for (uint32_t i = 0; i < 12u; ++i) { const uint32_t w = mem_read32(ctx, view + i * 4u); memcpy(&m[i], &w, 4); }
    for (uint32_t i = 0; i < 3u; ++i) out[i] = m[i] * m[3] + m[4u + i] * m[7] + m[8u + i] * m[11];
}

/* f_002C73E4(gzw, a pass's camera, eye): its projection, its view, where it is (both ways). The point it looks from
 * follows the view placed: placed as a value of its own, it stayed behind on the first step of a move, and the whole
 * scene jumped */
RECOMP_OVERRIDE(0x002C73E4) {
    GZW_BEGIN(0x002C73E4);
    const uint32_t camera = ctx->r[1], right = ctx->r[2] != 0x400u && ctx->r[2] != 0x401u;
    const uint32_t view = camera + (right ? 0xB4u : 0x84u);
    float now[3], placed[3];
    uint32_t from[3];
    lm_from(ctx, view, now);
    gzw_place(ctx, 68u, 0u, 4u, camera + (right ? 0x44u : 4u), 0u);
    gzw_place(ctx, 68u, 4u, 3u, view, 0u);
    gzw_place(ctx, 68u, 7u, 3u, camera + (right ? 0x114u : 0xE4u), 0u);
    if (right) gzw_place(ctx, 68u, 10u, 3u, camera + 0x144u, 0u);
    lm_from(ctx, view, placed);
    for (uint32_t i = 0; i < 3u; ++i) {
        float v;
        from[i] = mem_read32(ctx, camera + 0x174u + i * 4u);
        memcpy(&v, &from[i], 4);
        if (placed[i] == now[i]) continue;
        v += placed[i] - now[i];
        uint32_t w;
        memcpy(&w, &v, 4);
        mem_write32(ctx, camera + 0x174u + i * 4u, w);
    }
    const int done = lm_call_arm(ctx, 0x002C73E4u);
    for (uint32_t i = 0; i < 3u; ++i) mem_write32(ctx, camera + 0x174u + i * 4u, from[i]);
    for (uint32_t k = right ? 4u : 3u; k; --k) gzw_place(ctx, 69u, 0u, 0u, 0u, 0u);
    if (done) RETURN_TO(back);
}

/* f_002FD9F0(camera, ...): its place (+ 0x18 of what + 0x18 points to) and its opening (+ 0) */
RECOMP_OVERRIDE(0x002FD9F0) {
    GZW_BEGIN(0x002FD9F0);
    const uint32_t camera = ctx->r[0], node = mem_read32(ctx, camera + 0x18u);
    gzw_place(ctx, 82u, camera, 6u, 2u, 0u);
    if (node) gzw_place(ctx, 68u, 0u, 3u, node + 0x18u, 0u);
    GZW_END(0x002FD9F0u, node ? 2u : 1u);
}

/* f_002FAC14(model, shapes, which, ...): a shape's bones, from the pose's in the world (+ 0x1C) */
RECOMP_OVERRIDE(0x002FAC14) {
    GZW_BEGIN(0x002FAC14);
    const uint32_t pose = mem_read32(ctx, ctx->r[0] + 0xCu), at = mem_read32(ctx, pose + 0x1Cu);
    const uint32_t bones = mem_read32(ctx, mem_read32(ctx, mem_read32(ctx, pose + 0xCu)) + 8u);
    uint32_t n = 0;
    for (uint32_t i = 0; i < bones; i += 32u, ++n) /* native 68: 32 bones at most */
        gzw_place(ctx, 68u, i, (bones - i < 32u ? bones - i : 32u) * 3u, at + i * 0x30u, 0u);
    GZW_END(0x002FAC14u, n);
}

/* f_002F7930(shape, its place, ...): a shape of the game's own (the effects) */
RECOMP_OVERRIDE(0x002F7930) {
    GZW_BEGIN(0x002F7930);
    gzw_place(ctx, 68u, 0u, 3u, ctx->r[1], ctx->r[0]);
    GZW_END(0x002F7930u, 1u);
}

/* f_00266230(the batch, a 2D quad): the quad copied in the batch the 2D goes through: its place (+ 0x30) and its colours
 * (+ 0), under the quad's own address and what it shows (+ 0x10: a letter changed is no letter moved) */
RECOMP_OVERRIDE(0x00266230) {
    GZW_BEGIN(0x00266230);
    const uint32_t quad = ctx->r[1];
    uint32_t shows = quad;
    for (uint32_t i = 0; i < 8u; ++i) shows = shows * 31u + mem_read32(ctx, quad + 0x10u + i * 4u);
    gzw_place(ctx, 82u, quad + 0x30u, 4u, 0x102u, shows);
    gzw_place(ctx, 82u, quad, 4u, 0x101u, shows ^ 1u);
    GZW_END(0x00266230u, 2u);
}

/* f_002FC5A8, f_002FC6C4, f_002FC7E4(the batch, a pane): a pane's quads, under the matrix its vt[0x10] gives */
static int lm_pane(Context *ctx, uint32_t entry) {
    const uint32_t batch = ctx->r[0], pane = ctx->r[1];
    ctx->r[0] = pane;
    if (!lm_call_arm(ctx, mem_read32(ctx, mem_read32(ctx, pane) + 0x10u))) return 0;
    gzw_place(ctx, 68u, 0u, 3u, ctx->r[0], 0u);
    ctx->r[0] = batch, ctx->r[1] = pane;
    const int done = lm_call_arm(ctx, entry);
    gzw_place(ctx, 69u, 0u, 0u, 0u, 0u);
    return done;
}
#define LM_PANE(address) \
    const uint32_t back = ctx->r[14]; \
    if (!g_gzw_draw || back == GZW_SENTINEL) { CALL(RECOMP_ORIGINAL(address)); return; } \
    if (lm_pane(ctx, (address))) RETURN_TO(back)
RECOMP_OVERRIDE(0x002FC5A8) { LM_PANE(0x002FC5A8); }
RECOMP_OVERRIDE(0x002FC6C4) { LM_PANE(0x002FC6C4); }
RECOMP_OVERRIDE(0x002FC7E4) { LM_PANE(0x002FC7E4); }

/* f_002C70BC(gzw, register, vec4s, where): a uniform sent; a copy on the stack is named by who sends it */
RECOMP_OVERRIDE(0x002C70BC) {
    GZW_BEGIN(0x002C70BC);
    if (back == 0x002C71ECu || back == 0x002C723Cu || back == 0x002C7264u) { /* the 2D's batch, placed as it was filled */
        CALL(RECOMP_ORIGINAL(0x002C70BC));
        return;
    }
    const uint32_t reg = ctx->r[1], n = ctx->r[2], at = ctx->r[3], named = at < 0x08000000u || at - ctx->r[13] < 0x2000u;
    gzw_place(ctx, 82u, at, n * 4u, named ? 0x102u : 2u, back ^ reg << 1 ^ ctx->r[4] ^ (back == 0x0011E228u ? ctx->r[5] : 0u)); /* r5: a pass */
    GZW_END(0x002C70BCu, 1u);
}
/* f_00267250(gzw, which, a texture's matrix) */
RECOMP_OVERRIDE(0x00267250) {
    GZW_BEGIN(0x00267250);
    const uint32_t which = ctx->r[1], at = ctx->r[2], named = at < 0x08000000u || at - ctx->r[13] < 0x2000u;
    gzw_place(ctx, 82u, at, 12u, named ? 0x100u : 0u, back ^ which << 1 ^ ctx->r[4]);
    GZW_END(0x00267250u, 1u);
}
