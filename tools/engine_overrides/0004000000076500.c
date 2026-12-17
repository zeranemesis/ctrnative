#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Luigi's Mansion 2 (EUR) - 144 Hz mode, the Super Mario 3D Land way. Next Level Games' own engine.
 *
 * The game's frame (0x007771A8: its logic 0x00183F80, then 0x0018457C) ends in 0x001141A0: the views' packets gathered
 * (0x002CAC28: the root of what is to be drawn put in [0x0091CF64]), then 0x00117CDC: the list begun (0x00305578), the
 * root drawn (0x002CAC40, which forgets it), the list ended (0x00305654), the list before waited for and the buffers
 * swapped (0x00117B8C), the list run, the other one taken ([0x00921218]) with its memory ([0x009211D0 + i*4], its place at
 * +0x10) and emptied (0x00304DEC).
 * The packets are the step's; each of its images draws the root again, the matrices each packet sends (0x002D1000, 4x4
 * with the translation last) placed at the image's time.
 */

#define LM2_ROOT 0x0091CF64u
#define LM2_GFX 0x00921038u   /* -> the list writer: +0x400 the two lists, +0x408 and +0x410 theirs, +0x418 being written */
#define LM2_CUR 0x00921218u
#define LM2_MEMORY 0x009211D0u
#define LM2_VBLANKS 0x009AB3ACu  /* the top screen's refreshes counted */
#define LM2_SENTINEL 0x00117CE0u

static uint32_t g_in;    /* an image drawn by this override */
static uint32_t g_last;  /* the step's last image: the frame's own, until its run */
static uint32_t g_step;
static uint32_t g_engine;
static float g_alpha; /* the image's place between the two steps (native 52) */
static uint32_t g_packet, g_part; /* the packet being drawn: its name, the matrices it sent */

static inline int lm2_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    ctx->r[14] = LM2_SENTINEL;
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
        if (ctx->r[15] == LM2_SENTINEL && !ctx->thumb) {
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
static inline int lm2_call1(Context *ctx, uint32_t entry, uint32_t a0) {
    ctx->r[0] = a0;
    return lm2_call(ctx, entry);
}

static void lm2_image_begins(void);
static void lm2_quads_read(Context *ctx);
static void lm2_quads_place(Context *ctx, float t);
static void lm2_quads_over(void);
static void lm2_panes_read(Context *ctx);
static void lm2_panes_place(Context *ctx, float t);

/* A step lasts two refreshes. The game only waits for one when none came since its last swap: its time is the console's
 * graphics chip's, 30 steps a second; without it, it makes 120 uneven ones. */
static uint32_t g_begun; /* the refresh the step began at */
static int lm2_wait_step(Context *ctx) {
    while (mem_read32(ctx, LM2_VBLANKS) - g_begun < 2u)
        if (!lm2_call1(ctx, 0x00108900u, 0x400u)) return 0;
    g_begun = mem_read32(ctx, LM2_VBLANKS);
    return 1;
}

RECOMP_OVERRIDE(0x00117CDC) {
    const uint32_t back = ctx->r[14];
    ctx->r[12] = 50u;
    SVC(0x00117CDCu, 0xF0u);
    g_engine = ctx->r[12] && ctx->r[0];
    ctx->r[14] = back;
    if (g_in) {
        CALL(RECOMP_ORIGINAL(0x00117CDC));
        return;
    }
    if (!g_engine) {
        if (!lm2_wait_step(ctx)) return;
        ctx->r[14] = back;
        CALL(RECOMP_ORIGINAL(0x00117CDC));
        return;
    }
    ctx->r[0] = 2u;
    ctx->r[12] = 81u;
    SVC(0x00117CDCu, 0xF0u);
    ctx->r[0] = 12u; /* the list pass blends the vertex arrays alone */
    ctx->r[12] = 51u;
    SVC(0x00117CDCu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    ++g_step;

    const uint32_t root = mem_read32(ctx, LM2_ROOT);
    /* the writer as the gathering left it: pieces of the list it already wrote, which the packets jump to */
    uint32_t writer[16];
    const uint32_t gfx = mem_read32(ctx, LM2_GFX);
    for (uint32_t i = 0; i < 16u; ++i) writer[i] = mem_read32(ctx, gfx + 0x400u + i * 4u);
    lm2_quads_read(ctx), lm2_panes_read(ctx);
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub, ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00117CDCu, 0xF0u);
        mem_write32(ctx, LM2_ROOT, root);
        lm2_image_begins();
        memcpy(&g_alpha, &ctx->r[0], 4);
        lm2_quads_place(ctx, g_alpha), lm2_panes_place(ctx, g_alpha);
        g_in = 1u;
        if (ctx->r[1]) { /* the frame's own, handed to the host after its run (0x001086C0) */
            g_last = 1u;
            const int ok = lm2_call(ctx, 0x00117CDCu);
            g_in = 0u;
            if (ok) RETURN_TO(back);
            return;
        }
        const uint32_t cur = mem_read32(ctx, LM2_CUR);
        const uint32_t memory = mem_read32(ctx, LM2_MEMORY + cur * 4u), at = mem_read32(ctx, memory + 0x10u);
        int ok = lm2_call1(ctx, 0x00305578u, gfx) && lm2_call(ctx, 0x002CAC40u) && lm2_call1(ctx, 0x00305654u, gfx) &&
                 lm2_call1(ctx, 0x001431B0u, mem_read32(ctx, gfx + 0x400u + cur * 4u)) && /* nngxBindCmdlist */
                 lm2_call(ctx, 0x001086C0u) && lm2_call(ctx, 0x0016F5F8u); /* nngxRunCmdlist, nngxWaitCmdlistDone */
        if (ok) {
            ctx->r[0] = 7u;
            ctx->r[12] = 54u;
            SVC(0x00117CDCu, 0xF0u);
            mem_write32(ctx, memory + 0x10u, at);
            ok = lm2_call1(ctx, 0x00304DECu, gfx);
            for (uint32_t i = 0; i < 16u; ++i) mem_write32(ctx, gfx + 0x400u + i * 4u, writer[i]);
        }
        g_in = 0u;
        ctx->r[12] = 53u;
        SVC(0x00117CDCu, 0xF0u);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x00117CDCu, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x00117CDCu, 0x0Au);
        }
    }
}

/* nngxRunCmdlist at the frame's end: the step's last image handed to the host after it */
RECOMP_OVERRIDE(0x001086C0) {
    if (!g_last || ctx->r[14] != 0x00117D5Cu) {
        CALL(RECOMP_ORIGINAL(0x001086C0));
        return;
    }
    g_last = 0u;
    lm2_quads_over();
    if (!lm2_call(ctx, 0x001086C0u) || !lm2_call(ctx, 0x0016F5F8u)) return;
    ctx->r[0] = mem_read32(ctx, LM2_VBLANKS) - g_begun, ctx->r[1] = 2u;
    ctx->r[12] = 74u;
    SVC(0x001086C0u, 0xF0u);
    ctx->r[0] = 7u;
    ctx->r[12] = 54u;
    SVC(0x001086C0u, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x001086C0u, 0xF0u);
    if (!lm2_wait_step(ctx)) return;
    RETURN_TO(0x00117D5Cu);
}

/* The particles' quads (0x0028A730: r1 where, r4 the particle; 4 vertices of 24 bytes: the place in the world, the texture's,
 * the colour) are written once a step in the list's memory, sorted again each time: each image has them between the step
 * before's and this one's, followed by their particle (its address and its own number, +0xC). */
#define LM2_QUADS 2048u
#define LM2_QUAD_WORDS 24u
static struct {
    uint32_t n, first[LM2_QUADS]; /* first, next: the quads by their name, 1 + their rank */
    struct { uint32_t at, particle, number, next, words[LM2_QUAD_WORDS]; } quads[LM2_QUADS];
} g_quads[2];
static uint32_t g_set; /* this step's; the other: the step before's */
static uint32_t lm2_quad_slot(uint32_t particle, uint32_t number) { return ((particle >> 2 ^ number) * 0x9E3779B1u) >> 21; }

RECOMP_OVERRIDE(0x0028A730) {
    if (g_engine && g_quads[g_set].n < LM2_QUADS) {
        const uint32_t i = g_quads[g_set].n++;
        g_quads[g_set].quads[i].at = ctx->r[1], g_quads[g_set].quads[i].particle = ctx->r[4];
        g_quads[g_set].quads[i].number = mem_read32(ctx, ctx->r[4] + 0xCu);
    }
    CALL(RECOMP_ORIGINAL(0x0028A730));
}

/* the step's quads, all written */
static void lm2_quads_read(Context *ctx) {
    memset(g_quads[g_set].first, 0, sizeof g_quads[g_set].first);
    for (uint32_t i = 0; i < g_quads[g_set].n; ++i) {
        for (uint32_t w = 0; w < LM2_QUAD_WORDS; ++w) g_quads[g_set].quads[i].words[w] = mem_read32(ctx, g_quads[g_set].quads[i].at + w * 4u);
        uint32_t *first = &g_quads[g_set].first[lm2_quad_slot(g_quads[g_set].quads[i].particle, g_quads[g_set].quads[i].number)];
        g_quads[g_set].quads[i].next = *first, *first = i + 1u;
    }
}
static void lm2_quads_place(Context *ctx, float t) {
    for (uint32_t i = 0; i < g_quads[g_set].n; ++i) {
        const uint32_t *b = g_quads[g_set].quads[i].words, particle = g_quads[g_set].quads[i].particle, number = g_quads[g_set].quads[i].number;
        uint32_t k = g_quads[g_set ^ 1u].first[lm2_quad_slot(particle, number)];
        while (k && (g_quads[g_set ^ 1u].quads[k - 1u].particle != particle || g_quads[g_set ^ 1u].quads[k - 1u].number != number))
            k = g_quads[g_set ^ 1u].quads[k - 1u].next;
        if (!k) continue; /* new: the step's own */
        const uint32_t *a = g_quads[g_set ^ 1u].quads[k - 1u].words;
        uint32_t out[LM2_QUAD_WORDS];
        float far = 0.0f;
        for (uint32_t w = 0; w < LM2_QUAD_WORDS; ++w) {
            out[w] = b[w];
            if (w % 6u < 3u) {
                float x, y;
                memcpy(&x, &a[w], 4), memcpy(&y, &b[w], 4);
                far = fmaxf(far, fabsf(y - x));
                x += (y - x) * t;
                memcpy(&out[w], &x, 4);
            } else if (w % 6u == 5u) {
                out[w] = 0u;
                for (uint32_t c = 0; c < 32u; c += 8u) {
                    const float x = (float)(a[w] >> c & 255u), y = (float)(b[w] >> c & 255u);
                    out[w] |= (uint32_t)(x + (y - x) * t + 0.5f) << c;
                }
            }
        }
        const uint32_t *put = far < 10.0f ? out : b; /* put elsewhere: not on its way */
        for (uint32_t w = 0; w < LM2_QUAD_WORDS; ++w) mem_write32(ctx, g_quads[g_set].quads[i].at + w * 4u, put[w]);
    }
}

/* The interface's elements (0x00304918: r3 the element) are written in a piece of the list as the step is gathered, jumped to by
 * every image: each has their matrix (0x002D103C) and their 5 vectors (0x00306748: 4 of the texture, then the colour)
 * between the step before's and this one's, followed by the element. */
#define LM2_PANES 1024u
static struct {
    uint32_t n;
    struct { uint32_t element, nth, at[2]; float words[2][23]; } panes[LM2_PANES];
} g_panes[2];
static int g_pane = -1; /* the one being written */
static const uint32_t g_pane_words[2] = {17u, 23u}, g_pane_header[2] = {1u, 3u};

RECOMP_OVERRIDE(0x00304918) {
    const uint32_t n = g_panes[g_set].n;
    if (!g_engine || g_in || n == LM2_PANES) {
        CALL(RECOMP_ORIGINAL(0x00304918));
        return;
    }
    uint32_t nth = 0u;
    for (uint32_t i = 0; i < n; ++i) nth += g_panes[g_set].panes[i].element == ctx->r[3];
    g_panes[g_set].panes[n].element = ctx->r[3], g_panes[g_set].panes[n].nth = nth;
    g_panes[g_set].panes[n].at[0] = g_panes[g_set].panes[n].at[1] = 0u;
    g_panes[g_set].n = n + 1u, g_pane = (int)n;
    CALL(RECOMP_ORIGINAL(0x00304918));
    g_pane = -1;
}
RECOMP_OVERRIDE(0x00306748) {
    if (g_pane >= 0 && ctx->r[14] == 0x00304B8Cu)
        g_panes[g_set].panes[g_pane].at[1] = mem_read32(ctx, ctx->r[0] + 0x418u) + mem_read32(ctx, ctx->r[0] + 0x41Cu) * 4u;
    CALL(RECOMP_ORIGINAL(0x00306748));
}
static void lm2_panes_read(Context *ctx) {
    for (uint32_t i = 0; i < g_panes[g_set].n; ++i)
        for (uint32_t p = 0; p < 2u; ++p)
            for (uint32_t w = 0; g_panes[g_set].panes[i].at[p] && w < g_pane_words[p]; ++w) {
                const uint32_t bits = mem_read32(ctx, g_panes[g_set].panes[i].at[p] + w * 4u);
                memcpy(&g_panes[g_set].panes[i].words[p][w], &bits, 4);
            }
}
static void lm2_panes_place(Context *ctx, float t) {
    const uint32_t old = g_panes[g_set ^ 1u].n;
    for (uint32_t i = 0; i < g_panes[g_set].n; ++i) {
        uint32_t k = 0u, j = 0u;
        for (; k < old; ++k) { /* most often at the same rank */
            j = (i + k) % old;
            if (g_panes[g_set ^ 1u].panes[j].element == g_panes[g_set].panes[i].element &&
                g_panes[g_set ^ 1u].panes[j].nth == g_panes[g_set].panes[i].nth) break;
        }
        if (k == old) continue; /* new: the step's own */
        for (uint32_t p = 0; p < 2u; ++p) {
            const uint32_t at = g_panes[g_set].panes[i].at[p];
            if (!at || !g_panes[g_set ^ 1u].panes[j].at[p]) continue;
            const float *a = g_panes[g_set ^ 1u].panes[j].words[p], *b = g_panes[g_set].panes[i].words[p];
            int moves = 1; /* put elsewhere, or another cell of its texture: not on its way */
            for (uint32_t w = 0; w < g_pane_words[p]; ++w)
                if (w != g_pane_header[p] && w >= (p ? 4u : 0u) && !(fabsf(b[w] - a[w]) < (p && w < 19u ? 0.25f : 200.0f))) moves = 0;
            for (uint32_t w = p ? 2u : 0u; w < g_pane_words[p]; ++w) {
                if (w == g_pane_header[p]) continue;
                const float x = moves ? a[w] + (b[w] - a[w]) * t : b[w];
                uint32_t bits;
                memcpy(&bits, &x, 4);
                mem_write32(ctx, at + w * 4u, bits);
            }
        }
    }
}

static void lm2_quads_over(void) { g_set ^= 1u, g_quads[g_set].n = 0u, g_panes[g_set].n = 0u; }

/* A view (r0) whose packets were put in a piece of the list as it was gathered (+0x68) is drawn by a jump to it, the
 * step's places in it: here its packets are drawn again by each image. */
RECOMP_OVERRIDE(0x002C9FF4) {
    if (g_in && mem_read32(ctx, ctx->r[0] + 0x74u)) { /* none: the room's, whose piece is kept for good */
        ctx->r[15] = mem_read32(ctx, mem_read32(ctx, ctx->r[0]) + 0x20u);
        ctx->thumb = ctx->r[15] & 1u, ctx->r[15] &= ~1u;
        return;
    }
    CALL(RECOMP_ORIGINAL(0x002C9FF4));
}

/* a packet's name: its mesh, the how-manieth of the image with it */
static struct { uint32_t mesh, n; } g_seen[4096];
static uint32_t g_packets, g_shot, g_shot_step; /* the step begins a new shot; the last one looked at */
static void lm2_image_begins(void) { memset(g_seen, 0, sizeof g_seen), g_packets = 0u; }
RECOMP_OVERRIDE(0x003A1054) {
    if (g_in) {
        const uint32_t p = ctx->r[0];
        uint32_t mesh = (mem_read32(ctx, p) * 0x9E3779B1u) ^ (mem_read32(ctx, p + 0x0Cu) * 0x85EBCA77u);
        mesh |= 1u;
        uint32_t h = (mesh ^ mesh >> 15) & 4095u;
        while (g_seen[h].mesh && g_seen[h].mesh != mesh) h = (h + 1u) & 4095u;
        g_seen[h].mesh = mesh;
        g_packet = mesh + g_seen[h].n++ * 0xC2B2AE35u, g_part = 0u, ++g_packets;
    }
    CALL(RECOMP_ORIGINAL(0x003A1054));
}
/* a projection put in the list (0x002D103C: r0 where, r1: 4x4, kept there by its view, r2 its header): between the step
 * before's and this one's, but for a new shot's */
static struct { uint32_t at, step; float before[16], now[16]; int moves; } g_projections[64];
RECOMP_OVERRIDE(0x002D103C) {
    const uint32_t to = ctx->r[0], from = ctx->r[1];
    if (g_pane >= 0 && ctx->r[14] == 0x00304A2Cu) g_panes[g_set].panes[g_pane].at[0] = to;
    uint32_t i = 0u;
    while (i < 64u && g_projections[i].at && g_projections[i].at != from) ++i;
    if (!g_in || i == 64u) {
        CALL(RECOMP_ORIGINAL(0x002D103C));
        return;
    }
    float now[16];
    for (uint32_t w = 0; w < 16u; ++w) {
        const uint32_t bits = mem_read32(ctx, from + w * 4u);
        memcpy(&now[w], &bits, 4);
    }
    if (g_projections[i].step != g_step) {
        memcpy(g_projections[i].before, g_projections[i].now, sizeof now);
        memcpy(g_projections[i].now, now, sizeof now);
        g_projections[i].moves = !g_shot && g_projections[i].at && g_projections[i].step == g_step - 1u;
        g_projections[i].at = from, g_projections[i].step = g_step;
        for (uint32_t w = 0; w < 16u; ++w)
            if (!(fabsf(now[w] - g_projections[i].before[w]) <= 0.1f * fabsf(now[w]) + 1e-3f)) g_projections[i].moves = 0;
    } else if (memcmp(now, g_projections[i].now, sizeof now)) { /* several views write theirs at this place in turn */
        g_projections[i].moves = 0;
        CALL(RECOMP_ORIGINAL(0x002D103C));
        return;
    }
    mem_write32(ctx, to + 4u, ctx->r[2]);
    for (uint32_t w = 0; w < 16u; ++w) { /* each row from its last value on; the first one's stands before the header */
        const uint32_t row = w & 3u, place = row * 4u + 3u - (w >> 2);
        const float before = g_projections[i].before[w], x = g_projections[i].moves ? before + (now[w] - before) * g_alpha : now[w];
        uint32_t bits;
        memcpy(&bits, &x, 4);
        mem_write32(ctx, to + (place ? place + 1u : 0u) * 4u, bits);
    }
    ctx->r[1] = from + 64u;
    RETURN_TO(ctx->r[14]);
}
/* A new shot: the step's first view (0x0097A71C, 4x4, put before everything else) looks from elsewhere at once, or turns
 * away at once, not gone on as it moved the step before. The step's images are then all its own. */
static int lm2_new_shot(Context *ctx) {
    static float view[16], moved, turned;
    float now[16], eye = 0.0f, turn = 1.0f;
    for (uint32_t w = 0; w < 16u; ++w) {
        const uint32_t bits = mem_read32(ctx, 0x0097A71Cu + w * 4u);
        memcpy(&now[w], &bits, 4);
    }
    for (uint32_t i = 0; i < 3u; ++i) {
        float a = 0.0f, b = 0.0f, c = 0.0f;
        for (uint32_t k = 0; k < 3u; ++k) a += view[i * 4u + k] * view[12u + k], b += now[i * 4u + k] * now[12u + k], c += view[i * 4u + k] * now[i * 4u + k];
        eye += (b - a) * (b - a);
        if (c < turn) turn = c;
    }
    eye = sqrtf(eye), turn = acosf(turn < -1.0f ? -1.0f : turn);
    const int cut = (eye > 1.0f && eye > 3.0f * moved) || (turn > 0.3f && turn > 3.0f * turned);
    moved = cut ? 0.0f : eye, turned = cut ? 0.0f : turn;
    memcpy(view, now, sizeof view);
    return cut;
}
/* a matrix put in the list (r0 where, r1: 4x4, the translation last, r2 its header): placed, followed by its packet */
RECOMP_OVERRIDE(0x002D1000) {
    if (!g_in) {
        CALL(RECOMP_ORIGINAL(0x002D1000));
        return;
    }
    const uint32_t to = ctx->r[0], from = ctx->r[1], header = ctx->r[2], sp = ctx->r[13], rows = sp - 0x40u;
    if (g_shot_step != g_step && from == 0x0097A71Cu) g_shot = lm2_new_shot(ctx), g_shot_step = g_step;
    for (uint32_t i = 0; i < 3u; ++i)
        for (uint32_t k = 0; k < 4u; ++k) mem_write32(ctx, rows + (i * 4u + k) * 4u, mem_read32(ctx, from + (k * 4u + i) * 4u));
    ctx->r[13] = rows, ctx->r[1] = rows, ctx->r[3] = (g_packet + g_part++ * 0x27D4EB2Fu) | 1u;
    ctx->r[12] = 77u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[13] = sp;
    if (ctx->r[12] && !g_shot) RETURN_TO(ctx->r[14]);
    ctx->r[0] = to, ctx->r[1] = from, ctx->r[2] = header; /* a new shot: noted by the host, the step's own written over it */
    CALL(RECOMP_ORIGINAL(0x002D1000));
}
