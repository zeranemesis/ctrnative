#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/*
 * Mario & Sonic at the Rio 2016 Olympic Games (EUR, 000400000017E300) - the game draws every image itself (Super Mario 3D
 * Land's way: the redraw below).
 *
 * SEGA's engine, the same family as the London 2012 one (0004000000054900.c), on nngx's state 0x008C81B8 (+0x11 running,
 * +0x12, +0x18, +0x9C the bound list, +0xA0 the list run; +0x154/+0x158 the refresh counts of the top/bottom screen).
 * The list is run by the refresh's event: the callback f_0026B2A8(display) (registered by 0x00240630 for the event
 * 0x402 through 0x007186EC) clears its bit of the flags 0x008A8B90 (f_006201B0) and, when both are clear, tail-calls
 * nngxRunCmdlist (0x00718614, the bound list); the lists alternate (two objects) and carry the display transfers
 * (request kind 3). nngxWaitCmdlistDone 0x00111428.
 * A step with no redraw (a start, a loading: the scene's draw not called) runs its own list once, its picture shown at
 * its end (native 54, r0 7).
 */

enum { MSR_G_NNGX = 0x008C81B8u, MSR_SENTINEL = 0x00718610u };

static inline int msr_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MSR_SENTINEL;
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
        if (ctx->r[15] == MSR_SENTINEL && !ctx->thumb) {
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
static inline int msr_call_arm(Context *ctx, uint32_t entry) { return msr_call_arm_inner(ctx, entry); }

enum { MSR_REQ_WORDS = 7 };
/* ---- The redraw (Super Mario 3D Land's way): the game's own top screen draw at every image ----
 * f_00240790(scene) (the scene's frame, virtual) runs the step (0x00618F3C), then draws the top screen f_006191F4 (called
 * at 0x002407B4) and the bottom one f_006190C4 (its tail call, unless scene+0x355A) into the bound list (nngx +0x9C).
 * Here the step's own image is drawn where the console draws it; then, right after it (room left for the bottom
 * screen's draw), the top screen is drawn again for each image before it, past the step's own commands in the list's buffer (the game's cursor 0x0088A40C
 * is ahead of the list's own count: the later of the two), its requests kept, then all put back as the step's own draws
 * left it (the scene's commands the draw builds outside the list copied with them: below). The camera's matrices are
 * sent into each image's list (f_00204F18 leaves them out when the list was last given that camera). At the list's run
 * by the refresh's event (lr 0x0026B2B4), its first request (the bottom screen's picture of the list before copied out
 * of the color buffer) runs first; then those images are run from their requests
 * (native 80: none of their interrupts given to the game, as the console never drew them) and shown (native 54, 7);
 * the step's own list then runs as the game's, its picture shown at the end of its last request (or at the next draw).
 * The host places each matrix the game sends (nw::gfx 3x4/4x4: 0x0012FD68/0x0012FDEC, 0x00148E08/0x00148E44, bones
 * 0x0012FD30; one from the stack or a scratch place named by its call and the caller's objects) where it
 * is at the image's time, and blends what the list holds besides (mode 12). As Pokemon Rumble World's. */
enum { RIO_TOP = 0x006191F4u, RIO_TOP_LR = 0x002407B8u, RIO_CURSOR = 0x0088A40Cu, RIO_WAIT = 0x00111428u,
       RIO_HEADER = 0x60u, RIO_GAP = 0x18000u /* the bottom screen's draw, before one was measured */, RIO_REQS = 64, RIO_IMAGES = 8, RIO_SEEN = 4096, RIO_WORK = 0x400000, RIO_SCRATCH = 256 };
static uint32_t g_rio_draw = 0u;    /* a top screen's draw is under way: the matrices sent are the host's to place */
static uint32_t g_rio_inner = 0u;   /* the override's own call of the top screen's draw */
static uint32_t g_rio_step = 0u;    /* the step's own top screen drawn here: its images before it drawn right after it */
static uint32_t g_rio_count = 1u;
static uint32_t g_rio_first_at = 0u; /* where the added images' commands begin in the list's buffer */
static uint32_t g_rio_used = 0u;     /* where the step's own top screen's end */
static uint32_t g_rio_gap = RIO_GAP; /* room left between them for the bottom screen's: what it took lately and a little more */
static uint32_t g_rio_own = 0u;     /* the step's own list run: its picture still to show */
static uint32_t g_rio_list = 0u;
static uint32_t g_rio_run = 0u;     /* that list */
static uint32_t g_rio_gen = 0u;
static uint32_t g_rio_kept[RIO_IMAGES][RIO_REQS * MSR_REQ_WORDS], g_rio_kept_n[RIO_IMAGES], g_rio_pending = 0u;
static uint32_t g_rio_moved_from[RIO_REQS];
static uint32_t g_rio_other = 0u; /* the list of the step before, when another: run and waited for (its picture shown at this
                                     step's top screen's draw), its buffer's second half free till the game's next draw */

/* names of the matrices that have no address of their own (a copy on the stack, or a scratch place the game builds
 * many objects' matrices in, one after the other): the call that sends it and the objects the caller works on (its
 * saved registers into the heap). Sent again under one name in a draw, it was always the same matrix */
static uint32_t rio_stack_name(Context *ctx, uint32_t lr) {
    for (uint32_t r = 4; r < 12u; ++r)
        if (ctx->r[r] >= 0x08000000u && ctx->r[r] < 0x10000000u) lr = (lr ^ ctx->r[r]) * 0x01000193u;
    const uint32_t name = lr * 0x9E3779B1u;
    return name ? name : 1u;
}
static uint32_t g_rio_seen_addr[RIO_SEEN], g_rio_seen_gen[RIO_SEEN], g_rio_seen_sum[RIO_SEEN];
static uint32_t g_rio_scratch[RIO_SCRATCH], g_rio_scratch_n = 0u;
static int rio_is_scratch(Context *ctx, uint32_t from, uint32_t words) {
    for (uint32_t i = 0; i < g_rio_scratch_n; ++i) if (g_rio_scratch[i] == from) return 1;
    uint32_t sum = words;
    for (uint32_t w = 0; w < words; ++w) sum = sum * 31u + mem_read32(ctx, from + w * 4u);
    uint32_t h = from * 2654435761u >> 20;
    for (uint32_t probe = 0; probe < 16u; ++probe, h = (h + 1u) & (RIO_SEEN - 1u)) {
        if (g_rio_seen_gen[h] != g_rio_gen) { g_rio_seen_gen[h] = g_rio_gen, g_rio_seen_addr[h] = from, g_rio_seen_sum[h] = sum; return 0; }
        if (g_rio_seen_addr[h] != from) continue;
        if (g_rio_seen_sum[h] == sum) return 0;
        if (g_rio_scratch_n < RIO_SCRATCH) g_rio_scratch[g_rio_scratch_n++] = from;
        return 1;
    }
    return 0;
}
static int rio_on_stack(Context *ctx, uint32_t from) { return from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u; }
static void rio_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1, uint32_t r2) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[12] = native;
    SVC(RIO_TOP, 0xF0u);
}
/* f_0060F9E4(shader, model, projection): the engine's own primitives (lines, gauges, flares), their model matrix made on
 * the stack: named by the call that asks for them and the objects it works on */
static uint32_t g_rio_prim = 0u;
RECOMP_OVERRIDE(0x0060F9E4) {
    uint32_t lr = ctx->r[14];
    if (lr == 0x00629738u) lr ^= mem_read32(ctx, ctx->r[13] + 0x44u) * 31u; /* f_006296AC, its caller's */
    g_rio_prim = lr;
    for (uint32_t r = 4; r < 12u; ++r)
        if (ctx->r[r] >= 0x08000000u && ctx->r[r] < 0x10000000u) g_rio_prim = (g_rio_prim ^ ctx->r[r]) * 0x01000193u;
    CALL(RECOMP_ORIGINAL(0x0060F9E4));
}
/* f_0012FD68(to, from, header): a 3x4 matrix into the list; f_0012FD30(to, from): a bone's into the palette */
static void rio_rows3(Context *ctx, uint32_t pc, uint32_t native, uint32_t keyed) {
    if (g_rio_draw) {
        const uint32_t to = ctx->r[0], from = ctx->r[1], header = ctx->r[2], lr = ctx->r[14];
        uint32_t key = 0u;
        if (lr == 0x0021D358u) { /* f_0021CD9C: the r5-th texture matrix of a material */
            key = ctx->r[6] + 0x16Cu + ctx->r[5] * 0x58u;
            if (!(mem_read32(ctx, key + 4u) & 0xFFu)) { /* from its scale, turn and scroll: as a scroll, round its texture too */
                ctx->r[3] = key;
                rio_host(ctx, 82u, from, 12u, 0x100u);
                for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, to + (w == 3u ? 0u : 16u + (w & ~3u) * 4u - (w & 3u) * 4u), mem_read32(ctx, from + w * 4u));
                mem_write32(ctx, to + 4u, header);
                rio_host(ctx, 69u, 0u, 0u, 0u);
                RETURN_TO(lr);
                return;
            }
        } else if (rio_on_stack(ctx, from) || rio_is_scratch(ctx, from, 12u)) key = rio_stack_name(ctx, lr == 0x0060EFD4u ? g_rio_prim : lr);
        ctx->r[3] = key;
        ctx->r[12] = key ? keyed : native;
        SVC(pc, 0xF0u);
        if (ctx->r[12] != 0) { RETURN_TO(ctx->r[14]); return; }
    }
    if (pc == 0x0012FD68u) CALL(RECOMP_ORIGINAL(0x0012FD68));
    else if (pc == 0x00148E08u) CALL(RECOMP_ORIGINAL(0x00148E08));
    else CALL(RECOMP_ORIGINAL(0x0012FD30));
}
static void rio_rows4(Context *ctx, uint32_t pc) {
    const uint32_t from = ctx->r[1];
    /* no keyed 4x4 native: one from the stack or a scratch place stays the game's own */
    if (g_rio_draw && !rio_on_stack(ctx, from) && !rio_is_scratch(ctx, from, 16u)) {
        ctx->r[12] = 22u;
        SVC(pc, 0xF0u);
        if (ctx->r[12] != 0) { RETURN_TO(ctx->r[14]); return; }
    }
    if (pc == 0x0012FDECu) CALL(RECOMP_ORIGINAL(0x0012FDEC));
    else CALL(RECOMP_ORIGINAL(0x00148E44));
}
/* f_00204F18(state, camera, force): a camera's view (+0x148) and projection (+0x1A8) into the list, unless it is the one
 * the list was last given (state+0x28): each image of the redraw starts a list of its own, so it is always sent there */
RECOMP_OVERRIDE(0x00204F18) {
    if (g_rio_draw) ctx->r[2] = 1u;
    CALL(RECOMP_ORIGINAL(0x00204F18));
}
RECOMP_OVERRIDE(0x0012FD30) { rio_rows3(ctx, 0x0012FD30u, 27u, 78u); }
RECOMP_OVERRIDE(0x0012FD68) { rio_rows3(ctx, 0x0012FD68u, 21u, 77u); }
RECOMP_OVERRIDE(0x00148E08) { rio_rows3(ctx, 0x00148E08u, 21u, 77u); }
RECOMP_OVERRIDE(0x0012FDEC) { rio_rows4(ctx, 0x0012FDECu); }
RECOMP_OVERRIDE(0x00148E44) { rio_rows4(ctx, 0x00148E44u); }

/* f_0012FCA8(to, from): four floats into the list; from f_0021CD9C the scroll of a material's texture matrices that follow
 * the camera, on the stack: named by the material */
RECOMP_OVERRIDE(0x0012FCA8) {
    if (g_rio_draw && ctx->r[14] == 0x0021D3B4u) {
        const uint32_t to = ctx->r[0], from = ctx->r[1], lr = ctx->r[14];
        ctx->r[3] = ctx->r[6];
        rio_host(ctx, 82u, from, 4u, 0x100u);
        for (uint32_t w = 0; w < 4u; ++w) mem_write32(ctx, to + 12u - w * 4u, mem_read32(ctx, from + w * 4u));
        rio_host(ctx, 69u, 0u, 0u, 0u);
        RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x0012FCA8));
}
/* f_00206100(state): the lights, turned by the camera's view ([state+0xA4]+0x148) into its space as they are sent: worked
 * out with the view at the image's time. Each camera placed once an image (native 68), its view put back after the call */
enum { RIO_CAMS = 16, RIO_LIGHTS = 0x00206100u };
static uint32_t g_rio_cam[RIO_CAMS], g_rio_cam_gen[RIO_CAMS], g_rio_cam_view[RIO_CAMS][12], g_rio_lights = 0u;
RECOMP_OVERRIDE(0x00206100) {
    const uint32_t a0 = ctx->r[0], lr = ctx->r[14], cam = g_rio_draw && !g_rio_lights ? mem_read32(ctx, a0 + 0xA4u) : 0u;
    if (!cam) {
        CALL(RECOMP_ORIGINAL(0x00206100));
        return;
    }
    const uint32_t view = cam + 0x148u, a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3];
    uint32_t i = 0u, own[12];
    while (i < RIO_CAMS - 1u && g_rio_cam_gen[i] == g_rio_gen && g_rio_cam[i] != cam) ++i;
    if (g_rio_cam_gen[i] != g_rio_gen || g_rio_cam[i] != cam) {
        g_rio_cam_gen[i] = g_rio_gen, g_rio_cam[i] = cam;
        ctx->r[3] = lr;
        rio_host(ctx, 68u, 0u, 3u, view);
        for (uint32_t w = 0; w < 12u; ++w) g_rio_cam_view[i][w] = mem_read32(ctx, view + w * 4u);
        rio_host(ctx, 69u, 0u, 0u, 0u);
    }
    for (uint32_t w = 0; w < 12u; ++w) own[w] = mem_read32(ctx, view + w * 4u), mem_write32(ctx, view + w * 4u, g_rio_cam_view[i][w]);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3;
    g_rio_lights = 1u;
    const int ok = msr_call_arm(ctx, RIO_LIGHTS);
    g_rio_lights = 0u;
    for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, view + w * 4u, own[w]);
    if (ok) RETURN_TO(lr);
}
/* a material sent (f_002104A0 and f_0020BD4C(activator, state, material)): its colours (+0x24 of what holds them: floats,
 * then RGBA8 from +0xB0) on their way while its commands are made */
static uint32_t g_rio_mat = 0u;
static int rio_material(Context *ctx, uint32_t entry, uint32_t held) {
    uint32_t keep[4];
    for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
    const uint32_t colours = mem_read32(ctx, keep[2] + held) + 0x24u;
    rio_host(ctx, 82u, colours, 44u, 2u);
    rio_host(ctx, 82u, colours + 0xB0u, 11u, 1u);
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
    g_rio_mat = 1u;
    const int ok = msr_call_arm(ctx, entry);
    g_rio_mat = 0u;
    rio_host(ctx, 69u, 0u, 0u, 0u);
    rio_host(ctx, 69u, 0u, 0u, 0u);
    return ok;
}
RECOMP_OVERRIDE(0x002104A0) {
    const uint32_t lr = ctx->r[14];
    if (!g_rio_draw || g_rio_mat) { CALL(RECOMP_ORIGINAL(0x002104A0)); }
    else if (rio_material(ctx, 0x002104A0u, 8u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x0020BD4C) {
    const uint32_t lr = ctx->r[14];
    if (!g_rio_draw || g_rio_mat) { CALL(RECOMP_ORIGINAL(0x0020BD4C)); }
    else if (rio_material(ctx, 0x0020BD4Cu, 0x30u)) RETURN_TO(lr);
}

/* The effects (nn::eft): f_001F8D2C(renderer, to, emitter, 1, view) writes an emitter's particles into the list at each
 * draw, f_001F8FF4 its children's; a block each of [0x008B9CC8] vec4 in the order of the emitter's list (from +0xE0 / +0xE4,
 * the next at +0x14C). Each block on its way by its particle's address, but the step it is born in (its age +4 back) */
enum { RIO_PARTICLES = 2048 };
static uint32_t g_rio_steps = 0u, g_rio_eft = 0u, g_rio_anim_n = 0u, g_rio_moved_n = 0u, g_rio_adding = 0u;
static struct { uint32_t at, step, age, born; } g_rio_particle[RIO_PARTICLES];
static int rio_born(Context *ctx, uint32_t p) {
    const uint32_t age = mem_read32(ctx, p + 4u);
    uint32_t h = p * 2654435761u >> 21;
    for (uint32_t probe = 0; probe < 16u; ++probe, h = (h + 1u) & (RIO_PARTICLES - 1u)) {
        if (g_rio_particle[h].at != p && g_rio_particle[h].at && g_rio_steps - g_rio_particle[h].step < 2u) continue;
        if (g_rio_particle[h].at != p || g_rio_particle[h].step != g_rio_steps) {
            g_rio_particle[h].born = g_rio_particle[h].at != p || g_rio_steps - g_rio_particle[h].step != 1u || age < g_rio_particle[h].age;
            g_rio_particle[h].at = p, g_rio_particle[h].step = g_rio_steps, g_rio_particle[h].age = age;
        }
        return g_rio_particle[h].born;
    }
    return 1;
}
static void rio_effects(Context *ctx, uint32_t entry, uint32_t first) {
    const uint32_t lr = ctx->r[14], emitter = ctx->r[2];
    uint32_t at = ctx->r[1];
    g_rio_eft = 1u;
    const int ok = msr_call_arm(ctx, entry);
    g_rio_eft = 0u;
    if (!ok) return;
    const uint32_t end = ctx->r[0], words = mem_read32(ctx, 0x008B9CC8u) * 4u;
    uint32_t p = mem_read32(ctx, emitter + first);
    while (p && words && words < 64u && at + 16u <= end) {
        const uint32_t header = mem_read32(ctx, at + 4u), next = mem_read32(ctx, at + 12u);
        if (header == 0x000F02C0u && mem_read32(ctx, at) >> 31 && (next & 0xFFFFu) == 0x02C1u && (next >> 20 & 0xFFu) + 1u == words) {
            uint32_t placed[64];
            const int born = rio_born(ctx, p);
            ctx->r[3] = p;
            rio_host(ctx, 82u, at + 8u, words + 1u, 0x102u); /* the second header among them: the same at each step */
            for (uint32_t w = 0; w <= words; ++w) placed[w] = mem_read32(ctx, at + 8u + w * 4u);
            rio_host(ctx, 69u, 0u, 0u, 0u);
            for (uint32_t w = 0; w <= words && !born; ++w) mem_write32(ctx, at + 8u + w * 4u, placed[w]);
            p = mem_read32(ctx, p + 0x14Cu);
        }
        at += 8u + (((header >> 20 & 0xFFu) + 1u) & ~1u) * 4u;
    }
    ctx->r[0] = end;
    RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x001F8D2C) {
    if (!g_rio_draw || g_rio_eft) { CALL(RECOMP_ORIGINAL(0x001F8D2C)); }
    else rio_effects(ctx, 0x001F8D2Cu, 0xE0u);
}
RECOMP_OVERRIDE(0x001F8FF4) {
    if (!g_rio_draw || g_rio_eft) { CALL(RECOMP_ORIGINAL(0x001F8FF4)); }
    else rio_effects(ctx, 0x001F8FF4u, 0xE4u);
}
/* f_001F44D8(system, to, eye): the effects' eye, three floats on the stack of f_00611308(system, group, ...) */
RECOMP_OVERRIDE(0x001F44D8) {
    if (g_rio_draw && ctx->r[14] == 0x00611360u) {
        const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], eye = ctx->r[2];
        uint32_t placed[3];
        ctx->r[3] = ctx->r[5] ^ (ctx->r[6] + 1u);
        rio_host(ctx, 82u, eye, 3u, 0x102u);
        for (uint32_t w = 0; w < 3u; ++w) placed[w] = mem_read32(ctx, eye + w * 4u);
        rio_host(ctx, 69u, 0u, 0u, 0u);
        for (uint32_t w = 0; w < 3u; ++w) mem_write32(ctx, eye + w * 4u, placed[w]);
        ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = eye, ctx->r[14] = 0x00611360u;
    }
    CALL(RECOMP_ORIGINAL(0x001F44D8));
}

/* a request of the list as the GPU queue's own (id, its 7 words); 0: not one of the known ones (Rumble World's) */
static int rio_job(const uint32_t *r, uint32_t *j) {
    for (uint32_t w = 0; w < 8u; ++w) j[w] = 0u;
    switch (r[0] & 0xFFu) {
    case 1u:
        j[0] = 0x01u, j[1] = r[1], j[2] = r[2];
        return 1;
    case 2u:
        j[0] = 0x02u;
        j[1] = r[1], j[2] = r[2], j[3] = r[1] ? r[1] + (r[3] & 0x7FFFFFu) : 0u;
        j[4] = r[4], j[5] = r[5], j[6] = r[4] ? r[4] + (r[6] & 0x7FFFFFu) : 0u;
        j[7] = (r[1] ? 1u | (r[3] >> 23) << 8 : 0u) | (r[4] ? 1u | (r[6] >> 23) << 8 : 0u) << 16;
        return 1;
    case 3u: { /* the flags from its mode, as the game's own (0x0012FB4C) */
        const uint32_t m = r[5];
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4];
        j[5] = (m >> 6 & 1u) | (m << 8 & 0x700u) | (m << 9 & 0x7000u) | (m << 17 & 0x3000000u) | (m << 7 & 0x10000u) |
               (m >> 9 & 2u) | (m >> 6 & 0x20u) |
               ((r[4] & 0xFFFFu) >= (r[3] & 0xFFFFu) && r[4] >> 16 >= r[3] >> 16 ? 0u : 4u);
        return 1;
    }
    case 4u: /* a texture's copy (0x0012FC00): the depth of field of the close views */
        j[0] = 0x04u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = r[5];
        j[6] = 8u | ((r[4] & 0xFFFFu) || (r[5] & 0xFFFFu) ? 4u : 0u);
        return 1;
    }
    return 0;
}
/* the jobs of an image before the last: its requests up to its top screen's first picture (and the fill after it); the
 * right eye's after it only with the 3D slider up; 0: not the kind laid out, or no top screen's picture */
static uint32_t g_rio_jobs[RIO_REQS][8];
static uint32_t rio_jobs(Context *ctx, const uint32_t *reqs, uint32_t n) {
    uint32_t nj = 0u, tops = 0u;
    const int eye3d = mem_read32(ctx, 0x1FF81080u) != 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = reqs + i * MSR_REQ_WORDS;
        const int transfer = (r[0] & 0xFFu) == 3u, top = transfer && (r[4] >> 16) == 0x0190u;
        if (transfer && (r[4] >> 16) == 0x0140u) continue; /* the bottom screen's */
        if (tops && !eye3d && (r[0] & 0xFFu) != 2u) { /* the right eye's, never seen with the slider down */
            if (top) break;
            continue;
        }
        if (!rio_job(r, g_rio_jobs[nj])) return 0u;
        ++nj;
        tops += top;
    }
    return tops ? nj : 0u;
}

/* the step's own picture shown, once its list is done (the game's next draw waits for it) */
static void rio_show_own(Context *ctx, uint32_t pc) {
    g_rio_own = 0u;
    ctx->r[12] = 53u; /* subframe_end */
    ctx->r[15] = pc;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = 7u;
    ctx->r[12] = 54u;
    ctx->r[15] = pc;
    ctx->host->svc(ctx, 0xF0u);
}


/* The scene's commands are built by each top screen's draw into one of two buffers (heap, three objects of 0x38 bytes:
 * two block ids, +8 the one in use, +0x1C its id, +0x30 its place, 0x22B50 bytes in the 100 m), turned at every draw.
 * Each added draw starts from them as the step's own draw left them, so builds into the buffer the step's own image does
 * not use; that buffer, built again by the next added draw, is copied past the image's own commands (above), and they
 * are left as the step's own draw left them. (Turned once more by each added draw, Mario's pose went back and forth.)
 * Learning, at the redraw's first step and again when they no longer turn: the data section and the heap's mapped part
 * read before and after the step's own draw and after the first added one; a word the own draw changed and the added
 * one put back is one of them. */
enum { RIO_WATCH = 64 };
static const uint32_t g_rio_area[][2] = {{0x00756000u, 0x0090B000u}, {0x08000000u, 0x095B5000u}};
static uint32_t *g_rio_snap[3][2];
static uint32_t g_rio_toggle[RIO_WATCH], g_rio_toggle_n = 0u;
static uint32_t g_rio_toggle_v0[RIO_WATCH], g_rio_toggle_v1[RIO_WATCH];
static uint32_t g_rio_learn = 0u; /* 1: learning this step (the snapshots taken) */
static int g_rio_known = 0;
static uint32_t g_rio_mapped[2]; /* the words of each area mapped at the first snapshot (the heap grows while booting) */
/* the end of the mapped block from address on (the console's QueryMemory), else address */
static uint32_t rio_mapped_end(Context *ctx, uint32_t address) {
    uint32_t keep[6];
    for (uint32_t i = 0; i < 6u; ++i) keep[i] = ctx->r[i];
    const uint32_t pc = ctx->r[15];
    ctx->r[2] = address;
    ctx->host->svc(ctx, 0x02u);
    const uint32_t end = ctx->r[4] ? ctx->r[1] + ctx->r[2] : address;
    for (uint32_t i = 0; i < 6u; ++i) ctx->r[i] = keep[i];
    ctx->r[15] = pc;
    return end;
}
static void rio_snap(Context *ctx, int k) {
    for (int r = 0; r < 2; ++r) {
        const uint32_t n = (g_rio_area[r][1] - g_rio_area[r][0]) / 4u;
        if (k == 0) {
            uint32_t at = g_rio_area[r][0];
            while (at < g_rio_area[r][1]) {
                const uint32_t end = rio_mapped_end(ctx, at);
                if (end <= at) break;
                at = end;
            }
            g_rio_mapped[r] = ((at < g_rio_area[r][1] ? at : g_rio_area[r][1]) - g_rio_area[r][0]) / 4u;
        }
        if (!g_rio_snap[k][r]) g_rio_snap[k][r] = (uint32_t *)calloc(n, 4u);
        if (!g_rio_snap[k][r]) return;
        for (uint32_t i = 0; i < g_rio_mapped[r]; ++i) g_rio_snap[k][r][i] = mem_read32(ctx, g_rio_area[r][0] + i * 4u);
    }
}
static void rio_learned(void) {
    g_rio_toggle_n = 0u;
    for (int r = 0; r < 2; ++r) {
        const uint32_t n = g_rio_mapped[r];
        if (!g_rio_snap[0][r] || !g_rio_snap[1][r] || !g_rio_snap[2][r]) return;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t v0 = g_rio_snap[0][r][i], v1 = g_rio_snap[1][r][i], v2 = g_rio_snap[2][r][i];
            if (v1 == v0) continue;
            if (v2 == v0 && g_rio_toggle_n < RIO_WATCH) g_rio_toggle[g_rio_toggle_n++] = g_rio_area[r][0] + i * 4u;
        }
    }
    for (int k = 0; k < 3; ++k)
        for (int r = 0; r < 2; ++r) free(g_rio_snap[k][r]), g_rio_snap[k][r] = 0;
    g_rio_known = g_rio_toggle_n > 0u;
}

/* The 2D pictures (texts, icons, panels, the coloured quads of the transitions): f_002628CC / f_00262E90(this, r1 = the
 * quads, r2 = how many, ...), each quad its four corners' colours at +4 (bytes: the host blends no such array) and its
 * corners at +0x60 (8 or 12 floats). Both placed at the image's time while the draw copies them (native 82), then put back. */
enum { RIO_PICS = 256 };
static void rio_pictures(Context *ctx, uint32_t entry, uint32_t size, uint32_t floats) {
    uint32_t keep[4];
    for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
    const uint32_t lr = ctx->r[14], n = keep[2] < RIO_PICS ? keep[2] : RIO_PICS;
    for (uint32_t i = 0; i < n; ++i) {
        rio_host(ctx, 82u, keep[1] + i * size + 4u, 4u, 1u);
        rio_host(ctx, 82u, keep[1] + i * size + 0x60u, floats, 2u);
    }
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
    const int ok = msr_call_arm(ctx, entry);
    for (uint32_t i = 0; i < 2u * n; ++i) rio_host(ctx, 69u, 0u, 0u, 0u);
    if (ok) RETURN_TO(lr);
}
static uint32_t g_rio_pic = 0u; /* the function below called from rio_pictures */
/* Those pictures' vertices (f_0060F504(bytes) their room, f_0060F5C8(vertices, count) and its like their draw): the last one drawn twice every
 * other step, a triangle of no area, so that the host's blend of the vertex arrays never pairs them with the step before's:
 * it placed them a second time, and slid the pictures of a counter's figures or of a flickering text one over the other */
static uint32_t g_rio_quad = 0u, g_rio_quad_bytes = 0u;
RECOMP_OVERRIDE(0x0060F504) {
    const uint32_t bytes = ctx->r[0], place = mem_read32(ctx, 0x0088A7A4u);
    g_rio_quad = g_rio_draw && g_rio_pic && (g_rio_steps & 1u) ? place : 0u, g_rio_quad_bytes = bytes;
    mem_write32(ctx, 0x0088A7A4u, place + bytes + (g_rio_quad ? 0x20u : 0u));
    ctx->r[0] = place;
    RETURN_TO(ctx->r[14]);
}
static void rio_quad(Context *ctx) {
    const uint32_t at = ctx->r[0], n = ctx->r[1], size = at == g_rio_quad && n ? g_rio_quad_bytes / n : 0u;
    if (g_rio_quad && size && size <= 0x20u && size * n == g_rio_quad_bytes) {
        for (uint32_t w = 0; w < size; w += 4u) mem_write32(ctx, at + n * size + w, mem_read32(ctx, at + (n - 1u) * size + w));
        ctx->r[1] = n + 1u;
    }
    g_rio_quad = 0u;
}
RECOMP_OVERRIDE(0x0060F5C8) { rio_quad(ctx); CALL(RECOMP_ORIGINAL(0x0060F5C8)); }
RECOMP_OVERRIDE(0x0060F634) { rio_quad(ctx); CALL(RECOMP_ORIGINAL(0x0060F634)); }
RECOMP_OVERRIDE(0x0060F6A0) { rio_quad(ctx); CALL(RECOMP_ORIGINAL(0x0060F6A0)); }
RECOMP_OVERRIDE(0x0060F70C) { rio_quad(ctx); CALL(RECOMP_ORIGINAL(0x0060F70C)); }
RECOMP_OVERRIDE(0x0060F778) { rio_quad(ctx); CALL(RECOMP_ORIGINAL(0x0060F778)); }
RECOMP_OVERRIDE(0x0060F7E4) { rio_quad(ctx); CALL(RECOMP_ORIGINAL(0x0060F7E4)); }
RECOMP_OVERRIDE(0x002628CC) {
    if (!g_rio_draw || g_rio_pic) {
        CALL(RECOMP_ORIGINAL(0x002628CC));
        return;
    }
    g_rio_pic = 1u;
    rio_pictures(ctx, 0x002628CCu, 0x108u, 8u);
    g_rio_pic = 0u;
}
RECOMP_OVERRIDE(0x00262E90) {
    if (!g_rio_draw || g_rio_pic) {
        CALL(RECOMP_ORIGINAL(0x00262E90));
        return;
    }
    g_rio_pic = 1u;
    rio_pictures(ctx, 0x00262E90u, 0x128u, 12u);
    g_rio_pic = 0u;
}
/* f_00627E7C(fade): the whole screen's fade, +0x20 how far (black below 0, white above) */
RECOMP_OVERRIDE(0x00627E7C) {
    if (!g_rio_draw) {
        CALL(RECOMP_ORIGINAL(0x00627E7C));
        return;
    }
    const uint32_t a0 = ctx->r[0], lr = ctx->r[14];
    rio_host(ctx, 82u, a0 + 0x20u, 1u, 2u);
    ctx->r[0] = a0;
    g_rio_draw = 0u; /* nothing else to place in it: the game's own below */
    const int ok = msr_call_arm(ctx, 0x00627E7Cu);
    g_rio_draw = 1u;
    rio_host(ctx, 69u, 0u, 0u, 0u);
    if (ok) RETURN_TO(lr);
}

static void rio_added(Context *ctx);
/* f_006191F4(scene): the top screen's draw; the step's own one at 0x002407B4 */
RECOMP_OVERRIDE(0x006191F4) {
    const uint32_t a0 = ctx->r[0], saved_lr = ctx->r[14];
    if (g_rio_inner || saved_lr != RIO_TOP_LR) {
        CALL(RECOMP_ORIGINAL(0x006191F4));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(RIO_TOP, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[14] = saved_lr;
    const uint32_t list = mem_read32(ctx, MSR_G_NNGX + 0x9Cu);
    if (!enabled || !list) {
        CALL(RECOMP_ORIGINAL(0x006191F4));
        return;
    }
    /* the step before's list waited for and its picture shown before this step's images begin */
    if (g_rio_own) {
        g_rio_inner = 1u;
        const int ok = msr_call_arm(ctx, RIO_WAIT);
        g_rio_inner = 0u;
        if (!ok) return;
        if (g_rio_own) rio_show_own(ctx, RIO_TOP);
        ctx->r[0] = a0, ctx->r[14] = saved_lr;
    }
    ctx->r[0] = 12u; /* every value named here; the host blends only what the step wrote in its vertex arrays */
    ctx->r[12] = 51u;
    SVC(RIO_TOP, 0xF0u);
    g_rio_count = ctx->r[0] ? (ctx->r[0] < RIO_IMAGES ? ctx->r[0] : RIO_IMAGES) : 1u;
    ctx->r[0] = g_rio_count - 1u; /* the step's own image first, drawn where the console draws it */
    ctx->r[1] = g_rio_count;
    ctx->r[12] = 52u;
    SVC(RIO_TOP, 0xF0u);
    ++g_rio_gen, ++g_rio_steps, g_rio_anim_n = g_rio_moved_n = 0u;
    g_rio_learn = !g_rio_known && g_rio_count > 1u;
    if (g_rio_learn) rio_snap(ctx, 0);
    for (uint32_t i = 0; i < g_rio_toggle_n; ++i) g_rio_toggle_v0[i] = mem_read32(ctx, g_rio_toggle[i]);
    g_rio_inner = 1u, g_rio_draw = 1u;
    ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
    const int ok = msr_call_arm(ctx, RIO_TOP);
    g_rio_draw = 0u, g_rio_inner = 0u;
    if (!ok) return;
    if (g_rio_learn) rio_snap(ctx, 1);
    /* the toggles learned still turned by this draw (else learned again at the next step) */
    uint32_t turned = 0u;
    for (uint32_t i = 0; i < g_rio_toggle_n; ++i)
        g_rio_toggle_v1[i] = mem_read32(ctx, g_rio_toggle[i]), turned += g_rio_toggle_v1[i] != g_rio_toggle_v0[i];
    if (g_rio_known && turned * 2u < g_rio_toggle_n) g_rio_known = 0, g_rio_toggle_n = 0u;
    g_rio_step = a0, g_rio_list = list;
    rio_added(ctx);
    if (ctx->exit) return;
    g_rio_step = 0u;
    RETURN_TO(saved_lr);
}

/* The step's list's first request copies the bottom screen drawn at the end of the list before out of the color buffer
 * both screens are drawn in (0x1F000000): the images run before it draw there first. So that copy runs first, and leaves
 * the list. g_rio_copied 0: not the list laid out as known */
static int g_rio_copied = 0;
static void rio_bottom_copy(Context *ctx, uint32_t list, uint32_t pc) {
    g_rio_copied = 0;
    const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
    const uint32_t arr = mem_read32(ctx, list + 0x18u), n = mem_read32(ctx, list + 0x20u);
    uint32_t first[MSR_REQ_WORDS], job[8];
    for (uint32_t w = 0; w < MSR_REQ_WORDS; ++w) first[w] = n ? mem_read32(ctx, arr + w * 4u) : 0u;
    if (n < 2u || n > RIO_REQS || mem_read32(ctx, list + 0x24u) || mem_read32(ctx, list + 0x28u) ||
        (first[0] & 0xFFu) != 3u || (first[4] >> 16) != 0x0140u || !rio_job(first, job))
        return;
    for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, job[w]);
    ctx->r[0] = scratch;
    ctx->r[12] = 80u;
    SVC(pc, 0xF0u);
    for (uint32_t i = 1; i < n; ++i)
        for (uint32_t w = 0; w < MSR_REQ_WORDS; ++w)
            mem_write32(ctx, arr + ((i - 1u) * MSR_REQ_WORDS + w) * 4u, mem_read32(ctx, arr + (i * MSR_REQ_WORDS + w) * 4u));
    mem_write32(ctx, list + 0x20u, n - 1u);
    g_rio_copied = 1;
}
/* an image before the step's own run from its requests (none of their interrupts given to the game) and shown */
static void rio_run_image(Context *ctx, const uint32_t *reqs, uint32_t n, uint32_t pc) {
    const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u;
    const uint32_t nj = rio_jobs(ctx, reqs, n);
    ctx->r[12] = 75u; /* the bottom screen: the last picture made */
    SVC(pc, 0xF0u);
    for (uint32_t j = 0; j < nj; ++j) {
        for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_rio_jobs[j][w]);
        ctx->r[0] = scratch;
        ctx->r[12] = 80u;
        SVC(pc, 0xF0u);
    }
    ctx->r[12] = 53u; /* subframe_end */
    SVC(pc, 0xF0u);
    ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
    ctx->r[12] = 54u;
    SVC(pc, 0xF0u);
}

/* at the step's list's run (the refresh's event): the images before it run and shown first */
static void rio_run_pending(Context *ctx) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], lr = ctx->r[14];
    const uint32_t pending = g_rio_pending, list = mem_read32(ctx, MSR_G_NNGX + 0x9Cu);
    g_rio_pending = 0u;
    if (!list) return;
    rio_bottom_copy(ctx, list, 0x00718614u);
    if (ctx->exit || !g_rio_copied) return;
    for (uint32_t k = 0; k < pending; ++k) {
        ctx->r[0] = k;
        ctx->r[1] = g_rio_count;
        ctx->r[12] = 52u;
        SVC(0x00718614u, 0xF0u);
        rio_run_image(ctx, g_rio_kept[k], g_rio_kept_n[k], 0x00718614u);
        if (ctx->exit) return;
    }
    ctx->r[0] = g_rio_count - 1u; /* the step's own image again */
    ctx->r[1] = g_rio_count;
    ctx->r[12] = 52u;
    SVC(0x00718614u, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[14] = lr;
}

/* right after the step's own top screen's draw: the top screen again for each image before it, past its commands and
 * room left for the bottom screen's draw (f_006190C4, which the scene leaves out some steps: hung on it, those steps
 * had no added image, the step's own shown five times), all put back after */
/* f_0020B7CC(animation): its cursor (+0x38, the one before +0x3C) moved on by its step, called by the draw itself once it
 * has read it: each added draw moved it on again (the archery's wind arrow ran several times too fast). The added draws
 * read it where the step's own draw did, and leave it where that one left it */
enum { RIO_ANIMS = 256 };
static uint32_t g_rio_anim[RIO_ANIMS][3];
RECOMP_OVERRIDE(0x0020B7CC) {
    const uint32_t anim = ctx->r[0];
    uint32_t i = 0;
    if (g_rio_adding) { RETURN_TO(ctx->r[14]); return; }
    while (i < g_rio_anim_n && g_rio_anim[i][0] != anim) ++i;
    if (g_rio_draw && i == g_rio_anim_n && i < RIO_ANIMS)
        g_rio_anim[g_rio_anim_n][0] = anim, g_rio_anim[g_rio_anim_n][1] = mem_read32(ctx, anim + 0x38u), g_rio_anim[g_rio_anim_n++][2] = mem_read32(ctx, anim + 0x3Cu);
    CALL(RECOMP_ORIGINAL(0x0020B7CC));
}
static void rio_anims_swap(Context *ctx) {
    for (uint32_t i = 0; i < g_rio_anim_n; ++i) {
        const uint32_t anim = g_rio_anim[i][0];
        for (uint32_t w = 0; w < 2u; ++w) {
            const uint32_t now = mem_read32(ctx, anim + 0x38u + w * 4u);
            mem_write32(ctx, anim + 0x38u + w * 4u, g_rio_anim[i][1u + w]), g_rio_anim[i][1u + w] = now;
        }
        mem_write8(ctx, anim + 0x58u, 1u); /* to read again */
    }
}
/* What a draw itself moves on: each added draw finds it as the step's own draw did, and leaves it as that one did.
 * Objects (the golf's crowd) the game has drawn in one of the step's two passes, the top screen's or the bottom's: their
 * draw turns a byte, drawn one time out of two (turned once more by each added draw, the crowd was missing in one image
 * out of two, and from the step's own every other step when their number is odd). f_00335CF4: the count of the BMX's
 * glowing strips, +0x134 (they glowed several times too fast) */
static uint32_t g_rio_moved[RIO_ANIMS][2];
static void rio_moved(Context *ctx, uint32_t at, uint32_t byte) {
    uint32_t i = 0;
    if (!g_rio_draw) return;
    while (i < g_rio_moved_n && g_rio_moved[i][0] != at) ++i;
    if (i == g_rio_moved_n) {
        if (!g_rio_adding && i < RIO_ANIMS)
            g_rio_moved[i][0] = at, g_rio_moved[i][1] = byte ? mem_read8(ctx, at) : mem_read32(ctx, at), ++g_rio_moved_n;
    } else if (g_rio_adding) {
        if (byte) mem_write8(ctx, at, (uint8_t)g_rio_moved[i][1]);
        else mem_write32(ctx, at, g_rio_moved[i][1]);
    }
}
static void rio_pass(Context *ctx, uint32_t flag) {
    const uint32_t object = mem_read32(ctx, ctx->r[0] + 8u);
    if (object) rio_moved(ctx, object + flag, 1u);
}
RECOMP_OVERRIDE(0x0074C6D8) { rio_pass(ctx, 0xE7u); CALL(RECOMP_ORIGINAL(0x0074C6D8)); }
RECOMP_OVERRIDE(0x0074C7E4) { rio_pass(ctx, 0x31u); CALL(RECOMP_ORIGINAL(0x0074C7E4)); }
RECOMP_OVERRIDE(0x0074C984) { rio_pass(ctx, 0xA5u); CALL(RECOMP_ORIGINAL(0x0074C984)); }
RECOMP_OVERRIDE(0x0074CAB4) { rio_pass(ctx, 0x2E1u); CALL(RECOMP_ORIGINAL(0x0074CAB4)); }
RECOMP_OVERRIDE(0x00335CF4) {
    rio_moved(ctx, ctx->r[0] + 0x134u, 0u);
    CALL(RECOMP_ORIGINAL(0x00335CF4));
}
/* f_001413DC(address), f_0013C40C(address): the physical address for the GPU, 0 past the game's own heap: the
 * added images' commands' (g_rio_work) converted here */
static uint32_t g_rio_work = 0u;
static int rio_physical(Context *ctx) {
    const uint32_t at = ctx->r[0];
    if (!g_rio_adding || !g_rio_work || at - g_rio_work >= RIO_WORK) return 0;
    ctx->r[0] = at < 0x30000000u ? at + 0x0C000000u : at - 0x10000000u;
    return 1;
}
RECOMP_OVERRIDE(0x001413DC) {
    if (rio_physical(ctx)) RETURN_TO(ctx->r[14]);
    else CALL(RECOMP_ORIGINAL(0x001413DC));
}
RECOMP_OVERRIDE(0x0013C40C) {
    if (rio_physical(ctx)) RETURN_TO(ctx->r[14]);
    else CALL(RECOMP_ORIGINAL(0x0013C40C));
}
static void rio_added(Context *ctx) {
    const uint32_t list = g_rio_list, a0 = g_rio_step;
    if (!a0 || g_rio_inner || mem_read32(ctx, MSR_G_NNGX + 0x9Cu) != list) return;
    uint32_t header[RIO_HEADER / 4u];
    for (uint32_t w = 0; w < RIO_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t cursor = mem_read32(ctx, RIO_CURSOR), own_end = mem_read32(ctx, RIO_CURSOR + 4u),
                   own_n = header[8], own_base = header[1];
    uint32_t base = own_base, room = header[2];
    const uint8_t n11 = mem_read8(ctx, MSR_G_NNGX + 0x11u), n12 = mem_read8(ctx, MSR_G_NNGX + 0x12u),
                  n18 = mem_read8(ctx, MSR_G_NNGX + 0x18u);
    const uint32_t used = cursor - base > header[3] ? cursor - base : header[3];
    uint32_t at = (used + g_rio_gap + 0xFFu) & ~0xFFu; /* where the next image writes its commands */
    g_rio_first_at = at, g_rio_used = used;
    g_rio_pending = 0u;
    /* written in memory of the host's own (native 84), a half for each step: the list's buffer has room for one to three
       images only in the golf, the horse riding, the javelin; there still when the host has none */
    ctx->r[0] = RIO_WORK;
    ctx->r[12] = 84u;
    SVC(RIO_TOP, 0xF0u);
    const uint32_t work = g_rio_work = ctx->r[12] ? ctx->r[0] : 0u;
    if (work) {
        base = work + (g_rio_steps & 1u) * (RIO_WORK / 2u), room = RIO_WORK / 2u, at = 0u, g_rio_first_at = ~0u;
        mem_write32(ctx, list + 4u, base), mem_write32(ctx, list + 8u, room);
        mem_write32(ctx, RIO_CURSOR + 4u, base + room); /* where the list's writers stop */
    }
    /* the room an image takes (its commands and the scene's copied): the step's whole list's at first, then the last
       image's; an image only drawn where that is left, the game's draw never running past the list's buffer */
    /* the scene's commands copied into the other list's buffer's second half while there is room (its first half left to
       the game, which binds it at this frame's end), else into this one's (Londres 2012's way) */
    const uint32_t other = !work && g_rio_other != list ? g_rio_other : 0u;
    const uint32_t other_base = other ? mem_read32(ctx, other + 4u) : 0u, other_room = other ? mem_read32(ctx, other + 8u) : 0u;
    uint32_t other_at = other_room / 2u;
    g_rio_other = list;
    uint32_t need = used + (other ? 0x8000u : 0x30000u);
    rio_anims_swap(ctx);
    g_rio_adding = 1u;
    for (uint32_t sub = 0; sub + 1u < g_rio_count && at + need <= room && cursor >= own_base; ++sub) {
        const uint32_t from = at;
        ctx->r[0] = sub;
        ctx->r[1] = g_rio_count;
        ctx->r[12] = 52u;
        SVC(RIO_TOP, 0xF0u);
        mem_write32(ctx, list + 0xCu, at), mem_write32(ctx, list + 0x14u, at);
        mem_write32(ctx, RIO_CURSOR, base + at);
        for (uint32_t i = 0; i < g_rio_toggle_n; ++i) mem_write32(ctx, g_rio_toggle[i], g_rio_toggle_v1[i]);
        ++g_rio_gen;
        g_rio_inner = 1u, g_rio_draw = 1u;
        ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
        const int ok = msr_call_arm(ctx, RIO_TOP);
        g_rio_draw = 0u, g_rio_inner = 0u;
        if (!ok) { g_rio_adding = 0u; return; }
        if (g_rio_learn && sub == 0u) rio_anims_swap(ctx), rio_snap(ctx, 2), rio_learned(), rio_anims_swap(ctx), g_rio_learn = 0u;
        const uint32_t n = mem_read32(ctx, list + 0x20u), arr = mem_read32(ctx, list + 0x18u);
        const uint32_t end = mem_read32(ctx, RIO_CURSOR) - base;
        const uint32_t mine = n > own_n ? n - own_n : 0u;
        uint32_t *kept = g_rio_kept[g_rio_pending];
        for (uint32_t i = 0; i < mine && mine <= RIO_REQS; ++i)
            for (uint32_t w = 0; w < MSR_REQ_WORDS; ++w)
                kept[i * MSR_REQ_WORDS + w] = mem_read32(ctx, arr + ((own_n + i) * MSR_REQ_WORDS + w) * 4u);
        mem_write32(ctx, list + 0x20u, own_n);
        mem_write8(ctx, MSR_G_NNGX + 0x11u, n11), mem_write8(ctx, MSR_G_NNGX + 0x12u, n12), mem_write8(ctx, MSR_G_NNGX + 0x18u, n18);
        if (!mine || mine > RIO_REQS || mem_read32(ctx, list + 0x2Cu) != 0x300u || end >= room || !rio_jobs(ctx, kept, mine))
            break; /* not a list laid out as this game's: the images before the last left out */
        at = (end + 0xFFu) & ~0xFFu;
        /* the commands the draw built outside the list's buffer (the scene's, in a double buffer the step's own draw
           and these share): copied past the image's own, as they are now, the image's request moved there */
        int fits = 1;
        for (uint32_t i = 0; i < mine && fits; ++i) {
            uint32_t *r = kept + i * MSR_REQ_WORDS;
            g_rio_moved_from[i] = 0u; /* (left from an earlier list, it sent one image's scene to other commands) */
            if ((r[0] & 0xFFu) != 1u || (r[1] >= base && r[1] < base + room)) continue;
            uint32_t to = 0u;
            for (uint32_t k = 0; k < i; ++k)
                if ((kept[k * MSR_REQ_WORDS] & 0xFFu) == 1u && g_rio_moved_from[k] == r[1]) to = kept[k * MSR_REQ_WORDS + 1u];
            if (!to) {
                if (other_base && other_at + r[2] + 0x1000u <= other_room) {
                    to = other_base + other_at;
                    other_at = (other_at + r[2] + 0xFFu) & ~0xFFu;
                } else {
                    if (at + r[2] >= room) { fits = 0; break; }
                    to = base + at;
                    at = (at + r[2] + 0xFFu) & ~0xFFu;
                }
                for (uint32_t w = 0; w < r[2] / 4u; ++w) mem_write32(ctx, to + w * 4u, mem_read32(ctx, r[1] + w * 4u));
            }
            g_rio_moved_from[i] = r[1];
            r[1] = to;
        }
        if (!fits) break;
        g_rio_kept_n[g_rio_pending++] = mine;
        need = at - from + 0x4000u;
    }
    g_rio_adding = 0u;
    rio_anims_swap(ctx);
    for (uint32_t w = 0; w < RIO_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
    mem_write32(ctx, RIO_CURSOR, cursor), mem_write32(ctx, RIO_CURSOR + 4u, own_end);
    if (g_rio_learn) { /* no added draw made: nothing learned this step */
        for (int k = 0; k < 3; ++k)
            for (int r = 0; r < 2; ++r) free(g_rio_snap[k][r]), g_rio_snap[k][r] = 0;
        g_rio_learn = 0u;
    }
    for (uint32_t i = 0; i < g_rio_toggle_n; ++i) mem_write32(ctx, g_rio_toggle[i], g_rio_toggle_v1[i]);
    mem_write8(ctx, MSR_G_NNGX + 0x11u, n11), mem_write8(ctx, MSR_G_NNGX + 0x12u, n12), mem_write8(ctx, MSR_G_NNGX + 0x18u, n18);
    ctx->r[0] = g_rio_count - 1u; /* the host told again: the step's own image is the one under way */
    ctx->r[1] = g_rio_count;
    ctx->r[12] = 52u;
    SVC(RIO_TOP, 0xF0u);
    g_rio_own = 2u; /* the step's list to come: run by the refresh's event */
}
/* f_006190C4(scene): the bottom screen's draw; the added images left out if it ran into them */
RECOMP_OVERRIDE(0x006190C4) {
    CALL(RECOMP_ORIGINAL(0x006190C4));
    if (g_rio_pending && g_rio_list && !g_rio_inner) {
        const uint32_t base = mem_read32(ctx, g_rio_list + 4u);
        const uint32_t end = mem_read32(ctx, RIO_CURSOR) - base, count = mem_read32(ctx, g_rio_list + 0xCu);
        if (end > g_rio_first_at || count > g_rio_first_at) g_rio_pending = 0u;
    }
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x00718614) {
    if (ctx->r[14] != 0x0026B2B4u) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    if (g_rio_own == 2u) { /* the redraw's step: its images first, unless the bottom screen's commands ran into them */
        const uint32_t list = mem_read32(ctx, MSR_G_NNGX + 0x9Cu), end = list ? mem_read32(ctx, list + 0xCu) : 0u;
        if (end > g_rio_first_at) g_rio_pending = 0u;
        if (end >= g_rio_used) {
            const uint32_t took = end - g_rio_used + 0x2000u;
            g_rio_gap = took > g_rio_gap ? took : g_rio_gap - (g_rio_gap - took) / 32u;
        }
        if (g_rio_pending) rio_run_pending(ctx);
        if (ctx->exit) return;
        g_rio_own = 1u;
    } else {
        ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
        SVC(0x00718614u, 0xF0u);
        if (ctx->r[12] && ctx->r[0]) { /* the game's own image, shown once, at its run's end */
            g_rio_own = 1u;
        }
        ctx->r[14] = 0x0026B2B4u;
    }
    g_rio_run = mem_read32(ctx, MSR_G_NNGX + 0x9Cu);
    CALL(RECOMP_ORIGINAL(0x00718614));
}

/* the end of a request (the transfers', the fills', the 3D commands'): after the last one of
 * the step's own list its picture is shown (on nngx's interrupt thread: waiting for the list there would never return) */
RECOMP_OVERRIDE(0x0012507C) {
    CALL(RECOMP_ORIGINAL(0x0012507C));
    if (g_rio_own == 1u && !mem_read8(ctx, MSR_G_NNGX + 0x11u) && mem_read32(ctx, MSR_G_NNGX + 0xA0u) == g_rio_run) {
        const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
        uint32_t keep[16];
        for (uint32_t i = 0; i < 16u; ++i) keep[i] = ctx->r[i];
        rio_show_own(ctx, 0x0012507Cu);
        if (ctx->exit) return;
        for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep[i];
        RETURN_TO(back);
        return;
    }
}

