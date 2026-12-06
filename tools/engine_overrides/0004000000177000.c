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
 * The Legend of Zelda: Tri Force Heroes (EUR, 0004000000177000) - engine mode: the step's command list replayed
 *
 * The game's own GameFramework (sead's GameFrameworkCtr fields, as in A Link Between Worlds; sead's base procFrame_
 * f_0051BD70 is not the one run): procFrame_ f_0025E4CC runs vt+0x6C, vt+0x68, then vt+0x78 (f_0025E650: waits for
 * the previous list, binds the display buffers of slot (fw+0x124 + 2) % 3 and swaps them, nngxSwapBuffers 0x006210EC
 * called at 0x0025E700, the bottom screen too unless fw+0x177), then the game (vt+0x7C), then the step's list
 * (nngxRunCmdlist 0x00620FD4 called at 0x0025E5CC, not waited for), the list ring (+0x148) and the slot (+0x124) turned.
 * Here, at that run only (lr 0x0025E5D0), the list is run K times at once, one image per refresh of the display,
 * each with its moving matrices placed at its time by the host, waited for, and shown: the display buffers its top
 * screen transfer writes into (one of the three slots, found by its address) bound and swapped, the bindings put back
 * after, handed to the host's queue. The step's last image is the game's own list; the swap of f_0025E650 at the next
 * step (an older picture) is then left out. nngx (the same code as ALBW's): its state
 * 0x007CB7F0, WaitCmdlistDone 0x006213D8, ActiveDisplay 0x0010ACC4, BindDisplaybuffer 0x0010AD50.
 */

enum {
    TFH_G_NNGX = 0x007CB7F0u, TFH_RUN = 0x00620FD4u, TFH_SENTINEL = 0x00620FD8u, TFH_WAIT = 0x006213D8u,
    TFH_SWAP = 0x006210ECu, TFH_ACTIVE = 0x0010ACC4u, TFH_BIND = 0x0010AD50u
};

static uint32_t g_tfh_reenter = 0u;
static uint32_t g_tfh_engine = 0u;  /* engine mode on at the last list's run */
static uint32_t g_tfh_swapped = 0u; /* the step's pictures shown here: the next step's swap of an older one left out */

static inline int tfh_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = TFH_SENTINEL;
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
        if (ctx->r[15] == TFH_SENTINEL && !ctx->thumb) {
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
static inline int tfh_call_arm(Context *ctx, uint32_t entry) { return tfh_call_arm_inner(ctx, entry); }

/* the address of display buffer `id` (nngx's object: id, address...; listed by id & 31 from the state +0xA4), 0 none */
static uint32_t tfh_buffer_address(Context *ctx, uint32_t id) {
    uint32_t o = mem_read32(ctx, TFH_G_NNGX + 0xA4u + (id & 0x1Fu) * 4u);
    for (int n = 0; o && n < 64; ++n, o = mem_read32(ctx, o + 0x18u))
        if (mem_read32(ctx, o) == id) return mem_read32(ctx, o + 4u);
    return 0u;
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x00620FD4) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_tfh_reenter || saved_lr != 0x0025E5D0u) {
        CALL(RECOMP_ORIGINAL(0x00620FD4));
        return;
    }
    const uint32_t fw = ctx->r[4]; /* procFrame_'s this */

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00620FD4u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    g_tfh_engine = enabled;

    const uint32_t cur_cl = mem_read32(ctx, TFH_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    enum { TFH_REQS = 64, TFH_REQ_WORDS = 7 };
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    if (!enabled || !cur_cl || !fw || !req_arr || mem_read8(ctx, TFH_G_NNGX + 0x11u) || saved_20 > TFH_REQS ||
        saved_24 || saved_28 || !saved_20) {
        g_tfh_swapped = 0u;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00620FD4));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in ALBW: the bottom screen's after the top screen's last transfer at every image but the
     * step's last (60 pictures a second at most there, the host shows the last bottom picture made), the right eye's
     * at every image while the 3D slider is at 0. */
    uint32_t reqs[TFH_REQS * TFH_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * TFH_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * TFH_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * TFH_REQ_WORDS + 2] != reqs[top[1] * TFH_REQ_WORDS + 2] &&
                reqs[top[0] * TFH_REQ_WORDS + 4] == reqs[top[1] * TFH_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }

    /* the slot (0..2) whose top-left display buffer the top screen's transfer writes into: the nearest below */
    int32_t slot = -1;
    if (tops) {
        const uint32_t dest = reqs[top[0] * TFH_REQ_WORDS + 2];
        uint32_t best = 0x100000u;
        for (uint32_t k = 0; k < 3u; ++k) {
            const uint32_t a = tfh_buffer_address(ctx, mem_read32(ctx, fw + 0x130u + k * 4u));
            if (a && dest >= a && dest - a < best) best = dest - a, slot = (int32_t)k;
        }
    }
    if (slot < 0) { /* not a picture of the known buffers: the game's own run */
        g_tfh_swapped = 0u;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00620FD4));
        return;
    }
    const uint32_t both = !mem_read8(ctx, fw + 0x177u); /* f_0025E650: the bottom screen swapped too unless set */

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, TFH_G_NNGX + 0x18u);
    uint32_t bound[4]; /* nngx's active display and its three bound display buffers, put back after */
    for (uint32_t w = 0; w < 4u; ++w) bound[w] = mem_read32(ctx, TFH_G_NNGX + 0x124u + w * 4u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x00620FD4u, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x00620FD4u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00620FD4u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * TFH_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < TFH_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * TFH_REQ_WORDS + w) * 4u, reqs[i * TFH_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, TFH_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, TFH_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, TFH_G_NNGX + 0x12u, 0u);

        g_tfh_reenter = 1u;
        int ok = tfh_call_arm(ctx, TFH_RUN);        /* nngxRunCmdlist */
        if (ok) ok = tfh_call_arm(ctx, TFH_WAIT);   /* nngxWaitCmdlistDone */
        g_tfh_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00620FD4u, 0xF0u);
        if (!ok) return;

        /* the pictures made shown: that slot's buffers bound as vt+0x78 does and swapped as f_0025E650 does, the
         * swap's indexes kept but at the step's last image */
        static const uint32_t displays[3] = {0x400u, 0x410u, 0x401u}, offsets[3] = {0x130u, 0x15Cu, 0x13Cu};
        for (uint32_t d = 0; d < (both ? 3u : 2u); ++d) {
            ctx->r[0] = displays[d];
            if (!tfh_call_arm(ctx, TFH_ACTIVE)) return;
            ctx->r[0] = mem_read32(ctx, fw + offsets[d] + (uint32_t)slot * 4u);
            if (!tfh_call_arm(ctx, TFH_BIND)) return;
        }
        const uint32_t swap0 = mem_read32(ctx, TFH_G_NNGX + 0x14Cu), swap1 = mem_read32(ctx, TFH_G_NNGX + 0x150u);
        ctx->r[0] = both ? 0x402u : 0x400u;
        if (!tfh_call_arm(ctx, TFH_SWAP)) return;
        if (!is_last) {
            mem_write32(ctx, TFH_G_NNGX + 0x14Cu, swap0);
            mem_write32(ctx, TFH_G_NNGX + 0x150u, swap1);
        }

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x00620FD4u, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x00620FD4u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the game's bindings back (its next step draws into them); the list left as the last image ran it (waited for
     * and cleared at the next step, vt+0x78) */
    for (uint32_t w = 0; w < 4u; ++w) mem_write32(ctx, TFH_G_NNGX + 0x124u + w * 4u, bound[w]);
    g_tfh_swapped = 1u;
    ctx->r[4] = fw;
    RETURN_TO(saved_lr);
}

/* nngxSwapBuffers(r0 = displays): f_0025E650's at the next step left out when the pictures were shown above */
RECOMP_OVERRIDE(0x006210EC) {
    if (g_tfh_swapped && ctx->r[14] == 0x0025E704u) {
        g_tfh_swapped = 0u;
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x006210EC));
}

/* A test's warp (bench-ref/agent-tfh/tour.py): the input script writes the game's own course request R = *(G+0x1C),
 * G = *(0x00701F50) (u32 course, u16 stage, then 0x7E57, a mark the game never writes there); here, once a step, the
 * mark is cleared and the game's changeScene f_0053948C(G, 1) called, as f_002003E0 does after its request. Kept while
 * the game refuses (it returns 0 during a change already under way). Nothing happens without the mark. */
static void tfh_test_warp(Context *ctx) {
    const uint32_t g = mem_read32(ctx, 0x00701F50u);
    const uint32_t req = g ? mem_read32(ctx, g + 0x1Cu) : 0u;
    if (!req || (mem_read32(ctx, req + 4u) >> 16) != 0x7E57u) return;
    uint32_t saved[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    const uint32_t lr = ctx->r[14], r12 = ctx->r[12];
    ctx->r[0] = g;
    ctx->r[1] = 1u;
    const int ok = tfh_call_arm(ctx, 0x0053948Cu);
    if (ok && ctx->r[0]) mem_write32(ctx, req + 4u, mem_read32(ctx, req + 4u) & 0xFFFFu);
    for (int i = 0; i < 4; ++i) ctx->r[i] = saved[i];
    ctx->r[14] = lr, ctx->r[12] = r12;
}

/* f_0025E738 (vt+0x7C, before the list's run): waits until the display's refresh count (nngx +0x154, the top
 * screen's) has moved fw+0x70 refreshes past the one it kept last (fw+0xA0). In engine mode the host is told first
 * (native 74) that the game goes to wait: the refresh it held back for the step's last image may come. */
RECOMP_OVERRIDE(0x0025E738) {
    tfh_test_warp(ctx);
    if (ctx->exit) return;
    if (g_tfh_engine) {
        const uint32_t fw = ctx->r[0];
        const uint32_t counted = mem_read32(ctx, TFH_G_NNGX + 0x154u) - mem_read32(ctx, fw + 0xA0u);
        ctx->r[0] = (int32_t)counted > 0 ? counted : 0u;
        ctx->r[1] = mem_read32(ctx, fw + 0x70u);
        ctx->r[12] = 74u;
        SVC(0x0025E738u, 0xF0u);
        ctx->r[0] = fw;
    }
    CALL(RECOMP_ORIGINAL(0x0025E738));
}
