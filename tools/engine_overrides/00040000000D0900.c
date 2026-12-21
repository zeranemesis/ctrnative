#include "overrides.h"
#include <string.h>

/*
 * Pokemon Art Academy (EUR, 0004000000D0900) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * One step (60 a second) is the main loop's turn f_001023A0 (0x00102408..0x00102498): the game's update, then the top
 * screen's frame f_00104360 (called at 0x00102450: its scene drawn by f_0010C978(0), then f_0010AA6C -> f_001119F0, which
 * runs the screen's list and waits for it at once, 0x00111A88 / 0x00111A8C), then the bottom screen's f_001045E4.
 * Here the top screen's frame runs once per image shown (nested calls), the step's own image last, as the console draws
 * it; each image's list is the game's own, run and waited for by the game, its picture (the top screen's transfer)
 * shown through the host's queue (native 54, r0 7). The bottom screen stays at the game's rate (native 75).
 *
 * What is placed at the image's time, between the step before's (noted at that step's own image) and this step's:
 * - the 2D nodes' places: the screens are trees of nodes drawn by f_001A0EE8(node, ..., parent matrix, s0 parent
 *   opacity), each node's local 4x4 matrix made on the stack from its fields at each draw, times the parent's by
 *   f_001C5B88 (at 0x001A0F90, out = local x parent, row vectors): the local matrix, named by the node's address. The
 *   children are drawn from the node's placed matrix.
 * - the quads' colours (fades, a node's opacity among them): each quad the game draws is 7 vec4 of uniforms, f_001C5974
 *   (0x2C1, 28 words, from r2) at 0x001702B4: 2 of texture coordinates, the colour, the 4 corners. A quad is named by
 *   the stack's depth at that call (its caller) and its rank among that depth's in the draw; its colour is placed when
 *   its texture coordinates are the step before's.
 * shortcut: a node moved more than PAA_MAX_MOVE pixels in a step is a cut (shown as it is); a node or a quad that was
 * not drawn the step before is shown as it is; a quad drawn before the others of its depth that appeared this step
 * takes their ranks (no colour placed for those).
 *
 * Before (bench-ref/avant-manques/00040000000D0900.c.avant-redessin-paa): the step's finished list replayed (mode 3),
 * the panes' corners moved in the list.
 */

enum {
    PAA_STEP = 0x00104360u, PAA_STEP_LR = 0x00102454u, PAA_MUL_LR = 0x001A0F94u, PAA_UNI = 0x001C5974u,
    PAA_UNI_LR = 0x001702B4u, PAA_SENTINEL = 0x0016E830u, /* a literal pool word (not a code entry) */
    PAA_IMAGES = 8, PAA_NODES = 4096, PAA_QUADS = 8192, PAA_DEPTHS = 64, PAA_MAX_MOVE = 160
};

typedef struct { uint32_t node, gen; float m[16]; } PaaNode;
typedef struct { uint32_t key, gen; uint32_t w[12]; } PaaQuad;
/* [g_paa_cur]: this step's, noted at its own image; the other: the step before's */
static PaaNode g_paa_node[2][PAA_NODES];
static PaaQuad g_paa_quad[2][PAA_QUADS];
static uint32_t g_paa_cur = 0u, g_paa_gen = 1u;
static uint32_t g_paa_inner = 0u; /* the override's own call of the frame */
static uint32_t g_paa_draw = 0u;  /* 1: an image before the step's own (placed); 2: the step's own (noted) */
static uint32_t g_paa_uni_inner = 0u;
static float g_paa_alpha = 1.0f;
static uint32_t g_paa_depth_sp[PAA_DEPTHS], g_paa_depth_n[PAA_DEPTHS], g_paa_depths = 0u; /* the draw's quads by depth */

static inline int paa_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = PAA_SENTINEL;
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
        if (ctx->r[15] == PAA_SENTINEL && !ctx->thumb) {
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

static float paa_f(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
static uint32_t paa_u(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }

static PaaNode *paa_node(uint32_t t, uint32_t node, uint32_t gen, int make) {
    uint32_t h = (node * 2654435761u) >> 20;
    for (uint32_t probe = 0; probe < 64u; ++probe, h = (h + 1u) & (PAA_NODES - 1u)) {
        PaaNode *e = &g_paa_node[t][h];
        if (e->gen != gen) {
            if (!make) return 0;
            e->gen = gen, e->node = node;
            return e;
        }
        if (e->node == node) return e;
    }
    return 0;
}

static PaaQuad *paa_quad(uint32_t t, uint32_t key, uint32_t gen, int make) {
    uint32_t h = (key * 2654435761u) >> 19;
    for (uint32_t probe = 0; probe < 64u; ++probe, h = (h + 1u) & (PAA_QUADS - 1u)) {
        PaaQuad *e = &g_paa_quad[t][h];
        if (e->gen != gen) {
            if (!make) return 0;
            e->gen = gen, e->key = key;
            return e;
        }
        if (e->key == key) return e;
    }
    return 0;
}

/* the node's local matrix times its parent's, in the tree's draw (r5 the node, r1 its local matrix) */
RECOMP_OVERRIDE(0x001C5B88) {
    if (g_paa_draw && ctx->r[14] == PAA_MUL_LR) {
        const uint32_t node = ctx->r[5], at = ctx->r[1];
        float m[16];
        for (uint32_t w = 0; w < 16u; ++w) m[w] = paa_f(mem_read32(ctx, at + w * 4u));
        if (g_paa_draw == 2u) {
            PaaNode *e = paa_node(g_paa_cur, node, g_paa_gen, 1);
            if (e) memcpy(e->m, m, sizeof m);
        } else {
            const PaaNode *e = paa_node(g_paa_cur ^ 1u, node, g_paa_gen - 1u, 0);
            int ok = e && memcmp(m, e->m, sizeof m);
            for (uint32_t w = 0; w < 16u && ok; ++w) {
                const float d = m[w] - e->m[w];
                if (!(d > -PAA_MAX_MOVE && d < PAA_MAX_MOVE)) ok = 0;
            }
            if (ok) {
                for (uint32_t w = 0; w < 16u; ++w)
                    if (m[w] != e->m[w]) mem_write32(ctx, at + w * 4u, paa_u(e->m[w] + (m[w] - e->m[w]) * g_paa_alpha));
            }
        }
    }
    CALL(RECOMP_ORIGINAL(0x001C5B88));
}

/* a block of vertex-shader uniforms into the list (r0 the register, r1 its words, r2 where from) */
RECOMP_OVERRIDE(0x001C5974) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_paa_uni_inner || !g_paa_draw || saved_lr != PAA_UNI_LR ||
        ctx->r[0] != 0x2C1u || ctx->r[1] != 28u) {
        CALL(RECOMP_ORIGINAL(0x001C5974));
        return;
    }
    const uint32_t src = ctx->r[2], sp = ctx->r[13];
    uint32_t d = 0u;
    while (d < g_paa_depths && g_paa_depth_sp[d] != sp) ++d;
    if (d == g_paa_depths && d < PAA_DEPTHS) g_paa_depth_sp[d] = sp, g_paa_depth_n[d] = 0u, ++g_paa_depths;
    if (d == PAA_DEPTHS) {
        CALL(RECOMP_ORIGINAL(0x001C5974));
        return;
    }
    const uint32_t key = sp * 0x9E3779B1u ^ ++g_paa_depth_n[d] * 0x85EBCA77u;
    uint32_t w[12];
    for (uint32_t k = 0; k < 12u; ++k) w[k] = mem_read32(ctx, src + k * 4u);
    if (g_paa_draw == 2u) {
        PaaQuad *e = paa_quad(g_paa_cur, key, g_paa_gen, 1);
        if (e) memcpy(e->w, w, sizeof w);
        CALL(RECOMP_ORIGINAL(0x001C5974));
        return;
    }
    const PaaQuad *e = paa_quad(g_paa_cur ^ 1u, key, g_paa_gen - 1u, 0);
    int ok = e && !memcmp(w, e->w, 8u * 4u) && memcmp(w + 8, e->w + 8, 4u * 4u);
    for (uint32_t k = 8; k < 12u && ok; ++k) {
        const float a = paa_f(e->w[k]), b = paa_f(w[k]);
        if (!(a >= -1.0f && a <= 2.0f && b >= -1.0f && b <= 2.0f)) ok = 0;
    }
    if (!ok) {
        CALL(RECOMP_ORIGINAL(0x001C5974));
        return;
    }
    for (uint32_t k = 8; k < 12u; ++k)
        mem_write32(ctx, src + k * 4u, paa_u(paa_f(e->w[k]) + (paa_f(w[k]) - paa_f(e->w[k])) * g_paa_alpha));
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r3 = ctx->r[3];
    g_paa_uni_inner = 1u;
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = src, ctx->r[3] = r3;
    const int done = paa_call_arm(ctx, PAA_UNI);
    g_paa_uni_inner = 0u;
    for (uint32_t k = 8; k < 12u; ++k) mem_write32(ctx, src + k * 4u, w[k]); /* the game's copy as it set it */
    if (!done) return;
    RETURN_TO(saved_lr);
}

/* the top screen's frame, from the main loop: once per image shown */
RECOMP_OVERRIDE(0x00104360) {
    const uint32_t app = ctx->r[0], arg = ctx->r[1], saved_lr = ctx->r[14];
    if (g_paa_inner || saved_lr != PAA_STEP_LR) {
        CALL(RECOMP_ORIGINAL(0x00104360));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00104360u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = app, ctx->r[1] = arg, ctx->r[14] = saved_lr;
    if (!enabled) {
        CALL(RECOMP_ORIGINAL(0x00104360));
        return;
    }
    ctx->r[0] = 2u; /* the game draws every image, each shown at the display's own pace */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x00104360u, 0xF0u);
    const uint32_t count = ctx->r[0] ? (ctx->r[0] < PAA_IMAGES ? ctx->r[0] : PAA_IMAGES) : 1u;
    ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
    SVC(0x00104360u, 0xF0u);

    ++g_paa_gen, g_paa_cur ^= 1u;
    for (uint32_t sub = 0; sub < count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x00104360u, 0xF0u);
        const uint32_t last = ctx->r[1];
        g_paa_alpha = paa_f(ctx->r[0]);
        if (!(g_paa_alpha >= 0.0f && g_paa_alpha <= 1.0f)) g_paa_alpha = 1.0f;
        {
            g_paa_inner = 1u, g_paa_draw = last ? 2u : 1u, g_paa_depths = 0u;
            ctx->r[0] = app, ctx->r[1] = arg, ctx->r[2] = ctx->r[3] = 0u;
            const int ok = paa_call_arm(ctx, PAA_STEP);
            g_paa_inner = 0u, g_paa_draw = 0u;
            if (!ok) return;
        }
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00104360u, 0xF0u);
        ctx->r[0] = 7u; /* the picture the top screen's transfer made, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x00104360u, 0xF0u);
        if (!last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x00104360u, 0xF0u);
            if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
        }
    }
    RETURN_TO(saved_lr);
}
