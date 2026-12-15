#include "overrides.h"

/*
 * Puzzle & Dragons Z + Super Mario Bros. Edition (EUR, 0004000000137800) - engine mode: the game draws each image itself
 * (30 steps a second, nngx of the 2012 SDK; Pokemon Rumble World's engine, 0004000000185A00.c).
 *
 * The scene's draw f_00109940 is called once for the step's own image, at its place, then once more for each image added
 * between the step before and this one. Those write their commands after the step's in the same buffer; their requests are
 * kept and taken off the list, so the game sees its own list only. At the list's start by the frame end (the processor
 * f_001A9D60 from nngxRunCmdlist 0x00125F4C, return 0x00125FA0) the added images are run first, in order, request by
 * request (native 80: none of their interrupts given to the game) and shown through the host's queue (54, r0 7), then the
 * game's own run goes on as without the engine mode; its picture is shown once waited for (f_00122768).
 * What moves is followed by where the game reads it: matrices (21, 22, 27), vectors and colours (82), 2D panes (64, 82).
 *
 * The draw also moves the step on (animations, particles, 2D layers) and records the scene's models in a list of its own,
 * called by reference: the first are skipped when an image is drawn again, the second goes to the other step's list, free
 * then, its content kept for the run.
 *
 * nngx's state is 0x002B6F18 (+0x11 running, +0x12, +0x18, +0x9C the bound list, +0xA0 the list run; a list: +4 its
 * buffer, +8 its size, +0xC written so far, +0x14 the last split, +0x18 its requests, +0x20 their count, +0x24 issued,
 * +0x28 done, +0x2C 0x300). A request (28 bytes: kind, then its words) becomes the GPU queue's own: 1 commands -> 0x01,
 * 2 a fill -> 0x02, 3 a transfer -> 0x03 with the flags the processor makes (f_001A9E7C). Another kind: no added image.
 * shortcut: the bottom screen shows the step's own picture alone (native 75), 30 a second, as the console.
 */

enum {
    RW_G_NNGX = 0x002B6F18u, RW_GFX = 0x0027436Cu, RW_CURSOR = 0x002763CCu, RW_DRAW = 0x00109940u, RW_DRAW_LR = 0x00107348u,
    RW_KICK_LR = 0x00125FA0u, RW_RENDERED = 0x00122768u, RW_SENTINEL = 0x00125FA8u, RW_FORGET = 0x0010D0D4u, RW_REQS = 64, RW_REQ_WORDS = 7,
    RW_HEADER = 0x40
};

static uint32_t g_rw_shown = 1u; /* the step's own picture shown (at the wait for its run) */
static uint32_t g_rw_inner = 0u; /* the override's own call of the draw: the game's code runs as it is */
static uint32_t g_rw_draw = 0u;  /* the draw is under way: the values sent are the host's to place */
static int g_rw_again = 0;       /* an image of the step drawn after its own */
static uint32_t g_rw_sent = 0u;  /* what the step's own image sent to be placed: none, no image is added */
static uint32_t g_rw_gen = 0u;   /* the draw's number: the ranks below start again at each */

static inline int rw_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = RW_SENTINEL;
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
        if (ctx->r[15] == RW_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            if (gone) ctx->host->svc(ctx, 0xFEu);
            return 1;
        }
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) {
            gone = 1;
            ctx->host->svc(ctx, 0xFEu);
            continue;
        }
        if (ctx->exit) return 0;
        if (gone) ctx->host->svc(ctx, 0xFEu);
    }
}

/* the GX flags of a transfer request, as the processor (f_001A9E7C) makes them from nngx's word r[5] and the two dimensions */
static uint32_t pdz_flags(const uint32_t *r) {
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
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = pdz_flags(r);
        return 1;
    }
    return 0;
}

/* the images before the last, drawn into the list's command buffer past the step's own commands, their requests
 * kept here until the step's list starts */
enum { RW_IMAGES = 8 };
static uint32_t g_rw_kept[RW_IMAGES][RW_REQS * RW_REQ_WORDS], g_rw_kept_n[RW_IMAGES];
static uint32_t g_rw_pending = 0u, g_rw_count = 1u;

/* the jobs of an image before the last: its requests, every one but the bottom screen's transfer; 0: not the kind laid
 * out, or no top screen's picture (a loading) */
static uint32_t g_rw_jobs[RW_REQS][8];
static uint32_t rw_jobs(const uint32_t *reqs, uint32_t n) {
    uint32_t nj = 0u, tops = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = reqs + i * RW_REQ_WORDS;
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) continue; /* the bottom screen's */
        if (!rw_job(r, g_rw_jobs[nj])) return 0u;
        ++nj;
        tops += top;
    }
    return tops ? nj : 0u;
}

/* The scene's models are recorded apart from the step's list, which calls them where they lie: one list of 1 MiB a step,
 * of two ([gfx+0x28]+0x44, f_00125FAC empties it at each draw; a draw takes up to 0x38000 bytes). The images drawn again
 * are recorded into the other one, done with since the step before was waited for; what each wrote there is kept here and
 * put back as it starts. */
enum { RW_REC_WORDS = 0x100000 / 4 };
static uint32_t g_rw_rec[RW_IMAGES][RW_REC_WORDS], g_rw_rec_n[RW_IMAGES], g_rw_rec_at;
static void rw_rec_keep(Context *ctx, uint32_t k, uint32_t list) {
    const uint32_t used = mem_read32(ctx, list + 0xCu);
    g_rw_rec_at = mem_read32(ctx, list + 4u);
    g_rw_rec_n[k] = used / 4u < RW_REC_WORDS ? used / 4u : RW_REC_WORDS;
    for (uint32_t w = 0; w < g_rw_rec_n[k]; ++w) g_rw_rec[k][w] = mem_read32(ctx, g_rw_rec_at + w * 4u);
}
static void rw_rec_back(Context *ctx, uint32_t k) {
    for (uint32_t w = 0; w < g_rw_rec_n[k]; ++w) mem_write32(ctx, g_rw_rec_at + w * 4u, g_rw_rec[k][w]);
}
/* the list of a name (nngx's table at +0x1C, 32 chains, next +0x40) */
static uint32_t rw_list(Context *ctx, uint32_t name) {
    uint32_t l = mem_read32(ctx, RW_G_NNGX + 0x1Cu + (name & 0x1Fu) * 4u);
    while (l && mem_read32(ctx, l) != name) l = mem_read32(ctx, l + 0x40u);
    return l;
}

/* What a draw writes into the list, given to the host while the draw is under way: r0 the list's place, r1 the value,
 * r2 its index command. Followed by the address it is read at; a copy on the stack has none: named by the call that
 * sends it and its rank among that call's in this draw. */
enum { RW_CALLS = 1024 };
static uint32_t g_rw_call_lr[RW_CALLS], g_rw_call_gen[RW_CALLS], g_rw_call_n[RW_CALLS];
static uint32_t rw_stack_name(Context *ctx) { /* 0: not on the stack */
    const uint32_t lr = ctx->r[14];
    if (ctx->r[1] - (ctx->r[13] - 0x20000u) >= 0x40000u) return 0u;
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (RW_CALLS - 1u)) {
        if (g_rw_call_gen[h] != g_rw_gen) g_rw_call_gen[h] = g_rw_gen, g_rw_call_lr[h] = lr, g_rw_call_n[h] = 0u;
        else if (g_rw_call_lr[h] != lr) continue;
        return ((lr * 0x9E3779B1u) ^ (++g_rw_call_n[h] * 0x85EBCA77u)) | 1u;
    }
    return 0u;
}
/* a matrix: 1 when the host wrote it */
static int rw_matrix(Context *ctx, uint32_t native, uint32_t keyed) {
    if (!g_rw_draw) return 0;
    ++g_rw_sent;
    const uint32_t key = rw_stack_name(ctx);
    if (key && !keyed) return 0;
    ctx->r[3] = key;
    ctx->r[12] = key ? keyed : native;
    ctx->host->svc(ctx, 0xF0u);
    return ctx->r[12] != 0;
}
RECOMP_OVERRIDE(0x00195C28) { /* a 3x4 matrix */
    if (rw_matrix(ctx, 21u, 77u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00195C28));
}
RECOMP_OVERRIDE(0x00195CAC) { /* a 4x4 one */
    if (rw_matrix(ctx, 22u, 0u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00195CAC));
}
RECOMP_OVERRIDE(0x00195BF0) { /* a bone of a palette */
    if (rw_matrix(ctx, 27u, 0u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00195BF0));
}

/* The steps taken inside the draw, once a step, at the step's own image; an image drawn again leaves all where it is:
 * the scene's animations (f_001221D0, from f_0010B56C), its particles (f_001D4594, from the same: their clock and
 * double buffers), the 2D layers' animations (f_001AFC1C, r0 the layer: their frames, then their panes' places). */
RECOMP_OVERRIDE(0x001221D0) {
    if (g_rw_again && ctx->r[14] == 0x0010B5A4u) RETURN_TO(0x0010B5A4u);
    CALL(RECOMP_ORIGINAL(0x001221D0));
}
RECOMP_OVERRIDE(0x001D4594) {
    if (g_rw_again && ctx->r[14] == 0x0010B5ECu) RETURN_TO(0x0010B5ECu);
    CALL(RECOMP_ORIGINAL(0x001D4594));
}
RECOMP_OVERRIDE(0x001AFC1C) {
    if (g_rw_again) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x001AFC1C));
}

static void rw_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
}
static uint32_t g_rw_engine = 0u;

/* one draw of the scene: f_00109940; again: one more of the same step, which moves nothing on */
static int rw_draw(Context *ctx, int again) {
    ++g_rw_gen;
    g_rw_inner = 1u, g_rw_draw = 1u, g_rw_again = again;
    const int ok = rw_call_arm(ctx, RW_DRAW);
    g_rw_draw = 0u, g_rw_inner = 0u, g_rw_again = 0;
    return ok;
}

/* the scene's draw (the main loop calls it at 0x00107344) */
RECOMP_OVERRIDE(0x00109940) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_rw_inner || saved_lr != RW_DRAW_LR) {
        CALL(RECOMP_ORIGINAL(0x00109940));
        return;
    }
    rw_host(ctx, 50u, 0u, 0u); /* engine mode on? (marks it used by the game) */
    g_rw_engine = ctx->r[12] ? ctx->r[0] : 0u;
    const uint32_t gfx = mem_read32(ctx, RW_GFX), list = mem_read32(ctx, RW_G_NNGX + 0x9Cu);
    /* the list under way already: each of its requests starts as it is made (the game's first steps) */
    const int running = list && mem_read32(ctx, RW_G_NNGX + 0xA0u) == list && mem_read8(ctx, RW_G_NNGX + 0x12u);
    if (!g_rw_engine || !list || !gfx || running) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00109940));
        return;
    }

    /* the step before's list waited for, emptied, and its picture shown before this step's images begin: what the frame
     * end does first after this draw (f_00122768; nothing left to do there then) */
    if (!g_rw_shown) {
        ctx->r[0] = mem_read32(ctx, gfx + 0x28u);
        if (!rw_call_arm(ctx, RW_RENDERED)) return;
        g_rw_shown = 1u;
        rw_host(ctx, 53u, 0u, 0u); /* subframe_end */
        rw_host(ctx, 54u, 7u, 0u);
    }
    rw_host(ctx, 51u, 2u, 0u); /* the game draws each image */
    const uint32_t count = ctx->r[0] ? (ctx->r[0] < RW_IMAGES ? ctx->r[0] : RW_IMAGES) : 1u;

    /* the frame's marks for the game's own timings (8 of 0x20 bytes, two a draw, never grown: a fifth draw's fell on the
     * list's names) */
    const uint32_t marks = mem_read32(ctx, gfx + 0x28u), marks_from = mem_read32(ctx, marks + 0x28u);

    /* the step's own image first, drawn where the console draws it */
    rw_host(ctx, 52u, count - 1u, count);
    g_rw_sent = 0u;
    if (!rw_draw(ctx, 0)) return;

    /* the images before it, each after it in the command buffer and the requests; all put back as the step's own draw
     * left them */
    uint32_t header[RW_HEADER / 4u];
    for (uint32_t w = 0; w < RW_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t marks_end = mem_read32(ctx, marks + 0x28u);
    uint32_t mark[16];
    for (uint32_t w = 0; w < 16u && marks_from + w * 4u < marks_end; ++w) mark[w] = mem_read32(ctx, marks_from + w * 4u);
    const uint32_t cursor = mem_read32(ctx, RW_CURSOR), base = header[1], room = header[2], own_n = header[8];
    uint32_t at = (header[3] + 0xFFu) & ~0xFFu; /* where the next image writes its commands */
    g_rw_pending = 0u, g_rw_count = count;
    const uint32_t recs = mem_read32(ctx, marks + 0x44u), rec0 = mem_read32(ctx, recs), rec1 = mem_read32(ctx, recs + 4u);
    const uint32_t other = rw_list(ctx, mem_read32(ctx, marks + 0x14u) ? rec0 : rec1);
    mem_write32(ctx, recs, rec1), mem_write32(ctx, recs + 4u, rec0);
    for (uint32_t sub = 0; other && g_rw_sent && sub + 1u < count && at < room - room / 4u && header[3] == header[5]; ++sub) {
        rw_host(ctx, 52u, sub, count);
        mem_write32(ctx, list + 0xCu, at), mem_write32(ctx, list + 0x14u, at);
        mem_write32(ctx, RW_CURSOR, base + at);
        mem_write32(ctx, marks + 0x28u, marks_from);
        ctx->r[0] = mem_read32(ctx, gfx + 4u); /* the renderer forgets what it has sent, as the frame end has it do: the */
        if (!rw_call_arm(ctx, RW_FORGET)) return; /* fog's table, the lights... are sent again (the rims had no light) */
        if (!rw_draw(ctx, 1)) return;
        const uint32_t n = mem_read32(ctx, list + 0x20u), arr = mem_read32(ctx, list + 0x18u), end = mem_read32(ctx, list + 0xCu);
        const uint32_t mine = n > own_n ? n - own_n : 0u;
        uint32_t *kept = g_rw_kept[g_rw_pending];
        for (uint32_t i = 0; i < mine && mine <= RW_REQS; ++i)
            for (uint32_t w = 0; w < RW_REQ_WORDS; ++w)
                kept[i * RW_REQ_WORDS + w] = mem_read32(ctx, arr + ((own_n + i) * RW_REQ_WORDS + w) * 4u);
        mem_write32(ctx, list + 0x20u, own_n);
        if (!mine || mine > RW_REQS || mem_read32(ctx, list + 0x2Cu) != 0x300u || end >= room || !rw_jobs(kept, mine))
            break; /* not a list laid out as this game's: the images before the last left out */
        rw_rec_keep(ctx, g_rw_pending, other);
        g_rw_kept_n[g_rw_pending++] = mine;
        at = (end + 0xFFu) & ~0xFFu;
    }
    mem_write32(ctx, recs, rec0), mem_write32(ctx, recs + 4u, rec1);
    for (uint32_t w = 0; w < RW_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
    mem_write32(ctx, RW_CURSOR, cursor);
    mem_write32(ctx, marks + 0x28u, marks_end);
    for (uint32_t w = 0; w < 16u && marks_from + w * 4u < marks_end; ++w) mem_write32(ctx, marks_from + w * 4u, mark[w]);
    rw_host(ctx, 52u, count - 1u, count); /* the host told again: the step's own image is the one under way */
    RETURN_TO(saved_lr);
}

/* Values read in place by what sends them: the host puts them on their way between the two steps in the game's memory
 * (native 82: r1 words at r0, kind 1 colours, 2 floats), and back after (69); followed by that address. */
static void rw_place(Context *ctx, uint32_t at, uint32_t words, uint32_t kind) {
    ctx->r[0] = at, ctx->r[1] = words, ctx->r[2] = kind, ctx->r[12] = 82u;
    ctx->host->svc(ctx, 0xF0u);
}
static int rw_vector(Context *ctx, uint32_t words) { /* 1: on its way, 69 to follow */
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2];
    if (!g_rw_draw || r1 - (ctx->r[13] - 0x20000u) < 0x40000u) return 0;
    rw_place(ctx, r1, words, 2u);
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2;
    return 1;
}
static void rw_vector_back(Context *ctx, int placed) {
    if (!placed) return;
    ctx->r[12] = 69u;
    ctx->host->svc(ctx, 0xF0u);
}
/* a vec4 sent, two, a vec3, two (each without its index command, and with) */
RECOMP_OVERRIDE(0x00195B68) {
    const int placed = rw_vector(ctx, 4u);
    CALL(RECOMP_ORIGINAL(0x00195B68));
    rw_vector_back(ctx, placed);
}
RECOMP_OVERRIDE(0x00195B80) {
    const int placed = rw_vector(ctx, 4u);
    CALL(RECOMP_ORIGINAL(0x00195B80));
    rw_vector_back(ctx, placed);
}
RECOMP_OVERRIDE(0x00195B9C) {
    const int placed = rw_vector(ctx, 8u);
    CALL(RECOMP_ORIGINAL(0x00195B9C));
    rw_vector_back(ctx, placed);
}
RECOMP_OVERRIDE(0x00195BC4) {
    const int placed = rw_vector(ctx, 8u);
    CALL(RECOMP_ORIGINAL(0x00195BC4));
    rw_vector_back(ctx, placed);
}
RECOMP_OVERRIDE(0x00195CF8) {
    const int placed = rw_vector(ctx, 3u);
    CALL(RECOMP_ORIGINAL(0x00195CF8));
    rw_vector_back(ctx, placed);
}
RECOMP_OVERRIDE(0x00195D14) {
    const int placed = rw_vector(ctx, 3u);
    CALL(RECOMP_ORIGINAL(0x00195D14));
    rw_vector_back(ctx, placed);
}
RECOMP_OVERRIDE(0x00195D34) {
    const int placed = rw_vector(ctx, 6u);
    CALL(RECOMP_ORIGINAL(0x00195D34));
    rw_vector_back(ctx, placed);
}
RECOMP_OVERRIDE(0x00195D60) {
    const int placed = rw_vector(ctx, 6u);
    CALL(RECOMP_ORIGINAL(0x00195D60));
    rw_vector_back(ctx, placed);
}

/* A 2D pane drawn (nw::lyt; r0 = the pane: its size at +0x48, its matrix at +0x80, its opacity at +0xB5), by its kind:
 * the colours of a picture's corners are at +0x140, its material's seven from the material's +0x10, a text's two at
 * +0xD8. The texture places (n vec4s) are worked out from the material inside the draw that first needs them: noted
 * after the step's own image, placed in the others. */
static void rw_pane(Context *ctx, uint32_t entry, uint32_t colours, uint32_t n_colours, uint32_t material, uint32_t uv) {
    ++g_rw_sent;
    const uint32_t back = ctx->r[14], pane = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
    uint32_t place[3], placed = 1u, still = 1u;
    for (uint32_t i = 0; i < 3u; ++i) place[i] = mem_read32(ctx, pane + 0x8Cu + i * 0x10u);
    ctx->r[1] = 2u, ctx->r[2] = 0x80u, ctx->r[3] = 0xB5u, ctx->r[12] = 64u;
    ctx->host->svc(ctx, 0xF0u);
    /* a matrix that turns too far in a step (an attack's glow) the host leaves as it is: its place moves all the same */
    for (uint32_t i = 0; i < 3u; ++i) still &= place[i] == mem_read32(ctx, pane + 0x8Cu + i * 0x10u);
    for (uint32_t i = 0; still && i < 3u; ++i) rw_place(ctx, pane + 0x8Cu + i * 0x10u, 1u, 2u), ++placed;
    rw_place(ctx, pane + 0x48u, 2u, 2u);
    if (n_colours) rw_place(ctx, pane + colours, n_colours, 1u), ++placed;
    const uint32_t mat = material ? mem_read32(ctx, pane + material) : 0u;
    if (mat) rw_place(ctx, mat + 0x10u, 7u, 1u), ++placed;
    const uint32_t letters = material ? 0u : mem_read32(ctx, pane + 0x100u); /* a text's letters: two colours more */
    if (letters) rw_place(ctx, letters + 0x10u, 2u, 1u), ++placed;
    if (uv && g_rw_again) rw_place(ctx, pane + uv + 4u, mem_read32(ctx, pane + uv) * 4u, 2u), ++placed;
    ctx->r[0] = pane, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
    if (!rw_call_arm(ctx, entry)) return;
    const uint32_t result = ctx->r[0];
    if (uv && !g_rw_again) rw_place(ctx, pane + uv + 4u, mem_read32(ctx, pane + uv) * 4u, 2u), ++placed;
    while (placed--) rw_host(ctx, 69u, 0u, 0u);
    rw_host(ctx, 65u, 0u, 0u);
    ctx->r[0] = result;
    RETURN_TO(back);
}
RECOMP_OVERRIDE(0x00206BFC) { /* a picture */
    if (g_rw_draw && ctx->r[14] != RW_SENTINEL) rw_pane(ctx, 0x00206BFCu, 0x140u, 4u, 0x13Cu, 0xD8u);
    else CALL(RECOMP_ORIGINAL(0x00206BFC));
}
RECOMP_OVERRIDE(0x00206F2C) { /* a text */
    if (g_rw_draw && ctx->r[14] != RW_SENTINEL) rw_pane(ctx, 0x00206F2Cu, 0xD8u, 2u, 0u, 0u);
    else CALL(RECOMP_ORIGINAL(0x00206F2C));
}
RECOMP_OVERRIDE(0x00205D60) { /* a window */
    if (g_rw_draw && ctx->r[14] != RW_SENTINEL) rw_pane(ctx, 0x00205D60u, 0u, 0u, 0x164u, 0xD4u);
    else CALL(RECOMP_ORIGINAL(0x00205D60));
}

/* the start of the step's list by the frame end (nngxRunCmdlist's of its processor), past the game's wait for the
 * display's refresh: the images before the step's last run and shown first, then the step's own, its picture shown once
 * the game has waited for it */
RECOMP_OVERRIDE(0x001A9D60) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr == RW_KICK_LR && g_rw_pending) {
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
        const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
        const uint32_t pending = g_rw_pending;
        g_rw_pending = 0u;
        for (uint32_t k = 0; k < pending; ++k) {
            rw_host(ctx, 52u, k, g_rw_count);
            const uint32_t nj = rw_jobs(g_rw_kept[k], g_rw_kept_n[k]);
            rw_rec_back(ctx, k);
            rw_host(ctx, 75u, 0u, 0u); /* the bottom screen: the last picture made */
            for (uint32_t j = 0; j < nj; ++j) {
                for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_rw_jobs[j][w]);
                rw_host(ctx, 80u, scratch, 0u);
            }
            rw_host(ctx, 53u, 0u, 0u); /* subframe_end */
            rw_host(ctx, 54u, 7u, 0u); /* the picture this image's transfer made, into the host's queue (it paces them) */
        }
        rw_host(ctx, 52u, g_rw_count - 1u, g_rw_count); /* the step's own image again */
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[14] = saved_lr;
    }
    if (saved_lr == RW_KICK_LR && g_rw_engine) g_rw_shown = 0u;
    CALL(RECOMP_ORIGINAL(0x001A9D60));
}
