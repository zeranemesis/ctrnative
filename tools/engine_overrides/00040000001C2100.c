#include "overrides.h"

/*
 * Kirby Battle Royale (EUR, 00040000001C2100) — Native Engine-Level 144 Hz Decoupled Rendering
 *
 * HAL Laboratory Mint/G3D main loop (f_001038F0):
 *   - f_00103664(app, scene): RenderFrame() — starts cmdlist (f_001071D4), renders Top & Bottom displays
 *     via scene->vtable[+0x14], flips display buffers, and ends render pass.
 *   - f_00107228(gfx): submits cmdlist (nngxSplitDrawCmdlist 0x001617C0), waits GPU done (0x00162CD0),
 *     and clears cmdlist (0x0011C0B8 + 0x0011AEBC).
 *   - f_00208B0C(sync): calls nngxSwapbuffers(0x402) (f_00106AE8) and marks frame presented.
 *   - scene->vtable[+0x0C] & [+0x10]: game logic update — stays locked at exact native cadence (f_00208B28 + f_00208A94).
 *   - All PICA200 float32 VSH 3x4 / 4x4 / bone-palette transforms are SLERP-interpolated directly in
 *     Gsp::run_ring() via cmdlist_mode (tick_start(1)).
 */

static uint32_t g_br_reenter = 0u;
static uint32_t g_br_need_finish = 0u;

static inline int br_call_arm_inner(Context *ctx, uint32_t entry, uint32_t sentinel) {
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
static inline int br_call_arm(Context *ctx, uint32_t entry, uint32_t sentinel) { return br_call_arm_inner(ctx, entry, sentinel); }

/* RenderFrame(r0 = app, r1 = scene) at 0x00103664 */
RECOMP_OVERRIDE(0x00103664) {
    if (g_br_reenter) {
        CALL(RECOMP_ORIGINAL(0x00103664));
        return;
    }

    const uint32_t app = ctx->r[0];
    const uint32_t scene = ctx->r[1];
    const uint32_t saved_lr = ctx->r[14];

    if (g_br_need_finish) {
        g_br_need_finish = 0u;
        ctx->r[12] = 53u;
        SVC(0x00103664u, 0xF0u);
    }

    /* Query host: is high-FPS engine interpolation enabled? (marks used_by_game) */
    ctx->r[12] = 50u;
    SVC(0x00103664u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    /* Check frame-sync draw-enable byte (f_00208A8C(app + 4) == *(int8_t*)(app + 0x15)) */
    const uint8_t draw_en = mem_read8_in(FASTMEM(ctx), app + 0x15u);

    if (!enabled || !draw_en) {
        ctx->r[0] = app;
        ctx->r[1] = scene;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00103664));
        return;
    }

    /* Resolve gfx manager: gfx = f_00108B40(f_00100E3C(*(uint32_t*)app)) */
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), app);
    if (!br_call_arm(ctx, 0x00100E3Cu, 0x00103668u)) return;
    if (!br_call_arm(ctx, 0x00108B40u, 0x00103668u)) return;
    const uint32_t gfx = ctx->r[0];

    /* Notify host that logic tick finished -> enable cmdlist_mode (r0=1) and get sub-frame count K */
    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display: 4 or 5 a step at 144, not 5 always (150 a second made for 144 shown held the game 4 % slow and left gaps) */
    ctx->r[12] = 51u;
    SVC(0x00103664u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00103664u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        /* Preserve display-skip flags (gfx + 0xD3..0xD5) across intermediate sub-frames */
        const uint8_t skip0 = !is_last ? mem_read8_in(FASTMEM(ctx), gfx + 0xD3u) : 0u;
        const uint8_t skip1 = !is_last ? mem_read8_in(FASTMEM(ctx), gfx + 0xD4u) : 0u;
        const uint8_t skip2 = !is_last ? mem_read8_in(FASTMEM(ctx), gfx + 0xD5u) : 0u;

        g_br_reenter = 1u;
        ctx->r[0] = app;
        ctx->r[1] = scene;
        const int ok = br_call_arm(ctx, 0x00103664u, 0x00103668u);
        g_br_reenter = 0u;
        if (!ok) return;

        if (!is_last) {
            /* Submit cmdlist (cmdlist_begin patches matrices at alpha), wait GPU done, clear cmdlist */
            ctx->r[0] = gfx;
            if (!br_call_arm(ctx, 0x00107228u, 0x00103668u)) return;

            /* Publish newly rendered display buffers via nngxSwapbuffers(NN_GX_DISPLAY_BOTH) */
            ctx->r[0] = 0x00000402u;
            if (!br_call_arm(ctx, 0x00106AE8u, 0x00103668u)) return;

            /* Present sub-frame immediately (Mailbox) */
            ctx->r[0] = 1u;
            ctx->r[12] = 54u;
            SVC(0x00103664u, 0xF0u);

            /* Restore display-skip flags for next sub-frame */
            mem_write8_in(FASTMEM(ctx), gfx + 0xD3u, skip0);
            mem_write8_in(FASTMEM(ctx), gfx + 0xD4u, skip1);
            mem_write8_in(FASTMEM(ctx), gfx + 0xD5u, skip2);

            /* End intermediate sub-frame */
            ctx->r[12] = 53u;
            SVC(0x00103664u, 0xF0u);

            /* Pace next sub-frame cleanly without double-counting GPU time */
            ctx->r[12] = 63u;
            SVC(0x00103664u, 0xF0u);
            const uint32_t sleep_lo = ctx->r[0];
            const uint32_t sleep_hi = ctx->r[1];
            const uint32_t skip_to_last = ctx->r[2];
            if (skip_to_last && sub + 1u < sub_count - 1u) {
                sub = sub_count - 2u;
            } else if (sleep_lo || sleep_hi) {
                ctx->r[0] = sleep_lo;
                ctx->r[1] = sleep_hi;
                SVC(0x00103664u, 0x0Au); /* svcSleepThread */
            }
        } else {
            /* Final sub-frame (alpha = 1.0): let f_001038F0 run f_00107228 + f_00208B0C naturally */
            g_br_need_finish = 1u;
        }
    }

    RETURN_TO(saved_lr);
}

/* SwapBuffers wrapper at 0x00208B0C (called in f_001038F0 right after f_00107228 on the final sub-frame) */
RECOMP_OVERRIDE(0x00208B0C) {
    CALL(RECOMP_ORIGINAL(0x00208B0C));
    if (g_br_need_finish) {
        const uint32_t ret_pc = ctx->r[15] | (ctx->thumb ? 1u : 0u);
        const uint32_t ret_r0 = ctx->r[0];
        g_br_need_finish = 0u;

        ctx->r[0] = 1u; /* immediate present */
        ctx->r[12] = 54u;
        SVC(0x00208B0Cu, 0xF0u);

        ctx->r[12] = 53u; /* subframe_end (sets in_frame_ = false) */
        SVC(0x00208B0Cu, 0xF0u);

        ctx->r[0] = ret_r0;
        RETURN_TO(ret_pc);
    }
}
