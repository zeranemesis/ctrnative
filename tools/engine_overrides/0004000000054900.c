#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>

/*
 * Mario & Sonic at the London 2012 Olympic Games (EUR, 0004000000054900) - the game draws every image itself (Super Mario
 * 3D Land's way: the redraw below).
 *
 * SEGA's engine on the 2011 SDK (nw::gfx and nngx as Super Mario 3D Land's). 30 steps a second, whatever the scene (measured:
 * one list run and one swap every 2 refreshes; the swap, f_001148B0(gfx, 0x402), adds 2 to the refresh count it waits
 * for at 0x001148D4). The profile in ctrn.py says 60: it should say 30.
 *
 * The main loop (f_001065xx, this = the application 0x080640A0): the frame is the application's virtual slot 0x2C
 * (0x005EEDB4: the scene's update and its draw calls in one, 0x005EED14 / 0x005EEF24 / 0x005EEDFC), then f_00108F80 ->
 * f_0010B344 ends it: the two display rings turned (0x00114940), the list finished and the other one bound
 * (f_00128F8C(gfx+0x74): f_001215EC closes the list, 0x0012127C binds, then 0x00116630 (called at 0x00128FA8) waits
 * for the end of the list's run), f_001148B0 waits for the refresh and swaps (nngxSwapBuffers 0x001217C8) and sets the
 * flag [0x00775AE0], and the next refresh's event (0x005F545C, event 0x401, called by the virtual at 0x001F6360) runs the
 * list: nngxRunCmdlist 0x006A9880 (the bound list [0x0079E400+0x9C], +0x18 its requests, +0x20 count, +0x24 done,
 * +0x28, +0x2C 0x300). The rest of the requests is run by the GSP interrupts' callbacks. nngx's state: 0x0079E400 (+0x11
 * running, +0x12, +0x18, +0xA0 the list run). The main thread waits for that run in the same refresh (measured).
 *
 * At that event the step's added images are run first (native 80: none of their interrupts given to the game, as the
 * console never drew them), then the game's own run, untouched: it sees the same requests, interrupts and times. Its
 * picture is shown when the main thread has waited for it (0x00116630), that of a step not redrawn (a start, a loading)
 * the same way.
 *
 * The requests (28 bytes: kind, then its words) made into the GPU queue's own (measured against the queue, mode off):
 * 1 commands (address, size) -> 0x01; 2 a fill (start, value, size | width << 23 for each of two banks) -> 0x02;
 * 3 a transfer (in, out, in dims, out dims, mode) -> 0x03; 4 a texture's copy (in, out, size, the two gaps) -> 0x04.
 * In an added image: every request but the bottom screen's transfer at the start (the last bottom picture made is
 * shown, native 75; the right eye's transfer the host leaves out with the 3D slider down). The bottom screen's drawing
 * of the step before, at the end of the top's buffer, is kept aside and put back after them (native 80, 0x100/0x101).
 * Checked (fixed step, 6000 refreshes): the bottom screen every capture the same as with the mode off, the top one too
 * but where the host draws the step's own image at its time (CTRN_ENGINE exact pacing: alpha below 1, one step in 5).
 */

enum { MSL_G_NNGX = 0x0079E400u, MSL_WAIT_LR = 0x00128FACu, MSL_REQS = 64, MSL_REQ_WORDS = 7 };

static uint32_t g_msl_shown = 1u; /* the step's own picture shown (at the wait for its run) */
/* a request of the list as the GPU queue's own (id, its 7 words); 0: not one of the known ones */
static int msl_job(const uint32_t *r, uint32_t *j) {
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
    case 3u: { /* the flags from its mode, as the game's own (0x001304B0) */
        const uint32_t m = r[5];
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4];
        j[5] = (m >> 6 & 1u) | (m << 8 & 0x700u) | (m << 9 & 0x7000u) | (m << 17 & 0x3000000u) | (m << 7 & 0x10000u) |
               (m >> 9 & 2u) | (m >> 6 & 0x20u) |
               ((r[4] & 0xFFFFu) >= (r[3] & 0xFFFFu) && r[4] >> 16 >= r[3] >> 16 ? 0u : 4u);
        return 1;
    }
    case 4u: /* a texture's copy (0x00130564): the depth of field of the close views (100 m's start) */
        j[0] = 0x04u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = r[5];
        j[6] = 8u | ((r[4] & 0xFFFFu) || (r[5] & 0xFFFFu) ? 4u : 0u);
        return 1;
    }
    return 0;
}

/* ---- The redraw (Super Mario 3D Land's way): the game's own top screen draw at every image ----
 * The application's frame f_005EEDB4 runs the step (0x005EED14), then draws the top screen f_005EEF24 (called at
 * 0x005EEDD8) and the bottom one f_005EEDFC (run on into) into the bound list (nngx +0x9C). Here the step's own image is
 * drawn where the console draws it; then, right after it (before the bottom screen's draw, with room left for it), the
 * top screen is drawn again for each image before it, past the step's own commands in the list's buffer (the game's
 * cursor 0x00774650 is ahead of the list's own count: the later of the two), its requests kept, then all put back as the
 * step's own draw left it; if the bottom screen's draw reaches them, they are left out that step (f_00108F80). The
 * scene's commands the draw builds outside the list (in a double buffer: below) are copied past the image's own, or
 * into the second half of the other list's buffer (the step before's, run and waited for). The camera's matrices are sent
 * into each image's list (f_001ADB54 leaves them out when the list was last given that camera). At the list's run by the
 * refresh's event, the list's first request (the bottom screen's picture of the list before copied out of the color
 * buffer) runs first, then those images from their requests (native 80) and shown (native 54, 7); the step's own list then
 * runs as the game's, its picture shown when the main thread has waited for it (0x00116630).
 * The host places each matrix the game sends (nw::gfx 3x4/4x4: 0x001417F4/0x00141878, bones 0x001417BC; one from the
 * stack or a scratch place named by its call and the caller's objects) where it is at the image's time, and
 * blends what the list holds besides (mode 12). As Rio 2016's (000400000017E300.c). */
enum { LON_TOP = 0x005EEF24u, LON_TOP_LR = 0x005EEDDCu, LON_CURSOR = 0x00774650u,
       LON_SENTINEL = 0x006A987Cu, LON_HEADER = 0x60u, LON_IMAGES = 8, LON_SEEN = 4096,
       LON_SCRATCH = 256, LON_WATCH = 64, LON_GAP = 0x20000 /* the bottom screen's draw: up to 0x172D8 bytes seen (menus) */ };
static uint32_t g_lon_first_at = 0u; /* where the added images' commands begin in the list's buffer */

static inline int lon_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = LON_SENTINEL;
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
        if (ctx->r[15] == LON_SENTINEL && !ctx->thumb) {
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

static uint32_t g_lon_draw = 0u;  /* a top screen's draw is under way: the matrices sent are the host's to place */
static uint32_t g_lon_inner = 0u; /* the override's own call of the top screen's draw */
static uint32_t g_lon_step = 0u;  /* the step's own top screen drawn here: its images before it drawn after the frame */
static uint32_t g_lon_redrawn = 0u; /* this step's list is the redraw's: its images run before it */
static uint32_t g_lon_count = 1u, g_lon_list = 0u, g_lon_gen = 0u, g_lon_steps = 0u;
static uint32_t g_lon_other = 0u; /* the list of the step before, when another: run and waited for, its buffer free till the next draw */
static uint32_t g_lon_kept[LON_IMAGES][MSL_REQS * MSL_REQ_WORDS], g_lon_kept_n[LON_IMAGES], g_lon_pending = 0u;
static uint32_t g_lon_moved_from[MSL_REQS];

/* names of the matrices that have no address of their own (a copy on the stack, or a scratch place the game builds
 * many objects' matrices in, one after the other): the call that sends it and the objects the caller works on (its
 * saved registers into the heap). Sent again under one name in a draw, it was always the same matrix */
static uint32_t lon_stack_name(Context *ctx, uint32_t lr) {
    for (uint32_t r = 4; r < 12u; ++r)
        if (ctx->r[r] >= 0x08000000u && ctx->r[r] < 0x10000000u) lr = (lr ^ ctx->r[r]) * 0x01000193u;
    const uint32_t name = lr * 0x9E3779B1u;
    return name ? name : 1u;
}
static uint32_t g_lon_seen_addr[LON_SEEN], g_lon_seen_gen[LON_SEEN], g_lon_seen_sum[LON_SEEN];
static uint32_t g_lon_scratch[LON_SCRATCH], g_lon_scratch_n = 0u;
static int lon_is_scratch(Context *ctx, uint32_t from, uint32_t words) {
    for (uint32_t i = 0; i < g_lon_scratch_n; ++i) if (g_lon_scratch[i] == from) return 1;
    uint32_t sum = words;
    for (uint32_t w = 0; w < words; ++w) sum = sum * 31u + mem_read32(ctx, from + w * 4u);
    uint32_t h = from * 2654435761u >> 20;
    for (uint32_t probe = 0; probe < 16u; ++probe, h = (h + 1u) & (LON_SEEN - 1u)) {
        if (g_lon_seen_gen[h] != g_lon_gen) { g_lon_seen_gen[h] = g_lon_gen, g_lon_seen_addr[h] = from, g_lon_seen_sum[h] = sum; return 0; }
        if (g_lon_seen_addr[h] != from) continue;
        if (g_lon_seen_sum[h] == sum) return 0;
        if (g_lon_scratch_n < LON_SCRATCH) g_lon_scratch[g_lon_scratch_n++] = from;
        return 1;
    }
    return 0;
}
static int lon_on_stack(Context *ctx, uint32_t from) { return from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u; }
static void lon_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1, uint32_t r2) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[12] = native;
    SVC(LON_TOP, 0xF0u);
}
/* f_005E4A18(shader, model, projection): the engine's own primitives (lines, gauges, flares), their model matrix made on
 * the stack: named by the call that asks for them and the objects it works on */
static uint32_t g_lon_prim = 0u;
RECOMP_OVERRIDE(0x005E4A18) {
    uint32_t lr = ctx->r[14];
    if (lr == 0x005FA754u) lr ^= mem_read32(ctx, ctx->r[13] + 0x44u) * 31u; /* f_005FA6CC, its caller's */
    g_lon_prim = lr;
    for (uint32_t r = 4; r < 12u; ++r)
        if (ctx->r[r] >= 0x08000000u && ctx->r[r] < 0x10000000u) g_lon_prim = (g_lon_prim ^ ctx->r[r]) * 0x01000193u;
    CALL(RECOMP_ORIGINAL(0x005E4A18));
}
/* f_001417F4(to, from, header): a 3x4 matrix into the list; f_001417BC(to, from): a bone's into the palette */
static void lon_rows3(Context *ctx, uint32_t pc, uint32_t native, uint32_t keyed) {
    if (g_lon_draw) {
        const uint32_t to = ctx->r[0], from = ctx->r[1], header = ctx->r[2], lr = ctx->r[14];
        uint32_t key = 0u;
        if (lr == 0x001C4CECu) { /* f_001C46A0: the r4-th texture matrix of a material */
            key = mem_read32(ctx, ctx->r[13] + 0x130u) + 0x16Cu + ctx->r[4] * 0x58u;
            if (!(mem_read32(ctx, key + 4u) & 0xFFu)) { /* from its scale, turn and scroll: as a scroll, round its texture too */
                ctx->r[3] = key;
                lon_host(ctx, 82u, from, 12u, 0x100u);
                for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, to + (w == 3u ? 0u : 16u + (w & ~3u) * 4u - (w & 3u) * 4u), mem_read32(ctx, from + w * 4u));
                mem_write32(ctx, to + 4u, header);
                lon_host(ctx, 69u, 0u, 0u, 0u);
                RETURN_TO(lr);
                return;
            }
        } else if (lon_on_stack(ctx, from) || lon_is_scratch(ctx, from, 12u)) key = lon_stack_name(ctx, lr == 0x005E3F88u ? g_lon_prim : lr);
        ctx->r[3] = key;
        ctx->r[12] = key ? keyed : native;
        SVC(pc, 0xF0u);
        if (ctx->r[12] != 0) { RETURN_TO(ctx->r[14]); return; }
    }
    if (pc == 0x001417F4u) CALL(RECOMP_ORIGINAL(0x001417F4));
    else CALL(RECOMP_ORIGINAL(0x001417BC));
}
RECOMP_OVERRIDE(0x001417F4) { lon_rows3(ctx, 0x001417F4u, 21u, 77u); }
RECOMP_OVERRIDE(0x001417BC) { lon_rows3(ctx, 0x001417BCu, 27u, 78u); }
RECOMP_OVERRIDE(0x00141878) {
    const uint32_t from = ctx->r[1];
    /* no keyed 4x4 native: one from the stack or a scratch place stays the game's own */
    if (g_lon_draw && !lon_on_stack(ctx, from) && !lon_is_scratch(ctx, from, 16u)) {
        ctx->r[12] = 22u;
        SVC(0x00141878u, 0xF0u);
        if (ctx->r[12] != 0) { RETURN_TO(ctx->r[14]); return; }
    }
    CALL(RECOMP_ORIGINAL(0x00141878));
}
/* f_001ADB54(state, camera, force): a camera's view (+0x148) and projection into the list, unless it is the one the
 * list was last given (state+0x28): each image of the redraw starts a list of its own, so it is always sent there */
RECOMP_OVERRIDE(0x001ADB54) {
    if (g_lon_draw) ctx->r[2] = 1u;
    CALL(RECOMP_ORIGINAL(0x001ADB54));
}

/* f_00141734(to, from): four floats into the list; from f_001C46A0 the scroll of a material's texture matrices that follow
 * the camera, on the stack: named by the material */
RECOMP_OVERRIDE(0x00141734) {
    if (g_lon_draw && ctx->r[14] == 0x001C4D30u) {
        const uint32_t to = ctx->r[0], from = ctx->r[1], lr = ctx->r[14];
        ctx->r[3] = mem_read32(ctx, ctx->r[13] + 0x130u);
        lon_host(ctx, 82u, from, 4u, 0x100u);
        for (uint32_t w = 0; w < 4u; ++w) mem_write32(ctx, to + 12u - w * 4u, mem_read32(ctx, from + w * 4u));
        lon_host(ctx, 69u, 0u, 0u, 0u);
        RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x00141734));
}
/* f_001AED90(state): the lights, turned by the camera's view ([state+0xA4]+0x148) into its space as they are sent: worked
 * out with the view at the image's time. Each camera placed once an image (native 68), its view put back after the call */
enum { LON_CAMS = 16, LON_LIGHTS = 0x001AED90u };
static uint32_t g_lon_cam[LON_CAMS], g_lon_cam_gen[LON_CAMS], g_lon_cam_view[LON_CAMS][12], g_lon_lights = 0u;
RECOMP_OVERRIDE(0x001AED90) {
    const uint32_t a0 = ctx->r[0], lr = ctx->r[14], cam = g_lon_draw && !g_lon_lights ? mem_read32(ctx, a0 + 0xA4u) : 0u;
    if (!cam) {
        CALL(RECOMP_ORIGINAL(0x001AED90));
        return;
    }
    const uint32_t view = cam + 0x148u, a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3];
    uint32_t i = 0u, own[12];
    while (i < LON_CAMS - 1u && g_lon_cam_gen[i] == g_lon_gen && g_lon_cam[i] != cam) ++i;
    if (g_lon_cam_gen[i] != g_lon_gen || g_lon_cam[i] != cam) {
        g_lon_cam_gen[i] = g_lon_gen, g_lon_cam[i] = cam;
        ctx->r[3] = lr;
        lon_host(ctx, 68u, 0u, 3u, view);
        for (uint32_t w = 0; w < 12u; ++w) g_lon_cam_view[i][w] = mem_read32(ctx, view + w * 4u);
        lon_host(ctx, 69u, 0u, 0u, 0u);
    }
    for (uint32_t w = 0; w < 12u; ++w) own[w] = mem_read32(ctx, view + w * 4u), mem_write32(ctx, view + w * 4u, g_lon_cam_view[i][w]);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3;
    g_lon_lights = 1u;
    const int ok = lon_call_arm(ctx, LON_LIGHTS);
    g_lon_lights = 0u;
    for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, view + w * 4u, own[w]);
    if (ok) RETURN_TO(lr);
}
/* a material sent (f_001B7FB0 and f_001B42B0(activator, state, material)): its colours (+0x24 of what holds them: floats,
 * then RGBA8 from +0xB0) on their way while its commands are made */
static uint32_t g_lon_mat = 0u;
static int lon_material(Context *ctx, uint32_t entry, uint32_t held) {
    uint32_t keep[4];
    for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
    const uint32_t colours = mem_read32(ctx, keep[2] + held) + 0x24u;
    lon_host(ctx, 82u, colours, 44u, 2u);
    lon_host(ctx, 82u, colours + 0xB0u, 11u, 1u);
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
    g_lon_mat = 1u;
    const int ok = lon_call_arm(ctx, entry);
    g_lon_mat = 0u;
    lon_host(ctx, 69u, 0u, 0u, 0u);
    lon_host(ctx, 69u, 0u, 0u, 0u);
    return ok;
}
RECOMP_OVERRIDE(0x001B7FB0) {
    const uint32_t lr = ctx->r[14];
    if (!g_lon_draw || g_lon_mat) { CALL(RECOMP_ORIGINAL(0x001B7FB0)); }
    else if (lon_material(ctx, 0x001B7FB0u, 8u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x001B42B0) {
    const uint32_t lr = ctx->r[14];
    if (!g_lon_draw || g_lon_mat) { CALL(RECOMP_ORIGINAL(0x001B42B0)); }
    else if (lon_material(ctx, 0x001B42B0u, 0x30u)) RETURN_TO(lr);
}

/* The scene's commands are built by each top screen's draw into one of two buffers, turned at every draw (Rio 2016:
 * heap objects of 0x38 bytes, +8 the one in use). Each added draw starts from them as the step's own draw left them, so
 * builds into the buffer the step's own image does not use; that buffer, built again by the next added draw, is copied
 * past the image's own commands, and they are left as the step's own draw left them.
 * Learning, at the redraw's first step and again when they no longer turn: the data section and the heap's mapped part
 * read before and after the step's own draw and after the first added one; a word the own draw changed and the added
 * one put back is one of them. */
static const uint32_t g_lon_area[][2] = {{0x006F0000u, 0x007D2000u}, {0x08000000u, 0x0992A000u}};
static uint32_t *g_lon_snap[3][2], g_lon_mapped[2];
static uint32_t g_lon_toggle[LON_WATCH], g_lon_toggle_n = 0u, g_lon_toggle_v0[LON_WATCH], g_lon_toggle_v1[LON_WATCH];
static uint32_t g_lon_learn = 0u;
static int g_lon_known = 0;
/* the end of the mapped block from address on (the console's QueryMemory), else address */
static uint32_t lon_mapped_end(Context *ctx, uint32_t address) {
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
static void lon_snap(Context *ctx, int k) {
    for (int r = 0; r < 2; ++r) {
        const uint32_t n = (g_lon_area[r][1] - g_lon_area[r][0]) / 4u;
        if (k == 0) {
            uint32_t at = g_lon_area[r][0];
            while (at < g_lon_area[r][1]) {
                const uint32_t end = lon_mapped_end(ctx, at);
                if (end <= at) break;
                at = end;
            }
            g_lon_mapped[r] = ((at < g_lon_area[r][1] ? at : g_lon_area[r][1]) - g_lon_area[r][0]) / 4u;
        }
        if (!g_lon_snap[k][r]) g_lon_snap[k][r] = (uint32_t *)calloc(n, 4u);
        if (!g_lon_snap[k][r]) return;
        for (uint32_t i = 0; i < g_lon_mapped[r]; ++i) g_lon_snap[k][r][i] = mem_read32(ctx, g_lon_area[r][0] + i * 4u);
    }
}
static void lon_snaps_free(void) {
    for (int k = 0; k < 3; ++k)
        for (int r = 0; r < 2; ++r) free(g_lon_snap[k][r]), g_lon_snap[k][r] = 0;
}
static void lon_learned(void) {
    g_lon_toggle_n = 0u;
    for (int r = 0; r < 2; ++r) {
        if (!g_lon_snap[0][r] || !g_lon_snap[1][r] || !g_lon_snap[2][r]) break;
        for (uint32_t i = 0; i < g_lon_mapped[r]; ++i) {
            const uint32_t v0 = g_lon_snap[0][r][i], v1 = g_lon_snap[1][r][i], v2 = g_lon_snap[2][r][i];
            if (v1 != v0 && v2 == v0 && g_lon_toggle_n < LON_WATCH) g_lon_toggle[g_lon_toggle_n++] = g_lon_area[r][0] + i * 4u;
        }
    }
    lon_snaps_free();
    g_lon_known = g_lon_toggle_n > 0u;
}

static void lon_added(Context *ctx);
/* The 2D pictures (letters and panels): each one's four corners, placed on the screen by the step's update (+0x40, three
 * or two floats each), and their colours (+4, RGBA8) written as vertices by its draw: on their way while it reads them
 * (native 82, back at 69), by the picture's own address. The vertices' colours are bytes, which the host's blend of the
 * vertex arrays leaves as they are: the fades to white moved once a step */
static void lon_picture(Context *ctx, uint32_t entry, uint32_t floats) {
    uint32_t keep[4];
    for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
    const uint32_t lr = ctx->r[14];
    lon_host(ctx, 82u, keep[1] + 4u, 4u, 1u);
    lon_host(ctx, 82u, keep[1] + 0x40u, floats, 2u);
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
    const int ok = lon_call_arm(ctx, entry);
    lon_host(ctx, 69u, 0u, 0u, 0u);
    lon_host(ctx, 69u, 0u, 0u, 0u);
    if (ok) RETURN_TO(lr);
}
static uint32_t g_lon_pic = 0u; /* its own function called from lon_picture */
/* Those pictures' vertices (f_005E4624(bytes) their room, f_005E4700(vertices, count) and its like their draw): the last one drawn twice every
 * other step, a triangle of no area, so that the host's blend of the vertex arrays never pairs them with the step before's:
 * it placed them a second time, and slid the pictures of a counter's figures or of a flickering text one over the other */
static uint32_t g_lon_quad = 0u, g_lon_quad_bytes = 0u;
RECOMP_OVERRIDE(0x005E4624) {
    const uint32_t bytes = ctx->r[0], place = mem_read32(ctx, 0x007744E8u);
    g_lon_quad = g_lon_draw && g_lon_pic && (g_lon_steps & 1u) ? place : 0u, g_lon_quad_bytes = bytes;
    mem_write32(ctx, 0x007744E8u, place + bytes + (g_lon_quad ? 0x20u : 0u));
    ctx->r[0] = place;
    RETURN_TO(ctx->r[14]);
}
static void lon_quad(Context *ctx) {
    const uint32_t at = ctx->r[0], n = ctx->r[1], size = at == g_lon_quad && n ? g_lon_quad_bytes / n : 0u;
    if (g_lon_quad && size && size <= 0x20u && size * n == g_lon_quad_bytes) {
        for (uint32_t w = 0; w < size; w += 4u) mem_write32(ctx, at + n * size + w, mem_read32(ctx, at + (n - 1u) * size + w));
        ctx->r[1] = n + 1u;
    }
    g_lon_quad = 0u;
}
RECOMP_OVERRIDE(0x005E4700) { lon_quad(ctx); CALL(RECOMP_ORIGINAL(0x005E4700)); }
RECOMP_OVERRIDE(0x005E4780) { lon_quad(ctx); CALL(RECOMP_ORIGINAL(0x005E4780)); }
RECOMP_OVERRIDE(0x005E4800) { lon_quad(ctx); CALL(RECOMP_ORIGINAL(0x005E4800)); }
RECOMP_OVERRIDE(0x005E4880) { lon_quad(ctx); CALL(RECOMP_ORIGINAL(0x005E4880)); }
RECOMP_OVERRIDE(0x001F1330) {
    if (!g_lon_draw || g_lon_pic) {
        CALL(RECOMP_ORIGINAL(0x001F1330));
        return;
    }
    g_lon_pic = 1u;
    lon_picture(ctx, 0x001F1330u, 12u);
    g_lon_pic = 0u;
}
RECOMP_OVERRIDE(0x001F0814) {
    if (!g_lon_draw || g_lon_pic) {
        CALL(RECOMP_ORIGINAL(0x001F0814));
        return;
    }
    g_lon_pic = 1u;
    lon_picture(ctx, 0x001F0814u, 12u);
    g_lon_pic = 0u;
}
RECOMP_OVERRIDE(0x001F1184) {
    if (!g_lon_draw || g_lon_pic) {
        CALL(RECOMP_ORIGINAL(0x001F1184));
        return;
    }
    g_lon_pic = 1u;
    lon_picture(ctx, 0x001F1184u, 8u);
    g_lon_pic = 0u;
}
RECOMP_OVERRIDE(0x001F077C) {
    if (!g_lon_draw || g_lon_pic) {
        CALL(RECOMP_ORIGINAL(0x001F077C));
        return;
    }
    g_lon_pic = 1u;
    lon_picture(ctx, 0x001F077Cu, 8u);
    g_lon_pic = 0u;
}

/* f_005F9AA4(fade): the whole screen's fade, +0x1C how far (black below 0, white above) */
RECOMP_OVERRIDE(0x005F9AA4) {
    if (!g_lon_draw) {
        CALL(RECOMP_ORIGINAL(0x005F9AA4));
        return;
    }
    const uint32_t a0 = ctx->r[0], lr = ctx->r[14];
    lon_host(ctx, 82u, a0 + 0x1Cu, 1u, 2u);
    ctx->r[0] = a0;
    g_lon_draw = 0u; /* nothing else to place in it: the game's own below */
    const int ok = lon_call_arm(ctx, 0x005F9AA4u);
    g_lon_draw = 1u;
    lon_host(ctx, 69u, 0u, 0u, 0u);
    if (ok) RETURN_TO(lr);
}

/* the added images' commands, each drawn in the same place of the list's buffer and kept here till its run (a match:
   0x2B200 bytes an image, two fitted in the buffers, five wanted) */
enum { LON_SAVE = 0x40000 };
static uint8_t g_lon_save[LON_IMAGES][LON_SAVE];
static uint32_t g_lon_save_at[LON_IMAGES], g_lon_save_n[LON_IMAGES];
/* f_005EEF24(scene): the top screen's draw; the step's own one at 0x005EEDD8 */
RECOMP_OVERRIDE(0x005EEF24) {
    const uint32_t a0 = ctx->r[0], saved_lr = ctx->r[14];
    if (g_lon_inner || saved_lr != LON_TOP_LR) {
        CALL(RECOMP_ORIGINAL(0x005EEF24));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(LON_TOP, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[14] = saved_lr;
    const uint32_t list = mem_read32(ctx, MSL_G_NNGX + 0x9Cu);
    if (!enabled || !list) {
        CALL(RECOMP_ORIGINAL(0x005EEF24));
        return;
    }
    ctx->r[0] = 12u; /* every value named here; the host blends only what the step wrote in its vertex arrays */
    ctx->r[12] = 51u;
    SVC(LON_TOP, 0xF0u);
    g_lon_count = ctx->r[0] ? (ctx->r[0] < LON_IMAGES ? ctx->r[0] : LON_IMAGES) : 1u;
    ctx->r[0] = g_lon_count - 1u; /* the step's own image first, drawn where the console draws it */
    ctx->r[1] = g_lon_count;
    ctx->r[12] = 52u;
    SVC(LON_TOP, 0xF0u);
    ++g_lon_gen, ++g_lon_steps;
    g_lon_learn = !g_lon_known && g_lon_count > 1u;
    if (g_lon_learn) lon_snap(ctx, 0);
    for (uint32_t i = 0; i < g_lon_toggle_n; ++i) g_lon_toggle_v0[i] = mem_read32(ctx, g_lon_toggle[i]);
    g_lon_inner = 1u, g_lon_draw = 1u;
    ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
    const int ok = lon_call_arm(ctx, LON_TOP);
    g_lon_draw = 0u, g_lon_inner = 0u;
    if (!ok) return;
    if (g_lon_learn) lon_snap(ctx, 1);
    /* the toggles learned still turned by this draw (else learned again at the next step) */
    uint32_t turned = 0u;
    for (uint32_t i = 0; i < g_lon_toggle_n; ++i)
        g_lon_toggle_v1[i] = mem_read32(ctx, g_lon_toggle[i]), turned += g_lon_toggle_v1[i] != g_lon_toggle_v0[i];
    if (g_lon_known && turned * 2u < g_lon_toggle_n) g_lon_known = 0, g_lon_toggle_n = 0u;
    g_lon_step = a0, g_lon_list = list, g_lon_redrawn = 1u;
    lon_added(ctx);
    if (ctx->exit) return;
    g_lon_step = 0u;
    RETURN_TO(saved_lr);
}

/* an added image's requests as the GPU queue's own: up to the top screen's first picture (the fill after it too); the
 * bottom screen's transfers left out (the last bottom picture made is shown, native 75), the right eye's after it only
 * with the 3D slider up; 0: not the kind laid out, or no top screen's picture */
static uint32_t g_lon_jobs[MSL_REQS][8];
static uint32_t lon_jobs(Context *ctx, const uint32_t *reqs, uint32_t n) {
    uint32_t nj = 0u, tops = 0u;
    const int eye3d = mem_read32(ctx, 0x1FF81080u) != 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = reqs + i * MSL_REQ_WORDS;
        const int transfer = (r[0] & 0xFFu) == 3u, top = transfer && (r[4] >> 16) == 0x0190u;
        if (transfer && (r[4] >> 16) == 0x0140u) continue;
        if (tops && !eye3d && (r[0] & 0xFFu) != 2u) {
            if (top) break;
            continue;
        }
        if (!msl_job(r, g_lon_jobs[nj])) return 0u;
        ++nj;
        tops += top;
    }
    return tops ? nj : 0u;
}

/* after the step's own top screen's draw: the top screen again for each image before it, past its commands and room for
 * the bottom screen's draw, all put back after (the screen's state as the top screen's draw leaves it: drawn after the
 * bottom screen's, the first added image took its width 320 and ratio, the crowd off by 80 points) */
static void lon_added(Context *ctx) {
    const uint32_t list = g_lon_list, a0 = g_lon_step;
    g_lon_step = 0u;
    if (!a0 || g_lon_inner || mem_read32(ctx, MSL_G_NNGX + 0x9Cu) != list) {
        if (g_lon_learn) lon_snaps_free(), g_lon_learn = 0u;
        return;
    }
    uint32_t header[LON_HEADER / 4u];
    for (uint32_t w = 0; w < LON_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t cursor = mem_read32(ctx, LON_CURSOR), base = header[1], room = header[2], own_n = header[8];
    const uint8_t n11 = mem_read8(ctx, MSL_G_NNGX + 0x11u), n12 = mem_read8(ctx, MSL_G_NNGX + 0x12u),
                  n18 = mem_read8(ctx, MSL_G_NNGX + 0x18u);
    const uint32_t used = cursor - base > header[3] ? cursor - base : header[3];
    /* where the next image writes its commands: past room for the bottom screen's draw, which runs after them from the
       step's cursor (checked at the frame's end) */
    uint32_t at = (used + LON_GAP + 0xFFu) & ~0xFFu;
    g_lon_first_at = at;
    g_lon_pending = 0u;
    /* the scene's commands copied into the other list's buffer's second half while there is room (the step before's
       list, run and waited for: free till the next step's draw gets there), else into this one's */
    const uint32_t other = g_lon_other != list ? g_lon_other : 0u;
    uint32_t other_base = other ? mem_read32(ctx, other + 4u) : 0u; const uint32_t other_room = other ? mem_read32(ctx, other + 8u) : 0u;
    uint32_t other_at = other_room / 2u; /* its first half left to the game, which binds it at this frame's end */
    g_lon_other = list;
    /* the room an image takes (its commands and the scene's copied): the step's whole list's at first, then the last
       image's; an image only drawn where that is left, the game's draw never running past the list's buffer */
    uint32_t need = used + (other ? 0x8000u : 0x30000u);
    /* where an image writes: this list's buffer, then, once full, the other list's second half (a match of tennis:
       160 KiB a step and as much an image, one added image only in the 512 KiB, 33 images a second) */
    uint32_t wbase = base, wroom = room;
    for (uint32_t sub = 0; sub + 1u < g_lon_count && cursor >= base; ++sub) {
        if (at + need > wroom) {
            if (wbase != base || !other_base || other_at + need > other_room) break;
            wbase = other_base, wroom = other_room, at = (other_at + 0xFFu) & ~0xFFu, other_base = 0u;
            mem_write32(ctx, list + 4u, wbase), mem_write32(ctx, list + 8u, wroom);
        }
        const uint32_t from = at;
        ctx->r[0] = sub;
        ctx->r[1] = g_lon_count;
        ctx->r[12] = 52u;
        SVC(LON_TOP, 0xF0u);
        mem_write32(ctx, list + 0xCu, at), mem_write32(ctx, list + 0x14u, at);
        mem_write32(ctx, LON_CURSOR, wbase + at);
        for (uint32_t i = 0; i < g_lon_toggle_n; ++i) mem_write32(ctx, g_lon_toggle[i], g_lon_toggle_v1[i]);
        ++g_lon_gen;
        g_lon_inner = 1u, g_lon_draw = 1u;
        ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
        const int ok = lon_call_arm(ctx, LON_TOP);
        g_lon_draw = 0u, g_lon_inner = 0u;
        if (!ok) return;
        if (g_lon_learn && sub == 0u) lon_snap(ctx, 2), lon_learned(), g_lon_learn = 0u;
        const uint32_t n = mem_read32(ctx, list + 0x20u), arr = mem_read32(ctx, list + 0x18u);
        const uint32_t end = mem_read32(ctx, LON_CURSOR) - wbase;
        const uint32_t mine = n > own_n ? n - own_n : 0u;
        uint32_t *kept = g_lon_kept[g_lon_pending];
        for (uint32_t i = 0; i < mine && mine <= MSL_REQS; ++i)
            for (uint32_t w = 0; w < MSL_REQ_WORDS; ++w)
                kept[i * MSL_REQ_WORDS + w] = mem_read32(ctx, arr + ((own_n + i) * MSL_REQ_WORDS + w) * 4u);
        mem_write32(ctx, list + 0x20u, own_n);
        mem_write8(ctx, MSL_G_NNGX + 0x11u, n11), mem_write8(ctx, MSL_G_NNGX + 0x12u, n12), mem_write8(ctx, MSL_G_NNGX + 0x18u, n18);
        if (!mine || mine > MSL_REQS || mem_read32(ctx, list + 0x2Cu) != 0x300u || end >= wroom || !lon_jobs(ctx, kept, mine))
            break; /* not a list laid out as this game's: the images before the last left out */
        at = (end + 0xFFu) & ~0xFFu;
        /* the commands the draw built outside the list's buffer: copied past the image's own, as they are now */
        int fits = 1;
        for (uint32_t i = 0; i < mine && fits; ++i) {
            uint32_t *r = kept + i * MSL_REQ_WORDS;
            g_lon_moved_from[i] = 0u; /* (left from an earlier list, it sent one image's scene to other commands) */
            if ((r[0] & 0xFFu) != 1u || (r[1] >= wbase && r[1] < wbase + wroom)) continue;
            uint32_t to = 0u;
            for (uint32_t k = 0; k < i; ++k)
                if ((kept[k * MSL_REQ_WORDS] & 0xFFu) == 1u && g_lon_moved_from[k] == r[1]) to = kept[k * MSL_REQ_WORDS + 1u];
            if (!to) {
                if (other_base && other_at + r[2] + 0x1000u <= other_room) {
                    to = other_base + other_at;
                    other_at = (other_at + r[2] + 0xFFu) & ~0xFFu;
                } else {
                    if (at + r[2] >= wroom) { fits = 0; break; }
                    to = wbase + at;
                    at = (at + r[2] + 0xFFu) & ~0xFFu;
                }
                for (uint32_t w = 0; w < r[2] / 4u; ++w) mem_write32(ctx, to + w * 4u, mem_read32(ctx, r[1] + w * 4u));
            }
            g_lon_moved_from[i] = r[1];
            r[1] = to;
        }
        if (!fits) break;
        const uint32_t len = at - from;
        g_lon_save_n[g_lon_pending] = 0u;
        if (len <= LON_SAVE) { /* kept here, the place drawn in again by the next image */
            memcpy(g_lon_save[g_lon_pending], FASTMEM(ctx) + wbase + from, len);
            g_lon_save_at[g_lon_pending] = wbase + from, g_lon_save_n[g_lon_pending] = len;
            at = from;
        }
        g_lon_kept_n[g_lon_pending++] = mine;
        need = len + 0x4000u;
    }
    for (uint32_t w = 0; w < LON_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
    mem_write32(ctx, LON_CURSOR, cursor);
    if (g_lon_learn) lon_snaps_free(), g_lon_learn = 0u; /* no added draw made: nothing learned this step */
    for (uint32_t i = 0; i < g_lon_toggle_n; ++i) mem_write32(ctx, g_lon_toggle[i], g_lon_toggle_v1[i]);
    mem_write8(ctx, MSL_G_NNGX + 0x11u, n11), mem_write8(ctx, MSL_G_NNGX + 0x12u, n12), mem_write8(ctx, MSL_G_NNGX + 0x18u, n18);
    ctx->r[0] = g_lon_count - 1u; /* the host told again: the step's own image is the one under way */
    ctx->r[1] = g_lon_count;
    ctx->r[12] = 52u;
    SVC(LON_TOP, 0xF0u);
}
/* f_00108F80(): the frame's end, after the bottom screen's draw: the added images left out if it ran into them */
RECOMP_OVERRIDE(0x00108F80) {
    if (g_lon_pending && g_lon_list) {
        const uint32_t base = mem_read32(ctx, g_lon_list + 4u);
        const uint32_t end = mem_read32(ctx, LON_CURSOR) - base, count = mem_read32(ctx, g_lon_list + 0xCu);
        if (end > g_lon_first_at || count > g_lon_first_at) g_lon_pending = 0u;
    }
    CALL(RECOMP_ORIGINAL(0x00108F80));
}

/* at the step's list's run (the refresh's event): the images drawn before it run and shown first. The list's first
 * request copies the bottom screen drawn at the end of the list before out of the color buffer both screens are drawn in
 * (0x1F000000): the images draw there first, so that copy runs first, and leaves the list (as Rio 2016's) */
static void lon_run_pending(Context *ctx, uint32_t list) {
    const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
    const uint32_t n = mem_read32(ctx, list + 0x20u), arr = mem_read32(ctx, list + 0x18u);
    uint32_t first[MSL_REQ_WORDS], job[8];
    for (uint32_t w = 0; w < MSL_REQ_WORDS; ++w) first[w] = n ? mem_read32(ctx, arr + w * 4u) : 0u;
    if (n < 2u || n > MSL_REQS || mem_read32(ctx, list + 0x24u) || mem_read32(ctx, list + 0x28u) ||
        (first[0] & 0xFFu) != 3u || (first[4] >> 16) != 0x0140u || !msl_job(first, job)) {
        g_lon_pending = 0u; /* not the list laid out as known: no added image */
        return;
    }
    for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, job[w]);
    ctx->r[0] = scratch;
    ctx->r[12] = 80u;
    SVC(0x006A9880u, 0xF0u);
    for (uint32_t i = 1; i < n; ++i)
        for (uint32_t w = 0; w < MSL_REQ_WORDS; ++w)
            mem_write32(ctx, arr + ((i - 1u) * MSL_REQ_WORDS + w) * 4u, mem_read32(ctx, arr + (i * MSL_REQ_WORDS + w) * 4u));
    mem_write32(ctx, list + 0x20u, n - 1u);
    const uint32_t pending = g_lon_pending;
    g_lon_pending = 0u;
    for (uint32_t k = 0; k < pending; ++k) {
        ctx->r[0] = k;
        ctx->r[1] = g_lon_count;
        ctx->r[12] = 52u;
        SVC(0x006A9880u, 0xF0u);
        ctx->r[12] = 75u; /* the bottom screen: the last picture made */
        SVC(0x006A9880u, 0xF0u);
        if (g_lon_save_n[k]) memcpy(FASTMEM(ctx) + g_lon_save_at[k], g_lon_save[k], g_lon_save_n[k]);
        const uint32_t nj = lon_jobs(ctx, g_lon_kept[k], g_lon_kept_n[k]);
        for (uint32_t j = 0; j < nj; ++j) {
            for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_lon_jobs[j][w]);
            ctx->r[0] = scratch;
            ctx->r[12] = 80u;
            SVC(0x006A9880u, 0xF0u);
        }
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x006A9880u, 0xF0u);
        ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x006A9880u, 0xF0u);
    }
    ctx->r[0] = g_lon_count - 1u; /* the step's own image: the game's run */
    ctx->r[1] = g_lon_count;
    ctx->r[12] = 52u;
    SVC(0x006A9880u, 0xF0u);
}

/* nngxRunCmdlist(): at the refresh's event, the added images, then the game's own run */
RECOMP_OVERRIDE(0x006A9880) {
    const uint32_t saved_lr = ctx->r[14];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x006A9880u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t list = mem_read32(ctx, MSL_G_NNGX + 0x9Cu);
    if (g_lon_redrawn && saved_lr == 0x001F636Cu && list == g_lon_list) { /* the redraw's step: its images first */
        g_lon_redrawn = 0u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
        lon_run_pending(ctx, list);
        if (ctx->exit) return;
        g_msl_shown = 0u;
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x006A9880));
        return;
    }
    if (enabled && saved_lr == 0x001F636Cu && list) g_msl_shown = 0u; /* the game's own image, shown once, when waited for */
    ctx->r[14] = saved_lr;
    CALL(RECOMP_ORIGINAL(0x006A9880));
}

/* the main thread's wait for the end of the list's run (f_00128F8C): the step's own picture shown once it is made */
RECOMP_OVERRIDE(0x00116630) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x00116630));
    if (saved_lr == MSL_WAIT_LR && !g_msl_shown) {
        g_msl_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[0] = 7u; /* no native 53 first: the step after is drawn already, its list run next (53 ended it: the list pass left out) */
        ctx->r[12] = 54u;
        SVC(0x00116630u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}

/* TEST teleport: the scene manager's step f_001EAF0C (this in r0: +0x18 its state, +0x19 the scene, +0x1A the scene asked for,
 * -1 for none), the scene table at 0x007690F8 (name, constructor; 109 entries: 14 main_menu, 17 game_select, 23 event_select,
 * 31 title, 42..98 the events game_*). MSL_LOG logs the changes; MSL_SCENE=<index> asks for that scene once MSL_AFTER (default 1)
 * scene changes have been seen and the manager is idle (state 1, nothing asked). */
static uint32_t g_msl_last = 0xFFFFFFFFu, g_msl_changes = 0u, g_msl_done = 0u, g_msl_idle = 0u;
RECOMP_OVERRIDE(0x001EAF0C) {
    const uint32_t m = ctx->r[0];
    const uint32_t key = mem_read8(ctx, m + 0x18u) | mem_read8(ctx, m + 0x19u) << 8 | mem_read8(ctx, m + 0x1Au) << 16;
    if (key != g_msl_last) {
        g_msl_last = key;
        ++g_msl_changes;
        if (getenv("MSL_LOG")) fprintf(stderr, "[msl] scene manager state %u scene %d asked %d (change %u)\n", key & 0xFFu, (int8_t)(key >> 8), (int8_t)(key >> 16), g_msl_changes);
    }
    const char *want = getenv("MSL_SCENE");
    if (want && !g_msl_done && mem_read8(ctx, m + 0x18u) == 1u && (int8_t)mem_read8(ctx, m + 0x1Au) == -1) {
        const char *after = getenv("MSL_AFTER");
        if (++g_msl_idle > (after ? (uint32_t)atoi(after) : 60u)) {
            mem_write8(ctx, m + 0x1Au, (uint8_t)atoi(want));
            g_msl_done = 1u;
            if (getenv("MSL_LOG")) fprintf(stderr, "[msl] scene %s asked\n", want);
        }
    }
    CALL(RECOMP_ORIGINAL(0x001EAF0C));
}
