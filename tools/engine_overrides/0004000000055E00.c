#include "overrides.h"

/*
 * Pokémon X (0004000000055D00), and Pokémon Y (0004000000055E00), the same code but for the game's number (0x18 or
 * 0x19 in two places): every image drawn by the game (Super Mario 3D Land's method). The game runs its own steps at
 * 30 a second, unchanged; before each step's image the images between the last step and this one are drawn by the
 * game's own drawing sequence, each matrix placed by the host at the image's time (0x001116B0 below). Nothing is
 * replayed.
 */

static uint32_t g_pkx_reenter = 0u;

static inline int pkx_call_arm(Context *ctx, uint32_t entry, uint32_t sentinel) {
    ctx->r[14] = sentinel;
    ctx->thumb = entry & 1u;
    ctx->r[15] = entry & (ctx->thumb ? ~1u : ~3u);
    for (;;) {
        ctx->exit = 0;
        ctx->budget = 65536;
        recomp_call(ctx);
        if (ctx->exit == EXIT_BUDGET) {
            ctx->exit = 0;
            ctx->host->svc(ctx, 0xFFu);
            if (ctx->exit) return 0;
            continue;
        }
        if (ctx->r[15] == sentinel && !ctx->thumb) {
            ctx->exit = 0;
            return 1;
        }
        /* the translated code came all the way back for the host to carry on from r15 (calls nested too deep, say):
         * carried on here. Returning to the game's loop instead, it ran the rest outside this override and came back
         * to the sentinel, which is no code (New Super Mario Bros. 2 stopped on half its courses that way). */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) continue;
        if (ctx->exit) return 0;
    }
}

/* Locate GSP shared memory base (0x1000-aligned page containing kFramebufferInfo at +0x200/+0x240) */
static inline uint32_t pkx_gsp_shared_base(Context *ctx) {
    const uint32_t gsp_client = mem_read32(ctx, 0x0016449Cu);
    if (!gsp_client) return 0u;
    const uint32_t ring_holder = mem_read32(ctx, gsp_client + 0x1Cu);
    if (!ring_holder) return 0u;
    const uint32_t ring_va = mem_read32(ctx, ring_holder + 0x58u);
    if (ring_va < 0x00100000u || ring_va >= 0x40000000u) return 0u;
    return ring_va & ~0xFFFu;
}

/* Scan cur_cl's 0x1C-byte request array for Top (400x240) and Bottom (320x240) DisplayTransfer (id == 3) dst VAs */
static inline void pkx_find_transfer_dsts(Context *ctx, uint32_t cur_cl, uint32_t req_count,
                                          uint32_t *out_top_dst, uint32_t *out_bot_dst) {
    *out_top_dst = 0u;
    *out_bot_dst = 0u;
    const uint32_t reqs = mem_read32(ctx, cur_cl + 0x18u);
    if (!reqs || req_count == 0u || req_count > 256u) return;

    for (uint32_t r = 0; r < req_count; ++r) {
        const uint32_t e = reqs + r * 0x1Cu;
        const uint8_t id = mem_read8(ctx, e);
        if (id != 3u) continue; /* DisplayTransfer */
        const uint32_t dst = mem_read32(ctx, e + 8u);
        const uint32_t out_dims = mem_read32(ctx, e + 16u);
        if (!dst) continue;
        /* Top screen is 240x400 (0x019000F0 or 0x032000F0 in 2x AA), Bottom screen is 240x320 (0x014000F0) */
        if (out_dims == 0x019000F0u || out_dims == 0x032000F0u || dst >= 0x1F200000u) {
            *out_top_dst = dst;
        } else if (out_dims == 0x014000F0u || (dst >= 0x1F000000u && dst < 0x1F100000u)) {
            *out_bot_dst = dst;
        }
    }
}

/* Publish exact DisplayTransfer dst VA into the current GSP kFramebufferInfo slot without altering slot index */
static inline void pkx_publish_dst(Context *ctx, uint32_t gsp_base, uint32_t top_dst, uint32_t bot_dst) {
    if (!gsp_base) return;
    if (top_dst) {
        const uint32_t rec0 = gsp_base + 0x200u;
        const uint32_t idx0 = mem_read32(ctx, rec0) & 1u;
        const uint32_t ent0 = rec0 + 4u + idx0 * 0x1Cu;
        if (mem_read32(ctx, ent0 + 4u) != 0u) {
            mem_write32(ctx, ent0 + 4u, top_dst);
            mem_write32(ctx, ent0 + 8u, top_dst);
            mem_write32(ctx, rec0, idx0 | 0x100u);
        }
    }
    if (bot_dst) {
        const uint32_t rec1 = gsp_base + 0x240u;
        const uint32_t idx1 = mem_read32(ctx, rec1) & 1u;
        const uint32_t ent1 = rec1 + 4u + idx1 * 0x1Cu;
        if (mem_read32(ctx, ent1 + 4u) != 0u) {
            mem_write32(ctx, ent1 + 4u, bot_dst);
            mem_write32(ctx, ent1 + 8u, bot_dst);
            mem_write32(ctx, rec1, idx1 | 0x100u);
        }
    }
}

/* Every image drawn by the game (Super Mario 3D Land's method). The game manager's frame f_0010E358 (this in r4),
 * at 30 a second, calculates one refresh and draws the next (0x0010E568): 0x001116B0(g, 7) begins the image
 * (g = [0x005EB510]); the procedure manager p = [this+0x14] draws its scene (0x0011E5FC(p), when p+0xA); the other
 * systems draw (0x0011C5FC(), 0x00121DEC(0x0012215C()), 0x00121D90(0x0012215C())); 0x0011C8E0(g, s0 = [this+0x10],
 * 0 with the 3D off, 0x00143180) and 0x00111448(g) end it; the main loop then runs the list (0x0010A734(g, 0) ->
 * 0x0011D08C -> 0x00130DB4). Before the image begins, the images between the last step and this one are made by
 * that same sequence, each matrix the game sends (0x00199DEC, 0x00199DB4, 0x00199E70) placed by the host where it
 * is at the image's time; the game's own image is the step's last. */
enum { PKX_SENTINEL = 0x00130DB8u, PKX_GFX = 0x005EB510u };
static uint32_t g_pkx_draw;    /* an image of the step is being drawn: the matrices sent are the host's to place */
static uint32_t g_pkx_between; /* that image is one between two steps (made here, not the game's own) */
static uint32_t g_pkx_last;    /* the game's own image of the step is being drawn: its list's run ends it */
static uint32_t g_pkx_inside;  /* the override's own call of 0x001116B0 */

static inline int pkx_call(Context *ctx, uint32_t entry, uint32_t a0, uint32_t a1) {
    ctx->r[0] = a0, ctx->r[1] = a1;
    return pkx_call_arm(ctx, entry, PKX_SENTINEL);
}

static inline int pkx_native(Context *ctx, uint32_t number) {
    ctx->r[12] = number;
    ctx->r[15] = 0x001116B0u;
    ctx->host->svc(ctx, 0xF0u);
    return !ctx->exit;
}

/* the list just run, waited for and its pictures shown (r0 5: into the host's queue, at the display's own pace) */
static int pkx_show(Context *ctx, uint32_t top, uint32_t bot) {
    if (!pkx_native(ctx, 53u)) return 0;
    pkx_publish_dst(ctx, pkx_gsp_shared_base(ctx), top, bot);
    ctx->r[0] = 5u;
    return pkx_native(ctx, 54u);
}

static uint32_t g_pkx_top, g_pkx_bot; /* the pictures the last list run sends to the screens */

/* one image between two steps, by the game's own sequence; 0 if the game stopped */
static int pkx_image_between(Context *ctx, uint32_t self, uint32_t sub, uint32_t count) {
    ctx->r[0] = sub, ctx->r[1] = count;
    if (!pkx_native(ctx, 52u)) return 0;
    const uint32_t g = mem_read32(ctx, PKX_GFX), procs = mem_read32(ctx, self + 0x14u);
    g_pkx_draw = 1u, g_pkx_between = 1u, g_pkx_inside = 1u;
    int ok = pkx_call(ctx, 0x001116B0u, g, 7u);
    g_pkx_inside = 0u;
    if (ok && mem_read8(ctx, procs + 0xAu)) ok = pkx_call(ctx, 0x0011E5FCu, procs, 0u);
    /* not 0x0011C5FC: the screen faders ([0x005E9EFC], 0x0012A460) move on one stage per image drawn and call back
       when done; run between the steps, the fades went 4 times as fast, the field's opening scene went another way
       (its music not started again) and the sound thread's stream ended up adding a buffer still queued (a list closed
       on itself, 0x0018F634: a frozen game) */
    if (ok) ok = pkx_call(ctx, 0x0012215Cu, 0u, 0u);
    if (ok) ok = pkx_call(ctx, 0x00121DECu, ctx->r[0], 0u);
    if (ok) ok = pkx_call(ctx, 0x0012215Cu, 0u, 0u);
    if (ok) ok = pkx_call(ctx, 0x00121D90u, ctx->r[0], 0u);
    if (ok) ok = pkx_call(ctx, 0x00143180u, 0u, 0u);
    if (ok) {
        ctx->vfp[0] = ctx->r[0] ? mem_read32(ctx, self + 0x10u) : 0u; /* s16 (1 or 0) * [this+0x10] */
        ok = pkx_call(ctx, 0x0011C8E0u, g, 0u);
    }
    if (ok) ok = pkx_call(ctx, 0x00111448u, g, 0u);
    if (ok) ok = pkx_call(ctx, 0x0010A734u, g, 0u); /* the list run and waited for (0x00130DB4 below) */
    g_pkx_draw = 0u, g_pkx_between = 0u;
    return ok && pkx_show(ctx, g_pkx_top, g_pkx_bot);
}

/* the image's beginning in the main loop: first the images between the last step and this one */
RECOMP_OVERRIDE(0x001116B0) {
    if (g_pkx_inside || ctx->r[14] != 0x0010E598u) {
        CALL(RECOMP_ORIGINAL(0x001116B0));
        return;
    }
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], lr = ctx->r[14], sp = ctx->r[13], self = ctx->r[4];
    ctx->r[12] = 50u; /* the engine on? */
    SVC(0x001116B0u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (enabled) {
        ctx->r[0] = 2u; /* 2: one image per refresh of the display, each drawn by the game */
        ctx->r[12] = 51u;
        SVC(0x001116B0u, 0xF0u);
        const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
        for (uint32_t sub = 0; sub + 1u < count; ++sub) {
            if (!pkx_image_between(ctx, self, sub, count)) return;
            ctx->r[12] = 63u; /* the pace: when late, straight to the last */
            SVC(0x001116B0u, 0xF0u);
            if (ctx->r[2]) break;
        }
        ctx->r[0] = count - 1u, ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x001116B0u, 0xF0u);
        g_pkx_draw = 1u, g_pkx_last = 1u;
    }
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[14] = lr, ctx->r[13] = sp;
    CALL(RECOMP_ORIGINAL(0x001116B0));
}

/* nngxRunCmdlist(): while the override draws, the list run and waited for here; the game's own image of the step
 * then shown */
RECOMP_OVERRIDE(0x00130DB4) {
    if (g_pkx_reenter || !(g_pkx_between || g_pkx_last)) {
        CALL(RECOMP_ORIGINAL(0x00130DB4));
        return;
    }
    const uint32_t lr = ctx->r[14];
    const uint32_t g_nngx = mem_read32(ctx, 0x00130E10u);
    const uint32_t cur_cl = g_nngx ? mem_read32(ctx, g_nngx + 0x9Cu) : 0u;
    g_pkx_top = g_pkx_bot = 0u;
    if (cur_cl) pkx_find_transfer_dsts(ctx, cur_cl, mem_read32(ctx, cur_cl + 0x20u), &g_pkx_top, &g_pkx_bot);
    const uint32_t last = g_pkx_last;
    g_pkx_reenter = 1u;
    int ok = pkx_call_arm(ctx, 0x00130DB4u, 0x00130DB8u); /* nngxRunCmdlist() */
    const uint32_t result = ctx->r[0];
    if (ok) ok = pkx_call_arm(ctx, 0x00143454u, 0x00143458u); /* nngxWaitCmdlistDone() */
    g_pkx_reenter = 0u;
    if (!ok) return;
    if (last) {
        g_pkx_draw = 0u, g_pkx_last = 0u;
        if (!pkx_show(ctx, g_pkx_top, g_pkx_bot)) return;
    }
    ctx->r[0] = result;
    RETURN_TO(lr);
}

/* the matrices the game writes into its list (r0 the place, r1 the matrix, r2 the header): while an image of the
 * step is drawn, the host writes each where the matrix read from that address is at the image's time */
/* A name for a matrix the game computes on its stack just before sending it (where it lies there tells nothing): what
   it is made from. Above the guest's addresses, so never one a matrix is sent from. */
static uint32_t pkx_stack_key(uint32_t a, uint32_t b) { return 0x80000000u | ((a ^ b * 0x9E3779B1u) & 0x7FFFFFFFu); }

RECOMP_OVERRIDE(0x00199DEC) { /* 3x4, with its header */
    if (g_pkx_draw) {
        uint32_t key = 0u;
        if (ctx->r[14] == 0x00304598u) /* f_00303FDC: a texture coordinate's matrix, its entry r6+0x16C+r5*0x58 */
            key = pkx_stack_key(ctx->r[6] + 0x16Cu + ctx->r[5] * 0x58u, 0u);
        else if (ctx->r[14] == 0x002D730Cu) /* f_002D7168: the model's matrix [r7+0x148] by the view at r8+0x8C */
            key = pkx_stack_key(ctx->r[7] + 0x148u, ctx->r[8]);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x00199DECu, 0xF0u);
        if (ctx->r[12]) { RETURN_TO(ctx->r[14]); return; }
    }
    CALL(RECOMP_ORIGINAL(0x00199DEC));
}

RECOMP_OVERRIDE(0x00199DB4) { /* 3x4, no header (a bone's matrix) */
    if (g_pkx_draw) {
        /* f_002D7168: the matrix at r7+0x178 by what 0x483508 gives for r8 */
        const uint32_t key = ctx->r[14] == 0x002D7334u ? pkx_stack_key(ctx->r[7] + 0x178u, ctx->r[8]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 78u : 27u;
        SVC(0x00199DB4u, 0xF0u);
        if (ctx->r[12]) { RETURN_TO(ctx->r[14]); return; }
    }
    CALL(RECOMP_ORIGINAL(0x00199DB4));
}

RECOMP_OVERRIDE(0x00199E70) { /* 4x4, with its header (a projection) */
    if (g_pkx_draw) {
        ctx->r[12] = 22u;
        SVC(0x00199E70u, 0xF0u);
        if (ctx->r[12]) { RETURN_TO(ctx->r[14]); return; }
    }
    CALL(RECOMP_ORIGINAL(0x00199E70));
}
