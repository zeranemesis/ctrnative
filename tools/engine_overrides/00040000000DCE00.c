#include "overrides.h"
#include <stdlib.h>

/* The bottom screen drawn at every image (zero judder: its maps, menus and scrolling backgrounds moved 30 times a
 * second); CTRN_BAS_PAR_PAS=1, and on Android, at the step's last image only, as before (the GPU's cost) */
static int ctrn_bottom_every(void) {
    static int every = -1;
#if defined(__ANDROID__)
    if (every < 0) every = getenv("CTRN_BAS_PAR_PAS") ? atoi(getenv("CTRN_BAS_PAR_PAS")) == 0 : 0;
#else
    if (every < 0) every = !(getenv("CTRN_BAS_PAR_PAS") && atoi(getenv("CTRN_BAS_PAR_PAS")) != 0);
#endif
    return every;
}

/*
 * Mario Golf: World Tour (EUR, 00040000000DCE00) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * Camelot's engine (nw::gfx), 30 steps a second. The game's loop (f_0011FBB4), once per step: the step (the game's objects
 * updated, before the draw) and then, in the order the code has them:
 *   f_0010E51C(1, ..): the scenes drawn into the command list recorded in the ring (called at 0x00120298 - 4 only);
 *   f_001156F0(0x0064BCD8), f_0012D528 (the ring's scenes closed), f_00116688 (the recording ended);
 *   f_0010F78C(0): the previous list waited for and cleared, the list started (f_001D963C, overridden below, called at
 *   0x0010F868 - 4), the wait for the display's refreshes (two a step: the game's counters at 0x0070E4E0),
 *   nngxSwapbuffers(0x402), the ring turned;
 *   f_00124CCC and f_00131C80, the step's end.
 * Here the step runs once, and its drawing and sending run once per image shown: the images before the step's last
 * are made by this override (the draw, the same closing calls, the frame end without its waits, the list started,
 * waited for, shown through the host's queue), the step's last is the game's own course. The host places the camera
 * and each matrix the game sends (3x4 and 4x4 matrices, by the address the game reads them from: the natives at the
 * end of this file) where it is at the image's time.
 * Before (bench-ref/avant-manques/00040000000DCE00.c.avant-redessin-camelot): the finished command list replayed (mode 3).
 * nngx (same code as Majora's Mask 3D's): WaitCmdlistDone 0x001D9950, its state 0x00727BF8.
 */

enum { MGWT_G_NNGX = 0x00727BF8u, MGWT_SENTINEL = 0x001D9640u };


static uint32_t g_mgwt_gen = 0u; /* the draw's number: the ranks below start again at each */
enum { MGWT_CALLS = 1024 };
static uint32_t g_mgwt_call_lr[MGWT_CALLS], g_mgwt_call_gen[MGWT_CALLS], g_mgwt_call_n[MGWT_CALLS];
/* A matrix copied on the stack has no address of its own (the same place serves every object): named by the call that
 * sends it (its return address) and its rank among that call's in this draw, the same each step as the game draws in
 * the same order. f_005210F0's, sent for every model of the course, by the model and the mesh as well: by rank alone, a
 * model leaving the view gave the others its place for a step, the trees and the ground strewn about.
 * shortcut: an object appearing or leaving shifts the ranks of any other call site for that step. */
static uint32_t mgwt_stack_name(Context *ctx) {
    uint32_t lr = ctx->r[14];
    if (lr == 0x0052124Cu || lr == 0x005212B4u) /* its callers' r4 (the model) and r5 (the mesh), pushed */
        lr ^= mem_read32(ctx, ctx->r[13] + 0x74u) * 0x85EBCA77u ^ mem_read32(ctx, ctx->r[13] + 0x78u) * 0xC2B2AE3Du;
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (MGWT_CALLS - 1u)) {
        if (g_mgwt_call_gen[h] != g_mgwt_gen) g_mgwt_call_gen[h] = g_mgwt_gen, g_mgwt_call_lr[h] = lr, g_mgwt_call_n[h] = 0u;
        else if (g_mgwt_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_mgwt_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}

static uint32_t g_mgwt_draw = 0u;  /* the game's draw is under way: the matrices sent are the host's to place */
static uint32_t g_mgwt_sub = 0u;   /* the image under way */
static uint32_t g_mgwt_count = 1u; /* the step's images */
static uint32_t g_mgwt_pass = 0u;  /* an image of this override's own is under way (not the step's last) */

static inline int mgwt_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MGWT_SENTINEL;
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
        if (ctx->r[15] == MGWT_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            if (gone) ctx->host->svc(ctx, 0xFEu);
            return 1;
        }
        /* the translated code came all the way back for the host to carry on from r15 (calls nested too deep, say):
         * carried on here. Returning to the game's loop instead, it ran the rest outside this override and came back
         * to the sentinel, which is no code (New Super Mario Bros. 2 stopped on half its courses that way). */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) {
            gone = 1;
            ctx->host->svc(ctx, 0xFEu);
            continue;
        }
        if (ctx->exit) return 0;
        if (gone) ctx->host->svc(ctx, 0xFEu);
    }
}

static inline int mgwt_call(Context *ctx, uint32_t entry, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3;
    return mgwt_call_arm(ctx, entry);
}

/* f_0010E51C(r0 = 1): the game's draw of the step, called by the loop at 0x00120298 - 4 only */
RECOMP_OVERRIDE(0x0010E51C) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3];
    const uint32_t saved_lr = ctx->r[14];
    if (g_mgwt_pass || saved_lr != 0x00120298u) {
        CALL(RECOMP_ORIGINAL(0x0010E51C));
        return;
    }

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0010E51Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = saved_lr;
    if (!enabled) {
        g_mgwt_count = 1u;
        CALL(RECOMP_ORIGINAL(0x0010E51C));
        return;
    }

    /* the frame end's own rule (0x10F818: no display refresh since the last frame end -> wait for one), done here for the
     * step's images before the last: the old way showed all of the step's images once that refresh was past */
    if (mem_read32(ctx, 0x0070E4E0u) == mem_read32(ctx, 0x0070E4E0u + 4u)) {
        ctx->r[0] = 0x401u; /* nngxWaitVSync(0x401) */
        if (!mgwt_call_arm(ctx, 0x001D99ECu)) return;
    }
    ctx->r[0] = 2u; /* 2: the camera placed in what is sent only, one image per refresh of the display */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x0010E51Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    g_mgwt_count = sub_count;
    const uint32_t sp = ctx->r[13];

    for (uint32_t sub = 0; sub + 1u < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0010E51Cu, 0xF0u);
        g_mgwt_sub = sub;
        g_mgwt_pass = 1u;

        /* what the loop does before the draw, and the draw (the game's own frame, but for its step) */
        int ok = mgwt_call(ctx, 0x0011E75Cu, 0u, 0u, 0u, 0u);
        g_mgwt_draw = 1u, ++g_mgwt_gen;
        if (ok) ok = mgwt_call(ctx, 0x0010E51Cu, a0, a1, a2, a3);
        g_mgwt_draw = 0u;
        /* what follows it: the same closing calls the loop makes (the log and the counter left out) */
        if (ok) ok = mgwt_call(ctx, 0x001156F0u, 0x0064BCD8u, 0u, 0u, 0u);
        if (ok) {
            const uint32_t ring = mem_read32(ctx, 0x00721468u + 0x20u);
            const uint32_t count = (mem_read32(ctx, ring + 0x334u) - mem_read32(ctx, ring + 0x330u)) >> 2;
            mem_write32(ctx, sp, 0u); /* the stack argument */
            ok = mgwt_call(ctx, 0x0012D528u, mem_read32(ctx, 0x00721468u + 0x18u),
                           mem_read32(ctx, mem_read32(ctx, 0x00721468u + 0xCu) + 0x18u), count > 1u ? 1u : 0u, 0u);
        }
        if (ok) ok = mgwt_call(ctx, 0x00116688u, mem_read32(ctx, 0x00721468u + 0x20u), 0u, 0u, 0u);
        /* the frame end, without its waits for the display's refreshes (the game's counters said they were done), and
         * its swap of the pictures put back (one swap a step) */
        const uint32_t cnt_now = mem_read32(ctx, 0x0070E4E0u), cnt_prev = mem_read32(ctx, 0x0070E4E0u + 4u);
        const uint32_t swap0 = mem_read32(ctx, MGWT_G_NNGX + 0x14Cu), swap1 = mem_read32(ctx, MGWT_G_NNGX + 0x150u);
        mem_write32(ctx, 0x0070E4E0u + 4u, cnt_now - 2u);
        if (ok) ok = mgwt_call(ctx, 0x0010F78Cu, 0u, 0u, 0u, 0u);
        mem_write32(ctx, 0x0070E4E0u + 4u, cnt_prev);
        mem_write32(ctx, MGWT_G_NNGX + 0x14Cu, swap0);
        mem_write32(ctx, MGWT_G_NNGX + 0x150u, swap1);
        g_mgwt_pass = 0u;
        if (!ok) return;

        /* straight to the last image when late. The time left before the next image is not slept: this game's time is
         * moved by the host through its audio's deadlines, and the queue shows the images at the display's pace. */
        ctx->r[12] = 63u;
        SVC(0x0010E51Cu, 0xF0u);
        if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
    }

    /* the step's last image: the game's own draw and the rest of its loop, the host told where it is */
    ctx->r[0] = sub_count - 1u;
    ctx->r[1] = sub_count;
    ctx->r[12] = 52u;
    SVC(0x0010E51Cu, 0xF0u);
    g_mgwt_sub = sub_count - 1u;
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = saved_lr;
    g_mgwt_draw = 1u, ++g_mgwt_gen;
    CALL(RECOMP_ORIGINAL(0x0010E51C));
    g_mgwt_draw = 0u;
}

/* f_001D963C(r0 = the command list ring): start the step's list, called by the frame end (every image's) */
RECOMP_OVERRIDE(0x001D963C) {
    const uint32_t ring = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];

    if (g_mgwt_count < 2u || saved_lr != 0x0010F868u) {
        ctx->r[0] = ring;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x001D963C));
        return;
    }
    /* the list laid out as this game's are (else this image's list goes as it is, still run, waited for and shown) */
    const uint32_t cur_cl = mem_read32(ctx, MGWT_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    const int laid_out = cur_cl && !mem_read8(ctx, MGWT_G_NNGX + 0x11u) &&
                         (int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20;
    const uint32_t sub = g_mgwt_sub, sub_count = g_mgwt_count, is_last = sub + 1u >= sub_count;

    /* Requests of the list (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out)
     * run for nothing, left out of it (this game's list: the top screen's command buffers, its transfer, the bottom
     * screen's buffer, its transfer):
     *  - the bottom screen's, after the top screen's last transfer up to its own transfer (320 wide out), at every
     *    image but the step's last: 60 pictures a second, the most the bottom screen is to show. The host shows the
     *    last bottom picture made (native 75);
     *  - the right eye's, after the top screen's first transfer up to its second one, to another picture, at every
     *    image while the 3D slider is at 0: that picture is never shown.
     * Nothing is left out when the list is not laid out that way. */
    enum { MGWT_REQS = 64, MGWT_REQ_WORDS = 7 };
    uint32_t reqs[MGWT_REQS * MGWT_REQ_WORDS];
    const uint32_t req_arr = laid_out ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    uint32_t bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    const int have_reqs = laid_out && req_arr && saved_20 <= MGWT_REQS - 4 && !saved_24 && !saved_28;
    if (have_reqs) {
        int32_t top[2] = {-1, -1};
        uint32_t tops = 0u;
        for (uint32_t i = 0; i < saved_20 * MGWT_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * MGWT_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
                if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
                if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * MGWT_REQ_WORDS + 2] != reqs[top[1] * MGWT_REQ_WORDS + 2] &&
                    reqs[top[0] * MGWT_REQ_WORDS + 4] == reqs[top[1] * MGWT_REQ_WORDS + 4])
                    right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
                break;
            }
            if (tops == 2u) break; /* not the layout known */
            top[tops++] = (int32_t)i;
        }
    }
    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x001D963Cu, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    if (have_reqs) { /* the list without the requests run for nothing, the surfaces put back */
        uint32_t n = 0u;
        /* Golf's list clears what it draws over (Mario Golf needs no copy of the surfaces put back, as NSMB2 does). */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: in the menus the top screen's colour buffer is cleared there, after its
             * transfer, for the next picture; left out, the images between would draw over the one before */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MGWT_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < MGWT_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MGWT_REQ_WORDS + w) * 4u, reqs[i * MGWT_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
    }

    ctx->r[0] = ring;
    ctx->r[14] = saved_lr;
    CALL(RECOMP_ORIGINAL(0x001D963C));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u), result = ctx->r[0];

    /* this image's list run (the game waits for it at the next frame: the picture is wanted now, to be shown) */
    const int ok = mgwt_call_arm(ctx, 0x001D9950u);
    ctx->r[12] = 53u; /* subframe_end */
    SVC(0x001D963Cu, 0xF0u);
    if (!ok) return;

    /* into the host's queue, shown from there at the display's own pace: the picture this image's transfer made (7),
     * not the buffer swapped to, which every image of the step put back to the one of the step before */
    ctx->r[0] = 7u;
    ctx->r[12] = 54u;
    SVC(0x001D963Cu, 0xF0u);
    ctx->r[0] = result;
    RETURN_TO(back);
}

/* the graphics natives (tools/ctrn.py's GFX_NATIVES, those New Super Mario Bros. 2 has): the matrices a draw writes into
 * the list, given to the host while the game's draw is under way (they run as the game's own code otherwise) */
RECOMP_OVERRIDE(0x004A6AA8) {
    if (g_mgwt_draw) {
        ctx->r[12] = 19u;
        SVC(0x004A6AA8u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x004A6AA8));
}

RECOMP_OVERRIDE(0x00161E80) {
    if (g_mgwt_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? mgwt_stack_name(ctx) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 21u;
        SVC(0x00161E80u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00161E80));
}

RECOMP_OVERRIDE(0x00293F90) {
    if (g_mgwt_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? mgwt_stack_name(ctx) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 21u;
        SVC(0x00293F90u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00293F90));
}

RECOMP_OVERRIDE(0x00161EBC) {
    if (g_mgwt_draw) {
        ctx->r[12] = 22u;
        SVC(0x00161EBCu, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00161EBC));
}

RECOMP_OVERRIDE(0x00294014) {
    if (g_mgwt_draw) {
        ctx->r[12] = 22u;
        SVC(0x00294014u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00294014));
}

RECOMP_OVERRIDE(0x00294060) {
    if (g_mgwt_draw) {
        ctx->r[12] = 23u;
        SVC(0x00294060u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00294060));
}

RECOMP_OVERRIDE(0x00293F58) {
    if (g_mgwt_draw) {
        ctx->r[12] = 27u;
        SVC(0x00293F58u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00293F58));
}

RECOMP_OVERRIDE(0x00293ED0) {
    if (g_mgwt_draw) {
        ctx->r[12] = 28u;
        SVC(0x00293ED0u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00293ED0));
}

