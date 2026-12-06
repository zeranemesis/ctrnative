#include "overrides.h"

/*
 * New Super Mario Bros. 2 (EUR, 000400000007AF00) — the game draws every image itself (Super Mario 3D Land's way)
 *
 * The game's framework is a class of its own over sead::GameFrameworkCtr (virtual table 0x00598128; the base's, at
 * 0x005D1488, is not the one used). Its procFrame_ (0x0013A364), decompiled, is:
 *   lockGfx; bind list[cur]; procCalc_ (vt+0x68) x [fw+0x68]; procDraw_ (vt+0x64 = 0x00106700); nngxFlush3DCommand;
 *   waitDrawDone_ (vt+0x74 = 0x0013A4F4: waits list[1-cur], the image before, clears it, binds the display buffers
 *   (fb+2)%3 it was transferred to); unlockGfx; waitForDisplay_ (vt+0x78 = 0x00468EBC: counts the refreshes, swaps);
 *   lockGfx; bind list[cur]; nngxStartCmdlist; cur = 1-cur; fb = (fb+1)%3; unlockGfx
 * Here procCalc_ (the game, at its 60 steps a second) runs once, and all that follows runs once per image shown: the
 * game's own draw walks its scene again each time, the host placing the camera and each matrix the game sends (by the
 * address the game reads it from) where it is at the image's time.
 * Before (bench-ref/000400000007AF00.c.avant-redessin): the finished command list replayed with its matrices paired by
 * rank, which mixed objects up (blocks flickering).
 */

static inline int nsmb2_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = 0x0013A368u;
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
        /* the translated code came all the way back for the host to carry on from r15 (calls nested too deep while a
         * course loads, say): carried on here. Returning to the game's loop instead, it ran the rest outside this
         * override and came back to the sentinel, which is no code: the game stopped on about half the courses. */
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
static inline int nsmb2_call_arm(Context *ctx, uint32_t entry) { return nsmb2_call_arm_inner(ctx, entry); }

static inline int nsmb2_virtual(Context *ctx, uint32_t fw, uint32_t slot) {
    ctx->r[0] = fw;
    return nsmb2_call_arm(ctx, mem_read32_in(FASTMEM(ctx), mem_read32_in(FASTMEM(ctx), fw) + slot));
}

static inline int nsmb2_lock(Context *ctx, uint32_t entry) {
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), 0x005F2CB8u);
    return nsmb2_call_arm(ctx, entry);
}

static inline int nsmb2_bind_cur(Context *ctx, uint32_t fw) {
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), fw + 0x120u + mem_read32_in(FASTMEM(ctx), fw + 0x140u) * 4u);
    return nsmb2_call_arm(ctx, 0x0010A740u); /* nngxBindCmdlist */
}

#define NSMB2_LOCK_GFX 0x0047A474u
#define NSMB2_UNLOCK_GFX 0x0047A4D8u
#define NSMB2_CURSOR 0x005F1DC0u /* where nngx keeps the next command's place */
#define NSMB2_SCENE 0x005E6318u /* the 3D scene singleton: +0x18 and +0x1c, two objects (a, b) */

/* The step binds two pointers (a+0xC, b+0x1C: this frame's parameter blocks); the 3D pass of the draw (0x00137DFC) is
 * made only while both are set (0x00137E98..0x00137EA8: it records the scene's list and adds the jump to it), and the
 * bottom screen's draw (0x00137B84, at its end) clears them. Nothing binds them again between two images of a step
 * (the map, a 30 Hz scene: the step runs twice, one draw), so the image after the first had no 3D scene. */
static inline void nsmb2_scene_slots(Context *ctx, uint32_t *a, uint32_t *b) {
    const uint32_t scene = mem_read32_in(FASTMEM(ctx), NSMB2_SCENE);
    const uint32_t oa = scene ? mem_read32_in(FASTMEM(ctx), scene + 0x18u) : 0u;
    const uint32_t ob = scene ? mem_read32_in(FASTMEM(ctx), scene + 0x1Cu) : 0u;
    *a = oa ? oa + 0xCu : 0u;
    *b = ob ? ob + 0x1Cu : 0u;
}

/* procFrame_(r0 = this) */
RECOMP_OVERRIDE(0x0013A364) {
    const uint32_t fw = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];
    const uint32_t boot_cnt = mem_read32_in(FASTMEM(ctx), fw + 0x144u);

    ctx->r[12] = 50u; /* is the engine mode on? */
    SVC(0x0013A364u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    /* booting, or the mode off: the game's own procFrame_ */
    if (!enabled || boot_cnt <= 2u) {
        ctx->r[0] = fw;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0013A364));
        return;
    }

    if (!nsmb2_lock(ctx, NSMB2_LOCK_GFX)) return;
    if (!nsmb2_bind_cur(ctx, fw)) return;
    /* what the step itself writes into the command list is kept, for each image */
    const uint32_t calc_from = mem_read32_in(FASTMEM(ctx), NSMB2_CURSOR);
    ctx->r[0] = 1u;
    ctx->r[12] = 72u;
    SVC(0x0013A364u, 0xF0u);
    for (uint32_t i = 0; i < mem_read32_in(FASTMEM(ctx), fw + 0x68u); ++i)
        if (!nsmb2_virtual(ctx, fw, 0x68u)) return; /* procCalc_(): one step of the game */
    ctx->r[0] = 0u;
    ctx->r[1] = calc_from;
    ctx->r[2] = mem_read32_in(FASTMEM(ctx), NSMB2_CURSOR);
    ctx->r[12] = 72u;
    SVC(0x0013A364u, 0xF0u);

    ctx->r[0] = 2u; /* 2: the camera placed in what is sent only, one image per refresh of the display */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x0013A364u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    const uint32_t g_nngx_swap = mem_read32(ctx, 0x00541520u);

    uint32_t bound_a = 0, bound_b = 0; /* the step's two values, put back before each image after the first */
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        if (sub > 0) {
            if (!nsmb2_lock(ctx, NSMB2_LOCK_GFX)) return;
            if (!nsmb2_bind_cur(ctx, fw)) return;
            ctx->r[0] = NSMB2_CURSOR; /* the step's own commands, at the head of this image's list too */
            ctx->r[12] = 73u;
            SVC(0x0013A364u, 0xF0u);
        }

        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0013A364u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        /* procDraw_() (0x00106700): the game draws this image, its three pictures (left eye, right eye, bottom
         * screen). All three each time: each scene's draw empties the list of what the step entered for it, and a
         * scene left out (the bottom screen between two steps, the right eye with the 3D slider at 0) had the next
         * step enter the same objects again, the list closed on itself and the game's thread never left it
         * (0x0047C520, from 0x00255458). */
        uint32_t slot_a, slot_b;
        nsmb2_scene_slots(ctx, &slot_a, &slot_b);
        if (sub == 0) {
            bound_a = slot_a ? mem_read32_in(FASTMEM(ctx), slot_a) : 0u;
            bound_b = slot_b ? mem_read32_in(FASTMEM(ctx), slot_b) : 0u;
        } else {
            if (slot_a && bound_a && !mem_read32_in(FASTMEM(ctx), slot_a)) mem_write32_in(FASTMEM(ctx), slot_a, bound_a);
            if (slot_b && bound_b && !mem_read32_in(FASTMEM(ctx), slot_b)) mem_write32_in(FASTMEM(ctx), slot_b, bound_b);
        }
        if (!nsmb2_virtual(ctx, fw, 0x64u)) return;

        ctx->r[12] = 53u;
        SVC(0x0013A364u, 0xF0u);

        /* This image is sent to the GPU now, then waited for, swapped in and shown: the game's own order sends it
         * after the wait for the display and shows it one frame later (waitDrawDone_ at the next frame). */
        if (!nsmb2_call_arm(ctx, 0x0011BF64u)) return;
        const uint32_t flush_arg = ctx->r[0];
        if (!nsmb2_call_arm(ctx, 0x0011A82Cu)) return;
        ctx->r[1] = flush_arg;
        if (!nsmb2_call_arm(ctx, 0x005415BCu)) return; /* nngxFlush3DCommand */
        if (!nsmb2_call_arm(ctx, 0x00541108u)) return; /* nngxStartCmdlist: this image is drawn */
        mem_write32_in(FASTMEM(ctx), fw + 0x140u, 1u - mem_read32_in(FASTMEM(ctx), fw + 0x140u));
        if (!nsmb2_bind_cur(ctx, fw)) return;
        mem_write32_in(FASTMEM(ctx), fw + 0x11Cu, (mem_read32_in(FASTMEM(ctx), fw + 0x11Cu) + 1u) % 3u);
        if (!nsmb2_virtual(ctx, fw, 0x74u)) return; /* waitDrawDone_(): this image finished, its display buffers bound */

        /* swapped in; between two steps nngx's own count of the swaps is left as it was (waitForDisplay_ counts
         * the refreshes of a step from it) */
        const uint32_t swap0 = (!is_last && g_nngx_swap) ? mem_read32(ctx, g_nngx_swap + 0x14Cu) : 0u;
        const uint32_t swap1 = (!is_last && g_nngx_swap) ? mem_read32(ctx, g_nngx_swap + 0x150u) : 0u;
        ctx->r[0] = 0x00000402u;
        if (!nsmb2_call_arm(ctx, 0x00541390u)) return; /* nngxSwapBuffers(both) */
        if (!is_last && g_nngx_swap) {
            mem_write32(ctx, g_nngx_swap + 0x14Cu, swap0);
            mem_write32(ctx, g_nngx_swap + 0x150u, swap1);
        }
        if (!nsmb2_lock(ctx, NSMB2_UNLOCK_GFX)) return;

        ctx->r[0] = 5u; /* 5: into the host's queue, shown from there at the display's own even pace */
        ctx->r[12] = 54u; /* show the image just swapped in */
        SVC(0x0013A364u, 0xF0u);

        if (is_last) {
            /* the game's own wait for the display: its 60 steps a second, as on the console */
            mem_write8_in(FASTMEM(ctx), fw + 0x150u, 0u);
            ctx->r[0] = fw + 0xA0u;
            ctx->r[1] = fw + 0xA8u;
            if (!nsmb2_call_arm(ctx, 0x004B2850u)) return; /* the time now, into fw+0xA0 */
            ctx->r[0] = fw + 0xA8u;
            if (!nsmb2_call_arm(ctx, 0x0047A994u)) return;
            if (!nsmb2_virtual(ctx, fw, 0x78u)) return; /* waitForDisplay_() */
            mem_write8_in(FASTMEM(ctx), fw + 0x150u, 1u);
        } else {
            /* no wait between images (the queue paces them): only, when late, straight to the step's last */
            ctx->r[12] = 63u;
            SVC(0x0013A364u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }

    RETURN_TO(saved_lr);
}

/* The true 120 Hz logic (unfinished work, paused) is kept beside this file, in 000400000007AF00.true120.inc: the
 * module's build takes every RECOMP_OVERRIDE it reads here, and its hooks sit on every actor's execute. */
