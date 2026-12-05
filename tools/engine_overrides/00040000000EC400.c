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
 * The Legend of Zelda: A Link Between Worlds (EUR, 00040000000EC400) - engine mode: the step's command list replayed
 *
 * sead's GameFrameworkCtr (60 steps a second): procFrame_ f_0032243C(fw) draws, then (vt+0x78, f_00322578) waits for
 * the previous list, binds the display buffers of slot (fw+0x124 + 2) % 3 and swaps them (nngxSwapBuffers 0x00601630
 * called at 0x0032262C), runs the game (vt+0x7C), then the step's list (nngxRunCmdlist 0x00601368 called at
 * 0x003224F8, not waited for), the list ring (+0x148) and the slot (+0x124) turned.
 * Here, at that run only (lr 0x003224FC), the list is run K times at once, one image per refresh of the display, each
 * with its moving matrices placed at its time by the host, waited for, and shown: the display buffers its top screen
 * transfer writes into (one of the three slots, found by its address) bound and swapped, the bindings put back after,
 * handed to the host's queue. The step's last image is the game's own list; the swap of f_00322578 at the next step
 * (an older picture) is then left out. nngx (the same code as Mario Tennis Open's): its state 0x0079CAB8,
 * WaitCmdlistDone 0x006017C8, ActiveDisplay 0x005FEF04, BindDisplaybuffer 0x005FF5B4.
 */

enum {
    ALBW_G_NNGX = 0x0079CAB8u, ALBW_RUN = 0x00601368u, ALBW_SENTINEL = 0x0060136Cu, ALBW_WAIT = 0x006017C8u,
    ALBW_SWAP = 0x00601630u, ALBW_ACTIVE = 0x005FEF04u, ALBW_BIND = 0x005FF5B4u
};

static uint32_t g_albw_reenter = 0u;
static uint32_t g_albw_swapped = 0u; /* the step's pictures shown here: the next step's swap of an older one left out */

static inline int albw_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = ALBW_SENTINEL;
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
        if (ctx->r[15] == ALBW_SENTINEL && !ctx->thumb) {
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
static inline int albw_call_arm(Context *ctx, uint32_t entry) { return albw_call_arm_inner(ctx, entry); }

/* the address of display buffer `id` (nngx's object: id, address...; listed by id & 31 from the state +0xA4), 0 none */
static uint32_t albw_buffer_address(Context *ctx, uint32_t id) {
    uint32_t o = mem_read32(ctx, ALBW_G_NNGX + 0xA4u + (id & 0x1Fu) * 4u);
    for (int n = 0; o && n < 64; ++n, o = mem_read32(ctx, o + 0x18u))
        if (mem_read32(ctx, o) == id) return mem_read32(ctx, o + 4u);
    return 0u;
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x00601368) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_albw_reenter || saved_lr != 0x003224FCu) {
        CALL(RECOMP_ORIGINAL(0x00601368));
        return;
    }
    const uint32_t fw = ctx->r[4]; /* procFrame_'s this */

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00601368u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t cur_cl = mem_read32(ctx, ALBW_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    enum { ALBW_REQS = 64, ALBW_REQ_WORDS = 7 };
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    if (!enabled || !cur_cl || !fw || !req_arr || mem_read8(ctx, ALBW_G_NNGX + 0x11u) || saved_20 > ALBW_REQS ||
        saved_24 || saved_28 || !saved_20) {
        g_albw_swapped = 0u;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00601368));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in Mario Tennis Open: the bottom screen's after the top screen's last transfer at every image
     * but the step's last (60 pictures a second at most there, the host shows the last bottom picture made), the
     * right eye's at every image while the 3D slider is at 0. */
    uint32_t reqs[ALBW_REQS * ALBW_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * ALBW_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * ALBW_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * ALBW_REQ_WORDS + 2] != reqs[top[1] * ALBW_REQ_WORDS + 2] &&
                reqs[top[0] * ALBW_REQ_WORDS + 4] == reqs[top[1] * ALBW_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }

    /* the slot (0..2) whose top-left display buffer the top screen's transfer writes into: the nearest below */
    int32_t slot = -1;
    if (tops) {
        const uint32_t dest = reqs[top[0] * ALBW_REQ_WORDS + 2];
        uint32_t best = 0x100000u;
        for (uint32_t k = 0; k < 3u; ++k) {
            const uint32_t a = albw_buffer_address(ctx, mem_read32(ctx, fw + 0x130u + k * 4u));
            if (a && dest >= a && dest - a < best) best = dest - a, slot = (int32_t)k;
        }
    }
    if (slot < 0) { /* not a picture of the known buffers: the game's own run */
        g_albw_swapped = 0u;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00601368));
        return;
    }
    const uint32_t both = !mem_read8(ctx, fw + 0x18Au); /* f_00322578: the bottom screen swapped too unless set */

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, ALBW_G_NNGX + 0x18u);
    uint32_t bound[4]; /* nngx's active display and its three bound display buffers, put back after */
    for (uint32_t w = 0; w < 4u; ++w) bound[w] = mem_read32(ctx, ALBW_G_NNGX + 0x124u + w * 4u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x00601368u, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x00601368u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00601368u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * ALBW_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < ALBW_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * ALBW_REQ_WORDS + w) * 4u, reqs[i * ALBW_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, ALBW_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, ALBW_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, ALBW_G_NNGX + 0x12u, 0u);

        g_albw_reenter = 1u;
        int ok = albw_call_arm(ctx, ALBW_RUN);        /* nngxRunCmdlist */
        if (ok) ok = albw_call_arm(ctx, ALBW_WAIT);   /* nngxWaitCmdlistDone */
        g_albw_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00601368u, 0xF0u);
        if (!ok) return;

        /* the pictures made shown: that slot's buffers bound and swapped as f_00322578 does, the swap's indexes kept
         * but at the step's last image */
        static const uint32_t displays[3] = {0x400u, 0x410u, 0x401u}, offsets[3] = {0x130u, 0x15Cu, 0x13Cu};
        for (uint32_t d = 0; d < (both ? 3u : 2u); ++d) {
            ctx->r[0] = displays[d];
            if (!albw_call_arm(ctx, ALBW_ACTIVE)) return;
            ctx->r[0] = mem_read32(ctx, fw + offsets[d] + (uint32_t)slot * 4u);
            if (!albw_call_arm(ctx, ALBW_BIND)) return;
        }
        const uint32_t swap0 = mem_read32(ctx, ALBW_G_NNGX + 0x14Cu), swap1 = mem_read32(ctx, ALBW_G_NNGX + 0x150u);
        ctx->r[0] = both ? 0x402u : 0x400u;
        if (!albw_call_arm(ctx, ALBW_SWAP)) return;
        if (!is_last) {
            mem_write32(ctx, ALBW_G_NNGX + 0x14Cu, swap0);
            mem_write32(ctx, ALBW_G_NNGX + 0x150u, swap1);
        }

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x00601368u, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x00601368u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the game's bindings back (its next step draws into them); the list left as the last image ran it (waited for
     * and cleared at the next step, f_00322578) */
    for (uint32_t w = 0; w < 4u; ++w) mem_write32(ctx, ALBW_G_NNGX + 0x124u + w * 4u, bound[w]);
    g_albw_swapped = 1u;
    ctx->r[4] = fw;
    RETURN_TO(saved_lr);
}

/* nngxSwapBuffers(r0 = displays): f_00322578's at the next step left out when the pictures were shown above */
RECOMP_OVERRIDE(0x00601630) {
    if (g_albw_swapped && ctx->r[14] == 0x00322630u) {
        g_albw_swapped = 0u;
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00601630));
}
