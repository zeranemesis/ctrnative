#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>

/* the images' budget (a real window only): the render waits for the display's refresh, then starts the list; the images
 * before the step's own run there, and what the step does after them (its update, its draws, the next render up to its
 * wait) must still fit before the next refresh of the step (30 a second), or the step waits one refresh more (50 ms
 * steps). The time after them is kept (an average of the last steps); an image is made only when it fits too */
static double spr_now_ms(void) { struct timespec t; timespec_get(&t, TIME_UTC); return t.tv_sec * 1000.0 + t.tv_nsec / 1e6; }
static void spr_render_at(double t);
static double g_k_in, g_k_out;
/* an image is begun when this share of its cost still fits before the refresh: the time left over at each step is then
 * half an image less on average (a whole one: 4.2 ms waited a step), the kick at most half an image late, made up at the
 * next step (the refresh's time kept on the display's own grid) */
static double g_spr_frac = 0.5;
static uint32_t g_spr_skips = 0u;
static uint32_t g_ran_sum = 0u, g_ran_pend = 0u, g_ran_why[3];
static double g_spr_loop_end = 0.0, g_spr_after = 0.0, g_spr_image = 4.0;
static int g_spr_budget = -1;
static uint32_t g_spr_why[5], g_spr_sum_pend = 0u, g_spr_nloops = 0u;
static uint32_t g_spr_gen_t = 0u, g_spr_nbrk = 0u, g_spr_nvs = 0u;

/*
 * Super Pokemon Rumble (EUR Rev 1, 0004000000066D00) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * Pokemon Rumble World's engine (Ambrella) over nngx of the 2011 SDK (state 0x007CCB50, Mario Tennis Open's code). One
 * step (f_0024753C, 30 a second): first the render f_001779B8 (waits for the list of the step before at its start,
 * f_00391CAC: nngxWaitCmdlistDone 0x0032A208, return 0x00391CCC; the display's refresh waited for; the list drawn at the
 * step before started, f_00391C50: nngxRunCmdlist 0x0032A234, return 0x00391C6C; the lists turned), then the game's
 * update, then the scene's draw f_0045D394 (a virtual call at 0x00247E04, return 0x00247E08) into the bound list.
 * Laid out as Rumble World's (see 0004000000185A00.c): the draw runs once per image shown, the step's own first, the
 * images before it after it in the list, run and shown when the game starts the list.
 * Before (bench-ref/avant-manques/0004000000066D00.c.avant-redessin-rumble): the finished list replayed (mode 3).
 */

enum {
    SPR_G_NNGX = 0x007CCB50u, SPR_G_SL = 0x006C7000u, SPR_CURSOR = 0x006CB188u, SPR_DRAW = 0x0045D394u,
    SPR_DRAW_LR = 0x00247E08u, SPR_KICK_LR = 0x00391C6Cu, SPR_WAIT = 0x0032A208u, SPR_WAIT_LR = 0x00391CCCu,
    SPR_SENTINEL = 0x0032A204u, SPR_REQS = 64, SPR_REQ_WORDS = 7, SPR_HEADER = 0x60,
    SPR_DYN = 0x00000000u, SPR_DYN_SIZE = 4
};

static uint32_t g_spr_shown = 1u; /* the step's own picture shown (at the wait for its run) */
static uint32_t g_spr_inner = 0u; /* the override's own call of the draw: the game's code runs as it is */
static uint32_t g_spr_draw = 0u;  /* the draw is under way: the matrices sent are the host's to place */
static uint32_t g_spr_gen = 0u;   /* the draw's number: the ranks below start again at each */
static uint32_t g_spr_added = 0u; /* an image before the step's own is being drawn */

static inline int spr_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = SPR_SENTINEL;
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
        if (ctx->r[15] == SPR_SENTINEL && !ctx->thumb) {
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

/* a request of the list as the GPU queue's own (id, its 7 words); 0: not one of the known ones */
static int spr_job(const uint32_t *r, uint32_t *j) {
    for (uint32_t w = 0; w < 8u; ++w) j[w] = 0u;
    switch (r[0] & 0xFFu) {
    case 0u: /* a copy to the GPU's memory (source, destination, size) */
        j[0] = 0x00u, j[1] = r[1], j[2] = r[2], j[3] = r[3];
        return 1;
    case 1u:
        j[0] = 0x01u, j[1] = r[1], j[2] = r[2];
        return 1;
    case 2u:
        j[0] = 0x02u;
        j[1] = r[1], j[2] = r[2], j[3] = r[1] ? r[1] + (r[3] & 0x7FFFFFu) : 0u;
        j[4] = r[4], j[5] = r[5], j[6] = r[4] ? r[4] + (r[6] & 0x7FFFFFu) : 0u;
        j[7] = (r[1] ? 1u | (r[3] >> 23) << 8 : 0u) | (r[4] ? 1u | (r[6] >> 23) << 8 : 0u) << 16;
        return 1;
    case 3u:
        if (r[5] != 8u) return 0;
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = 0x1000u;
        return 1;
    }
    return 0;
}

/* the images before the last, drawn into the list's command buffer past the step's own commands, their requests
 * kept here until the step's list starts */
enum { SPR_IMAGES = 8 };
static uint32_t g_spr_at[SPR_IMAGES], g_spr_end[SPR_IMAGES], g_spr_s1 = 0u, g_spr_first = 0u;
/* room left after the step's scene for what the render writes there (the top screen's end, the bottom screen; some
 * 0x2900 bytes), and after each image for the top screen's end copied */
enum { SPR_RENDER_ROOM = 0x20000u, SPR_TAIL_ROOM = 0x4000u };
static uint32_t g_spr_pending = 0u, g_spr_count = 1u;
/* each image before the step's own drawn at the same place past the render's room (one image's room is all the list
 * needs: with one copy of the scene each, 2 MB held 3 images of a heavy scene, 4 a step shown instead of 5), its
 * commands kept here and put back there before it runs */
static uint8_t *g_spr_kept[SPR_IMAGES];
static uint32_t g_spr_kept_room[SPR_IMAGES];

/* the jobs of an image before the last: its requests, every one but the bottom screen's transfer; 0: not the kind laid
 * out, or no top screen's picture (a loading) */
static uint32_t g_spr_jobs[SPR_REQS][8];
static uint32_t spr_jobs(const uint32_t *reqs, uint32_t n) {
    uint32_t nj = 0u, tops = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = reqs + i * SPR_REQ_WORDS;
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) continue; /* the bottom screen's */
        if (!spr_job(r, g_spr_jobs[nj])) return 0u;
        ++nj;
        tops += top;
    }
    return tops ? nj : 0u;
}

/* the matrices a draw writes into the list (tools/ctrn.py's natives 21 and 22), given to the host while the draw is
 * under way: a 3x4 and a 4x4 matrix written after their index command (r0 the list's place, r1 the matrix, r2 the
 * command). A matrix copied on the stack has no address of its own: named by the call that sends it and its rank
 * among that call's in this draw. shortcut: an object appearing or leaving shifts the ranks of its call site. */
enum { SPR_CALLS = 1024 };
static uint32_t g_spr_call_lr[SPR_CALLS], g_spr_call_gen[SPR_CALLS], g_spr_call_n[SPR_CALLS];
static uint32_t spr_stack_name(uint32_t lr) {
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (SPR_CALLS - 1u)) {
        if (g_spr_call_gen[h] != g_spr_gen) g_spr_call_gen[h] = g_spr_gen, g_spr_call_lr[h] = lr, g_spr_call_n[h] = 0u;
        else if (g_spr_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_spr_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}
static void spr_matrix(Context *ctx, uint32_t pc, uint32_t native) {
    if (g_spr_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? spr_stack_name(ctx->r[14]) : 0u;
        if (key && native == 22u) { /* no keyed 4x4 native (77 writes a 3x4): the game's own copy, not placed */
            CALL(RECOMP_ORIGINAL(0x002F350C));
            return;
        }
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : native;
        SVC(pc, 0xF0u);
        if (ctx->r[12] != 0) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    if (pc == 0x002F3488u) CALL(RECOMP_ORIGINAL(0x002F3488));
    else CALL(RECOMP_ORIGINAL(0x002F350C));
}
RECOMP_OVERRIDE(0x002F3488) { spr_matrix(ctx, 0x002F3488u, 21u); }
RECOMP_OVERRIDE(0x002F350C) { spr_matrix(ctx, 0x002F350Cu, 22u); }


/* DIAG (SPRDIFF=n: at the n-th draw): the game's data and bss written by the added draws, put back or not */
enum { SPR_D_LO = 0x0061F000u, SPR_D_HI = 0x007E6000u };
static uint32_t *g_spr_snap = 0, g_spr_ndraw = 0u, g_spr_diffing = 0u;
static void spr_diff_begin(Context *ctx) {
    ++g_spr_ndraw;
    g_spr_diffing = getenv("SPRDIFF") && (uint32_t)atoi(getenv("SPRDIFF")) == g_spr_ndraw;
    if (!g_spr_diffing) return;
    if (!g_spr_snap) g_spr_snap = (uint32_t *)malloc(SPR_D_HI - SPR_D_LO);
    for (uint32_t a = SPR_D_LO; a < SPR_D_HI; a += 4u) g_spr_snap[(a - SPR_D_LO) / 4u] = mem_read32(ctx, a);
    const uint32_t list = mem_read32(ctx, SPR_G_NNGX + 0x9Cu);
    fprintf(stderr, "[sprdiff] list %08X header:", list);
    for (uint32_t w = 0; w < 0x80u; w += 4u) fprintf(stderr, " %08X", mem_read32(ctx, list + w));
    fprintf(stderr, "\n");
    const uint32_t n = mem_read32(ctx, list + 0x20u), arr = mem_read32(ctx, list + 0x18u);
    for (uint32_t r = 0; r < n && r < 16u; ++r) {
        fprintf(stderr, "[sprdiff] req %u:", r);
        for (uint32_t w = 0; w < 7u; ++w) fprintf(stderr, " %08X", mem_read32(ctx, arr + (r * 7u + w) * 4u));
        fprintf(stderr, "\n");
    }
}
static void spr_diff_end(Context *ctx) {
    if (!g_spr_diffing) return;
    g_spr_diffing = 0u;
    uint32_t from = 0u, last = 0u, n = 0u;
    for (uint32_t a = SPR_D_LO; a < SPR_D_HI; a += 4u) {
        if (mem_read32(ctx, a) == g_spr_snap[(a - SPR_D_LO) / 4u]) continue;
        if (from && a - last <= 0x10u) { last = a; continue; }
        if (from) fprintf(stderr, "[sprdiff] changed %08X..%08X%s", from, last + 4u, "\n"), ++n;
        from = last = a;
    }
    if (from) fprintf(stderr, "[sprdiff] changed %08X..%08X%s", from, last + 4u, "\n"), ++n;
    fprintf(stderr, "[sprdiff] %u ranges still changed after the put back%s", n, "\n");
}

/* f_002FCE3C(scene, ...): a scene's objects drawn; it keeps where in the list its commands begin and end (+0xC8,
 * +0xCC: the game's cursor), which the game reads after. An image before the step's own leaves them as they were:
 * pointing into that image, the step's own picture came out other (the town's neon sign) */
RECOMP_OVERRIDE(0x002FCE3C) {
    if (!g_spr_added) {
        CALL(RECOMP_ORIGINAL(0x002FCE3C));
        return;
    }
    const uint32_t scene = ctx->r[0], c8 = mem_read32(ctx, scene + 0xC8u), cc = mem_read32(ctx, scene + 0xCCu);
    CALL(RECOMP_ORIGINAL(0x002FCE3C));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    mem_write32(ctx, scene + 0xC8u, c8), mem_write32(ctx, scene + 0xCCu, cc);
    RETURN_TO(back);
}

/* the scene's draw (f_0010B4B0 calls it at 0x0010B554) */
RECOMP_OVERRIDE(0x0045D394) {
    const uint32_t a0 = ctx->r[0], saved_lr = ctx->r[14];
    if (g_spr_inner || saved_lr != SPR_DRAW_LR) {
        CALL(RECOMP_ORIGINAL(0x0045D394));
        return;
    }
    const uint32_t sl = mem_read32(ctx, SPR_G_SL);
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0045D394u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[14] = saved_lr;
    const uint32_t list = mem_read32(ctx, SPR_G_NNGX + 0x9Cu);
    if (!enabled || !sl || (int32_t)mem_read32(ctx, sl) < 1 || !list) {
        CALL(RECOMP_ORIGINAL(0x0045D394));
        return;
    }

    /* the step before's list waited for and its picture shown before this step's images begin (the game waits for it in
     * the frame end, after this draw): the host reads that list as the step's last, not as one of this step's images */
    if (!g_spr_shown) {
        g_spr_shown = 1u;
        if (!spr_call_arm(ctx, SPR_WAIT)) return;
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0045D394u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0045D394u, 0xF0u);
    }
    ctx->r[0] = getenv("SPRMODE") ? (uint32_t)atoi(getenv("SPRMODE")) : 10u; /* the game draws every image, the host blends what the list holds but the matrices it placed (the
                       * bones), the picture shown a step after the draw as it is (no hold) */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x0045D394u, 0xF0u);
    const uint32_t count = getenv("SPRONE") ? 1u : ctx->r[0] ? (ctx->r[0] < SPR_IMAGES ? ctx->r[0] : SPR_IMAGES) : 1u;

    /* the step's own image first, drawn where the console draws it */
    ctx->r[0] = count - 1u;
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x0045D394u, 0xF0u);
    const uint32_t base = mem_read32(ctx, list + 4u), s0 = mem_read32(ctx, SPR_CURSOR) - base;
    ++g_spr_gen;
    g_spr_inner = 1u, g_spr_draw = 1u;
    ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
    if (!spr_call_arm(ctx, SPR_DRAW)) return;
    g_spr_draw = 0u, g_spr_inner = 0u;

    /* the images before it: each the list's start (what was written before the draw) copied, then its scene drawn,
     * past where the render goes on writing the step's list (its top screen's end, the bottom screen); all put back
     * as the step's own draw left it */
    uint32_t header[SPR_HEADER / 4u];
    for (uint32_t w = 0; w < SPR_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t cursor = mem_read32(ctx, SPR_CURSOR), room = header[2], own_n = header[8];
    const uint8_t n11 = mem_read8(ctx, SPR_G_NNGX + 0x11u), n12 = mem_read8(ctx, SPR_G_NNGX + 0x12u),
                  n18 = mem_read8(ctx, SPR_G_NNGX + 0x18u);
    uint32_t dyn[SPR_DYN_SIZE / 4u];
    for (uint32_t w = 0; SPR_DYN && w < SPR_DYN_SIZE / 4u; ++w) dyn[w] = mem_read32(ctx, SPR_DYN + w * 4u);
    spr_diff_begin(ctx);
    g_spr_s1 = cursor - base;
    uint32_t at = (g_spr_s1 + SPR_RENDER_ROOM + 0xFFu) & ~0xFFu;
    g_spr_first = at;
    g_spr_pending = 0u, g_spr_count = count;
    for (uint32_t sub = 0; sub + 1u < count && s0 < 0x10000u && at + s0 + g_spr_s1 + SPR_TAIL_ROOM < room; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x0045D394u, 0xF0u);
        for (uint32_t o = 0; o < s0; o += 4u) mem_write32(ctx, base + at + o, mem_read32(ctx, base + o));
        mem_write32(ctx, list + 0xCu, at + s0), mem_write32(ctx, list + 0x14u, at);
        mem_write32(ctx, SPR_CURSOR, base + at + s0);
        ++g_spr_gen;
        g_spr_inner = 1u, g_spr_draw = 1u, g_spr_added = 1u;
        ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
        const int ok = spr_call_arm(ctx, SPR_DRAW);
        g_spr_draw = 0u, g_spr_inner = 0u, g_spr_added = 0u;
        if (!ok) return;
        const uint32_t end = mem_read32(ctx, SPR_CURSOR) - base, n = mem_read32(ctx, list + 0x20u);
        mem_write32(ctx, list + 0x20u, own_n);
        mem_write8(ctx, SPR_G_NNGX + 0x11u, n11), mem_write8(ctx, SPR_G_NNGX + 0x12u, n12), mem_write8(ctx, SPR_G_NNGX + 0x18u, n18);
        if (n != own_n || end <= at + s0 || end + SPR_TAIL_ROOM >= room || (end & 7u))
            break; /* a draw that made requests of its own, or past the list: the images before the last left out */
        const uint32_t bytes = end - at;
        if (g_spr_kept_room[g_spr_pending] < bytes) {
            uint8_t *more = (uint8_t *)realloc(g_spr_kept[g_spr_pending], bytes);
            if (!more) break;
            g_spr_kept[g_spr_pending] = more, g_spr_kept_room[g_spr_pending] = bytes;
        }
        memcpy(g_spr_kept[g_spr_pending], mem_read_span(ctx, base + at, bytes), bytes);
        g_spr_at[g_spr_pending] = at, g_spr_end[g_spr_pending++] = end;
    }
    for (uint32_t w = 0; w < SPR_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
    mem_write32(ctx, SPR_CURSOR, cursor);
    mem_write8(ctx, SPR_G_NNGX + 0x11u, n11), mem_write8(ctx, SPR_G_NNGX + 0x12u, n12), mem_write8(ctx, SPR_G_NNGX + 0x18u, n18);
    for (uint32_t w = 0; SPR_DYN && w < SPR_DYN_SIZE / 4u; ++w) mem_write32(ctx, SPR_DYN + w * 4u, dyn[w]);
    spr_diff_end(ctx);
    ctx->r[0] = count - 1u; /* the host told again: the step's own image is the one under way */
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x0045D394u, 0xF0u);
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist(): the step's list started by the frame end (return 0x001292C8), past the game's wait for the display's
 * refresh: the images before the step's last run and shown first, then the step's own, its picture shown at the wait
 * for it */
/* the images before the step's own, run where the step's work is done and the render waits for the display's refresh
 * (f_00119240 called at 0x00177C40, the step's list already made): up to the refresh, the time left known instead of
 * guessed. The order shown is the same (the step before's own picture, these, then this step's own) */
static uint32_t g_spr_reqs_n = 0u, g_spr_reqs_sum = 0u, g_spr_reqs_bad = 0u;
static void spr_images(Context *ctx, double deadline) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12], saved_lr = ctx->r[14], r15 = ctx->r[15];
    const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
    uint32_t pending = g_spr_pending;
    g_spr_pending = 0u;
    /* the step's list as the render made it: its first request the top screen's commands from the list's start
     * (the scene, then what the render wrote after it), then the top screen's transfers */
    const uint32_t list = mem_read32(ctx, SPR_G_NNGX + 0x9Cu);
    const uint32_t n = list ? mem_read32(ctx, list + 0x20u) : 0u, arr = list ? mem_read32(ctx, list + 0x18u) : 0u;
    const uint32_t base = list ? mem_read32(ctx, list + 4u) : 0u, used = list ? mem_read32(ctx, list + 0xCu) : 0u;
    uint32_t reqs[SPR_REQS * SPR_REQ_WORDS];
    for (uint32_t k = 0; k < n && n <= SPR_REQS; ++k)
        for (uint32_t w = 0; w < SPR_REQ_WORDS; ++w) reqs[k * SPR_REQ_WORDS + w] = mem_read32(ctx, arr + (k * SPR_REQ_WORDS + w) * 4u);
    g_spr_reqs_n = n, g_spr_reqs_sum = 0u;
    for (uint32_t k = 0; k < n * SPR_REQ_WORDS && n <= SPR_REQS; ++k) g_spr_reqs_sum = g_spr_reqs_sum * 31u + reqs[k];
    /* the top screen's commands: first, or after the copies to the GPU's memory of a step that sends new textures (an
     * area entered: its images were all left out, a hole of 35 ms) */
    uint32_t f = 0u;
    while (f < n && n <= SPR_REQS && (reqs[f * SPR_REQ_WORDS] & 0xFFu) == 0u) ++f;
    const uint32_t top_end = n && n <= SPR_REQS && f < n && (reqs[f * SPR_REQ_WORDS] & 0xFFu) == 1u &&
                             reqs[f * SPR_REQ_WORDS + 1u] == base ? reqs[f * SPR_REQ_WORDS + 2u] : 0u;
    if (!top_end || top_end < g_spr_s1 || top_end - g_spr_s1 > SPR_TAIL_ROOM - 8u || used > g_spr_first ||
        mem_read32(ctx, list + 0x2Cu) != 0x300u) {
        if (getenv("SPRT")) {
            const uint32_t why = !top_end ? 0u : top_end < g_spr_s1 ? 1u : top_end - g_spr_s1 > SPR_TAIL_ROOM - 8u ? 2u : used > g_spr_first ? 3u : 4u;
            ++g_spr_why[why];
            if (g_spr_why[why] % 50u == 1u) fprintf(stderr, "[sprb] one image: reason %u (%u, %u, %u, %u, %u), top_end %X s1 %X used %X first %X\n", why, g_spr_why[0], g_spr_why[1], g_spr_why[2], g_spr_why[3], g_spr_why[4], top_end, g_spr_s1, used, g_spr_first);
        }
        pending = 0u;
    } /* not laid out as this game's, or the render wrote over the images: the step is one image */
    if (g_spr_budget < 0) g_spr_budget = getenv("CTRN_FIXED_STEP") || getenv("SPRNOB") ? 0 : 1;
    /* those copies first, once: the images draw with what they send, as the step's own does (its list sends them again) */
    for (uint32_t q = 0; q < f && pending; ++q) {
        spr_job(reqs + q * SPR_REQ_WORDS, g_spr_jobs[0]);
        for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_spr_jobs[0][w]);
        ctx->r[0] = scratch;
        ctx->r[12] = 80u;
        SVC(0x0032A234u, 0xF0u);
    }
    const double t0 = spr_now_ms();
    uint32_t k = 0;
    for (; k < pending; ++k) {
        /* the more urgent threads woken meanwhile run first, as on the console where the sound thread has its own
         * core: held up for the 15 to 20 ms of these images, it missed audio frames, its stream then added a
         * buffer still queued (a list closed on itself at 0x0014F128, thread 107 turning there forever) */
        ctx->host->svc(ctx, 0xFFu);
        if (ctx->exit) return;
        const double ti = spr_now_ms();
        if (getenv("SPRBRK") && k >= (uint32_t)atoi(getenv("SPRBRK"))) break;
        if (g_spr_budget && ti + g_spr_image * g_spr_frac > deadline) { g_spr_image *= 0.98; if (getenv("SPRT") && g_spr_nbrk++ < 400u) fprintf(stderr, "[sprb] break at %u of %u, %.2f ms in, deadline %.2f, image %.2f\n", k, pending, ti - t0, deadline - t0, g_spr_image); break; } /* late: straight to the step's own image (the cost thought a little lower, so that one spike does not stop them all) */
        /* the image's list: its start and scene, then the top screen's end copied (8 bytes of nothing before it
         * when its size would not be a multiple of 16) */
        uint32_t end = g_spr_end[k];
        memcpy(mem_write_span(ctx, base + g_spr_at[k], end - g_spr_at[k]), g_spr_kept[k], end - g_spr_at[k]);
        if ((end - g_spr_at[k] + top_end - g_spr_s1) & 8u) mem_write32(ctx, base + end, 0u), mem_write32(ctx, base + end + 4u, 0u), end += 8u;
        for (uint32_t o = g_spr_s1; o < top_end; o += 4u) mem_write32(ctx, base + end + o - g_spr_s1, mem_read32(ctx, base + o));
        uint32_t mine[SPR_REQS * SPR_REQ_WORDS], m = 0u;
        for (uint32_t w = 0; w < SPR_REQ_WORDS; ++w) mine[w] = reqs[f * SPR_REQ_WORDS + w];
        mine[1] = base + g_spr_at[k], mine[2] = end + top_end - g_spr_s1 - g_spr_at[k];
        for (uint32_t q = f + 1u; q < n; ++q) { /* the top screen's transfers, up to the bottom screen's commands */
            if ((reqs[q * SPR_REQ_WORDS] & 0xFFu) != 3u) break;
            ++m;
            for (uint32_t w = 0; w < SPR_REQ_WORDS; ++w) mine[m * SPR_REQ_WORDS + w] = reqs[q * SPR_REQ_WORDS + w];
        }
        ctx->r[0] = k;
        ctx->r[1] = g_spr_count;
        ctx->r[12] = 52u;
        SVC(0x0032A234u, 0xF0u);
        const uint32_t nj = spr_jobs(mine, m + 1u);
        ctx->r[12] = 75u; /* the bottom screen: the last picture made */
        SVC(0x0032A234u, 0xF0u);
        for (uint32_t q = 0; q < nj; ++q) {
            for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_spr_jobs[q][w]);
            ctx->r[0] = scratch;
            ctx->r[12] = 80u;
            SVC(0x0032A234u, 0xF0u);
        }
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0032A234u, 0xF0u);
        ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x0032A234u, 0xF0u);
        const double took = spr_now_ms() - ti;
        g_spr_image = took > g_spr_image ? g_spr_image * 0.7 + took * 0.3 : g_spr_image * 0.9 + took * 0.1;
    }
    g_spr_loop_end = spr_now_ms();
    g_ran_sum += k, g_ran_pend += pending, g_ran_why[pending == 0u ? 0 : k == pending ? 1 : 2]++;
    g_spr_sum_pend += pending, ++g_spr_nloops;
    if (getenv("SPRT") && (++g_spr_gen_t % 100u) == 0u)
        fprintf(stderr, "[sprb] after %.2f ms, image %.2f ms, loop %.2f ms, pending %.2f a step (%u steps)\n", g_spr_after, g_spr_image, g_spr_loop_end - t0, (double)g_spr_sum_pend / g_spr_nloops, g_spr_nloops), g_spr_sum_pend = 0u, g_spr_nloops = 0u;
    ctx->r[0] = g_spr_count - 1u; /* the step's own image again */
    ctx->r[1] = g_spr_count;
    ctx->r[12] = 52u;
    SVC(0x0032A234u, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12, ctx->r[14] = saved_lr, ctx->r[15] = r15;
}

RECOMP_OVERRIDE(0x0032A234) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr == SPR_KICK_LR && g_spr_pending) { /* not run at the refresh's wait (fixed step): here, with no time limit */
        spr_images(ctx, 1e300);
        if (ctx->exit) return;
    }
    if (saved_lr == SPR_KICK_LR && getenv("SPRT") && g_spr_reqs_n) {
        const uint32_t list = mem_read32(ctx, SPR_G_NNGX + 0x9Cu), n = mem_read32(ctx, list + 0x20u), arr = mem_read32(ctx, list + 0x18u);
        uint32_t sum = 0u;
        for (uint32_t k = 0; k < n * SPR_REQ_WORDS && n <= SPR_REQS; ++k) sum = sum * 31u + mem_read32(ctx, arr + k * 4u);
        if ((n != g_spr_reqs_n || sum != g_spr_reqs_sum) && g_spr_reqs_bad++ < 20u) fprintf(stderr, "[sprb] the requests changed between the wait and the kick (%u, %u)\n", g_spr_reqs_n, n);
        g_spr_reqs_n = 0u;
    }
    const double k_in = spr_now_ms();
    if (saved_lr == 0x00391CC4u) spr_render_at(k_in);
    CALL(RECOMP_ORIGINAL(0x0032A234));
    if (saved_lr == SPR_KICK_LR) g_spr_shown = 0u, g_k_in = k_in, g_k_out = spr_now_ms();
}

/* The game paces itself on time (0x00106540 to 0x00106580): its render (the list run at 0x00391CC4) comes when a
 * step's time has gone by since the last, sleeping a refresh at a time (f_0010A1B0) until then. Then the render
 * waits for the display's refresh (f_00119240 called at 0x00177C40) and kicks the step's list. The images before the
 * step's own are run in that wait, up to when the next render is due less the step's work after them (the kick, the
 * update and the draw), and the wait is not waited: what the step had left before its next render goes to the images
 * instead of a refresh waited for there and another in the pacing (a step's render at the refresh after its draw
 * left 13 ms for the images, at the next one 20). The game's own time is its pacing's, as before */
static double g_spr_L = 0.0, g_spr_period = 1000.0 / 30.0, g_spr_post = 12.0, g_spr_kick_at = 0.0, g_spr_lim = 0.0;

/* f_0010A1B0: the pacing's sleep of a refresh; its first of a step, where the step's work ended */
RECOMP_OVERRIDE(0x0010A1B0) {
    if (g_spr_lim == 0.0) g_spr_lim = spr_now_ms();
    CALL(RECOMP_ORIGINAL(0x0010A1B0));
}

/* the render's list run (at 0x00391CC4, f_00391CAC): the pacing let the step's render go */
static void spr_render_at(double t) {
    if (g_spr_kick_at > 0.0) {
        const double post = (g_spr_lim > 0.0 && g_spr_lim < t ? g_spr_lim : t) - g_spr_kick_at;
        if (post > 0.0 && post < 30.0) g_spr_post = post > g_spr_post ? g_spr_post * 0.5 + post * 0.5 : g_spr_post * 0.9 + post * 0.1;
    }
    if (g_spr_L > 0.0 && t - g_spr_L > 25.0 && t - g_spr_L < 45.0) g_spr_period = g_spr_period * 0.95 + (t - g_spr_L) * 0.05;
    g_spr_L = t, g_spr_lim = 0.0;
}

RECOMP_OVERRIDE(0x00119240) {
    const uint32_t back = ctx->r[14];
    if (back != 0x00177C44u) {
        CALL(RECOMP_ORIGINAL(0x00119240));
        return;
    }
    if (g_spr_pending && g_spr_L > 0.0 && !getenv("CTRN_FIXED_STEP") && !getenv("SPRNOSKIP")) {
        static double acc[6]; static uint32_t nacc = 0u;
        const double t_in = spr_now_ms();
        const double margin = getenv("SPRMARGIN") ? atof(getenv("SPRMARGIN")) : 1.0;
        if (getenv("SPRFRAC")) g_spr_frac = atof(getenv("SPRFRAC"));
        const double deadline = g_spr_L + g_spr_period - g_spr_post - margin;
        const uint32_t pend = g_spr_pending;
        spr_images(ctx, deadline);
        if (ctx->exit) return;
        const double t_out = spr_now_ms();
        acc[0] += t_in - g_spr_L, acc[1] += t_out - t_in, acc[2] += g_spr_post, acc[3] += g_spr_period, acc[4] += pend, acc[5] += deadline - t_out;
        if (++nacc == 100u && getenv("SPRT")) {
            fprintf(stderr, "[sprs] a step: render to the wait %.2f ms, images %.2f ms, work after %.2f ms, period %.2f ms, pending %.2f, left %.2f ms\n", acc[0] / 100, acc[1] / 100, acc[2] / 100, acc[3] / 100, acc[4] / 100, acc[5] / 100);
            fprintf(stderr, "[sprs] images run %u of %u, calls: all run %u, stopped %u\n", g_ran_sum, g_ran_pend, g_ran_why[1], g_ran_why[2]);
            g_ran_sum = g_ran_pend = g_ran_why[0] = g_ran_why[1] = g_ran_why[2] = 0u;
            for (int i = 0; i < 6; ++i) acc[i] = 0.0;
            nacc = 0u;
        }
        g_spr_kick_at = t_out;
        ctx->r[0] = mem_read32(ctx, SPR_G_NNGX + 0x158u); /* as the wait leaves it */
        RETURN_TO(back);
    }
    CALL(RECOMP_ORIGINAL(0x00119240));
    g_spr_kick_at = spr_now_ms();
}

/* nngxWaitCmdlistDone(): the game waits for the step's list at the next step (return 0x00129328): its picture is made,
 * shown now (when the draw above has not shown it already) */
RECOMP_OVERRIDE(0x0032A208) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x0032A208));
    if (saved_lr == SPR_WAIT_LR && !g_spr_shown) {
        g_spr_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0032A208u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0032A208u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}
