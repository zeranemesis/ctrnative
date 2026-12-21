#include "overrides.h"

/*
 * Kirby Battle Royale (EUR, 00040000001C2100) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * HAL Laboratory's loop (f_0x001038F0, once per step, 30 a second), the same as Triple Deluxe's and Planet Robobot's:
 *   the draw (f_0x00103664(app, scene): the list begun (f_0x001071D4: started at once in mode 0 of the GFX object,
 *   gfx+0xD0), both screens drawn by the scene (vt+0x14) and their transfers, the list ended (f_0x001071E8: the screens'
 *   flags gfx+0xD3.., started in mode 1)); the scene's logic (vt+0x0C), the list submitted (f_0x00107228: started in
 *   mode 2, split, run, waited for, stopped) and shown (f_0x00208B0C); the scene's logic (vt+0x10).
 * Here the draw runs once per image shown (K a step, 4 or 5 at 144): the images before the last are drawn with the GFX
 * object's mode forced to 2 (the list started by the submit only), submitted at once, the transfer published, the image
 * given to the host's queue, the screens' flags put back; the last one is the game's own course (its submit and
 * present, f_0x00107228 and f_0x00208B0C below). The logic runs once. The host places each matrix the game sends (by
 * the address the game reads it from) where it is at the image's time; the pass over the finished list places the
 * uniforms the game leaves at the step's rate. Ported from Planet Robobot's override, address by address.
 * Before (bench-ref/avant-manques/00040000001C2100.c.avant-redessin): the finished list replayed, its matrices paired by rank.
 */

enum { br_SENTINEL = 0x00103A30u };

static uint32_t g_br_inner = 0u;   /* the override's own call of the draw: the game's code runs as it is */
static uint32_t g_br_need_present = 0u;
static uint32_t g_br_draw = 0u;    /* the override's own draw is under way: the matrices sent are the host's to place */
static uint32_t g_br_image = 0u;   /* the images drawn, counted */
static uint32_t g_br_n54 = 0u, g_br_nlast = 0u;
static uint32_t g_br_tick = 0u;    /* the steps drawn, counted */
static uint32_t g_br_alpha = 0x3F800000u; /* this image's place between the step before and this one (float bits) */
/* a cut in a cinematic: the camera (the view the game sends from its own place, f_001B5578, made during the draw and
 * sent before the rest) is noted at a step's last image; at the next step's first send of it: its eye moved by more than 2
 * (0.3 at most otherwise in the intro and the hub) or its forward turned by more than 25 degrees, every image of the
 * step is the step's own from there */
static uint32_t g_br_cut = 0u, g_br_cam_src = 0u, g_br_cam_tick = 0u, g_br_cam_seen = 0u;
static float g_br_cam[12];
static int br_cam_read(Context *ctx, uint32_t src, float *m) {
    if (src < 0x08000000u || src >= 0x38000000u) return 0;
    for (int k = 0; k < 12; ++k) { const uint32_t v = mem_read32(ctx, src + 4u * k); memcpy(&m[k], &v, 4); }
    for (int r = 0; r < 3; ++r) {
        const float l = m[r * 4] * m[r * 4] + m[r * 4 + 1] * m[r * 4 + 1] + m[r * 4 + 2] * m[r * 4 + 2];
        if (!(l > 0.9f && l < 1.1f)) return 0;
    }
    return 1;
}
static int br_cam_cut(const float *a, const float *b) {
    float ea[3], eb[3], d = 0.0f, f = 0.0f;
    for (int c = 0; c < 3; ++c) {
        ea[c] = -(a[c] * a[3] + a[4 + c] * a[7] + a[8 + c] * a[11]);
        eb[c] = -(b[c] * b[3] + b[4 + c] * b[7] + b[8 + c] * b[11]);
        d += (eb[c] - ea[c]) * (eb[c] - ea[c]), f += a[8 + c] * b[8 + c];
    }
    return d > 4.0f || f < 0.906f;
}

#include <stdlib.h>
static void br_listpass(Context *ctx, uint32_t a, uint32_t b, uint32_t alpha_bits, uint32_t salt);
static void br_reqpass(Context *ctx, uint32_t lp0);
static void br_undo(Context *ctx);
static void br_walk(Context *ctx, uint32_t a, uint32_t bytes, int depth, uint32_t *seen, uint32_t *jr);

static inline int br_call_arm_inner(Context *ctx, uint32_t entry, uint32_t sentinel) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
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
         * carried on here (New Super Mario Bros. 2 stopped on half its courses without it) */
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
static inline int br_call_arm(Context *ctx, uint32_t entry, uint32_t sentinel) { return br_call_arm_inner(ctx, entry, sentinel); }

/* the scene's draw (r0 = this, r1 = the scene) */
RECOMP_OVERRIDE(0x00103664) {
    if (g_br_inner) {
        CALL(RECOMP_ORIGINAL(0x00103664));
        return;
    }
    const uint32_t self = ctx->r[0], scene = ctx->r[1];
    const uint32_t saved_lr = ctx->r[14];
    br_undo(ctx); /* anything left by a step cut short */
    

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00103664u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (!enabled || !(int8_t)mem_read8(ctx, self + 4u + 0x11u)) { /* no draw this step: the game's own function */
        ctx->r[0] = self, ctx->r[1] = scene;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00103664));
        return;
    }

    ctx->r[0] = 2u; /* 2: the game draws every image itself, one image per refresh of the display */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x00103664u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    
    /* the GFX object: f_00108B40(f_00100E3C(*app)) */
    ctx->r[0] = mem_read32(ctx, self);
    if (!br_call_arm(ctx, 0x00100E3Cu, br_SENTINEL)) return;
    if (!br_call_arm(ctx, 0x00108B40u, br_SENTINEL)) return;
    const uint32_t gfx = ctx->r[0];
    const uint32_t g_nngx = 0x00C3C5A8u;
    const uint32_t g_nngx_swap = mem_read32(ctx, 0x00106C78u);

    ++g_br_tick;
    g_br_cut = 0u, g_br_cam_seen = 0u;
    
    for (uint32_t sub = 0; sub + 1u < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00103664u, 0xF0u);
        g_br_alpha = g_br_cut ? 0x3F800000u : ctx->r[0];

        /* the screens' flags (gfx+0xD3, 0xD4: a screen drawn and not yet shown is not drawn again), put back after */
        const uint8_t flag0 = mem_read8(ctx, gfx + 0xD3u), flag1 = mem_read8(ctx, gfx + 0xD4u);
        const uint8_t orig_mode = mem_read8(ctx, gfx + 0xD0u);
        mem_write8(ctx, gfx + 0xD0u, 2u);
        g_br_inner = 1u, g_br_draw = 1u, ++g_br_image;
        ctx->r[0] = self, ctx->r[1] = scene;
        
        
        const uint32_t lp0 = mem_read32(ctx, 0x00C081C0u);
        const int drawn = br_call_arm(ctx, 0x00103664u, br_SENTINEL);
        
        br_listpass(ctx, lp0, mem_read32(ctx, 0x00C081C0u), g_br_alpha, 0u); br_reqpass(ctx, lp0);
        
        g_br_inner = 0u, g_br_draw = 0u;
        if (!drawn) { mem_write8(ctx, gfx + 0xD0u, orig_mode); br_undo(ctx); return; }

        /* the list submitted: the game's own, with the GFX object's mode at 2 (started here, run, waited for) */
        if (!br_call_arm(ctx, 0x001617C0u, br_SENTINEL)) { mem_write8(ctx, gfx + 0xD0u, orig_mode); br_undo(ctx); return; }
        g_br_inner = 1u;
        ctx->r[0] = gfx;
        const int ok = br_call_arm(ctx, 0x00107228u, 0x0010722Cu);
        g_br_inner = 0u;
        mem_write8(ctx, gfx + 0xD0u, orig_mode);

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00103664u, 0xF0u);
        if (!ok) { br_undo(ctx); return; }

        /* publish the transfer by nngxSwapbuffers(0x402) WITHOUT flipping the swap index */
        const uint32_t swap0 = g_nngx_swap ? mem_read32(ctx, g_nngx_swap + 0x14Cu) : 0u;
        const uint32_t swap1 = g_nngx_swap ? mem_read32(ctx, g_nngx_swap + 0x150u) : 0u;
        ctx->r[0] = 0x00000402u;
        if (!br_call_arm(ctx, 0x00106AE8u, 0x0010722Cu)) { br_undo(ctx); return; }
        if (g_nngx_swap) {
            mem_write32(ctx, g_nngx_swap + 0x14Cu, swap0);
            mem_write32(ctx, g_nngx_swap + 0x150u, swap1);
        }

        
        ctx->r[0] = 5u; /* 5: the image just drawn, into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u; ++g_br_n54;
        SVC(0x00103664u, 0xF0u);
        mem_write8(ctx, gfx + 0xD3u, flag0);
        mem_write8(ctx, gfx + 0xD4u, flag1);

        /* budget guard without a mid-step sleep: when late, straight to the step's last image */
        br_undo(ctx);
        ctx->r[12] = 63u;
        SVC(0x00103664u, 0xF0u);
        if (ctx->r[2]) break;
    }
    (void)g_nngx;

    /* the last image: the game's own draw (and, after it, its own submit and present) */
    ctx->r[0] = sub_count - 1u;
    ctx->r[1] = sub_count;
    ctx->r[12] = 52u;
    SVC(0x00103664u, 0xF0u);
    g_br_alpha = g_br_cut ? 0x3F800000u : ctx->r[0]; /* the last image's own place: below 1 when the display's refreshes do not fall on the step's end */
    
    g_br_draw = 1u, ++g_br_image;
    ctx->r[0] = self, ctx->r[1] = scene;
    ctx->r[14] = saved_lr;
    
        const uint32_t lp0 = mem_read32(ctx, 0x00C081C0u);
    /* the game's own draw, called as the others (a slice ended inside it: the frames below are the run loop's, and the
     * end of this function would never run: the last image's present was lost on 6 % of the steps) */
    g_br_inner = 1u;
    const int last_ok = br_call_arm(ctx, 0x00103664u, br_SENTINEL);
    g_br_inner = 0u;
    if (!last_ok) { br_undo(ctx); return; }
    const uint32_t ret_pc = saved_lr;
    
        br_listpass(ctx, lp0, mem_read32(ctx, 0x00C081C0u), g_br_alpha, 0u); br_reqpass(ctx, lp0);
    g_br_draw = 0u;
    br_undo(ctx);
    ctx->r[12] = 53u; /* the last image is drawn */
    SVC(0x00103664u, 0xF0u);
    g_br_need_present = 1u;
    
    
    
    RETURN_TO(ret_pc);
}

/* the present (right after the submit): the last image of the step, into the host's queue */
RECOMP_OVERRIDE(0x00208B0C) {
    
    CALL(RECOMP_ORIGINAL(0x00208B0C));
    if (g_br_need_present) {
        const uint32_t ret_pc = ctx->r[15] | (ctx->thumb ? 1u : 0u);
        const uint32_t ret_r0 = ctx->r[0];
        g_br_need_present = 0u;

        ctx->r[0] = 5u;
        ctx->r[12] = 54u; ++g_br_n54; ++g_br_nlast;
        SVC(0x00208B0Cu, 0xF0u);

        ctx->r[0] = ret_r0;
        RETURN_TO(ret_pc);
    }
}

/* a 3x4 matrix written into a list (r0 = the place, r1 = the matrix, r2 = the header word): while the override draws,
 * the host writes it where the matrix read from that address is at the image's time */
RECOMP_OVERRIDE(0x0011CAD8) {

    if (g_br_draw) {
        const uint32_t dst = ctx->r[0], src = ctx->r[1];
        const uint32_t lr = ctx->r[14];
        /* the matrix at f_001D7C.. is the one result in a scratch place on the stack, the same for each object: left to
         * the pass over the finished list */
        if (lr == 0x001D7C8Cu) { CALL(RECOMP_ORIGINAL(0x0011CAD8)); return; }
        /* named only when copied on the stack: a matrix read from its own place is followed by that place. Copied on the
         * stack: the pass's object (r4 of f_001B5578: the view), the mesh (r6 of f_001B5434: its second matrix); the mesh's
         * first matrix (lr 0x1B54BC) is not named */
        const int on_stack = src + 0x20000u - ctx->r[13] < 0x40000u;
        if (on_stack && (lr == 0x001B54BCu || lr == 0x001B5A34u)) { CALL(RECOMP_ORIGINAL(0x0011CAD8)); return; }
        const uint32_t key = !on_stack ? 0u : lr == 0x001B55DCu ? ctx->r[4] : lr == 0x001B54E0u ? ctx->r[6] + 1u : 0u;
        if (lr == 0x001B55DCu && !on_stack && !g_br_cam_seen) {
            float m[12];
            g_br_cam_seen = 1u;
            if (br_cam_read(ctx, src, m)) {
                if (src == g_br_cam_src && g_br_cam_tick + 1u == g_br_tick && br_cam_cut(g_br_cam, m)) g_br_cut = 1u, g_br_alpha = 0x3F800000u;
                g_br_cam_src = src, g_br_cam_tick = g_br_tick, memcpy(g_br_cam, m, sizeof m); /* the step's own (made at its first image) */
            }
        }

        const uint32_t r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x0011CAD8u, 0xF0u);
        if (ctx->r[12] && !g_br_cut) {
            RETURN_TO(ctx->r[14]);
            return;
        }
        /* a cut: the host noted the matrix (the next step goes on from it), the game writes its own over it */
        ctx->r[0] = dst, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
    }
    CALL(RECOMP_ORIGINAL(0x0011CAD8));
}

/* the same for a 4x4 matrix (the projection) */
RECOMP_OVERRIDE(0x0011CB14) {
    
    if (g_br_draw) {
        const uint32_t dst = ctx->r[0], src = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
        ctx->r[12] = 22u;
        SVC(0x0011CB14u, 0xF0u);
        if (ctx->r[12] && !g_br_cut) {
            RETURN_TO(ctx->r[14]);
            return;
        }
        ctx->r[0] = dst, ctx->r[1] = src, ctx->r[2] = r2, ctx->r[3] = r3;
    }
    CALL(RECOMP_ORIGINAL(0x0011CB14));
}
/* what the game leaves at the step's rate in the list it builds for an image: its shader uniform blocks (a colour, a
 * fade's, a scroll: 1 or 2 vec4; a 3x4 or 4x4 matrix; a palette of bones, 3 vec4 each), that the host's own
 * blending of command lists puts between the step before's and this step's. Read off the finished list, before it is
 * submitted: each block is paired with the same one of the step before (same register, size, textures set up for the
 * draw and place among those), and given the value by the image's place. A step's own image is only noted.
 *  - 1 or 2 vec4: a value that jumps (more than 0.4 of its size) or goes from a whole number to another is left at
 *    the step's;
 *  - matrices: the same for each (a skinned mesh's bones: their translation by the host's rule for the matrices it
 *    places), and a rotation turning by more than 0.3 an element in a step goes column by column (left past 120 deg);
 *  - a block that already differs between the images of a step was placed by the game itself (the sends it follows
 *    through the host): left alone, and so is one that did the step before.
 * Layout of a block: [param = the first word][header 0x2C1..0x2C8][the other words], w z y x for each vec4, after a
 * 0x2C0 command naming the register and the word type. */
enum { BR_L_SMALL = 32, BR_L_BIG = 384, BR_L_NS = 16384, BR_L_NB = 256, BR_L_CNT = 4096 };
typedef struct { uint64_t key; uint32_t tick, nv; uint8_t varied, pvaried; float prev[BR_L_SMALL], cur[BR_L_SMALL]; } br_lent_s;
typedef struct { uint64_t key; uint32_t tick, nv; uint8_t varied, pvaried; float prev[BR_L_BIG], cur[BR_L_BIG]; } br_lent_b;
static br_lent_s g_br_ls[BR_L_NS];
static br_lent_b g_br_lb[BR_L_NB];
static struct { uint64_t base; uint32_t count, image; } g_br_lcnt[BR_L_CNT];
static uint32_t g_br_limage;
/* the words the pass changes in the lists a list runs (kept from step to step: the game does not write them again), with
 * the game's: put back once the image is sent */
enum { BR_UNDO_N = 65536 };
static struct { uint32_t addr, val; } g_br_undo[BR_UNDO_N];
static uint32_t g_br_nundo;
static void br_put(uint32_t *w, uint32_t a, uint32_t idx, uint32_t v, uint32_t salt) {
    if (w[idx] == v) return;
    if (salt >> 31) {
        if (g_br_nundo >= BR_UNDO_N) return; /* no room to put it back: left as the game wrote it */
        g_br_undo[g_br_nundo].addr = a + idx * 4u, g_br_undo[g_br_nundo].val = w[idx], ++g_br_nundo;
    }
    w[idx] = v;
}
static void br_putf(uint32_t *w, uint32_t a, uint32_t idx, float f, uint32_t salt) { uint32_t v; memcpy(&v, &f, 4); br_put(w, a, idx, v, salt); }
static void br_undo(Context *ctx) {
    while (g_br_nundo) { --g_br_nundo; mem_write32(ctx, g_br_undo[g_br_nundo].addr, g_br_undo[g_br_nundo].val); }
}
/* a combiner stage's constant colour (Planet Robobot's stage marker pulsing on the area map), the same way */
enum { BR_L_NC = 4096 };
static struct { uint64_t key; uint32_t tick, prev, cur; uint8_t varied, pvaried; } g_br_lc[BR_L_NC];


/* a 3x4 matrix (rows of x y z w, w the translation) between two: the translation and the scales each on a line, the
   rotation by its quaternion on the short way; 0 where it is not a rotation with scales (the caller then blends the
   elements, or leaves them) */
static int br_m34lerp(const float *a, const float *b, float t, float *o) {
    float q[2][4], sc[2][3], tr[2][3];
    for (int m = 0; m < 2; ++m) {
        const float *x = m ? b : a;
        float r[3][3];
        for (int c = 0; c < 3; ++c) {
            const float l = sqrtf(x[c] * x[c] + x[4 + c] * x[4 + c] + x[8 + c] * x[8 + c]);
            if (!(l > 1e-6f)) return 0;
            sc[m][c] = l;
            for (int rr = 0; rr < 3; ++rr) r[rr][c] = x[rr * 4 + c] / l;
        }
        for (int c = 0; c < 3; ++c) tr[m][c] = x[c * 4 + 3];
        const float d01 = r[0][0] * r[0][1] + r[1][0] * r[1][1] + r[2][0] * r[2][1];
        const float d02 = r[0][0] * r[0][2] + r[1][0] * r[1][2] + r[2][0] * r[2][2];
        const float d12 = r[0][1] * r[0][2] + r[1][1] * r[1][2] + r[2][1] * r[2][2];
        const float det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) + r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
        if (fabsf(d01) > 0.02f || fabsf(d02) > 0.02f || fabsf(d12) > 0.02f || det < 0.9f) return 0;
        const float tc = r[0][0] + r[1][1] + r[2][2];
        float w, xx, yy, zz;
        if (tc > 0.0f) { const float sq = sqrtf(tc + 1.0f) * 2.0f; w = 0.25f * sq; xx = (r[2][1] - r[1][2]) / sq; yy = (r[0][2] - r[2][0]) / sq; zz = (r[1][0] - r[0][1]) / sq; }
        else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) { const float sq = sqrtf(1.0f + r[0][0] - r[1][1] - r[2][2]) * 2.0f; w = (r[2][1] - r[1][2]) / sq; xx = 0.25f * sq; yy = (r[0][1] + r[1][0]) / sq; zz = (r[0][2] + r[2][0]) / sq; }
        else if (r[1][1] > r[2][2]) { const float sq = sqrtf(1.0f + r[1][1] - r[0][0] - r[2][2]) * 2.0f; w = (r[0][2] - r[2][0]) / sq; xx = (r[0][1] + r[1][0]) / sq; yy = 0.25f * sq; zz = (r[1][2] + r[2][1]) / sq; }
        else { const float sq = sqrtf(1.0f + r[2][2] - r[0][0] - r[1][1]) * 2.0f; w = (r[1][0] - r[0][1]) / sq; xx = (r[0][2] + r[2][0]) / sq; yy = (r[1][2] + r[2][1]) / sq; zz = 0.25f * sq; }
        q[m][0] = w, q[m][1] = xx, q[m][2] = yy, q[m][3] = zz;
    }
    float dot = q[0][0] * q[1][0] + q[0][1] * q[1][1] + q[0][2] * q[1][2] + q[0][3] * q[1][3];
    float sgn = 1.0f;
    if (dot < 0.0f) dot = -dot, sgn = -1.0f;
    float k0 = 1.0f - t, k1 = t;
    if (dot < 0.9995f) { const float om = acosf(dot), so = sinf(om); k0 = sinf((1.0f - t) * om) / so; k1 = sinf(t * om) / so; }
    float qq[4];
    for (int i = 0; i < 4; ++i) qq[i] = k0 * q[0][i] + sgn * k1 * q[1][i];
    const float n = sqrtf(qq[0] * qq[0] + qq[1] * qq[1] + qq[2] * qq[2] + qq[3] * qq[3]);
    if (!(n > 1e-6f)) return 0;
    for (int i = 0; i < 4; ++i) qq[i] /= n;
    const float w = qq[0], x = qq[1], y = qq[2], z = qq[3];
    const float R[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                           {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                           {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    for (int c = 0; c < 3; ++c) {
        const float s = sc[0][c] + (sc[1][c] - sc[0][c]) * t;
        for (int rr = 0; rr < 3; ++rr) o[rr * 4 + c] = R[rr][c] * s;
    }
    for (int c = 0; c < 3; ++c) o[c * 4 + 3] = tr[0][c] + (tr[1][c] - tr[0][c]) * t;
    return 1;
}

/* a 3x4 matrix that is not a rotation with scales (a sheared bone: Battle Royale's Kirby) turning by more than 0.3 an
   element in a step: each column between the two by its direction (on the line, made unit again) and its length, the
   translation on the line; 0 when a column turns by more than 120 degrees (left at the step's) */
static int br_collerp(const float *a, const float *b, float t, float *o) {
    for (int c = 0; c < 3; ++c) {
        float u[3], v[3], la = 0.0f, lb = 0.0f, d = 0.0f;
        for (int r = 0; r < 3; ++r) u[r] = a[r * 4 + c], v[r] = b[r * 4 + c], la += u[r] * u[r], lb += v[r] * v[r];
        la = sqrtf(la), lb = sqrtf(lb);
        if (!(la > 1e-6f && lb > 1e-6f)) return 0;
        for (int r = 0; r < 3; ++r) u[r] /= la, v[r] /= lb, d += u[r] * v[r];
        if (d < -0.5f) return 0;
        float m[3], lm = 0.0f;
        for (int r = 0; r < 3; ++r) m[r] = u[r] + (v[r] - u[r]) * t, lm += m[r] * m[r];
        lm = sqrtf(lm);
        if (!(lm > 1e-6f)) return 0;
        const float l = la + (lb - la) * t;
        for (int r = 0; r < 3; ++r) o[r * 4 + c] = m[r] / lm * l;
    }
    for (int r = 0; r < 3; ++r) o[r * 4 + 3] = a[r * 4 + 3] + (b[r * 4 + 3] - a[r * 4 + 3]) * t;
    return 1;
}

static void br_listpass(Context *ctx, uint32_t a, uint32_t b, uint32_t alpha_bits, uint32_t salt) {
    float alpha;
    memcpy(&alpha, &alpha_bits, 4);
    if (!salt) ++g_br_limage;
    if (b <= a || b - a > 0x400000u) return;
    uint32_t *w = (uint32_t *)(FASTMEM(ctx) + a);
    const uint32_t n = (b - a) >> 2;
    const int place = alpha < 0.999f;
    uint32_t tex[3] = {0, 0, 0}, cur_reg = 0, cur_f32 = 0;
    for (uint32_t i = 0; i + 1u < n;) {
        const uint32_t hdr = w[i + 1u], reg = hdr & 0xFFFFu, extra = (hdr >> 20) & 0x7FFu, consec = hdr >> 31, mask = (hdr >> 16) & 0xFu;
        if (i + 2u + extra > n) break;
        if (reg == 0x2C0u) {
            cur_f32 = w[i] >> 31, cur_reg = w[i] & 0xFFu;
        } else if (reg <= 0x9Du && reg + (consec ? extra : 0u) >= 0x85u) {
            const uint32_t bits = ((mask & 1u) ? 0xFFu : 0u) | ((mask & 2u) ? 0xFF00u : 0u) | ((mask & 4u) ? 0xFF0000u : 0u) | ((mask & 8u) ? 0xFF000000u : 0u);
            static const uint32_t regs[3] = {0x85u, 0x95u, 0x9Du};
            for (uint32_t u = 0; u < 3u; ++u) {
                if (regs[u] < reg || regs[u] > reg + (consec ? extra : 0u)) continue;
                const uint32_t off = consec ? regs[u] - reg : extra;
                tex[u] = (tex[u] & ~bits) | ((off ? w[i + 1u + off] : w[i]) & bits);
            }
        } else if ((reg == 0xC3u || reg == 0xCBu || reg == 0xD3u || reg == 0xDBu || reg == 0xF3u || reg == 0xFBu) && extra == 0u && mask == 0xFu) {
            /* paired as the blocks are; each channel that moves by less than 0.4 by the image's place, the rest left */
            uint64_t base = (((uint64_t)salt << 20) ^ (0x10000u | reg)) * 0x9E3779B97F4A7C15ull;
            for (uint32_t u = 0; u < 3u; ++u) base = (base ^ (tex[u] & 0x0FFFFFFFu)) * 0x9E3779B97F4A7C15ull;
            typeof(g_br_lcnt[0]) *c = &g_br_lcnt[(base >> 20) % BR_L_CNT];
            if (c->image != g_br_limage || c->base != base) c->image = g_br_limage, c->base = base, c->count = 0;
            const uint64_t key = base ^ ((uint64_t)(c->count++) * 0xC2B2AE3D27D4EB4Full);
            typeof(g_br_lc[0]) *e = &g_br_lc[(key >> 24) % BR_L_NC];
            const uint32_t now = w[i];
            if (e->key != key) e->key = key, e->tick = g_br_tick - 1u, e->cur = now, e->varied = e->pvaried = 0u;
            if (e->tick != g_br_tick) {
                const int follows = e->tick + 1u == g_br_tick;
                e->prev = follows ? e->cur : now, e->cur = now;
                e->pvaried = follows ? e->varied : 0u, e->varied = 0u, e->tick = g_br_tick;
            } else if (e->cur != now) {
                e->varied = 1u;
                if (!place) e->cur = now;
            }
            if (place && !e->varied && !e->pvaried && e->prev != e->cur) {
                uint32_t v = 0;
                for (uint32_t k = 0; k < 32u; k += 8u) {
                    const int x = (int)(e->prev >> k & 0xFFu), y = (int)(e->cur >> k & 0xFFu);
                    const int o = abs(y - x) > 102 ? y : (int)((float)x + (float)(y - x) * alpha + 0.5f);
                    v |= (uint32_t)o << k;
                }
                br_put(w, a, i, v, salt);
            }
        }
        if (reg >= 0x2C1u && reg <= 0x2C8u && cur_f32 && !consec) {
            const uint32_t nw = extra + 1u, nv = nw >> 2;
            const int pal = nv >= 6u && nv <= 96u && nv % 3u == 0u;
            const int blk = nv >= 5u && nv <= 32u && !pal; /* a layout's pane: its matrices and values, then the four corners' colours */
            /* in a skinned mesh's part (an odd name) only its palette: its other blocks put the next step's image wrong */
            if ((nw & 3u) == 0u && (pal || (!(salt & 1u) && (nv <= 4u || blk)))) {
                /* the block's place among the ones set up for the same draw */
                uint64_t base = (((uint64_t)salt << 16) ^ ((uint64_t)cur_reg << 8 | nv)) * 0x9E3779B97F4A7C15ull; /* the name in the low bits: the slot is taken from the middle ones */
                for (uint32_t u = 0; u < 3u; ++u) base = (base ^ (tex[u] & 0x0FFFFFFFu)) * 0x9E3779B97F4A7C15ull;
                typeof(g_br_lcnt[0]) *c = &g_br_lcnt[(base >> 20) % BR_L_CNT];
                if (c->image != g_br_limage || c->base != base) c->image = g_br_limage, c->base = base, c->count = 0;
                const uint64_t key = base ^ ((uint64_t)(c->count++) * 0xC2B2AE3D27D4EB4Full);
                const uint32_t r0 = 0u, rows = nv, nf = rows * 4u, cf = blk ? (nv - 4u) * 4u : 0u; /* a pane: its values, then (from cf) its corners' colours */
                uint32_t at[BR_L_BIG];
                float now[BR_L_BIG];
                for (uint32_t r = 0; r < rows; ++r)
                    for (uint32_t k = 0; k < 4u; ++k) {
                        const uint32_t widx = (r0 + r) * 4u + (3u - k);
                        at[r * 4u + k] = widx ? i + 1u + widx : i;
                        memcpy(&now[r * 4u + k], &w[at[r * 4u + k]], 4);
                    }
                float *prev, *cur;
                uint8_t *varied, *pvaried;
                uint32_t *tick;
                if (nf <= BR_L_SMALL) {
                    br_lent_s *e = &g_br_ls[(key >> 24) % BR_L_NS];
                    if (e->key != key || e->nv != nv) { e->key = key, e->nv = nv, e->tick = g_br_tick - 1u, e->varied = e->pvaried = 0u; memcpy(e->cur, now, nf * 4u); }
                    prev = e->prev, cur = e->cur, varied = &e->varied, pvaried = &e->pvaried, tick = &e->tick;
                } else {
                    br_lent_b *e = &g_br_lb[(key >> 24) % BR_L_NB];
                    if (e->key != key || e->nv != nv) { e->key = key, e->nv = nv, e->tick = g_br_tick - 1u, e->varied = e->pvaried = 0u; memcpy(e->cur, now, nf * 4u); }
                    prev = e->prev, cur = e->cur, varied = &e->varied, pvaried = &e->pvaried, tick = &e->tick;
                }
                if (*tick != g_br_tick) {
                    const int follows = *tick + 1u == g_br_tick;
                    if (follows) memcpy(prev, cur, nf * 4u);
                    memcpy(cur, now, nf * 4u);
                    if (!follows) memcpy(prev, cur, nf * 4u);
                    *pvaried = follows ? *varied : 0u, *varied = 0u, *tick = g_br_tick;
                } else if (memcmp(cur, now, nf * 4u)) {
                    *varied = 1u;
                    if (!place) memcpy(cur, now, nf * 4u); /* the step's own image: what the game ended at */
                }
                if (blk) {
                    /* the corners' colours, when all of them are in 0-1: each value that moves a little on its way, the rest left at the step's */
                    int unit = place && memcmp(prev + cf, cur + cf, (nf - cf) * 4u) != 0;
                    for (uint32_t k = cf; k < nf && unit; ++k) unit = prev[k] >= 0.0f && prev[k] <= 1.0f && cur[k] >= 0.0f && cur[k] <= 1.0f;
                    for (uint32_t k = cf; unit && k < nf; ++k) {
                        const float x = prev[k], y = cur[k];
                        if (x == y || fabsf(y - x) > 0.4f || (x == floorf(x) && y == floorf(y))) continue;
                        const float v = x + (y - x) * alpha;
                        br_putf(w, a, at[k], v, salt);
                    }
                    /* its values (a layer's scroll, its place): each that moves a little, by the image's place; one that jumps or
                     * goes from a whole number to another is left at the step's (Planet Robobot's sky behind Kirby on the map) */
                    for (uint32_t k = 0; place && !*varied && !*pvaried && k < cf; ++k) {
                        const float x = prev[k], y = cur[k];
                        if (!(x == x && y == y) || x == y || fabsf(y - x) > 0.4f * fmaxf(1.0f, fmaxf(fabsf(x), fabsf(y))) || (x == floorf(x) && y == floorf(y))) continue;
                        const float v = x + (y - x) * alpha;
                        br_putf(w, a, at[k], v, salt);
                    }
                } else if (place && !(nv > 2u && (*varied || *pvaried))) {
                    const uint32_t piece = nv <= 2u ? nf : nv == 4u ? 16u : 12u;
                    for (uint32_t p = 0; p * piece < nf; ++p) {
                        const float *x = prev + p * piece, *y = cur + p * piece;
                        int ok = 1, changed = 0;
                        for (uint32_t k = 0; k < piece && ok; ++k) {
                            if (!(x[k] == x[k] && y[k] == y[k])) { ok = 0; break; }
                            if (x[k] == y[k]) continue;
                            changed = 1;
                            /* a vec4 or the 4x4's last row: a value that jumps, or goes from a whole number to another, is left;
                               a matrix: only its translation is judged that way */
                            if (nv <= 2u || k >= 12u) { if (fabsf(y[k] - x[k]) > 0.4f * fmaxf(1.0f, fmaxf(fabsf(x[k]), fabsf(y[k]))) || (x[k] == floorf(x[k]) && y[k] == floorf(y[k]))) ok = 0; }
                            else if (!(salt & 1u) && (k & 3u) == 3u && fabsf(y[k] - x[k]) > 0.4f * fmaxf(1.0f, fmaxf(fabsf(x[k]), fabsf(y[k])))) ok = 0;
                        }
                        /* a skinned mesh's bone: its translation as the host judges the matrices it places (engine_interp.cpp),
                           a teleport only past max(500, 0.35 of the largest coordinate): Kirby's bones are in the world's
                           units, a hop over a fence moves them by a whole unit from near 0. The other matrices keep the rule
                           above (a view's translation that jumps is a cut in a cinematic) */
                        if (ok && nv > 2u && (salt & 1u)) {
                            const float dx = y[3] - x[3], dy = y[7] - x[7], dz = y[11] - x[11];
                            const float mg = fmaxf(100.0f, fmaxf(fmaxf(fmaxf(fabsf(x[3]), fabsf(x[7])), fmaxf(fabsf(x[11]), fabsf(y[3]))), fmaxf(fabsf(y[7]), fabsf(y[11]))));
                            if (!(sqrtf(dx * dx + dy * dy + dz * dz) <= fmaxf(500.0f, 0.35f * mg))) ok = 0;
                        }
                        if (!ok || !changed) continue;
                        float o[16];
                        if (nv > 2u && br_m34lerp(x, y, alpha, o)) {
                            for (uint32_t k = 12u; k < piece; ++k) o[k] = x[k] + (y[k] - x[k]) * alpha;
                        } else {
                            int rot = 1;
                            for (uint32_t k = 0; k < piece; ++k) if (nv > 2u && (k & 3u) < 3u && k < 12u && fabsf(y[k] - x[k]) > 0.3f) rot = 0;
                            if (!rot && !br_collerp(x, y, alpha, o)) continue;
                            if (rot) for (uint32_t k = 0; k < piece; ++k) o[k] = x[k] + (y[k] - x[k]) * alpha;
                            else for (uint32_t k = 12u; k < piece; ++k) o[k] = x[k] + (y[k] - x[k]) * alpha;
                        }
                        for (uint32_t k = 0; k < piece; ++k) br_putf(w, a, at[p * piece + k], o[k], salt);
                    }
                }
            }
        }
        i += 2u + extra;
        i += i & 1u;
    }
}



/* a skinned mesh's bones (f_0013EE18, f_0013F1E0: r1 = the list's cursor, r3 = the mesh): written straight into the
 * scene's own list, out of the pass's reach; the part written is given to the pass, named by the mesh (Kirby's pose) */
static void br_skin(Context *ctx, void (*fn)(Context *)) {
    if (!g_br_draw) { CALL(fn); return; }
    const uint32_t cp = ctx->r[1], a = mem_read32(ctx, cp), salt = ctx->r[3] | 1u;
    CALL(fn);
    const uint32_t ret_pc = ctx->r[15] | (ctx->thumb ? 1u : 0u), result = ctx->r[0];
    br_listpass(ctx, a, mem_read32(ctx, cp), g_br_alpha, salt);
    ctx->r[0] = result;
    RETURN_TO(ret_pc);
}
RECOMP_OVERRIDE(0x00118FAC) { br_skin(ctx, RECOMP_ORIGINAL(0x00118FAC)); }
RECOMP_OVERRIDE(0x00119374) { br_skin(ctx, RECOMP_ORIGINAL(0x00119374)); }

/* the scene's own lists (requests to run a list, 7 words each, at the bound list's +0x18, their count at +0x20): built
 * apart from the one the pass reads (Planet Robobot's area maps: the sparkles' uniforms, the materials' colours); each
 * given to the pass, named by its place among the requests */
static void br_reqpass(Context *ctx, uint32_t lp0) {
    const uint32_t cl = mem_read32(ctx, 0x00C3C5A8u + 0x9Cu), lp1 = mem_read32(ctx, 0x00C081C0u);
    if (!cl) return;
    const uint32_t ra = mem_read32(ctx, cl + 0x18u), rn = mem_read32(ctx, cl + 0x20u);
    uint32_t jr[4] = {0, 0, 0, 0}; /* the jump registers, kept by the GPU from one request to the next */
    for (uint32_t q = 0; ra && q < rn && q < 64u; ++q) {
        const uint32_t at = ra + q * 28u, a = mem_read32(ctx, at + 4u), size = mem_read32(ctx, at + 8u);
        if (mem_read32(ctx, at) != 1u) continue;
        if (size >= 0x40u && size <= 0x100000u && !(a < lp1 && a + size > lp0)) br_listpass(ctx, a, a + size, g_br_alpha, (q + 1u) << 1);
        uint32_t seen = 0;
        br_walk(ctx, a, size, 0, &seen, jr);
    }
}

/* the lists a list runs (a size and a place written to 0x238-0x23B, then a write to 0x23C/0x23D; the GPU keeps those
 * registers from one list to the next): the area map's materials, each a few commands run from the scene's small lists.
 * Each is given to the pass, named by its own place (the same from step to step): the stage marker's turning ring, the
 * materials' colours. Named by their place along the chain instead, some were paired wrong (white images) */
static void br_walk(Context *ctx, uint32_t a, uint32_t bytes, int depth, uint32_t *seen, uint32_t *jr) {
    /* a jump does not come back: the chain is followed list after list */
    const uint32_t heap = a >= 0x30000000u ? 0x30000000u : 0x14000000u; /* where the linear heap is (0x14000000: a state saved before 2026-12-16) */
    for (; a && bytes >= 8u && bytes <= 0x100000u && ++*seen <= 20000u; ++depth) {
        if (depth) br_listpass(ctx, a, a + bytes, g_br_alpha, 0x80000000u | ((a >> 1) & ~1u)); /* even: not a skinned mesh's */
        const uint32_t *w = (const uint32_t *)(FASTMEM(ctx) + a), nn = bytes >> 2;
        uint32_t next = 0, nbytes = 0;
        for (uint32_t i = 0; i + 1u < nn && !next;) {
            const uint32_t h = w[i + 1u], r = h & 0xFFFFu, ex = (h >> 20) & 0x7FFu, cs = h >> 31;
            if (i + 2u + ex > nn) break;
            for (uint32_t k = 0; k <= ex && !next; ++k) {
                const uint32_t rr = cs ? r + k : r, v = k ? w[i + 1u + k] : w[i];
                if (rr >= 0x238u && rr <= 0x23Bu) jr[rr - 0x238u] = v * 8u;
                else if (rr == 0x23Cu || rr == 0x23Du) {
                    const uint32_t p = jr[2u + rr - 0x23Cu];
                    next = p >= 0x18000000u && p < 0x18600000u ? p - 0x18000000u + 0x1F000000u : p >= 0x20000000u && p < 0x28000000u ? p - 0x20000000u + heap : 0u;
                    nbytes = jr[rr - 0x23Cu];
                    if (!next) nbytes = 0, next = 1u; /* a place out of reach: the chain ends */
                }
            }
            i += 2u + ex;
            i += i & 1u;
        }
        a = next > 1u ? next : 0u, bytes = nbytes;
    }
}
