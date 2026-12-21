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
 * The Legend of Zelda: Ocarina of Time 3D (EUR Rev 1, 0004000000033600) - the game draws every image itself (Super
 * Mario 3D Land's way)
 *
 * Grezzo's gzw: each step, RenderFrame f_00418B88(app, gs) makes the cameras and advances what moves with the picture
 * (to 0x004192D8), then draws: the left eye (from f_00300588(app, 0x400) at 0x004192E0), the right one (0x410, 3D
 * slider on), the bottom screen (0x401), and calls SwapAndWaitVSync f_003FD27C at 0x004198C8.
 * Here the part from 0x004192D8 to the swap runs once per image shown: the swap runs the image's list, waits for it,
 * shows it, empties the list and goes back to 0x004192D8 with the frame's registers and locals as they were there, until
 * the step's last image, after which it does what the game's own does. Each matrix and value sent is put where it is
 * at the image's time while the game reads it.
 * A step with nothing to place (engine mode off, no list bound) is the game's own image, once.
 */

static inline int oot_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = 0x003FD280u;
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
static inline int oot_call_arm(Context *ctx, uint32_t entry) { return oot_call_arm_inner(ctx, entry); }

/* Bind Top Left (0x400), Top Right (0x410), and Bottom (0x401) displaybuffers for the given slots */
static inline int oot_bind_displaybuffers(Context *ctx, uint32_t app,
                                          uint32_t top_idx, uint32_t topR_idx, uint32_t bot_idx) {
    const uint32_t top_db = mem_read32_in(FASTMEM(ctx), app + 0x0Cu + top_idx * 4u);
    const uint8_t  s75    = mem_read8_in(FASTMEM(ctx), app + 0x75u);
    const int8_t   s76    = (int8_t)mem_read8_in(FASTMEM(ctx), app + 0x76u);
    const uint32_t topR_db = (s75 != 0u && s76 <= 0)
        ? mem_read32_in(FASTMEM(ctx), app + 0x60u + topR_idx * 4u)
        : top_db;
    const uint32_t bot_db = mem_read32_in(FASTMEM(ctx), app + 0x14u + bot_idx * 4u);

    ctx->r[0] = 0x00000400u; /* NN_GX_DISPLAY0 */
    if (!oot_call_arm(ctx, 0x00311EE0u)) return 0;
    ctx->r[0] = top_db;
    if (!oot_call_arm(ctx, 0x00311C70u)) return 0;

    ctx->r[0] = 0x00000410u; /* NN_GX_DISPLAY0_EXT */
    if (!oot_call_arm(ctx, 0x00311EE0u)) return 0;
    ctx->r[0] = topR_db;
    if (!oot_call_arm(ctx, 0x00311C70u)) return 0;

    ctx->r[0] = 0x00000401u; /* NN_GX_DISPLAY1 */
    if (!oot_call_arm(ctx, 0x00311EE0u)) return 0;
    ctx->r[0] = bot_db;
    if (!oot_call_arm(ctx, 0x00311C70u)) return 0;

    return 1;
}

/* ---- the step's images drawn by the game ---- */
enum { OOT_DRAW = 0x004192D8u, OOT_DRAW_LR = 0x004192E4u, OOT_SWAP_LR = 0x004198CCu, OOT_FRAME = 0x980u, OOT_G_NNGX = 0x005A6F30u,
       OOT_CURSOR = 0x0054CC4Cu, OOT_BOTTOM_LR = 0x004197F0u, OOT_AFTER_BOTTOM = 0x004198B4u, OOT_PRE = 256u };
static uint32_t g_oot_draw, g_oot_sub, g_oot_count, g_oot_last; /* between a step's first image and its swap */
static struct {
    uint32_t sp, r[8], vfp[32], fpscr, frame[OOT_FRAME / 4u]; /* RenderFrame's, at 0x004192D8 */
    uint32_t pre[OOT_PRE], pre_n; /* what it wrote into the list before */
    uint8_t list_on;              /* nngx's +0x18 */
} g_oot_at;

static void oot_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
}
/* 0x004192E0: the first image begins (the frame kept), or a further one */
static void oot_begin(Context *ctx) {
    const uint32_t app = ctx->r[4], sp = ctx->r[13];
    if (!g_oot_draw) {
        const uint32_t cl = mem_read32(ctx, OOT_G_NNGX + 0x9Cu);
        oot_host(ctx, 50u, 0u, 0u); /* engine mode on? (marks it used by the game) */
        if (!(ctx->r[12] && ctx->r[0]) || !mem_read8(ctx, app + 4u) || !cl) return;
        /* the words since the list's last request (+0x14): what it asked before is done by the first image */
        const uint32_t from = mem_read32(ctx, cl + 4u) + mem_read32(ctx, cl + 0x14u);
        g_oot_at.pre_n = (mem_read32(ctx, OOT_CURSOR) - from) / 4u;
        if (g_oot_at.pre_n > OOT_PRE) return; /* never seen: the game's own image, once */
        oot_host(ctx, 51u, 12u, 0u); /* the game draws every image, one per refresh of the display */
        g_oot_count = ctx->r[0] ? ctx->r[0] : 1u;
        oot_host(ctx, 75u, 0u, 0u); /* the host shows the last bottom picture made */
        g_oot_draw = 1u, g_oot_sub = 0u;
        g_oot_at.sp = sp, g_oot_at.fpscr = *ctx->fpscr;
        memcpy(g_oot_at.r, ctx->r + 4, sizeof g_oot_at.r);
        memcpy(g_oot_at.vfp, ctx->vfp, sizeof g_oot_at.vfp);
        memcpy(g_oot_at.frame, FASTMEM(ctx) + sp, OOT_FRAME);
        for (uint32_t w = 0; w < g_oot_at.pre_n; ++w) g_oot_at.pre[w] = mem_read32(ctx, from + w * 4u);
        g_oot_at.list_on = mem_read8(ctx, OOT_G_NNGX + 0x18u);
    }
    oot_host(ctx, 52u, g_oot_sub, g_oot_count);
    g_oot_last = ctx->r[1];
}

/* the swap of a drawn image, its list closed and bound: run, waited for and shown. 1: the next one is to be drawn from
 * OOT_DRAW, 0: it was the step's last, -1: the thread stopped */
static int oot_image(Context *ctx, uint32_t cl, uint32_t cl_id, uint32_t swap, uint32_t mask) {
    mem_write8(ctx, OOT_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, OOT_G_NNGX + 0x12u, 0u);
    if (!oot_call_arm(ctx, 0x00311954u) || !oot_call_arm(ctx, 0x004884ACu)) return -1; /* nngxStartCmdlist, its end waited for */
    oot_host(ctx, 53u, 0u, 0u);
    const uint32_t swap0 = mem_read32(ctx, swap + 0x14Cu), swap1 = mem_read32(ctx, swap + 0x150u);
    ctx->r[0] = mask;
    if (!oot_call_arm(ctx, 0x00415908u)) return -1; /* nngxSwapbuffers */
    if (!g_oot_last) mem_write32(ctx, swap + 0x14Cu, swap0), mem_write32(ctx, swap + 0x150u, swap1);
    oot_host(ctx, 54u, 5u, 0u); /* into the host's queue */
    if (g_oot_last) {
        g_oot_draw = 0u;
        return 0;
    }
    oot_host(ctx, 63u, 0u, 0u); /* the time left before the next image, or straight to the last one when late */
    const uint32_t late = ctx->r[2];
    if (!late && (ctx->r[0] || ctx->r[1])) {
        ctx->host->svc(ctx, 0x0Au); /* svcSleepThread */
        if (ctx->exit) return -1;
    }
    g_oot_sub = late && g_oot_sub + 1u < g_oot_count - 1u ? g_oot_count - 1u : g_oot_sub + 1u;
    /* the list emptied, the part written before the images put back, and RenderFrame as it was */
    mem_write8(ctx, OOT_G_NNGX + 0x18u, g_oot_at.list_on);
    ctx->r[0] = cl_id;
    if (!oot_call_arm(ctx, 0x003120D4u) || !oot_call_arm(ctx, 0x003048D4u)) return -1;
    const uint32_t from = mem_read32(ctx, cl + 4u);
    for (uint32_t w = 0; w < g_oot_at.pre_n; ++w) mem_write32(ctx, from + w * 4u, g_oot_at.pre[w]);
    mem_write32(ctx, OOT_CURSOR, from + g_oot_at.pre_n * 4u);
    memcpy(FASTMEM(ctx) + g_oot_at.sp, g_oot_at.frame, OOT_FRAME);
    memcpy(ctx->r + 4, g_oot_at.r, sizeof g_oot_at.r);
    memcpy(ctx->vfp, g_oot_at.vfp, sizeof g_oot_at.vfp);
    *ctx->fpscr = g_oot_at.fpscr, ctx->r[13] = g_oot_at.sp;
    return 1;
}

/* SwapAndWaitVSync(r0 = app, r1 = display_mask (0x402), r2 = wait_vsync (1)): an image the game has just drawn
 * (0x004192D8 to here) shown, and the next one drawn; the rest of it at the step's last image. A step not drawn that way
 * (engine mode off, nothing to place) is the game's own, one image. */
RECOMP_OVERRIDE(0x003FD27C) {
    if (!g_oot_draw) {
        CALL(RECOMP_ORIGINAL(0x003FD27C));
        return;
    }
    const uint32_t app = ctx->r[0];
    const uint32_t mask = ctx->r[1];
    const uint32_t saved_lr = ctx->r[14];

    const uint32_t pair = app + 0x50u;
    const uint32_t cur_top  = mem_read32_in(FASTMEM(ctx), app + 0x1Cu);
    const uint32_t cur_topR = mem_read32_in(FASTMEM(ctx), app + 0x68u);
    const uint32_t cur_bot  = mem_read32_in(FASTMEM(ctx), app + 0x20u);

    /* 1. Flush current command list, wait/clear previous command list, re-bind current command list */
    ctx->r[0] = pair;
    if (!oot_call_arm(ctx, 0x00310264u)) return;

    /* 2. Bind the exact displaybuffers that cur_cl's DisplayTransfer writes into */
    if (!oot_bind_displaybuffers(ctx, app, cur_top, cur_topR, cur_bot)) return;

    /* Ensure cur_cl is bound */
    const uint32_t cur_cl_idx = mem_read32_in(FASTMEM(ctx), pair + 0x00u);
    const uint32_t cur_cl_id  = mem_read32_in(FASTMEM(ctx), pair + 0x04u + cur_cl_idx * 4u);
    ctx->r[0] = cur_cl_id;
    if (!oot_call_arm(ctx, 0x003120D4u)) return;

    const uint32_t g_nngx      = mem_read32(ctx, 0x003119B0u);
    const uint32_t g_nngx_swap = mem_read32(ctx, 0x00415AA0u);
    const uint32_t cur_cl      = g_nngx ? mem_read32(ctx, g_nngx + 0x9Cu) : 0u;

    /* 3. The image run and shown; the next one: the scene drawn again */
    const int more = oot_image(ctx, cur_cl, cur_cl_id, g_nngx_swap, mask);
    if (more < 0) return;
    if (more) RETURN_TO(OOT_DRAW);

    /* 4. Exact original 3D slider state update (0x003FD298..0x003FD2CC) */
    {
        int8_t s76 = (int8_t)mem_read8_in(FASTMEM(ctx), app + 0x76u);
        if (s76 > 0) {
            mem_write8_in(FASTMEM(ctx), app + 0x76u, (uint8_t)(s76 - 1));
        }
        if (!oot_call_arm(ctx, 0x003102A0u)) return;
        const int8_t s75 = (int8_t)mem_read8_in(FASTMEM(ctx), app + 0x75u);
        if ((int32_t)ctx->r[0] != (int32_t)s75) {
            if (!oot_call_arm(ctx, 0x003102A0u)) return;
            mem_write8_in(FASTMEM(ctx), app + 0x75u, (uint8_t)ctx->r[0]);
            if (ctx->r[0] != 0u) {
                mem_write8_in(FASTMEM(ctx), app + 0x76u, 2u);
            }
        }
    }

    /* 5. Flip displaybuffer indices and bind the next frame's target buffers */
    const uint32_t next_top  = 1u - cur_top;
    const uint32_t next_topR = 1u - cur_topR;
    const uint32_t next_bot  = 1u - cur_bot;
    mem_write32_in(FASTMEM(ctx), app + 0x1Cu, next_top);
    mem_write32_in(FASTMEM(ctx), app + 0x68u, next_topR);
    mem_write32_in(FASTMEM(ctx), app + 0x20u, next_bot);
    if (!oot_bind_displaybuffers(ctx, app, next_top, next_topR, next_bot)) return;

    /* 6. Native 30 Hz VBlank wait + timing/fade bookkeeping (0x003FD394..0x003FD3FC) */
    {
        const uint32_t vbl_obj = mem_read32(ctx, 0x003FD41Cu);
        for (;;) {
            /* about to wait for the refresh: the host may send the one it held back for the step's last image
             * (r0: the refreshes the game counted since its last step, of the 2 a step takes) */
            const int32_t due = (int32_t)mem_read32_in(FASTMEM(ctx), app + 0x8Cu);
            const int32_t now = (int32_t)mem_read32_in(FASTMEM(ctx), vbl_obj + 0x08u);
            ctx->r[0] = now - (due - 2) > 0 ? (uint32_t)(now - (due - 2)) : 0u;
            ctx->r[1] = 2u;
            ctx->r[12] = 74u;
            SVC(0x003FD27Cu, 0xF0u);
            ctx->r[0] = mask;
            if (!oot_call_arm(ctx, 0x003101DCu)) return; /* WaitVBlank */
            const int32_t target_vbl = (int32_t)mem_read32_in(FASTMEM(ctx), app + 0x8Cu);
            const int32_t cur_vbl    = (int32_t)mem_read32_in(FASTMEM(ctx), vbl_obj + 0x08u);
            if (!(target_vbl > cur_vbl)) break;
        }

        uint32_t r0 = mem_read32_in(FASTMEM(ctx), app + 0x88u);
        uint32_t r1 = mem_read32_in(FASTMEM(ctx), app + 0x8Cu);
        uint32_t r2 = mem_read32_in(FASTMEM(ctx), vbl_obj + 0x08u);
        r0 = r0 + (r2 - r1 + 2u);
        mem_write32_in(FASTMEM(ctx), app + 0x88u, r0);
        const int32_t cap = (int32_t)mem_read32_in(FASTMEM(ctx), app + 0x84u);
        if ((int32_t)r0 > cap) {
            r0 = (uint32_t)cap;
        }
        mem_write32_in(FASTMEM(ctx), app + 0x88u, r0);

        uint8_t fade = mem_read8_in(FASTMEM(ctx), app + 0x05u);
        if (fade != 0u) {
            fade = (uint8_t)(fade - 1u);
            mem_write8_in(FASTMEM(ctx), app + 0x05u, fade);
            if (fade == 0u) {
                ctx->r[0] = 0u;
                if (!oot_call_arm(ctx, 0x00401924u)) return;
            }
        }
    }

    /* 7. Flip command-list pair & bind the OTHER (already-cleared) cmdlist for next RenderFrame */
    {
        const uint32_t last_cur_ptr = mem_read32(ctx, 0x0040C6BCu);
        if (last_cur_ptr) {
            mem_write32(ctx, last_cur_ptr, cur_cl_idx);
        }
        const uint32_t next_cl_idx = 1u - cur_cl_idx;
        mem_write32_in(FASTMEM(ctx), pair + 0x00u, next_cl_idx);
        ctx->r[0] = mem_read32_in(FASTMEM(ctx), pair + 0x04u + next_cl_idx * 4u);
        if (!oot_call_arm(ctx, 0x003120D4u)) return; /* BindCmdlist(next) */
    }

    /* 8. Original tail-call f_0031BB84(app) */
    ctx->r[0] = app;
    if (!oot_call_arm(ctx, 0x0031BB84u)) return;

    RETURN_TO(saved_lr);
}

/* f_00300588(app, target): a picture begins; RenderFrame's first is where an image begins */
RECOMP_OVERRIDE(0x00300588) {
    if (ctx->r[14] == OOT_DRAW_LR && ctx->r[1] == 0x400u) {
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
        oot_begin(ctx);
        ctx->r[0] = r0, ctx->r[1] = r1;
    } else if (g_oot_draw && !g_oot_last && ctx->r[14] == OOT_BOTTOM_LR && !ctrn_bottom_every()) {
        RETURN_TO(OOT_AFTER_BOTTOM); /* the bottom screen at the step's last image only */
    }
    CALL(RECOMP_ORIGINAL(0x00300588));
}

/* ---- what moves, put on its way where the game reads it ----
 * The cameras first: all the draw computes from them (the views by the models, the lights' directions, the pictures
 * facing the eye) is then of one camera. The rest is placed before the camera is mixed in: worlds, bones, lights,
 * materials. */
enum { OOT_SENTINEL = 0x003FD280u };

/* native 68 (matrices: register, vec4s, where, name) or 82 (values: where, words, kind, name), ended by 69 */
static void oot_place(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t name) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], a12 = ctx->r[12], lr = ctx->r[14];
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = name, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[12] = a12, ctx->r[14] = lr;
}

/* the game's function with `n` things placed around it, then as it was */
#define OOT_END(address, n) do { \
    const int done = oot_call_arm(ctx, (address)); \
    for (uint32_t k = (n); k; --k) oot_place(ctx, 69u, 0u, 0u, 0u, 0u); \
    if (!done) return; \
    RETURN_TO(back); \
} while (0)
#define OOT_BEGIN(address) \
    const uint32_t back = ctx->r[14]; \
    if (!g_oot_draw || back == OOT_SENTINEL) { CALL(RECOMP_ORIGINAL(address)); return; }

/* f_002FC300, f_002FC258(app, camera): the projection, the view, what is made of it (+0x70) and the right eye's offset */
static void oot_camera(Context *ctx, uint32_t camera, uint32_t name) {
    oot_place(ctx, 68u, 0u, 4u, camera, name);
    oot_place(ctx, 68u, 0x40u, 3u, camera + 0x40u, name);
    oot_place(ctx, 68u, 0x4Cu, 3u, camera + 0x70u, name);
    oot_place(ctx, 68u, 4u, 3u, camera + 0xA0u, name);
}
RECOMP_OVERRIDE(0x002FC300) {
    OOT_BEGIN(0x002FC300);
    oot_camera(ctx, ctx->r[1], back);
    OOT_END(0x002FC300u, 4u);
}
RECOMP_OVERRIDE(0x002FC258) {
    OOT_BEGIN(0x002FC258);
    oot_camera(ctx, ctx->r[1], back);
    OOT_END(0x002FC258u, 4u);
}

/* f_002DD5D4, f_002DD628(pose, where, bones, their numbers): a piece of model's bones, in the world, copied into the
 * model before f_00452934 turns them by the view and f_00466F78 writes them in its piece of list */
static uint32_t g_oot_bones = 0u;
static void oot_bones(Context *ctx, uint32_t entry) {
    const uint32_t back = ctx->r[14], where = ctx->r[1], many = ctx->r[2], numbers = ctx->r[3];
    if (!oot_call_arm(ctx, entry)) return;
    oot_place(ctx, 68u, numbers & 0xFFFFu, many * 3u, where, 0u), g_oot_bones = 1u;
    RETURN_TO(back);
}
RECOMP_OVERRIDE(0x002DD5D4) {
    if (g_oot_draw && ctx->r[14] == 0x00452A9Cu) oot_bones(ctx, 0x002DD5D4u);
    else CALL(RECOMP_ORIGINAL(0x002DD5D4));
}
RECOMP_OVERRIDE(0x002DD628) {
    if (g_oot_draw && ctx->r[14] == 0x00452A54u) oot_bones(ctx, 0x002DD628u);
    else CALL(RECOMP_ORIGINAL(0x002DD628));
}
RECOMP_OVERRIDE(0x00466F78) {
    const uint32_t back = ctx->r[14];
    if (!g_oot_bones || back == OOT_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00466F78));
        return;
    }
    const int done = oot_call_arm(ctx, 0x00466F78u);
    oot_place(ctx, 69u, 0u, 0u, 0u, 0u), g_oot_bones = 0u;
    if (!done) return;
    RETURN_TO(back);
}

/* f_003130A4(lights, ...): three, 0x60 bytes each: two colours at +0x88, the direction at +0xC8 */
RECOMP_OVERRIDE(0x003130A4) {
    OOT_BEGIN(0x003130A4);
    for (uint32_t i = 0; i < 3u; ++i) oot_place(ctx, 82u, ctx->r[0] + i * 0x60u + 0x88u, 19u, 2u, 0u);
    OOT_END(0x003130A4u, 3u);
}

/* a model's animated materials (f_00452B40), written in its pieces of list: the values, copies on the stack, are named
 * by the piece. f_00467088(model's piece, 8 floats: its colours, the list's piece) */
RECOMP_OVERRIDE(0x00467088) {
    OOT_BEGIN(0x00467088);
    oot_place(ctx, 82u, ctx->r[1], 8u, 0x102u, mem_read32(ctx, ctx->r[0]) ^ ctx->r[2] << 3);
    OOT_END(0x00467088u, 1u);
}
/* f_002DD4C0(model's piece, which, a texture's matrix, the list's piece) */
RECOMP_OVERRIDE(0x002DD4C0) {
    OOT_BEGIN(0x002DD4C0);
    oot_place(ctx, 82u, ctx->r[2], 12u, 0x100u, (mem_read32(ctx, ctx->r[0]) ^ ctx->r[3] << 3) + ctx->r[1]);
    OOT_END(0x002DD4C0u, 1u);
}
/* f_00466F48(model's piece, a combiner's colour, the list's piece) */
RECOMP_OVERRIDE(0x00466F48) {
    OOT_BEGIN(0x00466F48);
    oot_place(ctx, 82u, ctx->r[1], 4u, 0x102u, mem_read32(ctx, ctx->r[0]) ^ ctx->r[2] << 3);
    OOT_END(0x00466F48u, 1u);
}

/* f_003FBBA8(drawer): a shape of the game's own (the effects, the 2D): its place +0xC, its colours +0xF0 and +0x17C,
 * its textures' matrices +0x110 */
RECOMP_OVERRIDE(0x003FBBA8) {
    OOT_BEGIN(0x003FBBA8);
    const uint32_t shape = mem_read32(ctx, ctx->r[0] + 0x354u);
    oot_place(ctx, 68u, 0u, 3u, shape + 0xCu, 0u);
    oot_place(ctx, 82u, shape + 0xF0u, 8u, 2u, 0u);
    oot_place(ctx, 82u, shape + 0x110u, 24u, 0u, 0u);
    oot_place(ctx, 82u, shape + 0x17Cu, 24u, 2u, 0u);
    OOT_END(0x003FBBA8u, 4u);
}

/* Legacy hooks kept as direct pass-throughs so incremental module rebuild needs 0 re-translation */
RECOMP_OVERRIDE(0x00418B88) { CALL(RECOMP_ORIGINAL(0x00418B88)); }
RECOMP_OVERRIDE(0x00415908) { CALL(RECOMP_ORIGINAL(0x00415908)); }
RECOMP_OVERRIDE(0x00307C94) { CALL(RECOMP_ORIGINAL(0x00307C94)); }

