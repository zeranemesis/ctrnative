#include "overrides.h"

/*
 * Super Mario Maker for Nintendo 3DS (EUR, 00040000001A0500) - engine mode: the step's list replayed
 *
 * 60 steps a second. The main loop (f_00104190) draws a step (f_00138E60) and ends it in the render system's
 * f_00105890(rs, flags, ...): the list of the step before handed back by the display thread, its buffers turned,
 * then f_00107EB8(rs): the step's list (rs+0x244) bound and run, nngxRunCmdlist 0x0010C90C (the bound list, nngx's
 * state 0x00740700, at 0x00107F58), then handed to the display thread (f_00218BC4, queue rs+0x1FC +0x3C), which at
 * the next refresh shows its buffers (the list's +0x22: top left rs+0x10, right rs+0x80, bottom rs+0x48, entries of
 * 4 bytes, stride and format rs+0x18/+0x20 and rs+0x50/+0x58) by 0x00108BDC, nngx's swap by address (the GSP
 * framebuffer slot of each screen, nngx +0x14C/+0x150, turned).
 * Here, at that run, the list is run K times, one image per refresh of the display, each with its moving matrices
 * placed at its time by the host, waited for (nngxWaitCmdlistDone 0x00108D08), its pictures shown as the display
 * thread would (nngx's slots put back after: the thread's own show later shows the same buffers) and handed to the
 * host's queue. The step's last image is the game's own list. Same nngx library as Superstar Saga's: the list's
 * 28-byte requests at cl+0x18, count cl+0x20.
 */

enum {
    SMM_G_NNGX = 0x00740700u, SMM_RUN = 0x0010C90Cu, SMM_WAIT = 0x00108D08u, SMM_SHOW = 0x00108BDCu,
    SMM_SENTINEL = 0x0010C910u, SMM_RENDER_RUN_LR = 0x00107F5Cu
};

static uint32_t g_smm_reenter = 0u;

static inline int smm_call_arm(Context *ctx, uint32_t entry) {
    ctx->r[14] = SMM_SENTINEL;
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
        if (ctx->r[15] == SMM_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            return 1;
        }
        /* the translated code came back for the host to carry on from r15 (calls nested too deep): carried on here */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) continue;
        if (ctx->exit) return 0;
    }
}

/* 0x00108BDC(display, left, right, stride, [sp] format): one screen's picture shown */
static int smm_show(Context *ctx, uint32_t display, uint32_t left, uint32_t right, uint32_t stride, uint32_t format) {
    const uint32_t sp = ctx->r[13];
    ctx->r[13] = sp - 8u;
    mem_write32(ctx, ctx->r[13], format);
    ctx->r[0] = display, ctx->r[1] = left, ctx->r[2] = right, ctx->r[3] = stride & 0xFFFFu;
    const int ok = smm_call_arm(ctx, SMM_SHOW);
    ctx->r[13] = sp;
    return ok;
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x0010C90C) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_smm_reenter || saved_lr != SMM_RENDER_RUN_LR) {
        CALL(RECOMP_ORIGINAL(0x0010C90C));
        return;
    }
    const uint32_t rs = ctx->r[4]; /* f_00107EB8's render system */
    const uint32_t cl = mem_read32(ctx, SMM_G_NNGX + 0x9Cu);
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0010C90Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t list = rs ? mem_read32(ctx, rs + 0x244u) : 0u;
    const uint32_t saved_20 = cl ? mem_read32(ctx, cl + 0x20u) : 0u;
    const uint32_t saved_24 = cl ? mem_read32(ctx, cl + 0x24u) : 0u;
    const uint32_t saved_28 = cl ? mem_read32(ctx, cl + 0x28u) : 0u;
    enum { SMM_REQS = 64, SMM_REQ_WORDS = 7 };
    const uint32_t req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;
    /* the display thread there (rs+0x1FC), the list the render system's own (its id, the list's first word) */
    if (!enabled || !cl || !req_arr || !list || mem_read32(ctx, list) != mem_read32(ctx, cl) || !mem_read32(ctx, rs + 0x1FCu) ||
        mem_read8(ctx, SMM_G_NNGX + 0x11u) || saved_20 > SMM_REQS || saved_24 || saved_28 || !saved_20) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0010C90C));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in Superstar Saga: the bottom screen's after the top screen's last transfer at every image but
     * the step's last (60 pictures a second there, the host shows the last bottom picture made), the right eye's at
     * every image while the 3D slider is at 0. Nothing is left out when the list is not laid out so. */
    uint32_t reqs[SMM_REQS * SMM_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * SMM_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * SMM_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * SMM_REQ_WORDS + 2] != reqs[top[1] * SMM_REQ_WORDS + 2] &&
                reqs[top[0] * SMM_REQ_WORDS + 4] == reqs[top[1] * SMM_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }

    /* the pictures the display thread will show: the list's buffer index (+0x22), as f_00218BC4 reads it */
    const uint32_t idx = mem_read8(ctx, list + 0x22u);
    const uint32_t top_left = mem_read32(ctx, rs + 0x10u + idx * 4u), top_right = mem_read32(ctx, rs + 0x80u + idx * 4u);
    const uint32_t top_stride = mem_read32(ctx, rs + 0x18u), top_format = mem_read32(ctx, rs + 0x20u);
    const uint32_t bot = mem_read32(ctx, rs + 0x48u + idx * 4u);
    const uint32_t bot_stride = mem_read32(ctx, rs + 0x50u), bot_format = mem_read32(ctx, rs + 0x58u);

    const uint32_t saved_2c = mem_read32(ctx, cl + 0x2Cu);
    const uint32_t saved_30 = mem_read32(ctx, cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, SMM_G_NNGX + 0x18u);
    uint32_t slot[2]; /* nngx's framebuffer slot of each screen, put back after */
    for (uint32_t w = 0; w < 2u; ++w) slot[w] = mem_read32(ctx, SMM_G_NNGX + 0x14Cu + w * 4u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x0010C90Cu, 0xF0u);
    }

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x0010C90Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0010C90Cu, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * SMM_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < SMM_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * SMM_REQ_WORDS + w) * 4u, reqs[i * SMM_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cl + 0x20u, n);
        mem_write32(ctx, cl + 0x24u, saved_24);
        mem_write32(ctx, cl + 0x28u, saved_28);
        mem_write32(ctx, cl + 0x2Cu, saved_2c);
        mem_write32(ctx, cl + 0x30u, saved_30);
        mem_write32(ctx, cl + 0x34u, saved_34);
        mem_write8(ctx, SMM_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, SMM_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, SMM_G_NNGX + 0x12u, 0u);

        g_smm_reenter = 1u;
        int ok = smm_call_arm(ctx, SMM_RUN);        /* nngxRunCmdlist */
        if (ok) ok = smm_call_arm(ctx, SMM_WAIT);   /* nngxWaitCmdlistDone */
        g_smm_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0010C90Cu, 0xF0u);
        if (!ok) return;

        /* the pictures made shown as the display thread shows them, nngx's slots put back (the thread's own show
         * after the step shows the same buffers) */
        if (!smm_show(ctx, 0x400u, top_left, top_right, top_stride, top_format)) return;
        if (!smm_show(ctx, 0x401u, bot, 0u, bot_stride, bot_format)) return;
        for (uint32_t w = 0; w < 2u; ++w) mem_write32(ctx, SMM_G_NNGX + 0x14Cu + w * 4u, slot[w]);

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x0010C90Cu, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x0010C90Cu, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the render system's wait at the next step returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}
