#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>

/*
 * Pokemon Rumble World (EUR, 0004000000185A00) - engine mode: the step's command list replayed, the added images drawn
 * before the game's own run, which stays untouched (Mario & Sonic London 2012's scheme, see 0004000000054900.c).
 *
 * The engine is Super Pokemon Rumble's (nngx of the 2012 SDK, a pair of command lists in turn): nngx's state is
 * 0x0067D930 (+0x11 running, +0x12, +0x18, +0x9C the bound list, +0xA0 the list run, the list's +0x18 its requests, +0x20
 * their count, +0x24 and +0x28 the done ones, +0x2C 0x300), nngxRunCmdlist 0x0015CD64, nngxWaitCmdlistDone 0x0014E300.
 * One step (f_001194A8, 30 a second) waits for the list of the step before at its start (f_00129308: the list bound,
 * nngxRunCmdlist at 0x00129320 which has nothing left to run, the wait at 0x00129324, its return 0x00129328), makes the
 * next list, and ends by binding and starting it (f_001292AC: nngxRunCmdlist at 0x001292C4, return 0x001292C8).
 *
 * Here, at that start (return 0x001292C8) the added images are drawn first, each from the list's requests handed to
 * the host one by one (native 80: run at once, none of their interrupts given to the game, as the console never drew
 * them), its moving matrices placed at its time by the host; each picture its transfer made is shown through the
 * host's queue (native 54, r0 7). Then the game's own run, as with the engine mode off: the game sees the same
 * requests, interrupts and times, so its own timeline (loading threads, its waits) is the cut mode's. Its picture is
 * shown when the game has waited for it, at the next step's start (0x00129328).
 * Before (the list run K times through nested calls of nngxRunCmdlist and nngxWaitCmdlistDone): each nested wait let
 * the other threads run and the game's loads ended 14 refreshes later than in the cut mode.
 *
 * The requests (28 bytes: kind, then its words) made into the GPU queue's own (id, its 7 words), as London 2012's:
 * 1 commands (address, size) -> 0x01; 2 a fill (start, value, size | width << 23 for each of two banks) -> 0x02;
 * 3 a transfer (in, out, in dims, out dims, 8) -> 0x03 with flags 0x1000.
 * shortcut: the transfer's flags are this game's (its word 8 only is known, anything else: no added image that step).
 * In an added image: every request but the bottom screen's transfer (the last bottom picture made is shown, native 75;
 * the right eye's transfer the host leaves out with the 3D slider down).
 */

enum { RW_G_NNGX = 0x0067D930u, RW_KICK_LR = 0x001292C8u, RW_WAIT_LR = 0x00129328u, RW_REQS = 64, RW_REQ_WORDS = 7 };

static uint32_t g_rw_shown = 1u; /* the step's own picture shown (at the wait for its run) */

/* a request of the list as the GPU queue's own (id, its 7 words); 0: not one of the known ones */
static int rw_job(const uint32_t *r, uint32_t *j) {
    for (uint32_t w = 0; w < 8u; ++w) j[w] = 0u;
    switch (r[0] & 0xFFu) {
    case 1u:
        j[0] = 0x01u, j[1] = r[1], j[2] = r[2];
        return 1;
    case 2u:
        j[0] = 0x02u;
        j[1] = r[1], j[2] = r[2], j[3] = r[1] ? r[1] + (r[3] & 0x7FFFFFu) : 0u;
        j[4] = r[4], j[5] = r[5], j[6] = r[4] ? r[4] + (r[6] & 0x7FFFFFu) : 0u;
        j[7] = (r[1] ? 1u | (r[3] >> 23) << 8 : 0u) | (r[4] ? 1u | (r[6] >> 23) << 8 : 0u) << 16;
        return 1;
    case 3u:
        if (r[5] != 8u) return 0;
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = 0x1000u;
        return 1;
    }
    return 0;
}

/* nngxRunCmdlist(): at the step's own start of its list, the added images, then the game's own run */
RECOMP_OVERRIDE(0x0015CD64) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr != RW_KICK_LR) {
        CALL(RECOMP_ORIGINAL(0x0015CD64));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0015CD64u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t list = mem_read32(ctx, RW_G_NNGX + 0x9Cu);
    const uint32_t n = list ? mem_read32(ctx, list + 0x20u) : 0u, arr = list ? mem_read32(ctx, list + 0x18u) : 0u;
    if (!enabled || !list || !arr || n > RW_REQS || mem_read8(ctx, RW_G_NNGX + 0x11u) ||
        mem_read32(ctx, list + 0x2Cu) != 0x300u || (int32_t)mem_read32(ctx, list + 0x24u) >= (int32_t)n ||
        (int32_t)mem_read32(ctx, list + 0x28u) >= (int32_t)n || !g_rw_shown) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0015CD64));
        return;
    }

    /* the jobs of an added image: the whole list but the bottom screen's transfer */
    static uint32_t jobs[RW_REQS][8];
    uint32_t nj = 0u, tops = 0u, ok = 1u;
    for (uint32_t i = 0; i < n && ok; ++i) {
        uint32_t r[RW_REQ_WORDS];
        for (uint32_t w = 0; w < RW_REQ_WORDS; ++w) r[w] = mem_read32(ctx, arr + (i * RW_REQ_WORDS + w) * 4u);
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) continue; /* the bottom screen's */
        if (!rw_job(r, jobs[nj])) ok = 0u;
        ++nj;
        tops += top;
    }
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];

    ctx->r[12] = 75u; /* the bottom screen: the last picture made */
    SVC(0x0015CD64u, 0xF0u);
    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x0015CD64u, 0xF0u);
    const uint32_t count = ok && tops ? (ctx->r[0] ? ctx->r[0] : 1u) : 1u;

    const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
    for (uint32_t sub = 0; sub + 1u < count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x0015CD64u, 0xF0u);
        for (uint32_t k = 0; k < nj; ++k) {
            for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, jobs[k][w]);
            ctx->r[0] = scratch;
            ctx->r[12] = 80u;
            SVC(0x0015CD64u, 0xF0u);
        }
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0015CD64u, 0xF0u);
        ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x0015CD64u, 0xF0u);
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x0015CD64u, 0xF0u);
        if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
    }
    ctx->r[0] = count - 1u; /* the step's own image: the game's run */
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x0015CD64u, 0xF0u);
    g_rw_shown = 0u;

    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
    ctx->r[14] = saved_lr;
    CALL(RECOMP_ORIGINAL(0x0015CD64));
}

/* nngxWaitCmdlistDone(): the game waits for the step's list at the next step (return 0x00129328): its picture is made,
 * shown now */
RECOMP_OVERRIDE(0x0014E300) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x0014E300));
    if (saved_lr == RW_WAIT_LR && !g_rw_shown) {
        g_rw_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0014E300u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0014E300u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}
