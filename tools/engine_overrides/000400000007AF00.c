#include "overrides.h"

/*
 * New Super Mario Bros. 2 (EUR, 000400000007AF00) — Native Engine-Level 144 Hz Pure GPU Replay
 *
 * Architecture:
 *   - Hooks sead::GameFrameworkCtr::procFrame_ (0x0013A364).
 *   - procCalc_() AND procDraw_() run ONCE per exact native 60 Hz tick:
 *       * ZERO duplicate CPU scene/tilemap traversal (cuts game-code CPU ~3x).
 *       * ZERO mid-tick svcSleepThread (restores locked 60.0 Hz / 16.67 ms cadence!).
 *       * ZERO double-buffered frame phase lag.
 *   - After nngxFlush3DCommand() finishes baking the entire frame (2D tilemap, parallax hills,
 *     blocks, coins, Mario, enemies, particles, 2D HUD, Top + Bottom DisplayTransfers) into cur_cl,
 *     we replay cur_cl K times (K=3 @ 144 Hz, K=2 @ 120 Hz) via nngxStartCmdlist / nngxWaitCmdlistDone /
 *     nngxStopCmdlist with cmdlist_mode = true (SVC 51 r0=1):
 *       * EngineInterp::cmdlist_begin() SLERP-interpolates EVERY moving PICA200 0x2C1 float32 matrix
 *         (including the 2D level tilemap & scrolling backgrounds that bypass nw::gfx::Camera!) using
 *         the zero-alloc per-tick pre-decomposed fast patch cache on sub >= 1.
 *       * Each sub-frame is published into displaybuffer `fb` and enqueued into picanative's
 *         non-blocking metronomic GPU present-pacing ring (SVC 54 r0=2).
 */

static inline int nsmb2_call_arm(Context *ctx, uint32_t entry) {
    const uint32_t sentinel = 0x0013A368u;
    ctx->r[14] = sentinel;
    ctx->thumb = entry & 1u;
    ctx->r[15] = entry & (ctx->thumb ? ~1u : ~3u);
    for (;;) {
        ctx->exit = 0;
        ctx->budget = 65536;
        recomp_call(ctx);
        if (ctx->exit == EXIT_BUDGET) {
            ctx->exit = 0;
            ctx->host->svc(ctx, 0xFFu);
            if (ctx->exit) return 0;
            continue;
        }
        if (ctx->r[15] == sentinel && !ctx->thumb) {
            ctx->exit = 0;
            return 1;
        }
        /* the translated code came all the way back for the host to carry on from r15 (calls nested too deep while a
         * course loads, say): carried on here. Returning to the game's loop instead, it ran the rest outside this
         * override and came back to the sentinel, which is no code: the game stopped on about half the courses. */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) continue;
        if (ctx->exit) return 0;
    }
}

/* Bind Top Left, Top Right (3D), and Bottom displaybuffers for triple-buffer slot `fb` (0..2) */
static inline int nsmb2_bind_displaybuffers(Context *ctx, uint32_t fw, uint32_t fb) {
    const uint32_t base = fw + fb * 4u;
    ctx->r[0] = 0x00000400u; /* NN_GX_DISPLAY0 (Top Left) */
    if (!nsmb2_call_arm(ctx, 0x0010681Cu)) return 0;
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), base + 0x128u);
    if (!nsmb2_call_arm(ctx, 0x001068A8u)) return 0;

    ctx->r[0] = 0x00000410u; /* NN_GX_DISPLAY0_EXT (Top Right) */
    if (!nsmb2_call_arm(ctx, 0x0010681Cu)) return 0;
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), base + 0x154u);
    if (!nsmb2_call_arm(ctx, 0x001068A8u)) return 0;

    ctx->r[0] = 0x00000401u; /* NN_GX_DISPLAY1 (Bottom) */
    if (!nsmb2_call_arm(ctx, 0x0010681Cu)) return 0;
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), base + 0x134u);
    if (!nsmb2_call_arm(ctx, 0x001068A8u)) return 0;

    return 1;
}

/* sead::GameFrameworkCtr::procFrame_(r0 = this) */
RECOMP_OVERRIDE(0x0013A364) {
    const uint32_t fw = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];
    const uint32_t boot_cnt = mem_read32_in(FASTMEM(ctx), fw + 0x144u);

    /* Query host: is CTRN_ENGINE_HZ enabled? (marks used_by_game) */
    ctx->r[12] = 50u;
    SVC(0x0013A364u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    /* During boot (first 3 frames) or when disabled, run original procFrame_ verbatim. */
    if (!enabled || boot_cnt <= 2u) {
        ctx->r[0] = fw;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0013A364));
        return;
    }

    const uint32_t gfx_lock_ptr = 0x005F2CB8u;

    /* 1. Lock GFX, bind current command list `cur`, run procCalc_() and procDraw_() ONCE at native 60 Hz! */
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), gfx_lock_ptr);
    if (!nsmb2_call_arm(ctx, 0x0047A474u)) return; /* lockGfx */

    const uint32_t cur = mem_read32_in(FASTMEM(ctx), fw + 0x140u);
    const uint32_t cur_id = mem_read32_in(FASTMEM(ctx), fw + 0x120u + cur * 4u);
    const uint32_t fb = mem_read32_in(FASTMEM(ctx), fw + 0x11Cu);

    ctx->r[0] = cur_id;
    if (!nsmb2_call_arm(ctx, 0x0010A740u)) return; /* nngxBindCmdlist(cur) */

    {
        const int32_t n_calc = (int32_t)mem_read32_in(FASTMEM(ctx), fw + 0x68u);
        for (int32_t i = 0; i < n_calc; ++i) {
            const uint32_t vt = mem_read32_in(FASTMEM(ctx), fw);
            const uint32_t proc_calc = mem_read32_in(FASTMEM(ctx), vt + 0x68u);
            ctx->r[0] = fw;
            if (!nsmb2_call_arm(ctx, proc_calc)) return; /* procCalc_() */
        }
    }

    {
        const uint32_t vt = mem_read32_in(FASTMEM(ctx), fw);
        const uint32_t proc_draw = mem_read32_in(FASTMEM(ctx), vt + 0x64u);
        ctx->r[0] = fw;
        if (!nsmb2_call_arm(ctx, proc_draw)) return; /* procDraw_() ONCE! */
    }

    /* Flush 3D command buffer: nngxFlush3DCommand(0x11A82C(), 0x11BF64()) */
    {
        if (!nsmb2_call_arm(ctx, 0x0011BF64u)) return;
        const uint32_t arg1 = ctx->r[0];
        if (!nsmb2_call_arm(ctx, 0x0011A82Cu)) return;
        ctx->r[1] = arg1;
        if (!nsmb2_call_arm(ctx, 0x005415BCu)) return;
    }

    /* Clean up previous tick's command list (1 - cur) */
    {
        const uint32_t vt = mem_read32_in(FASTMEM(ctx), fw);
        const uint32_t wait_draw = mem_read32_in(FASTMEM(ctx), vt + 0x74u);
        ctx->r[0] = fw;
        if (!nsmb2_call_arm(ctx, wait_draw)) return;
    }

    /* Bind displaybuffers for THIS frame's target slot `fb`, and re-bind `cur` */
    if (!nsmb2_bind_displaybuffers(ctx, fw, fb)) return;
    ctx->r[0] = cur_id;
    if (!nsmb2_call_arm(ctx, 0x0010A740u)) return;

    const uint32_t g_nngx = mem_read32(ctx, 0x00540CF0u);
    const uint32_t g_nngx_swap = mem_read32(ctx, 0x00541520u);
    const uint32_t cur_cl = g_nngx ? mem_read32(ctx, g_nngx + 0x9Cu) : 0u;

    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    const uint32_t saved_30 = cur_cl ? mem_read32(ctx, cur_cl + 0x30u) : 0u;
    const uint32_t saved_34 = cur_cl ? mem_read32(ctx, cur_cl + 0x34u) : 0u;
    const uint8_t  saved_18 = g_nngx ? mem_read8(ctx, g_nngx + 0x18u) : 0u;

    const int has_reqs = cur_cl && !((int32_t)saved_28 <= (int32_t)saved_20 && (int32_t)saved_20 <= (int32_t)saved_24);

    /* Requests of the list (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out)
     * that are run for nothing, left out of it:
     *  - the bottom screen's, after the top screen's last transfer up to its own transfer (320 wide out), at every
     *    image but the step's first: 60 pictures a second, the most the bottom screen is to show. The host shows the
     *    last bottom picture made (native 75);
     *  - the right eye's, after the top screen's first transfer up to its second one, to another picture, at every
     *    image while the 3D slider is at 0: that picture is never shown.
     * Nothing is left out when the list is not laid out that way. */
    enum { NSMB2_REQS = 64, NSMB2_REQ_WORDS = 7 };
    uint32_t reqs[NSMB2_REQS * NSMB2_REQ_WORDS];
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    uint32_t bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    if (has_reqs && req_arr && saved_20 <= NSMB2_REQS && !saved_24 && !saved_28) {
        int32_t top[2] = {-1, -1};
        uint32_t tops = 0u;
        for (uint32_t i = 0; i < saved_20 * NSMB2_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * NSMB2_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
                if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
                if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * NSMB2_REQ_WORDS + 2] != reqs[top[1] * NSMB2_REQ_WORDS + 2] &&
                    reqs[top[0] * NSMB2_REQ_WORDS + 4] == reqs[top[1] * NSMB2_REQ_WORDS + 4])
                    right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
                break;
            }
            if (tops == 2u) break; /* not the layout known */
            top[tops++] = (int32_t)i;
        }
    }
    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x0013A364u, 0xF0u);
    }

    if (has_reqs) {
        /* Enable cmdlist_mode (r0=1) and get sub-frame count K (K=3 @ 144 Hz, K=2 @ 120 Hz) */
        ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
        ctx->r[12] = 51u;
        SVC(0x0013A364u, 0xF0u);
        const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

        /* 2. Replay the completed GPU command list K times (0 CPU procDraw_ overhead!) */
        for (uint32_t sub = 0; sub < sub_count; ++sub) {
            ctx->r[0] = sub;
            ctx->r[1] = sub_count;
            ctx->r[12] = 52u;
            SVC(0x0013A364u, 0xF0u);
            const uint32_t is_last = ctx->r[1];

            if (bot_to) { /* the list without the requests run for nothing */
                uint32_t n = 0u;
                for (uint32_t i = 0; i < saved_20; ++i) {
                    if (sub && i >= bot_from && i < bot_to) continue;
                    if (i >= right_from && i < right_to) continue;
                    for (uint32_t w = 0; w < NSMB2_REQ_WORDS; ++w)
                        mem_write32(ctx, req_arr + (n * NSMB2_REQ_WORDS + w) * 4u, reqs[i * NSMB2_REQ_WORDS + w]);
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

            int ok = nsmb2_call_arm(ctx, 0x00541108u);          /* nngxStartCmdlist */
            if (ok) ok = nsmb2_call_arm(ctx, 0x00541E20u);      /* nngxWaitCmdlistDone */
            if (ok && !is_last) ok = nsmb2_call_arm(ctx, 0x00541290u); /* nngxStopCmdlist */

            ctx->r[12] = 53u; /* subframe_end */
            SVC(0x0013A364u, 0xF0u);
            if (!ok) return;

            /* Publish displaybuffer `fb` to GSP FramebufferInfo */
            const uint32_t swap0 = (!is_last && g_nngx_swap) ? mem_read32(ctx, g_nngx_swap + 0x14Cu) : 0u;
            const uint32_t swap1 = (!is_last && g_nngx_swap) ? mem_read32(ctx, g_nngx_swap + 0x150u) : 0u;
            ctx->r[0] = 0x00000402u;
            if (!nsmb2_call_arm(ctx, 0x00541390u)) return; /* nngxSwapbuffers(DISPLAY_BOTH) */
            if (!is_last && g_nngx_swap) {
                mem_write32(ctx, g_nngx_swap + 0x14Cu, swap0);
                mem_write32(ctx, g_nngx_swap + 0x150u, swap1);
            }

            /* Enqueue sub-frame into metronomic GPU pacing ring (zero stall on 60 Hz game thread!) */
            ctx->r[0] = 2u;
            ctx->r[12] = 54u;
            SVC(0x0013A364u, 0xF0u);

            if (!is_last) {
                /* Time-budget guard without mid-tick sleep */
                ctx->r[12] = 63u;
                SVC(0x0013A364u, 0xF0u);
                if (ctx->r[2] && sub + 1u < sub_count - 1u) {
                    sub = sub_count - 2u;
                }
            }
        }
        if (bot_to) { /* the list as the game left it */
            for (uint32_t i = 0; i < saved_20 * NSMB2_REQ_WORDS; ++i) mem_write32(ctx, req_arr + i * 4u, reqs[i]);
        }
    } else {
        /* Empty frame: still execute & swap cleanly */
        if (!nsmb2_call_arm(ctx, 0x00541108u)) return;
        ctx->r[0] = 0x00000402u;
        if (!nsmb2_call_arm(ctx, 0x00541390u)) return;
    }

    /* 3. Advance double-buffered cmdlist & triple-buffered fb slot, unlock GFX, wait native 60 Hz VBlank */
    const uint32_t next_cur = 1u - cur;
    mem_write32_in(FASTMEM(ctx), fw + 0x140u, next_cur);
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), fw + 0x120u + next_cur * 4u);
    if (!nsmb2_call_arm(ctx, 0x0010A740u)) return;

    mem_write32_in(FASTMEM(ctx), fw + 0x11Cu, (fb + 1u) % 3u);

    ctx->r[0] = mem_read32_in(FASTMEM(ctx), gfx_lock_ptr);
    if (!nsmb2_call_arm(ctx, 0x0047A4D8u)) return; /* unlockGfx */

    if (mem_read8_in(FASTMEM(ctx), fw + 0x150u)) {
        mem_write8_in(FASTMEM(ctx), fw + 0x150u, 0u);
    }
    ctx->r[0] = fw + 0xA0u;
    ctx->r[1] = fw + 0xA8u;
    if (!nsmb2_call_arm(ctx, 0x004B2850u)) return;
    ctx->r[0] = fw + 0xA8u;
    if (!nsmb2_call_arm(ctx, 0x0047A994u)) return;

    const uint32_t vt = mem_read32_in(FASTMEM(ctx), fw);
    const uint32_t wait_disp = mem_read32_in(FASTMEM(ctx), vt + 0x78u);
    ctx->r[0] = fw;
    if (!nsmb2_call_arm(ctx, wait_disp)) return;

    if (mem_read8_in(FASTMEM(ctx), fw + 0x150u) == 0u) {
        mem_write8_in(FASTMEM(ctx), fw + 0x150u, 1u);
    }

    RETURN_TO(saved_lr);
}

/* Legacy CPU-replay hooks kept as direct pass-throughs so incremental module rebuild needs 0 re-translation */
RECOMP_OVERRIDE(0x001930D8) { CALL(RECOMP_ORIGINAL(0x001930D8)); }
RECOMP_OVERRIDE(0x004515A4) { CALL(RECOMP_ORIGINAL(0x004515A4)); }
RECOMP_OVERRIDE(0x00420478) { CALL(RECOMP_ORIGINAL(0x00420478)); }
RECOMP_OVERRIDE(0x001B5700) { CALL(RECOMP_ORIGINAL(0x001B5700)); }
RECOMP_OVERRIDE(0x00137B84) { CALL(RECOMP_ORIGINAL(0x00137B84)); }
RECOMP_OVERRIDE(0x0047D5F4) { CALL(RECOMP_ORIGINAL(0x0047D5F4)); }
