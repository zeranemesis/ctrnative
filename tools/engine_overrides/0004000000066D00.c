#include "overrides.h"
#include <stdlib.h>

/* The bottom screen drawn at every image (zero judder: its maps, menus and scrolling backgrounds moved 30 times a
 * second); CTRN_BAS_PAR_PAS=1, and on Android, at the step's last image only, as before (the GPU's cost) */
static int ctrn_bottom_every(void) {
    static int every = -1;
#if defined(__ANDROID__)
    if (every < 0) every = getenv("CTRN_BAS_PAR_PAS") ? atoi(getenv("CTRN_BAS_PAR_PAS")) == 0 : 0;
#else
    if (every < 0) every = !(getenv("CTRN_BAS_PAR_PAS") && atoi(getenv("CTRN_BAS_PAR_PAS")) != 0);
#endif
    return every;
}
#include <stdio.h>
#include <stdlib.h>

/*
 * Super Pokemon Rumble (EUR Rev 1, 0004000000066D00) - engine mode: the step's command list replayed.
 *
 * nngx is the same code as Mario Tennis Open's: state 0x007CCB50 (+0x11 running, +0x12, +0x18, +0x9C the bound list,
 * +0xA0 the list run), nngxRunCmdlist 0x0032A234, nngxWaitCmdlistDone 0x0032A208. The step's render function
 * f_001779B8 waits for the previous list at its start (f_00391CAC) and ends by starting the new one (f_00391C50, which
 * calls nngxRunCmdlist at 0x00391C68, lr 0x00391C6C). Here, at that call only, the list is run K times, one image per
 * refresh of the display, each with its moving matrices placed at its time by the host and the top screen's picture
 * its transfer made shown through the host's queue (native 54, r0 7). The game's own nngxSwapbuffers is not touched.
 *
 * shortcut: the finished list is replayed, not redrawn; the bottom screen's requests are left out of the images but
 * the step's last. Upgrade to a real redraw if a title needs per-image matrices the list cannot carry.
 */

enum { RUM_G_NNGX = 0x007CCB50u, RUM_SENTINEL = 0x0032A210u, RUM_RUN = 0x0032A234u, RUM_WAIT = 0x0032A208u };

static inline int rum_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = RUM_SENTINEL;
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
        if (ctx->r[15] == RUM_SENTINEL && !ctx->thumb) {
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
static inline int rum_call_arm(Context *ctx, uint32_t entry) { return rum_call_arm_inner(ctx, entry); }

static uint32_t g_rum_pending = 0u; /* the last image of the step is run, its picture not shown yet */

/* nngxRunCmdlist(): the step's own start of the list (lr 0x00391C6C) */
RECOMP_OVERRIDE(0x0032A234) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr != 0x00391C6Cu) {
        CALL(RECOMP_ORIGINAL(0x0032A234));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0032A234u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t cur_cl = mem_read32(ctx, RUM_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    if (!enabled || !cur_cl || mem_read8(ctx, RUM_G_NNGX + 0x11u) || mem_read32(ctx, cur_cl + 0x2Cu) != 0x300u ||
        !((int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20)) {
        CALL(RECOMP_ORIGINAL(0x0032A234));
        return;
    }

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, RUM_G_NNGX + 0x18u);

    /* requests of the list (28 bytes each: kind, for a transfer, kind 3, source, destination, sizes in and out) run for
     * nothing at every image but the last: the bottom screen's (320 wide out), and the right eye's while the 3D slider
     * is at 0 (see Mario Tennis Open's override) */
    enum { RUM_REQS = 64, RUM_REQ_WORDS = 7 };
    uint32_t reqs[RUM_REQS * RUM_REQ_WORDS];
    const uint32_t req_arr = mem_read32(ctx, cur_cl + 0x18u);
    uint32_t bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    if (req_arr && saved_20 <= RUM_REQS && !saved_24 && !saved_28) {
        int32_t top[2] = {-1, -1};
        uint32_t tops = 0u;
        for (uint32_t i = 0; i < saved_20 * RUM_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * RUM_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if ((r[4] >> 16) == 0x0140u) {
                if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
                if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * RUM_REQ_WORDS + 2] != reqs[top[1] * RUM_REQ_WORDS + 2] &&
                    reqs[top[0] * RUM_REQ_WORDS + 4] == reqs[top[1] * RUM_REQ_WORDS + 4])
                    right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
                break;
            }
            if (tops == 2u) break;
            top[tops++] = (int32_t)i;
        }
    }
    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x0032A234u, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x0032A234u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0032A234u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        if (bot_to) {
            uint32_t n = 0u;
            for (uint32_t i = 0; i < saved_20; ++i) {
                if (!is_last && i >= bot_from && i < bot_to && (reqs[i * RUM_REQ_WORDS] & 0xFFu) != 2u) continue;
                if (i >= right_from && i < right_to) continue;
                for (uint32_t w = 0; w < RUM_REQ_WORDS; ++w)
                    mem_write32(ctx, req_arr + (n * RUM_REQ_WORDS + w) * 4u, reqs[i * RUM_REQ_WORDS + w]);
                ++n;
            }
            mem_write32(ctx, cur_cl + 0x20u, n);
        } else
            mem_write32(ctx, cur_cl + 0x20u, saved_20);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, RUM_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, RUM_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, RUM_G_NNGX + 0x12u, 0u);

        if (is_last) {
            /* the step's last image is the game's own run, not waited for here: the wait crossed a refresh on a heavy step
             * and the game's logic then ran 3 steps behind the cut mode. Its picture is shown when the game waits for the
             * list at the next step (below). */
            ctx->r[14] = saved_lr;
            CALL(RECOMP_ORIGINAL(0x0032A234));
            ctx->r[12] = 53u; /* subframe_end */
            SVC(0x0032A234u, 0xF0u);
            g_rum_pending = 1u;
            return;
        }
        int ok = rum_call_arm(ctx, RUM_RUN);
        if (ok) ok = rum_call_arm(ctx, RUM_WAIT);

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0032A234u, 0xF0u);
        if (!ok) return;

        ctx->r[0] = 7u; /* the picture this image's transfer made, shown by the host's queue */
        ctx->r[12] = 54u;
        SVC(0x0032A234u, 0xF0u);

        {
            ctx->r[12] = 63u; /* straight to the last image when late */
            SVC(0x0032A234u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    RETURN_TO(saved_lr);
}

/* nngxWaitCmdlistDone(): the game waits for the step's list at the next step (lr 0x00391CCC): its last image is made, shown now */
RECOMP_OVERRIDE(0x0032A208) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x0032A208));
    if (saved_lr == 0x00391CCCu && g_rum_pending) {
        g_rum_pending = 0u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0032A208u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}
