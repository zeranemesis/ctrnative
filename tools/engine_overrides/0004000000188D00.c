#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Mario Sports Superstars (EUR, 0004000000188D00) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * The game's loop (uniform_core.cro, 0x0076F414) calls its update (vtable +0x14), its draw (+0x18, the scene's
 * preparation), then 0x0073F378 (called at 0x0076F558 only, when 0x0076E5C8 says so): the scene written into the
 * step's command list, every matrix of it through nw::gfx's 0x0010DDF4 (3x4) and 0x0010DE30 (4x4) of the static
 * module (the CRO calls them through its import stubs 0x003E108C, 0x003E1084), the list empty before (its header:
 * +0xC the bytes used, +0x20 the requests). Then the frame's end (0x00733604): the list of the step before waited
 * for (nngxWaitCmdlistDone 0x002BCDC0), the vsync (0x002BCE5C), the pictures of that list put on the display
 * (0x0073330C, nngxSetDisplayBuffer 0x002BC434), the step's list run (nngxRunCmdlist(list) 0x002BBBA4, called from
 * 0x00733844), the next list bound (0x002B9AE4, at 0x00733870: the list the next step's draw writes into).
 * Here the step runs once, and the scene is written once per image shown: the images before the step's last by this
 * override (0x0073F378 again, its list run, waited for, its pictures put on the display as the game's own 0x0073330C
 * does it a step later, its two ring indexes put back, shown through the host's queue, the list's header put back
 * empty), the step's last by the game's own draw, its list run and shown at once the same way (the frame's end does
 * not run it again: run twice, the game took two steps a step). The host places each matrix the game sends where it
 * is at the image's time (by the address the game reads it from), and blends the skeletons' palettes in each list
 * run (native 51, 8: nw::gfx copies them whole into the list, no matrix call of their own; without it the poses
 * moved once a step).
 * shortcut: each picture is shown as soon as its list ran, the game's own way showing it at the next step's end
 * (its display a step behind its list): the step's picture comes a step (33 ms) sooner than on the console, the
 * images added before it going towards it. To keep the console's delay, the images would have to be held a step.
 * A step without that draw (0x0076E5C8 said no) has its list replayed, the old way (below).
 * nngx state 0x0034B648: +0x9C the bound list, +0x11 running, +0x12, +0xA0 the list run.
 * Before (bench-ref/avant-manques/0004000000188D00.c.avant-redessin): the finished command list replayed (mode 3).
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

static uint32_t g_mss_list = 0u;  /* the list the step's draw writes into (bound at the frame's end before) */
static uint32_t g_mss_draw = 0u;  /* the game's scene is being written: the matrices sent are the host's to place */
static uint32_t g_mss_last = 0u;  /* the step's last image was run and shown after its draw: the frame's end's run skipped */
static uint32_t g_mss_gen = 0u;   /* the draw's number: the ranks below start again at each */
enum { MSS_CALLS = 1024, MSS_HEADER = 0x60u };
static uint32_t g_mss_call_lr[MSS_CALLS], g_mss_call_gen[MSS_CALLS], g_mss_call_n[MSS_CALLS];
/* A matrix copied on the stack has no address of its own (the same place serves every object): named by the call that
 * sends it (its return address) and its rank among that call's in this draw, the same each step as the game draws in
 * the same order. shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
static uint32_t mss_stack_name(uint32_t lr) {
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (MSS_CALLS - 1u)) {
        if (g_mss_call_gen[h] != g_mss_gen) g_mss_call_gen[h] = g_mss_gen, g_mss_call_lr[h] = lr, g_mss_call_n[h] = 0u;
        else if (g_mss_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_mss_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}

/* the list run as the game's nngxRunCmdlist does (bound for the call only), waited for, its pictures put on the
 * display as the game's own does a step later (its ring indexes kept) and given to the host's queue */
static uint32_t g_mss_ok = 0u; /* mss_image went through (SVC returns from the function when the thread stops) */
static void mss_image(Context *ctx, uint32_t list) {
    g_mss_ok = 0u;
    const uint32_t gfx = mem_read32(ctx, MSS_GFX_PTR);
    mem_write8(ctx, MSS_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, MSS_G_NNGX + 0x12u, 0u);
    const uint32_t was_bound = mem_read32(ctx, MSS_G_NNGX + 0x9Cu);
    mem_write32(ctx, MSS_G_NNGX + 0x9Cu, list);
    int ok = mss_call_arm(ctx, 0x002BBB44u);
    mem_write32(ctx, MSS_G_NNGX + 0x9Cu, was_bound);
    if (ok) ok = mss_call_arm(ctx, 0x002BCDC0u); /* nngxWaitCmdlistDone */
    ctx->r[12] = 53u; /* subframe_end */
    SVC(0x0073F378u, 0xF0u);
    if (!ok) return;
    const uint32_t i8 = mem_read32(ctx, gfx + 8u), i14 = mem_read32(ctx, gfx + 0x14u);
    ctx->r[0] = gfx;
    if (!mss_call_arm(ctx, MSS_SHOW)) return;
    mem_write32(ctx, gfx + 8u, i8);
    mem_write32(ctx, gfx + 0x14u, i14);
    /* into the host's queue, shown from there at the display's own pace: the picture this image's transfer made (7),
     * not the display's buffer, which the next image's list writes again before it is read */
    ctx->r[0] = 7u;
    ctx->r[12] = 54u;
    SVC(0x0073F378u, 0xF0u);
    g_mss_ok = 1u;
}

/* The draw's vertex buffers (two a manager, 0x18 bytes apart: +0xC the buffer, +0x10 its end, +0x14 its end when
 * its commands were written): 0x00737058 appends to one, unchecked, and it is emptied once a step (0x00737010); drawn
 * K times a step, it ran past its end (the heap's next block overwritten, a free failing its check at 0x0021F358).
 * Each one appended to during an image before the step's last is put back as it was before that image's draw. */
enum { MSS_VBUFS = 64 };
static uint32_t g_mss_vb[MSS_VBUFS][3], g_mss_nvb = 0u, g_mss_keep_vb = 0u;
RECOMP_OVERRIDE_IN(uniform_core, 0x00357058) {
    if (g_mss_keep_vb) {
        const uint32_t vb = ctx->r[0];
        uint32_t i = 0;
        while (i < g_mss_nvb && g_mss_vb[i][0] != vb) ++i;
        if (i == g_mss_nvb && i < MSS_VBUFS) {
            g_mss_vb[i][0] = vb, g_mss_vb[i][1] = mem_read32(ctx, vb + 0x10u), g_mss_vb[i][2] = mem_read32(ctx, vb + 0x14u);
            ++g_mss_nvb;
        }
    }
    CALL(RECOMP_ORIGINAL_IN(uniform_core, 0x00357058));
}

/* the next step's list bound (r0), at the frame's end */
RECOMP_OVERRIDE(0x002B9AE4) {
    if (ctx->r[14] == 0x00733874u) g_mss_list = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x002B9AE4));
}

/* 0x0073F378: the scene written into the step's list, called by the loop at 0x0076F558 only */
RECOMP_OVERRIDE_IN(uniform_core, 0x0035F378) {
    const uint32_t saved_lr = ctx->r[14];
    const uint32_t list = g_mss_list;
    g_mss_last = 0u;
    if (saved_lr != 0x0076F55Cu || !list || mem_read32(ctx, list + 0xCu) || mem_read32(ctx, list + 0x20u) ||
        mem_read32(ctx, list + 0x2Cu) != 0x300u || mem_read8(ctx, MSS_G_NNGX + 0x11u)) {
        CALL(RECOMP_ORIGINAL_IN(uniform_core, 0x0035F378));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0073F378u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[14] = saved_lr;
    if (!enabled) {
        CALL(RECOMP_ORIGINAL_IN(uniform_core, 0x0035F378));
        return;
    }

    /* 8: the game draws every image, the matrices sent placed by the host, the skeletons' palettes (copied whole into
     * the list, no matrix call of their own) blended by the host in each list run */
    ctx->r[0] = 8u;
    ctx->r[12] = 51u;
    SVC(0x0073F378u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t keep_r[16], keep_vfp[32];
    const uint8_t keep_n = ctx->n, keep_z = ctx->z, keep_c = ctx->c, keep_v = ctx->v;
    for (uint32_t i = 0; i < 16u; ++i) keep_r[i] = ctx->r[i];
    for (uint32_t i = 0; i < 32u; ++i) keep_vfp[i] = ctx->vfp[i];
    uint32_t header[MSS_HEADER / 4u];
    for (uint32_t w = 0; w < MSS_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint8_t saved_18 = mem_read8(ctx, MSS_G_NNGX + 0x18u);

    for (uint32_t sub = 0; sub + 1u < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0073F378u, 0xF0u);
        g_mss_draw = 1u, ++g_mss_gen, g_mss_keep_vb = 1u, g_mss_nvb = 0u;
        int ok = mss_call_arm(ctx, 0x0073F378u);
        g_mss_draw = 0u, g_mss_keep_vb = 0u;
        if (ok) mss_image(ctx, list), ok = (int)g_mss_ok;
        for (uint32_t i = 0; i < g_mss_nvb; ++i) { /* after its run: the GPU has read them */
            mem_write32(ctx, g_mss_vb[i][0] + 0x10u, g_mss_vb[i][1]);
            mem_write32(ctx, g_mss_vb[i][0] + 0x14u, g_mss_vb[i][2]);
        }
        /* the list empty again for the next image, as the frame's end left it */
        for (uint32_t w = 0; w < MSS_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
        mem_write8(ctx, MSS_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MSS_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MSS_G_NNGX + 0x12u, 0u);
        for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];
        for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
        ctx->n = keep_n, ctx->z = keep_z, ctx->c = keep_c, ctx->v = keep_v;
        if (!ok) return;
        /* straight to the last image when late */
        ctx->r[12] = 63u;
        SVC(0x0073F378u, 0xF0u);
        if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
    }

    /* the step's last image: the game's own draw and the rest of its loop, the host told where it is */
    ctx->r[0] = sub_count - 1u;
    ctx->r[1] = sub_count;
    ctx->r[12] = 52u;
    SVC(0x0073F378u, 0xF0u);
    for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep_r[i];
    for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
    ctx->n = keep_n, ctx->z = keep_z, ctx->c = keep_c, ctx->v = keep_v;
    ctx->r[14] = saved_lr;
    g_mss_draw = 1u, ++g_mss_gen;
    CALL(RECOMP_ORIGINAL_IN(uniform_core, 0x0035F378));
    g_mss_draw = 0u;
    if (ctx->exit) return;
    {
        uint32_t keep2[16];
        for (uint32_t i = 0; i < 16u; ++i) keep2[i] = ctx->r[i];
        mss_image(ctx, list);
        if (!g_mss_ok) return;
        for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep2[i];
    }
    g_mss_last = 1u;
}

/* nngxRunCmdlist(r0 = list) */
RECOMP_OVERRIDE(0x002BBBA4) {
    const uint32_t list = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];

    if (g_mss_last && saved_lr == 0x00733848u && list) { /* the step's last image: already run and shown after its draw */
        g_mss_last = 0u;
        RETURN_TO(saved_lr);
    }
    g_mss_last = 0u;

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

/* the graphics natives (tools/ctrn.py's GFX_NATIVES, found in the static module): the matrices the scene's draw writes
 * into the list, given to the host while it is under way (they run as the game's own code otherwise) */
RECOMP_OVERRIDE(0x0010DDF4) {
    if (g_mss_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? mss_stack_name(ctx->r[14]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 21u;
        SVC(0x0010DDF4u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0010DDF4));
}

RECOMP_OVERRIDE(0x0010DE30) {
    if (g_mss_draw) {
        ctx->r[12] = 22u;
        SVC(0x0010DE30u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0010DE30));
}
