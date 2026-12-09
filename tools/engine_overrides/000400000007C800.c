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
 * Mario Tennis Open (EUR Rev 1, 000400000007C800) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * Camelot's engine (nw::gfx), 30 steps a second. The game's loop f_003132F8 (called with the number of steps), once per step:
 * the step (the game's objects updated), then, inline: f_00116F14 (the draw, called at 0x003139E4 only), the code after it
 * (0x003139E8 up to its call of f_00116DD8: the next pass's start, the clear, the transfers), f_00116DD8, the log, f_0011D910
 * (0x004FF920), f_002FD174 (the ring's scenes closed), f_00124CC4 (the recording ended), f_00117434(0): the previous list
 * waited for and cleared, the list started (f_002F940C, overridden below, called at 0x00117528 - 4 only), the wait for
 * the display's refreshes (two a step: the game's counters at 0x00510F60), nngxSwapbuffers(0x402), the ring turned.
 * Here the step runs once, and its drawing and sending run once per image shown: the images before the step's last
 * are made by this override (the draw, the loop's code after it entered at 0x003139E8 and stopped at f_00116DD8, the same
 * closing calls, the frame end without its waits, the list started, waited for, shown through the host's queue), the
 * step's last is the game's own course. The host places the camera and each matrix the game sends (3x4 and 4x4
 * matrices, by the address the game reads them from: the natives at the end of this file) where it is at the
 * image's time.
 * Before (bench-ref/avant-manques/000400000007C800.c.avant-redessin-camelot2): the finished command list replayed (mode 3).
 * nngx (same code as Majora's Mask 3D's): WaitCmdlistDone 0x002ECA7C, its state 0x005A6CE8.
 */

enum { MTO_G_NNGX = 0x005A6CE8u, MTO_SENTINEL = 0x002F9410u };


static uint32_t g_mto_gen = 0u; /* the draw's number: the ranks below start again at each */
enum { MTO_CALLS = 1024 };
static uint32_t g_mto_call_lr[MTO_CALLS], g_mto_call_gen[MTO_CALLS], g_mto_call_n[MTO_CALLS];
/* A matrix copied on the stack has no address of its own (the same place serves every object): named by the call that
 * sends it (its return address) and its rank among that call's in this draw, the same each step as the game draws in
 * the same order. shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
static uint32_t mto_stack_name(uint32_t lr) {
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (MTO_CALLS - 1u)) {
        if (g_mto_call_gen[h] != g_mto_gen) g_mto_call_gen[h] = g_mto_gen, g_mto_call_lr[h] = lr, g_mto_call_n[h] = 0u;
        else if (g_mto_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_mto_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}

static uint32_t g_mto_draw = 0u;  /* the game's draw is under way: the matrices sent are the host's to place */
static uint32_t g_mto_sub = 0u;   /* the image under way */
static uint32_t g_mto_count = 1u; /* the step's images */
static uint32_t g_mto_pass = 0u;  /* an image of this override's own is under way (not the step's last) */

static inline int mto_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MTO_SENTINEL;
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
        if (ctx->r[15] == MTO_SENTINEL && !ctx->thumb) {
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

static inline int mto_call(Context *ctx, uint32_t entry, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3;
    return mto_call_arm(ctx, entry);
}

static uint32_t g_mto_swapped = 0u; /* the step's swap done here: the game's own at 0x00117560 left out */
static uint32_t g_mto_replay = 0u; /* this step's list is replayed (a movie in the scene) */

/* The old way, kept for the steps with a movie in the scene (see mto_video_playing): the step's list replayed.
 * f_002F940C(r0 = the command list ring): start the step's list */
static void mto_replay_start(Context *ctx) {
    const uint32_t ring = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x002F940Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t cur_cl = mem_read32(ctx, MTO_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    if (!enabled || saved_lr != 0x00117528u || !cur_cl || mem_read8(ctx, MTO_G_NNGX + 0x11u) ||
        !((int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20)) {
        ctx->r[0] = ring;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x002F940C));
        return;
    }

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MTO_G_NNGX + 0x18u);

    /* Requests of the list (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out)
     * run for nothing, left out of it, as New Super Mario Bros. 2's (this game's list: the top screen's command
     * buffers, its transfer, the bottom screen's buffer, its transfer):
     *  - the bottom screen's, after the top screen's last transfer up to its own transfer (320 wide out), at every
     *    image but the step's last: 60 pictures a second, the most the bottom screen is to show. The host shows the
     *    last bottom picture made (native 75);
     *  - the right eye's, after the top screen's first transfer up to its second one, to another picture, at every
     *    image while the 3D slider is at 0: that picture is never shown.
     * Both come after the top screen's own buffers, whose places in the list stay those of the step's last image (the
     * host pairs each matrix with the previous step's by that place). Nothing is left out when the list is not laid
     * out that way. */
    enum { MTO_REQS = 64, MTO_REQ_WORDS = 7 };
    uint32_t reqs[MTO_REQS * MTO_REQ_WORDS];
    const uint32_t req_arr = mem_read32(ctx, cur_cl + 0x18u);
    uint32_t bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    if (req_arr && saved_20 <= MTO_REQS && !saved_24 && !saved_28) {
        int32_t top[2] = {-1, -1};
        uint32_t tops = 0u;
        for (uint32_t i = 0; i < saved_20 * MTO_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * MTO_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
                if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
                if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * MTO_REQ_WORDS + 2] != reqs[top[1] * MTO_REQ_WORDS + 2] &&
                    reqs[top[0] * MTO_REQ_WORDS + 4] == reqs[top[1] * MTO_REQ_WORDS + 4])
                    right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
                break;
            }
            if (tops == 2u) break; /* not the layout known */
            top[tops++] = (int32_t)i;
        }
    }
    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x002F940Cu, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x002F940Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x002F940Cu, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        if (bot_to) { /* the list without the requests run for nothing */
            uint32_t n = 0u;
            for (uint32_t i = 0; i < saved_20; ++i) {
                /* memory fills (kind 2) kept: in the menus the top screen's colour buffer is cleared there, after its
                 * transfer, for the next picture; left out, the images between would draw over the one before */
                if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MTO_REQ_WORDS] & 0xFFu) != 2u) continue;
                if (i >= right_from && i < right_to) continue;
                for (uint32_t w = 0; w < MTO_REQ_WORDS; ++w)
                    mem_write32(ctx, req_arr + (n * MTO_REQ_WORDS + w) * 4u, reqs[i * MTO_REQ_WORDS + w]);
                ++n;
            }
            mem_write32(ctx, cur_cl + 0x20u, n);
        } else
            mem_write32(ctx, cur_cl + 0x20u, saved_20);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, MTO_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MTO_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MTO_G_NNGX + 0x12u, 0u);

        if (is_last) { /* f_002F940C's own work before the run: the ring's two vectors swapped, the list marked run */
            for (uint32_t w = 0; w < 4u; ++w) {
                const uint32_t a = mem_read32(ctx, ring + 0x20u + w * 4u);
                mem_write32(ctx, ring + 0x20u + w * 4u, mem_read32(ctx, ring + 0x30u + w * 4u));
                mem_write32(ctx, ring + 0x30u + w * 4u, a);
            }
            mem_write8(ctx, ring + 0x1Cu, 1u);
            mem_write32(ctx, ring + 0x18u, mem_read32(ctx, ring + 0x14u));
        }

        int ok = mto_call_arm(ctx, 0x002F9450u);     /* nngxRunCmdlist */
        if (ok) ok = mto_call_arm(ctx, 0x002ECA7Cu); /* nngxWaitCmdlistDone */

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x002F940Cu, 0xF0u);
        if (!ok) return;

        /* the pictures made shown (nngxSwapbuffers), its buffer index kept but at the step's last image */
        const uint32_t swap0 = mem_read32(ctx, MTO_G_NNGX + 0x14Cu);
        const uint32_t swap1 = mem_read32(ctx, MTO_G_NNGX + 0x150u);
        ctx->r[0] = 0x00000402u;
        if (!mto_call_arm(ctx, 0x0012D0CCu)) return;
        if (!is_last) {
            mem_write32(ctx, MTO_G_NNGX + 0x14Cu, swap0);
            mem_write32(ctx, MTO_G_NNGX + 0x150u, swap1);
        }

        /* into the host's queue, shown from there at the display's own pace: the picture this image's transfer made
         * (7), not the buffer swapped to, which every image of the step put back to the one of the step before (all
         * the images of a step showed that step's last picture, made a step before) */
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x002F940Cu, 0xF0u);

        if (!is_last) {
            /* straight to the last image when late. The time left before the next image (r0, r1) is not slept: this
             * game's time is moved by the host through its audio's deadlines (main.cpp, guest_deadlines), and a
             * svcSleepThread of 5 ms here took 20: the step's third image shown 22 ms after its second, 107 images a
             * second, steps of 34.4 ms. The queue shows the images at the display's pace. */
            ctx->r[12] = 63u;
            SVC(0x002F940Cu, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it: the game's own but for the right eye's left out (it is waited for and
     * cleared at the next step, f_001452FC) */
    g_mto_swapped = 1u;
    RETURN_TO(saved_lr);
}

/* nngxSwapbuffers(r0 = displays): the step's own call at 0x00117560 left out when done above */
RECOMP_OVERRIDE(0x0012D0CC) {
    if (g_mto_swapped && ctx->r[14] == 0x00117564u) {
        g_mto_swapped = 0u;
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0012D0CC));
}

enum { MTO_RING = 0x0058E4D4u, MTO_CNT = 0x00510F60u };
static uint32_t g_mto_block = 0u; /* the loop's code after the draw is under way: it stops at f_00116DD8 */

/* f_00116DD8: the loop's call after the code that follows the draw (0x003139E8..): when that code is run on its own,
 * stopped here, back to the caller of mto_call_arm */
RECOMP_OVERRIDE(0x00116DD8) {
    if (g_mto_block && ctx->r[14] == 0x00313BA0u) {
        g_mto_block = 0u;
        RETURN_TO(MTO_SENTINEL);
    }
    CALL(RECOMP_ORIGINAL(0x00116DD8));
}

/* A movie in the scene tree (the node type whose draw, f_00434048, waits in a loop of 0.5 ms sleeps for the decoder thread
 * to hand it the next picture and takes it: a second draw in the same step would take the next one, and wait for it
 * while the game's time stands still): the step is then the game's own, one image. shortcut: only the node type seen
 * (the intro movie); another type that waits would stall the run. */
static int mto_video_playing(Context *ctx, uint32_t node, uint32_t depth) {
    uint32_t c = mem_read32(ctx, node + 0x10u);
    for (uint32_t n = 0; c && n < 64u; ++n, c = mem_read32(ctx, c + 0xCu)) {
        if (mem_read32(ctx, c) == 0x004D3374u) return 1;
        if (depth < 4u && mto_video_playing(ctx, c, depth + 1u)) return 1;
    }
    return 0;
}

/* f_00116F14(r0): the game's draw of the step, called by the loop at 0x003139E4 only */
RECOMP_OVERRIDE(0x00116F14) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3];
    const uint32_t saved_lr = ctx->r[14];
    if (g_mto_pass || saved_lr != 0x003139E8u) {
        CALL(RECOMP_ORIGINAL(0x00116F14));
        return;
    }

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00116F14u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = saved_lr;
    g_mto_replay = 0u;
    if (!enabled) {
        g_mto_count = 1u;
        CALL(RECOMP_ORIGINAL(0x00116F14));
        return;
    }
    if (mto_video_playing(ctx, 0x00511050u, 0u)) { /* the old way for this step: the list replayed */
        g_mto_count = 1u;
        g_mto_replay = 1u;
        CALL(RECOMP_ORIGINAL(0x00116F14));
        return;
    }

    /* the frame end's own rule (0x117510: no display refresh since the last frame end -> wait for one), done here for the
     * step's images before the last: the old way showed all of the step's images once that refresh was past */
    if (mem_read32(ctx, MTO_CNT) == mem_read32(ctx, MTO_CNT + 4u)) {
        ctx->r[0] = 0x401u; /* nngxWaitVSync(0x401) */
        if (!mto_call_arm(ctx, 0x003166ACu)) return;
    }
    ctx->r[0] = 2u; /* 2: the camera placed in what is sent only, one image per refresh of the display */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x00116F14u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    g_mto_count = sub_count;
    const uint32_t sp = ctx->r[13];
    /* the loop's registers (the code after the draw changes some of them) */
    uint32_t keep_r[16], keep_vfp[32];
    uint8_t keep_n = ctx->n, keep_z = ctx->z, keep_c = ctx->c, keep_v = ctx->v;
    for (uint32_t i = 0; i < 16u; ++i) keep_r[i] = ctx->r[i];
    for (uint32_t i = 0; i < 32u; ++i) keep_vfp[i] = ctx->vfp[i];

    for (uint32_t sub = 0; sub + 1u < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00116F14u, 0xF0u);
        g_mto_sub = sub;
        g_mto_pass = 1u;

        /* the draw, then the loop's code after it (the game's own frame, but for its step) */
        g_mto_draw = 1u, ++g_mto_gen;
        int ok = mto_call(ctx, 0x00116F14u, a0, a1, a2, a3);
        if (ok) {
            g_mto_block = 1u;
            ok = mto_call_arm(ctx, 0x003139E8u);
            g_mto_block = 0u;
        }
        g_mto_draw = 0u;
        for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];
        for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
        ctx->n = keep_n, ctx->z = keep_z, ctx->c = keep_c, ctx->v = keep_v;
        /* what follows it: the same closing calls the loop makes (the log and the counter left out) */
        if (ok) ok = mto_call(ctx, 0x0011D910u, 0x004FF920u, 0u, 0u, 0u);
        if (ok) {
            const uint32_t ring = mem_read32(ctx, MTO_RING + 0x1Cu);
            const uint32_t count = (mem_read32(ctx, ring + 0xCu) - mem_read32(ctx, ring + 8u)) >> 2;
            mem_write32(ctx, sp, keep_r[11]); /* the stack argument */
            ok = mto_call(ctx, 0x002FD174u, mem_read32(ctx, MTO_RING + 0x14u),
                           mem_read32(ctx, mem_read32(ctx, MTO_RING + 8u) + 0x18u), count > 1u ? 1u : 0u, 0u);
        }
        if (ok) ok = mto_call(ctx, 0x00124CC4u, mem_read32(ctx, MTO_RING + 0x1Cu), mem_read32(ctx, sp + 4u), 0u, 0u);
        /* the frame end, without its waits for the display's refreshes (the game's counters said they were done), and
         * its swap of the pictures put back (one swap a step) */
        const uint32_t cnt_now = mem_read32(ctx, MTO_CNT), cnt_prev = mem_read32(ctx, MTO_CNT + 4u);
        const uint32_t swap0 = mem_read32(ctx, MTO_G_NNGX + 0x14Cu), swap1 = mem_read32(ctx, MTO_G_NNGX + 0x150u);
        mem_write32(ctx, MTO_CNT + 4u, cnt_now - 2u);
        if (ok) ok = mto_call(ctx, 0x00117434u, 0u, 0u, 0u, 0u);
        mem_write32(ctx, MTO_CNT + 4u, cnt_prev);
        mem_write32(ctx, MTO_G_NNGX + 0x14Cu, swap0);
        mem_write32(ctx, MTO_G_NNGX + 0x150u, swap1);
        g_mto_pass = 0u;
        if (!ok) return;
        for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];

        /* straight to the last image when late. The time left before the next image is not slept: this game's time is
         * moved by the host through its audio's deadlines, and the queue shows the images at the display's pace. */
        ctx->r[12] = 63u;
        SVC(0x00116F14u, 0xF0u);
        if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
    }

    /* the step's last image: the game's own draw and the rest of its loop, the host told where it is */
    ctx->r[0] = sub_count - 1u;
    ctx->r[1] = sub_count;
    ctx->r[12] = 52u;
    SVC(0x00116F14u, 0xF0u);
    g_mto_sub = sub_count - 1u;
    for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];
    for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
    ctx->n = keep_n, ctx->z = keep_z, ctx->c = keep_c, ctx->v = keep_v;
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = saved_lr;
    g_mto_draw = 1u, ++g_mto_gen;
    CALL(RECOMP_ORIGINAL(0x00116F14));
    g_mto_draw = 0u;
}

/* f_002F940C(r0 = the command list ring): start the step's list, called by the frame end (every image's) */
RECOMP_OVERRIDE(0x002F940C) {
    if (g_mto_replay) { /* a movie in the scene: the old way */
        mto_replay_start(ctx);
        return;
    }
    const uint32_t ring = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];

    if (g_mto_count < 2u || saved_lr != 0x00117528u) {
        ctx->r[0] = ring;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x002F940C));
        return;
    }
    /* the list laid out as this game's are (else this image's list goes as it is, still run, waited for and shown) */
    const uint32_t cur_cl = mem_read32(ctx, MTO_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    const int laid_out = cur_cl && !mem_read8(ctx, MTO_G_NNGX + 0x11u) &&
                         (int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20;
    const uint32_t sub = g_mto_sub, sub_count = g_mto_count, is_last = sub + 1u >= sub_count;

    /* Requests of the list (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out)
     * run for nothing, left out of it (this game's list: the top screen's command buffers, its transfer, the bottom
     * screen's buffer, its transfer):
     *  - the bottom screen's, after the top screen's last transfer up to its own transfer (320 wide out), at every
     *    image but the step's last: 60 pictures a second, the most the bottom screen is to show. The host shows the
     *    last bottom picture made (native 75);
     *  - the right eye's, after the top screen's first transfer up to its second one, to another picture, at every
     *    image while the 3D slider is at 0: that picture is never shown.
     * Nothing is left out when the list is not laid out that way. */
    enum { MTO_REQS = 64, MTO_REQ_WORDS = 7 };
    uint32_t reqs[MTO_REQS * MTO_REQ_WORDS];
    const uint32_t req_arr = laid_out ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    uint32_t bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    const int have_reqs = laid_out && req_arr && saved_20 <= MTO_REQS - 4 && !saved_24 && !saved_28;
    if (have_reqs) {
        int32_t top[2] = {-1, -1};
        uint32_t tops = 0u;
        for (uint32_t i = 0; i < saved_20 * MTO_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * MTO_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
                if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
                if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * MTO_REQ_WORDS + 2] != reqs[top[1] * MTO_REQ_WORDS + 2] &&
                    reqs[top[0] * MTO_REQ_WORDS + 4] == reqs[top[1] * MTO_REQ_WORDS + 4])
                    right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
                break;
            }
            if (tops == 2u) break; /* not the layout known */
            top[tops++] = (int32_t)i;
        }
    }
    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x002F940Cu, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    if (have_reqs) { /* the list without the requests run for nothing, the surfaces put back */
        uint32_t n = 0u;
        /* Golf's list clears what it draws over (Mario Golf needs no copy of the surfaces put back, as NSMB2 does). */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: in the menus the top screen's colour buffer is cleared there, after its
             * transfer, for the next picture; left out, the images between would draw over the one before */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MTO_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < MTO_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MTO_REQ_WORDS + w) * 4u, reqs[i * MTO_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
    }

    ctx->r[0] = ring;
    ctx->r[14] = saved_lr;
    CALL(RECOMP_ORIGINAL(0x002F940C));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u), result = ctx->r[0];

    /* this image's list run (the game waits for it at the next frame: the picture is wanted now, to be shown) */
    const int ok = mto_call_arm(ctx, 0x002ECA7Cu);
    ctx->r[12] = 53u; /* subframe_end */
    SVC(0x002F940Cu, 0xF0u);
    if (!ok) return;

    /* into the host's queue, shown from there at the display's own pace: the picture this image's transfer made (7),
     * not the buffer swapped to, which every image of the step put back to the one of the step before */
    ctx->r[0] = 7u;
    ctx->r[12] = 54u;
    SVC(0x002F940Cu, 0xF0u);
    ctx->r[0] = result;
    RETURN_TO(back);
}

/* the graphics natives (tools/ctrn.py's GFX_NATIVES, those New Super Mario Bros. 2 has): the matrices a draw writes into
 * the list, given to the host while the game's draw is under way (they run as the game's own code otherwise) */
RECOMP_OVERRIDE(0x0029B6BC) {
    if (g_mto_draw) {
        ctx->r[12] = 19u;
        SVC(0x0029B6BCu, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0029B6BC));
}

RECOMP_OVERRIDE(0x00266238) {
    if (g_mto_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? mto_stack_name(ctx->r[14]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 21u;
        SVC(0x00266238u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00266238));
}

RECOMP_OVERRIDE(0x002662BC) {
    if (g_mto_draw) {
        ctx->r[12] = 22u;
        SVC(0x002662BCu, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x002662BC));
}

RECOMP_OVERRIDE(0x00266308) {
    if (g_mto_draw) {
        ctx->r[12] = 23u;
        SVC(0x00266308u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00266308));
}

RECOMP_OVERRIDE(0x00266200) {
    if (g_mto_draw) {
        ctx->r[12] = 27u;
        SVC(0x00266200u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00266200));
}

RECOMP_OVERRIDE(0x00266178) {
    if (g_mto_draw) {
        ctx->r[12] = 28u;
        SVC(0x00266178u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00266178));
}
