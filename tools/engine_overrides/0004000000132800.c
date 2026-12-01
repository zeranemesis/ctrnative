#include "overrides.h"

/*
 * Mario & Luigi: Paper Jam Bros. (EUR, 0004000000132800) - engine mode: the step's command list replayed
 *
 * AlphaDream's newer loop, 30 steps a second, one function for every scene (f_001B6C54, the renderer): at the step's
 * start the list made the step before (a queue of list objects at this+0x17C; this+0x184 the one running) is run
 * by f_001014B4(list, 1) at 0x001B6F00 (the list ended, then nngx's run 0x0010DB00(list+8) at 0x001014F4), the step's
 * own list made meanwhile, then the running one waited for (0x0010DB60 -> nngxWaitCmdlistDone 0x0010DBC8, at
 * 0x001B7484) and shown by f_00105248(display 0x007C406C, 0) at 0x001B7700 (the pictures' buffers given to the
 * display, from the display's index +0xB8) and f_00105318 (that index turned). Title, menus, the field and the
 * cut scenes all go through there.
 * Here, at that run only (f_001014B4 called from 0x001B6F00, then nngx's run from 0x001014F4), the list is run K
 * times at once, one image per refresh of the display, each with its moving matrices placed at its time by the
 * host, waited for, shown by f_00105248 (the display's fields put back after: the game's own show at the step's end
 * shows the same buffers) and handed to the host's queue. The step's last image is the game's own list.
 * nngx (the same code as Dream Team's): its state 0x007C63C0.
 */

enum {
    MLPJ_G_NNGX = 0x007C63C0u, MLPJ_RUN = 0x0010DB00u, MLPJ_SENTINEL = 0x0010DB04u, MLPJ_WAIT = 0x0010DBC8u,
    MLPJ_SHOW = 0x00105248u, MLPJ_DISPLAY = 0x007C406Cu
};

static uint32_t g_mlpj_reenter = 0u;
static uint32_t g_mlpj_step_run = 0u; /* f_001014B4 called by the renderer's step: its nngx run is the step's list */

static inline int mlpj_call_arm(Context *ctx, uint32_t entry) {
    ctx->r[14] = MLPJ_SENTINEL;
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
        if (ctx->r[15] == MLPJ_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            return 1;
        }
        /* the translated code came back for the host to carry on from r15 (calls nested too deep): carried on here */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) continue;
        if (ctx->exit) return 0;
    }
}

/* f_001014B4(list, run): the renderer's step (from 0x001B6F00) marked for the nngx run it makes */
RECOMP_OVERRIDE(0x001014B4) {
    if (ctx->r[14] != 0x001B6F04u) {
        CALL(RECOMP_ORIGINAL(0x001014B4));
        return;
    }
    g_mlpj_step_run = 1u;
    CALL(RECOMP_ORIGINAL(0x001014B4));
    g_mlpj_step_run = 0u;
}

/* nngx's run(cmdlist) */
RECOMP_OVERRIDE(0x0010DB00) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_mlpj_reenter || !g_mlpj_step_run || saved_lr != 0x001014F8u) {
        CALL(RECOMP_ORIGINAL(0x0010DB00));
        return;
    }
    g_mlpj_step_run = 0u;
    const uint32_t cl = ctx->r[0];
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0010DB00u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t saved_20 = cl ? mem_read32(ctx, cl + 0x20u) : 0u;
    const uint32_t saved_24 = cl ? mem_read32(ctx, cl + 0x24u) : 0u;
    const uint32_t saved_28 = cl ? mem_read32(ctx, cl + 0x28u) : 0u;
    enum { MLPJ_REQS = 64, MLPJ_REQ_WORDS = 7 };
    const uint32_t req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;
    if (!enabled || !cl || !req_arr || mem_read8(ctx, MLPJ_G_NNGX + 0x11u) || saved_20 > MLPJ_REQS || saved_24 ||
        saved_28 || !saved_20) {
        ctx->r[0] = cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0010DB00));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in Dream Team: the bottom screen's after the top screen's last transfer at every image but the
     * step's last (60 pictures a second at most there, the host shows the last bottom picture made), the right eye's
     * at every image while the 3D slider is at 0. Nothing is left out when the list is not laid out so. */
    uint32_t reqs[MLPJ_REQS * MLPJ_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * MLPJ_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * MLPJ_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) &&
                reqs[top[0] * MLPJ_REQ_WORDS + 2] != reqs[top[1] * MLPJ_REQ_WORDS + 2] &&
                reqs[top[0] * MLPJ_REQ_WORDS + 4] == reqs[top[1] * MLPJ_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }

    const uint32_t saved_30 = mem_read32(ctx, cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MLPJ_G_NNGX + 0x18u);
    uint32_t disp[0x48u / 4u]; /* the display's index and its pictures' fields (+0xB8..+0xFF), put back after */
    for (uint32_t w = 0; w < 0x48u / 4u; ++w) disp[w] = mem_read32(ctx, MLPJ_DISPLAY + 0xB8u + w * 4u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x0010DB00u, 0xF0u);
    }

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x0010DB00u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0010DB00u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MLPJ_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < MLPJ_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MLPJ_REQ_WORDS + w) * 4u, reqs[i * MLPJ_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cl + 0x20u, n);
        mem_write32(ctx, cl + 0x24u, saved_24);
        mem_write32(ctx, cl + 0x28u, saved_28);
        mem_write32(ctx, cl + 0x30u, saved_30);
        mem_write32(ctx, cl + 0x34u, saved_34);
        mem_write8(ctx, MLPJ_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MLPJ_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MLPJ_G_NNGX + 0x12u, 0u);

        g_mlpj_reenter = 1u;
        ctx->r[0] = cl;
        int ok = mlpj_call_arm(ctx, MLPJ_RUN);       /* nngx's run */
        if (ok) ok = mlpj_call_arm(ctx, MLPJ_WAIT);  /* nngxWaitCmdlistDone */
        g_mlpj_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0010DB00u, 0xF0u);
        if (!ok) return;

        /* the pictures made shown as the game's step end does (f_00105248, without turning the index), the display's
         * fields put back (the game's own show at the step's end shows the same buffers) */
        ctx->r[0] = MLPJ_DISPLAY;
        ctx->r[1] = 0u;
        if (!mlpj_call_arm(ctx, MLPJ_SHOW)) return;
        for (uint32_t w = 0; w < 0x48u / 4u; ++w) mem_write32(ctx, MLPJ_DISPLAY + 0xB8u + w * 4u, disp[w]);

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x0010DB00u, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x0010DB00u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the game's wait at the step's end returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}
