#include "overrides.h"

/*
 * Kirby: Triple Deluxe (EUR, 000400000010C000) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * HAL Laboratory's loop (f_0x00101900, once per step, 60 a second), decompiled:
 *   the scene's draw (f_0x00101608(this, scene): for each of the three views, the scene's own draw, vt+0x18, into the
 *   command list; the list is started at once (mode 0 of the GFX object, f_0x002328A4) or at the submit);
 *   the scene's logic (vt+0x0C), the list submitted (f_0x002328F8: split, run, waited for, stopped) and shown
 *   (f_0x001A75D8); the scene's logic (vt+0x10).
 * Here the draw runs once per image shown (K a step, 2 or 3 at 144): the images before the last are drawn into a list
 * that is not started early, submitted at once (as the submit does it with the GFX object's mode forced to 2), the
 * transfer published, the image given to the host's queue; the last one is the game's own course (its submit and
 * present, f_0x002328F8 and f_0x001A75D8 below). The logic runs once. The host places each matrix the game sends
 * (by the address the game reads it from) where it is at the image's time.
 * Before (bench-ref/avant-manques/000400000010C000.c.avant-redessin): the finished list replayed, its matrices paired by rank.
 */

enum { td_SENTINEL = 0x00101A28u };

static uint32_t g_td_inner = 0u;   /* the override's own call of the draw: the game's code runs as it is */
static uint32_t g_td_defer = 0u;   /* the draw of an image before the last: its list is not started early */
static uint32_t g_td_gfx = 0u;     /* the GFX object, seen by the draw's call of the begin */
static uint32_t g_td_need_present = 0u;
static uint32_t g_td_draw = 0u;    /* the override's own draw is under way: the matrices sent are the host's to place */
static uint32_t g_td_image = 0u;   /* the images drawn, counted */
static uint32_t g_td_n54 = 0u, g_td_nlast = 0u;
static uint32_t g_td_tick = 0u;    /* the steps drawn, counted */
static uint32_t g_td_alpha = 0x3F800000u; /* this image's place between the step before and this one (float bits) */

#include <stdlib.h>
static void td_listpass(Context *ctx, uint32_t a, uint32_t b, uint32_t alpha_bits);

static inline int td_call_arm_inner(Context *ctx, uint32_t entry, uint32_t sentinel) {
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
static inline int td_call_arm(Context *ctx, uint32_t entry, uint32_t sentinel) { return td_call_arm_inner(ctx, entry, sentinel); }

/* the begin of a list (r0 = GFX object): not started early while an image before the last is drawn */
RECOMP_OVERRIDE(0x002328A4) {
    g_td_gfx = ctx->r[0];
    if (g_td_defer) {
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x002328A4));
}

/* the scene's draw (r0 = this, r1 = the scene) */
RECOMP_OVERRIDE(0x00101608) {
    if (g_td_inner) {
        CALL(RECOMP_ORIGINAL(0x00101608));
        return;
    }
    const uint32_t self = ctx->r[0], scene = ctx->r[1];
    const uint32_t saved_lr = ctx->r[14];
    

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00101608u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (!enabled || !(int8_t)mem_read8(ctx, self + 4u + 0x11u)) { /* no draw this step: the game's own function */
        ctx->r[0] = self, ctx->r[1] = scene;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00101608));
        return;
    }

    ctx->r[0] = 2u; /* 2: the game draws every image itself, one image per refresh of the display */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x00101608u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    
    const uint32_t g_nngx = mem_read32(ctx, 0x00540CE8u);
    const uint32_t g_nngx_swap = mem_read32(ctx, 0x001094C8u);

    ++g_td_tick;
    
    for (uint32_t sub = 0; sub + 1u < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00101608u, 0xF0u);
        g_td_alpha = ctx->r[0];

        g_td_gfx = 0u;
        g_td_defer = 1u, g_td_inner = 1u, g_td_draw = 1u, ++g_td_image;
        ctx->r[0] = self, ctx->r[1] = scene;
        
        
        const uint32_t lp0 = mem_read32(ctx, 0x00611688u);
        const int drawn = td_call_arm(ctx, 0x00101608u, td_SENTINEL);
        
        if (!getenv("NOLIST")) td_listpass(ctx, lp0, mem_read32(ctx, 0x00611688u), g_td_alpha);
        
        g_td_defer = 0u, g_td_inner = 0u, g_td_draw = 0u;
        const uint32_t gfx = g_td_gfx;
        if (!drawn) {  return; }
        if (!gfx) { /* nothing drawn after all */
            
            ctx->r[12] = 53u;
            SVC(0x00101608u, 0xF0u);
            break;
        }

        /* the list submitted: the game's own, with the GFX object's mode forced to 2 (started here, run, waited for) */
        if (!td_call_arm(ctx, 0x003E1D00u, td_SENTINEL)) {  return; }
        const uint8_t orig_mode = mem_read8(ctx, gfx + 0xC0u);
        mem_write8(ctx, gfx + 0xC0u, 2u);
        g_td_inner = 1u;
        ctx->r[0] = gfx;
        const int ok = td_call_arm(ctx, 0x002328F8u, 0x002328FCu);
        g_td_inner = 0u;
        mem_write8(ctx, gfx + 0xC0u, orig_mode);

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00101608u, 0xF0u);
        if (!ok) {  return; }

        /* publish the transfer by nngxSwapbuffers(0x402) WITHOUT flipping the swap index */
        const uint32_t swap0 = g_nngx_swap ? mem_read32(ctx, g_nngx_swap + 0x14Cu) : 0u;
        const uint32_t swap1 = g_nngx_swap ? mem_read32(ctx, g_nngx_swap + 0x150u) : 0u;
        ctx->r[0] = 0x00000402u;
        if (!td_call_arm(ctx, 0x00109338u, 0x002328FCu)) {  return; }
        if (g_nngx_swap) {
            mem_write32(ctx, g_nngx_swap + 0x14Cu, swap0);
            mem_write32(ctx, g_nngx_swap + 0x150u, swap1);
        }

        
        ctx->r[0] = 5u; /* 5: the image just drawn, into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u; ++g_td_n54;
        SVC(0x00101608u, 0xF0u);

        /* budget guard without a mid-step sleep: when late, straight to the step's last image */
        ctx->r[12] = 63u;
        SVC(0x00101608u, 0xF0u);
        if (ctx->r[2]) break;
    }
    (void)g_nngx;

    /* the last image: the game's own draw (and, after it, its own submit and present) */
    ctx->r[0] = sub_count - 1u;
    ctx->r[1] = sub_count;
    ctx->r[12] = 52u;
    SVC(0x00101608u, 0xF0u);
    g_td_alpha = ctx->r[0]; /* the last image's own place: below 1 when the display's refreshes do not fall on the step's end */
    
    g_td_draw = 1u, ++g_td_image;
    ctx->r[0] = self, ctx->r[1] = scene;
    ctx->r[14] = saved_lr;
    
        const uint32_t lp0 = mem_read32(ctx, 0x00611688u);
    /* the game's own draw, called as the others (a slice ended inside it: the frames below are the run loop's, and the
     * end of this function would never run: the last image's present was lost on 6 % of the steps) */
    g_td_inner = 1u;
    const int last_ok = td_call_arm(ctx, 0x00101608u, td_SENTINEL);
    g_td_inner = 0u;
    if (!last_ok) return;
    const uint32_t ret_pc = saved_lr;
    
        if (!getenv("NOLIST")) td_listpass(ctx, lp0, mem_read32(ctx, 0x00611688u), g_td_alpha);
    g_td_draw = 0u;
    ctx->r[12] = 53u; /* the last image is drawn */
    SVC(0x00101608u, 0xF0u);
    g_td_need_present = 1u;
    
    
    
    RETURN_TO(ret_pc);
}

/* the present (right after the submit): the last image of the step, into the host's queue */
RECOMP_OVERRIDE(0x001A75D8) {
    
    CALL(RECOMP_ORIGINAL(0x001A75D8));
    if (g_td_need_present) {
        const uint32_t ret_pc = ctx->r[15] | (ctx->thumb ? 1u : 0u);
        const uint32_t ret_r0 = ctx->r[0];
        g_td_need_present = 0u;

        ctx->r[0] = 5u;
        ctx->r[12] = 54u; ++g_td_n54; ++g_td_nlast;
        SVC(0x001A75D8u, 0xF0u);

        ctx->r[0] = ret_r0;
        RETURN_TO(ret_pc);
    }
}

#include <stdlib.h>
static int g_td_off[4] = {-1, -1, -1, -1}; /* diagnostic switches NOH1..NOH4 (the environment): a hook left out */
static uint32_t td_nohlr(void) { static int init; static uint32_t v; if (!init) { const char *e = getenv("NOHLR"); v = e ? (uint32_t)strtoul(e, NULL, 16) : 0u; init = 1; } return v; }
static int td_off(int k) { if (g_td_off[k] < 0) { char n[8] = "NOH0"; n[3] = (char)('1' + k); g_td_off[k] = getenv(n) != NULL; } return g_td_off[k]; }
/* a 3x4 matrix written into a list (r0 = the place, r1 = the matrix, r2 = the header word): while the override draws,
 * the host writes it where the matrix read from that address is at the image's time */
RECOMP_OVERRIDE(0x0040EEF4) {
    
    if (g_td_draw && !td_off(0)) {
        const uint32_t dst = ctx->r[0], src = ctx->r[1];
        const uint32_t lr = ctx->r[14];
        if ((lr == 0x0039BCF0u && (td_nohlr() & 1u)) || (lr == 0x0039BD14u && (td_nohlr() & 2u)) || (lr == 0x0039BE10u && (td_nohlr() & 4u))) { CALL(RECOMP_ORIGINAL(0x0040EEF4)); return; }
        /* the sends from a copy on the stack are followed by a name: the pass's object (r4 of f_0039BDAC: the view),
         * the mesh (r7 of f_0039BB00: its second matrix) */
        /* the matrix at f_0052E2.. is the one result in a scratch place, the same for each object: followed by its place in
         * the finished list instead (hook-list.c) */
        if (lr == 0x0052E330u) { CALL(RECOMP_ORIGINAL(0x0040EEF4)); return; }
        const uint32_t key = lr == 0x0039BE10u ? ctx->r[4] : lr == 0x0039BD14u ? ctx->r[7] + 1u : 0u;
        
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x0040EEF4u, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0040EEF4));
}

/* the same for a 4x4 matrix (the projection) */
RECOMP_OVERRIDE(0x0040EF30) {
    
    if (g_td_draw && !td_off(1)) {
        const uint32_t dst = ctx->r[0], src = ctx->r[1];
        ctx->r[12] = 22u;
        SVC(0x0040EF30u, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0040EF30));
}
/* the Mtx34 copy (f_0040EED4: 12 floats from r1 to r0, row by row): at the two places where the draw copies an
 * object's world matrix (object+0x80) into the shader's matrix pool / a temporary, the host places it (by the object's
 * address) where it is at the image's time; its rows come back in the order the host writes uniforms (w first) and
 * are turned round into the game's */
RECOMP_OVERRIDE(0x0040EED4) {
    const uint32_t lr = ctx->r[14];
    
    if (g_td_draw && !td_off(2) && (lr == 0x0059DC28u || lr == 0x0059DD48u)) {
        const uint32_t dst = ctx->r[0], src = ctx->r[1], tmp = ctx->r[13] - 0x40u;
        ctx->r[0] = tmp;
        ctx->r[3] = 0u;
        ctx->r[12] = 78u;
        SVC(0x0040EED4u, 0xF0u);
        if (ctx->r[12]) {
            for (uint32_t i = 0; i < 3u; ++i)
                for (uint32_t k = 0; k < 4u; ++k) mem_write32(ctx, dst + (i * 4u + k) * 4u, mem_read32(ctx, tmp + (i * 4u + 3u - k) * 4u));
            ctx->r[0] = dst, ctx->r[1] = src + 24u, ctx->r[2] = dst + 24u;
            RETURN_TO(lr);
            return;
        }
        ctx->r[0] = dst, ctx->r[1] = src;
    }
    CALL(RECOMP_ORIGINAL(0x0040EED4));
}

/* the UI quad's caller (f_00587CD4(this, list, node, colours, ..)): the quad's opacity (node+0xB5) and colours
 * (colours+0x10..0x17) are the step's; while the override draws they are given the value between the step before's and
 * this step's, by the image's place (fades, menu transitions), then put back. Named by the node */
enum { TD_Q_N = 4096, TD_Q_B = 9 };
static struct { uint32_t obj, tick; uint8_t prev[TD_Q_B], cur[TD_Q_B]; } g_td_q[TD_Q_N];
RECOMP_OVERRIDE(0x00587CD4) {
    if (!g_td_draw || td_off(3)) {
        CALL(RECOMP_ORIGINAL(0x00587CD4));
        return;
    }
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], node = ctx->r[2], col = ctx->r[3], lr = ctx->r[14];
    float alpha;
    memcpy(&alpha, &g_td_alpha, 4);
    uint8_t saved[TD_Q_B], now[TD_Q_B];
    now[0] = mem_read8(ctx, node + 0xB5u);
    for (uint32_t i = 0; i < 8u; ++i) now[1u + i] = mem_read8(ctx, col + 0x10u + i);
    typeof(g_td_q[0]) *e = &g_td_q[(node >> 4) % TD_Q_N];
    if (e->obj != node || e->tick != g_td_tick) {
        const int follows = e->obj == node && e->tick + 1u == g_td_tick;
        if (follows) memcpy(e->prev, e->cur, TD_Q_B);
        memcpy(e->cur, now, TD_Q_B);
        if (!follows) memcpy(e->prev, e->cur, TD_Q_B);
        e->obj = node, e->tick = g_td_tick;
    }
    for (uint32_t i = 0; i < TD_Q_B; ++i) {
        saved[i] = now[i];
        const float v = (float)e->prev[i] + ((float)e->cur[i] - (float)e->prev[i]) * alpha;
        const uint8_t b = (uint8_t)(v + 0.5f);
        if (i == 0) mem_write8(ctx, node + 0xB5u, b); else mem_write8(ctx, col + 0x10u + i - 1u, b);
    }
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = node, ctx->r[3] = col, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x00587CD4));
    const uint32_t ret_pc = ctx->r[15] | (ctx->thumb ? 1u : 0u), result = ctx->r[0];
    mem_write8(ctx, node + 0xB5u, saved[0]);
    for (uint32_t i = 0; i < 8u; ++i) mem_write8(ctx, col + 0x10u + i, saved[1u + i]);
    ctx->r[0] = result;
    RETURN_TO(ret_pc);
}

/* what the game leaves at the step's rate in the list it builds for an image: its shader uniform blocks (a colour, a
 * fade's, a scroll: 1 or 2 vec4; a 3x4 or 4x4 matrix; a palette of bones, 3 vec4 each), that the host's own
 * blending of command lists puts between the step before's and this step's. Read off the finished list, before it is
 * submitted: each block is paired with the same one of the step before (same register, size, textures set up for the
 * draw and place among those), and given the value by the image's place. A step's own image is only noted.
 *  - 1 or 2 vec4: a value that jumps (more than 0.4 of its size) or goes from a whole number to another is left at
 *    the step's;
 *  - matrices: the same for each, and a rotation turning by more than 0.3 an element in a step is left;
 *  - a block that already differs between the images of a step was placed by the game itself (the sends it follows
 *    through the host): left alone, and so is one that did the step before.
 * Layout of a block: [param = the first word][header 0x2C1..0x2C8][the other words], w z y x for each vec4, after a
 * 0x2C0 command naming the register and the word type. */
enum { TD_L_SMALL = 16, TD_L_BIG = 384, TD_L_NS = 16384, TD_L_NB = 256, TD_L_CNT = 4096 };
typedef struct { uint64_t key; uint32_t tick, nv; uint8_t varied, pvaried; float prev[TD_L_SMALL], cur[TD_L_SMALL]; } td_lent_s;
typedef struct { uint64_t key; uint32_t tick, nv; uint8_t varied, pvaried; float prev[TD_L_BIG], cur[TD_L_BIG]; } td_lent_b;
static td_lent_s g_td_ls[TD_L_NS];
static td_lent_b g_td_lb[TD_L_NB];
static struct { uint64_t base; uint32_t count, image; } g_td_lcnt[TD_L_CNT];
static uint32_t g_td_limage;


/* a 3x4 matrix (rows of x y z w, w the translation) between two: the translation and the scales each on a line, the
   rotation by its quaternion on the short way; 0 where it is not a rotation with scales (the caller then blends the
   elements, or leaves them) */
static int td_m34lerp(const float *a, const float *b, float t, float *o) {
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

static void td_listpass(Context *ctx, uint32_t a, uint32_t b, uint32_t alpha_bits) {
    float alpha;
    memcpy(&alpha, &alpha_bits, 4);
    ++g_td_limage;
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
        } else if (reg >= 0x2C1u && reg <= 0x2C8u && cur_f32 && !consec) {
            const uint32_t nw = extra + 1u, nv = nw >> 2;
            const int pal = nv >= 6u && nv <= 96u && nv % 3u == 0u;
            const int blk = nv >= 5u && nv <= 32u && !pal; /* a layout's pane: its matrices and values, then the four corners' colours */
            if ((nw & 3u) == 0u && (nv <= 4u || pal || blk)) {
                /* the block's place among the ones set up for the same draw */
                uint64_t base = ((uint64_t)cur_reg << 8 | nv) * 0x9E3779B97F4A7C15ull;
                for (uint32_t u = 0; u < 3u; ++u) base = (base ^ (tex[u] & 0x0FFFFFFFu)) * 0x9E3779B97F4A7C15ull;
                typeof(g_td_lcnt[0]) *c = &g_td_lcnt[(base >> 20) % TD_L_CNT];
                if (c->image != g_td_limage || c->base != base) c->image = g_td_limage, c->base = base, c->count = 0;
                const uint64_t key = base ^ ((uint64_t)(c->count++) * 0xC2B2AE3D27D4EB4Full);
                const uint32_t r0 = blk ? nv - 4u : 0u, rows = blk ? 4u : nv, nf = rows * 4u;
                uint32_t at[TD_L_BIG];
                float now[TD_L_BIG];
                for (uint32_t r = 0; r < rows; ++r)
                    for (uint32_t k = 0; k < 4u; ++k) {
                        const uint32_t widx = (r0 + r) * 4u + (3u - k);
                        at[r * 4u + k] = widx ? i + 1u + widx : i;
                        memcpy(&now[r * 4u + k], &w[at[r * 4u + k]], 4);
                    }
                float *prev, *cur;
                uint8_t *varied, *pvaried;
                uint32_t *tick;
                if (nf <= TD_L_SMALL) {
                    td_lent_s *e = &g_td_ls[(key >> 24) % TD_L_NS];
                    if (e->key != key || e->nv != nv) { e->key = key, e->nv = nv, e->tick = g_td_tick - 1u, e->varied = e->pvaried = 0u; memcpy(e->cur, now, nf * 4u); }
                    prev = e->prev, cur = e->cur, varied = &e->varied, pvaried = &e->pvaried, tick = &e->tick;
                } else {
                    td_lent_b *e = &g_td_lb[(key >> 24) % TD_L_NB];
                    if (e->key != key || e->nv != nv) { e->key = key, e->nv = nv, e->tick = g_td_tick - 1u, e->varied = e->pvaried = 0u; memcpy(e->cur, now, nf * 4u); }
                    prev = e->prev, cur = e->cur, varied = &e->varied, pvaried = &e->pvaried, tick = &e->tick;
                }
                if (*tick != g_td_tick) {
                    const int follows = *tick + 1u == g_td_tick;
                    if (follows) memcpy(prev, cur, nf * 4u);
                    memcpy(cur, now, nf * 4u);
                    if (!follows) memcpy(prev, cur, nf * 4u);
                    *pvaried = follows ? *varied : 0u, *varied = 0u, *tick = g_td_tick;
                } else if (memcmp(cur, now, nf * 4u)) {
                    *varied = 1u;
                    if (!place) memcpy(cur, now, nf * 4u); /* the step's own image: what the game ended at */
                }
                if (blk) {
                    /* the corners' colours, when all of them are in 0-1: each value that moves a little on its way, the rest left at the step's */
                    int unit = place && memcmp(prev, cur, nf * 4u) != 0;
                    for (uint32_t k = 0; k < nf && unit; ++k) unit = prev[k] >= 0.0f && prev[k] <= 1.0f && cur[k] >= 0.0f && cur[k] <= 1.0f;
                    for (uint32_t k = 0; unit && k < nf; ++k) {
                        const float x = prev[k], y = cur[k];
                        if (x == y || fabsf(y - x) > 0.4f || (x == floorf(x) && y == floorf(y))) continue;
                        const float v = x + (y - x) * alpha;
                        memcpy(&w[at[k]], &v, 4);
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
                            else if ((k & 3u) == 3u && fabsf(y[k] - x[k]) > 0.4f * fmaxf(1.0f, fmaxf(fabsf(x[k]), fabsf(y[k])))) ok = 0;
                        }
                        if (!ok || !changed) continue;
                        float o[16];
                        if (nv > 2u && td_m34lerp(x, y, alpha, o)) {
                            for (uint32_t k = 12u; k < piece; ++k) o[k] = x[k] + (y[k] - x[k]) * alpha;
                        } else {
                            int rot = 1;
                            for (uint32_t k = 0; k < piece; ++k) if (nv > 2u && (k & 3u) < 3u && k < 12u && fabsf(y[k] - x[k]) > 0.3f) rot = 0;
                            if (!rot) continue;
                            for (uint32_t k = 0; k < piece; ++k) o[k] = x[k] + (y[k] - x[k]) * alpha;
                        }
                        for (uint32_t k = 0; k < piece; ++k) memcpy(&w[at[p * piece + k]], &o[k], 4);
                    }
                }
            }
        }
        i += 2u + extra;
        i += i & 1u;
    }
}


