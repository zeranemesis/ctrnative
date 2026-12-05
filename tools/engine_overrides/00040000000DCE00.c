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
 * Mario Golf: World Tour (EUR, 00040000000DCE00) - engine mode: the step's command list replayed
 * (Camelot's engine, as Mario Tennis Open's override 000400000007C800.c; f_00117434 and f_001452FC below are that
 * game's names, this game's own not looked for)
 *
 * Camelot's loop ends each step (30 a second, the game waits for two refreshes a step) in f_00117434(arg 0):
 * the display buffers bound, the previous list waited for and cleared (f_001452FC), then f_001D963C(clmgr) starts the
 * step's list (the ring's two vectors swapped, +0x1C running, +0x18 the list run, then nngxRunCmdlist 0x001D9680),
 * the wait for the second refresh, nngxSwapbuffers(0x402) (0x0013696C, called at 0x0010F8BC), the ring turned.
 * Here, at that f_001D963C only (lr 0x0010F868), the list is run K times at once, one image per refresh of the
 * display, each with its moving matrices placed at its time by the host and shown through the host's queue; the
 * step's last image is the game's own: its list started as f_001D963C does, its pictures swapped as the game would
 * at 0x0010F8BC, which is then left out (the game's other calls of nngxSwapbuffers run as they are).
 * nngx (same code as Majora's Mask 3D's): RunCmdlist 0x001D9680, WaitCmdlistDone 0x001D9950, Swapbuffers 0x0013696C,
 * its state 0x00727BF8.
 */

enum { MGWT_G_NNGX = 0x00727BF8u, MGWT_SENTINEL = 0x001D9640u };

enum { MGWT_SURFACES = 2 };
static const uint32_t mgwt_surface[MGWT_SURFACES] = {0x1F000000u, 0x1F300000u}; /* the top screen's colour and depth (VRAM) */
static const uint32_t mgwt_size[MGWT_SURFACES] = {0x298000u, 0x148000u};
/* their copies: at the top of the console's system FCRAM region (0x18000000-0x1A000000; the host gives out only its bottom, to
 * the CRO modules a game loads, none here), not the game's own linear heap (0x14000000-0x17398000 here): at 0x15F00000 and
 * 0x16200000 they overwrote the live data of the game's heap, a crash a few seconds in at 120 and 144 Hz */
static const uint32_t mgwt_copy[MGWT_SURFACES] = {0x19800000u, 0x19C00000u};
static uint32_t g_mgwt_swapped = 0u; /* the step's swap done here: the game's own at 0x0010F8BC left out */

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

/* f_001D963C(r0 = the command list ring): start the step's list */
RECOMP_OVERRIDE(0x001D963C) {
    const uint32_t ring = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x001D963Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t cur_cl = mem_read32(ctx, MGWT_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    if (!enabled || saved_lr != 0x0010F868u || !cur_cl || mem_read8(ctx, MGWT_G_NNGX + 0x11u) ||
        !((int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20)) {
        ctx->r[0] = ring;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x001D963C));
        return;
    }

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MGWT_G_NNGX + 0x18u);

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
    enum { MGWT_REQS = 64, MGWT_REQ_WORDS = 7 };
    uint32_t reqs[MGWT_REQS * MGWT_REQ_WORDS];
    const uint32_t req_arr = mem_read32(ctx, cur_cl + 0x18u);
    uint32_t bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    const int have_reqs = req_arr && saved_20 <= MGWT_REQS - 4 && !saved_24 && !saved_28;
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

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x001D963Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x001D963Cu, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        if (have_reqs) { /* the list without the requests run for nothing, the surfaces put back */
            uint32_t n = 0u;
            /* The top screen's colour and depth buffers are not cleared by the list (its two fills are the offscreen
             * target's): the scene is drawn over what the run before left. An image added between two steps would then
             * change what the step's last run starts from. Copied (texture copies at the head of the list) at the
             * step's first run, put back at the head of each later one: every run starts from what the step before
             * left, as the console's single run does. */
            for (uint32_t k = 0; sub_count > 1u && k < MGWT_SURFACES; ++k) { /* one run a step: nothing to put back */
                const uint32_t w0 = req_arr + (n * MGWT_REQ_WORDS) * 4u;
                mem_write32(ctx, w0, 4u); /* a texture copy (GSP TextureCopy: plain copy, flags 8) */
                mem_write32(ctx, w0 + 4u, sub ? mgwt_copy[k] : mgwt_surface[k]);
                mem_write32(ctx, w0 + 8u, sub ? mgwt_surface[k] : mgwt_copy[k]);
                mem_write32(ctx, w0 + 12u, mgwt_size[k]);
                mem_write32(ctx, w0 + 16u, 0u);
                mem_write32(ctx, w0 + 20u, 0u);
                mem_write32(ctx, w0 + 24u, 8u);
                ++n;
            }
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
        } else
            mem_write32(ctx, cur_cl + 0x20u, saved_20);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, MGWT_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MGWT_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MGWT_G_NNGX + 0x12u, 0u);

        if (is_last) { /* f_001D963C's own work before the run: the ring's two vectors swapped, the list marked run */
            for (uint32_t w = 0; w < 4u; ++w) {
                const uint32_t a = mem_read32(ctx, ring + 0x350u + w * 4u);
                mem_write32(ctx, ring + 0x350u + w * 4u, mem_read32(ctx, ring + 0x360u + w * 4u));
                mem_write32(ctx, ring + 0x360u + w * 4u, a);
            }
            mem_write8(ctx, ring + 0x34Cu, 1u);
            mem_write32(ctx, ring + 0x348u, mem_read32(ctx, ring + 0x33Cu));
        }

        int ok = mgwt_call_arm(ctx, 0x001D9680u);     /* nngxRunCmdlist */
        if (ok) ok = mgwt_call_arm(ctx, 0x001D9950u); /* nngxWaitCmdlistDone */

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x001D963Cu, 0xF0u);
        if (!ok) return;

        /* the pictures made shown (nngxSwapbuffers), its buffer index kept but at the step's last image */
        const uint32_t swap0 = mem_read32(ctx, MGWT_G_NNGX + 0x14Cu);
        const uint32_t swap1 = mem_read32(ctx, MGWT_G_NNGX + 0x150u);
        ctx->r[0] = 0x00000402u;
        if (!mgwt_call_arm(ctx, 0x0013696Cu)) return;
        if (!is_last) {
            mem_write32(ctx, MGWT_G_NNGX + 0x14Cu, swap0);
            mem_write32(ctx, MGWT_G_NNGX + 0x150u, swap1);
        }

        /* into the host's queue, shown from there at the display's own pace: the picture this image's transfer made
         * (7), not the buffer swapped to, which every image of the step put back to the one of the step before (all
         * the images of a step showed that step's last picture, made a step before) */
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x001D963Cu, 0xF0u);

        if (!is_last) {
            /* straight to the last image when late. The time left before the next image (r0, r1) is not slept: this
             * game's time is moved by the host through its audio's deadlines (main.cpp, guest_deadlines), and a
             * svcSleepThread of 5 ms here took 20: the step's third image shown 22 ms after its second, 107 images a
             * second, steps of 34.4 ms. The queue shows the images at the display's pace. */
            ctx->r[12] = 63u;
            SVC(0x001D963Cu, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it: the game's own but for the right eye's left out (it is waited for and
     * cleared at the next step, f_001452FC) */
    g_mgwt_swapped = 1u;
    RETURN_TO(saved_lr);
}

/* nngxSwapbuffers(r0 = displays): the step's own call at 0x0010F8BC left out when done above */
RECOMP_OVERRIDE(0x0013696C) {
    if (g_mgwt_swapped && ctx->r[14] == 0x0010F8C0u) {
        g_mgwt_swapped = 0u;
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0013696C));
}
