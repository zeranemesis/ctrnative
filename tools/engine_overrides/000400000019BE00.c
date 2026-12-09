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
 * Mario Party: Star Rush (EUR, 000400000019BE00) - engine mode: the step's command list replayed
 *
 * Nd Cube's loop (30 steps a second, the game waits for two refreshes a step): f_001BBF34 (called by f_001BBFA8's
 * loop through the frame object's vt+0x4C) updates (0x002BAD1C, 0x002BABD0, the task tree 0x002BA878, 0x00109B90,
 * 0x00105194), then ends in f_00108468(gfx): the previous list waited for (nngxWaitCmdlistDone 0x002B96E8), the
 * scene written by the callbacks at gfx+0x118 and +0x12C into the step's list (gfx+0xF0 + [gfx+0xFC]*4, its nngx list
 * at +4), the display buffers of the picture made the step before shown by f_001159E4(display, left, right, 240,
 * 0x8051) (0x400 top, 0x401 bottom; it fills the GSP framebuffer record at once), the buffer indexes turned
 * (gfx+0x8C -> +0x90 the buffer this list's transfers write into, +0xB8 -> +0xBC bottom, +0xE4 -> +0xE8 right eye),
 * then the list run (nngxRunCmdlist 0x00115898, called at 0x00108DF8) and not waited for.
 * Here, at that run only (lr 0x00108DFC), the list is run K times at once, one image per refresh of the display, each
 * with its moving matrices placed at its time by the host, waited for and shown: the picture's buffers (by the
 * indexes the game has just turned) handed to f_001159E4, then to the host's queue. The step's last image is the
 * game's own list; the game's show of it at the next step is the same buffers again. nngx's state 0x00485980
 * (+0x11 running, +0x12, +0x18, +0xA0 the list run).
 * That replay is now the way only where the redraw below is not taken (MPSR_REJOUE=1, a list not empty at the draw, a
 * list still running). Before (bench-ref/avant-manques/000400000019BE00.c.avant-redessin): the replay only.
 */

enum {
    MPSR_G_NNGX = 0x00485980u, MPSR_RUN = 0x00115898u, MPSR_SENTINEL = 0x0011589Cu, MPSR_WAIT = 0x002B96E8u,
    MPSR_SHOW = 0x001159E4u, MPSR_RET = 0x00108DFCu, MPSR_REQS = 64, MPSR_REQ_WORDS = 7
};

static uint32_t g_mpsr_reenter = 0u;

static inline int mpsr_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MPSR_SENTINEL;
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
        if (ctx->r[15] == MPSR_SENTINEL && !ctx->thumb) {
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
static inline int mpsr_call_arm(Context *ctx, uint32_t entry) { return mpsr_call_arm_inner(ctx, entry); }

/* f_001159E4(display, left buffer, right buffer, 240, format): a picture shown (the format is its fifth argument, on the stack) */
static int mpsr_show(Context *ctx, uint32_t display, uint32_t left, uint32_t right) {
    ctx->r[13] -= 8u;
    mem_write32(ctx, ctx->r[13], 0x8051u);
    ctx->r[0] = display, ctx->r[1] = left, ctx->r[2] = right, ctx->r[3] = 0xF0u;
    const int ok = mpsr_call_arm(ctx, MPSR_SHOW);
    ctx->r[13] += 8u;
    return ok;
}

/* ---- The redraw (Super Mario 3D Land's way): the game's own draw at every image ----
 * The step's scene is written by one call, gfx->vt[8](gfx, 0) (from 0x00104FE8, called at 0x00104214 after the step's updates;
 * Mario Party: The Top 100's way, the same engine): it fills the list the step writes into (gfx+0xF0 + [gfx+0xF8]*4, its nngx list at +4),
 * empty before it, whole after it (the scene, its transfers); nothing after it in the step adds to it. Here that call
 * is made once per image added, the list run, waited for, the picture its transfers made shown (native 54, 7), its
 * header put back empty; then the game's own draw, its list run and shown at once the same way, and the frame's end
 * does not run it again (0x00115898 at lr 0x00108DFC: run twice, the game would take two steps a step). The matrices
 * the draw sends through nw::gfx's 0x00208FC8 (3x4) and 0x00209004 (4x4) are placed by the host at the image's time;
 * what the game writes once a step into the list (bone palettes, the ropes' vertex arrays, vectors, panels) is
 * blended by the host's list pass (native 51, 9).
 * The console's frame's end shows the picture of the list run the step before: the host's queue holds these images a
 * step (native 51, 9: hold_seconds), as the console. MPSR_REJOUE=1: the replay below only. */
enum { MPSR_GFX_PTR = 0x00462468u, MPSR_DRAW_RET = 0x00104218u, MPSR_HEADER = 0x60u, MPSR_CALLS = 1024 };
static uint32_t g_mpsr_draw = 0u;  /* the scene is being written: the matrices sent are the host's to place */
static uint32_t g_mpsr_gen = 0u;   /* the draw's number: the ranks below start again at each */
static uint32_t g_mpsr_fresh = 0u; /* the list the step's last draw wrote, already run and shown: the frame's end's run skipped */
static uint32_t g_mpsr_ok = 0u;
static uint32_t g_mpsr_call_lr[MPSR_CALLS], g_mpsr_call_gen[MPSR_CALLS], g_mpsr_call_n[MPSR_CALLS];
/* A matrix copied on the stack has no address of its own: named by the call that sends it and its rank among that
 * call's in this draw. shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
static uint32_t mpsr_stack_name(uint32_t lr) {
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (MPSR_CALLS - 1u)) {
        if (g_mpsr_call_gen[h] != g_mpsr_gen) g_mpsr_call_gen[h] = g_mpsr_gen, g_mpsr_call_lr[h] = lr, g_mpsr_call_n[h] = 0u;
        else if (g_mpsr_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_mpsr_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}

RECOMP_OVERRIDE(0x0027C67C) {
    if (g_mpsr_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? mpsr_stack_name(ctx->r[14]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 21u;
        SVC(0x0027C67Cu, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0027C67C));
}

RECOMP_OVERRIDE(0x0027C6B8) {
    if (g_mpsr_draw) {
        ctx->r[12] = 22u;
        SVC(0x0027C6B8u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0027C6B8));
}

/* The right eye left out while the 3D slider is at 0, as the replay below does: the game draws it at every step (the
 * requests after the top screen's first transfer up to its second, to another picture of the same size), never seen
 * then; in Mario Party: Star Rush it was 4 lists of 10 an image, its images given up when late. */
static void mpsr_one_eye(Context *ctx, uint32_t cl) {
    const uint32_t req_arr = mem_read32(ctx, cl + 0x18u), n = mem_read32(ctx, cl + 0x20u);
    if (mem_read32(ctx, 0x1FF81080u) || !req_arr || !n || n > MPSR_REQS || mem_read32(ctx, cl + 0x24u) ||
        mem_read32(ctx, cl + 0x28u))
        return;
    uint32_t top[2] = {0u, 0u}, tops = 0u, from = 0u, to = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t r = req_arr + i * MPSR_REQ_WORDS * 4u;
        if ((mem_read32(ctx, r) & 0xFFu) != 3u) continue;
        if (mem_read32(ctx, r + 16u) >> 16 == 0x0140u) { /* the bottom screen's */
            const uint32_t a = req_arr + top[0] * MPSR_REQ_WORDS * 4u, c = req_arr + top[1] * MPSR_REQ_WORDS * 4u;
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
        for (uint32_t w = 0; w < MPSR_REQ_WORDS; ++w)
            mem_write32(ctx, req_arr + (kept * MPSR_REQ_WORDS + w) * 4u, mem_read32(ctx, req_arr + (i * MPSR_REQ_WORDS + w) * 4u));
    mem_write32(ctx, cl + 0x20u, kept);
}

/* a list run as the game's nngxRunCmdlist does, waited for, the picture its transfers made given to the host's queue */
static void mpsr_image(Context *ctx, uint32_t cl) {
    g_mpsr_ok = 0u;
    mem_write8(ctx, MPSR_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, MPSR_G_NNGX + 0x12u, 0u);
    g_mpsr_reenter = 1u;
    ctx->r[0] = cl;
    mpsr_one_eye(ctx, cl);
    int ok = mpsr_call_arm(ctx, MPSR_RUN);
    if (ok) ok = mpsr_call_arm(ctx, MPSR_WAIT);
    g_mpsr_reenter = 0u;
    ctx->r[12] = 53u; /* subframe_end */
    SVC(0x00104FE8u, 0xF0u);
    if (!ok) return;
    ctx->r[0] = 7u; /* the top screen's picture this list's transfer made */
    ctx->r[12] = 54u;
    SVC(0x00104FE8u, 0xF0u);
    g_mpsr_ok = 1u;
}

/* 0x00104FE8: the scene's draw, gfx->vt[8](gfx, 0) */
RECOMP_OVERRIDE(0x00104FE8) {
    const uint32_t saved_lr = ctx->r[14], gfx = mem_read32(ctx, MPSR_GFX_PTR);
    g_mpsr_fresh = 0u;
    const uint32_t cl = gfx ? mem_read32(ctx, gfx + 0xF0u + mem_read32(ctx, gfx + 0xF8u) * 4u) + 4u : 0u;
    const uint32_t draw = gfx ? mem_read32(ctx, mem_read32(ctx, gfx) + 8u) : 0u; /* gfx->vt[8], as the game calls it */
    if (saved_lr != MPSR_DRAW_RET || !draw || cl == 4u ||
        mem_read32(ctx, cl + 0xCu) || mem_read32(ctx, cl + 0x20u) || mem_read32(ctx, cl + 0x2Cu) != 0x300u ||
        mem_read8(ctx, MPSR_G_NNGX + 0x11u) || getenv("MPSR_REJOUE")) {
        CALL(RECOMP_ORIGINAL(0x00104FE8));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00104FE8u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[14] = saved_lr;
    if (!enabled) {
        CALL(RECOMP_ORIGINAL(0x00104FE8));
        return;
    }
    ctx->r[0] = 9u; /* the game draws every image; the host blends all its lists hold but the matrices (ropes' vertices, panels) */
    ctx->r[12] = 51u;
    SVC(0x00104FE8u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t keep_r[16], keep_vfp[32];
    const uint8_t keep_n = ctx->n, keep_z = ctx->z, keep_c = ctx->c, keep_v = ctx->v;
    for (uint32_t i = 0; i < 16u; ++i) keep_r[i] = ctx->r[i];
    for (uint32_t i = 0; i < 32u; ++i) keep_vfp[i] = ctx->vfp[i];
    uint32_t header[MPSR_HEADER / 4u];
    for (uint32_t w = 0; w < MPSR_HEADER / 4u; ++w) header[w] = mem_read32(ctx, cl + w * 4u);
    const uint8_t saved_18 = mem_read8(ctx, MPSR_G_NNGX + 0x18u);

    for (uint32_t sub = 0;; ++sub) {
        const uint32_t last = sub + 1u >= sub_count;
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00104FE8u, 0xF0u);
        for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep_r[i];
        for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
        ctx->n = keep_n, ctx->z = keep_z, ctx->c = keep_c, ctx->v = keep_v;
        ctx->r[0] = gfx, ctx->r[1] = 0u;
        g_mpsr_draw = 1u, ++g_mpsr_gen;
        int ok = mpsr_call_arm(ctx, draw);
        g_mpsr_draw = 0u;
        if (ok) mpsr_image(ctx, cl), ok = (int)g_mpsr_ok;
        if (!ok) return;
        if (last) break;
        /* the list empty again for the next image, as it was before the draw */
        for (uint32_t w = 0; w < MPSR_HEADER / 4u; ++w) mem_write32(ctx, cl + w * 4u, header[w]);
        mem_write8(ctx, MPSR_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MPSR_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MPSR_G_NNGX + 0x12u, 0u);
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x00104FE8u, 0xF0u);
        if (ctx->r[2] && sub + 2u < sub_count) sub = sub_count - 2u;
    }
    g_mpsr_fresh = cl;
    for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist(r0 = list) */
RECOMP_OVERRIDE(0x00115898) {
    const uint32_t saved_lr = ctx->r[14], cur_cl = ctx->r[0], gfx = ctx->r[4];
    if (!g_mpsr_reenter && g_mpsr_fresh && saved_lr == MPSR_RET && cur_cl == g_mpsr_fresh) {
        g_mpsr_fresh = 0u; /* the step's last image: already run and shown after its draw */
        RETURN_TO(saved_lr);
    }
    if (g_mpsr_reenter || saved_lr != MPSR_RET) {
        CALL(RECOMP_ORIGINAL(0x00115898));
        return;
    }
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00115898u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    if (!enabled || !cur_cl || !req_arr || mem_read8(ctx, MPSR_G_NNGX + 0x11u) || saved_20 > MPSR_REQS ||
        saved_24 || saved_28 || !saved_20) {
        ctx->r[0] = cur_cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00115898));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in Mario Tennis Open: the bottom screen's after the top screen's last transfer at every image
     * but the step's last, the right eye's at every image while the 3D slider is at 0. */
    uint32_t reqs[MPSR_REQS * MPSR_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * MPSR_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * MPSR_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * MPSR_REQ_WORDS + 2] != reqs[top[1] * MPSR_REQ_WORDS + 2] &&
                reqs[top[0] * MPSR_REQ_WORDS + 4] == reqs[top[1] * MPSR_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }
    if (!tops) { /* not a list with a picture: the game's own run */
        ctx->r[0] = cur_cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00115898));
        return;
    }

    /* the picture's display buffers: the indexes the game has just turned (+0x90 left, +0xE8 right, +0xBC bottom) */
    const uint32_t id_tl = mem_read32(ctx, gfx + 0x6Cu + mem_read32(ctx, gfx + 0x90u) * 4u);
    const uint32_t id_tr = mem_read32(ctx, gfx + 0xC4u + mem_read32(ctx, gfx + 0xE8u) * 4u);
    const uint32_t id_b = mem_read32(ctx, gfx + 0x98u + mem_read32(ctx, gfx + 0xBCu) * 4u);

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MPSR_G_NNGX + 0x18u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x00115898u, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x00115898u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00115898u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MPSR_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < MPSR_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MPSR_REQ_WORDS + w) * 4u, reqs[i * MPSR_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, MPSR_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MPSR_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MPSR_G_NNGX + 0x12u, 0u);

        g_mpsr_reenter = 1u;
        ctx->r[0] = cur_cl;
        int ok = mpsr_call_arm(ctx, MPSR_RUN);        /* nngxRunCmdlist */
        if (ok) ok = mpsr_call_arm(ctx, MPSR_WAIT);   /* nngxWaitCmdlistDone */
        g_mpsr_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00115898u, 0xF0u);
        if (!ok) return;

        /* the pictures made shown, as the game's own show does (the bottom screen's only at the step's last image) */
        if (!mpsr_show(ctx, 0x400u, id_tl, id_tr)) return;
        if (is_last && !mpsr_show(ctx, 0x401u, id_b, 0u)) return;

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x00115898u, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x00115898u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the game's wait at the next step returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}

/* TEST teleport: mp::GameSceneMainruleBase::callMinigame(this, game id) with the id forced by MPSR_GAME */
RECOMP_OVERRIDE(0x0016F6F8) {
    const char *e = getenv("MPSR_GAME");
    if (e) ctx->r[1] = (uint32_t)atoi(e);
    CALL(RECOMP_ORIGINAL(0x0016F6F8));
}

/* TEST teleport: GameWork's instance (setters called with it), the module id and the game's fields forced from the environment:
 * MPSR_DLL (hex module id for callDLL), MPSR_MAP (ASM map no, +0x5B8), MPSR_MODE (game mode, +0x10), MPSR_LOG (log the setters). */
static uint32_t g_mpsr_gw = 0u;
#include <stdio.h>
RECOMP_OVERRIDE(0x00180020) {
    g_mpsr_gw = ctx->r[0];
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] setASMMapNo(gw=%08x, %u)%c", ctx->r[0], ctx->r[1], 10);
    CALL(RECOMP_ORIGINAL(0x00180020));
}
RECOMP_OVERRIDE(0x00180028) {
    g_mpsr_gw = ctx->r[0];
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] setGameMode(gw=%08x, %u)%c", ctx->r[0], ctx->r[1], 10);
    CALL(RECOMP_ORIGINAL(0x00180028));
}
RECOMP_OVERRIDE(0x00180038) {
    g_mpsr_gw = ctx->r[0];
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] setPlayerNum(gw=%08x, %u)%c", ctx->r[0], ctx->r[1], 10);
    CALL(RECOMP_ORIGINAL(0x00180038));
}
RECOMP_OVERRIDE(0x00180040) {
    g_mpsr_gw = ctx->r[0];
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] setMinigameID(gw=%08x, %u)%c", ctx->r[0], ctx->r[1], 10);
    CALL(RECOMP_ORIGINAL(0x00180040));
}

RECOMP_OVERRIDE(0x00170BA8) {
    const char *e = getenv("MPSR_DLL"), *m = getenv("MPSR_MAP"), *g = getenv("MPSR_MODE");
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] callDLL(%08x) gw=%08x%c", ctx->r[0], g_mpsr_gw, 10);
    if (e && g_mpsr_gw) ctx->r[0] = (uint32_t)strtoul(e, 0, 16); /* the menu's own call (boot -> menu2) left as it is */
    if (g_mpsr_gw && m) mem_write8(ctx, g_mpsr_gw + 0x5B8u, (uint8_t)atoi(m));
    if (g_mpsr_gw && g) mem_write8(ctx, g_mpsr_gw + 0x10u, (uint8_t)atoi(g));
    CALL(RECOMP_ORIGINAL(0x00170BA8));
}
