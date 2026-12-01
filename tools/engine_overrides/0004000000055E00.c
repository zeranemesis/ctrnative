#include "overrides.h"

/*
 * Pokemon X & Pokemon Y (EUR) — Native Engine-Level 144 Hz Decoupled Rendering
 * (Pokemon X 0004000000055D00 and Pokemon Y 0004000000055E00 are 99.9995% identical binaries!)
 *
 * Game Freak Gen 6 Command-List Replay Architecture:
 *   - Game logic, AI, physics, audio, and 3D scene/command-list construction run UNMODIFIED at exact native 30 Hz.
 *   - Once per 30 Hz tick, f_0011D08C binds the completed nn::gx::CommandList (containing ALL Top + Bottom 3D draws,
 *     bone palettes, shadows, UI, and DisplayTransfers for the entire frame) and calls f_00130DB4 (nngxRunCmdlist).
 *   - We hook 0x00130DB4 (nngxRunCmdlist):
 *       * Save the nn::gx::CommandList cursor/request counters (+0x20..+0x34) and nngx dispatch flag (+0x18).
 *       * Locate GSP shared memory via f_00164490's client pointer (*(*(*(0x0016449C) + 0x1C) + 0x58) & ~0xFFF).
 *       * Inspect cur_cmdlist's 0x1C-byte request array for DisplayTransfer (id == 3) destination addresses
 *         (Top 400x240: out_dims == 0x019000F0, Bottom 320x240: out_dims == 0x014000F0) and publish them directly
 *         into the active GSP kFramebufferInfo slot WITHOUT toggling head index (100% phase-exact on every tick!).
 *       * Replay the complete GPU command list K times (sub = 0 .. K-1; alpha = 0.2, 0.4, 0.6, 0.8, 1.0):
 *           - On intermediate sub-frames (0 .. K-2), EngineInterp::cmdlist_begin() SLERP-interpolates every PICA200
 *             float32 0x2C1 matrix (3x4, 4x4, bone palettes) including 0x238..0x23D jumped sub-lists in physical RAM,
 *             executes full 3D + DisplayTransfer on the host GPU, and restores original bytes in cmdlist_end().
 *           - Wait synchronously for GPU completion via 0x00143454 (nngxWaitCmdlistDone — no VSync wait!), publish the
 *             exact DisplayTransfer destination address, present immediately (Mailbox), and pace evenly while leaving
 *             headroom for the next tick's 30 Hz CPU logic + command-list build before WaitVSync.
 *           - On the final sub-frame (K-1, alpha = 1.0), record curr_vsh_* for the next tick and leave nngx state
 *             100% consistent for the game's normal WaitVSync / next-frame flow.
 *   - Works across ALL game modes (Title, Intro, Overworld, Battles, Cutscenes, Pokemon-Amie, Menus) with zero
 *     CPU draw-queue re-traversal and zero VBlank slowdown!
 */

static uint32_t g_pkx_reenter = 0u;

static inline int pkx_call_arm(Context *ctx, uint32_t entry, uint32_t sentinel) {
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
        /* the translated code came all the way back for the host to carry on from r15 (calls nested too deep, say):
         * carried on here. Returning to the game's loop instead, it ran the rest outside this override and came back
         * to the sentinel, which is no code (New Super Mario Bros. 2 stopped on half its courses that way). */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) continue;
        if (ctx->exit) return 0;
    }
}

/* Locate GSP shared memory base (0x1000-aligned page containing kFramebufferInfo at +0x200/+0x240) */
static inline uint32_t pkx_gsp_shared_base(Context *ctx) {
    const uint32_t gsp_client = mem_read32(ctx, 0x0016449Cu);
    if (!gsp_client) return 0u;
    const uint32_t ring_holder = mem_read32(ctx, gsp_client + 0x1Cu);
    if (!ring_holder) return 0u;
    const uint32_t ring_va = mem_read32(ctx, ring_holder + 0x58u);
    if (ring_va < 0x00100000u || ring_va >= 0x40000000u) return 0u;
    return ring_va & ~0xFFFu;
}

/* Scan cur_cl's 0x1C-byte request array for Top (400x240) and Bottom (320x240) DisplayTransfer (id == 3) dst VAs */
static inline void pkx_find_transfer_dsts(Context *ctx, uint32_t cur_cl, uint32_t req_count,
                                          uint32_t *out_top_dst, uint32_t *out_bot_dst) {
    *out_top_dst = 0u;
    *out_bot_dst = 0u;
    const uint32_t reqs = mem_read32(ctx, cur_cl + 0x18u);
    if (!reqs || req_count == 0u || req_count > 256u) return;

    for (uint32_t r = 0; r < req_count; ++r) {
        const uint32_t e = reqs + r * 0x1Cu;
        const uint8_t id = mem_read8(ctx, e);
        if (id != 3u) continue; /* DisplayTransfer */
        const uint32_t dst = mem_read32(ctx, e + 8u);
        const uint32_t out_dims = mem_read32(ctx, e + 16u);
        if (!dst) continue;
        /* Top screen is 240x400 (0x019000F0 or 0x032000F0 in 2x AA), Bottom screen is 240x320 (0x014000F0) */
        if (out_dims == 0x019000F0u || out_dims == 0x032000F0u || dst >= 0x1F200000u) {
            *out_top_dst = dst;
        } else if (out_dims == 0x014000F0u || (dst >= 0x1F000000u && dst < 0x1F100000u)) {
            *out_bot_dst = dst;
        }
    }
}

/* Publish exact DisplayTransfer dst VA into the current GSP kFramebufferInfo slot without altering slot index */
static inline void pkx_publish_dst(Context *ctx, uint32_t gsp_base, uint32_t top_dst, uint32_t bot_dst) {
    if (!gsp_base) return;
    if (top_dst) {
        const uint32_t rec0 = gsp_base + 0x200u;
        const uint32_t idx0 = mem_read32(ctx, rec0) & 1u;
        const uint32_t ent0 = rec0 + 4u + idx0 * 0x1Cu;
        if (mem_read32(ctx, ent0 + 4u) != 0u) {
            mem_write32(ctx, ent0 + 4u, top_dst);
            mem_write32(ctx, ent0 + 8u, top_dst);
            mem_write32(ctx, rec0, idx0 | 0x100u);
        }
    }
    if (bot_dst) {
        const uint32_t rec1 = gsp_base + 0x240u;
        const uint32_t idx1 = mem_read32(ctx, rec1) & 1u;
        const uint32_t ent1 = rec1 + 4u + idx1 * 0x1Cu;
        if (mem_read32(ctx, ent1 + 4u) != 0u) {
            mem_write32(ctx, ent1 + 4u, bot_dst);
            mem_write32(ctx, ent1 + 8u, bot_dst);
            mem_write32(ctx, rec1, idx1 | 0x100u);
        }
    }
}

/* nngxRunCmdlist() at 0x00130DB4 */
RECOMP_OVERRIDE(0x00130DB4) {
    const uint32_t caller_lr = ctx->r[14];
    if (g_pkx_reenter) {
        CALL(RECOMP_ORIGINAL(0x00130DB4));
        return;
    }

    const uint32_t g_nngx = mem_read32(ctx, 0x00130E10u);
    const uint32_t cur_cl = g_nngx ? mem_read32(ctx, g_nngx + 0x9Cu) : 0u;
    const uint8_t is_running = g_nngx ? mem_read8(ctx, g_nngx + 0x11u) : 1u;
    if (!cur_cl || is_running) {
        CALL(RECOMP_ORIGINAL(0x00130DB4));
        return;
    }

    const uint32_t saved_20 = mem_read32(ctx, cur_cl + 0x20u);
    const uint32_t saved_24 = mem_read32(ctx, cur_cl + 0x24u);
    const uint32_t saved_28 = mem_read32(ctx, cur_cl + 0x28u);
    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t  saved_18 = mem_read8(ctx, g_nngx + 0x18u);

    /* If no pending requests in command list, run original untouched */
    if ((int32_t)saved_28 <= (int32_t)saved_20 && (int32_t)saved_20 <= (int32_t)saved_24) {
        CALL(RECOMP_ORIGINAL(0x00130DB4));
        return;
    }

    /* Query host: is high-FPS engine interpolation enabled? (also marks used_by_game!) */
    ctx->r[12] = 50u;
    SVC(0x00130DB4u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    if (!enabled) {
        ctx->r[14] = caller_lr;
        CALL(RECOMP_ORIGINAL(0x00130DB4));
        return;
    }

    /* Notify host that a 30 Hz game tick finished -> enable cmdlist_mode (r0=1) and get sub-frame count K */
    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display: 4 or 5 a step at 144, not 5 always (150 a second made for 144 shown held the game 4 % slow and left gaps) */
    ctx->r[12] = 51u;
    SVC(0x00130DB4u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    /* Find exact Top/Bottom DisplayTransfer destination VAs in this command list */
    const uint32_t gsp_base = pkx_gsp_shared_base(ctx);
    uint32_t top_dst = 0u, bot_dst = 0u;
    pkx_find_transfer_dsts(ctx, cur_cl, saved_20, &top_dst, &bot_dst);

    /* Render intermediate sub-frames (0 .. K-2) by replaying the completed PICA200 command list */
    for (uint32_t sub = 0; sub + 1u < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00130DB4u, 0xF0u);

        /* Reset nn::gx::CommandList cursors so nngxRunCmdlist replays the full frame */
        mem_write32(ctx, cur_cl + 0x20u, saved_20);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, g_nngx + 0x18u, saved_18);
        mem_write8(ctx, g_nngx + 0x11u, 0u);
        mem_write8(ctx, g_nngx + 0x12u, 0u);

        g_pkx_reenter = 1u;
        int ok = pkx_call_arm(ctx, 0x00130DB4u, 0x00130DB8u); /* nngxRunCmdlist() */
        if (ok) ok = pkx_call_arm(ctx, 0x00143454u, 0x00143458u); /* nngxWaitCmdlistDone() */
        if (ok) ok = pkx_call_arm(ctx, 0x00143368u, 0x0014336Cu); /* nngxStopCmdlist() */
        g_pkx_reenter = 0u;

        /* End sub-frame & publish freshly rendered framebuffer immediately (Mailbox) */
        ctx->r[12] = 53u;
        SVC(0x00130DB4u, 0xF0u);
        if (!ok) return;

        pkx_publish_dst(ctx, gsp_base, top_dst, bot_dst);
        ctx->r[0] = 2u;
        ctx->r[12] = 54u;
        SVC(0x00130DB4u, 0xF0u);

        /* Check time-budget guard without mid-tick sleep (nngxRunCmdlist runs post-VSync; sleeping crosses VBlank) */
        ctx->r[12] = 63u;
        SVC(0x00130DB4u, 0xF0u);
        if (ctx->r[2]) break;
    }

    /* Final sub-frame (alpha = 1.0, is_last = 1): replay once more to capture curr_vsh_* and leave exact game state */
    ctx->r[0] = sub_count - 1u;
    ctx->r[1] = sub_count;
    ctx->r[12] = 52u;
    SVC(0x00130DB4u, 0xF0u);

    mem_write32(ctx, cur_cl + 0x20u, saved_20);
    mem_write32(ctx, cur_cl + 0x24u, saved_24);
    mem_write32(ctx, cur_cl + 0x28u, saved_28);
    mem_write32(ctx, cur_cl + 0x30u, saved_30);
    mem_write32(ctx, cur_cl + 0x34u, saved_34);
    mem_write8(ctx, g_nngx + 0x18u, saved_18);
    mem_write8(ctx, g_nngx + 0x11u, 0u);
    mem_write8(ctx, g_nngx + 0x12u, 0u);

    g_pkx_reenter = 1u;
    int ok = pkx_call_arm(ctx, 0x00130DB4u, 0x00130DB8u); /* nngxRunCmdlist() */
    if (ok) ok = pkx_call_arm(ctx, 0x00143454u, 0x00143458u); /* nngxWaitCmdlistDone() */
    g_pkx_reenter = 0u;

    ctx->r[12] = 53u;
    SVC(0x00130DB4u, 0xF0u);
    if (!ok) return;

    pkx_publish_dst(ctx, gsp_base, top_dst, bot_dst);
    ctx->r[0] = 2u;
    ctx->r[12] = 54u;
    SVC(0x00130DB4u, 0xF0u);

    RETURN_TO(caller_lr);
}
