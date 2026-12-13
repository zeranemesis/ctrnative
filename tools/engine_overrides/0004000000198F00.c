#include "overrides.h"
#include <stdlib.h>

/*
 * Animal Crossing: New Leaf - Welcome amiibo (EUR, 0004000000198F00) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * NintendoWare's demo framework. The main thread's loop 0x0054C474 calls the application's frame (vt+0x64,
 * 0x0054C060), under the lock [0x00974324]: the step's logic (vt+0x6C, 0x005494F0), its draw into the bound list
 * (vt+0x68, 0x0024EC80), the list before waited for and cleared and the framebuffers' transfer added (vt+0x78,
 * 0x0024EA3C); then, unlocked, the present (vt+0x7C, 0x0024EBD4 -> 0x0054C2C0: the refreshes counted since the last
 * present waited up to [this+0x70], then nngxSwapBuffers 0x007AFEB4(0x402)); locked again, the list drawn run
 * (nngxRunCmdlist 0x007AFC58), the two lists [this+0x128 + i*4] exchanged ([this+0x148]) and the display ring turned
 * ([this+0x124], mod 3).
 * Here the game keeps its steps ([this+0x70] refreshes each) and draws each step K times: at the frame's draw, the
 * step's images but its last are the draw, the list's end, the present (its refresh not waited) and the run again, as
 * the frame does them; the last is the frame's own. The host places the matrices and uniforms of each image's list
 * between the two steps (native 51, 9).
 *
 * ACWA_NOREDRAW=1 runs the original draw (a test: the game as it is).
 *
 * Each image waits for its list's end after its run (nngxWaitCmdlistDone, the game's own, 0x007B08B0): the game sends
 * a list's requests one at a time, the first from the run, the others from its GPU interrupt thread as each ends. Not
 * waited, the last ones of the step's image before its own reached the GPU during the next step's logic, the host
 * between two steps: drawn at the step's place, unplaced, and that step's first image without its top screen (walking,
 * an image 5 px ahead then back; saccades.py "+7 -5", traced 2026-12-13). The console's GPU ends them within the image.
 */

#define ACWA_FRAME_DRAW 0x0054C0A4u /* the frame's return from its draw (vt+0x68) */
#define ACWA_PRESENT 0x0024EBE0u    /* vt+0x7C's return from the present 0x0054C2C0 */
#define ACWA_FRAME_RUN 0x0054C128u  /* the frame's return from nngxRunCmdlist */
#define ACWA_LOCK 0x00974324u       /* the frame's lock object's pointer */
#define ACWA_WAIT_LIST 0x007B08B0u  /* nngxWaitCmdlistDone: the bound list run to its end */

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_engine; /* the engine mode on at the last step */
static uint32_t g_last;   /* the step's last image: the frame's own, until its run */

static inline int acwa_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x0024EC84u;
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

static inline int acwa_call1(Context *ctx, uint32_t entry, uint32_t a0) {
    ctx->r[0] = a0;
    return acwa_call(ctx, entry);
}

/* an image between two steps: the frame but its logic (0x0054C094 to 0x0054C13C), under the frame's lock */
static int acwa_image(Context *ctx, uint32_t app) {
    const uint32_t vt = mem_read32(ctx, app), lock = mem_read32(ctx, ACWA_LOCK);
    int ok = acwa_call1(ctx, mem_read32(ctx, vt + 0x68u), app);
    if (ok) ok = acwa_call1(ctx, mem_read32(ctx, vt + 0x78u), app);
    if (ok) ok = acwa_call1(ctx, 0x00131B00u, lock);
    if (ok) mem_write8(ctx, app + 0x158u, 0u), ok = acwa_call1(ctx, mem_read32(ctx, vt + 0x7Cu), app);
    if (ok) mem_write8(ctx, app + 0x158u, 1u), ok = acwa_call1(ctx, 0x00131A90u, lock);
    if (!ok) return 0;
    uint32_t i = mem_read32(ctx, app + 0x148u);
    ok = acwa_call1(ctx, 0x00121164u, mem_read32(ctx, app + 0x128u + i * 4u));
    if (ok) ok = acwa_call(ctx, 0x007AFC58u);
    if (ok) ok = acwa_call(ctx, ACWA_WAIT_LIST);
    if (!ok) return 0;
    i = 1u - i;
    mem_write32(ctx, app + 0x148u, i);
    ok = acwa_call1(ctx, 0x00121164u, mem_read32(ctx, app + 0x128u + i * 4u));
    mem_write32(ctx, app + 0x124u, (mem_read32(ctx, app + 0x124u) + 1u) % 3u);
    return ok;
}

/* the frame's draw (vt+0x68, r0 = the application) */
RECOMP_OVERRIDE(0x0024EC80) {
    const uint32_t lr = ctx->r[14], app = ctx->r[0];
    if (g_in || lr != ACWA_FRAME_DRAW) {
        CALL(RECOMP_ORIGINAL(0x0024EC80));
        return;
    }
    if (!g_bypass) g_bypass = getenv("ACWA_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x0024EC80u, 0xF0u);
    g_engine = ctx->r[12] && g_bypass != 2u && ctx->r[0];
    const uint32_t refreshes = mem_read32(ctx, app + 0x70u);
    if (!g_engine || refreshes < 1u || refreshes > 3u) {
        ctx->r[0] = app, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x0024EC80));
        return;
    }
    ctx->r[0] = refreshes;
    ctx->r[12] = 81u;
    SVC(0x0024EC80u, 0xF0u);
    ctx->r[0] = 9u;
    ctx->r[12] = 51u;
    SVC(0x0024EC80u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0024EC80u, 0xF0u);
        if (ctx->r[1]) { /* the last: the frame's own, handed to the host after its run */
            g_last = 1u;
            ctx->r[0] = app, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x0024EC80));
            return;
        }
        g_in = 1u;
        const int ok = acwa_image(ctx, app);
        if (ok) {
            ctx->r[0] = 5u;
            ctx->r[12] = 54u;
            SVC(0x0024EC80u, 0xF0u);
        }
        g_in = 0u;
        ctx->r[12] = 53u;
        SVC(0x0024EC80u, 0xF0u);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x0024EC80u, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x0024EC80u, 0x0Au);
        }
    }
}

/* the present: an image between two steps swaps the buffers without waiting for the refresh; the step's last tells the
 * host it waits for its step's end (native 74) */
RECOMP_OVERRIDE(0x0054C2C0) {
    if (ctx->r[14] == ACWA_PRESENT) {
        if (g_in) {
            const uint32_t app = ctx->r[0], back = ctx->r[14], lock = mem_read32(ctx, ACWA_LOCK);
            if ((int32_t)mem_read32(ctx, app + 0x14Cu) > 0) {
                acwa_call1(ctx, 0x00131A90u, lock);
                acwa_call1(ctx, 0x007AFEB4u, 0x402u);
                acwa_call1(ctx, 0x00131B00u, lock);
            }
            RETURN_TO(back);
            return;
        }
        if (g_engine) {
            const uint32_t a0 = ctx->r[0];
            ctx->r[0] = 0u, ctx->r[1] = 1u;
            ctx->r[12] = 74u;
            SVC(0x0054C2C0u, 0xF0u);
            ctx->r[0] = a0;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0054C2C0));
}

/* nngxRunCmdlist at the frame's end: the step's last image handed to the host after it */
RECOMP_OVERRIDE(0x007AFC58) {
    if (!g_last || g_in || ctx->r[14] != ACWA_FRAME_RUN) {
        CALL(RECOMP_ORIGINAL(0x007AFC58));
        return;
    }
    g_last = 0u;
    CALL(RECOMP_ORIGINAL(0x007AFC58));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    if (!acwa_call(ctx, ACWA_WAIT_LIST)) return;
    ctx->r[0] = 5u;
    ctx->r[12] = 54u;
    SVC(0x007AFC58u, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x007AFC58u, 0xF0u);
    RETURN_TO(back);
}

