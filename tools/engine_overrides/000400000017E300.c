#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/*
 * Mario & Sonic at the Rio 2016 Olympic Games (EUR, 000400000017E300) - the game draws every image itself (Super Mario 3D
 * Land's way: the redraw below); the replay of the step's command list described here where that is not taken.
 *
 * SEGA's engine, the same family as the London 2012 one (0004000000054900.c), on nngx's state 0x008C81B8 (+0x11 running,
 * +0x12, +0x18, +0x9C the bound list, +0xA0 the list run; +0x154/+0x158 the refresh counts of the top/bottom screen).
 * The list is run by the refresh's event: the callback f_0026B2A8(display) (registered by 0x00240630 for the event
 * 0x402 through 0x007186EC) clears its bit of the flags 0x008A8B90 (f_006201B0) and, when both are clear, tail-calls
 * nngxRunCmdlist (0x00718614, the bound list); the lists alternate (two objects) and carry the display transfers
 * (request kind 3). nngxWaitCmdlistDone 0x00111428.
 * Here, at that run only (lr 0x0026B2B4), the list is run K times, one image per refresh of the display, each with
 * its moving matrices placed at its time by the host and the top screen's picture its transfer made shown by the host
 * (native 54, r0 7); the step's last image is the game's own list.
 *
 * shortcut: the finished list is replayed, not redrawn (the game's draw function is not called K times); the bottom-screen
 * requests, the commands after the last top transfer and the right-eye block are skipped in the intermediate images, the
 * last image runs everything. Upgrade to a real redraw if a title needs per-image matrices the list cannot carry.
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

/* The list is run by the refresh's event on nngx's own interrupt thread, which also finishes every request of the list
 * (f_0012507C, from the handlers of the transfers, the fills and the 3D commands): waiting for the list there would never
 * return. So the first image is started here and the next ones are started by the end of the one before (below). */
static uint32_t g_msr_active = 0u, g_msr_sub = 0u, g_msr_count = 0u, g_msr_list = 0u;
static uint32_t g_msr_s20, g_msr_s24, g_msr_s28, g_msr_s30, g_msr_s34;
static uint8_t g_msr_s18;

/* The list's requests (28 bytes each: the kind (1 commands, 2 a fill, 3 a transfer to a screen), for a transfer its picture
 * address, size in and size out) are 0..n of the array at list+0x18. As the Mario Party Top 100 override leaves them out, at
 * every image but the step's last: the bottom screen's transfer (width 0x140) and its commands after the last top transfer
 * (its fills kept), the right eye's block (from the first top transfer to the second, to another picture) while the 3D slider
 * is at 0. */
enum { MSR_REQS = 64, MSR_REQ_WORDS = 7 };
static uint32_t g_msr_reqs[MSR_REQS * MSR_REQ_WORDS], g_msr_arr;
static uint8_t g_msr_skip[MSR_REQS];

/* 0: the list is not one of a picture (no top transfer) */
static int msr_scan(Context *ctx) {
    const uint32_t n = g_msr_s20;
    int32_t top[2] = {-1, -1}, last_top = -1;
    uint32_t tops = 0u;
    memset(g_msr_skip, 0, sizeof g_msr_skip);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = g_msr_reqs + i * MSR_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) {
            continue; /* kept: the host shows a picture when the bottom screen's transfer has run (Gsp::on_picture) */
        } else if ((r[4] >> 16) != 0x0190u) { /* a copy to a texture, not a screen: not a picture */
            continue;
        } else {
            if (tops < 2u) top[tops] = (int32_t)i;
            ++tops, last_top = (int32_t)i;
        }
    }
    if (!tops) return 0;
    if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && g_msr_reqs[top[0] * MSR_REQ_WORDS + 2] != g_msr_reqs[top[1] * MSR_REQ_WORDS + 2] &&
        g_msr_reqs[top[0] * MSR_REQ_WORDS + 4] == g_msr_reqs[top[1] * MSR_REQ_WORDS + 4])
        for (int32_t i = top[0] + 1; i <= top[1]; ++i) g_msr_skip[i] = 1u;
    return 1;
}

/* the list as the next image runs it: the counters put back as the game left them (the run uses them up), the requests of
 * the image */
static void msr_prepare(Context *ctx, int is_last) {
    const uint32_t list = g_msr_list;
    uint32_t n = 0u;
    for (uint32_t i = 0; i < g_msr_s20; ++i) {
        if (!is_last && g_msr_skip[i]) continue;
        for (uint32_t w = 0; w < MSR_REQ_WORDS; ++w)
            mem_write32(ctx, g_msr_arr + (n * MSR_REQ_WORDS + w) * 4u, g_msr_reqs[i * MSR_REQ_WORDS + w]);
        ++n;
    }
    mem_write32(ctx, list + 0x20u, n);
    mem_write32(ctx, list + 0x24u, g_msr_s24);
    mem_write32(ctx, list + 0x28u, g_msr_s28);
    mem_write32(ctx, list + 0x30u, g_msr_s30);
    mem_write32(ctx, list + 0x34u, g_msr_s34);
    mem_write8(ctx, MSR_G_NNGX + 0x18u, g_msr_s18);
    mem_write8(ctx, MSR_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, MSR_G_NNGX + 0x12u, 0u);
}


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
 * 0x0012FD30; one from the stack or a scratch place named by its call, the caller's objects and its rank) where it
 * is at the image's time, and blends what the list holds besides (mode 10). As Pokemon Rumble World's.
 * MSR_REJOUE=1: the replay above only. Before (bench-ref/avant-manques/000400000017E300.c.avant-redessin): the replay. */
enum { RIO_TOP = 0x006191F4u, RIO_TOP_LR = 0x002407B8u, RIO_CURSOR = 0x0088A40Cu, RIO_WAIT = 0x00111428u,
       RIO_HEADER = 0x60u, RIO_GAP = 0x18000u /* the bottom screen's draw: up to 0x12E38 bytes seen (100 m) */, RIO_REQS = 64, RIO_IMAGES = 8, RIO_CALLS = 1024, RIO_SEEN = 4096, RIO_SCRATCH = 256 };
static uint32_t g_rio_draw = 0u;    /* a top screen's draw is under way: the matrices sent are the host's to place */
static uint32_t g_rio_inner = 0u;   /* the override's own call of the top screen's draw */
static uint32_t g_rio_step = 0u;    /* the step's own top screen drawn here: its images before it drawn right after it */
static uint32_t g_rio_count = 1u;
static uint32_t g_rio_own = 0u;     /* the step's own list run: its picture still to show */
static uint32_t g_rio_list = 0u;
static uint32_t g_rio_gen = 0u;
static uint32_t g_rio_kept[RIO_IMAGES][RIO_REQS * MSR_REQ_WORDS], g_rio_kept_n[RIO_IMAGES], g_rio_pending = 0u;
static uint32_t g_rio_moved_from[RIO_REQS];
static uint32_t g_rio_other = 0u; /* the list of the step before, when another: run and waited for (its picture shown at this
                                     step's top screen's draw), its buffer's second half free till the game's next draw */

/* names of the matrices that have no address of their own (a copy on the stack, or a scratch place the game builds
 * many objects' matrices in, one after the other): the call that sends it, the objects the caller works on (its saved
 * registers into the heap) and its rank among those in this draw */
static uint32_t g_rio_call_lr[RIO_CALLS], g_rio_call_gen[RIO_CALLS], g_rio_call_n[RIO_CALLS];
static uint32_t rio_stack_name(Context *ctx, uint32_t lr) {
    for (uint32_t r = 4; r < 12u; ++r)
        if (ctx->r[r] >= 0x08000000u && ctx->r[r] < 0x10000000u) lr = (lr ^ ctx->r[r]) * 0x01000193u;
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (RIO_CALLS - 1u)) {
        if (g_rio_call_gen[h] != g_rio_gen) g_rio_call_gen[h] = g_rio_gen, g_rio_call_lr[h] = lr, g_rio_call_n[h] = 0u;
        else if (g_rio_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_rio_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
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
static void rio_rows3(Context *ctx, uint32_t pc) {
    if (g_rio_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = rio_on_stack(ctx, from) || rio_is_scratch(ctx, from, 12u) ? rio_stack_name(ctx, ctx->r[14]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 21u;
        SVC(pc, 0xF0u);
        if (ctx->r[12] != 0) { RETURN_TO(ctx->r[14]); return; }
    }
    if (pc == 0x0012FD68u) CALL(RECOMP_ORIGINAL(0x0012FD68));
    else CALL(RECOMP_ORIGINAL(0x00148E08));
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
/* a bone's matrix into the palette (r0, the place, r1 the source) */
RECOMP_OVERRIDE(0x0012FD30) {
    if (g_rio_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = rio_on_stack(ctx, from) || rio_is_scratch(ctx, from, 12u) ? rio_stack_name(ctx, ctx->r[14]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 78u : 27u;
        SVC(0x0012FD30u, 0xF0u);
        if (ctx->r[12] != 0) { RETURN_TO(ctx->r[14]); return; }
    }
    CALL(RECOMP_ORIGINAL(0x0012FD30));
}
RECOMP_OVERRIDE(0x0012FD68) { rio_rows3(ctx, 0x0012FD68u); }
RECOMP_OVERRIDE(0x00148E08) { rio_rows3(ctx, 0x00148E08u); }
RECOMP_OVERRIDE(0x0012FDEC) { rio_rows4(ctx, 0x0012FDECu); }
RECOMP_OVERRIDE(0x00148E44) { rio_rows4(ctx, 0x00148E44u); }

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
    case 3u:
        if (r[5] != 8u) return 0; /* shortcut: the transfer's flags known for its word 8 only (the step: one image) */
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = 0x1000u;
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
        if (transfer && !top) continue;               /* the bottom screen's */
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

static void rio_added(Context *ctx);
/* f_006191F4(scene): the top screen's draw; the step's own one at 0x002407B4 */
RECOMP_OVERRIDE(0x006191F4) {
    const uint32_t a0 = ctx->r[0], saved_lr = ctx->r[14];
    if (g_rio_inner || saved_lr != RIO_TOP_LR || getenv("MSR_REJOUE")) {
        CALL(RECOMP_ORIGINAL(0x006191F4));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(RIO_TOP, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[14] = saved_lr;
    const uint32_t list = mem_read32(ctx, MSR_G_NNGX + 0x9Cu);
    if (!enabled || !list || g_msr_active) {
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
    ctx->r[0] = 10u; /* the game draws every image, the host blends what the list holds but the matrices it placed */
    ctx->r[12] = 51u;
    SVC(RIO_TOP, 0xF0u);
    g_rio_count = ctx->r[0] ? (ctx->r[0] < RIO_IMAGES ? ctx->r[0] : RIO_IMAGES) : 1u;
    ctx->r[0] = g_rio_count - 1u; /* the step's own image first, drawn where the console draws it */
    ctx->r[1] = g_rio_count;
    ctx->r[12] = 52u;
    SVC(RIO_TOP, 0xF0u);
    ++g_rio_gen;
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
static uint32_t g_rio_first_at = 0u; /* where the added images' commands begin in the list's buffer */
static void rio_added(Context *ctx) {
    const uint32_t list = g_rio_list, a0 = g_rio_step;
    if (!a0 || g_rio_inner || mem_read32(ctx, MSR_G_NNGX + 0x9Cu) != list) return;
    uint32_t header[RIO_HEADER / 4u];
    for (uint32_t w = 0; w < RIO_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t cursor = mem_read32(ctx, RIO_CURSOR), base = header[1], room = header[2], own_n = header[8];
    const uint8_t n11 = mem_read8(ctx, MSR_G_NNGX + 0x11u), n12 = mem_read8(ctx, MSR_G_NNGX + 0x12u),
                  n18 = mem_read8(ctx, MSR_G_NNGX + 0x18u);
    const uint32_t used = cursor - base > header[3] ? cursor - base : header[3];
    uint32_t at = (used + RIO_GAP + 0xFFu) & ~0xFFu; /* where the next image writes its commands */
    g_rio_first_at = at;
    g_rio_pending = 0u;
    /* the room an image takes (its commands and the scene's copied): the step's whole list's at first, then the last
       image's; an image only drawn where that is left, the game's draw never running past the list's buffer */
    /* the scene's commands copied into the other list's buffer's second half while there is room (its first half left to
       the game, which binds it at this frame's end), else into this one's (Londres 2012's way) */
    const uint32_t other = g_rio_other != list ? g_rio_other : 0u;
    const uint32_t other_base = other ? mem_read32(ctx, other + 4u) : 0u, other_room = other ? mem_read32(ctx, other + 8u) : 0u;
    uint32_t other_at = other_room / 2u;
    g_rio_other = list;
    uint32_t need = used + (other ? 0x8000u : 0x30000u);
    for (uint32_t sub = 0; sub + 1u < g_rio_count && at + need <= room && cursor >= base; ++sub) {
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
        if (!ok) return;
        if (g_rio_learn && sub == 0u) rio_snap(ctx, 2), rio_learned(), g_rio_learn = 0u;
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
    for (uint32_t w = 0; w < RIO_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
    mem_write32(ctx, RIO_CURSOR, cursor);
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
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr == 0x0026B2B4u && !g_msr_active) { /* the cadence: list runs against refreshes of the top screen */
        static uint32_t runs = 0u;
        if (getenv("MSR_LOG") && ++runs % 60u == 0u)
            fprintf(stderr, "[msr] runs %u refresh %u%c", runs, mem_read32(ctx, MSR_G_NNGX + 0x154u), 10);
    }
    if (!g_msr_active && saved_lr == 0x0026B2B4u && g_rio_own == 2u) { /* the redraw's step: its images first */
        if (g_rio_pending) rio_run_pending(ctx);
        if (ctx->exit) return;
        g_rio_own = 1u;
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    if (g_msr_active || saved_lr != 0x0026B2B4u) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    /* TEST knob: MSR_AFTER=<n> leaves the game's own run until the top screen's refresh count is n (a test reaching a zone
     * without drawing the images added all along the way) */
    static int after_read = 0;
    static uint32_t after = 0u;
    if (!after_read) after_read = 1, after = getenv("MSR_AFTER") ? (uint32_t)atoi(getenv("MSR_AFTER")) : 0u;
    if (mem_read32(ctx, MSR_G_NNGX + 0x154u) < after) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00718614u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t list = mem_read32(ctx, MSR_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = list ? mem_read32(ctx, list + 0x20u) : 0u;
    const uint32_t saved_24 = list ? mem_read32(ctx, list + 0x24u) : 0u;
    const uint32_t saved_28 = list ? mem_read32(ctx, list + 0x28u) : 0u;
    if (!enabled || !list || mem_read8(ctx, MSR_G_NNGX + 0x11u) || mem_read32(ctx, list + 0x2Cu) != 0x300u ||
        !((int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20)) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    g_msr_s20 = saved_20, g_msr_s24 = saved_24, g_msr_s28 = saved_28;
    g_msr_s30 = mem_read32(ctx, list + 0x30u);
    g_msr_s34 = mem_read32(ctx, list + 0x34u);
    g_msr_s18 = mem_read8(ctx, MSR_G_NNGX + 0x18u);
    g_msr_arr = mem_read32(ctx, list + 0x18u);
    if (!g_msr_arr || saved_20 > MSR_REQS) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    for (uint32_t i = 0; i < saved_20 * MSR_REQ_WORDS; ++i) g_msr_reqs[i] = mem_read32(ctx, g_msr_arr + i * 4u);
    if (!msr_scan(ctx)) { /* not a list with a picture: the game's own run */
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x00718614u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    if (count < 2u) {
        CALL(RECOMP_ORIGINAL(0x00718614));
        return;
    }
    ctx->r[0] = 0u;
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x00718614u, 0xF0u);
    g_msr_active = 1u, g_msr_sub = 0u, g_msr_count = count, g_msr_list = list;
    msr_prepare(ctx, 0);
    if (getenv("MSR_LOG")) fprintf(stderr, "[msr] image 0/%u started%c", count, 10);
    CALL(RECOMP_ORIGINAL(0x00718614));
}

/* the end of a request (the transfers', the fills', the 3D commands'): the last one of a replayed list ends the image,
 * and the next image's run is started from here */
RECOMP_OVERRIDE(0x0012507C) {
    CALL(RECOMP_ORIGINAL(0x0012507C));
    if (g_rio_own == 1u && !g_msr_active && !mem_read8(ctx, MSR_G_NNGX + 0x11u) && mem_read32(ctx, MSR_G_NNGX + 0xA0u) == g_rio_list) {
        const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
        uint32_t keep[16];
        for (uint32_t i = 0; i < 16u; ++i) keep[i] = ctx->r[i];
        rio_show_own(ctx, 0x0012507Cu);
        if (ctx->exit) return;
        for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep[i];
        RETURN_TO(back);
        return;
    }
    if (!g_msr_active || mem_read8(ctx, MSR_G_NNGX + 0x11u) || mem_read32(ctx, MSR_G_NNGX + 0xA0u) != g_msr_list) return;
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    uint32_t keep[16];
    for (uint32_t i = 0; i < 16u; ++i) keep[i] = ctx->r[i];
    const uint32_t keep_thumb = ctx->thumb;

    ctx->r[12] = 53u; /* subframe_end */
    SVC(0x0012507Cu, 0xF0u);
    /* into the host's queue: the top screen's picture this image's transfer made (7), not the buffer the screens' registers
     * point at, which the game swaps only once a step (every image of a step showed the picture of the step before) */
    ctx->r[0] = 7u;
    ctx->r[12] = 54u;
    SVC(0x0012507Cu, 0xF0u);
    uint32_t sub = g_msr_sub;
    int ok = 1;
    if (sub + 1u >= g_msr_count) {
        g_msr_active = 0u;
    } else {
        ctx->r[12] = 63u;
        SVC(0x0012507Cu, 0xF0u);
        sub = (ctx->r[2] && sub + 2u < g_msr_count) ? g_msr_count - 1u : sub + 1u;
        g_msr_sub = sub;
        ctx->r[0] = sub;
        ctx->r[1] = g_msr_count;
        ctx->r[12] = 52u;
        SVC(0x0012507Cu, 0xF0u);
        msr_prepare(ctx, ctx->r[1]); /* r1: the last image of the step */
        if (getenv("MSR_LOG")) fprintf(stderr, "[msr] image %u/%u started%c", sub, g_msr_count, 10);
        ok = msr_call_arm(ctx, 0x00718614u); /* nngxRunCmdlist (the bound list) */
    }
    if (!ok) return;
    for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep[i];
    ctx->thumb = keep_thumb;
    RETURN_TO(back);
}

