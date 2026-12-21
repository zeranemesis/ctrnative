#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Hyrule Warriors Legends (EUR) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * The main loop (0x00115130) runs the scene's update (virtual 0x0C of the scene, 0x00115400) then the whole draw
 * frame 0x00120F50 (top screen, right eye, bottom screen, then Present(NULL) = submit the list, wait, swap, wait for
 * the refreshes). The update and the draw are apart: the update runs once per step, and this override runs the
 * draw frame K times per step. The vertex shader's matrices are written by 0x005A77C8 (cb, register, source, count of
 * vec4s): the host places each one that moves at the image's time (natives 68/69, source patched in memory while
 * the writer reads it). Each image is swapped and handed to the host (native 54, 5) at the game's own swap
 * (0x0013989C), and the refresh waits (0x00139C18) are left out but for the step's last image.
 *
 * HWL_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

static uint32_t g_in;      /* a draw frame run by this override */
static uint32_t g_between; /* ... for an image that is not the step's last */
static uint32_t g_sub;     /* the image of the step being drawn */
static uint32_t g_gfx;     /* the graphics object Present works on (its r0) */
static uint32_t g_bypass;  /* test: the original, whatever the engine mode */

static inline int hwl_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = 0x00120F54u;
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
static inline int hwl_call_arm(Context *ctx, uint32_t entry) { return hwl_call_arm_inner(ctx, entry); }

/* the draw frame (r0 = the system) */
RECOMP_OVERRIDE(0x00120F50) {
    if (g_in) {
        CALL(RECOMP_ORIGINAL(0x00120F50));
        return;
    }
    const uint32_t sys = ctx->r[0], saved_lr = ctx->r[14];
    if (!g_bypass) g_bypass = getenv("HWL_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u; /* engine mode on? */
    SVC(0x00120F50u, 0xF0u);
    const uint32_t enabled = (ctx->r[12] && g_bypass != 2u) ? ctx->r[0] : 0u;
    if (!enabled) {
        ctx->r[0] = sys;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00120F50));
        return;
    }

    ctx->r[0] = 2u; /* 2: one image per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u;
    SVC(0x00120F50u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00120F50u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        /* Present's end notes the time since the last present (a delta time the game's update reads: gfx+0x988..0x9B0, the
         * tick at 0x7E3FC0): put back after each image but the step's last, so that the
         * step's own present sees the whole step */
        uint32_t keep[18];
        /* Present's refresh counts since the last present (the literal at 0x00120450, +4 and +8): it waits till the
           game's own number of refreshes since then, and zeroes them. Zeroed by an added image, the step's own waited
           two whole refreshes after the images: 60 ms steps, the game at 20 steps a second and less. Kept counting */
        const uint32_t counts = mem_read32(ctx, 0x00120450u);
        const uint32_t count4 = counts ? mem_read32(ctx, counts + 4u) : 0u, count8 = counts ? mem_read32(ctx, counts + 8u) : 0u;
        if (!is_last && g_gfx) {
            for (uint32_t w = 0; w < 12u; ++w) keep[w] = mem_read32(ctx, g_gfx + 0x980u + 4u * w);
            keep[12] = mem_read32(ctx, 0x7E3FC0u), keep[13] = mem_read32(ctx, 0x7E3FC4u);
            keep[14] = mem_read32(ctx, sys + 0x26178u), keep[15] = mem_read32(ctx, sys + 0x2617Cu);
            keep[16] = mem_read32(ctx, sys + 0x40u), keep[17] = mem_read32(ctx, sys + 0x44u);
        }
        g_in = 1u, g_between = !is_last, g_sub = sub;
        ctx->r[0] = sys;
        const int ok = hwl_call_arm(ctx, 0x00120F50u);
        g_in = 0u, g_between = 0u;
        if (!is_last && g_gfx) {
            for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, g_gfx + 0x980u + 4u * w, keep[w]);
            mem_write32(ctx, 0x7E3FC0u, keep[12]), mem_write32(ctx, 0x7E3FC4u, keep[13]);
            mem_write32(ctx, sys + 0x26178u, keep[14]), mem_write32(ctx, sys + 0x2617Cu, keep[15]);
        }
        if (!is_last && counts) {
            mem_write32(ctx, counts + 4u, count4 + mem_read32(ctx, counts + 4u));
            mem_write32(ctx, counts + 8u, count8 + mem_read32(ctx, counts + 8u));
        }
        ctx->r[12] = 53u;
        SVC(0x00120F50u, 0xF0u);
        if (!ok) return;

        if (!is_last) { /* no wait between images (the host's queue paces them); when late, straight to the last */
            ctx->r[12] = 63u;
            SVC(0x00120F50u, 0xF0u);
            const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
            if (ctx->r[2] && sub + 1u < sub_count - 1u) {
                sub = sub_count - 2u;
            } else if (sleep_lo || sleep_hi) {
                ctx->r[0] = sleep_lo;
                ctx->r[1] = sleep_hi;
                SVC(0x00120F50u, 0x0Au);
            }
        }
    }
    RETURN_TO(saved_lr);
}

/* nngxSwapBuffers, called by Present(NULL) only: the image just drawn is handed to the host */
RECOMP_OVERRIDE(0x0013989C) {
    const uint32_t lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x0013989C));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    if (g_in && (lr == 0x0012031Cu || lr == 0x001201B0u)) {
        ctx->r[0] = 5u;
        ctx->r[12] = 54u;
        SVC(0x0013989Cu, 0xF0u);
    }
    RETURN_TO(back);
}

/* the wait for a refresh: none between the images of a step */
RECOMP_OVERRIDE(0x00139C18) {
    if (g_in && g_between) {
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x00139C18));
}

/* a uniform written into the list: (cb, first register, source, count of vec4s) */
RECOMP_OVERRIDE(0x005A77C8) {
    if (g_in && ctx->r[14] != 0x00120F54u) { /* not hwl_call_arm()'s own */
        const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
        ctx->r[0] = a1;
        ctx->r[1] = a3;
        ctx->r[2] = a2;
        ctx->r[3] = lr;
        ctx->r[12] = 68u;
        SVC(0x005A77C8u, 0xF0u);
        ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
        const int sent = hwl_call_arm(ctx, 0x005A77C8u); /* not CALL: it leaves when the slice ends, the matrix never put back */
        const uint32_t result = ctx->r[0];
        ctx->r[12] = 69u;
        SVC(0x005A77C8u, 0xF0u);
        if (!sent) return;
        ctx->r[0] = result;
        RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x005A77C8));
}


/* a video's frame taken from its decoder (waits for the next one): once per step, at its first image */
RECOMP_OVERRIDE(0x00471000) {
    if (g_in && g_sub) {
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x00471000));
}

/* Present(gfx, target) */
RECOMP_OVERRIDE(0x00120068) {
    g_gfx = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x00120068));
}
