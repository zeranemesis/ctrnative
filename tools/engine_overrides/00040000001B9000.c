#include "overrides.h"

/*
 * Mario & Luigi: Superstar Saga + Bowser's Minions (EUR, 00040000001B9000) - engine mode: the step's list replayed
 *
 * AlphaDream's 2017 engine, not Dream Team's: 60 steps a second (a new picture at every refresh, field, battle and
 * menus alike), drawn by a render thread of its own, f_00140448(renderer): a list made by the game's thread is taken
 * from the renderer's queue (+0x17C, the one shown +0x184), run by f_002F1F34(list, 1) at 0x001406F4 (it closes the
 * list, f_002F16CC, flushes the command buffer and runs it, nngxRunCmdlist 0x002F165C(cl = list + 8), not waited
 * for), waited for at 0x00140CBC (nngxWaitCmdlistDone, 0x002F1838) and shown by f_002F1D78(display manager
 * 0x004B4058): the back buffer of each screen ((~manager+0xB8) & 1, entries of 28 bytes at manager +0x70) handed to
 * the display by 0x001118F8 (nngx's swap by address: the GSP framebuffer slot of each screen, nngx +0x14C/+0x150,
 * turned), then the buffers turned (f_002F1D64, manager +0xB8). nngx's state: 0x004B8090.
 * Here, at that run (nngxRunCmdlist called by f_002F1F34 called at 0x001406F4), the list is run K times, one image per
 * refresh of the display, each with its moving matrices placed at its time by the host, waited for, its pictures
 * shown by f_002F1D78 (the manager's and nngx's swap state put back after: the renderer's own show later shows the
 * same buffers) and handed to the host's queue. The step's last image is the game's own list.
 * The list (28-byte requests at cl+0x18, count cl+0x20): fill, top commands, top transfer (out 256x416), fill, bottom
 * commands, bottom transfer (out 256x320), as Dream Team's.
 */

enum {
    MLSS_G_NNGX = 0x004B8090u, MLSS_RUN = 0x002F165Cu, MLSS_WAIT = 0x002F1838u, MLSS_SHOW = 0x002F1D78u,
    MLSS_MGR = 0x004B4058u, MLSS_SENTINEL = 0x002F1660u, MLSS_RENDER_RUN_LR = 0x001406F8u
};

static uint32_t g_mlss_reenter = 0u;
static uint32_t g_mlss_from_render = 0u; /* f_002F1F34 called by the renderer's step, under way */

static inline int mlss_call_arm(Context *ctx, uint32_t entry) {
    ctx->r[14] = MLSS_SENTINEL;
    ctx->thumb = entry & 1u;
    ctx->r[15] = entry & (ctx->thumb ? ~1u : ~3u);
    for (;;) {
        ctx->exit = 0;
        ctx->budget = 65536;
        recomp_call(ctx);
        if (ctx->exit == EXIT_BUDGET) {
            ctx->exit = 0;
            ctx->host->svc(ctx, 0xFFu);
            if (ctx->exit) return 0;
            continue;
        }
        if (ctx->r[15] == MLSS_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            return 1;
        }
        /* the translated code came back for the host to carry on from r15 (calls nested too deep): carried on here */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) continue;
        if (ctx->exit) return 0;
    }
}

/* f_002F1F34(list, flush): the renderer's run noted */
RECOMP_OVERRIDE(0x002F1F34) {
    const uint32_t was = g_mlss_from_render;
    g_mlss_from_render = ctx->r[14] == MLSS_RENDER_RUN_LR;
    CALL(RECOMP_ORIGINAL(0x002F1F34));
    g_mlss_from_render = was;
}

/* nngxRunCmdlist(cl) */
RECOMP_OVERRIDE(0x002F165C) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_mlss_reenter || !g_mlss_from_render || saved_lr != 0x002F1F78u) {
        CALL(RECOMP_ORIGINAL(0x002F165C));
        return;
    }
    const uint32_t cl = ctx->r[0];
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x002F165Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t saved_20 = cl ? mem_read32(ctx, cl + 0x20u) : 0u;
    const uint32_t saved_24 = cl ? mem_read32(ctx, cl + 0x24u) : 0u;
    const uint32_t saved_28 = cl ? mem_read32(ctx, cl + 0x28u) : 0u;
    enum { MLSS_REQS = 64, MLSS_REQ_WORDS = 7 };
    const uint32_t req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;
    if (!enabled || !cl || !req_arr || mem_read8(ctx, MLSS_G_NNGX + 0x11u) || saved_20 > MLSS_REQS || saved_24 ||
        saved_28 || !saved_20) {
        ctx->r[0] = cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x002F165C));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in Dream Team: the bottom screen's after the top screen's last transfer at every image but the
     * step's last (60 pictures a second there, the host shows the last bottom picture made), the right eye's at every
     * image while the 3D slider is at 0. Nothing is left out when the list is not laid out so. */
    uint32_t reqs[MLSS_REQS * MLSS_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * MLSS_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * MLSS_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * MLSS_REQ_WORDS + 2] != reqs[top[1] * MLSS_REQ_WORDS + 2] &&
                reqs[top[0] * MLSS_REQ_WORDS + 4] == reqs[top[1] * MLSS_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }

    const uint32_t saved_2c = mem_read32(ctx, cl + 0x2Cu);
    const uint32_t saved_30 = mem_read32(ctx, cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MLSS_G_NNGX + 0x18u);
    uint32_t mgr[0x30u / 4u]; /* the manager's buffer index and shown entries (+0xB8..+0xE8), put back after */
    for (uint32_t w = 0; w < 0x30u / 4u; ++w) mgr[w] = mem_read32(ctx, MLSS_MGR + 0xB8u + w * 4u);
    uint32_t slot[2]; /* nngx's framebuffer slot of each screen, put back after */
    for (uint32_t w = 0; w < 2u; ++w) slot[w] = mem_read32(ctx, MLSS_G_NNGX + 0x14Cu + w * 4u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x002F165Cu, 0xF0u);
    }

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x002F165Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x002F165Cu, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MLSS_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < MLSS_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MLSS_REQ_WORDS + w) * 4u, reqs[i * MLSS_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cl + 0x20u, n);
        mem_write32(ctx, cl + 0x24u, saved_24);
        mem_write32(ctx, cl + 0x28u, saved_28);
        mem_write32(ctx, cl + 0x2Cu, saved_2c);
        mem_write32(ctx, cl + 0x30u, saved_30);
        mem_write32(ctx, cl + 0x34u, saved_34);
        mem_write8(ctx, MLSS_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MLSS_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MLSS_G_NNGX + 0x12u, 0u);

        g_mlss_reenter = 1u;
        ctx->r[0] = cl;
        int ok = mlss_call_arm(ctx, MLSS_RUN);        /* nngxRunCmdlist */
        if (ok) ok = mlss_call_arm(ctx, MLSS_WAIT);   /* nngxWaitCmdlistDone */
        g_mlss_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x002F165Cu, 0xF0u);
        if (!ok) return;

        /* the pictures made shown (f_002F1D78), the manager's and nngx's swap state put back (the renderer's own show
         * after the step shows the same buffers) */
        ctx->r[0] = MLSS_MGR;
        ctx->r[1] = 0u;
        ctx->r[2] = 1u;
        if (!mlss_call_arm(ctx, MLSS_SHOW)) return;
        for (uint32_t w = 0; w < 0x30u / 4u; ++w) mem_write32(ctx, MLSS_MGR + 0xB8u + w * 4u, mgr[w]);
        for (uint32_t w = 0; w < 2u; ++w) mem_write32(ctx, MLSS_G_NNGX + 0x14Cu + w * 4u, slot[w]);

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x002F165Cu, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x002F165Cu, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the renderer's wait right after returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}
