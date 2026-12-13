#include "overrides.h"
#include <stdlib.h>

/*
 * Poochy & Yoshi's Woolly World (EUR, 00040000001A4200) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * Good-Feel engine (as Kirby's Extra Epic Yarn). The main loop runs a tree of tasks (0x002BEC94: a task's functor,
 * then its children): the update phase (the objects' logic, frame-counted: a step a refresh pair, 30 a second), then two
 * draw phases (the first's first task 0x002D1420; each layer's draw 0x002C4BA4, 0x002C4EE4) that record the frame into
 * the command list, then the scene's manager (0x002CE510), a resource task (0x002B7F0C) and the frame's end 0x002BAD90
 * (gfx): it waits for the list before (0x002BA3F0), shows the pictures that list made, flips the buffers and runs the
 * new list at once when both screens had a refresh since (else from the VSync callback, gfx->0x128 set).
 * Here the game keeps its 30 steps a second and draws each step K times: at the first draw phase, the step's images but
 * its last are the two draw phases and the frame's end again (the scene's manager and the resource task are the step's
 * alone), each list run at once; the last is the loop's own. The host places the matrices and uniforms of each image's
 * list between the two steps (native 51, 9).
 *
 * POOCHY_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define POOCHY_FIRST_DRAW 0x002D1420u

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_last;   /* the step's last image: the loop's own, until its frame's end */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_engine; /* the engine mode on at the last step */
static uint32_t g_gfx;    /* the frame's end's object (0x002BAD90's r0) */
static uint32_t g_bottom; /* the second draw phase's node (0x002AF67C's r0: the bottom screen's) */

static inline int poochy_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x002BEC98u;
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

static inline int poochy_ok(uint32_t a) { return a >= 0x08000000u && a < 0x18000000u && !(a & 3u); }

/* a task's member functor's code (node+0xC object, +0x10 function or vtable offset, +0x14 adjust, odd: virtual) */
static uint32_t poochy_target(Context *ctx, uint32_t node) {
    if (!poochy_ok(node) || !mem_read32(ctx, node + 8u)) return 0u;
    const uint32_t obj = mem_read32(ctx, node + 0xCu), fn = mem_read32(ctx, node + 0x10u), adj = mem_read32(ctx, node + 0x14u);
    if (!(adj & 1u)) return fn;
    const uint32_t self = obj + (uint32_t)((int32_t)adj >> 1);
    if (!poochy_ok(self)) return 0u;
    const uint32_t vt = mem_read32(ctx, self);
    return vt >= 0x00100000u && vt < 0x01000000u ? mem_read32(ctx, vt + fn) : 0u;
}

/* a task's first child task (its link at node+4: the first child's link at +0x20, the next one's at +0x1C, the task
 * at +0x24) */
static uint32_t poochy_first_child(Context *ctx, uint32_t node) {
    const uint32_t link = mem_read32(ctx, node + 4u);
    if (!poochy_ok(link)) return 0u;
    const uint32_t c = mem_read32(ctx, link + 0x20u);
    return poochy_ok(c) ? mem_read32(ctx, c + 0x24u) : 0u;
}

/* a draw phase's node (vt+8): its screen begun (0x002BAFE4), its tasks (0x002BEC94), its screen ended: the screen's
 * transfer added to the list and the list run so far (0x002BA564) */
RECOMP_OVERRIDE(0x002A24B0) {
    const uint32_t node = ctx->r[0], lr = ctx->r[14];
    if (g_in || mem_read32(ctx, node + 8u) || poochy_target(ctx, poochy_first_child(ctx, node)) != POOCHY_FIRST_DRAW) {
        CALL(RECOMP_ORIGINAL(0x002A24B0));
        return;
    }
    /* the first draw phase */
    if (!g_bypass) g_bypass = getenv("POOCHY_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x002BEC94u, 0xF0u);
    g_engine = ctx->r[12] && g_bypass != 2u && ctx->r[0];
    const uint32_t second = g_bottom;
    if (!g_engine || !g_gfx || !second) {
        ctx->r[0] = node, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x002A24B0));
        return;
    }
    ctx->r[0] = 2u; /* a step two refreshes long */
    ctx->r[12] = 81u;
    SVC(0x002BEC94u, 0xF0u);
    ctx->r[0] = 9u;
    ctx->r[12] = 51u;
    SVC(0x002BEC94u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x002BEC94u, 0xF0u);
        if (ctx->r[1]) { /* the last: the loop's own, handed to the host at its frame's end */
            g_last = 1u;
            ctx->r[0] = node, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x002A24B0));
            return;
        }
        g_in = 1u;
        ctx->r[0] = node;
        int ok = poochy_call(ctx, 0x002A24B0u);
        if (ok) ctx->r[0] = second, ok = poochy_call(ctx, 0x002AF67Cu);
        if (ok) ctx->r[0] = g_gfx, ok = poochy_call(ctx, 0x002BAD90u);
        if (ok) {
            ctx->r[0] = 5u;
            ctx->r[12] = 54u;
            SVC(0x002BEC94u, 0xF0u);
        }
        g_in = 0u;
        ctx->r[12] = 53u;
        SVC(0x002BEC94u, 0xF0u);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x002BEC94u, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x002BEC94u, 0x0Au);
        }
    }
}

/* the second draw phase (the bottom screen: its screen begun 0x002BB230, its tasks, its screen ended 0x002BAD64) */
RECOMP_OVERRIDE(0x002AF67C) {
    if (!g_in) g_bottom = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x002AF67C));
}

/* the frame's end: the step's last image handed to the host after it */
RECOMP_OVERRIDE(0x002BAD90) {
    if (!g_in) g_gfx = ctx->r[0];
    if (!g_last || g_in) {
        CALL(RECOMP_ORIGINAL(0x002BAD90));
        return;
    }
    g_last = 0u;
    CALL(RECOMP_ORIGINAL(0x002BAD90));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    ctx->r[0] = 5u;
    ctx->r[12] = 54u;
    SVC(0x002BAD90u, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x002BAD90u, 0xF0u);
    RETURN_TO(back);
}

/* The lock taken at 0x002BAEA0 in the frame's end, once it read the refreshes counted (gfx->0x100, 0x104 into r7, r8):
 * in engine mode they are made to differ from those it reads again after, so the game runs its list at once, here,
 * rather than from the VSync callback at the next refresh (as Kirby's Extra Epic Yarn) */
RECOMP_OVERRIDE(0x002D0F14) {
    if (ctx->r[14] == 0x002BAEA4u && g_engine) {
        ctx->r[7] = ~mem_read32(ctx, ctx->r[4] + 0x100u);
        ctx->r[8] = ~mem_read32(ctx, ctx->r[4] + 0x104u);
    }
    CALL(RECOMP_ORIGINAL(0x002D0F14));
}
