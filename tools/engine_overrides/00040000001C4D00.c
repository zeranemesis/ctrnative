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
 * Mario Party: The Top 100 (EUR, 00040000001C4D00) - engine mode: the step's command list replayed (not the redraw of
 * Super Mario 3D Land: see the end of this comment). Nd Cube's engine, the same as Mario Party: Star Rush's (and
 * Island Tour's): 30 steps a second (measured: 1474 steps in 3000 refreshes), the game waits for two refreshes a step.
 *
 * The frame object's function f_00109238(gfx) (called by f_00105980) ends a step: the previous list waited for
 * (nngxWaitCmdlistDone 0x00249654 at 0x00109288), the scene written by the callbacks of the queues at gfx+0x118 (vt+8),
 * +0x12C, +0x134 (vt+0x14, +0x1C then freed by 0x00245F6C), +0x138, +0x144, +0x140, +0x13C into the step's list (gfx+0xF0
 * + [gfx+0xFC]*4, its nngx list at +4), the display buffers of the picture made the step before shown by
 * f_00116E34(display, left, right, 240, 0x8051) (0x400 top, 0x401 bottom), the buffer indexes turned (gfx+0x8C -> +0x90
 * the buffer this list's transfers write into, +0xB8 -> +0xBC bottom, +0xE4 -> +0xE8 right eye), then the list run
 * (nngxRunCmdlist 0x00116CE8, called at 0x00109BD0) and not waited for.
 * Here, at that run only (lr 0x00109BD4), the list is run K times at once, one image per refresh of the display, each
 * with its moving matrices placed at its time by the host, waited for and shown: the picture's buffers (by the
 * indexes the game has just turned) handed to f_00116E34, then to the host's queue. The step's last image is the
 * game's own list; the game's show of it at the next step is the same buffers again. nngx's state 0x003AB830
 * (+0x11 running, +0x12, +0x18, +0xA0 the list run).
 *
 * That replay is now the way only where the redraw below is not taken (MPT_REJOUE=1, a list not empty at the draw, a
 * list still running). Before (bench-ref/avant-manques/00040000001C4D00.c.avant-redessin): the replay only.
 */

enum {
    MPT_G_NNGX = 0x003AB830u, MPT_RUN = 0x00116CE8u, MPT_SENTINEL = 0x00116CECu, MPT_WAIT = 0x00249654u,
    MPT_SHOW = 0x00116E34u, MPT_RET = 0x00109BD4u, MPT_REQS = 64, MPT_REQ_WORDS = 7
};

static uint32_t g_mpt_reenter = 0u;

static inline int mpt_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MPT_SENTINEL;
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
        if (ctx->r[15] == MPT_SENTINEL && !ctx->thumb) {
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
static inline int mpt_call_arm(Context *ctx, uint32_t entry) { return mpt_call_arm_inner(ctx, entry); }

/* f_001159E4(display, left buffer, right buffer, 240, format): a picture shown (the format is its fifth argument, on the stack) */
static int mpt_show(Context *ctx, uint32_t display, uint32_t left, uint32_t right) {
    ctx->r[13] -= 8u;
    mem_write32(ctx, ctx->r[13], 0x8051u);
    ctx->r[0] = display, ctx->r[1] = left, ctx->r[2] = right, ctx->r[3] = 0xF0u;
    const int ok = mpt_call_arm(ctx, MPT_SHOW);
    ctx->r[13] += 8u;
    return ok;
}

/* ---- The redraw (Super Mario 3D Land's way): the game's own draw at every image ----
 * The step's scene is written by one call, gfx->vt[8](gfx, 0) (0x0019CF48 in Top 100, from 0x001058C8 in the loop at 0x00104784,
 * after the step's updates): it fills the list the step writes into (gfx+0xF0 + [gfx+0xF8]*4, its nngx list at +4),
 * empty before it, whole after it (the scene, its transfers); nothing after it in the step adds to it. Here that call
 * is made once per image added, the list run, waited for, the picture its transfers made shown (native 54, 7), its
 * header put back empty; then the game's own draw, its list run and shown at once the same way, and the frame's end
 * does not run it again (0x00116CE8 at lr 0x00109BD4: run twice, the game would take two steps a step). The matrices
 * the draw sends through nw::gfx's 0x00208FC8 (3x4) and 0x00209004 (4x4) are placed by the host at the image's time;
 * what the game writes once a step into the list (bone palettes, the ropes' vertex arrays, vectors, panels) is
 * blended by the host's list pass (native 51, 9).
 * The console's frame's end shows the picture of the list run the step before: the host's queue holds these images a
 * step (native 51, 9: hold_seconds), as the console. MPT_REJOUE=1: the replay below only. */
enum { MPT_GFX_PTR = 0x00395730u, MPT_DRAW_RET = 0x00104A30u, MPT_HEADER = 0x60u, MPT_CALLS = 1024 };
static uint32_t g_mpt_draw = 0u;  /* the scene is being written: the matrices sent are the host's to place */
static uint32_t g_mpt_gen = 0u;   /* the draw's number: the ranks below start again at each */
static uint32_t g_mpt_fresh = 0u; /* the list the step's last draw wrote, already run and shown: the frame's end's run skipped */
static uint32_t g_mpt_ok = 0u;
static uint32_t g_mpt_call_lr[MPT_CALLS], g_mpt_call_gen[MPT_CALLS], g_mpt_call_n[MPT_CALLS];
/* A matrix copied on the stack has no address of its own: named by the call that sends it and its rank among that
 * call's in this draw. shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
static uint32_t mpt_stack_name(uint32_t lr) {
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (MPT_CALLS - 1u)) {
        if (g_mpt_call_gen[h] != g_mpt_gen) g_mpt_call_gen[h] = g_mpt_gen, g_mpt_call_lr[h] = lr, g_mpt_call_n[h] = 0u;
        else if (g_mpt_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_mpt_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}

RECOMP_OVERRIDE(0x00208FC8) {
    if (g_mpt_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? mpt_stack_name(ctx->r[14]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 21u;
        SVC(0x00208FC8u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00208FC8));
}

RECOMP_OVERRIDE(0x00209004) {
    if (g_mpt_draw) {
        ctx->r[12] = 22u;
        SVC(0x00209004u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00209004));
}

/* The right eye left out while the 3D slider is at 0, as the replay below does: the game draws it at every step (the
 * requests after the top screen's first transfer up to its second, to another picture of the same size), never seen
 * then; in Mario Party: Star Rush it was 4 lists of 10 an image, its images given up when late. */
static void mpt_one_eye(Context *ctx, uint32_t cl) {
    const uint32_t req_arr = mem_read32(ctx, cl + 0x18u), n = mem_read32(ctx, cl + 0x20u);
    if (mem_read32(ctx, 0x1FF81080u) || !req_arr || !n || n > MPT_REQS || mem_read32(ctx, cl + 0x24u) ||
        mem_read32(ctx, cl + 0x28u))
        return;
    uint32_t top[2] = {0u, 0u}, tops = 0u, from = 0u, to = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t r = req_arr + i * MPT_REQ_WORDS * 4u;
        if ((mem_read32(ctx, r) & 0xFFu) != 3u) continue;
        if (mem_read32(ctx, r + 16u) >> 16 == 0x0140u) { /* the bottom screen's */
            const uint32_t a = req_arr + top[0] * MPT_REQ_WORDS * 4u, c = req_arr + top[1] * MPT_REQ_WORDS * 4u;
            if (tops == 2u && mem_read32(ctx, a + 8u) != mem_read32(ctx, c + 8u) &&
                mem_read32(ctx, a + 16u) == mem_read32(ctx, c + 16u))
                from = top[0] + 1u, to = top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = i;
    }
    if (!to) return;
    uint32_t kept = from;
    for (uint32_t i = to; i < n; ++i, ++kept)
        for (uint32_t w = 0; w < MPT_REQ_WORDS; ++w)
            mem_write32(ctx, req_arr + (kept * MPT_REQ_WORDS + w) * 4u, mem_read32(ctx, req_arr + (i * MPT_REQ_WORDS + w) * 4u));
    mem_write32(ctx, cl + 0x20u, kept);
}

/* a list run as the game's nngxRunCmdlist does, waited for, the picture its transfers made given to the host's queue */
static void mpt_image(Context *ctx, uint32_t cl) {
    g_mpt_ok = 0u;
    mem_write8(ctx, MPT_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, MPT_G_NNGX + 0x12u, 0u);
    g_mpt_reenter = 1u;
    ctx->r[0] = cl;
    mpt_one_eye(ctx, cl);
    int ok = mpt_call_arm(ctx, MPT_RUN);
    if (ok) ok = mpt_call_arm(ctx, MPT_WAIT);
    g_mpt_reenter = 0u;
    ctx->r[12] = 53u; /* subframe_end */
    SVC(0x001058C8u, 0xF0u);
    if (!ok) return;
    ctx->r[0] = 7u; /* the top screen's picture this list's transfer made */
    ctx->r[12] = 54u;
    SVC(0x001058C8u, 0xF0u);
    g_mpt_ok = 1u;
}

/* 0x001058C8: the scene's draw, gfx->vt[8](gfx, 0) */
RECOMP_OVERRIDE(0x001058C8) {
    const uint32_t saved_lr = ctx->r[14], gfx = mem_read32(ctx, MPT_GFX_PTR);
    g_mpt_fresh = 0u;
    const uint32_t cl = gfx ? mem_read32(ctx, gfx + 0xF0u + mem_read32(ctx, gfx + 0xF8u) * 4u) + 4u : 0u;
    const uint32_t draw = gfx ? mem_read32(ctx, mem_read32(ctx, gfx) + 8u) : 0u; /* gfx->vt[8], as the game calls it */
    if (saved_lr != MPT_DRAW_RET || !draw || cl == 4u ||
        mem_read32(ctx, cl + 0xCu) || mem_read32(ctx, cl + 0x20u) || mem_read32(ctx, cl + 0x2Cu) != 0x300u ||
        mem_read8(ctx, MPT_G_NNGX + 0x11u) || getenv("MPT_REJOUE")) {
        CALL(RECOMP_ORIGINAL(0x001058C8));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x001058C8u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[14] = saved_lr;
    if (!enabled) {
        CALL(RECOMP_ORIGINAL(0x001058C8));
        return;
    }
    ctx->r[0] = 9u; /* the game draws every image; the host blends all its lists hold but the matrices (ropes' vertices, panels) */
    ctx->r[12] = 51u;
    SVC(0x001058C8u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t keep_r[16], keep_vfp[32];
    const uint8_t keep_n = ctx->n, keep_z = ctx->z, keep_c = ctx->c, keep_v = ctx->v;
    for (uint32_t i = 0; i < 16u; ++i) keep_r[i] = ctx->r[i];
    for (uint32_t i = 0; i < 32u; ++i) keep_vfp[i] = ctx->vfp[i];
    uint32_t header[MPT_HEADER / 4u];
    for (uint32_t w = 0; w < MPT_HEADER / 4u; ++w) header[w] = mem_read32(ctx, cl + w * 4u);
    const uint8_t saved_18 = mem_read8(ctx, MPT_G_NNGX + 0x18u);

    for (uint32_t sub = 0;; ++sub) {
        const uint32_t last = sub + 1u >= sub_count;
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x001058C8u, 0xF0u);
        for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep_r[i];
        for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
        ctx->n = keep_n, ctx->z = keep_z, ctx->c = keep_c, ctx->v = keep_v;
        ctx->r[0] = gfx, ctx->r[1] = 0u;
        g_mpt_draw = 1u, ++g_mpt_gen;
        int ok = mpt_call_arm(ctx, draw);
        g_mpt_draw = 0u;
        if (ok) mpt_image(ctx, cl), ok = (int)g_mpt_ok;
        if (!ok) return;
        if (last) break;
        /* the list empty again for the next image, as it was before the draw */
        for (uint32_t w = 0; w < MPT_HEADER / 4u; ++w) mem_write32(ctx, cl + w * 4u, header[w]);
        mem_write8(ctx, MPT_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MPT_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MPT_G_NNGX + 0x12u, 0u);
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x001058C8u, 0xF0u);
        if (ctx->r[2] && sub + 2u < sub_count) sub = sub_count - 2u;
    }
    g_mpt_fresh = cl;
    for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist(r0 = list) */
RECOMP_OVERRIDE(0x00116CE8) {
    const uint32_t saved_lr = ctx->r[14], cur_cl = ctx->r[0], gfx = ctx->r[4];
    if (!g_mpt_reenter && g_mpt_fresh && saved_lr == MPT_RET && cur_cl == g_mpt_fresh) {
        g_mpt_fresh = 0u; /* the step's last image: already run and shown after its draw */
        RETURN_TO(saved_lr);
    }
    if (g_mpt_reenter || saved_lr != MPT_RET) {
        CALL(RECOMP_ORIGINAL(0x00116CE8));
        return;
    }
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00116CE8u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    if (!enabled || !cur_cl || !req_arr || mem_read8(ctx, MPT_G_NNGX + 0x11u) || saved_20 > MPT_REQS ||
        saved_24 || saved_28 || !saved_20) {
        ctx->r[0] = cur_cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00116CE8));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in Mario Tennis Open: the bottom screen's after the top screen's last transfer at every image
     * but the step's last, the right eye's at every image while the 3D slider is at 0. */
    uint32_t reqs[MPT_REQS * MPT_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * MPT_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * MPT_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * MPT_REQ_WORDS + 2] != reqs[top[1] * MPT_REQ_WORDS + 2] &&
                reqs[top[0] * MPT_REQ_WORDS + 4] == reqs[top[1] * MPT_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }
    if (!tops) { /* not a list with a picture: the game's own run */
        ctx->r[0] = cur_cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00116CE8));
        return;
    }

    /* the picture's display buffers: the indexes the game has just turned (+0x90 left, +0xE8 right, +0xBC bottom) */
    const uint32_t id_tl = mem_read32(ctx, gfx + 0x6Cu + mem_read32(ctx, gfx + 0x90u) * 4u);
    const uint32_t id_tr = mem_read32(ctx, gfx + 0xC4u + mem_read32(ctx, gfx + 0xE8u) * 4u);
    const uint32_t id_b = mem_read32(ctx, gfx + 0x98u + mem_read32(ctx, gfx + 0xBCu) * 4u);

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MPT_G_NNGX + 0x18u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x00116CE8u, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x00116CE8u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00116CE8u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MPT_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < MPT_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MPT_REQ_WORDS + w) * 4u, reqs[i * MPT_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, MPT_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MPT_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MPT_G_NNGX + 0x12u, 0u);

        g_mpt_reenter = 1u;
        ctx->r[0] = cur_cl;
        int ok = mpt_call_arm(ctx, MPT_RUN);        /* nngxRunCmdlist */
        if (ok) ok = mpt_call_arm(ctx, MPT_WAIT);   /* nngxWaitCmdlistDone */
        g_mpt_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00116CE8u, 0xF0u);
        if (!ok) return;

        /* the pictures made shown, as the game's own show does (the bottom screen's only at the step's last image) */
        if (!mpt_show(ctx, 0x400u, id_tl, id_tr)) return;
        if (is_last && !mpt_show(ctx, 0x401u, id_b, 0u)) return;

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x00116CE8u, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x00116CE8u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the game's wait at the next step returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}


/* TEST teleport: mp::dll::callDLL(id) (0x00179BB8; every DLL/scene change: boot, menu, a mini-game...), callScene (0x0024A79C)
 * and gotoScene (0x001AB744) the same. MPT_LOG logs the calls;
 * MPT_DLLNAME (e.g. mgh406) forces the module to load once MPT_AFTER (default 1) calls have passed: the id is the index
 * the game finds the name at (0x002FD7B0(list, name), as mp::dll::callDLL(const char *) does); MPT_DLL forces a raw id. */
#include <stdio.h>
#include <string.h>
static uint32_t g_mpt_calls = 0u;
static uint32_t g_mpt_gw = 0u; /* GameWork's instance (seen by setMinigameID) */
static void mpt_scene(Context *ctx, const char *what, uint32_t reg) {
    const char *nm = getenv("MPT_DLLNAME"), *raw = getenv("MPT_DLL"), *after = getenv("MPT_AFTER");
    const uint32_t id0 = ctx->r[reg];
    ++g_mpt_calls;
    if ((nm || raw) && g_mpt_calls > (after ? (uint32_t)atoi(after) : 1u)) {
        if (raw) ctx->r[reg] = (uint32_t)strtoul(raw, 0, 0);
        else {
            const uint32_t keep_sp = ctx->r[13], keep_r0 = ctx->r[0], keep_r1 = ctx->r[1], keep_lr = ctx->r[14], keep_thumb = ctx->thumb;
            ctx->r[13] -= 64u;
            for (uint32_t i = 0; i < 16u; ++i) mem_write32(ctx, ctx->r[13] + i * 4u, 0u);
            for (uint32_t i = 0; nm[i] && i < 40u; ++i) mem_write8(ctx, ctx->r[13] + i, (uint8_t)nm[i]);
            ctx->r[1] = ctx->r[13];
            ctx->r[0] = mem_read32(ctx, 0x003984BCu);
            mpt_call_arm(ctx, 0x002FD7B0u);
            const uint32_t id = ctx->r[0];
            ctx->r[13] = keep_sp;
            ctx->r[0] = keep_r0;
            ctx->r[1] = keep_r1;
            ctx->r[14] = keep_lr;
            ctx->thumb = keep_thumb;
            ctx->r[reg] = id;
        }
    }
    if ((nm || raw) && g_mpt_calls > (after ? (uint32_t)atoi(after) : 1u) && g_mpt_gw) {
        /* MPT_TEAMS=0011: the players' teams (GameWork + 0x27 + 108 * player), as the menu's pairing sets them (2 vs 2, 1 vs 3) */
        const char *tm = getenv("MPT_TEAMS");
        for (uint32_t p = 0; tm && tm[p] && p < 4u; ++p) mem_write8(ctx, g_mpt_gw + 0x27u + 108u * p, (uint8_t)(tm[p] - '0'));
        /* MPT_POKE=387=1,385=2: bytes of GameWork (hex offset = decimal value) */
        const char *pk = getenv("MPT_POKE");
        while (pk && *pk) {
            char *e;
            const uint32_t off = (uint32_t)strtoul(pk, &e, 16);
            if (*e != '=') break;
            mem_write8(ctx, g_mpt_gw + off, (uint8_t)strtoul(e + 1, &e, 0));
            pk = *e == ',' ? e + 1 : e;
        }
    }
    if (getenv("MPT_LOG") && g_mpt_gw) {
        fprintf(stderr, "[mpt] players (type, team) at +0x25/+0x27 step 108:");
        for (uint32_t p = 0; p < 4u; ++p) fprintf(stderr, " %u,%u", mem_read8(ctx, g_mpt_gw + 0x25u + 108u * p), mem_read8(ctx, g_mpt_gw + 0x27u + 108u * p));
        fprintf(stderr, " | num %u, +0x384..0x38A: %u %u %u %u %u %u %u%c", mem_read32(ctx, g_mpt_gw + 0xCu), mem_read8(ctx, g_mpt_gw + 0x384u), mem_read8(ctx, g_mpt_gw + 0x385u), mem_read8(ctx, g_mpt_gw + 0x386u), mem_read8(ctx, g_mpt_gw + 0x387u), mem_read8(ctx, g_mpt_gw + 0x388u), mem_read8(ctx, g_mpt_gw + 0x389u), mem_read8(ctx, g_mpt_gw + 0x38Au), 10);
    }
    if (getenv("MPT_LOG")) fprintf(stderr, "[mpt] %s(%08x, %u) -> %u (call %u)%c", what, ctx->r[0], id0, ctx->r[reg], g_mpt_calls, 10);
}
RECOMP_OVERRIDE(0x0024A79C) { mpt_scene(ctx, "callScene", 1); CALL(RECOMP_ORIGINAL(0x0024A79C)); }
RECOMP_OVERRIDE(0x001AB744) { mpt_scene(ctx, "gotoScene", 1); CALL(RECOMP_ORIGINAL(0x001AB744)); }

RECOMP_OVERRIDE(0x00179BB8) { mpt_scene(ctx, "callDLL", 0); CALL(RECOMP_ORIGINAL(0x00179BB8)); }
/* TEST: GameWork::setMinigameID(gw, id) (0x0018AB04): MPT_GAMEID forces the id; MPT_LOG logs it */
RECOMP_OVERRIDE(0x0018AB04) {
    g_mpt_gw = ctx->r[0];
    if (getenv("MPT_LOG")) fprintf(stderr, "[mpt] setMinigameID(gw=%08x, %u)%c", ctx->r[0], ctx->r[1], 10);
    if (getenv("MPT_GAMEID")) ctx->r[1] = (uint32_t)atoi(getenv("MPT_GAMEID"));
    CALL(RECOMP_ORIGINAL(0x0018AB04));
}
/* TEST: the game's break (svcBreak wrapper) and abort: who asked (MPT_LOG) */
RECOMP_OVERRIDE(0x0023BB08) {
    if (getenv("MPT_LOG")) fprintf(stderr, "[mpt] break(r0=%08x r1=%08x) lr=%08x%c", ctx->r[0], ctx->r[1], ctx->r[14], 10);
    CALL(RECOMP_ORIGINAL(0x0023BB08));
}
RECOMP_OVERRIDE(0x00247A34) {
    if (getenv("MPT_LOG")) fprintf(stderr, "[mpt] abort lr=%08x%c", ctx->r[14], 10);
    CALL(RECOMP_ORIGINAL(0x00247A34));
}

/* mod_mgh443 +0xD714: the return from the call at +0xD710 (an import), "mov r0, #3", then +0xD718. 3dsrecomp starts a
 * function at +0xD718 (the code after reached from elsewhere) and leaves that one instruction to no function: the
 * return found no code (the tour's mini-game mgh443 stopped there). Named here, it is a function start of its own. */
RECOMP_OVERRIDE_IN(mod_mgh443, 0x0000D714) {
    CALL(RECOMP_ORIGINAL_IN(mod_mgh443, 0x0000D714));
}
