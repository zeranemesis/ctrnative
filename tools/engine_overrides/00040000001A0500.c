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
 *
 * What the list carries and the host does not place: measured on M1-1 and in the editor, two lists one step apart
 * differ by the view matrices alone (13 uploads of the 3x4 view, the world's camera: tiles and sprites are in world
 * coordinates, parallax layers each have their own translation) and by the ring of two vertex buffers (their addresses
 * alternate at every step); the host left the view at the step's place in every image (scrolling frozen between two
 * steps: 0 of 39 scrolling steps in order in M1-1, 43 of 195 in the editor). Here the view is placed by this file,
 * word by word, in the list's own buffers at each image's alpha, and put back after the image (see smm_find_views).
 *
 * Why not a redraw (the 3D Land way): the draw (f_00138E60, the scene's virtual +0x4C..+0x60) writes the render system's
 * list ring (rs+0x23c) and alternates the two vertex buffers at each call, so each extra call changes the game's own
 * state (a ring slot, the vertex ring) unless all of it is saved and put back; and nothing else is left to place:
 * what moves on screen is in the list's uniforms (view matrices here, the objects' own matrices the host places).
 */

enum {
    SMM_G_NNGX = 0x00740700u, SMM_RUN = 0x0010C90Cu, SMM_WAIT = 0x00108D08u, SMM_SHOW = 0x00108BDCu,
    SMM_SENTINEL = 0x0010C910u, SMM_RENDER_RUN_LR = 0x00107F5Cu
};

static uint32_t g_smm_reenter = 0u;

static inline int smm_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = SMM_SENTINEL;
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
        if (ctx->r[15] == SMM_SENTINEL && !ctx->thumb) {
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
static inline int smm_call_arm(Context *ctx, uint32_t entry) { return smm_call_arm_inner(ctx, entry); }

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

/* The camera of the world: the view matrix (3 rows, 12 words: uniform 0x5A of the vertex shader, 0x04 of the geometry
 * shader) each draw of the list uploads. The game scrolls by it alone (the tiles and sprites are in world
 * coordinates), once a step: the replayed list kept it at the step's place in every image. It is placed here, in the
 * list's own words, at each image's time (between the step before's and this one's), put back after the image. */
enum { SMM_VIEWS = 64 };
static uint32_t g_smm_view_prev[SMM_VIEWS][12];
static uint32_t g_smm_view_prev_n = 0u;

static uint32_t smm_find_views(Context *ctx, const uint32_t *reqs, uint32_t nreq, uint32_t *at) {
    uint32_t n = 0u;
    for (uint32_t q = 0; q < nreq; ++q) {
        const uint32_t *r = reqs + q * 7u;
        if ((r[0] & 0xFFu) != 1u) continue;
        const uint32_t base = r[1], words = (r[2] & ~3u) / 4u;
        uint32_t vs = 0u, gs = 0u; /* the uniform each shader's next upload goes to (bit 31: floats of 32 bits) */
        for (uint32_t i = 0; i + 2u <= words;) {
            const uint32_t first = mem_read32(ctx, base + i * 4u), hdr = mem_read32(ctx, base + (i + 1u) * 4u);
            const uint32_t reg = hdr & 0xFFFFu, extra = (hdr >> 20) & 0xFFu;
            if (reg >= 0x300u || i + 2u + extra > words) break;
            if (reg == 0x2C0u) vs = first;
            else if (reg == 0x290u) gs = first;
            else if (extra == 11u && n < SMM_VIEWS && ((reg == 0x2C1u && vs == 0x8000005Au) || (reg == 0x291u && gs == 0x80000004u)))
                at[n++] = base + i * 4u;
            i += 2u + extra;
            i += i & 1u;
        }
    }
    return n;
}

/* the 12 words of a view as the list holds them: the first, then the 11 after the header word */
static void smm_view_read(Context *ctx, uint32_t at, uint32_t *w) {
    w[0] = mem_read32(ctx, at);
    for (uint32_t k = 1; k < 12u; ++k) w[k] = mem_read32(ctx, at + (k + 1u) * 4u);
}
static void smm_view_write(Context *ctx, uint32_t at, const uint32_t *w) {
    mem_write32(ctx, at, w[0]);
    for (uint32_t k = 1; k < 12u; ++k) mem_write32(ctx, at + (k + 1u) * 4u, w[k]);
}

/* prev + alpha * (cur - prev), word by word; 0 when they are not the same camera one step apart (a cut, a zoom) */
static int smm_view_between(const uint32_t *prev, const uint32_t *cur, float alpha, uint32_t *out) {
    for (uint32_t k = 0; k < 12u; ++k) {
        float a, b;
        __builtin_memcpy(&a, &prev[k], 4);
        __builtin_memcpy(&b, &cur[k], 4);
        const float d = b - a;
        if (!(d == d) || d > 64.0f || d < -64.0f) return 0;
        if ((k & 3u) != 0u && (d > 0.5f || d < -0.5f)) return 0; /* only the translation (word 0 of each row) moves that far */
        const float v = a + d * alpha;
        __builtin_memcpy(&out[k], &v, 4);
    }
    return 1;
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

    uint32_t view_at[SMM_VIEWS], view_cur[SMM_VIEWS][12], view_out[12];
    const uint32_t views = smm_find_views(ctx, reqs, saved_20, view_at);
    for (uint32_t v = 0; v < views; ++v) smm_view_read(ctx, view_at[v], view_cur[v]);
    const uint32_t views_known = views == g_smm_view_prev_n; /* the same draws as the step before: each with its own */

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
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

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
        float alpha;
        __builtin_memcpy(&alpha, &ctx->r[0], 4);
        uint32_t placed = 0u;
        if (alpha < 0.999f && views_known) /* as the host places its matrices: an image not at the step's end, the last one too when it falls between two steps */
            for (uint32_t v = 0; v < views; ++v)
                if (smm_view_between(g_smm_view_prev[v], view_cur[v], alpha, view_out)) smm_view_write(ctx, view_at[v], view_out), ++placed;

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
        if (placed)
            for (uint32_t v = 0; v < views; ++v) smm_view_write(ctx, view_at[v], view_cur[v]); /* the game's own words back */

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
    for (uint32_t v = 0; v < views; ++v)
        for (uint32_t k = 0; k < 12u; ++k) g_smm_view_prev[v][k] = view_cur[v][k];
    g_smm_view_prev_n = views;
    /* the list left as the last image ran it (done: the render system's wait at the next step returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}
