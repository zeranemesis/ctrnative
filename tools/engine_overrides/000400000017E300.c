#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/*
 * Mario & Sonic at the Rio 2016 Olympic Games (EUR, 000400000017E300) - engine mode: the step's command list replayed.
 *
 * SEGA's engine, the same family as the London 2012 one (0004000000054900.c), on nngx's state 0x008C81B8 (+0x11 running,
 * +0x12, +0x18, +0x9C the bound list, +0xA0 the list run; +0x154/+0x158 the refresh counts of the top/bottom screen).
 * The list is run by the refresh's event: the callback f_0026B2A8(display) (registered by 0x00240630 for the event
 * 0x402 through 0x007186EC) clears its bit of the flags 0x008A8B90 (f_006201B0) and, when both are clear, tail-calls
 * nngxRunCmdlist (0x00718614, the bound list); the lists alternate (two objects) and carry the display transfers
 * (request kind 3). nngxWaitCmdlistDone 0x00111428.
 * Here, at that run only (lr 0x0026B2B4), the list is run K times, one image per refresh of the display, each with
 * its moving matrices placed at its time by the host and the top screen's picture its transfer made shown by the host
 * (native 54, r0 7); the step's last image is the game's own list.
 *
 * shortcut: the finished list is replayed, not redrawn (the game's draw function is not called K times); the bottom-screen
 * requests, the commands after the last top transfer and the right-eye block are skipped in the intermediate images, the
 * last image runs everything. Upgrade to a real redraw if a title needs per-image matrices the list cannot carry.
 */

enum { MSR_G_NNGX = 0x008C81B8u, MSR_SENTINEL = 0x00718610u };

static inline int msr_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MSR_SENTINEL;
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
        if (ctx->r[15] == MSR_SENTINEL && !ctx->thumb) {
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

/* the nested call spends the caller's budget: at each exit the kernel charges the slice and gives a new one
 * (svc 0xFF); past it, each return comes back here as it would to the host's run loop, which gives it a new
 * slice, uncharged (svc 0xFE): charged, Mario Kart 7's race loading took 0.5 s longer at 144 than with the
 * mode off. An added image's work costs the game's time nothing (set_time_still) */
static inline int msr_call_arm(Context *ctx, uint32_t entry) { return msr_call_arm_inner(ctx, entry); }

/* The list is run by the refresh's event on nngx's own interrupt thread, which also finishes every request of the list
 * (f_0012507C, from the handlers of the transfers, the fills and the 3D commands): waiting for the list there would never
 * return. So the first image is started here and the next ones are started by the end of the one before (below). */
static uint32_t g_msr_active = 0u, g_msr_sub = 0u, g_msr_count = 0u, g_msr_list = 0u;
static uint32_t g_msr_s20, g_msr_s24, g_msr_s28, g_msr_s30, g_msr_s34;
static uint8_t g_msr_s18;

/* The list's requests (28 bytes each: the kind (1 commands, 2 a fill, 3 a transfer to a screen), for a transfer its picture
 * address, size in and size out) are 0..n of the array at list+0x18. As the Mario Party Top 100 override leaves them out, at
 * every image but the step's last: the bottom screen's transfer (width 0x140) and its commands after the last top transfer
 * (its fills kept), the right eye's block (from the first top transfer to the second, to another picture) while the 3D slider
 * is at 0. */
enum { MSR_REQS = 64, MSR_REQ_WORDS = 7 };
static uint32_t g_msr_reqs[MSR_REQS * MSR_REQ_WORDS], g_msr_arr;
static uint8_t g_msr_skip[MSR_REQS];

/* 0: the list is not one of a picture (no top transfer) */
static int msr_scan(Context *ctx) {
    const uint32_t n = g_msr_s20;
    int32_t top[2] = {-1, -1}, last_top = -1;
    uint32_t tops = 0u;
    memset(g_msr_skip, 0, sizeof g_msr_skip);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = g_msr_reqs + i * MSR_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) {
            continue; /* kept: the host shows a picture when the bottom screen's transfer has run (Gsp::on_picture) */
        } else if ((r[4] >> 16) != 0x0190u) { /* a copy to a texture, not a screen: not a picture */
            continue;
        } else {
            if (tops < 2u) top[tops] = (int32_t)i;
            ++tops, last_top = (int32_t)i;
        }
    }
    if (!tops) return 0;
    if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && g_msr_reqs[top[0] * MSR_REQ_WORDS + 2] != g_msr_reqs[top[1] * MSR_REQ_WORDS + 2] &&
        g_msr_reqs[top[0] * MSR_REQ_WORDS + 4] == g_msr_reqs[top[1] * MSR_REQ_WORDS + 4])
        for (int32_t i = top[0] + 1; i <= top[1]; ++i) g_msr_skip[i] = 1u;
    return 1;
}

/* the list as the next image runs it: the counters put back as the game left them (the run uses them up), the requests of
 * the image */
static void msr_prepare(Context *ctx, int is_last) {
    const uint32_t list = g_msr_list;
    uint32_t n = 0u;
    for (uint32_t i = 0; i < g_msr_s20; ++i) {
        if (!is_last && g_msr_skip[i]) continue;
        for (uint32_t w = 0; w < MSR_REQ_WORDS; ++w)
            mem_write32(ctx, g_msr_arr + (n * MSR_REQ_WORDS + w) * 4u, g_msr_reqs[i * MSR_REQ_WORDS + w]);
        ++n;
    }
    mem_write32(ctx, list + 0x20u, n);
    mem_write32(ctx, list + 0x24u, g_msr_s24);
    mem_write32(ctx, list + 0x28u, g_msr_s28);
    mem_write32(ctx, list + 0x30u, g_msr_s30);
    mem_write32(ctx, list + 0x34u, g_msr_s34);
    mem_write8(ctx, MSR_G_NNGX + 0x18u, g_msr_s18);
    mem_write8(ctx, MSR_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, MSR_G_NNGX + 0x12u, 0u);
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x00718614) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr == 0x0026B2B4u && !g_msr_active) { /* the cadence: list runs against refreshes of the top screen */
        static uint32_t runs = 0u;
        if (getenv("MSR_LOG") && ++runs % 60u == 0u)
            fprintf(stderr, "[msr] runs %u refresh %u%c", runs, mem_read32(ctx, MSR_G_NNGX + 0x154u), 10);
    }
    if (g_msr_active || saved_lr != 0x0026B2B4u) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    /* TEST knob: MSR_AFTER=<n> leaves the game's own run until the top screen's refresh count is n (a test reaching a zone
     * without drawing the images added all along the way) */
    static int after_read = 0;
    static uint32_t after = 0u;
    if (!after_read) after_read = 1, after = getenv("MSR_AFTER") ? (uint32_t)atoi(getenv("MSR_AFTER")) : 0u;
    if (mem_read32(ctx, MSR_G_NNGX + 0x154u) < after) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00718614u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t list = mem_read32(ctx, MSR_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = list ? mem_read32(ctx, list + 0x20u) : 0u;
    const uint32_t saved_24 = list ? mem_read32(ctx, list + 0x24u) : 0u;
    const uint32_t saved_28 = list ? mem_read32(ctx, list + 0x28u) : 0u;
    if (!enabled || !list || mem_read8(ctx, MSR_G_NNGX + 0x11u) || mem_read32(ctx, list + 0x2Cu) != 0x300u ||
        !((int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20)) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    g_msr_s20 = saved_20, g_msr_s24 = saved_24, g_msr_s28 = saved_28;
    g_msr_s30 = mem_read32(ctx, list + 0x30u);
    g_msr_s34 = mem_read32(ctx, list + 0x34u);
    g_msr_s18 = mem_read8(ctx, MSR_G_NNGX + 0x18u);
    g_msr_arr = mem_read32(ctx, list + 0x18u);
    if (!g_msr_arr || saved_20 > MSR_REQS) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    for (uint32_t i = 0; i < saved_20 * MSR_REQ_WORDS; ++i) g_msr_reqs[i] = mem_read32(ctx, g_msr_arr + i * 4u);
    if (!msr_scan(ctx)) { /* not a list with a picture: the game's own run */
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x00718614u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    if (count < 2u) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    ctx->r[0] = 0u;
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x00718614u, 0xF0u);
    g_msr_active = 1u, g_msr_sub = 0u, g_msr_count = count, g_msr_list = list;
    msr_prepare(ctx, 0);
    if (getenv("MSR_LOG")) fprintf(stderr, "[msr] image 0/%u started%c", count, 10);
    CALL(RECOMP_ORIGINAL(0x00718614));
}

/* the end of a request (the transfers', the fills', the 3D commands'): the last one of a replayed list ends the image,
 * and the next image's run is started from here */
RECOMP_OVERRIDE(0x0012507C) {
    CALL(RECOMP_ORIGINAL(0x0012507C));
    if (!g_msr_active || mem_read8(ctx, MSR_G_NNGX + 0x11u) || mem_read32(ctx, MSR_G_NNGX + 0xA0u) != g_msr_list) return;
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    uint32_t keep[16];
    for (uint32_t i = 0; i < 16u; ++i) keep[i] = ctx->r[i];
    const uint32_t keep_thumb = ctx->thumb;

    ctx->r[12] = 53u; /* subframe_end */
    SVC(0x0012507Cu, 0xF0u);
    /* into the host's queue: the top screen's picture this image's transfer made (7), not the buffer the screens' registers
     * point at, which the game swaps only once a step (every image of a step showed the picture of the step before) */
    ctx->r[0] = 7u;
    ctx->r[12] = 54u;
    SVC(0x0012507Cu, 0xF0u);
    uint32_t sub = g_msr_sub;
    int ok = 1;
    if (sub + 1u >= g_msr_count) {
        g_msr_active = 0u;
    } else {
        ctx->r[12] = 63u;
        SVC(0x0012507Cu, 0xF0u);
        sub = (ctx->r[2] && sub + 2u < g_msr_count) ? g_msr_count - 1u : sub + 1u;
        g_msr_sub = sub;
        ctx->r[0] = sub;
        ctx->r[1] = g_msr_count;
        ctx->r[12] = 52u;
        SVC(0x0012507Cu, 0xF0u);
        msr_prepare(ctx, ctx->r[1]); /* r1: the last image of the step */
        if (getenv("MSR_LOG")) fprintf(stderr, "[msr] image %u/%u started%c", sub, g_msr_count, 10);
        ok = msr_call_arm(ctx, 0x00718614u); /* nngxRunCmdlist (the bound list) */
    }
    if (!ok) return;
    for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep[i];
    ctx->thumb = keep_thumb;
    RETURN_TO(back);
}
