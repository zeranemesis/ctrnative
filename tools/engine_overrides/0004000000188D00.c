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
 * is at the image's time (by the address the game reads it from), and so are, where the game reads them: the skeletons'
 * bones (below), the effects' camera, the 2D layouts' panes. Native 51, 12: nothing is blended in the list by rank (8,
 * before: the palettes by rank went to the wrong mesh when the order changed, and the 2D moved once a step).
 * Each picture is given to the host's queue as soon as its list ran, the game's own way showing it at the next step's
 * end (its display a step behind its list): the host's queue holds the images a step,
 * as the console.
 * A step without that draw (0x0076E5C8 said no) runs its own list once, its picture shown the same way.
 * nngx state 0x0034B648: +0x9C the bound list, +0x11 running, +0x12, +0xA0 the list run.
 *
 * shortcut: the whole list is run at every image (the bottom screen's requests too, no request left out as the
 * Mario Golf World Tour override does): leaving them out changed the top screen's images (dark/bright alternation,
 * cause not found). The cost is the bottom screen drawn K times a step.
 * The title's logo glow (drawn over the color buffer the step before left, never cleared) fades at the
 * game's rate: the step's images end as the game's own at its rate (title and menu: 70
 * steps' last images the same to the pixel as at 30 Hz).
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

    /* 12: the game draws every image, every value placed where it reads it (2 as well, but for the vertices the step writes) */
    ctx->r[0] = 12u;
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
    /* as the images before: called plainly, a slice ending in this draw left here for good (one step in six), the rest
     * of its matrices not placed and its list run by the frame's end, the step shown twice */
    const int drawn = mss_call_arm(ctx, 0x0073F378u);
    g_mss_draw = 0u;
    if (!drawn) return;
    mss_image(ctx, list);
    if (!g_mss_ok) return;
    for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];
    for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
    g_mss_last = 1u;
    RETURN_TO(saved_lr);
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

    uint32_t keep[10]; /* r4-r13 of the caller, as they came */
    for (uint32_t w = 0; w < 10u; ++w) keep[w] = ctx->r[4 + w];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x002BBBA4u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    if (!enabled || saved_lr != 0x00733848u || !list || mem_read8(ctx, MSS_G_NNGX + 0x11u)) {
        ctx->r[0] = list;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x002BBBA4));
        return;
    }
    mss_image(ctx, list); /* the game's own image, shown once */
    if (!g_mss_ok) return;
    for (uint32_t w = 0; w < 10u; ++w) ctx->r[4 + w] = keep[w];
    RETURN_TO(saved_lr);
}

/* The skeletons' palettes: nw::gfx makes each from the skeleton's world matrices (r2 or r3 +0x14, 0x30 bytes a bone) times
 * the bones' inverse bind, on its stack, and copies it into the list itself. The bones the mesh reads are put where they
 * are at the image's time while it does, and back after. A mesh's batches: +0 flags (1 bound bones, 2 bones as they are,
 * neither: one bone sent through 0x0010DDF4), +2 how many, +4 their indexes (u16). */
enum { MSS_BONES = 256 };
static uint32_t g_mss_bones = 0u;          /* the skeleton's matrices whose bones below are placed already */
static uint8_t g_mss_bone[MSS_BONES];
static void mss_place_bones(Context *ctx, uint32_t batch, uint32_t *placed) {
    if (!(mem_read8(ctx, batch) & 3u)) return;
    const uint32_t n = mem_read16(ctx, batch + 2u);
    for (uint32_t i = 0; i < n && i < 20u; ++i) {
        const uint32_t bone = mem_read16(ctx, batch + 4u + i * 2u);
        if (bone >= MSS_BONES || g_mss_bone[bone]) continue;
        g_mss_bone[bone] = 1u, ++*placed;
        ctx->r[0] = 0u, ctx->r[1] = 3u, ctx->r[2] = g_mss_bones + bone * 0x30u, ctx->r[3] = 0u;
        ctx->r[12] = 68u;
        SVC(0x0079D348u, 0xF0u);
    }
}
/* `entry` called with the bones of `count` batches placed */
static void mss_with_bones(Context *ctx, uint32_t entry, uint32_t batch, uint32_t count, uint32_t skeleton) {
    uint32_t keep[4], placed = 0u;
    const uint32_t lr = ctx->r[14];
    for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
    memset(g_mss_bone, 0, sizeof g_mss_bone);
    g_mss_bones = mem_read32(ctx, skeleton + 0x14u);
    for (uint32_t i = 0; i < count; ++i) mss_place_bones(ctx, batch + i * 0x34u, &placed);
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
    const int ok = mss_call_arm(ctx, entry);
    const uint32_t result = ctx->r[0];
    g_mss_bones = 0u;
    for (; placed; --placed) {
        ctx->r[12] = 69u;
        SVC(0x0079D348u, 0xF0u);
    }
    if (!ok) return;
    ctx->r[0] = result;
    RETURN_TO(lr);
}
/* a mesh drawn batch after batch (r0 the mesh: +0x10 its batches, +0x14 how many; r2 the skeleton) */
#define MSS_MESH(OVERRIDE, ORIGINAL, entry) \
    OVERRIDE { \
        if (g_mss_draw && ctx->r[14] != MSS_SENTINEL) { \
            mss_with_bones(ctx, entry, mem_read32(ctx, ctx->r[0] + 0x10u), mem_read32(ctx, ctx->r[0] + 0x14u), ctx->r[2]); \
            return; \
        } \
        CALL(ORIGINAL); \
    }
MSS_MESH(RECOMP_OVERRIDE_IN(uniform_core, 0x003BCCE8), RECOMP_ORIGINAL_IN(uniform_core, 0x003BCCE8), 0x0079CCE8u)
/* one batch's palette (r2 the batch, r3 the skeleton) */
RECOMP_OVERRIDE_IN(uniform_core, 0x003BD348) {
    if (g_mss_draw && ctx->r[14] != MSS_SENTINEL) {
        mss_with_bones(ctx, 0x0079D348u, ctx->r[2], 1u, ctx->r[3]);
        return;
    }
    CALL(RECOMP_ORIGINAL_IN(uniform_core, 0x003BD348));
}
/* the effects' camera sent before their lists (r2 its projection, r3 its view, both read in place) */
RECOMP_OVERRIDE_IN(uniform_core, 0x00017C50) {
    const uint32_t lr = ctx->r[14];
    if (g_mss_draw && lr != MSS_SENTINEL) {
        uint32_t keep[4];
        for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
        for (uint32_t i = 2; i < 4u; ++i) {
            ctx->r[0] = 0x55u, ctx->r[1] = 6u - i, ctx->r[2] = keep[i], ctx->r[3] = lr;
            ctx->r[12] = 68u;
            SVC(0x003F7C50u, 0xF0u);
        }
        for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
        const int ok = mss_call_arm(ctx, 0x003F7C50u);
        const uint32_t result = ctx->r[0];
        for (uint32_t i = 0; i < 2u; ++i) {
            ctx->r[12] = 69u;
            SVC(0x003F7C50u, 0xF0u);
        }
        if (!ok) return;
        ctx->r[0] = result;
        RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL_IN(uniform_core, 0x00017C50));
}
/* the 2D layouts' panes (r1; picture, window, text): what their draw reads, put where it is at the image's time: the world
 * matrix (+0x48), the alpha (+0x46), the corners' colours (`colours`, `count`), the material's two colours (+0x6C) */
static void mss_place_values(Context *ctx, uint32_t address, uint32_t words, uint32_t kind, uint32_t *placed) {
    ctx->r[0] = address, ctx->r[1] = words, ctx->r[2] = kind, ctx->r[3] = 0u;
    ctx->r[12] = 82u;
    SVC(0x00282AFCu, 0xF0u);
    ++*placed;
}
static uint32_t g_mss_pane = 0u; /* a pane's draw is under way: those it calls in turn are part of it */
static void mss_with_pane(Context *ctx, uint32_t entry, uint32_t colours, uint32_t count) {
    uint32_t keep[4], placed = 1u;
    const uint32_t lr = ctx->r[14], pane = ctx->r[1];
    for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
    ctx->r[0] = pane;
    if (!mss_call_arm(ctx, 0x001CE4E0u)) return; /* its material, or 0 */
    const uint32_t material = ctx->r[0];
    ctx->r[0] = 1u, ctx->r[1] = 3u, ctx->r[2] = pane + 0x48u, ctx->r[3] = lr;
    ctx->r[12] = 68u;
    SVC(0x00282AFCu, 0xF0u);
    const uint32_t flags = mem_read32(ctx, pane + 0x44u);
    mss_place_values(ctx, pane + 0x44u, 1u, 1u, &placed);
    mem_write16(ctx, pane + 0x44u, (uint16_t)flags); /* the bytes beside the alpha as they are: flags */
    mem_write8(ctx, pane + 0x47u, (uint8_t)(flags >> 24));
    if (count) mss_place_values(ctx, pane + colours, count, 1u, &placed);
    if (material) mss_place_values(ctx, material + 0x6Cu, 2u, 1u, &placed);
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
    g_mss_pane = 1u;
    const int ok = mss_call_arm(ctx, entry);
    g_mss_pane = 0u;
    const uint32_t result = ctx->r[0];
    for (; placed; --placed) {
        ctx->r[12] = 69u;
        SVC(0x00282AFCu, 0xF0u);
    }
    if (!ok) return;
    ctx->r[0] = result;
    RETURN_TO(lr);
}
#define MSS_PANE(OVERRIDE, ORIGINAL, entry, colours, count) \
    OVERRIDE { \
        if (g_mss_draw && !g_mss_pane && ctx->r[14] != MSS_SENTINEL) { \
            mss_with_pane(ctx, entry, colours, count); \
            return; \
        } \
        CALL(ORIGINAL); \
    }
/* the library's own draws, then the game's two (a shade, an outline...) */
MSS_PANE(RECOMP_OVERRIDE(0x00282AA4), RECOMP_ORIGINAL(0x00282AA4), 0x00282AA4u, 0u, 0u)
MSS_PANE(RECOMP_OVERRIDE(0x00282AFC), RECOMP_ORIGINAL(0x00282AFC), 0x00282AFCu, 0xA8u, 4u)
MSS_PANE(RECOMP_OVERRIDE(0x00282B54), RECOMP_ORIGINAL(0x00282B54), 0x00282B54u, 0xACu, 2u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_core, 0x003433D4), RECOMP_ORIGINAL_IN(uniform_core, 0x003433D4), 0x007233D4u, 0u, 0u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_core, 0x003434A8), RECOMP_ORIGINAL_IN(uniform_core, 0x003434A8), 0x007234A8u, 0xA8u, 4u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_core, 0x0034357C), RECOMP_ORIGINAL_IN(uniform_core, 0x0034357C), 0x0072357Cu, 0xACu, 2u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_core, 0x00343670), RECOMP_ORIGINAL_IN(uniform_core, 0x00343670), 0x00723670u, 0xA8u, 4u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_core, 0x003438B0), RECOMP_ORIGINAL_IN(uniform_core, 0x003438B0), 0x007238B0u, 0xA8u, 4u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_core, 0x00343A2C), RECOMP_ORIGINAL_IN(uniform_core, 0x00343A2C), 0x00723A2Cu, 0u, 0u)
/* a material's (r3) textures put on its pane: their moves, after its textures, 5 floats each (the steady ones only, not the
 * jumps from a picture to the next) */
RECOMP_OVERRIDE(0x001CD150) {
    const uint32_t lr = ctx->r[14], material = ctx->r[3];
    const uint32_t what = mem_read16(ctx, material + 0x74u), data = mem_read32(ctx, material + 0x78u);
    if (g_mss_draw && lr != MSS_SENTINEL && data && (what >> 2 & 3u)) {
        uint32_t keep[4], placed = 0u;
        for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
        mss_place_values(ctx, data + (what & 3u) * 0x20u, (what >> 2 & 3u) * 5u, 0u, &placed);
        for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
        const int ok = mss_call_arm(ctx, 0x001CD150u);
        const uint32_t result = ctx->r[0];
        ctx->r[12] = 69u;
        SVC(0x001CD150u, 0xF0u);
        if (!ok) return;
        ctx->r[0] = result;
        RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x001CD150));
}
/* the material ([sp]) keeps where its textures fall (+0x7C bit 3: worked out already), once a step: worked out at each image */
RECOMP_OVERRIDE(0x001CDD84) {
    if (g_mss_draw) {
        const uint32_t material = mem_read32(ctx, ctx->r[13]);
        if (mem_read16(ctx, material + 0x74u) >> 2 & 3u) mem_write8(ctx, material + 0x7Cu, mem_read8(ctx, material + 0x7Cu) & ~8u);
    }
    CALL(RECOMP_ORIGINAL(0x001CDD84));
}

/* the graphics natives (tools/ctrn.py's GFX_NATIVES, found in the static module): the matrices the scene's draw writes
 * into the list, given to the host while it is under way (they run as the game's own code otherwise) */
static int mss_send_3x4(Context *ctx) {
    const uint32_t from = ctx->r[1], bone = (from - g_mss_bones) / 0x30u;
    if (!g_mss_draw || (g_mss_bones && bone < MSS_BONES && g_mss_bone[bone])) return 0; /* a bone placed already */
    const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? mss_stack_name(ctx->r[14]) : 0u;
    ctx->r[3] = key;
    ctx->r[12] = key ? 77u : 21u;
    return 1;
}
#define MSS_SEND(OVERRIDE, ORIGINAL, address, READY) \
    OVERRIDE { \
        if (READY) { \
            SVC(address, 0xF0u); \
            if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]); \
        } \
        CALL(ORIGINAL); \
    }
#define MSS_SEND_AS(number) (g_mss_draw && (ctx->r[12] = number, 1))
MSS_SEND(RECOMP_OVERRIDE(0x0010DDF4), RECOMP_ORIGINAL(0x0010DDF4), 0x0010DDF4u, mss_send_3x4(ctx))
MSS_SEND(RECOMP_OVERRIDE(0x0010DE30), RECOMP_ORIGINAL(0x0010DE30), 0x0010DE30u, MSS_SEND_AS(22u))

/* The tennis and the golf (uniform_tennis.cro, uniform_golf.cro, loaded in uniform_core's place): Camelot's own engine, the
 * one of Mario Tennis Open and Mario Golf: World Tour, whose overrides these are with this build's addresses. Their loop,
 * once a step: the step, then the draw (called there only), a vector emptied, the ring's scenes closed, the recording ended,
 * the frame's end (two refreshes of the display since the last one waited for, the list started, the pictures swapped).
 * Here the step runs once and all the rest once per image shown, but for the step's last image, whose end is the game's. */
typedef struct {
    uint32_t draw, draw_lr, before, after, after_r0, emptied, close, record_end, end, start_lr; /* code */
    uint32_t ring, refreshes; /* data: the ring's object, the display's refreshes counted and those at the last frame end */
} MssSport;
static const MssSport g_mss_tennis = {0x00582694u, 0x005A3B74u, 0x00591710u, 0x005F43B4u, 0x080111D8u, 0x006A8CB8u, 0x00693E58u,
                                      0x006258C8u, 0x00588558u, 0x0058868Cu, 0x08015EB0u, 0x08015888u};
static const MssSport g_mss_golf = {0x0057D3B4u, 0x005892F4u, 0x00580BB0u, 0x0060BED8u, 0x080111E0u, 0x0065A01Cu, 0x006CEA04u,
                                    0x0063B8C0u, 0x0057FB24u, 0x0057FC58u, 0x080162A8u, 0x08015C80u};
static uint32_t g_mss_sport_on = 0u;   /* the engine mode on at this step's draw */
static uint32_t g_mss_sport_pass = 0u; /* the draw is called by this override */

static int mss_call(Context *ctx, uint32_t entry, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3;
    return mss_call_arm(ctx, entry);
}

/* what the loop does after the draw, up to the frame's end included */
static int mss_sport_close(Context *ctx, const MssSport *s) {
    if (!mss_call(ctx, s->after, s->after_r0, 0u, 0u, 0u) || !mss_call(ctx, s->emptied, 0u, 0u, 0u, 0u)) return 0;
    const uint32_t ring = mem_read32(ctx, s->ring + 0x20u);
    const uint32_t count = (mem_read32(ctx, ring + 0x334u) - mem_read32(ctx, ring + 0x330u)) >> 2;
    mem_write32(ctx, ctx->r[13], 0u); /* the stack argument */
    if (!mss_call(ctx, s->close, mem_read32(ctx, s->ring + 0x18u), mem_read32(ctx, mem_read32(ctx, s->ring + 0xCu) + 0x18u),
                  count > 1u ? 1u : 0u, 0u) ||
        !mss_call(ctx, s->record_end, mem_read32(ctx, s->ring + 0x20u), 0u, 0u, 0u)) return 0;
    /* without its wait, its swap of the pictures put back (one swap a step) */
    const uint32_t last = mem_read32(ctx, s->refreshes + 4u);
    const uint32_t swap0 = mem_read32(ctx, MSS_G_NNGX + 0x14Cu), swap1 = mem_read32(ctx, MSS_G_NNGX + 0x150u);
    mem_write32(ctx, s->refreshes + 4u, mem_read32(ctx, s->refreshes) - 2u);
    const int ok = mss_call(ctx, s->end, 0u, 0u, 0u, 0u);
    mem_write32(ctx, s->refreshes + 4u, last);
    mem_write32(ctx, MSS_G_NNGX + 0x14Cu, swap0);
    mem_write32(ctx, MSS_G_NNGX + 0x150u, swap1);
    return ok;
}

static void mss_sport_draw(Context *ctx, const MssSport *s) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(s->draw, 0xF0u);
    g_mss_sport_on = ctx->r[12] ? ctx->r[0] : 0u;
    uint32_t sub_count = 1u;
    if (g_mss_sport_on) {
        /* the frame end's own wait, before the step's first image: shown earlier, it was the step's too soon */
        while ((int32_t)(mem_read32(ctx, s->refreshes) - mem_read32(ctx, s->refreshes + 4u)) < 2)
            if (!mss_call(ctx, 0x002BCE5Cu, 0x401u, 0u, 0u, 0u)) return; /* nngxWaitVSync */
        ctx->r[0] = 12u; /* every value placed where the game reads it */
        ctx->r[12] = 51u;
        SVC(s->draw, 0xF0u);
        sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    }
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        const uint32_t last = sub + 1u == sub_count;
        if (g_mss_sport_on) {
            ctx->r[0] = sub, ctx->r[1] = sub_count;
            ctx->r[12] = 52u;
            SVC(s->draw, 0xF0u);
            g_mss_draw = 1u, ++g_mss_gen;
        }
        g_mss_sport_pass = 1u;
        int ok = !sub || mss_call(ctx, s->before, 0u, 0u, 0u, 0u); /* the loop did it for the first */
        if (ok) ok = mss_call(ctx, s->draw, a0, a1, a2, a3);
        g_mss_draw = 0u, g_mss_sport_pass = 0u;
        if (!ok) return;
        if (last) break;
        if (!mss_sport_close(ctx, s)) return;
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(s->draw, 0xF0u);
        if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
    }
    RETURN_TO(lr);
}

/* The right eye's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes) left out of the
 * list while the 3D slider is at 0, that picture never shown: those after the top screen's first transfer up to its second,
 * to another picture, the bottom screen's (320 wide out) coming next. Nothing is left out of a list not laid out that way. */
static void mss_sport_one_eye(Context *ctx) {
    enum { WORDS = 7, MOST = 60 };
    const uint32_t list = mem_read32(ctx, MSS_G_NNGX + 0x9Cu);
    if (!list || mem_read8(ctx, MSS_G_NNGX + 0x11u) || mem_read32(ctx, 0x1FF81080u)) return;
    const uint32_t count = mem_read32(ctx, list + 0x20u), requests = mem_read32(ctx, list + 0x18u);
    if (!requests || count > MOST || mem_read32(ctx, list + 0x24u) || mem_read32(ctx, list + 0x28u)) return;
    uint32_t top[2] = {0u, 0u}, tops = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t request = requests + i * WORDS * 4u;
        if ((mem_read32(ctx, request) & 0xFFu) != 3u) continue;
        if (mem_read32(ctx, request + 16u) >> 16 == 0x0140u) break;
        if (tops == 2u) return;
        top[tops++] = request;
    }
    if (tops != 2u || mem_read32(ctx, top[0] + 8u) == mem_read32(ctx, top[1] + 8u) ||
        mem_read32(ctx, top[0] + 16u) != mem_read32(ctx, top[1] + 16u)) return;
    const uint32_t gone = top[1] - top[0], end = requests + count * WORDS * 4u;
    for (uint32_t at = top[1] + WORDS * 4u; at < end; at += 4u) mem_write32(ctx, at - gone, mem_read32(ctx, at));
    mem_write32(ctx, list + 0x20u, count - gone / (WORDS * 4u));
}

/* the list started, by the frame's end of every image: run, waited for and shown at once */
static void mss_sport_started(Context *ctx, uint32_t start) {
    const uint32_t lr = ctx->r[14];
    int ok = mss_call_arm(ctx, 0x002BCDC0u); /* nngxWaitCmdlistDone */
    ctx->r[12] = 53u; /* subframe_end */
    SVC(start, 0xF0u);
    if (!ok) return;
    ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
    ctx->r[12] = 54u;
    SVC(start, 0xF0u);
    RETURN_TO(lr);
}

#define MSS_SPORT(sport, DRAW, DRAW_ORIGINAL, START, START_ORIGINAL, start) \
    DRAW { \
        if (!g_mss_sport_pass && ctx->r[14] == sport.draw_lr) { \
            mss_sport_draw(ctx, &sport); \
            return; \
        } \
        CALL(DRAW_ORIGINAL); \
    } \
    START { \
        const uint32_t lr = ctx->r[14]; \
        if (g_mss_sport_on && !g_mss_sport_start && lr == sport.start_lr) { \
            mss_sport_one_eye(ctx); \
            g_mss_sport_start = 1u; \
            const int ok = mss_call_arm(ctx, start); \
            g_mss_sport_start = 0u; \
            if (!ok) return; \
            ctx->r[14] = lr; \
            mss_sport_started(ctx, start); \
            return; \
        } \
        CALL(START_ORIGINAL); \
    }
static uint32_t g_mss_sport_start = 0u; /* the list's start is called by this override */
MSS_MESH(RECOMP_OVERRIDE_IN(uniform_tennis, 0x001A20A4), RECOMP_ORIGINAL_IN(uniform_tennis, 0x001A20A4), 0x007210A4u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_tennis, 0x001603C8), RECOMP_ORIGINAL_IN(uniform_tennis, 0x001603C8), 0x006DF3C8u, 0u, 0u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_tennis, 0x00160420), RECOMP_ORIGINAL_IN(uniform_tennis, 0x00160420), 0x006DF420u, 0xA8u, 4u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_tennis, 0x00160478), RECOMP_ORIGINAL_IN(uniform_tennis, 0x00160478), 0x006DF478u, 0xACu, 2u)
MSS_SPORT(g_mss_tennis, RECOMP_OVERRIDE_IN(uniform_tennis, 0x00003694), RECOMP_ORIGINAL_IN(uniform_tennis, 0x00003694),
          RECOMP_OVERRIDE_IN(uniform_tennis, 0x000A6F60), RECOMP_ORIGINAL_IN(uniform_tennis, 0x000A6F60), 0x00625F60u)
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_tennis, 0x000BE5D8), RECOMP_ORIGINAL_IN(uniform_tennis, 0x000BE5D8), 0x0063D5D8u, mss_send_3x4(ctx))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_tennis, 0x000C5D68), RECOMP_ORIGINAL_IN(uniform_tennis, 0x000C5D68), 0x00644D68u, mss_send_3x4(ctx))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_tennis, 0x000BE614), RECOMP_ORIGINAL_IN(uniform_tennis, 0x000BE614), 0x0063D614u, MSS_SEND_AS(22u))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_tennis, 0x000C5DEC), RECOMP_ORIGINAL_IN(uniform_tennis, 0x000C5DEC), 0x00644DECu, MSS_SEND_AS(22u))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_tennis, 0x000C5E38), RECOMP_ORIGINAL_IN(uniform_tennis, 0x000C5E38), 0x00644E38u, MSS_SEND_AS(23u))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_tennis, 0x000C5D30), RECOMP_ORIGINAL_IN(uniform_tennis, 0x000C5D30), 0x00644D30u, MSS_SEND_AS(27u))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_tennis, 0x000C5CA8), RECOMP_ORIGINAL_IN(uniform_tennis, 0x000C5CA8), 0x00644CA8u, MSS_SEND_AS(28u))
MSS_MESH(RECOMP_OVERRIDE_IN(uniform_golf, 0x00107FB4), RECOMP_ORIGINAL_IN(uniform_golf, 0x00107FB4), 0x00682FB4u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_golf, 0x00188BC0), RECOMP_ORIGINAL_IN(uniform_golf, 0x00188BC0), 0x00703BC0u, 0u, 0u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_golf, 0x00188C18), RECOMP_ORIGINAL_IN(uniform_golf, 0x00188C18), 0x00703C18u, 0xA8u, 4u)
MSS_PANE(RECOMP_OVERRIDE_IN(uniform_golf, 0x00188C70), RECOMP_ORIGINAL_IN(uniform_golf, 0x00188C70), 0x00703C70u, 0xACu, 2u)
MSS_SPORT(g_mss_golf, RECOMP_OVERRIDE_IN(uniform_golf, 0x000023B4), RECOMP_ORIGINAL_IN(uniform_golf, 0x000023B4),
          RECOMP_OVERRIDE_IN(uniform_golf, 0x000C0F58), RECOMP_ORIGINAL_IN(uniform_golf, 0x000C0F58), 0x0063BF58u)
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_golf, 0x000EC264), RECOMP_ORIGINAL_IN(uniform_golf, 0x000EC264), 0x00667264u, mss_send_3x4(ctx))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_golf, 0x000FA384), RECOMP_ORIGINAL_IN(uniform_golf, 0x000FA384), 0x00675384u, mss_send_3x4(ctx))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_golf, 0x000EC2A0), RECOMP_ORIGINAL_IN(uniform_golf, 0x000EC2A0), 0x006672A0u, MSS_SEND_AS(22u))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_golf, 0x000FA408), RECOMP_ORIGINAL_IN(uniform_golf, 0x000FA408), 0x00675408u, MSS_SEND_AS(22u))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_golf, 0x000FA454), RECOMP_ORIGINAL_IN(uniform_golf, 0x000FA454), 0x00675454u, MSS_SEND_AS(23u))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_golf, 0x000FA34C), RECOMP_ORIGINAL_IN(uniform_golf, 0x000FA34C), 0x0067534Cu, MSS_SEND_AS(27u))
MSS_SEND(RECOMP_OVERRIDE_IN(uniform_golf, 0x000FA2C4), RECOMP_ORIGINAL_IN(uniform_golf, 0x000FA2C4), 0x006752C4u, MSS_SEND_AS(28u))
