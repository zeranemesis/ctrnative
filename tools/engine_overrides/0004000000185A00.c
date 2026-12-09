#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>

/*
 * Pokemon Rumble World (EUR, 0004000000185A00) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * Ambrella's engine over nngx of the 2012 SDK (Super Pokemon Rumble's). One step (30 a second), from f_0010B4B0: the
 * scene's draw f_0011375C (called at 0x0010B554) writes the whole list of the step (both screens, its requests: the
 * commands, the top screen's transfers, the bottom's commands and transfer) into the bound list (nngx state 0x0067D930,
 * +0x9C), then the frame end f_00111134 (at 0x0010B55C) renders: f_001194A8 waits for the list of the step before
 * (nngxWaitCmdlistDone 0x0014E300, return 0x00129328), turns the draw queues, swaps the display's buffers and starts the
 * step's list (nngxRunCmdlist 0x0015CD64, return 0x001292C8).
 *
 * Here the draw runs once per image shown. The step's own image first, where the console draws it; then the images
 * before it, drawn again by nested calls, each after the one before in the list's command buffer (2 MiB, a step's list
 * some 20 KiB), its requests after the step's own (kept, then left out of the list), its changing data after the step's
 * own in the two buffers a draw writes it into (0x0067A4C8, set up by f_0011D884: 2 of 0x4C bytes, +0xC and +0x14 the
 * part used, +0x20 the draws; each draw takes 0x2D20 bytes more). Then all is put back as the step's own draw left it
 * (the list's 0x60-byte header, the game's command cursor 0x00622EB8, those buffers: left advanced, the console's draw
 * wrote elsewhere and Pikachu's pose came out other). At the start of the step's list, past the game's wait for the
 * display's refresh, the images before the last are run from their requests (native 80: none of their interrupts given
 * to the game, as the console never drew them) and shown through the host's queue (native 54, r0 7); the step's own
 * list is waited for and its picture shown at the next step's draw, before that step's images. Run at the draw
 * instead, the images took the 17 ms a step's refresh had left and the game waited for one refresh more (50 ms steps,
 * 2.1 images a step in a window). The host places each matrix the game sends (natives 21 and 22 below) where it is at
 * the image's time, and blends what the list holds besides (the bones; mode 10).
 * Before (bench-ref/avant-manques/0004000000185A00.c.avant-redessin-rumble): the finished list replayed (mode 3).
 *
 * The requests (28 bytes: kind, then its words) made into the GPU queue's own (id, its 7 words), as London 2012's:
 * 1 commands (address, size) -> 0x01; 2 a fill (start, value, size | width << 23 for each of two banks) -> 0x02;
 * 3 a transfer (in, out, in dims, out dims, 8) -> 0x03 with flags 0x1000.
 * shortcut: the transfer's flags are this game's (its word 8 only is known; anything else: the step is one image).
 * In an image before the last: every request but the bottom screen's transfer (the last bottom picture made is shown,
 * native 75; the right eye's transfer the host leaves out with the 3D slider down).
 */

enum {
    RW_G_NNGX = 0x0067D930u, RW_G_SL = 0x006229E8u, RW_CURSOR = 0x00622EB8u, RW_DRAW = 0x0011375Cu,
    RW_DRAW_LR = 0x0010B558u, RW_KICK_LR = 0x001292C8u, RW_WAIT = 0x0014E300u, RW_WAIT_LR = 0x00129328u,
    RW_SENTINEL = 0x0015CD60u, RW_REQS = 64, RW_REQ_WORDS = 7, RW_HEADER = 0x60,
    RW_DYN = 0x0067A4C8u, RW_DYN_SIZE = 2 * 0x4C
};

static uint32_t g_rw_shown = 1u; /* the step's own picture shown (at the wait for its run) */
static uint32_t g_rw_inner = 0u; /* the override's own call of the draw: the game's code runs as it is */
static uint32_t g_rw_draw = 0u;  /* the draw is under way: the matrices sent are the host's to place */
static uint32_t g_rw_gen = 0u;   /* the draw's number: the ranks below start again at each */

static inline int rw_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = RW_SENTINEL;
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
        if (ctx->r[15] == RW_SENTINEL && !ctx->thumb) {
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
static int rw_job(const uint32_t *r, uint32_t *j) {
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
    case 3u:
        if (r[5] != 8u) return 0;
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = 0x1000u;
        return 1;
    }
    return 0;
}

/* the images before the last, drawn into the list's command buffer past the step's own commands, their requests
 * kept here until the step's list starts */
enum { RW_IMAGES = 8 };
static uint32_t g_rw_kept[RW_IMAGES][RW_REQS * RW_REQ_WORDS], g_rw_kept_n[RW_IMAGES];
static uint32_t g_rw_pending = 0u, g_rw_count = 1u;

/* the jobs of an image before the last: its requests, every one but the bottom screen's transfer; 0: not the kind laid
 * out, or no top screen's picture (a loading) */
static uint32_t g_rw_jobs[RW_REQS][8];
static uint32_t rw_jobs(const uint32_t *reqs, uint32_t n) {
    uint32_t nj = 0u, tops = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = reqs + i * RW_REQ_WORDS;
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) continue; /* the bottom screen's */
        if (!rw_job(r, g_rw_jobs[nj])) return 0u;
        ++nj;
        tops += top;
    }
    return tops ? nj : 0u;
}

/* the matrices a draw writes into the list (tools/ctrn.py's natives 21 and 22), given to the host while the draw is
 * under way: a 3x4 and a 4x4 matrix written after their index command (r0 the list's place, r1 the matrix, r2 the
 * command). A matrix copied on the stack has no address of its own: named by the call that sends it and its rank
 * among that call's in this draw. shortcut: an object appearing or leaving shifts the ranks of its call site. */
enum { RW_CALLS = 1024 };
static uint32_t g_rw_call_lr[RW_CALLS], g_rw_call_gen[RW_CALLS], g_rw_call_n[RW_CALLS];
static uint32_t rw_stack_name(uint32_t lr) {
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (RW_CALLS - 1u)) {
        if (g_rw_call_gen[h] != g_rw_gen) g_rw_call_gen[h] = g_rw_gen, g_rw_call_lr[h] = lr, g_rw_call_n[h] = 0u;
        else if (g_rw_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_rw_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}
static void rw_matrix(Context *ctx, uint32_t pc, uint32_t native) {
    if (g_rw_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? rw_stack_name(ctx->r[14]) : 0u;
        if (key && native == 22u) { /* no keyed 4x4 native (77 writes a 3x4): the game's own copy, not placed */
            CALL(RECOMP_ORIGINAL(0x00182064));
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
    if (pc == 0x00182028u) CALL(RECOMP_ORIGINAL(0x00182028));
    else CALL(RECOMP_ORIGINAL(0x00182064));
}
RECOMP_OVERRIDE(0x00182028) { rw_matrix(ctx, 0x00182028u, 21u); }
RECOMP_OVERRIDE(0x00182064) { rw_matrix(ctx, 0x00182064u, 22u); }

/* the scene's draw (f_0010B4B0 calls it at 0x0010B554) */
RECOMP_OVERRIDE(0x0011375C) {
    const uint32_t a0 = ctx->r[0], saved_lr = ctx->r[14];
    if (g_rw_inner || saved_lr != RW_DRAW_LR) {
        CALL(RECOMP_ORIGINAL(0x0011375C));
        return;
    }
    const uint32_t sl = mem_read32(ctx, RW_G_SL);
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0011375Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[14] = saved_lr;
    const uint32_t list = mem_read32(ctx, RW_G_NNGX + 0x9Cu);
    if (!enabled || !sl || (int32_t)mem_read32(ctx, sl) < 1 || !list) {
        CALL(RECOMP_ORIGINAL(0x0011375C));
        return;
    }

    /* the step before's list waited for and its picture shown before this step's images begin (the game waits for it in
     * the frame end, after this draw): the host reads that list as the step's last, not as one of this step's images */
    if (!g_rw_shown) {
        g_rw_shown = 1u;
        if (!rw_call_arm(ctx, RW_WAIT)) return;
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0011375Cu, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0011375Cu, 0xF0u);
    }
    ctx->r[0] = 10u; /* the game draws every image, the host blends what the list holds but the matrices it placed (the
                       * bones), the picture shown a step after the draw as it is (no hold) */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x0011375Cu, 0xF0u);
    const uint32_t count = ctx->r[0] ? (ctx->r[0] < RW_IMAGES ? ctx->r[0] : RW_IMAGES) : 1u;

    /* the step's own image first, drawn where the console draws it */
    ctx->r[0] = count - 1u;
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x0011375Cu, 0xF0u);
    ++g_rw_gen;
    g_rw_inner = 1u, g_rw_draw = 1u;
    ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
    if (!rw_call_arm(ctx, RW_DRAW)) return;
    g_rw_draw = 0u, g_rw_inner = 0u;

    /* the images before it, each after it in the command buffer, the requests and the changing data's buffers; all put
     * back as the step's own draw left them */
    uint32_t header[RW_HEADER / 4u];
    for (uint32_t w = 0; w < RW_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t cursor = mem_read32(ctx, RW_CURSOR), base = header[1], room = header[2], own_n = header[8];
    const uint8_t n11 = mem_read8(ctx, RW_G_NNGX + 0x11u), n12 = mem_read8(ctx, RW_G_NNGX + 0x12u),
                  n18 = mem_read8(ctx, RW_G_NNGX + 0x18u);
    uint32_t dyn[RW_DYN_SIZE / 4u];
    for (uint32_t w = 0; w < RW_DYN_SIZE / 4u; ++w) dyn[w] = mem_read32(ctx, RW_DYN + w * 4u);
    uint32_t at = (header[3] + 0xFFu) & ~0xFFu; /* where the next image writes its commands */
    g_rw_pending = 0u, g_rw_count = count;
    for (uint32_t sub = 0; sub + 1u < count && at < room / 2u && header[3] == header[5]; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x0011375Cu, 0xF0u);
        mem_write32(ctx, list + 0xCu, at), mem_write32(ctx, list + 0x14u, at);
        mem_write32(ctx, RW_CURSOR, base + at);
        ++g_rw_gen;
        g_rw_inner = 1u, g_rw_draw = 1u;
        ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
        const int ok = rw_call_arm(ctx, RW_DRAW);
        g_rw_draw = 0u, g_rw_inner = 0u;
        if (!ok) return;
        const uint32_t n = mem_read32(ctx, list + 0x20u), arr = mem_read32(ctx, list + 0x18u), end = mem_read32(ctx, list + 0xCu);
        const uint32_t mine = n > own_n ? n - own_n : 0u;
        uint32_t *kept = g_rw_kept[g_rw_pending];
        for (uint32_t i = 0; i < mine && mine <= RW_REQS; ++i)
            for (uint32_t w = 0; w < RW_REQ_WORDS; ++w)
                kept[i * RW_REQ_WORDS + w] = mem_read32(ctx, arr + ((own_n + i) * RW_REQ_WORDS + w) * 4u);
        mem_write32(ctx, list + 0x20u, own_n);
        mem_write8(ctx, RW_G_NNGX + 0x11u, n11), mem_write8(ctx, RW_G_NNGX + 0x12u, n12), mem_write8(ctx, RW_G_NNGX + 0x18u, n18);
        if (!mine || mine > RW_REQS || mem_read32(ctx, list + 0x2Cu) != 0x300u || end >= room || !rw_jobs(kept, mine))
            break; /* not a list laid out as this game's: the images before the last left out */
        g_rw_kept_n[g_rw_pending++] = mine;
        at = (end + 0xFFu) & ~0xFFu;
    }
    for (uint32_t w = 0; w < RW_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
    mem_write32(ctx, RW_CURSOR, cursor);
    mem_write8(ctx, RW_G_NNGX + 0x11u, n11), mem_write8(ctx, RW_G_NNGX + 0x12u, n12), mem_write8(ctx, RW_G_NNGX + 0x18u, n18);
    for (uint32_t w = 0; w < RW_DYN_SIZE / 4u; ++w) mem_write32(ctx, RW_DYN + w * 4u, dyn[w]);
    ctx->r[0] = count - 1u; /* the host told again: the step's own image is the one under way */
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x0011375Cu, 0xF0u);
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist(): the step's list started by the frame end (return 0x001292C8), past the game's wait for the display's
 * refresh: the images before the step's last run and shown first, then the step's own, its picture shown at the wait
 * for it */
RECOMP_OVERRIDE(0x0015CD64) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr == RW_KICK_LR && g_rw_pending) {
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
        const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
        const uint32_t pending = g_rw_pending;
        g_rw_pending = 0u;
        for (uint32_t k = 0; k < pending; ++k) {
            ctx->r[0] = k;
            ctx->r[1] = g_rw_count;
            ctx->r[12] = 52u;
            SVC(0x0015CD64u, 0xF0u);
            const uint32_t nj = rw_jobs(g_rw_kept[k], g_rw_kept_n[k]);
            ctx->r[12] = 75u; /* the bottom screen: the last picture made */
            SVC(0x0015CD64u, 0xF0u);
            for (uint32_t j = 0; j < nj; ++j) {
                for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_rw_jobs[j][w]);
                ctx->r[0] = scratch;
                ctx->r[12] = 80u;
                SVC(0x0015CD64u, 0xF0u);
            }
            ctx->r[12] = 53u; /* subframe_end */
            SVC(0x0015CD64u, 0xF0u);
            ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
            ctx->r[12] = 54u;
            SVC(0x0015CD64u, 0xF0u);
            /* no native 63 here: the step's timing starts at the draw (native 51), so after the vsync wait every
               image looked late and was given up (2695 in 6000 frames); the host's queue paces them */
        }
        ctx->r[0] = g_rw_count - 1u; /* the step's own image again */
        ctx->r[1] = g_rw_count;
        ctx->r[12] = 52u;
        SVC(0x0015CD64u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[14] = saved_lr;
    }
    CALL(RECOMP_ORIGINAL(0x0015CD64));
    if (saved_lr == RW_KICK_LR) g_rw_shown = 0u;
}

/* nngxWaitCmdlistDone(): the game waits for the step's list at the next step (return 0x00129328): its picture is made,
 * shown now (when the draw above has not shown it already) */
RECOMP_OVERRIDE(0x0014E300) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x0014E300));
    if (saved_lr == RW_WAIT_LR && !g_rw_shown) {
        g_rw_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0014E300u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0014E300u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}
