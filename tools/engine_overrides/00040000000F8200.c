#include "overrides.h"
#include <stdlib.h>

/*
 * Mario Party: Island Tour (EUR, 00040000000F8200) - the game draws every image itself (Super Mario 3D Land's way; below)
 *
 * Nd Cube's graphics system (its object gfx; 30 steps a second, the game waits for two refreshes a step) ends each step
 * in f_0010A7BC(gfx): the previous list waited for, the display buffers of the pictures it made bound (gfx+0x420
 * top left, +0x424 top right, +0x428 bottom: three of each, ids 1-3, 4-6, 7-9 in turn) and swapped (nngxSwapBuffers
 * 0x0011F1F8 called at 0x0010AABC), then f_001114A0(gfx+0x204) binds and runs the step's list (nngxRunCmdlist
 * 0x0029DA54 called at 0x00111540, not waited for).
 * At that run (lr 0x00111544), a step that is not redrawn (a start, a loading: no scene drawn) runs its own list once, waited for, its picture given to
 * the host's queue (native 54, r0 7). nngx
 * (the same code as A Link Between Worlds' and Mario Tennis Open's): its state 0x0048EE08, WaitCmdlistDone 0x002A72B8.
 */

enum {
    MPIT_G_NNGX = 0x0048EE08u, MPIT_RUN = 0x0029DA54u, MPIT_SENTINEL = 0x0029DA58u, MPIT_WAIT = 0x002A72B8u
};

static uint32_t g_mpit_reenter = 0u;

static inline int mpit_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MPIT_SENTINEL;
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
        if (ctx->r[15] == MPIT_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            if (gone) ctx->host->svc(ctx, 0xFEu);
            return 1;
        }
        /* the translated code came back for the host to carry on from r15 (calls nested too deep): carried on here */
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
static inline int mpit_call_arm(Context *ctx, uint32_t entry) { return mpit_call_arm_inner(ctx, entry); }

/* ---- The redraw (Super Mario 3D Land's way): the game's own render at every image ----
 * The frame (f_001067CC) runs the game (its profiler's "Animation", "App-Update", "Sys-Update", "Render-Update"), then
 * renders once (f_00106FC8, called at 0x00106AE4: "Pre-Render", then the layers' lists app+0x24 and +0x2C, each
 * object's vt[0xC] then vt[0x14]) into the bound list (nngx state +0x9C), empty before it; the step's end
 * (f_0010A7BC) runs that list (0x00111540). Here that render is made once per image: the images before the step's
 * last run, waited for, and shown at once (native 54, 7: the top screen's picture their transfer made), the list
 * put back empty; then the game's own render, run and shown at once the same way, and the step's end does not run it
 * again. The matrices sent through nw::gfx (0x00251C08 3x4, 0x00251C8C 4x4, and the same pair at 0x00282B04 /
 * 0x00282B40) are placed by the host at the image's time; the materials' values and the lights are placed where
 * the game reads them (native 82), the vertex arrays blended by the host (mode 12). As Mario Party: The Top 100's (the same engine, later). */
enum { MPIT_RENDER = 0x00106FC8u, MPIT_RENDER_RET = 0x00106AE8u, MPIT_HEADER = 0x60u, MPIT_CALLS = 1024 };
static uint32_t g_mpit_draw = 0u;  /* the render is under way: the matrices sent are the host's to place */
static uint32_t g_mpit_gen = 0u;   /* the render's number: the ranks below start again at each */
static uint32_t g_mpit_call_lr[MPIT_CALLS], g_mpit_call_gen[MPIT_CALLS], g_mpit_call_n[MPIT_CALLS];
/* A matrix copied on the stack has no address of its own: named by the call that sends it and its rank among that
 * call's in this render. shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
static uint32_t g_mpit_owner = 0u; /* whose matrix the immediate drawer's state holds (f_00273898) */
static uint32_t mpit_stack_name(Context *ctx, uint32_t lr) {
    if (lr == 0x0028B5A4u || lr == 0x0028B614u || lr == 0x00184CF8u || lr == 0x00184D78u) lr = (lr ^ g_mpit_owner) * 0x01000193u;
    else
    /* the objects the caller works on (its saved registers that point into the heap) name it too: an object appearing
       shifts the ranks, and a name by rank alone gave a new panel's label another panel's place between two steps
       (J2's label on J1's line); a name not found the step before only leaves the matrix at the step's own */
    for (uint32_t r = 4; r < 12u; ++r)
        if (ctx->r[r] >= 0x08000000u && ctx->r[r] < 0x10000000u) lr = (lr ^ ctx->r[r]) * 0x01000193u;
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (MPIT_CALLS - 1u)) {
        if (g_mpit_call_gen[h] != g_mpit_gen) g_mpit_call_gen[h] = g_mpit_gen, g_mpit_call_lr[h] = lr, g_mpit_call_n[h] = 0u;
        else if (g_mpit_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_mpit_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}
/* f_00273898(state, matrix): the immediate drawer's model matrix (texts, sprites, quads), copied into its state and sent
 * from there at the next draw: named by the object drawing (its matrix's address, r4 when that is on the stack) */
RECOMP_OVERRIDE(0x00273898) {
    const uint32_t from = ctx->r[1], who = ctx->r[4];
    const int stack = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u;
    g_mpit_owner = ((ctx->r[14] * 0x9E3779B1u) ^ (stack ? 0u : from)) * 0x01000193u ^ (who >= 0x08000000u && who < 0x10000000u ? who : 0u);
    CALL(RECOMP_ORIGINAL(0x00273898));
}
/* A matrix the game builds in one place for many objects (a scratch matrix: 0x080164F8 25 times a render, the menus'
 * panels and texts; 0x0058C28C 16 times) names none of them: placed by its address, every object took the value it held
 * at the last step and the menus came apart. An address sent twice in a render with other values is learned as such
 * and named from then on as a stack copy is (its call and rank). */
enum { MPIT_SEEN = 4096, MPIT_SCRATCH = 256 };
static uint32_t g_mpit_seen_addr[MPIT_SEEN], g_mpit_seen_gen[MPIT_SEEN], g_mpit_seen_sum[MPIT_SEEN];
static uint32_t g_mpit_scratch[MPIT_SCRATCH], g_mpit_scratch_n = 0u;
static int mpit_is_scratch(Context *ctx, uint32_t from, uint32_t words) {
    for (uint32_t i = 0; i < g_mpit_scratch_n; ++i) if (g_mpit_scratch[i] == from) return 1;
    uint32_t sum = 0u;
    for (uint32_t w = 0; w < words; ++w) sum = sum * 31u + mem_read32(ctx, from + w * 4u);
    uint32_t h = from * 2654435761u >> 20;
    for (uint32_t probe = 0; probe < 16u; ++probe, h = (h + 1u) & (MPIT_SEEN - 1u)) {
        if (g_mpit_seen_gen[h] != g_mpit_gen) { g_mpit_seen_gen[h] = g_mpit_gen, g_mpit_seen_addr[h] = from, g_mpit_seen_sum[h] = sum; return 0; }
        if (g_mpit_seen_addr[h] != from) continue;
        if (g_mpit_seen_sum[h] == sum) return 0;
        if (g_mpit_scratch_n < MPIT_SCRATCH) g_mpit_scratch[g_mpit_scratch_n++] = from;
        return 1;
    }
    return 0;
}
static void mpit_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1, uint32_t r2) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[12] = native;
    SVC(MPIT_RENDER, 0xF0u);
}
/* f_00251C08(to, from, header): a 3x4 matrix into the list; f_00251BD0(to, from): a bone's into the palette */
static void mpit_rows3(Context *ctx, uint32_t pc, uint32_t native, uint32_t keyed) {
    if (g_mpit_draw) {
        const uint32_t to = ctx->r[0], from = ctx->r[1], header = ctx->r[2], lr = ctx->r[14];
        uint32_t key = 0u;
        if (lr == 0x002075F4u) { /* f_00207038: the r5-th texture matrix of a material */
            key = ctx->r[6] + 0x16Cu + ctx->r[5] * 0x58u;
            if (!(mem_read32(ctx, key + 4u) & 0xFFu)) { /* from its scale, turn and scroll: as a scroll, round its texture too */
                ctx->r[3] = key;
                mpit_host(ctx, 82u, from, 12u, 0x100u);
                for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, to + (w == 3u ? 0u : 16u + (w & ~3u) * 4u - (w & 3u) * 4u), mem_read32(ctx, from + w * 4u));
                mem_write32(ctx, to + 4u, header);
                mpit_host(ctx, 69u, 0u, 0u, 0u);
                RETURN_TO(lr);
                return;
            }
        } else if (lr == 0x0028B5A4u || lr == 0x0028B614u || lr == 0x00184CF8u || lr == 0x00184D78u || (from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u) || mpit_is_scratch(ctx, from, 12u)) key = mpit_stack_name(ctx, lr);
        ctx->r[3] = key;
        ctx->r[12] = key ? keyed : native;
        SVC(pc, 0xF0u);
        if (ctx->r[12] != 0) { RETURN_TO(ctx->r[14]); return; }
    }
    if (pc == 0x00251C08u) CALL(RECOMP_ORIGINAL(0x00251C08));
    else if (pc == 0x00282B04u) CALL(RECOMP_ORIGINAL(0x00282B04));
    else CALL(RECOMP_ORIGINAL(0x00251BD0));
}
static void mpit_rows4(Context *ctx, uint32_t pc) {
    const uint32_t from = ctx->r[1];
    /* no keyed 4x4 native: one sent from the stack or from a scratch place (the texts' own, which vanished placed by
       their address) is the game's own, not placed */
    if (g_mpit_draw && !(from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u) && !mpit_is_scratch(ctx, from, 16u)) {
        ctx->r[12] = 22u;
        SVC(pc, 0xF0u);
        if (ctx->r[12] != 0) { RETURN_TO(ctx->r[14]); return; }
    }
    if (pc == 0x00251C8Cu) CALL(RECOMP_ORIGINAL(0x00251C8C));
    else CALL(RECOMP_ORIGINAL(0x00282B40));
}
RECOMP_OVERRIDE(0x00251BD0) { mpit_rows3(ctx, 0x00251BD0u, 27u, 78u); }
RECOMP_OVERRIDE(0x00251C08) { mpit_rows3(ctx, 0x00251C08u, 21u, 77u); }
RECOMP_OVERRIDE(0x00282B04) { mpit_rows3(ctx, 0x00282B04u, 21u, 77u); }
RECOMP_OVERRIDE(0x00251C8C) { mpit_rows4(ctx, 0x00251C8Cu); }
RECOMP_OVERRIDE(0x00282B40) { mpit_rows4(ctx, 0x00282B40u); }

/* f_00251B48(to, from): four floats into the list; from f_00207038 the scroll of a material's texture matrices that follow
 * the camera, on the stack: named by the material */
RECOMP_OVERRIDE(0x00251B48) {
    if (g_mpit_draw && ctx->r[14] == 0x00207650u) {
        const uint32_t to = ctx->r[0], from = ctx->r[1], lr = ctx->r[14];
        ctx->r[3] = ctx->r[6];
        mpit_host(ctx, 82u, from, 4u, 0x100u);
        for (uint32_t w = 0; w < 4u; ++w) mem_write32(ctx, to + 12u - w * 4u, mem_read32(ctx, from + w * 4u));
        mpit_host(ctx, 69u, 0u, 0u, 0u);
        RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x00251B48));
}
/* f_001EBBD0(state): the lights, turned by the camera's view ([state+0xA4]+0x148) into its space as they are sent: worked
 * out with the view at the image's time. Each camera placed once an image (native 68), its view put back after the call */
enum { MPIT_CAMS = 16, MPIT_LIGHTS = 0x001EBBD0u };
static uint32_t g_mpit_cam[MPIT_CAMS], g_mpit_cam_gen[MPIT_CAMS], g_mpit_cam_view[MPIT_CAMS][12], g_mpit_lights = 0u;
RECOMP_OVERRIDE(0x001EBBD0) {
    const uint32_t a0 = ctx->r[0], lr = ctx->r[14], cam = g_mpit_draw && !g_mpit_lights ? mem_read32(ctx, a0 + 0xA4u) : 0u;
    if (!cam) {
        CALL(RECOMP_ORIGINAL(0x001EBBD0));
        return;
    }
    const uint32_t view = cam + 0x148u, a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3];
    uint32_t i = 0u, own[12];
    while (i < MPIT_CAMS - 1u && g_mpit_cam_gen[i] == g_mpit_gen && g_mpit_cam[i] != cam) ++i;
    if (g_mpit_cam_gen[i] != g_mpit_gen || g_mpit_cam[i] != cam) {
        g_mpit_cam_gen[i] = g_mpit_gen, g_mpit_cam[i] = cam;
        ctx->r[3] = lr;
        mpit_host(ctx, 68u, 0u, 3u, view);
        for (uint32_t w = 0; w < 12u; ++w) g_mpit_cam_view[i][w] = mem_read32(ctx, view + w * 4u);
        mpit_host(ctx, 69u, 0u, 0u, 0u);
    }
    for (uint32_t w = 0; w < 12u; ++w) own[w] = mem_read32(ctx, view + w * 4u), mem_write32(ctx, view + w * 4u, g_mpit_cam_view[i][w]);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3;
    g_mpit_lights = 1u;
    const int ok = mpit_call_arm(ctx, MPIT_LIGHTS);
    g_mpit_lights = 0u;
    for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, view + w * 4u, own[w]);
    if (ok) RETURN_TO(lr);
}
/* a material sent (f_001F9818 and f_001F39CC(activator, state, material)): its colours (+0x24 of what holds them: floats,
 * then RGBA8 from +0xB0) on their way while its commands are made */
static uint32_t g_mpit_mat = 0u;
static int mpit_material(Context *ctx, uint32_t entry, uint32_t held) {
    uint32_t keep[4];
    for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
    const uint32_t colours = mem_read32(ctx, keep[2] + held) + 0x24u;
    mpit_host(ctx, 82u, colours, 44u, 2u);
    mpit_host(ctx, 82u, colours + 0xB0u, 11u, 1u);
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
    g_mpit_mat = 1u;
    const int ok = mpit_call_arm(ctx, entry);
    g_mpit_mat = 0u;
    mpit_host(ctx, 69u, 0u, 0u, 0u);
    mpit_host(ctx, 69u, 0u, 0u, 0u);
    return ok;
}
RECOMP_OVERRIDE(0x001F9818) {
    const uint32_t lr = ctx->r[14];
    if (!g_mpit_draw || g_mpit_mat) { CALL(RECOMP_ORIGINAL(0x001F9818)); }
    else if (mpit_material(ctx, 0x001F9818u, 8u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x001F39CC) {
    const uint32_t lr = ctx->r[14];
    if (!g_mpit_draw || g_mpit_mat) { CALL(RECOMP_ORIGINAL(0x001F39CC)); }
    else if (mpit_material(ctx, 0x001F39CCu, 0x30u)) RETURN_TO(lr);
}

/* f_001A6554(fade, draw info): the screen's fade, a plain quad of the colour +0x34 and the opacity +0x38 (float), sent
 * as a fixed attribute: the opacity at the image's time while it is drawn */
static uint32_t g_mpit_fade = 0u;
RECOMP_OVERRIDE(0x001A6554) {
    const uint32_t lr = ctx->r[14], a0 = ctx->r[0], a1 = ctx->r[1];
    if (!g_mpit_draw || g_mpit_fade) {
        CALL(RECOMP_ORIGINAL(0x001A6554));
        return;
    }
    mpit_host(ctx, 82u, a0 + 0x38u, 1u, 2u);
    ctx->r[0] = a0, ctx->r[1] = a1;
    g_mpit_fade = 1u;
    const int ok = mpit_call_arm(ctx, 0x001A6554u);
    g_mpit_fade = 0u;
    mpit_host(ctx, 69u, 0u, 0u, 0u);
    if (ok) RETURN_TO(lr);
}

/* a list run as the game's nngxRunCmdlist does, waited for, the picture its transfers made given to the host's queue */
static uint32_t g_mpit_ok = 0u;
static void mpit_image(Context *ctx, uint32_t cl) {
    g_mpit_ok = 0u;
    mem_write8(ctx, MPIT_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, MPIT_G_NNGX + 0x12u, 0u);
    g_mpit_reenter = 1u;
    int ok = mpit_call_arm(ctx, MPIT_RUN);
    if (ok) ok = mpit_call_arm(ctx, MPIT_WAIT);
    g_mpit_reenter = 0u;
    ctx->r[12] = 53u; /* subframe_end */
    SVC(MPIT_RENDER, 0xF0u);
    if (!ok) return;
    ctx->r[0] = 7u; /* the top screen's picture this list's transfer made */
    ctx->r[12] = 54u;
    SVC(MPIT_RENDER, 0xF0u);
    g_mpit_ok = 1u;
}


/* f_00106FC8(app): the step's render */
RECOMP_OVERRIDE(0x00106FC8) {
    const uint32_t saved_lr = ctx->r[14], app = ctx->r[0];
    const uint32_t cl = mem_read32(ctx, MPIT_G_NNGX + 0x9Cu);
    if (saved_lr != MPIT_RENDER_RET || !cl || mem_read32(ctx, cl + 0xCu) || mem_read32(ctx, cl + 0x20u) ||
        mem_read8(ctx, MPIT_G_NNGX + 0x11u)) {
        CALL(RECOMP_ORIGINAL(0x00106FC8));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(MPIT_RENDER, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = app, ctx->r[14] = saved_lr;
    if (!enabled) {
        CALL(RECOMP_ORIGINAL(0x00106FC8));
        return;
    }
    ctx->r[0] = 12u; /* the game draws every image; the host blends the vertex arrays alone */
    ctx->r[12] = 51u;
    SVC(MPIT_RENDER, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t keep_r[16], keep_vfp[32];
    const uint8_t keep_n = ctx->n, keep_z = ctx->z, keep_c = ctx->c, keep_v = ctx->v;
    for (uint32_t i = 0; i < 16u; ++i) keep_r[i] = ctx->r[i];
    for (uint32_t i = 0; i < 32u; ++i) keep_vfp[i] = ctx->vfp[i];
    uint32_t header[MPIT_HEADER / 4u];
    for (uint32_t w = 0; w < MPIT_HEADER / 4u; ++w) header[w] = mem_read32(ctx, cl + w * 4u);
    const uint8_t saved_18 = mem_read8(ctx, MPIT_G_NNGX + 0x18u);
    /* the immediate drawer (texts, quads, the meadows): its vertices of the step, taken one after the
       other (f_0026246C: state+0x28, +0x30 the bytes used). Each image draws from where the step began: left to grow,
       they ran over the other step's and over the quads' indices behind, and the meadow broke into black shards */
    const uint32_t drawer = mem_read32(ctx, 0x00444D40u), used = drawer ? mem_read32(ctx, drawer + 0x30u) : 0u;

    for (uint32_t sub = 0;; ++sub) {
        const uint32_t last = sub + 1u >= sub_count;
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(MPIT_RENDER, 0xF0u);
        for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep_r[i];
        for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
        ctx->n = keep_n, ctx->z = keep_z, ctx->c = keep_c, ctx->v = keep_v;
        ctx->r[0] = app;
        g_mpit_draw = 1u, ++g_mpit_gen;
        int ok = mpit_call_arm(ctx, MPIT_RENDER);
        g_mpit_draw = 0u;
        if (ok) mpit_image(ctx, cl), ok = (int)g_mpit_ok;
        if (!ok) return;
        if (last) break;
        /* the list empty again for the next image, as it was before the render */
        for (uint32_t w = 0; w < MPIT_HEADER / 4u; ++w) mem_write32(ctx, cl + w * 4u, header[w]);
        mem_write8(ctx, MPIT_G_NNGX + 0x18u, saved_18);
        if (drawer) mem_write32(ctx, drawer + 0x30u, used);
        mem_write8(ctx, MPIT_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MPIT_G_NNGX + 0x12u, 0u);
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(MPIT_RENDER, 0xF0u);
        if (ctx->r[2] && sub + 2u < sub_count) sub = sub_count - 2u;
    }
    for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x0029DA54) {
    const uint32_t saved_lr = ctx->r[14], cl = mem_read32(ctx, MPIT_G_NNGX + 0x9Cu); /* no argument: the list bound */
    if (g_mpit_reenter || saved_lr != 0x00111544u) {
        CALL(RECOMP_ORIGINAL(0x0029DA54));
        return;
    }

    uint32_t keep[10]; /* r4-r13 of the caller, as they came */
    for (uint32_t w = 0; w < 10u; ++w) keep[w] = ctx->r[4 + w];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0029DA54u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    /* run already (+0x24 its next request, +0x28 those done): the step's last image, shown after its render */
    if (!enabled || !cl || mem_read8(ctx, MPIT_G_NNGX + 0x11u) || mem_read32(ctx, cl + 0x24u) || mem_read32(ctx, cl + 0x28u) ||
        !mem_read32(ctx, cl + 0x20u)) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0029DA54));
        return;
    }
    mpit_image(ctx, cl); /* the game's own image, shown once */
    if (!g_mpit_ok) return;
    for (uint32_t w = 0; w < 10u; ++w) ctx->r[4 + w] = keep[w];
    RETURN_TO(saved_lr);
}

/* nw::lyt's Layout::Draw (0x0024DF90: r0 the drawer, r1 the layout, r2 the draw info; Super Mario 3D Land's
 * 0x002B8038), reached from 0x00268C38 once the layout's panes are calculated: its panes placed between two steps as
 * the 3D scene is (natives 64 and 65). The panes are calculated again at each image from the step's state: without it
 * the menus, the dialog boxes (Toad's, closing, half its size a step) and the boards' panels moved once a step. */
static uint32_t g_mpit_layout = 0u;
RECOMP_OVERRIDE(0x0024DF90) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    if (g_mpit_layout) {
        CALL(RECOMP_ORIGINAL(0x0024DF90));
        return;
    }
    ctx->r[0] = a1; /* the layout: its root pane at +0x10 */
    ctx->r[1] = 0u;
    ctx->r[12] = 64u;
    SVC(0x0024DF90u, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    g_mpit_layout = 1u;
    const int ok = mpit_call_arm(ctx, 0x0024DF90u);
    g_mpit_layout = 0u;
    const uint32_t result = ctx->r[0];
    ctx->r[12] = 65u; /* the panes as the game left them */
    SVC(0x0024DF90u, 0xF0u);
    ctx->r[0] = result;
    if (ok) RETURN_TO(lr);
}
