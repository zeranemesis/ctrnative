#include "overrides.h"
#include <stdlib.h>

/*
 * Donkey Kong Country Returns 3D (EUR) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * The game steps a fixed 1/30 s a frame (constants everywhere, the invincibility's blink counted in frames): a
 * faster refresh makes all of it faster. So it keeps the console's 30 steps a second (60 in some scenes: the byte
 * 0x0044F5C8 says 2 refreshes a frame when set) and this override draws each step K times.
 * The main loop (0x001177xx): the game's step (r6's vt+0x18), the draw 0x0029DFCC(r7, r6), 0x002A75F4, then the
 * frame's end 0x002A75A8 (a frame counter, 0x00111A94: the lists ended and sent, the refreshes waited by asking
 * 0x002A99E4 for their count, the buffers swapped, the next list begun). At the loop's draw this override makes the
 * step's images but its last: the draw, then 0x00111A94 with the refresh already there (0x002A99E4 answers so) and
 * the frame end's own counts and times put back after (the step's time and pacing are the loop's). The last image is
 * the loop's own. The host places the matrices, bone palettes and vectors of each image's list between the two steps
 * (native 51, 9: no matrix call of the game's own is followed; its uniforms are blended where they lie in the list).
 *
 * DKCR_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define DKCR_FRAME 0x0044F5C8u /* the frame end's: +0 30-a-second byte, +0x20 the refresh count last seen, ... */

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_engine; /* the engine mode on at the last step */

static inline int dkcr_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x0029DFD0u;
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

/* the frame end's counts and times (0x00111A94), not the buffers it swaps (+0x90) */
static const uint32_t g_kept[] = {0x1Cu, 0x20u, 0x28u, 0x2Cu, 0x94u, 0xA4u, 0xA8u, 0xACu, 0xB0u, 0xB4u};

/* the draw (r0 = r7, r1 = r6 of the loop) */
RECOMP_OVERRIDE(0x0029DFCC) {
    const uint32_t lr = ctx->r[14], a0 = ctx->r[0], a1 = ctx->r[1];
    if (g_in || lr != 0x00117800u) {
        CALL(RECOMP_ORIGINAL(0x0029DFCC));
        return;
    }
    if (!g_bypass) g_bypass = getenv("DKCR_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x0029DFCCu, 0xF0u);
    /* the scenes at 60 steps a second (a level): drawn as the game does. Its core-1 worker draws each image again, and
       on one host thread with the game's own work a step with added images took 33 ms: the game ran at half speed */
    g_engine = ctx->r[12] && g_bypass != 2u && ctx->r[0] && mem_read8(ctx, DKCR_FRAME);
    if (!g_engine) {
        ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x0029DFCC));
        return;
    }
    /* its step, 2 refreshes long while the 30-a-second byte is set */
    ctx->r[0] = mem_read8(ctx, DKCR_FRAME) ? 2u : 1u;
    ctx->r[12] = 81u;
    SVC(0x0029DFCCu, 0xF0u);
    ctx->r[0] = 9u;
    ctx->r[12] = 51u;
    SVC(0x0029DFCCu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0029DFCCu, 0xF0u);
        if (ctx->r[1]) { /* the last: the loop's own draw, its end the loop's (0x002A75A8) */
            ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x0029DFCC));
            return;
        }
        uint32_t kept[sizeof g_kept / sizeof g_kept[0]];
        for (uint32_t k = 0; k < sizeof g_kept / sizeof g_kept[0]; ++k) kept[k] = mem_read32(ctx, DKCR_FRAME + g_kept[k]);
        g_in = 1u;
        ctx->r[0] = a0, ctx->r[1] = a1;
        int ok = dkcr_call(ctx, 0x0029DFCCu) && dkcr_call(ctx, 0x00111A94u);
        if (ok) {
            ctx->r[0] = 5u;
            ctx->r[12] = 54u;
            SVC(0x0029DFCCu, 0xF0u);
        }
        g_in = 0u;
        for (uint32_t k = 0; k < sizeof g_kept / sizeof g_kept[0]; ++k) mem_write32(ctx, DKCR_FRAME + g_kept[k], kept[k]);
        ctx->r[12] = 53u;
        SVC(0x0029DFCCu, 0xF0u);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x0029DFCCu, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x0029DFCCu, 0x0Au);
        }
    }
}

/* the refresh count (r0 = 0x400): for an image between two steps, one more than the frame end saw last and one
 * more again, so that it waits for none */
RECOMP_OVERRIDE(0x002A99E4) {
    if (g_in && ctx->r[0] == 0x400u) {
        ctx->r[0] = mem_read32(ctx, DKCR_FRAME + 0x20u) + 2u;
        RETURN_TO(ctx->r[14]);
        return;
    }
    if (g_engine && ctx->r[14] == 0x00111C2Cu) { /* the step's last image goes to wait for its refresh (native 74) */
        const uint32_t a0 = ctx->r[0];
        ctx->r[0] = 0u, ctx->r[1] = mem_read8(ctx, DKCR_FRAME) ? 2u : 1u;
        ctx->r[12] = 74u;
        SVC(0x002A99E4u, 0xF0u);
        ctx->r[0] = a0;
    }
    CALL(RECOMP_ORIGINAL(0x002A99E4));
}
