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
 * The Legend of Zelda: Majora's Mask 3D (EUR, 0004000000125600) - the game draws every image itself (Super Mario 3D
 * Land's way), as Ocarina of Time 3D (0004000000033600.c, the reference)
 *
 * Grezzo's gzw: RenderFrame f_0010677C makes the cameras in its frame, then from 0x00106C4C draws the bottom screen
 * (f_00125014(0x401), at 0x00106C6C), the top one, the right eye (3D slider on), and calls SwapAndWaitVSync f_00124EE8.
 * Here the part from 0x00106C4C to the swap runs once per image shown: the swap runs the image's list, waits for it,
 * shows it, empties the list and goes back there with the frame and registers as they were, until the step's last
 * image, after which it does what the game's own does. Each matrix and value sent is put where it is at the image's
 * time while the game reads it.
 * The game sends most of what it draws from a copy made once a step (a mark says it is done): those marks are taken
 * off for the images after the first, so that the copy is made again from what was placed.
 * A step with nothing to place (engine mode off, no list bound) is the game's own image, once.
 */
static inline int mm3d_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = 0x00124EECu;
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
static inline int mm3d_call_arm(Context *ctx, uint32_t entry) { return mm3d_call_arm_inner(ctx, entry); }

/* a display buffer object (app + 0x24 top left, + 0x50 top right, + 0x7C bottom): byte +1 the index, +4 the ids */
static inline int mm3d_bind(Context *ctx, uint32_t display, uint32_t obj) {
    const int8_t idx = (int8_t)mem_read8(ctx, obj + 1u);
    const uint32_t id = mem_read32(ctx, obj + 4u + (uint32_t)idx * 4u);
    ctx->r[0] = display;
    if (!mm3d_call_arm(ctx, 0x0011ADF8u)) return 0; /* nngxActiveDisplay */
    ctx->r[0] = id;
    return mm3d_call_arm(ctx, 0x001292B0u);          /* nngxBindDisplaybuffer */
}

static inline int mm3d_call_vt(Context *ctx, uint32_t app, uint32_t slot) {
    const uint32_t fn = mem_read32(ctx, mem_read32(ctx, app) + slot);
    ctx->r[0] = app;
    return mm3d_call_arm(ctx, fn);
}

/* ---- the step's images drawn by the game ---- */
enum { MM3D_RECORD = 0x006B35A8u, MM3D_DRAW = 0x00106C4Cu, MM3D_DRAW_LR = 0x00106C6Cu, MM3D_AFTER_BOTTOM = 0x00106F1Cu, MM3D_FRAME = 0x760u,
       MM3D_G_NNGX = 0x007B2700u, MM3D_CURSOR = 0x006A3A88u, MM3D_PRE = 256u };
static uint32_t g_gzw_draw, g_gzw_sub, g_gzw_count, g_gzw_last; /* between a step's first image and its swap */
static struct {
    uint32_t sp, r[8], vfp[32], fpscr, frame[MM3D_FRAME / 4u]; /* RenderFrame's, at MM3D_DRAW */
    uint32_t pre[MM3D_PRE], pre_n; /* what it wrote into the list before */
    uint32_t jump[2];             /* the list's jump whose size is still to be written (+0x30, +0x34) */
    uint8_t list_on;              /* nngx's +0x18 */
} g_gzw_at;

static void gzw_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
}
/* 0x00106C68: the first image begins (the frame kept), or a further one */
static void gzw_begin(Context *ctx) {
    const uint32_t sp = ctx->r[13], app = mem_read32(ctx, sp + 0x750u);
    if (!g_gzw_draw) {
        const uint32_t cl = mem_read32(ctx, MM3D_G_NNGX + 0x9Cu);
        gzw_host(ctx, 50u, 0u, 0u); /* engine mode on? (marks it used by the game) */
        if (!(ctx->r[12] && ctx->r[0]) || !mem_read8(ctx, app + 4u) || !cl) return;
        /* the words since the list's last request (+0x14): what it asked before is done by the first image */
        const uint32_t from = mem_read32(ctx, cl + 4u) + mem_read32(ctx, cl + 0x14u);
        g_gzw_at.pre_n = (mem_read32(ctx, MM3D_CURSOR) - from) / 4u;
        if (g_gzw_at.pre_n > MM3D_PRE) return; /* never seen: the game's own image, once */
        gzw_host(ctx, 51u, 12u, 0u); /* the game draws every image, one per refresh of the display */
        g_gzw_count = ctx->r[0] ? ctx->r[0] : 1u;
        gzw_host(ctx, 75u, 0u, 0u); /* the host shows the last bottom picture made */
        g_gzw_draw = 1u, g_gzw_sub = 0u;
        g_gzw_at.sp = sp, g_gzw_at.fpscr = *ctx->fpscr;
        memcpy(g_gzw_at.r, ctx->r + 4, sizeof g_gzw_at.r);
        memcpy(g_gzw_at.vfp, ctx->vfp, sizeof g_gzw_at.vfp);
        memcpy(g_gzw_at.frame, FASTMEM(ctx) + sp, MM3D_FRAME);
        for (uint32_t w = 0; w < g_gzw_at.pre_n; ++w) g_gzw_at.pre[w] = mem_read32(ctx, from + w * 4u);
        g_gzw_at.jump[0] = mem_read32(ctx, cl + 0x30u), g_gzw_at.jump[1] = mem_read32(ctx, cl + 0x34u);
        g_gzw_at.list_on = mem_read8(ctx, MM3D_G_NNGX + 0x18u);
    }
    gzw_host(ctx, 52u, g_gzw_sub, g_gzw_count);
    g_gzw_last = ctx->r[1];
}

/* the swap of a drawn image, its list closed and bound: run, waited for and shown. 1: the next one is to be drawn from
 * MM3D_DRAW, 0: it was the step's last, -1: the thread stopped */
static int gzw_image(Context *ctx, uint32_t cl, uint32_t cl_id, uint32_t swap, uint32_t mask) {
    mem_write8(ctx, MM3D_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, MM3D_G_NNGX + 0x12u, 0u);
    if (!mm3d_call_arm(ctx, 0x0015BC00u) || !mm3d_call_arm(ctx, 0x00148B5Cu)) return -1; /* nngxStartCmdlist, its end waited for */
    gzw_host(ctx, 53u, 0u, 0u);
    const uint32_t swap0 = mem_read32(ctx, swap + 0x14Cu), swap1 = mem_read32(ctx, swap + 0x150u);
    ctx->r[0] = mask;
    if (!mm3d_call_arm(ctx, 0x001489C4u)) return -1; /* nngxSwapbuffers */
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
    /* the list emptied, the part written before the images put back, and RenderFrame as it was */
    mem_write8(ctx, MM3D_G_NNGX + 0x18u, g_gzw_at.list_on);
    ctx->r[0] = cl_id;
    if (!mm3d_call_arm(ctx, 0x00136A1Cu) || !mm3d_call_arm(ctx, 0x00136B84u)) return -1;
    const uint32_t from = mem_read32(ctx, cl + 4u);
    for (uint32_t w = 0; w < g_gzw_at.pre_n; ++w) mem_write32(ctx, from + w * 4u, g_gzw_at.pre[w]);
    mem_write32(ctx, MM3D_CURSOR, from + g_gzw_at.pre_n * 4u);
    mem_write32(ctx, cl + 0x30u, g_gzw_at.jump[0]), mem_write32(ctx, cl + 0x34u, g_gzw_at.jump[1]);
    /* the recorded draws (f_00169824: + 0xD0 per layer, + 0x130 two lists in turn) are emptied once a step: left so, each
     * image adds its own and the list runs past its end (0x22F68 bytes in 0x20000) */
    if (mem_read32(ctx, MM3D_RECORD + 4u)) {
        memset(FASTMEM(ctx) + MM3D_RECORD + 0xD0u, 0, 0x60u);
        ctx->r[0] = mem_read32(ctx, MM3D_RECORD + 0x130u + mem_read32(ctx, MM3D_RECORD + 0x138u) * 4u);
        if (!mm3d_call_arm(ctx, 0x00136A1Cu) || !mm3d_call_arm(ctx, 0x00136B84u)) return -1;
        ctx->r[0] = cl_id;
        if (!mm3d_call_arm(ctx, 0x00136A1Cu)) return -1;
    }
    memcpy(FASTMEM(ctx) + g_gzw_at.sp, g_gzw_at.frame, MM3D_FRAME);
    memcpy(ctx->r + 4, g_gzw_at.r, sizeof g_gzw_at.r);
    memcpy(ctx->vfp, g_gzw_at.vfp, sizeof g_gzw_at.vfp);
    *ctx->fpscr = g_gzw_at.fpscr, ctx->r[13] = g_gzw_at.sp;
    return 1;
}

/* SwapAndWaitVSync(r0 = app, r1 = display mask (0x402), r2 = wait for the refresh (1)) */
RECOMP_OVERRIDE(0x00124EE8) {
    if (!g_gzw_draw) { /* a step with nothing to place: the game's own image, once */
        CALL(RECOMP_ORIGINAL(0x00124EE8));
        return;
    }
    const uint32_t app = ctx->r[0];
    const uint32_t mask = ctx->r[1];
    const uint32_t saved_lr = ctx->r[14];

    const uint32_t pair = app + 0xACu;
    const uint32_t g_nngx = 0x007B2700u; /* literal of nngxRunCmdlist (0x0015BC5C), also nngxSwapbuffers' state */

    /* 1. split the current list, wait for and clear the other one, bind the current one again; the frees due */
    ctx->r[0] = pair;
    if (!mm3d_call_arm(ctx, 0x00131998u)) return;
    ctx->r[0] = app;
    if (g_gzw_last && !mm3d_call_arm(ctx, 0x00131D6Cu)) return;

    /* 2. the display buffers the current list transfers into (not flipped yet), as app->vt[0x0C]/[0x10] bind them */
    {
        const uint32_t right = (mem_read8(ctx, app + 0xC5u) && (int8_t)mem_read8(ctx, app + 0xC6u) <= 0) ? 0x50u : 0x24u;
        if (!mm3d_bind(ctx, 0x400u, app + 0x24u)) return;
        if (!mm3d_bind(ctx, 0x410u, app + right)) return;
        if (!mm3d_bind(ctx, 0x401u, app + 0x7Cu)) return;
    }

    const uint32_t cur_cl_idx = mem_read32(ctx, pair);
    const uint32_t cur_cl = mem_read32(ctx, g_nngx + 0x9Cu);
    /* the image run and shown; the next one: the bottom screen and the scene drawn again */
    const int more = gzw_image(ctx, cur_cl, mem_read32(ctx, pair + 4u + cur_cl_idx * 4u), g_nngx, mask);
    if (more < 0) return;
    if (more) RETURN_TO(MM3D_DRAW);

    /* 3. the game's 3D slider, then its display buffers flipped and bound for the next step (app->vt[0x14], [0x0C], [0x10]) */
    if (!mm3d_call_vt(ctx, app, 0x14u)) return;
    if (!mm3d_call_vt(ctx, app, 0x0Cu)) return;
    if (!mm3d_call_vt(ctx, app, 0x10u)) return;

    /* 4. the wait for the refresh and its counters (0x00124F78..0x00124FE8) */
    {
        const uint32_t vbl = 0x006A3A08u; /* the refreshes counted; + 0x0C the step's own */
        for (;;) {
            /* about to wait for the refresh: the host may send the one it held back for the step's last image
             * (r0: the refreshes the game counted since its last step, of the 2 a step takes) */
            const int32_t due = (int32_t)mem_read32(ctx, app + 0xD0u);
            const int32_t now = (int32_t)mem_read32(ctx, vbl);
            ctx->r[0] = now - (due - 2) > 0 ? (uint32_t)(now - (due - 2)) : 0u;
            ctx->r[1] = 2u;
            ctx->r[12] = 74u;
            SVC(0x00124EE8u, 0xF0u);
            ctx->r[0] = mask;
            if (!mm3d_call_arm(ctx, 0x0013765Cu)) return; /* WaitVBlank */
            if (!((int32_t)mem_read32(ctx, app + 0xD0u) > (int32_t)mem_read32(ctx, vbl))) break;
        }
        uint32_t r0 = mem_read32(ctx, app + 0xCCu);
        r0 += mem_read32(ctx, vbl) - mem_read32(ctx, app + 0xD0u) + mem_read32(ctx, vbl + 0x0Cu);
        const int32_t cap = (int32_t)mem_read32(ctx, app + 0xC8u);
        if ((int32_t)r0 > cap) r0 = (uint32_t)cap;
        mem_write32(ctx, app + 0xCCu, r0);

        uint8_t fade = mem_read8(ctx, app + 0x05u);
        if (fade) {
            fade = (uint8_t)(fade - 1u);
            mem_write8(ctx, app + 0x05u, fade);
            if (!fade) {
                ctx->r[0] = 0u;
                if (!mm3d_call_arm(ctx, 0x00154168u)) return;
            }
        }
    }

    /* 5. f_00140B38(pair) but the run (done above): the list run noted, the pair flipped, the other list bound */
    mem_write32(ctx, 0x006A39F0u, cur_cl_idx);
    const uint32_t next_cl_idx = 1u - cur_cl_idx;
    mem_write32(ctx, pair, next_cl_idx);
    ctx->r[0] = mem_read32(ctx, pair + 0x04u + next_cl_idx * 4u);
    if (!mm3d_call_arm(ctx, 0x00136A1Cu)) return; /* nngxBindCmdlist */
    ctx->r[0] = 0x7FFFFFFFu;
    if (!mm3d_call_arm(ctx, 0x00132B44u)) return;

    /* 6. the game's tail call app->vt[0x18](app) */
    if (!mm3d_call_vt(ctx, app, 0x18u)) return;

    RETURN_TO(saved_lr);
}

/* former hooks, passed through: the module is made again without translating anything */
RECOMP_OVERRIDE(0x0010677C) { CALL(RECOMP_ORIGINAL(0x0010677C)); }
RECOMP_OVERRIDE(0x001489C4) { CALL(RECOMP_ORIGINAL(0x001489C4)); }

/* native 68 (matrices: register, vec4s, where, name) or 82 (values: where, words, kind, name), ended by 69 */
static void gzw_place(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t name) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], a12 = ctx->r[12], lr = ctx->r[14];
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = name, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[12] = a12, ctx->r[14] = lr;
}

/* RenderFrame's four cameras (the top screen's two, before and behind), 0x170 bytes each in its frame: two
 * projections (4x4), then the views and what is made of them (3x4), for both eyes. Put where they are at the image's
 * time before anything is drawn: all that is computed from them in the image (the views by the models, the lights,
 * the pictures facing the eye) is then of one camera. The frame is the step's again at the next image. */
static void gzw_cameras(Context *ctx) {
    static const uint32_t at[4] = {0x80u, 0x1F0u, 0x360u, 0x4D0u};
    static uint8_t placed[4][0x170];
    const uint32_t sp = ctx->r[13];
    for (uint32_t i = 0; i < 4u; ++i) {
        const uint32_t c = sp + at[i];
        for (uint32_t m = 0; m < 7u; ++m) /* native 68: register, vec4s, where, name */
            gzw_place(ctx, 68u, m, m < 2u ? 4u : 3u, c + (m < 2u ? m * 0x40u : 0x80u + (m - 2u) * 0x30u), at[i]);
        memcpy(placed[i], FASTMEM(ctx) + c, sizeof placed[i]);
        for (uint32_t m = 0; m < 7u; ++m) gzw_place(ctx, 69u, 0u, 0u, 0u, 0u);
        memcpy(FASTMEM(ctx) + c, placed[i], sizeof placed[i]);
    }
}

static uint32_t g_gzw_dones;
/* f_00125014(gzw, target, buffer): a picture begins; RenderFrame's first, the bottom screen's, is where an image does */
RECOMP_OVERRIDE(0x00125014) {
    if (ctx->r[14] == MM3D_DRAW_LR) {
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2];
        gzw_begin(ctx);
        if (g_gzw_draw) gzw_cameras(ctx);
        if (!g_gzw_sub) g_gzw_dones = 0u;
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2;
        if (g_gzw_draw && !g_gzw_last && !ctrn_bottom_every()) {
            ctx->r[11] = 0u;
            RETURN_TO(MM3D_AFTER_BOTTOM); /* the bottom screen at the step's last image only */
        }
    }
    CALL(RECOMP_ORIGINAL(0x00125014));
}

/* the game's function with `n` things placed around it, then as it was; the cameras are put back by the frame, so
 * nothing else is placed around one of these (a matrix that stayed still leaves nothing to put back: an end too many
 * would take the one around it) */
enum { GZW_SENTINEL = 0x00124EECu };
#define GZW_BEGIN(address) \
    const uint32_t back = ctx->r[14]; \
    if (!g_gzw_draw || back == GZW_SENTINEL) { CALL(RECOMP_ORIGINAL(address)); return; }
#define GZW_END(address, n) do { \
    const int done = mm3d_call_arm(ctx, (address)); \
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

/* f_005EAC28, f_005E4F30(model): once a step (model + 0x164, + 0x160) */
static void gzw_model(Context *ctx, uint32_t done) {
    int how;
    if (g_gzw_draw && gzw_done(done, !mem_read8(ctx, done), &how) && how == 1) mem_write8(ctx, done, 0u);
}
RECOMP_OVERRIDE(0x005EAC28) {
    gzw_model(ctx, ctx->r[0] + 0x164u);
    CALL(RECOMP_ORIGINAL(0x005EAC28));
}
RECOMP_OVERRIDE(0x005E4F30) {
    gzw_model(ctx, ctx->r[0] + 0x160u);
    CALL(RECOMP_ORIGINAL(0x005E4F30));
}

/* f_005E7E90 (once a step: + 0x6F), f_005E7BC4(lights, view): four lights, 0x118 bytes each, by the view; what changed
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
RECOMP_OVERRIDE(0x005E7E90) {
    gzw_lights(ctx, 1);
    CALL(RECOMP_ORIGINAL(0x005E7E90));
}
RECOMP_OVERRIDE(0x005E7BC4) {
    gzw_lights(ctx, 0);
    CALL(RECOMP_ORIGINAL(0x005E7BC4));
}

/* f_005EDA98(pose, view): the pose's bones in the world (+ 0x1C) by the view */
RECOMP_OVERRIDE(0x005EDA98) {
    GZW_BEGIN(0x005EDA98);
    const uint32_t pose = ctx->r[0], bones = mem_read32(ctx, mem_read32(ctx, mem_read32(ctx, pose + 0xCu)) + 8u);
    const uint32_t at = mem_read32(ctx, pose + 0x1Cu);
    uint32_t n = 0;
    for (uint32_t i = 0; i < bones; i += 32u, ++n) /* native 68: 32 bones at most */
        gzw_place(ctx, 68u, i, (bones - i < 32u ? bones - i : 32u) * 3u, at + i * 0x30u, 0u);
    GZW_END(0x005EDA98u, n);
}

/* f_00157A44(gzw, register, vec4s, where): a uniform sent; a copy on the stack is named by who sends it */
RECOMP_OVERRIDE(0x00157A44) {
    GZW_BEGIN(0x00157A44);
    const uint32_t reg = ctx->r[1], n = ctx->r[2], at = ctx->r[3], named = at < 0x08000000u || at - ctx->r[13] < 0x2000u;
    gzw_place(ctx, 82u, at, n * 4u, named ? 0x102u : 2u, back ^ reg << 1 ^ ctx->r[4]);
    GZW_END(0x00157A44u, 1u);
}
/* f_00167A58(gzw, which, a texture's matrix) */
RECOMP_OVERRIDE(0x00167A58) {
    GZW_BEGIN(0x00167A58);
    const uint32_t which = ctx->r[1], at = ctx->r[2], named = at < 0x08000000u || at - ctx->r[13] < 0x2000u;
    gzw_place(ctx, 82u, at, 12u, named ? 0x100u : 0u, back ^ which << 1 ^ ctx->r[4]);
    GZW_END(0x00167A58u, 1u);
}

/* f_00111120(effect): the picture drawn again smaller (a screen that shakes or blurs) is asked for once a step and
 * forgotten once drawn: after the step's last image */
RECOMP_OVERRIDE(0x00111120) {
    if (g_gzw_draw && !g_gzw_last) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00111120));
}
