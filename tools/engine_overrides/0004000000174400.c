#include "overrides.h"

/*
 * Pokemon Super Mystery Dungeon (EUR, 0004000000174400) - engine mode: the step's command list replayed
 *
 * Spike Chunsoft's loop ends each step (30 a second: two refreshes waited a step) in f_00665ECC(display, mask 7, 7):
 * the previous list waited for (nngxWaitCmdlistDone 0x0024E154) and stopped (0x0024E0FC), at least 17 ms since the
 * last step, its pictures shown by f_00665220(display, mask) (nngxSwapBuffersByAddress 0x00790C3C of the buffers
 * before the display's indexes +0x2C top, +0x50 bottom, +0x74 right eye, then those indexes turned), the refreshes
 * waited (0x00792458), then the step's list run (nngxRunCmdlist 0x00790248, called at 0x00666174), not waited for.
 * The list run there was made while the indexes were one behind: it draws into the buffers f_00665220 shows now.
 * Here, at that run only (lr 0x00666178), the list is run K times at once, one image per refresh of the display, each
 * with its moving matrices placed at its time by the host, waited for, its pictures shown by f_00665220 (the indexes
 * put back after: the game's own call at the next step shows the same buffers) and handed to the host's queue. The
 * step's last image is the game's own list. nngx (the same code as Mario Tennis Open's): its state 0x00AC9FE0.
 */

enum { PMD_G_NNGX = 0x00AC9FE0u, PMD_RUN = 0x00790248u, PMD_SENTINEL = 0x0079024Cu };

static uint32_t g_pmd_reenter = 0u;

static inline int pmd_call_arm_inner(Context *ctx, uint32_t entry) {
    ctx->r[14] = PMD_SENTINEL;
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
        if (ctx->r[15] == PMD_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            return 1;
        }
        /* the translated code came back for the host to carry on from r15 (calls nested too deep): carried on here */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) continue;
        if (ctx->exit) return 0;
    }
}

/* the caller's budget (what the kernel charges the game's time for) kept across the nested call */
static inline int pmd_call_arm(Context *ctx, uint32_t entry) {
    const int32_t budget = ctx->budget;
    const int ok = pmd_call_arm_inner(ctx, entry);
    ctx->budget = budget;
    return ok;
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x00790248) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_pmd_reenter || saved_lr != 0x00666178u) {
        CALL(RECOMP_ORIGINAL(0x00790248));
        return;
    }
    const uint32_t display = ctx->r[4], mask = mem_read32(ctx, ctx->r[13] + 0x18u); /* f_00665ECC's this and r1 */

    /* A step is two refreshes at least, as on the console: the 17 ms the step waits by reading the clock in a loop
     * hold a refresh, which the host counts during the loop (kernel.cpp, GetSystemTick: a more urgent thread takes
     * the core there). Before that the game made 35 steps a second, 15 % fast. */

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0079024Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t cur_cl = mem_read32(ctx, PMD_G_NNGX + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    if (!enabled || !cur_cl || mem_read8(ctx, PMD_G_NNGX + 0x11u) || !display || (mask & ~7u) || !(mask & 1u) ||
        !((int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20)) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00790248));
        return;
    }

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, PMD_G_NNGX + 0x18u);

    /* Requests of the list (28 bytes each) run for nothing, left out, as Mario Tennis Open's:
     *  - the bottom screen's, after the top screen's last transfer up to its own transfer (320 wide out), at every
     *    image but the step's last: 60 pictures a second at most there. The host shows the last bottom picture made;
     *  - the right eye's, after the top screen's first transfer up to its second one, at every image while the 3D
     *    slider is at 0: that picture is never shown.
     * Nothing is left out when the list is not laid out that way. */
    enum { PMD_REQS = 64, PMD_REQ_WORDS = 7 };
    uint32_t reqs[PMD_REQS * PMD_REQ_WORDS];
    const uint32_t req_arr = mem_read32(ctx, cur_cl + 0x18u);
    uint32_t bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    if (req_arr && saved_20 <= PMD_REQS && !saved_24 && !saved_28) {
        int32_t top[2] = {-1, -1};
        uint32_t tops = 0u;
        for (uint32_t i = 0; i < saved_20 * PMD_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * PMD_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
                if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
                if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * PMD_REQ_WORDS + 2] != reqs[top[1] * PMD_REQ_WORDS + 2] &&
                    reqs[top[0] * PMD_REQ_WORDS + 4] == reqs[top[1] * PMD_REQ_WORDS + 4])
                    right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
                break;
            }
            if (tops == 2u) break; /* not the layout known */
            top[tops++] = (int32_t)i;
        }
    }
    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x0079024Cu, 0xF0u);
    }

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x0079024Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0079024Cu, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        if (bot_to) { /* the list without the requests run for nothing */
            uint32_t n = 0u;
            for (uint32_t i = 0; i < saved_20; ++i) {
                /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
                if (!is_last && i >= bot_from && i < bot_to && (reqs[i * PMD_REQ_WORDS] & 0xFFu) != 2u) continue;
                if (i >= right_from && i < right_to) continue;
                for (uint32_t w = 0; w < PMD_REQ_WORDS; ++w)
                    mem_write32(ctx, req_arr + (n * PMD_REQ_WORDS + w) * 4u, reqs[i * PMD_REQ_WORDS + w]);
                ++n;
            }
            mem_write32(ctx, cur_cl + 0x20u, n);
        } else
            mem_write32(ctx, cur_cl + 0x20u, saved_20);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, PMD_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, PMD_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, PMD_G_NNGX + 0x12u, 0u);

        g_pmd_reenter = 1u;
        int ok = pmd_call_arm(ctx, PMD_RUN);          /* nngxRunCmdlist */
        if (ok) ok = pmd_call_arm(ctx, 0x0024E154u);  /* nngxWaitCmdlistDone */
        g_pmd_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0079024Cu, 0xF0u);
        if (!ok) return;

        /* the pictures made shown (f_00665220), the display's buffer indexes put back */
        const uint32_t i2c = mem_read32(ctx, display + 0x2Cu), i50 = mem_read32(ctx, display + 0x50u),
                       i74 = mem_read32(ctx, display + 0x74u);
        ctx->r[0] = display;
        ctx->r[1] = mask;
        if (!pmd_call_arm(ctx, 0x00665220u)) return;
        mem_write32(ctx, display + 0x2Cu, i2c);
        mem_write32(ctx, display + 0x50u, i50);
        mem_write32(ctx, display + 0x74u, i74);

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x0079024Cu, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x0079024Cu, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the game's wait at the next step returns at once) */
    ctx->r[4] = display;
    RETURN_TO(saved_lr);
}
