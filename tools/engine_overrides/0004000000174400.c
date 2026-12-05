#include "overrides.h"

/*
 * Pokemon Super Mystery Dungeon (EUR, 0004000000174400) - engine mode: the step's command list replayed, the added
 * images drawn before the game's own run, which stays untouched (Puzzle & Dragons Z's scheme, 0004000000137800.c).
 *
 * Spike Chunsoft's loop ends each step (30 a second: two refreshes waited a step) in f_00665ECC(display, mask 7, 7):
 * the previous list waited for (nngxWaitCmdlistDone 0x0024E154) and stopped (0x0024E0FC), at least 17 ms since the
 * last step, its pictures shown by f_00665220(display, mask) (nngxSwapBuffersByAddress 0x00790C3C of the buffers
 * before the display's indexes +0x2C top, +0x50 bottom, +0x74 right eye, then those indexes turned), the refreshes
 * waited (0x00792458), then the step's list run (nngxRunCmdlist 0x00790248, called at 0x00666174), not waited for.
 * nngx (the same code as Mario Tennis Open's): its state 0x00AC9FE0 (+0x11 running, +0x9C the bound list, the list's
 * +0x18 its requests of 28 bytes, +0x20 their count, +0x24 issued, +0x28 done).
 *
 * Here, at that run (lr 0x00666178), the added images are drawn first, each from the list's requests handed to the
 * host one by one (native 80: run at once, none of their interrupts given to the game, as the console never drew
 * them), its moving matrices placed at its time by the host; each picture its transfer made is shown through the
 * host's queue (native 54, r0 7). Then the game's own run, as with the engine mode off: the game sees the same
 * requests, interrupts and times. Its picture is shown when the game has waited for it, at the next step.
 * Before (the list run K times through nested calls of nngxRunCmdlist and of the wait, shown by f_00665220): the
 * bottom screen a step late and the top's animations apart from the engine mode off.
 * shortcut: In an added image every request but the bottom screen's transfer runs (the last bottom picture made is
 * shown, native 75; the right eye's transfer the host leaves out with the 3D slider down).
 */

enum { PMD_G_NNGX = 0x00AC9FE0u, PMD_RUN_LR = 0x00666178u, PMD_STEP_END = 0x00665ECCu, PMD_REQS = 64, PMD_REQ_WORDS = 7 };

/* the GX flags of a transfer request, as nngx's list processor makes them from its word r[5] and the two dimensions
 * (Puzzle & Dragons Z's f_001A9E7C) */
static uint32_t pmd_flags(const uint32_t *r) {
    const uint32_t w = r[5], in = r[3], out = r[4];
    uint32_t f = (w >> 6) & 1u;
    if ((out & 0xFFFFu) < (in & 0xFFFFu) || (out >> 16) < (in >> 16)) f |= 4u; else f &= ~4u;
    f = (f & ~0x700u) | ((w << 8) & 0x700u);
    f = (f & ~0x7000u) | ((w << 9) & 0x7000u);
    f = (f & ~0x3000000u) | ((w << 17) & 0x3000000u);
    f = (f & ~0x10000u) | ((w << 7) & 0x10000u);
    f = (f & ~2u) | ((w >> 9) & 2u);
    f = (f & ~0x20u) | ((w >> 6) & 0x20u);
    return f;
}

static uint32_t g_pmd_shown = 1u; /* the step's own picture shown (at the wait for its run) */

/* a request of the list as the GPU queue's own (id, its 7 words); 0: not one of the known ones */
static int pmd_job(const uint32_t *r, uint32_t *j) {
    for (uint32_t w = 0; w < 8u; ++w) j[w] = 0u;
    switch (r[0] & 0xFFu) {
    case 1u:
        j[0] = 0x01u, j[1] = r[1], j[2] = r[2];
        return 1;
    case 2u:
        j[0] = 0x02u;
        j[1] = r[1], j[2] = r[2], j[3] = r[1] ? r[1] + (r[3] & 0x7FFFFFu) : 0u;
        j[4] = r[4], j[5] = r[5], j[6] = r[4] ? r[4] + (r[6] & 0x7FFFFFu) : 0u;
        j[7] = (r[1] ? 1u | (r[3] >> 23) << 8 : 0u) | (r[4] ? 1u | (r[6] >> 23) << 8 : 0u) << 16;
        return 1;
    case 3u:
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = pmd_flags(r);
        return 1;
    }
    return 0;
}

/* nngxRunCmdlist(): at the step's run of its list, the added images, then the game's own run */
RECOMP_OVERRIDE(0x00790248) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr != PMD_RUN_LR) {
        CALL(RECOMP_ORIGINAL(0x00790248));
        return;
    }
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00790248u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t list = mem_read32(ctx, PMD_G_NNGX + 0x9Cu);
    const uint32_t n = list ? mem_read32(ctx, list + 0x20u) : 0u, arr = list ? mem_read32(ctx, list + 0x18u) : 0u;
    static uint32_t jobs[PMD_REQS][8];
    uint32_t nj = 0u, tops = 0u, ok = enabled && list && arr && n <= PMD_REQS && !mem_read8(ctx, PMD_G_NNGX + 0x11u) &&
                                     !mem_read32(ctx, list + 0x24u) && !mem_read32(ctx, list + 0x28u) && g_pmd_shown;
    for (uint32_t i = 0; i < n && ok; ++i) { /* the jobs of an added image: the whole list but the bottom screen's transfer */
        uint32_t r[PMD_REQ_WORDS];
        for (uint32_t w = 0; w < PMD_REQ_WORDS; ++w) r[w] = mem_read32(ctx, arr + (i * PMD_REQ_WORDS + w) * 4u);
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) continue; /* the bottom screen's */
        if (!pmd_job(r, jobs[nj])) ok = 0u;
        ++nj;
        tops += top;
    }
    if (!ok || !tops) { /* no picture of the top screen in this list: not a step's */
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00790248));
        return;
    }

    ctx->r[12] = 75u; /* the bottom screen: the last picture made */
    SVC(0x00790248u, 0xF0u);
    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x00790248u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;

    const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
    for (uint32_t sub = 0; sub + 1u < count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x00790248u, 0xF0u);
        for (uint32_t k = 0; k < nj; ++k) {
            for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, jobs[k][w]);
            ctx->r[0] = scratch;
            ctx->r[12] = 80u;
            SVC(0x00790248u, 0xF0u);
        }
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00790248u, 0xF0u);
        ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x00790248u, 0xF0u);
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x00790248u, 0xF0u);
        if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
    }
    ctx->r[0] = count - 1u; /* the step's own image: the game's run */
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x00790248u, 0xF0u);
    g_pmd_shown = 0u;

    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[14] = saved_lr;
    CALL(RECOMP_ORIGINAL(0x00790248));
}

/* nngxWaitCmdlistDone(): the game waits for the step's list at the next step's end (in f_00665ECC): its picture is
 * made, shown now */
RECOMP_OVERRIDE(0x0024E154) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x0024E154));
    if (saved_lr > PMD_STEP_END && saved_lr < PMD_RUN_LR && !g_pmd_shown) {
        g_pmd_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0024E154u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0024E154u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}
