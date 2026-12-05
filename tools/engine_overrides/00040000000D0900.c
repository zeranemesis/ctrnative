#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Pokemon Art Academy (EUR, 0004000000D0900) - engine mode: the step's command list replayed, the added images drawn
 * before the game's own run, which stays untouched (Pokemon Rumble World's scheme, see 0004000000185A00.c).
 *
 * The engine is Super Pokemon Rumble's (nngx of the 2012 SDK): state 0x00330750 (+0x11 running, +0x9C the bound list, the
 * list's +0x18 its requests, +0x20 their count, +0x24 and +0x28 the done ones, +0x2C 0x300), nngxRunCmdlist 0x001EF298,
 * nngxWaitCmdlistDone 0x001EF1FC. One screen per call of the draw function (f_001119F0 for one class, f_00295120 for the
 * other): the screen's scene is drawn into a list, then run (nngxRunCmdlist at 0x00111A88 / 0x002951BC) and waited for at
 * once (0x00111A8C / 0x002951C0). A step makes the bottom screen's list and the top's, each one transfer (the top's out
 * dimensions 400 wide, the bottom's 320).
 *
 * At the top list's run the added images are drawn first, each from the list's requests handed to the host one by one
 * (native 80), its moving matrices placed at its time by the host; each picture its transfer made is shown through the
 * host's queue (native 54, r0 7). Then the game's own run, as with the engine mode off. Its picture is shown when the
 * game's wait for it returns. The bottom screen's lists are the game's own and unchanged: it stays at the game's rate.
 *
 * shortcut: the transfer's flags are this game's (its word 8 only is known, anything else: no added image that step).
 */

enum { RW_G_NNGX = 0x00330750u, RW_REQS = 64, RW_REQ_WORDS = 7 };

static uint32_t g_rw_shown = 1u; /* the step's own picture shown (at the wait for its run) */

/* a request of the list as the GPU queue's own (id, its 7 words); 0: not one of the known ones */
static int rw_job(const uint32_t *r, uint32_t *j) {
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
        if (r[5] != 8u) return 0;
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = 0x1000u;
        return 1;
    }
    return 0;
}


/*
 * The game's layout engine draws each pane as a quad whose four corners (x, y on the screen, in pixels) it sends as 7 vec4
 * (28 words: three vec4 of colour and texture data, then the four corners) in the command buffer, at the register block 0x2C1
 * after the config 0x80000008 (float32, from c8). The host knows no such block as a matrix, so the added images would repeat
 * the step's picture: here the corners that moved since the step before are placed at the image's time, in the list's own
 * command buffers, and put back for the game's own run.
 * shortcut: a block is the same pane as the step before's when it is within AA_SEARCH places of its rank (as the last pair's
 * offset shifts it) and has the same words but its corners, which moved less than AA_MAX_MOVE pixels (a larger move: a cut, shown as it is, not slid across).
 */
enum { AA_MAXB = 2048, AA_MAX_MOVE = 96, AA_SEARCH = 6 };
typedef struct { uint32_t addr0, addr_rest; uint32_t w[28]; } AaBlock;
static AaBlock g_aa_prev[AA_MAXB], g_aa_cur[AA_MAXB];
static uint32_t g_aa_nprev = 0u, g_aa_have = 0u;

static float aa_f(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
static uint32_t aa_u(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }

/* the list's panes' blocks, in order; 0 when there are too many */
static uint32_t aa_collect(Context *ctx, uint32_t arr, uint32_t n, AaBlock *out) {
    uint32_t nb = 0u, cfg = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        if ((mem_read32(ctx, arr + i * 28u) & 0xFFu) != 1u) continue;
        const uint32_t base = mem_read32(ctx, arr + i * 28u + 4u), sz = mem_read32(ctx, arr + i * 28u + 8u);
        for (uint32_t o = 0; o + 8u <= sz;) {
            const uint32_t first = mem_read32(ctx, base + o), hdr = mem_read32(ctx, base + o + 4u);
            const uint32_t reg = hdr & 0xFFFFu, extra = (hdr >> 20) & 0xFFu;
            if (reg == 0x2C0u) cfg = first;
            else if (reg == 0x2C1u && extra == 27u && cfg == 0x80000008u) {
                if (nb >= AA_MAXB) return 0u;
                out[nb].addr0 = base + o, out[nb].addr_rest = base + o + 8u, out[nb].w[0] = first;
                for (uint32_t w = 1; w < 28u; ++w) out[nb].w[w] = mem_read32(ctx, base + o + 8u + (w - 1u) * 4u);
                ++nb;
            }
            o += ((2u + extra + 1u) & ~1u) * 4u;
        }
    }
    return nb;
}

/* told to the GPU's side (FlushDataCache, native 80 job 0x108, a physical address) that the processor wrote the block */
static void aa_flush(Context *ctx, const AaBlock *b, uint32_t scratch) {
    for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, 0u);
    mem_write32(ctx, scratch, 0x108u), mem_write32(ctx, scratch + 4u, b->addr0 + 0x0C000000u), mem_write32(ctx, scratch + 8u, 8u + 27u * 4u);
    ctx->r[0] = scratch;
    ctx->r[12] = 80u;
    SVC(0x001EF298u, 0xF0u);
}

static void aa_put(Context *ctx, const AaBlock *b, uint32_t w, uint32_t v) {
    mem_write32(ctx, w ? b->addr_rest + (w - 1u) * 4u : b->addr0, v);
}

/* nngxRunCmdlist(): at the step's own start of its list, the added images, then the game's own run */
RECOMP_OVERRIDE(0x001EF298) {
    const uint32_t saved_lr = ctx->r[14];
    if (getenv("AA_PASS")) { CALL(RECOMP_ORIGINAL(0x001EF298)); return; }
    const int primer = saved_lr == 0x00111AC4u || saved_lr == 0x002951F8u;
    if (saved_lr != 0x00111A8Cu && saved_lr != 0x002951C0u && !primer) {
        CALL(RECOMP_ORIGINAL(0x001EF298));
        return;
    }
    const uint32_t r0_in = ctx->r[0], r1_in = ctx->r[1], r2_in = ctx->r[2], r3_in = ctx->r[3];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x001EF298u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (primer) {
        /* the game binds the next step's list and "runs" it empty (0x00111AC0), so that nngx's list split starts each request
         * as it is made, while the step is still drawn. With the engine mode on that run is left out: the list runs whole
         * at the step's end (below), after the added images, which need the list complete. */
        ctx->r[0] = r0_in, ctx->r[1] = r1_in, ctx->r[2] = r2_in, ctx->r[3] = r3_in;
        if (enabled) {
            mem_write8(ctx, RW_G_NNGX + 0x12u, 0u); /* not primed: the list split does not start the requests */
            RETURN_TO(saved_lr);
        }
        CALL(RECOMP_ORIGINAL(0x001EF298));
        return;
    }

    const uint32_t list = mem_read32(ctx, RW_G_NNGX + 0x9Cu);
    const uint32_t n = list ? mem_read32(ctx, list + 0x20u) : 0u, arr = list ? mem_read32(ctx, list + 0x18u) : 0u;
    if (getenv("RW_SONDE")) fprintf(stderr, "[S] kick lr=%x en=%u list=%x n=%u run=%u d24=%d d28=%d sh=%u%c", saved_lr, enabled, list, n, mem_read8(ctx, RW_G_NNGX + 0x11u), (int)mem_read32(ctx, list + 0x24u), (int)mem_read32(ctx, list + 0x28u), g_rw_shown, 10);
    if (!enabled || !list || !arr || n > RW_REQS || mem_read8(ctx, RW_G_NNGX + 0x11u) ||
        mem_read32(ctx, list + 0x2Cu) != 0x300u || (int32_t)mem_read32(ctx, list + 0x24u) >= (int32_t)n ||
        (int32_t)mem_read32(ctx, list + 0x28u) >= (int32_t)n || !g_rw_shown) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x001EF298));
        return;
    }

    /* the jobs of an added image: the whole list but the bottom screen's transfer */
    static uint32_t jobs[RW_REQS][8];
    uint32_t nj = 0u, tops = 0u, ok = 1u;
    for (uint32_t i = 0; i < n && ok; ++i) {
        uint32_t r[RW_REQ_WORDS];
        for (uint32_t w = 0; w < RW_REQ_WORDS; ++w) r[w] = mem_read32(ctx, arr + (i * RW_REQ_WORDS + w) * 4u);
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) continue; /* the bottom screen's */
        if (!rw_job(r, jobs[nj])) ok = 0u;
        ++nj;
        tops += top;
    }
    if (!tops) { /* the bottom screen's list: the game's own run */
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x001EF298));
        return;
    }
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];

    ctx->r[12] = 75u; /* the bottom screen: the last picture made */
    SVC(0x001EF298u, 0xF0u);
    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x001EF298u, 0xF0u);
    const uint32_t count = ok && tops ? (ctx->r[0] ? ctx->r[0] : 1u) : 1u;

    const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
    /* the panes that moved since the step before */
    const uint32_t ncur = aa_collect(ctx, arr, n, g_aa_cur);
    static uint8_t moving[AA_MAXB];
    uint32_t nmoving = 0u;
    for (uint32_t i = 0; i < ncur; ++i) moving[i] = 0u;
    /* each pane with the step before's one of the same words but its corners: in order, within AA_SEARCH places of the last
     * one matched (a pane coming or going shifts the ranks) */
    static int32_t part[AA_MAXB];
    if (g_aa_have && ncur && !getenv("AA_NOMOVE")) {
        uint32_t from = 0u;
        int32_t off = 0; /* the last match's place less its rank */
        for (uint32_t i = 0; i < ncur; ++i) {
            part[i] = -1;
            const AaBlock *b = &g_aa_cur[i];
            for (int32_t k = 0; k < 2 * AA_SEARCH + 1; ++k) { /* around the place its rank and the offset give: 0, +1, -1, +2... */
                const int32_t at = (int32_t)i + off + ((k & 1) ? (k + 1) / 2 : -(k / 2));
                if (at < (int32_t)from || at >= (int32_t)g_aa_nprev) continue;
                const uint32_t j = (uint32_t)at;
                const AaBlock *a = &g_aa_prev[j];
                int same = 1, moved = 0, near = 1;
                for (uint32_t w = 0; w < 28u && same; ++w) {
                    const int corner_xy = w >= 12u && (w & 3u) >= 2u; /* y then x of each corner */
                    if (!corner_xy) same = a->w[w] == b->w[w];
                    else if (a->w[w] != b->w[w]) {
                        moved = 1;
                        const float d = aa_f(a->w[w]) - aa_f(b->w[w]);
                        if (!(d > -AA_MAX_MOVE && d < AA_MAX_MOVE)) near = 0;
                    }
                }
                if (!same || !near) continue;
                part[i] = (int32_t)j, from = j + 1u, off = (int32_t)j - (int32_t)i;
                if (moved) moving[i] = 1u, ++nmoving;
                if (getenv("AA_SONDE") && moved) fprintf(stderr, "[M] blk %u y0 %g->%g x0 %g->%g%c", i, aa_f(a->w[14]), aa_f(b->w[14]), aa_f(a->w[15]), aa_f(b->w[15]), 10);
                break;
            }
        }
    }
    if (getenv("AA_SONDE")) fprintf(stderr, "[A] ncur=%u nprev=%u have=%u nmoving=%u count=%u n=%u%c", ncur, g_aa_nprev, g_aa_have, nmoving, count, n, 10);
    for (uint32_t sub = 0; sub + 1u < count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x001EF298u, 0xF0u);
        if (nmoving) {
            float alpha = aa_f(ctx->r[0]);
            if (!(alpha >= 0.0f && alpha <= 1.0f)) alpha = (float)(sub + 1u) / (float)count;
            for (uint32_t i = 0; i < ncur; ++i) {
                if (!moving[i]) continue;
                for (uint32_t w = 12; w < 28u; ++w)
                    if ((w & 3u) >= 2u && g_aa_prev[part[i]].w[w] != g_aa_cur[i].w[w])
                        aa_put(ctx, &g_aa_cur[i], w, aa_u(aa_f(g_aa_prev[part[i]].w[w]) + (aa_f(g_aa_cur[i].w[w]) - aa_f(g_aa_prev[part[i]].w[w])) * alpha));
                if (getenv("AA_TEST")) for (uint32_t w = 15; w < 28u; w += 4u) aa_put(ctx, &g_aa_cur[i], w, aa_u(aa_f(g_aa_cur[i].w[w]) + 40.0f));
                aa_flush(ctx, &g_aa_cur[i], scratch);
            }
        }
        for (uint32_t k = 0; k < nj && !getenv("AA_NOJOBS"); ++k) {
            for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, jobs[k][w]);
            ctx->r[0] = scratch;
            ctx->r[12] = 80u;
            SVC(0x001EF298u, 0xF0u);
            if (getenv("AA_SONDE")) fprintf(stderr, "[J] sub %u job %u id %x taken %u%c", sub, k, jobs[k][0], ctx->r[12], 10);
        }
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x001EF298u, 0xF0u);
        ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x001EF298u, 0xF0u);
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x001EF298u, 0xF0u);
        if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
    }
    for (uint32_t i = 0; i < ncur && nmoving; ++i) /* the step's own values back, for the game's own run */
        if (moving[i]) for (uint32_t w = 12; w < 28u; ++w) aa_put(ctx, &g_aa_cur[i], w, g_aa_cur[i].w[w]);
    memcpy(g_aa_prev, g_aa_cur, ncur * sizeof(AaBlock)), g_aa_nprev = ncur, g_aa_have = ncur ? 1u : 0u;
    ctx->r[0] = count - 1u; /* the step's own image: the game's run */
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x001EF298u, 0xF0u);
    g_rw_shown = 0u;

    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
    ctx->r[14] = saved_lr;
    CALL(RECOMP_ORIGINAL(0x001EF298));
}

/* nngxWaitCmdlistDone(): the game waits for the step's list at the next step (return 0x00129328): its picture is made,
 * shown now */
RECOMP_OVERRIDE(0x001EF1FC) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x001EF1FC));
    if ((saved_lr == 0x00111A90u || saved_lr == 0x002951C4u) && !g_rw_shown) {
        g_rw_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x001EF1FCu, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x001EF1FCu, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}
