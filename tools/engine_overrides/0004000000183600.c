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

/*
 * Kirby: Planet Robobot (EUR, 0004000000183600) — Native Engine-Level 144 Hz Pure GPU Replay
 *
 * HAL Laboratory Mint/G3D main loop (f_00101C20):
 *   - Game logic (scene->vtable[+0x0C]/[+0x10]) and CPU scene/command-list build (f_00101908) run ONCE
 *     per native 60 Hz tick — ZERO duplicate CPU scene traversal, ZERO mid-tick sleep -> locked 60.0 Hz!
 *   - f_0040A25C(gfx): normally starts nngxStartCmdlist early when *(gfx+0xC0) == 0; when 120/144 Hz
 *     engine interpolation is enabled, we defer command-list execution until f_0040A2B0 (HAL's own
 *     deferred mode *(gfx+0xC0) == 2).
 *   - f_0040A2B0(gfx): finalizes the completed frame command list via nngxSplitDrawCmdlist (0x004F8580),
 *     then replays the complete PICA200 command list K times (K=3 @ 144 Hz, K=2 @ 120 Hz):
 *       * EngineInterp::cmdlist_begin() SLERP-interpolates every moving PICA200 float32 VSH 3x4 / 4x4 /
 *         bone-palette transform (using the zero-alloc per-tick pre-decomposed fast patch cache on sub >= 1).
 *       * Each sub-frame is enqueued into picanative's non-blocking GPU present-pacing ring (SVC 54 r0=2)
 *         and presented metronomically by the host pacer thread without blocking the 60 Hz game thread.
 *   - f_00409CB0(sync): game's native SwapBuffers wrapper after the final sub-frame enqueues alpha=1.0.
 */

static uint32_t g_pr_reenter = 0u;
static uint32_t g_pr_need_present = 0u;

static inline int pr_call_arm_inner(Context *ctx, uint32_t entry, uint32_t sentinel) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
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
        /* the translated code came all the way back for the host to carry on from r15 (calls nested too deep, say):
         * carried on here. Returning to the game's loop instead, it ran the rest outside this override and came back
         * to the sentinel, which is no code (New Super Mario Bros. 2 stopped on half its courses that way). */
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
static inline int pr_call_arm(Context *ctx, uint32_t entry, uint32_t sentinel) { return pr_call_arm_inner(ctx, entry, sentinel); }

/* StartCmdlist(r0 = gfx) at 0x0040A25C: defer GPU start until f_0040A2B0 when high-FPS is active */
RECOMP_OVERRIDE(0x0040A25C) {
    const uint32_t gfx = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];

    ctx->r[12] = 50u;
    SVC(0x0040A25Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    if (enabled) {
        RETURN_TO(saved_lr);
        return;
    }

    ctx->r[0] = gfx;
    ctx->r[14] = saved_lr;
    CALL(RECOMP_ORIGINAL(0x0040A25C));
}

/* SubmitAndWaitCmdlist(r0 = gfx) at 0x0040A2B0: pure nngxRunCmdlist K-subframe replay */
RECOMP_OVERRIDE(0x0040A2B0) {
    if (g_pr_reenter) {
        CALL(RECOMP_ORIGINAL(0x0040A2B0));
        return;
    }

    const uint32_t gfx = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];

    /* Query host: is 120/144 Hz engine interpolation enabled? (marks used_by_game) */
    ctx->r[12] = 50u;
    SVC(0x0040A2B0u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    if (!enabled) {
        ctx->r[0] = gfx;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0040A2B0));
        return;
    }

    /* Flush final draw command chunk into cur_cl without starting GPU (g_nngx+0x12 == 0) */
    if (!pr_call_arm(ctx, 0x004F8580u, 0x0040A2B4u)) return;

    const uint32_t g_nngx = mem_read32(ctx, 0x005D8524u);
    const uint32_t g_nngx_swap = mem_read32(ctx, 0x00105B44u);
    const uint32_t cur_cl = g_nngx ? mem_read32(ctx, g_nngx + 0x9Cu) : 0u;
    const uint8_t is_running = g_nngx ? mem_read8(ctx, g_nngx + 0x11u) : 1u;

    if (!cur_cl || is_running) {
        const uint8_t orig_mode = mem_read8(ctx, gfx + 0xC0u);
        mem_write8(ctx, gfx + 0xC0u, 2u);
        g_pr_reenter = 1u;
        ctx->r[0] = gfx;
        const int ok = pr_call_arm(ctx, 0x0040A2B0u, 0x0040A2B4u);
        g_pr_reenter = 0u;
        mem_write8(ctx, gfx + 0xC0u, orig_mode);
        if (ok) RETURN_TO(saved_lr);
        return;
    }

    const uint32_t saved_20 = mem_read32(ctx, cur_cl + 0x20u);
    const uint32_t saved_24 = mem_read32(ctx, cur_cl + 0x24u);
    const uint32_t saved_28 = mem_read32(ctx, cur_cl + 0x28u);
    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t  saved_18 = mem_read8(ctx, g_nngx + 0x18u);

    /* If no pending requests in command list, run original deferred submit untouched */
    if ((int32_t)saved_28 <= (int32_t)saved_20 && (int32_t)saved_20 <= (int32_t)saved_24) {
        const uint8_t orig_mode = mem_read8(ctx, gfx + 0xC0u);
        mem_write8(ctx, gfx + 0xC0u, 2u);
        g_pr_reenter = 1u;
        ctx->r[0] = gfx;
        const int ok = pr_call_arm(ctx, 0x0040A2B0u, 0x0040A2B4u);
        g_pr_reenter = 0u;
        mem_write8(ctx, gfx + 0xC0u, orig_mode);
        if (ok) RETURN_TO(saved_lr);
        return;
    }

    /* Notify host that 60 Hz logic tick finished -> enable cmdlist_mode (r0=1) and get sub-frame count K */
    /* Requests of the list (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out)
     * that are run for nothing, left out of it, as New Super Mario Bros. 2's:
     *  - the bottom screen's, after the top screen's last transfer up to its own transfer (320 wide out), at every
     *    image but the step's last (the game's own): 60 pictures a second, the most the bottom screen is to show;
     *  - the right eye's, after the top screen's first transfer up to its second one, to another picture, at every
     *    image while the 3D slider is at 0: that picture is never shown.
     * With them the game made 52 steps a second for 59.8 at 144 (three images a step, each drawn three times over).
     * Nothing is left out when the list is not laid out that way. */
    enum { KIRBY_REQS = 64, KIRBY_REQ_WORDS = 7 };
    uint32_t reqs[KIRBY_REQS * KIRBY_REQ_WORDS];
    const uint32_t req_arr = mem_read32(ctx, cur_cl + 0x18u);
    uint32_t bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    if (req_arr && saved_20 <= KIRBY_REQS && !saved_24 && !saved_28) {
        int32_t top[2] = {-1, -1};
        uint32_t tops = 0u;
        for (uint32_t i = 0; i < saved_20 * KIRBY_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * KIRBY_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
                if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
                if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * KIRBY_REQ_WORDS + 2] != reqs[top[1] * KIRBY_REQ_WORDS + 2] &&
                    reqs[top[0] * KIRBY_REQ_WORDS + 4] == reqs[top[1] * KIRBY_REQ_WORDS + 4])
                    right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
                break;
            }
            if (tops == 2u) break; /* not the layout known */
            top[tops++] = (int32_t)i;
        }
    }
    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x0040A2B0u, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display: 2 or 3 a step at 144, not 3 always (179 a second made for 144 shown held the game at 52 steps a second for 59.8) */
    ctx->r[12] = 51u;
    SVC(0x0040A2B0u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    /* Replay intermediate sub-frames (0 .. K-2) directly on GPU with 0 CPU RenderFrame overhead */
    for (uint32_t sub = 0; sub + 1u < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0040A2B0u, 0xF0u);

        if (bot_to) {
            uint32_t n = 0u;
            for (uint32_t i = 0; i < saved_20; ++i) {
                if ((i >= bot_from && i < bot_to) || (i >= right_from && i < right_to)) continue;
                for (uint32_t w = 0; w < KIRBY_REQ_WORDS; ++w)
                    mem_write32(ctx, req_arr + (n * KIRBY_REQ_WORDS + w) * 4u, reqs[i * KIRBY_REQ_WORDS + w]);
                ++n;
            }
            mem_write32(ctx, cur_cl + 0x20u, n);
        } else
        mem_write32(ctx, cur_cl + 0x20u, saved_20);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, g_nngx + 0x18u, saved_18);
        mem_write8(ctx, g_nngx + 0x11u, 0u);
        mem_write8(ctx, g_nngx + 0x12u, 0u);

        int ok = pr_call_arm(ctx, 0x005E3284u, 0x0040A2B4u);          /* nngxStartCmdlist */
        if (ok) ok = pr_call_arm(ctx, 0x005E32E4u, 0x0040A2B4u);     /* nngxWaitCmdlistDone */
        if (ok) ok = pr_call_arm(ctx, 0x005D3840u, 0x0040A2B4u);     /* nngxStopCmdlist */

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0040A2B0u, 0xF0u);
        if (!ok) return;

        /* Publish DisplayTransfer result via nngxSwapbuffers(0x402) WITHOUT flipping swap index */
        const uint32_t swap0 = g_nngx_swap ? mem_read32(ctx, g_nngx_swap + 0x14Cu) : 0u;
        const uint32_t swap1 = g_nngx_swap ? mem_read32(ctx, g_nngx_swap + 0x150u) : 0u;
        ctx->r[0] = 0x00000402u;
        if (!pr_call_arm(ctx, 0x001059B4u, 0x0040A2B4u)) return;
        if (g_nngx_swap) {
            mem_write32(ctx, g_nngx_swap + 0x14Cu, swap0);
            mem_write32(ctx, g_nngx_swap + 0x150u, swap1);
        }

        /* Non-blocking enqueue into metronomic GPU pacing ring (zero stall on 60 Hz game thread!) */
        ctx->r[0] = 2u;
        ctx->r[12] = 54u;
        SVC(0x0040A2B0u, 0xF0u);

        /* Budget guard without mid-tick sleep */
        ctx->r[12] = 63u;
        SVC(0x0040A2B0u, 0xF0u);
        if (ctx->r[2]) break;
    }

    /* Final sub-frame (alpha = 1.0, is_last = 1): run original submit + clear so game state is 100% native */
    ctx->r[0] = sub_count - 1u;
    ctx->r[1] = sub_count;
    ctx->r[12] = 52u;
    SVC(0x0040A2B0u, 0xF0u);

    if (bot_to) {
        uint32_t n = 0u;
        for (uint32_t i = 0; i < saved_20; ++i) {
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < KIRBY_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * KIRBY_REQ_WORDS + w) * 4u, reqs[i * KIRBY_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
    } else
    mem_write32(ctx, cur_cl + 0x20u, saved_20);
    mem_write32(ctx, cur_cl + 0x24u, saved_24);
    mem_write32(ctx, cur_cl + 0x28u, saved_28);
    mem_write32(ctx, cur_cl + 0x30u, saved_30);
    mem_write32(ctx, cur_cl + 0x34u, saved_34);
    mem_write8(ctx, g_nngx + 0x18u, saved_18);
    mem_write8(ctx, g_nngx + 0x11u, 0u);
    mem_write8(ctx, g_nngx + 0x12u, 0u);

    const uint8_t orig_mode = mem_read8(ctx, gfx + 0xC0u);
    mem_write8(ctx, gfx + 0xC0u, 2u);
    g_pr_reenter = 1u;
    ctx->r[0] = gfx;
    const int ok = pr_call_arm(ctx, 0x0040A2B0u, 0x0040A2B4u);
    g_pr_reenter = 0u;
    mem_write8(ctx, gfx + 0xC0u, orig_mode);

    ctx->r[12] = 53u; /* subframe_end (sets in_frame_ = false) */
    SVC(0x0040A2B0u, 0xF0u);
    if (!ok) return;

    g_pr_need_present = 1u;
    RETURN_TO(saved_lr);
}

/* SwapBuffers wrapper at 0x00409CB0 (called right after f_0040A2B0 on the final sub-frame) */
RECOMP_OVERRIDE(0x00409CB0) {
    CALL(RECOMP_ORIGINAL(0x00409CB0));
    if (g_pr_need_present) {
        const uint32_t ret_pc = ctx->r[15] | (ctx->thumb ? 1u : 0u);
        const uint32_t ret_r0 = ctx->r[0];
        g_pr_need_present = 0u;

        ctx->r[0] = 2u; /* enqueue into metronomic GPU pacing ring */
        ctx->r[12] = 54u;
        SVC(0x00409CB0u, 0xF0u);

        ctx->r[0] = ret_r0;
        RETURN_TO(ret_pc);
    }
}
