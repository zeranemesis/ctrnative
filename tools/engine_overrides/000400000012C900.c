#include "overrides.h"
#include <stdlib.h>

/*
 * Mario vs. Donkey Kong: Minna de Mini-Land (JPN, 000400000012C900) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * The game steps once a refresh (60 a second). The scene loop 0x00104F64 runs, each frame: the scene's step (vt+0x0C),
 * its frame begun (vt+0x1C), its draw 0x0039BF7C (vt+0x10, every scene's: both screens' layers) and its frame's end
 * (vt+0x20, 0x0039C038: the list ended, both screens' pictures sent and the buffers swapped in 0x002D1EC4, then the
 * refresh waited in 0x002D0A9C).
 * Here the game keeps its 60 steps a second and draws each step K times: at the loop's draw, the step's images but
 * its last are the draw and the frame's end again, their refresh not waited; the last is the loop's own. The host
 * places the matrices and uniforms of each image's list between the two steps (native 51, 9).
 *
 * MVDK_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define MVDK_LOOP_DRAW 0x00105160u /* the scene loop's return from its draw (vt+0x10) */
#define MVDK_END_WAIT 0x002D208Cu  /* 0x002D1EC4's return from its refresh wait */

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_engine; /* the engine mode on at the last step */
static uint32_t g_last;   /* the step's last image: the loop's own, until its frame's end */

static inline int mvdk_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x0039BF80u;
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
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) {
            gone = 1;
            ctx->host->svc(ctx, 0xFEu);
            continue;
        }
        if (ctx->exit) return 0;
        if (gone) ctx->host->svc(ctx, 0xFEu);
    }
}

/* the scene's draw (r0 = the scene) */
RECOMP_OVERRIDE(0x0039BF7C) {
    const uint32_t lr = ctx->r[14], scene = ctx->r[0];
    if (g_in || lr != MVDK_LOOP_DRAW) {
        CALL(RECOMP_ORIGINAL(0x0039BF7C));
        return;
    }
    if (!g_bypass) g_bypass = getenv("MVDK_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x0039BF7Cu, 0xF0u);
    g_engine = ctx->r[12] && g_bypass != 2u && ctx->r[0];
    const uint32_t vt = mem_read32(ctx, scene);
    const int vt_ok = vt >= 0x00100000u && vt < 0x00480000u;
    const uint32_t end = vt_ok ? mem_read32(ctx, vt + 0x20u) : 0u, begin = vt_ok ? mem_read32(ctx, vt + 0x1Cu) : 0u;
    if (!g_engine || !end || !begin) {
        ctx->r[0] = scene, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x0039BF7C));
        return;
    }
    ctx->r[0] = 1u; /* a step a refresh */
    ctx->r[12] = 81u;
    SVC(0x0039BF7Cu, 0xF0u);
    ctx->r[0] = 9u;
    ctx->r[12] = 51u;
    SVC(0x0039BF7Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0039BF7Cu, 0xF0u);
        if (ctx->r[1]) { /* the last: the loop's own draw, its end the loop's (handed to the host after it) */
            g_last = 1u;
            ctx->r[0] = scene, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x0039BF7C));
            return;
        }
        g_in = 1u;
        ctx->r[0] = scene;
        int ok = mvdk_call(ctx, 0x0039BF7Cu);
        if (ok) ctx->r[0] = scene, ok = mvdk_call(ctx, end);
        if (ok) ctx->r[0] = scene, ok = mvdk_call(ctx, begin); /* the next image's frame begun, as the loop does */
        if (ok) {
            ctx->r[0] = 5u;
            ctx->r[12] = 54u;
            SVC(0x0039BF7Cu, 0xF0u);
        }
        g_in = 0u;
        ctx->r[12] = 53u;
        SVC(0x0039BF7Cu, 0xF0u);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x0039BF7Cu, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x0039BF7Cu, 0x0Au);
        }
    }
}

/* the refresh waited at the frame's end: none for an image between two steps; the step's last tells the host it
 * waits for its step's end (native 74) */
RECOMP_OVERRIDE(0x002D0A9C) {
    if (ctx->r[14] == MVDK_END_WAIT) {
        if (g_in) {
            RETURN_TO(ctx->r[14]);
            return;
        }
        if (g_engine) {
            const uint32_t a0 = ctx->r[0];
            ctx->r[0] = 0u, ctx->r[1] = 1u;
            ctx->r[12] = 74u;
            SVC(0x002D0A9Cu, 0xF0u);
            ctx->r[0] = a0;
        }
    }
    CALL(RECOMP_ORIGINAL(0x002D0A9C));
}

/* the scene's frame's end (vt+0x20, every scene's): the step's last image handed to the host after it */
RECOMP_OVERRIDE(0x0039C038) {
    if (!g_last || g_in) {
        CALL(RECOMP_ORIGINAL(0x0039C038));
        return;
    }
    g_last = 0u;
    CALL(RECOMP_ORIGINAL(0x0039C038));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    ctx->r[0] = 5u;
    ctx->r[12] = 54u;
    SVC(0x0039C038u, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x0039C038u, 0xF0u);
    RETURN_TO(back);
}
