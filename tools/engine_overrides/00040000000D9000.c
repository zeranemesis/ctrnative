#include "overrides.h"

/*
 * Mario & Luigi: Dream Team Bros. (EUR, 00040000000D9000) - engine mode: the step's command list replayed
 *
 * AlphaDream's loop, 30 steps a second (the game waits for two refreshes a step). Title, intro and the field: the
 * step's list run (nngxRunCmdlist 0x0010C868 called at 0x001F2048 by f_001F2010(fw), not waited for; fw+0x34/+0x38 the
 * two lists, fw+0x3C the one drawn), then waited for (fw's vt+0xD8, nngxWaitCmdlistDone 0x0010C984) and shown by
 * f_00485F8C(display manager 0x006EA820, flags (fw+0x3E ? 0x10 : 0) | 1): f_00485C98 turns each changed screen's buffer
 * index (manager +0x150, +0x168, +0x180; the screens changed in +0x196, moved to +0x197) and binds and swaps it
 * (0x00612DA0), then nngxWaitVSync(0x402) (0x001166E8). Battles: the list made at the step before (draws and both
 * transfers, its ring at this+0x25160) run at the step's start (0x0010C850 at 0x0052D868, lr 0x0052D86C), waited for at
 * 0x0052ED18 (a second list run at 0x0052ED48 is empty), shown by f_00485C98(manager, (x ? 1 : 0) | 0x10) at
 * 0x0052970C once the next list is made.
 * Here, at those two runs (lr 0x001F204C, 0x0052D86C), the list is run K times at once, one image per refresh of the
 * display, each with its moving matrices placed at its time by the host, waited for, its pictures shown by f_00485C98
 * (the manager's indexes and flags put back after: the game's own show later in the step shows the same buffers) and
 * handed to the host's queue. The step's last image is the game's own list. In battle the show's flags are those the
 * last battle step used (noted at 0x0052970C; none yet: the game's own run) and the screens shown those the step before
 * changed too (manager +0x197): the step's own are only known once its next list is made. nngx: its state 0x00701750.
 */

enum {
    MLDT_G_NNGX = 0x00701750u, MLDT_RUN = 0x0010C868u, MLDT_SENTINEL = 0x0010C86Cu, MLDT_WAIT = 0x0010C984u,
    MLDT_SHOW = 0x00485C98u, MLDT_MGR = 0x006EA820u
};

static uint32_t g_mldt_reenter = 0u;
static uint32_t g_mldt_battle_flags = 0u; /* the last battle show's flags | 0x100, 0 none seen */

static inline int mldt_call_arm(Context *ctx, uint32_t entry) {
    ctx->r[14] = MLDT_SENTINEL;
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
        if (ctx->r[15] == MLDT_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            return 1;
        }
        /* the translated code came back for the host to carry on from r15 (calls nested too deep): carried on here */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) continue;
        if (ctx->exit) return 0;
    }
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x0010C868) {
    const uint32_t saved_lr = ctx->r[14];
    const int field = saved_lr == 0x001F204Cu, battle = saved_lr == 0x0052D86Cu && g_mldt_battle_flags;
    if (g_mldt_reenter || !(field || battle)) {
        CALL(RECOMP_ORIGINAL(0x0010C868));
        return;
    }
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];
    /* field: f_001F2010's this (r4) says the flags; battle: those of the last battle step's show */
    const uint32_t flags = field ? (mem_read8(ctx, ctx->r[4] + 0x3Eu) ? 0x10u : 0u) | 1u : g_mldt_battle_flags & 0xFFu;

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0010C868u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t cur_cl = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    enum { MLDT_REQS = 64, MLDT_REQ_WORDS = 7 };
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    if (!enabled || !cur_cl || !req_arr || mem_read8(ctx, MLDT_G_NNGX + 0x11u) || saved_20 > MLDT_REQS ||
        saved_24 || saved_28 || !saved_20) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0010C868));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in Mario Tennis Open: the bottom screen's after the top screen's last transfer at every image
     * but the step's last (60 pictures a second at most there, the host shows the last bottom picture made), the
     * right eye's at every image while the 3D slider is at 0. Nothing is left out when the list is not laid out so. */
    uint32_t reqs[MLDT_REQS * MLDT_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * MLDT_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * MLDT_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * MLDT_REQ_WORDS + 2] != reqs[top[1] * MLDT_REQ_WORDS + 2] &&
                reqs[top[0] * MLDT_REQ_WORDS + 4] == reqs[top[1] * MLDT_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MLDT_G_NNGX + 0x18u);
    uint32_t mgr[0x58u / 4u]; /* the manager's screens (+0x14C..+0x1A4: buffers, indexes, flags), put back after */
    for (uint32_t w = 0; w < 0x58u / 4u; ++w) mgr[w] = mem_read32(ctx, MLDT_MGR + 0x14Cu + w * 4u);
    uint32_t bound[4]; /* nngx's active display and its bound display buffers, put back after */
    for (uint32_t w = 0; w < 4u; ++w) bound[w] = mem_read32(ctx, MLDT_G_NNGX + 0x124u + w * 4u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x0010C868u, 0xF0u);
    }

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x0010C868u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0010C868u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MLDT_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < MLDT_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MLDT_REQ_WORDS + w) * 4u, reqs[i * MLDT_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, MLDT_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MLDT_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MLDT_G_NNGX + 0x12u, 0u);

        g_mldt_reenter = 1u;
        int ok = mldt_call_arm(ctx, MLDT_RUN);        /* nngxRunCmdlist */
        if (ok) ok = mldt_call_arm(ctx, MLDT_WAIT);   /* nngxWaitCmdlistDone */
        g_mldt_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0010C868u, 0xF0u);
        if (!ok) return;

        /* the pictures made shown (f_00485C98, without the wait for the refresh f_00485F8C adds), the manager's
         * indexes and nngx's bindings put back (the game's own f_00485F8C after the step shows the same buffers) */
        if (battle) /* the step's screens not drawn yet: those the last step changed */
            mem_write8(ctx, MLDT_MGR + 0x196u, mem_read8(ctx, MLDT_MGR + 0x196u) | mem_read8(ctx, MLDT_MGR + 0x197u));
        ctx->r[0] = MLDT_MGR;
        ctx->r[1] = flags;
        if (!mldt_call_arm(ctx, MLDT_SHOW)) return;
        for (uint32_t w = 0; w < 0x58u / 4u; ++w) mem_write32(ctx, MLDT_MGR + 0x14Cu + w * 4u, mgr[w]);
        for (uint32_t w = 0; w < 4u; ++w) mem_write32(ctx, MLDT_G_NNGX + 0x124u + w * 4u, bound[w]);

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x0010C868u, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x0010C868u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the game's wait right after returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}

/* f_00485C98(manager, flags): a battle step's show (at 0x0052970C) noted, its flags for the next steps' replays */
RECOMP_OVERRIDE(0x00485C98) {
    if (ctx->r[14] == 0x00529710u) g_mldt_battle_flags = (ctx->r[1] & 0xFFu) | 0x100u;
    CALL(RECOMP_ORIGINAL(0x00485C98));
}
