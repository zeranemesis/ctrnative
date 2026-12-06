#include "overrides.h"

/*
 * Super Mario 3D Land (EUR Rev 2) — Native Engine-Level 144 Hz Decoupled Rendering Override
 *
 * Hooks sead::GameFrameworkCtr::procFrame_ (0x001CEB18) so that:
 *   - procCalc_ (game physics, input, AI, audio, animations) runs at exact native 30 Hz.
 *   - procDraw_ (Top Left, Top Right, Bottom) runs K times per logic tick (e.g. 5x for 144 Hz)
 *     with exact guest-pointer keyed interpolation of Cameras, Models, Skeleton bones,
 *     Fragment Lights, and GPU Particles (Mario's dust, sparkles, water splashes).
 */

/* Helper: invoke a guest ARM function cleanly, handling EXIT_BUDGET via SVC 0xFF without unwinding C stack. */
/* The bottom screen is drawn at each step's last image only (its picture changes with the game's step, 30 times a
 * second; drawn again for each image between two steps it was the same picture, a share of every image's work on
 * the game's thread, the rendering thread and the GPU). Set while procDraw_ runs for an image that is not the
 * step's last: the bottom screen's clear, scene and transfer return at once (the overrides at the end). The host
 * shows the last bottom picture made, whatever buffer the game swaps to (native 75). */
static uint32_t sm3dl_bottom_skipped;

static inline int sm3dl_call_arm(Context *ctx, uint32_t entry) {
    const uint32_t sentinel = 0x001CEB1Cu;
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

/* sead::GameFrameworkCtr::procFrame_(r0 = this) */
RECOMP_OVERRIDE(0x001CEB18) {
    const uint32_t fw = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];
    const uint32_t boot_cnt = mem_read32_in(FASTMEM(ctx), fw + 0x114u);

    /* Query host: is CTRN_ENGINE_HZ enabled? */
    ctx->r[12] = 50u;
    SVC(0x001CEB18u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    /* During boot (first 3 frames) or when disabled, run original procFrame_ verbatim. */
    if (!enabled || boot_cnt <= 2u) {
        ctx->r[0] = fw;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x001CEB18));
        return;
    }

    const uint32_t gfx_lock_ptr = 0x003E26CCu;

    /* 1. Lock GFX, bind current command list, run procCalc_() ONCE at exact 30 Hz! */
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), gfx_lock_ptr);
    if (!sm3dl_call_arm(ctx, 0x0028EED4u)) return; /* lockGfx */

    {
        const uint32_t cur = mem_read32_in(FASTMEM(ctx), fw + 0x110u);
        ctx->r[0] = mem_read32_in(FASTMEM(ctx), fw + 0xE4u + cur * 4u);
        if (!sm3dl_call_arm(ctx, 0x0028F6F0u)) return; /* BindCmdList(cur) */
    }

    {
        const uint32_t vt = mem_read32_in(FASTMEM(ctx), fw);
        const uint32_t proc_calc = mem_read32_in(FASTMEM(ctx), vt + 0x64u);
        ctx->r[0] = fw;
        if (!sm3dl_call_arm(ctx, proc_calc)) return; /* procCalc_() */
    }

    /* Notify host that procCalc_ finished: flip prev/curr tables and get sub-frame count K. */
    ctx->r[0] = 0u;
    ctx->r[12] = 51u;
    SVC(0x001CEB18u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    /* CTRN_ENGINE_AHEAD (native 79, off by default; of use with CTRN_GPU_THREAD): an image's list runs on the host's
     * rendering thread while the game draws the next image, as on the console (the game's own order: draw, wait for
     * the list before, start this one). The image drawn ahead is started at its own place in the step, so each is
     * shown no later than without. Not across steps: a step's last image is waited for and shown before the next. */
    ctx->r[0] = 0u;
    ctx->r[12] = 79u;
    SVC(0x001CEB18u, 0xF0u);
    const uint32_t ahead = ctx->r[12] ? ctx->r[0] : 0u;
    uint32_t flying = 0u; /* the image before's list is running, not waited for yet */

    /* 2. Render K sub-frames (alpha = 1/K .. 1.0) using SM3DL's real procDraw_()! */
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        if (sub > 0) {
            ctx->r[0] = mem_read32_in(FASTMEM(ctx), gfx_lock_ptr);
            if (!sm3dl_call_arm(ctx, 0x0028EED4u)) return; /* lockGfx */
            const uint32_t cur = mem_read32_in(FASTMEM(ctx), fw + 0x110u);
            ctx->r[0] = mem_read32_in(FASTMEM(ctx), fw + 0xE4u + cur * 4u);
            if (!sm3dl_call_arm(ctx, 0x0028F6F0u)) return; /* BindCmdList(cur) */
        }

        /* Begin sub-frame: sets alpha & patches active Camera in RAM for lights/billboards/culling */
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x001CEB18u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        /* Run SM3DL's own procDraw_() (Top Left, Top Right, Bottom) */
        sm3dl_bottom_skipped = is_last ? 0u : 1u;
        {
            const uint32_t vt = mem_read32_in(FASTMEM(ctx), fw);
            const uint32_t proc_draw = mem_read32_in(FASTMEM(ctx), vt + 0x60u);
            ctx->r[0] = fw;
            if (!sm3dl_call_arm(ctx, proc_draw)) return;
        }

        sm3dl_bottom_skipped = 0u;
        ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
        SVC(0x001CEB18u, 0xF0u);

        /* Restore any temporarily patched RAM (Camera) right after procDraw_ returns */
        ctx->r[12] = 53u;
        SVC(0x001CEB18u, 0xF0u);

        if (flying) { /* the image before: its list done, shown, then this one's place in the step waited for */
            flying = 0u;
            ctx->r[0] = 1u;
            ctx->r[12] = 79u; /* about to wait for the list */
            SVC(0x001CEB18u, 0xF0u);
            {
                const uint32_t vt = mem_read32_in(FASTMEM(ctx), fw);
                ctx->r[0] = fw;
                if (!sm3dl_call_arm(ctx, mem_read32_in(FASTMEM(ctx), vt + 0x78u))) return; /* waitDrawDone_ */
            }
            ctx->r[0] = 0x00000402u;
            if (!sm3dl_call_arm(ctx, 0x0024A6FCu)) return; /* nngxSwapbuffers(DISPLAY_BOTH) */
            ctx->r[0] = mem_read32_in(FASTMEM(ctx), gfx_lock_ptr);
            if (!sm3dl_call_arm(ctx, 0x0028ECACu)) return; /* unlockGfx */
            ctx->r[0] = 6u; /* 6: as 5, the image shown being the one before the one just drawn */
            ctx->r[12] = 54u;
            SVC(0x001CEB18u, 0xF0u);
            ctx->r[12] = 63u;
            SVC(0x001CEB18u, 0xF0u);
            const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
            /* the images between given up: this one, drawn already, is started at once and the step's last comes next */
            if (ctx->r[2] && sub + 1u < sub_count - 1u) {
                sub = sub_count - 2u;
            } else if (sleep_lo || sleep_hi) {
                ctx->r[0] = sleep_lo;
                ctx->r[1] = sleep_hi;
                SVC(0x001CEB18u, 0x0Au);
            }
            ctx->r[0] = mem_read32_in(FASTMEM(ctx), gfx_lock_ptr);
            if (!sm3dl_call_arm(ctx, 0x0028EED4u)) return; /* lockGfx */
        }

        /* The image just drawn is shown, not the one before it: its list is started first, then waitDrawDone_()
         * waits for THAT list (cur flipped: 1-cur is it) and binds the display buffer it was transferred to
         * ((fb+2)%3 with fb moved on: the same), and it is swapped and presented. One image less between the
         * buttons and the screen (8.3 ms at 120 a second, measured: 26.6 ms down to 19.0 on the AYN Thor, 25.3 to
         * 17.7 on the PC). The game's own order showed the image before: it started this one's list and went on. */
        const uint32_t cur = mem_read32_in(FASTMEM(ctx), fw + 0x110u);
        const uint32_t cmd_id = mem_read32_in(FASTMEM(ctx), fw + 0xE4u + cur * 4u);
        ctx->r[0] = cmd_id;
        if (!sm3dl_call_arm(ctx, 0x0028F6F0u)) return; /* BindCmdList(cur) */
        ctx->r[0] = cmd_id;
        if (!sm3dl_call_arm(ctx, 0x0024AA54u)) return; /* flush cmdlist */
        if (!sm3dl_call_arm(ctx, 0x001E8A80u)) return; /* run cmdlist */
        if (!sm3dl_call_arm(ctx, 0x00284894u)) return; /* nngxStartCmdlist */
        const uint32_t next_cur = 1u - cur;
        mem_write32_in(FASTMEM(ctx), fw + 0x110u, next_cur);
        ctx->r[0] = mem_read32_in(FASTMEM(ctx), fw + 0xE4u + next_cur * 4u);
        if (!sm3dl_call_arm(ctx, 0x0028F6F0u)) return;
        const uint32_t fb = (mem_read32_in(FASTMEM(ctx), fw + 0xE0u) + 1u) % 3u;
        mem_write32_in(FASTMEM(ctx), fw + 0xE0u, fb);
        if (ahead && !is_last) { /* its list runs while the next image is drawn */
            flying = 1u;
            ctx->r[0] = mem_read32_in(FASTMEM(ctx), gfx_lock_ptr);
            if (!sm3dl_call_arm(ctx, 0x0028ECACu)) return; /* unlockGfx */
            continue;
        }
        if (ahead) {
            ctx->r[0] = 1u;
            ctx->r[12] = 79u; /* about to wait for the list */
            SVC(0x001CEB18u, 0xF0u);
        }
        {
            const uint32_t vt = mem_read32_in(FASTMEM(ctx), fw);
            const uint32_t wait_draw = mem_read32_in(FASTMEM(ctx), vt + 0x78u);
            ctx->r[0] = fw;
            if (!sm3dl_call_arm(ctx, wait_draw)) return; /* this image's list done, its display buffer bound */
        }
        ctx->r[0] = 0x00000402u;
        if (!sm3dl_call_arm(ctx, 0x0024A6FCu)) return; /* nngxSwapbuffers(DISPLAY_BOTH) */
        ctx->r[0] = mem_read32_in(FASTMEM(ctx), gfx_lock_ptr);
        if (!sm3dl_call_arm(ctx, 0x0028ECACu)) return; /* unlockGfx */
        ctx->r[0] = 5u; /* 5: into the host's queue, shown from there at the display's own even pace (1, shown from here: a hand-over of 4 to 9 ms at times on the AYN Thor, a refresh missed) */
        ctx->r[12] = 54u;
        SVC(0x001CEB18u, 0xF0u);

        if (is_last) {
            /* Final sub-frame: wait on SM3DL's native 30 Hz VBlank loop so game cadence/audio stay 100% native */
            const uint32_t vt = mem_read32_in(FASTMEM(ctx), fw);
            const uint32_t wait_disp = mem_read32_in(FASTMEM(ctx), vt + 0x7Cu);
            /* waitForDisplay (0x001CEE50), its usual case done here so the host can be told at the right moment: one
             * refresh short of the step's count, the game swaps its screens (a request to GSP) and then waits for the
             * refresh. The host holds that refresh back for a step that is just ending (native 74): told before the
             * swap, it sent it while the swap was under way and the game, not yet waiting, lost a whole refresh (a step
             * of 45 to 50 ms, 1 to 2 % of them). The function itself is called after: it finds the count reached,
             * swaps and returns, as its own loop does. Any other case is left to it entirely. */
            ctx->r[0] = 0x00000402u;
            if (!sm3dl_call_arm(ctx, 0x0024A89Cu)) return; /* the refreshes counted so far */
            const uint32_t counted = ctx->r[0], before = mem_read32_in(FASTMEM(ctx), fw + 0x8Cu);
            const uint32_t since = before > counted ? 0x7FFFFFFEu - before + counted : counted - before;
            const uint32_t needed = mem_read32_in(FASTMEM(ctx), fw + 0x5Cu);
            if (needed == since + 1u) {
                const uint32_t gfx = mem_read32_in(FASTMEM(ctx), gfx_lock_ptr);
                ctx->r[0] = gfx;
                if (!sm3dl_call_arm(ctx, 0x0028EED4u)) return; /* lockGfx */
                ctx->r[0] = 0x00000402u;
                if (!sm3dl_call_arm(ctx, 0x0024A6FCu)) return; /* nngxSwapBuffers */
                ctx->r[0] = gfx;
                if (!sm3dl_call_arm(ctx, 0x0028ECACu)) return; /* unlockGfx */
                ctx->r[0] = since;
                ctx->r[1] = needed;
                ctx->r[12] = 74u; /* now about to wait for the refresh: the host may send the one it held back */
                SVC(0x001CEB18u, 0xF0u);
                ctx->r[0] = gfx;
                if (!sm3dl_call_arm(ctx, mem_read32_in(FASTMEM(ctx), mem_read32_in(FASTMEM(ctx), gfx) + 0x44u))) return; /* wait for the refresh */
            } else {
                ctx->r[0] = since;
                ctx->r[1] = needed;
                ctx->r[12] = 74u;
                SVC(0x001CEB18u, 0xF0u);
            }
            ctx->r[0] = fw;
            if (!sm3dl_call_arm(ctx, wait_disp)) return;
        } else {
            /* Compute remaining sleep AFTER GPU execution finishes so GPU time is never double-counted */
            ctx->r[12] = 63u;
            SVC(0x001CEB18u, 0xF0u);
            const uint32_t sleep_lo = ctx->r[0];
            const uint32_t sleep_hi = ctx->r[1];
            const uint32_t skip_to_last = ctx->r[2];
            if (skip_to_last && sub + 1u < sub_count - 1u) {
                sub = sub_count - 2u;
            } else if (sleep_lo || sleep_hi) {
                ctx->r[0] = sleep_lo;
                ctx->r[1] = sleep_hi;
                SVC(0x001CEB18u, 0x0Au); /* svcSleepThread: yields fiber cleanly so audio/GSP threads run */
            }
        }
    }

    RETURN_TO(saved_lr);
}

/* nw::gfx::Camera sender (0x0024D530): register Camera* so viewMtx/projMtx are interpolated in RAM */
RECOMP_OVERRIDE(0x0024D530) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], lr = ctx->r[14];
    ctx->r[12] = 55u;
    SVC(0x0024D530u, 0xF0u);
    const uint32_t force = ctx->r[12] ? 1u : a2;
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = force, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x0024D530));
}

/* nw::gfx light world->view vec4 multiply (0x00254208): interpolate moving world lights */
RECOMP_OVERRIDE(0x00254208) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], lr = ctx->r[14];
    ctx->r[0] = lr;
    ctx->r[1] = a2;
    ctx->r[12] = 56u;
    SVC(0x00254208u, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x00254208));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    ctx->r[12] = 60u; /* light_mul_end: restore light vec4 */
    SVC(0x00254208u, 0xF0u);
    RETURN_TO(back);
}

/* sead::Ptcl GPU particle emitter draw (0x002EEB6C): save/restore emitter age & ring state on sub-frames */
RECOMP_OVERRIDE(0x002EEB6C) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = a2;
    ctx->r[12] = 57u;
    SVC(0x002EEB6Cu, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x002EEB6C));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    const uint32_t res = ctx->r[0];
    ctx->r[0] = a2;
    ctx->r[12] = 61u; /* ptcl_emitter_end: restore emitter */
    SVC(0x002EEB6Cu, 0xF0u);
    ctx->r[0] = res;
    RETURN_TO(back);
}

/* sead::Ptcl GPU particle emitter destroy (0x002201C4): defer destroy until final sub-frame (alpha=1.0) */
RECOMP_OVERRIDE(0x002201C4) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], lr = ctx->r[14];
    ctx->r[12] = 58u;
    SVC(0x002201C4u, 0xF0u);
    if (ctx->r[12] != 0) RETURN_TO(lr);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x002201C4));
}

/* sead::Ptcl GPU particle shader uniform writer (0x002EFC44): interpolate continuous float uTime */
RECOMP_OVERRIDE(0x002EFC44) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = a3;
    ctx->r[12] = 59u;
    SVC(0x002EFC44u, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x002EFC44));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    const uint32_t res = ctx->r[0];
    ctx->r[0] = a3;
    ctx->r[12] = 62u; /* ptcl_time_end: restore float uTime */
    SVC(0x002EFC44u, 0xF0u);
    ctx->r[0] = res;
    RETURN_TO(back);
}

/* nw::lyt::Layout::Draw (0x002B8038, r0=Drawer*, r1=Layout*, r2=DrawInfo*): interpolate 2D HUD Pane trees at 144 Hz */
RECOMP_OVERRIDE(0x002B8038) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], lr = ctx->r[14];
    ctx->r[0] = a1; /* Layout* */
    ctx->r[12] = 64u; /* lyt_layout_begin */
    SVC(0x002B8038u, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x002B8038));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    ctx->r[12] = 65u; /* lyt_layout_end: restore Pane matrices & alpha */
    SVC(0x002B8038u, 0xF0u);
    RETURN_TO(back);
}

/* sead::Ptcl CPU parent particle draw (0x002ED470): record & patch per-particle (x,y,z,scale,alpha) at 144 Hz */
RECOMP_OVERRIDE(0x002ED470) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = a2; /* Emitter* */
    ctx->r[1] = a1; /* cmdBuf start */
    ctx->r[2] = 0u; /* is_child = 0 */
    ctx->r[12] = 66u;
    SVC(0x002ED470u, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x002ED470));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    const uint32_t res = ctx->r[0]; /* cmdBuf end */
    ctx->r[0] = res;
    ctx->r[12] = 67u;
    SVC(0x002ED470u, 0xF0u);
    ctx->r[0] = res;
    RETURN_TO(back);
}

/* sead::Ptcl CPU child particle draw (0x002EC5DC): record & patch child particles at 144 Hz */
RECOMP_OVERRIDE(0x002EC5DC) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = a2; /* Emitter* */
    ctx->r[1] = a1; /* cmdBuf start */
    ctx->r[2] = 1u; /* is_child = 1 */
    ctx->r[12] = 66u;
    SVC(0x002EC5DCu, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x002EC5DC));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    const uint32_t res = ctx->r[0]; /* cmdBuf end */
    ctx->r[0] = res;
    ctx->r[12] = 67u;
    SVC(0x002EC5DCu, 0xF0u);
    ctx->r[0] = res;
    RETURN_TO(back);
}

/* The scene's draw (0x00221AE4), called three times by procDraw_ (0x001CF3F8): the top screen's left eye, its right
 * eye (from 0x001CF4C4, through 0x00221ADC) and the bottom screen. The right eye's is not drawn while the console's
 * 3D slider (0x1FF81080) is at 0 and its 3D state byte (0x1FF81084) too, the game's own test for 3D (0x0027038C):
 * the game drew it all the same, a third of each image's work for a picture never shown. */
RECOMP_OVERRIDE(0x00221AE4) {
    const uint32_t lr = ctx->r[14];
    if (lr == 0x001CF4FCu && sm3dl_bottom_skipped) { /* the bottom screen's scene, between two steps */
        RETURN_TO(lr);
    }
    if (lr == 0x001CF4C8u && (mem_read32_in(FASTMEM(ctx), 0x1FF81080u) & 0x7FFFFFFFu) == 0u &&
        (mem_read32_in(FASTMEM(ctx), 0x1FF81084u) & 0xFFu) == 0u) {
        RETURN_TO(lr);
    }
    CALL(RECOMP_ORIGINAL(0x00221AE4));
}

/* The same for what goes with the right eye's scene in procDraw_: the clear of the top screen's buffers before it
 * (0x001CF064, called from 0x001CF4BC) and its transfer to the right eye's picture (0x001CEE18). */
RECOMP_OVERRIDE(0x001CF064) {
    const uint32_t lr = ctx->r[14];
    if (lr == 0x001CF4F4u && sm3dl_bottom_skipped) { /* the bottom screen's clear, between two steps */
        RETURN_TO(lr);
    }
    if (lr == 0x001CF4C0u && (mem_read32_in(FASTMEM(ctx), 0x1FF81080u) & 0x7FFFFFFFu) == 0u &&
        (mem_read32_in(FASTMEM(ctx), 0x1FF81084u) & 0xFFu) == 0u) {
        RETURN_TO(lr);
    }
    CALL(RECOMP_ORIGINAL(0x001CF064));
}

RECOMP_OVERRIDE(0x001CEE18) {
    const uint32_t lr = ctx->r[14];
    if ((mem_read32_in(FASTMEM(ctx), 0x1FF81080u) & 0x7FFFFFFFu) == 0u &&
        (mem_read32_in(FASTMEM(ctx), 0x1FF81084u) & 0xFFu) == 0u) {
        RETURN_TO(lr);
    }
    CALL(RECOMP_ORIGINAL(0x001CEE18));
}

/* The bottom screen's transfer to its picture (0x001CECEC, procDraw_'s last call): not between two steps */
RECOMP_OVERRIDE(0x001CECEC) {
    const uint32_t lr = ctx->r[14];
    if (sm3dl_bottom_skipped) {
        RETURN_TO(lr);
    }
    CALL(RECOMP_ORIGINAL(0x001CECEC));
}
