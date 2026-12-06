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

/* nngxRunCmdlist(r0 = list) */
RECOMP_OVERRIDE(0x00115898) {
    const uint32_t saved_lr = ctx->r[14], cur_cl = ctx->r[0], gfx = ctx->r[4];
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
