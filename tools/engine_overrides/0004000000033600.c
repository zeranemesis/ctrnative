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
 * The Legend of Zelda: Ocarina of Time 3D (EUR Rev 1, 0004000000033600)
 * Native Engine-Level 144 Hz Pure GPU Replay + Metronomic Present Ring
 *
 * Grezzo gzw engine architecture:
 *   - f_00417014(gs): GameState::Update() — runs ONCE per exact native 30 Hz tick.
 *   - f_00418B88(app, gs): RenderFrame() — runs ONCE per exact native 30 Hz tick!
 *       * ZERO 5x-speed text typing / cutscene / fade / HUD blink bugs.
 *       * ZERO 5x-speed lens flare / moon halo / grass / particle state corruption.
 *       * ZERO duplicate CPU scene traversal (~5x less CPU work!).
 *   - f_003FD27C(app, mask, wait_vsync): SwapAndWaitVSync()
 *       * At entry, RenderFrame() has just recorded the entire frame (Top L/R + Bottom 3D/HUD +
 *         DisplayTransfers into db[app->top_idx], dbR[app->topR_idx], dbBot[app->bot_idx])
 *         into pair->cl[pair->cur] (pair = app + 0x50).
 *       * We flush cur_cl and clear prev_cl via f_00310264(app + 0x50), bind the exact target
 *         displaybuffers that cur_cl transfers into, then replay cur_cl K times (K=5 @ 144 Hz,
 *         K=4 @ 120 Hz) via nngxStartCmdlist (0x00311954) + nngxWaitCmdlistDone (0x004884AC):
 *           - EngineInterp::cmdlist_begin() SLERP-interpolates every moving PICA200 0x2C1 float32
 *             matrix with the zero-alloc per-tick pre-decomposed fast patch cache (~0 misses).
 *           - picanative's subframe texture cache skips redundant 4x upscaling on sub >= 1.
 *           - Static bottom-screen DisplayTransfers skip redundant GPU readback/upload on sub >= 1.
 *           - Each sub-frame is published via nngxSwapbuffers (0x00415908) and enqueued into
 *             picanative's non-blocking metronomic GPU present-pacing ring (SVC 54 r0=2).
 *       * After the K sub-frames finish, we run exact original 3D-slider update, flip displaybuffer
 *         slots for the next tick, wait native 30 Hz VBlank (f_003101DC), update frame timing /
 *         fade counter, flip & bind the next cleared command list, and call f_0031BB84(app).
 */

static inline int oot_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = 0x003FD280u;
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
static inline int oot_call_arm(Context *ctx, uint32_t entry) { return oot_call_arm_inner(ctx, entry); }

/* Bind Top Left (0x400), Top Right (0x410), and Bottom (0x401) displaybuffers for the given slots */
static inline int oot_bind_displaybuffers(Context *ctx, uint32_t app,
                                          uint32_t top_idx, uint32_t topR_idx, uint32_t bot_idx) {
    const uint32_t top_db = mem_read32_in(FASTMEM(ctx), app + 0x0Cu + top_idx * 4u);
    const uint8_t  s75    = mem_read8_in(FASTMEM(ctx), app + 0x75u);
    const int8_t   s76    = (int8_t)mem_read8_in(FASTMEM(ctx), app + 0x76u);
    const uint32_t topR_db = (s75 != 0u && s76 <= 0)
        ? mem_read32_in(FASTMEM(ctx), app + 0x60u + topR_idx * 4u)
        : top_db;
    const uint32_t bot_db = mem_read32_in(FASTMEM(ctx), app + 0x14u + bot_idx * 4u);

    ctx->r[0] = 0x00000400u; /* NN_GX_DISPLAY0 */
    if (!oot_call_arm(ctx, 0x00311EE0u)) return 0;
    ctx->r[0] = top_db;
    if (!oot_call_arm(ctx, 0x00311C70u)) return 0;

    ctx->r[0] = 0x00000410u; /* NN_GX_DISPLAY0_EXT */
    if (!oot_call_arm(ctx, 0x00311EE0u)) return 0;
    ctx->r[0] = topR_db;
    if (!oot_call_arm(ctx, 0x00311C70u)) return 0;

    ctx->r[0] = 0x00000401u; /* NN_GX_DISPLAY1 */
    if (!oot_call_arm(ctx, 0x00311EE0u)) return 0;
    ctx->r[0] = bot_db;
    if (!oot_call_arm(ctx, 0x00311C70u)) return 0;

    return 1;
}

/* SwapAndWaitVSync(r0 = app, r1 = display_mask (0x402), r2 = wait_vsync (1)) */
RECOMP_OVERRIDE(0x003FD27C) {
    const uint32_t app = ctx->r[0];
    const uint32_t mask = ctx->r[1];
    const uint32_t wait_vsync = ctx->r[2];
    const uint32_t saved_lr = ctx->r[14];

    /* Query host: is CTRN_ENGINE_HZ enabled? (marks used_by_game) */
    ctx->r[12] = 50u;
    SVC(0x003FD27Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint8_t active = mem_read8_in(FASTMEM(ctx), app + 0x04u);
    if (!enabled || !active || mask != 0x00000402u || !wait_vsync) {
        ctx->r[0] = app;
        ctx->r[1] = mask;
        ctx->r[2] = wait_vsync;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x003FD27C));
        return;
    }

    const uint32_t pair = app + 0x50u;
    const uint32_t cur_top  = mem_read32_in(FASTMEM(ctx), app + 0x1Cu);
    const uint32_t cur_topR = mem_read32_in(FASTMEM(ctx), app + 0x68u);
    const uint32_t cur_bot  = mem_read32_in(FASTMEM(ctx), app + 0x20u);

    /* 1. Flush current command list, wait/clear previous command list, re-bind current command list */
    ctx->r[0] = pair;
    if (!oot_call_arm(ctx, 0x00310264u)) return;

    /* 2. Bind the exact displaybuffers that cur_cl's DisplayTransfer writes into */
    if (!oot_bind_displaybuffers(ctx, app, cur_top, cur_topR, cur_bot)) return;

    /* Ensure cur_cl is bound */
    const uint32_t cur_cl_idx = mem_read32_in(FASTMEM(ctx), pair + 0x00u);
    const uint32_t cur_cl_id  = mem_read32_in(FASTMEM(ctx), pair + 0x04u + cur_cl_idx * 4u);
    ctx->r[0] = cur_cl_id;
    if (!oot_call_arm(ctx, 0x003120D4u)) return;

    const uint32_t g_nngx      = mem_read32(ctx, 0x003119B0u);
    const uint32_t g_nngx_swap = mem_read32(ctx, 0x00415AA0u);
    const uint32_t cur_cl      = g_nngx ? mem_read32(ctx, g_nngx + 0x9Cu) : 0u;

    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    const uint32_t saved_30 = cur_cl ? mem_read32(ctx, cur_cl + 0x30u) : 0u;
    const uint32_t saved_34 = cur_cl ? mem_read32(ctx, cur_cl + 0x34u) : 0u;
    const uint8_t  saved_18 = g_nngx ? mem_read8(ctx, g_nngx + 0x18u) : 0u;

    const int has_reqs = cur_cl &&
        ((int32_t)saved_28 < (int32_t)saved_20) &&
        ((int32_t)saved_24 < (int32_t)saved_20);

    /* The bottom screen once a step, at the step's first image, as soon as it showed before (60 pictures a second at most; the game makes 30):
     * its requests are the ones after the top screen's transfer up to its own transfer (320 x 240), left out of the
     * list for the other images. The host shows the last bottom picture made (native 75). Nothing is left out when
     * the list is not laid out that way. */
    enum { OOT_REQS = 64, OOT_REQ_WORDS = 7 };
    uint32_t reqs[OOT_REQS * OOT_REQ_WORDS];
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    uint32_t bot_from = 0u, bot_to = 0u;
    if (has_reqs && req_arr && saved_20 <= OOT_REQS && !saved_24 && !saved_28) {
        int32_t prev = -1;
        for (uint32_t i = 0; i < saved_20 * OOT_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            if ((reqs[i * OOT_REQ_WORDS] & 0xFFu) != 3u) continue;
            if (reqs[i * OOT_REQ_WORDS + 3u] == 0x014000F0u) {
                if (prev >= 0) bot_from = (uint32_t)prev + 1u, bot_to = i + 1u;
                break;
            }
            prev = (int32_t)i;
        }
    }
    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x003FD27Cu, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    if (has_reqs) {
        /* Enable cmdlist_mode (r0=1) and get sub-frame count K (K=5 @ 144 Hz, K=4 @ 120 Hz) */
        ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
        ctx->r[12] = 51u;
        SVC(0x003FD27Cu, 0xF0u);
        const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

        /* 3. Replay cur_cl K times on GPU (0 duplicate CPU RenderFrame calls!) */
        for (uint32_t sub = 0; sub < sub_count; ++sub) {
            ctx->r[0] = sub;
            ctx->r[1] = sub_count;
            ctx->r[12] = 52u;
            SVC(0x003FD27Cu, 0xF0u);
            const uint32_t is_last = ctx->r[1];

            if (bot_to) { /* the list whole at the step's first image, then without the bottom screen's requests */
                uint32_t n = 0u;
                for (uint32_t i = 0; i < saved_20; ++i) {
                    if (sub && i >= bot_from && i < bot_to) continue;
                    for (uint32_t w = 0; w < OOT_REQ_WORDS; ++w)
                        mem_write32(ctx, req_arr + (n * OOT_REQ_WORDS + w) * 4u, reqs[i * OOT_REQ_WORDS + w]);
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

            int ok = oot_call_arm(ctx, 0x00311954u);     /* nngxStartCmdlist */
            if (ok) ok = oot_call_arm(ctx, 0x004884ACu); /* nngxWaitCmdlistDone */

            ctx->r[12] = 53u; /* subframe_end */
            SVC(0x003FD27Cu, 0xF0u);
            if (!ok) return;

            /* Publish rendered displaybuffers to GSP FramebufferInfo */
            const uint32_t swap0 = (!is_last && g_nngx_swap) ? mem_read32(ctx, g_nngx_swap + 0x14Cu) : 0u;
            const uint32_t swap1 = (!is_last && g_nngx_swap) ? mem_read32(ctx, g_nngx_swap + 0x150u) : 0u;
            ctx->r[0] = mask;
            if (!oot_call_arm(ctx, 0x00415908u)) return; /* nngxSwapbuffers(0x402) */
            if (!is_last && g_nngx_swap) {
                mem_write32(ctx, g_nngx_swap + 0x14Cu, swap0);
                mem_write32(ctx, g_nngx_swap + 0x150u, swap1);
            }

            /* The image is queued for its refresh, and the next one drawn when its time comes (the thread sleeps until then), as
             * Super Mario 3D Land's. Drawn all five at once at the start of the step and queued, their work piled up
             * on the GPU and the window, asked for a picture or handed one, waited behind it 13 to 40 ms with the
             * renderer kept: the game's next requests waited too (30 to 50 steps a 100 s over 1.25 times their time). */
            ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
            ctx->r[12] = 54u;
            SVC(0x003FD27Cu, 0xF0u);

            if (!is_last) {
                ctx->r[12] = 63u; /* the time left before the next image, or straight to the last one when late */
                SVC(0x003FD27Cu, 0xF0u);
                const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
                if (ctx->r[2] && sub + 1u < sub_count - 1u) {
                    sub = sub_count - 2u;
                } else if (sleep_lo || sleep_hi) {
                    ctx->r[0] = sleep_lo;
                    ctx->r[1] = sleep_hi;
                    SVC(0x003FD27Cu, 0x0Au); /* svcSleepThread: the other threads run meanwhile */
                }
            }
        }
        if (bot_to) { /* the list as the game left it */
            for (uint32_t i = 0; i < saved_20 * OOT_REQ_WORDS; ++i) mem_write32(ctx, req_arr + i * 4u, reqs[i]);
        }
    } else {
        /* Empty command list: run once & swap cleanly */
        if (!oot_call_arm(ctx, 0x00311954u)) return;
        if (!oot_call_arm(ctx, 0x004884ACu)) return;
        ctx->r[0] = mask;
        if (!oot_call_arm(ctx, 0x00415908u)) return;
    }

    /* 4. Exact original 3D slider state update (0x003FD298..0x003FD2CC) */
    {
        int8_t s76 = (int8_t)mem_read8_in(FASTMEM(ctx), app + 0x76u);
        if (s76 > 0) {
            mem_write8_in(FASTMEM(ctx), app + 0x76u, (uint8_t)(s76 - 1));
        }
        if (!oot_call_arm(ctx, 0x003102A0u)) return;
        const int8_t s75 = (int8_t)mem_read8_in(FASTMEM(ctx), app + 0x75u);
        if ((int32_t)ctx->r[0] != (int32_t)s75) {
            if (!oot_call_arm(ctx, 0x003102A0u)) return;
            mem_write8_in(FASTMEM(ctx), app + 0x75u, (uint8_t)ctx->r[0]);
            if (ctx->r[0] != 0u) {
                mem_write8_in(FASTMEM(ctx), app + 0x76u, 2u);
            }
        }
    }

    /* 5. Flip displaybuffer indices and bind the next frame's target buffers */
    const uint32_t next_top  = 1u - cur_top;
    const uint32_t next_topR = 1u - cur_topR;
    const uint32_t next_bot  = 1u - cur_bot;
    mem_write32_in(FASTMEM(ctx), app + 0x1Cu, next_top);
    mem_write32_in(FASTMEM(ctx), app + 0x68u, next_topR);
    mem_write32_in(FASTMEM(ctx), app + 0x20u, next_bot);
    if (!oot_bind_displaybuffers(ctx, app, next_top, next_topR, next_bot)) return;

    /* 6. Native 30 Hz VBlank wait + timing/fade bookkeeping (0x003FD394..0x003FD3FC) */
    {
        const uint32_t vbl_obj = mem_read32(ctx, 0x003FD41Cu);
        for (;;) {
            /* about to wait for the refresh: the host may send the one it held back for the step's last image
             * (r0: the refreshes the game counted since its last step, of the 2 a step takes) */
            const int32_t due = (int32_t)mem_read32_in(FASTMEM(ctx), app + 0x8Cu);
            const int32_t now = (int32_t)mem_read32_in(FASTMEM(ctx), vbl_obj + 0x08u);
            ctx->r[0] = now - (due - 2) > 0 ? (uint32_t)(now - (due - 2)) : 0u;
            ctx->r[1] = 2u;
            ctx->r[12] = 74u;
            SVC(0x003FD27Cu, 0xF0u);
            ctx->r[0] = mask;
            if (!oot_call_arm(ctx, 0x003101DCu)) return; /* WaitVBlank */
            const int32_t target_vbl = (int32_t)mem_read32_in(FASTMEM(ctx), app + 0x8Cu);
            const int32_t cur_vbl    = (int32_t)mem_read32_in(FASTMEM(ctx), vbl_obj + 0x08u);
            if (!(target_vbl > cur_vbl)) break;
        }

        uint32_t r0 = mem_read32_in(FASTMEM(ctx), app + 0x88u);
        uint32_t r1 = mem_read32_in(FASTMEM(ctx), app + 0x8Cu);
        uint32_t r2 = mem_read32_in(FASTMEM(ctx), vbl_obj + 0x08u);
        r0 = r0 + (r2 - r1 + 2u);
        mem_write32_in(FASTMEM(ctx), app + 0x88u, r0);
        const int32_t cap = (int32_t)mem_read32_in(FASTMEM(ctx), app + 0x84u);
        if ((int32_t)r0 > cap) {
            r0 = (uint32_t)cap;
        }
        mem_write32_in(FASTMEM(ctx), app + 0x88u, r0);

        uint8_t fade = mem_read8_in(FASTMEM(ctx), app + 0x05u);
        if (fade != 0u) {
            fade = (uint8_t)(fade - 1u);
            mem_write8_in(FASTMEM(ctx), app + 0x05u, fade);
            if (fade == 0u) {
                ctx->r[0] = 0u;
                if (!oot_call_arm(ctx, 0x00401924u)) return;
            }
        }
    }

    /* 7. Flip command-list pair & bind the OTHER (already-cleared) cmdlist for next RenderFrame */
    {
        const uint32_t last_cur_ptr = mem_read32(ctx, 0x0040C6BCu);
        if (last_cur_ptr) {
            mem_write32(ctx, last_cur_ptr, cur_cl_idx);
        }
        const uint32_t next_cl_idx = 1u - cur_cl_idx;
        mem_write32_in(FASTMEM(ctx), pair + 0x00u, next_cl_idx);
        ctx->r[0] = mem_read32_in(FASTMEM(ctx), pair + 0x04u + next_cl_idx * 4u);
        if (!oot_call_arm(ctx, 0x003120D4u)) return; /* BindCmdlist(next) */
    }

    /* 8. Original tail-call f_0031BB84(app) */
    ctx->r[0] = app;
    if (!oot_call_arm(ctx, 0x0031BB84u)) return;

    RETURN_TO(saved_lr);
}

/* Legacy hooks kept as direct pass-throughs so incremental module rebuild needs 0 re-translation */
RECOMP_OVERRIDE(0x00418B88) { CALL(RECOMP_ORIGINAL(0x00418B88)); }
RECOMP_OVERRIDE(0x00415908) { CALL(RECOMP_ORIGINAL(0x00415908)); }
RECOMP_OVERRIDE(0x00307C94) { CALL(RECOMP_ORIGINAL(0x00307C94)); }
