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
 * Paper Mario: Sticker Star (EUR, 00040000000A5F00) - engine mode: the step's command list replayed
 *
 * The game's step (30 a second, step counter 0x0043E77C) is f_00325EC4(fw): each screen's draw f_003232D4, whose
 * f_003137F0(this, ring, right ring) sets the display to the ring's next buffer (f_00255704: nngx's display buffer
 * set into the GSP's framebuffer info, its index toggled at nngx +0x14C + display * 4) and turns the ring (+0x24 its
 * index, +0x1C the buffers' addresses, +0xC their count, +0x10 and +8 passed on), the wait for a refresh
 * (f_0025567C(0x402)), then the step's list bound and run (nngxRunCmdlist 0x0011E6F8 called at 0x00325FCC), not waited
 * for (the next step's draw waits for it, nngxWaitCmdlistDone 0x002ACEC0). nngx's state 0x00488D38 (the same code as
 * Mario Tennis Open's and A Link Between Worlds' for the list: current list +0x9C, its requests +0x18, count +0x20).
 * Here, at that run only (lr 0x00325FD0), the list is run K times at once, one image per refresh of the display, each
 * with its moving matrices placed at its time by the host, waited for, and shown: the display set to the ring buffer
 * its top screen transfer writes into (the bottom screen's too at the step's last image) as f_003137F0 does, nngx's
 * index toggles put back after (the game's own setting at its next step writes the same slots), handed to the host's
 * queue. The step's last image is the game's own list; its own display setting at the next step shows the same
 * picture again.
 */

enum {
    PMSS_G_NNGX = 0x00488D38u, PMSS_RUN = 0x0011E6F8u, PMSS_SENTINEL = 0x0011E6FCu, PMSS_WAIT = 0x002ACEC0u,
    PMSS_SETDISP = 0x00255704u, PMSS_RUN_LR = 0x00325FD0u
};

static uint32_t g_pmss_reenter = 0u;
/* the rings f_003137F0 was last given, by display (0 top, 1 bottom): left eye's, right eye's (0 none) */
static uint32_t g_pmss_ring[2][2];

static inline int pmss_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = PMSS_SENTINEL;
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
        if (ctx->r[15] == PMSS_SENTINEL && !ctx->thumb) {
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
static inline int pmss_call_arm(Context *ctx, uint32_t entry) { return pmss_call_arm_inner(ctx, entry); }

/* the buffer of `ring` a transfer to `dest` writes into: the nearest at or below, 0 none */
static uint32_t pmss_ring_buffer(Context *ctx, uint32_t ring, uint32_t dest) {
    if (!ring) return 0u;
    const uint32_t count = mem_read32(ctx, ring + 0xCu);
    uint32_t best = 0x100000u, found = 0u;
    for (uint32_t k = 0; k < count && k < 8u; ++k) {
        const uint32_t a = mem_read32(ctx, ring + 0x1Cu + k * 4u);
        if (a && dest >= a && dest - a < best) best = dest - a, found = a;
    }
    return found;
}

/* the display of `d` set to `left` (and `right`) as f_003137F0 does, nngx's index toggle put back */
static int pmss_show(Context *ctx, uint32_t d, uint32_t left, uint32_t right) {
    const uint32_t ring = g_pmss_ring[d][0];
    const uint32_t toggle = mem_read32(ctx, PMSS_G_NNGX + 0x14Cu + d * 4u);
    const uint32_t sp = ctx->r[13];
    ctx->r[13] = sp - 8u;
    mem_write32(ctx, ctx->r[13], mem_read32(ctx, ring + 8u));
    ctx->r[0] = mem_read32(ctx, ring);
    ctx->r[1] = left;
    ctx->r[2] = right;
    ctx->r[3] = mem_read32(ctx, ring + 0x10u);
    const int ok = pmss_call_arm(ctx, PMSS_SETDISP);
    ctx->r[13] = sp;
    mem_write32(ctx, PMSS_G_NNGX + 0x14Cu + d * 4u, toggle);
    return ok;
}

/* Tests only (load any map directly, bench-ref/agent-pmss/tp-carte.py). f_00334F28(field, r1) loads the map the field
 * was asked for: kind +4 (1: through a link), the map's name +0x90, the link it enters by +0x94. A link, loaded from
 * Data/kdm_link_data.bin: 0, n, -1, then map A and its entrance, map B and its entrance, the events; the field enters
 * map A by entrance A. While the last 256 bytes of the game's .bss, never used by it, hold "PMTP" then a map name (+4),
 * that map is loaded instead of the one named at +0x20 of that box (see below for the link it is entered by).
 * Without that word (the game's own run) nothing changes. */
enum { PMSS_TP_BOX = 0x00495F00u, PMSS_TP_MAGIC = 0x50544D50u };

static int pmss_same(Context *ctx, uint32_t a, uint32_t b) {
    uint32_t i = 0u;
    if (!a || !b) return 0;
    while (i < 28u && mem_read8(ctx, a + i) && mem_read8(ctx, a + i) == mem_read8(ctx, b + i)) ++i;
    return i && !mem_read8(ctx, a + i) && !mem_read8(ctx, b + i);
}

RECOMP_OVERRIDE(0x00334F28) {
    const uint32_t f = ctx->r[0];
    if (f && mem_read32(ctx, PMSS_TP_BOX) == PMSS_TP_MAGIC && mem_read8(ctx, PMSS_TP_BOX + 4u) &&
        pmss_same(ctx, mem_read32(ctx, f + 0x90u), PMSS_TP_BOX + 0x20u)) {
        /* entered by no link, or with +0x1C of the box set by the first loaded link whose map A it is (searched near
         * the link the game gave). Some maps want one, some the other: by a link whose enter event (+0x1C) is not one
         * of the map's script (the houses), the field calls a function not found (f_002B30E8 on a null); without a
         * link, World 1's levels go back to the opening */
        uint32_t link = 0u;
        const uint32_t given = mem_read32(ctx, f + 0x94u);
        if (mem_read8(ctx, PMSS_TP_BOX + 0x1Cu) && given >= 0x14000000u)
            for (uint32_t a = given - 0x10000u; a < given + 0x14000u && !link; a += 4u)
                if (mem_read32(ctx, a) == 0xFFFFFFFFu && mem_read32(ctx, a - 8u) == 0u && mem_read32(ctx, a + 4u) >= 0x14000000u &&
                    pmss_same(ctx, mem_read32(ctx, a + 4u), PMSS_TP_BOX + 4u))
                    link = a - 8u;
        mem_write32(ctx, f + 0x90u, link ? mem_read32(ctx, link + 0xCu) : PMSS_TP_BOX + 4u);
        mem_write32(ctx, f + 0x94u, link);
        mem_write32(ctx, f + 0x9Cu, 0u);
        /* the field's fade ([[0x0043E75C]+0x10]): its fade-in started by itself again (+0), which the opening turns
         * off (FIELD_FADE_SET_NEXT_FADE_IN_IGNORE_AUTO_START, f_002D3C14) for the town's own script to start it */
        const uint32_t g = mem_read32(ctx, 0x0043E75Cu);
        const uint32_t fade = g ? mem_read32(ctx, g + 0x10u) : 0u;
        if (fade) mem_write8(ctx, fade, 1u);
    }
    CALL(RECOMP_ORIGINAL(0x00334F28));
}

/* f_003137F0(this, ring, right ring): the rings noted for the display they set */
RECOMP_OVERRIDE(0x003137F0) {
    const uint32_t ring = ctx->r[1];
    if (ring) {
        const uint32_t d = mem_read32(ctx, ring) == 0x400u ? 0u : 1u;
        g_pmss_ring[d][0] = ring;
        g_pmss_ring[d][1] = ctx->r[2];
    }
    CALL(RECOMP_ORIGINAL(0x003137F0));
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x0011E6F8) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_pmss_reenter || saved_lr != PMSS_RUN_LR) {
        CALL(RECOMP_ORIGINAL(0x0011E6F8));
        return;
    }
    const uint32_t fw = ctx->r[4]; /* f_00325EC4's this */

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0011E6F8u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t cur_cl = mem_read32(ctx, PMSS_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    enum { PMSS_REQS = 64, PMSS_REQ_WORDS = 7 };
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    if (!enabled || !cur_cl || !req_arr || mem_read8(ctx, PMSS_G_NNGX + 0x11u) || saved_20 > PMSS_REQS || saved_24 ||
        saved_28 || !saved_20 || !g_pmss_ring[0][0]) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0011E6F8));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in Mario Tennis Open: the bottom screen's after the top screen's last transfer at every image
     * but the step's last (60 pictures a second at most there, the host shows the last bottom picture made), the
     * right eye's at every image while the 3D slider is at 0. */
    uint32_t reqs[PMSS_REQS * PMSS_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * PMSS_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    int32_t bot = -1;
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * PMSS_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            bot = (int32_t)i;
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * PMSS_REQ_WORDS + 2] != reqs[top[1] * PMSS_REQ_WORDS + 2] &&
                reqs[top[0] * PMSS_REQ_WORDS + 4] == reqs[top[1] * PMSS_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }

    /* the ring buffers the transfers write into: not those of the rings known, the game's own run */
    const uint32_t top_left = tops ? pmss_ring_buffer(ctx, g_pmss_ring[0][0], reqs[top[0] * PMSS_REQ_WORDS + 2]) : 0u;
    uint32_t top_right = 0u;
    if (g_pmss_ring[0][1])
        top_right = tops > 1u ? pmss_ring_buffer(ctx, g_pmss_ring[0][1], reqs[top[1] * PMSS_REQ_WORDS + 2]) : top_left;
    const uint32_t bottom = bot >= 0 && g_pmss_ring[1][0] ? pmss_ring_buffer(ctx, g_pmss_ring[1][0], reqs[bot * PMSS_REQ_WORDS + 2]) : 0u;
    if (!top_left || (g_pmss_ring[0][1] && !top_right)) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0011E6F8));
        return;
    }

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, PMSS_G_NNGX + 0x18u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x0011E6F8u, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x0011E6F8u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0011E6F8u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * PMSS_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < PMSS_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * PMSS_REQ_WORDS + w) * 4u, reqs[i * PMSS_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, PMSS_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, PMSS_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, PMSS_G_NNGX + 0x12u, 0u);

        g_pmss_reenter = 1u;
        int ok = pmss_call_arm(ctx, PMSS_RUN);      /* nngxRunCmdlist */
        if (ok) ok = pmss_call_arm(ctx, PMSS_WAIT); /* nngxWaitCmdlistDone */
        g_pmss_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0011E6F8u, 0xF0u);
        if (!ok) return;

        /* the pictures made shown: the top screen's at every image, the bottom screen's at the last */
        if (!pmss_show(ctx, 0u, top_left, top_right)) return;
        if (is_last && bottom && !pmss_show(ctx, 1u, bottom, 0u)) return;

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x0011E6F8u, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x0011E6F8u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (waited for at the next step's draw, done already) */
    ctx->r[4] = fw;
    RETURN_TO(saved_lr);
}
