#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Mario Sports Superstars (EUR, 0004000000188D00) - engine mode: the step's command list replayed
 *
 * The game's loop (uniform_core.cro, 0x0076F414) calls its update (vtable +0x14), its draw (+0x18) and then the
 * frame's end (0x00733604): the list of the step before waited for (nngxWaitCmdlistDone 0x002BCDC0), the vsync
 * (0x002BCE5C), the pictures of that list put on the display (0x0073330C, nngxSetDisplayBuffer 0x002BC434), the
 * step's list run (nngxRunCmdlist(list) 0x002BBBA4, called from 0x00733844), the next list bound (0x002B9AE4).
 * Here, at that run only (lr 0x00733848), the list is run K times, one image per refresh of the display, each with
 * its moving matrices placed at its time by the host; the pictures of each are put on the display as the game's own
 * 0x0073330C does it a step later (its two ring indexes put back), and shown through the host's queue.
 * nngx state 0x0034B648: +0x9C the bound list, +0x11 running, +0x12, +0xA0 the list run.
 *
 * shortcut: the whole list is run at every image (the bottom screen's requests too, no request left out as the
 * Mario Golf World Tour override does): leaving them out changed the top screen's images (dark/bright alternation,
 * cause not found). The cost is the bottom screen drawn K times a step.
 * shortcut: a screen that fades with a per-run feedback (the title's logo glow, about 0.41 a run) fades K times
 * faster a step: the surface it lives in is on the GPU and was not found (the top and bottom framebuffers copied
 * back with texture copy requests changed nothing).
 */

enum { MSS_G_NNGX = 0x0034B648u, MSS_SENTINEL = 0x002BBBA0u, MSS_GFX_PTR = 0x0800AD3Cu, MSS_SHOW = 0x0073330Cu };

static inline int mss_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MSS_SENTINEL;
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
        if (ctx->r[15] == MSS_SENTINEL && !ctx->thumb) {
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
static inline int mss_call_arm(Context *ctx, uint32_t entry) { return mss_call_arm_inner(ctx, entry); }

/* nngxRunCmdlist(r0 = list) */
RECOMP_OVERRIDE(0x002BBBA4) {
    const uint32_t list = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x002BBBA4u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t saved_20 = list ? mem_read32(ctx, list + 0x20u) : 0u;
    const uint32_t saved_24 = list ? mem_read32(ctx, list + 0x24u) : 0u;
    const uint32_t saved_28 = list ? mem_read32(ctx, list + 0x28u) : 0u;
    if (!enabled || saved_lr != 0x00733848u || !list ||
        mem_read8(ctx, MSS_G_NNGX + 0x11u) || mem_read32(ctx, list + 0x2Cu) != 0x300u ||
        !((int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20)) {
        ctx->r[0] = list;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x002BBBA4));
        return;
    }

    const uint32_t saved_30 = mem_read32(ctx, list + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, list + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MSS_G_NNGX + 0x18u);
    const uint32_t gfx = mem_read32(ctx, MSS_GFX_PTR);

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x002BBBA4u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x002BBBA4u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        /* the run uses up the list's counters: put back as the game left them */
        mem_write32(ctx, list + 0x20u, saved_20);
        mem_write32(ctx, list + 0x24u, saved_24);
        mem_write32(ctx, list + 0x28u, saved_28);
        mem_write32(ctx, list + 0x30u, saved_30);
        mem_write32(ctx, list + 0x34u, saved_34);
        mem_write8(ctx, MSS_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MSS_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MSS_G_NNGX + 0x12u, 0u);

        /* nngxRunCmdlist() runs the bound list (+0x9C), which the game never binds (it runs 0x002BBBA4(list), this
         * override): bound here for the call only */
        const uint32_t was_bound = mem_read32(ctx, MSS_G_NNGX + 0x9Cu);
        mem_write32(ctx, MSS_G_NNGX + 0x9Cu, list);
        int ok = mss_call_arm(ctx, 0x002BBB44u);
        mem_write32(ctx, MSS_G_NNGX + 0x9Cu, was_bound);
        if (ok) ok = mss_call_arm(ctx, 0x002BCDC0u); /* nngxWaitCmdlistDone */

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x002BBBA4u, 0xF0u);
        if (!ok) return;

        /* the pictures of the list put on the display, as the game's own does a step later (its ring indexes kept) */
        {
            const uint32_t i8 = mem_read32(ctx, gfx + 8u), i14 = mem_read32(ctx, gfx + 0x14u);
            ctx->r[0] = gfx;
            if (!mss_call_arm(ctx, MSS_SHOW)) return;
            mem_write32(ctx, gfx + 8u, i8);
            mem_write32(ctx, gfx + 0x14u, i14);
        }

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x002BBBA4u, 0xF0u);

        if (!is_last) {
            ctx->r[12] = 63u;
            SVC(0x002BBBA4u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    RETURN_TO(saved_lr);
}
