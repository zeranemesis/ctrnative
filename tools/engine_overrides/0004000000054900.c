#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>

/*
 * Mario & Sonic at the London 2012 Olympic Games (EUR, 0004000000054900) - engine mode: the step's command list replayed
 * (not the redraw of Super Mario 3D Land: see the end of this comment).
 *
 * SEGA's engine on the 2011 SDK (nw::gfx and nngx as Super Mario 3D Land's). 30 steps a second, whatever the scene (measured:
 * one list run and one swap every 2 refreshes; the swap, f_001148B0(gfx, 0x402), adds 2 to the refresh count it waits
 * for at 0x001148D4). The profile in ctrn.py says 60: it should say 30.
 *
 * The main loop (f_001065xx, this = the application 0x080640A0): the frame is the application's virtual slot 0x2C
 * (0x005EEDB4: the scene's update and its draw calls in one, 0x005EED14 / 0x005EEF24 / 0x005EEDFC), then f_00108F80 ->
 * f_0010B344 ends it: the two display rings turned (0x00114940), the list finished and the other one bound
 * (f_00128F8C(gfx+0x74): f_001215EC closes the list, 0x0012127C binds, then 0x00116630 (called at 0x00128FA8) waits
 * for the end of the list's run), f_001148B0 waits for the refresh and swaps (nngxSwapBuffers 0x001217C8) and sets the
 * flag [0x00775AE0], and the next refresh's event (0x005F545C, event 0x401, called by the virtual at 0x001F6360) runs the
 * list: nngxRunCmdlist 0x006A9880 (the bound list [0x0079E400+0x9C], +0x18 its requests, +0x20 count, +0x24 done,
 * +0x28, +0x2C 0x300). The rest of the requests is run by the GSP interrupts' callbacks. nngx's state: 0x0079E400 (+0x11
 * running, +0x12, +0x18, +0xA0 the list run). The main thread waits for that run in the same refresh (measured).
 *
 * Here, at the event, the step's added images are drawn first, each from the list's requests handed to the host one by
 * one (native 80: run at once, none of their interrupts given to the game, as the console never drew them), its moving
 * matrices placed at its time by the host, the top screen's picture its transfer made shown through the host's queue
 * (native 54, r0 7); then the game's own run, untouched, as with the engine mode off: the game sees the same requests,
 * interrupts and times. Its picture is shown when the main thread has waited for it (0x00116630).
 * Before: the list was run K times at that wait, the game's own run late by the added images; the main thread then left
 * its wait for the refresh 49 000 to 105 000 ticks sooner than with the mode off, the sound thread's times moved, and
 * the animations of some screens were a step off (bench-ref/agent-londres-minutage).
 *
 * The requests (28 bytes: kind, then its words) made into the GPU queue's own (measured against the queue, mode off):
 * 1 commands (address, size) -> 0x01; 2 a fill (start, value, size | width << 23 for each of two banks) -> 0x02;
 * 3 a transfer (in, out, in dims, out dims, 8) -> 0x03 with flags 0x1000.
 * shortcut: the transfer's flags are this game's (its word 8 only is known, anything else: no added image that step).
 * In an added image: every request but the bottom screen's transfer at the start (the last bottom picture made is
 * shown, native 75; the right eye's transfer the host leaves out with the 3D slider down). The bottom screen's drawing
 * of the step before, at the end of the top's buffer, is kept aside and put back after them (native 80, 0x100/0x101).
 * Checked (fixed step, 6000 refreshes): the bottom screen every capture the same as with the mode off, the top one too
 * but where the host draws the step's own image at its time (CTRN_ENGINE exact pacing: alpha below 1, one step in 5).
 *
 * Why not the redraw: the scene's update and draw are one virtual call (0x005EEDB4 calls 0x005EED14, whose virtual
 * +0x38 steps the scene, and the passes after it with virtuals +0x3C and +0x40 over the same objects); no single
 * "draw only" entry was found, the game's code being 6.8 MB without symbols.
 */

enum { MSL_G_NNGX = 0x0079E400u, MSL_WAIT_LR = 0x00128FACu, MSL_REQS = 64, MSL_REQ_WORDS = 7 };

static uint32_t g_msl_shown = 1u; /* the step's own picture shown (at the wait for its run) */
/* a request of the list as the GPU queue's own (id, its 7 words); 0: not one of the known ones */
static int msl_job(const uint32_t *r, uint32_t *j) {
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

/* nngxRunCmdlist(): at the refresh's event, the added images, then the game's own run */
RECOMP_OVERRIDE(0x006A9880) {
    const uint32_t saved_lr = ctx->r[14];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x006A9880u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t list = mem_read32(ctx, MSL_G_NNGX + 0x9Cu);
    const uint32_t n = list ? mem_read32(ctx, list + 0x20u) : 0u, arr = list ? mem_read32(ctx, list + 0x18u) : 0u;
    if (!enabled || saved_lr != 0x001F636Cu || !list || !arr || n > MSL_REQS || mem_read8(ctx, MSL_G_NNGX + 0x11u) ||
        mem_read32(ctx, list + 0x2Cu) != 0x300u || (int32_t)mem_read32(ctx, list + 0x24u) >= (int32_t)n ||
        (int32_t)mem_read32(ctx, list + 0x28u) >= (int32_t)n || !g_msl_shown) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x006A9880));
        return;
    }

    /* the jobs of an added image: up to the top screen's (last) transfer, not the bottom screen's */
    static uint32_t jobs[MSL_REQS][8];
    uint32_t nj = 0u, tops = 0u, ok = 1u, bottom_at = 0u, bottom_size = 0u;
    for (uint32_t i = 0; i < n && ok; ++i) {
        uint32_t r[MSL_REQ_WORDS];
        for (uint32_t w = 0; w < MSL_REQ_WORDS; ++w) r[w] = mem_read32(ctx, arr + (i * MSL_REQ_WORDS + w) * 4u);
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) { /* the bottom screen's: its drawing, the top's buffer's end, kept */
            /* shortcut: 4 bytes a pixel (this game's RGBA8 buffer); from the transfer's flags if another format shows */
            if (!bottom_at) bottom_at = r[1], bottom_size = (r[3] & 0xFFFFu) * (r[3] >> 16) * 4u;
            continue;
        }
        /* the whole list, the right eye's and the bottom screen's drawing too: the game's own run takes the GPU's
         * state as the list's end leaves it; stopped at the top screen's transfer, its characters were drawn off */
        if (!msl_job(r, jobs[nj])) ok = 0u;
        ++nj;
        tops += top;
    }
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];

    ctx->r[12] = 75u; /* the bottom screen: the last picture made */
    SVC(0x006A9880u, 0xF0u);
    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x006A9880u, 0xF0u);
    const uint32_t count = ok && tops ? (ctx->r[0] ? ctx->r[0] : 1u) : 1u;

    const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
    /* the bottom screen's drawing of the step before, which the game's run transfers first: the added images draw
     * the top screen over it (one buffer), so it is kept and put back after them */
    const uint32_t keep = count > 1u && bottom_at && bottom_size;
    if (keep) {
        mem_write32(ctx, scratch, 0x100u), mem_write32(ctx, scratch + 4u, bottom_at), mem_write32(ctx, scratch + 8u, bottom_size);
        ctx->r[0] = scratch;
        ctx->r[12] = 80u;
        SVC(0x006A9880u, 0xF0u);
    }
    for (uint32_t sub = 0; sub + 1u < count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x006A9880u, 0xF0u);
        for (uint32_t k = 0; k < nj; ++k) {
            for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, jobs[k][w]);
            ctx->r[0] = scratch;
            ctx->r[12] = 80u;
            SVC(0x006A9880u, 0xF0u);
        }
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x006A9880u, 0xF0u);
        ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x006A9880u, 0xF0u);
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x006A9880u, 0xF0u);
        if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
    }
    if (keep) {
        mem_write32(ctx, scratch, 0x101u);
        ctx->r[0] = scratch;
        ctx->r[12] = 80u;
        SVC(0x006A9880u, 0xF0u);
    }
    ctx->r[0] = count - 1u; /* the step's own image: the game's run */
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x006A9880u, 0xF0u);
    g_msl_shown = 0u;

    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
    ctx->r[14] = saved_lr;
    CALL(RECOMP_ORIGINAL(0x006A9880));
}

/* the main thread's wait for the end of the list's run (f_00128F8C): the step's own picture shown once it is made */
RECOMP_OVERRIDE(0x00116630) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x00116630));
    if (saved_lr == MSL_WAIT_LR && !g_msl_shown) {
        g_msl_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00116630u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x00116630u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}

/* TEST teleport: the scene manager's step f_001EAF0C (this in r0: +0x18 its state, +0x19 the scene, +0x1A the scene asked for,
 * -1 for none), the scene table at 0x007690F8 (name, constructor; 109 entries: 14 main_menu, 17 game_select, 23 event_select,
 * 31 title, 42..98 the events game_*). MSL_LOG logs the changes; MSL_SCENE=<index> asks for that scene once MSL_AFTER (default 1)
 * scene changes have been seen and the manager is idle (state 1, nothing asked). */
static uint32_t g_msl_last = 0xFFFFFFFFu, g_msl_changes = 0u, g_msl_done = 0u, g_msl_idle = 0u;
RECOMP_OVERRIDE(0x001EAF0C) {
    const uint32_t m = ctx->r[0];
    const uint32_t key = mem_read8(ctx, m + 0x18u) | mem_read8(ctx, m + 0x19u) << 8 | mem_read8(ctx, m + 0x1Au) << 16;
    if (key != g_msl_last) {
        g_msl_last = key;
        ++g_msl_changes;
        if (getenv("MSL_LOG")) fprintf(stderr, "[msl] scene manager state %u scene %d asked %d (change %u)\n", key & 0xFFu, (int8_t)(key >> 8), (int8_t)(key >> 16), g_msl_changes);
    }
    const char *want = getenv("MSL_SCENE");
    if (want && !g_msl_done && mem_read8(ctx, m + 0x18u) == 1u && (int8_t)mem_read8(ctx, m + 0x1Au) == -1) {
        const char *after = getenv("MSL_AFTER");
        if (++g_msl_idle > (after ? (uint32_t)atoi(after) : 60u)) {
            mem_write8(ctx, m + 0x1Au, (uint8_t)atoi(want));
            g_msl_done = 1u;
            if (getenv("MSL_LOG")) fprintf(stderr, "[msl] scene %s asked\n", want);
        }
    }
    CALL(RECOMP_ORIGINAL(0x001EAF0C));
}
