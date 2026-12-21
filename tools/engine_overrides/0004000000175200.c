#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Metroid Prime: Federation Force (EUR) - 144 Hz mode, the Super Mario 3D Land way. Next Level Games' own engine, as
 * Luigi's Mansion 2's (0004000000076500.c).
 *
 * The frame ends in 0x003FAD98: the views' packets gathered (0x003FBE40: the root of what is to be drawn put in
 * [0x00812918]), then 0x00134F28: the list begun (0x00486824), the root drawn (0x003FBE6C, which forgets it), the list
 * ended (0x00486910), the list before waited for and the buffers swapped (0x00134D20), the list run, the other one taken
 * ([0x00829174]) with its memory ([0x00829138 + i*4], its place at +0x10) and emptied (0x00486158).
 * The packets are the step's; each of its images draws the root again, the matrices each packet sends (0x001E4268, 4x4
 * with the translation last) placed at the image's time.
 */

#define MPFF_ROOT 0x00812918u
#define MPFF_GFX 0x008290D4u   /* -> the list writer: +0 where it writes, +0x2C the two lists, +0x34 and +0x3C theirs */
#define MPFF_CUR 0x00829174u
#define MPFF_MEMORY 0x00829138u
#define MPFF_VBLANKS 0x008F5434u  /* the top screen's refreshes counted */
#define MPFF_SENTINEL 0x00134F2Cu

static uint32_t g_in;    /* an image drawn by this override */
static uint32_t g_last;  /* the step's last image: the frame's own, until its run */
static uint32_t g_step;
static uint32_t g_engine;
static float g_alpha; /* the image's place between the two steps (native 52) */
static uint32_t g_packet, g_part; /* the packet being drawn: its name, the matrices it sent */

static inline int mpff_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    ctx->r[14] = MPFF_SENTINEL;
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
        if (ctx->r[15] == MPFF_SENTINEL && !ctx->thumb) {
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
static inline int mpff_call1(Context *ctx, uint32_t entry, uint32_t a0) {
    ctx->r[0] = a0;
    return mpff_call(ctx, entry);
}

static void mpff_image_begins(void);
static void mpff_quads_read(Context *ctx);
static void mpff_quads_place(Context *ctx, float t);
static void mpff_quads_over(void);
static void mpff_pieces_over(Context *ctx);

/* A step lasts two refreshes. The game only waits for one when none came since its last swap: its time is the console's
 * graphics chip's, 30 steps a second; without it, it makes 120 uneven ones. */
static uint32_t g_begun; /* the refresh the step began at */
static int mpff_wait_step(Context *ctx) {
    while (mem_read32(ctx, MPFF_VBLANKS) - g_begun < 2u)
        if (!mpff_call1(ctx, 0x00133A64u, 0x400u)) return 0;
    g_begun = mem_read32(ctx, MPFF_VBLANKS);
    return 1;
}

RECOMP_OVERRIDE(0x00134F28) {
    const uint32_t back = ctx->r[14];
    ctx->r[12] = 50u;
    SVC(0x00134F28u, 0xF0u);
    g_engine = ctx->r[12] && ctx->r[0];
    ctx->r[14] = back;
    if (g_in) {
        CALL(RECOMP_ORIGINAL(0x00134F28));
        return;
    }
    if (!g_engine) {
        if (!mpff_wait_step(ctx)) return;
        ctx->r[14] = back;
        CALL(RECOMP_ORIGINAL(0x00134F28));
        return;
    }
    ctx->r[0] = 2u;
    ctx->r[12] = 81u;
    SVC(0x00134F28u, 0xF0u);
    ctx->r[0] = 12u; /* the list pass blends the vertex arrays alone */
    ctx->r[12] = 51u;
    SVC(0x00134F28u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    ++g_step;

    const uint32_t root = mem_read32(ctx, MPFF_ROOT);
    /* the writer as the gathering left it: pieces of the list it already wrote, which the packets jump to */
    uint32_t writer[17];
    const uint32_t gfx = mem_read32(ctx, MPFF_GFX);
    for (uint32_t i = 0; i < 17u; ++i) writer[i] = mem_read32(ctx, gfx + i * 4u);
    mpff_quads_read(ctx);
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub, ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00134F28u, 0xF0u);
        mem_write32(ctx, MPFF_ROOT, root);
        mpff_image_begins();
        memcpy(&g_alpha, &ctx->r[0], 4);
        mpff_quads_place(ctx, g_alpha);
        g_in = 1u;
        if (ctx->r[1]) { /* the frame's own, handed to the host after its run (0x00133890) */
            g_last = 1u;
            const int ok = mpff_call(ctx, 0x00134F28u);
            g_in = 0u;
            if (ok) RETURN_TO(back);
            return;
        }
        const uint32_t cur = mem_read32(ctx, MPFF_CUR);
        const uint32_t memory = mem_read32(ctx, MPFF_MEMORY + cur * 4u), at = mem_read32(ctx, memory + 0x10u);
        int ok = mpff_call1(ctx, 0x00486824u, gfx) && mpff_call(ctx, 0x003FBE6Cu) && mpff_call1(ctx, 0x00486910u, gfx) &&
                 mpff_call1(ctx, 0x001D1648u, mem_read32(ctx, gfx + 0x2Cu + cur * 4u)) && /* nngxBindCmdlist */
                 mpff_call(ctx, 0x00133890u) && mpff_call(ctx, 0x0012F434u); /* nngxRunCmdlist, nngxWaitCmdlistDone */
        if (ok) {
            ctx->r[0] = 7u;
            ctx->r[12] = 54u;
            SVC(0x00134F28u, 0xF0u);
            mem_write32(ctx, memory + 0x10u, at);
            ok = mpff_call1(ctx, 0x00486158u, gfx);
            for (uint32_t i = 0; i < 17u; ++i) mem_write32(ctx, gfx + i * 4u, writer[i]);
        }
        g_in = 0u;
        ctx->r[12] = 53u;
        SVC(0x00134F28u, 0xF0u);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x00134F28u, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x00134F28u, 0x0Au);
        }
    }
}

/* nngxRunCmdlist at the frame's end: the step's last image handed to the host after it */
RECOMP_OVERRIDE(0x00133890) {
    if (!g_last || ctx->r[14] != 0x00134FA0u) {
        CALL(RECOMP_ORIGINAL(0x00133890));
        return;
    }
    g_last = 0u;
    mpff_quads_over();
    if (!mpff_call(ctx, 0x00133890u) || !mpff_call(ctx, 0x0012F434u)) return;
    mpff_pieces_over(ctx);
    ctx->r[0] = mem_read32(ctx, MPFF_VBLANKS) - g_begun, ctx->r[1] = 2u;
    ctx->r[12] = 74u;
    SVC(0x00133890u, 0xF0u);
    ctx->r[0] = 7u;
    ctx->r[12] = 54u;
    SVC(0x00133890u, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x00133890u, 0xF0u);
    if (!mpff_wait_step(ctx)) return;
    RETURN_TO(0x00134FA0u);
}

/* The particles' quads (0x0026A610: r1 where, r2 the particle; 4 vertices of 24 bytes: the place in the world, the texture's,
 * the colour) are written once a step in the list's memory, sorted again each time: each image has them between the step
 * before's and this one's, followed by their particle (its address and its seed, +8). */
#define MPFF_QUADS 2048u
#define MPFF_QUAD_WORDS 24u
static struct {
    uint32_t n, first[MPFF_QUADS]; /* first, next: the quads by their name, 1 + their rank */
    struct { uint32_t at, particle, number, next, words[MPFF_QUAD_WORDS]; } quads[MPFF_QUADS];
} g_quads[2];
static uint32_t g_set; /* this step's; the other: the step before's */
static uint32_t mpff_quad_slot(uint32_t particle, uint32_t number) { return ((particle >> 2 ^ number) * 0x9E3779B1u) >> 21; }

RECOMP_OVERRIDE(0x0026A610) {
    if (g_engine && g_quads[g_set].n < MPFF_QUADS) {
        const uint32_t i = g_quads[g_set].n++;
        g_quads[g_set].quads[i].at = ctx->r[1], g_quads[g_set].quads[i].particle = ctx->r[2];
        g_quads[g_set].quads[i].number = mem_read32(ctx, ctx->r[2] + 8u);
    }
    CALL(RECOMP_ORIGINAL(0x0026A610));
}

/* the step's quads, all written */
static void mpff_quads_read(Context *ctx) {
    memset(g_quads[g_set].first, 0, sizeof g_quads[g_set].first);
    for (uint32_t i = 0; i < g_quads[g_set].n; ++i) {
        for (uint32_t w = 0; w < MPFF_QUAD_WORDS; ++w) g_quads[g_set].quads[i].words[w] = mem_read32(ctx, g_quads[g_set].quads[i].at + w * 4u);
        uint32_t *first = &g_quads[g_set].first[mpff_quad_slot(g_quads[g_set].quads[i].particle, g_quads[g_set].quads[i].number)];
        g_quads[g_set].quads[i].next = *first, *first = i + 1u;
    }
}
static void mpff_quads_place(Context *ctx, float t) {
    for (uint32_t i = 0; i < g_quads[g_set].n; ++i) {
        const uint32_t *b = g_quads[g_set].quads[i].words, particle = g_quads[g_set].quads[i].particle, number = g_quads[g_set].quads[i].number;
        uint32_t k = g_quads[g_set ^ 1u].first[mpff_quad_slot(particle, number)];
        while (k && (g_quads[g_set ^ 1u].quads[k - 1u].particle != particle || g_quads[g_set ^ 1u].quads[k - 1u].number != number))
            k = g_quads[g_set ^ 1u].quads[k - 1u].next;
        if (!k) continue; /* new: the step's own */
        const uint32_t *a = g_quads[g_set ^ 1u].quads[k - 1u].words;
        uint32_t out[MPFF_QUAD_WORDS];
        float far = 0.0f;
        for (uint32_t w = 0; w < MPFF_QUAD_WORDS; ++w) {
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
        for (uint32_t w = 0; w < MPFF_QUAD_WORDS; ++w) mem_write32(ctx, g_quads[g_set].quads[i].at + w * 4u, put[w]);
    }
}

static void mpff_quads_over(void) { g_set ^= 1u, g_quads[g_set].n = 0u; }

/* The interface's elements keep their piece of the list (0x003C9090: r0 the piece, [+0xC] where, [+0x10] its pairs of words),
 * written once and its values changed in place by the step: each image jumps to it with its vectors (the matrix, the
 * texture's 3 from the 12th on, the colour) between the step before's and this one's; the step's put back after the last. */
#define MPFF_PIECES 1024u
#define MPFF_PIECE_WORDS 512u
static struct { uint32_t piece, at, n, step, moves, words[2][MPFF_PIECE_WORDS]; } g_pieces[MPFF_PIECES];

static void mpff_piece_place(Context *ctx, uint32_t i, float t) {
    const uint32_t *a = g_pieces[i].words[0], *b = g_pieces[i].words[1], n = g_pieces[i].n;
    uint32_t config = 0u;
    for (uint32_t w = 0; w + 1u < n;) {
        const uint32_t reg = b[w + 1u] & 0xFFFFu, extra = b[w + 1u] >> 20 & 0xFFu, next = w + ((extra + 3u) & ~1u);
        if (reg == 0x02C0u) config = b[w];
        if (reg >= 0x02C0u && reg <= 0x02C8u && config >> 31 && a[w + 1u] == b[w + 1u] && next <= n) {
            uint32_t places[256], count = 0u;
            if (reg != 0x02C0u) places[count++] = w;
            for (uint32_t k = 0; k < extra; ++k) places[count++] = w + 2u + k;
            const float most = (config & 0xFFu) >= 12u && (config & 0xFFu) < 15u ? 0.25f : 200.0f; /* another cell, a jump: at once */
            int moves = 1;
            for (uint32_t k = 0; k < count; ++k) {
                float x, y;
                memcpy(&x, &a[places[k]], 4), memcpy(&y, &b[places[k]], 4);
                if (!(fabsf(y - x) < most)) moves = 0;
            }
            for (uint32_t k = 0; k < count; ++k) {
                float x, y;
                uint32_t bits = b[places[k]];
                memcpy(&x, &a[places[k]], 4), memcpy(&y, &b[places[k]], 4);
                if (a[places[k]] == bits) continue;
                x += (y - x) * t;
                if (moves && t < 1.0f) memcpy(&bits, &x, 4);
                mem_write32(ctx, g_pieces[i].at + places[k] * 4u, bits);
            }
        }
        w = next;
    }
}
RECOMP_OVERRIDE(0x003C9090) {
    const uint32_t piece = ctx->r[0], n = mem_read32(ctx, piece + 0x10u) * 2u;
    if (g_in && n && n <= MPFF_PIECE_WORDS) {
        uint32_t i = (piece >> 4) * 0x9E3779B1u >> 22, tries = 0u;
        while (tries < 16u && g_pieces[i].piece && g_pieces[i].piece != piece && g_pieces[i].step + 2u > g_step) i = (i + 1u) & (MPFF_PIECES - 1u), ++tries;
        if (tries < 16u) {
            if (g_pieces[i].piece != piece || g_pieces[i].step != g_step) { /* the step's first time */
                const uint32_t known = g_pieces[i].piece == piece && g_pieces[i].step == g_step - 1u && g_pieces[i].n == n;
                memcpy(g_pieces[i].words[0], g_pieces[i].words[1], n * 4u);
                g_pieces[i].piece = piece, g_pieces[i].at = mem_read32(ctx, piece + 0xCu), g_pieces[i].n = n, g_pieces[i].step = g_step;
                for (uint32_t w = 0; w < n; ++w) g_pieces[i].words[1][w] = mem_read32(ctx, g_pieces[i].at + w * 4u);
                g_pieces[i].moves = known && memcmp(g_pieces[i].words[0], g_pieces[i].words[1], n * 4u);
            }
            if (g_pieces[i].moves) mpff_piece_place(ctx, i, g_alpha);
        }
    }
    CALL(RECOMP_ORIGINAL(0x003C9090));
}
static void mpff_pieces_over(Context *ctx) {
    for (uint32_t i = 0; i < MPFF_PIECES; ++i)
        if (g_pieces[i].step == g_step && g_pieces[i].moves) mpff_piece_place(ctx, i, 1.0f);
}

/* A view (r0) whose packets were put in a piece of the list as it was gathered (+0x68) is drawn by a jump to it, the
 * step's places in it: here its packets are drawn again by each image. */
RECOMP_OVERRIDE(0x003FB270) {
    if (g_in && mem_read32(ctx, ctx->r[0] + 0x74u)) { /* none: the room's, whose piece is kept for good */
        ctx->r[15] = mem_read32(ctx, mem_read32(ctx, ctx->r[0]) + 0x24u);
        ctx->thumb = ctx->r[15] & 1u, ctx->r[15] &= ~1u;
        return;
    }
    CALL(RECOMP_ORIGINAL(0x003FB270));
}

/* a packet's name: its mesh, the how-manieth of the image with it */
static struct { uint32_t mesh, n; } g_seen[4096];
static uint32_t g_packets, g_shot, g_shot_step; /* the step begins a new shot; the last one looked at */
static void mpff_image_begins(void) { memset(g_seen, 0, sizeof g_seen), g_packets = 0u; }
RECOMP_OVERRIDE(0x003689F8) {
    if (g_in) {
        const uint32_t p = ctx->r[0];
        uint32_t mesh = (mem_read32(ctx, p + 0x10u) * 0x9E3779B1u) ^ (mem_read32(ctx, p + 8u) * 0x85EBCA77u);
        mesh |= 1u;
        uint32_t h = (mesh ^ mesh >> 15) & 4095u;
        while (g_seen[h].mesh && g_seen[h].mesh != mesh) h = (h + 1u) & 4095u;
        g_seen[h].mesh = mesh;
        g_packet = mesh + g_seen[h].n++ * 0xC2B2AE35u, g_part = 0u, ++g_packets;
    }
    CALL(RECOMP_ORIGINAL(0x003689F8));
}
/* A new shot: the step's first view (0x008655C8, 4x4, put before everything else) looks from elsewhere at once, or turns
 * away at once, not gone on as it moved the step before. The step's images are then all its own. */
static int mpff_new_shot(Context *ctx) {
    static float view[16], moved, turned;
    float now[16], eye = 0.0f, turn = 1.0f;
    for (uint32_t w = 0; w < 16u; ++w) {
        const uint32_t bits = mem_read32(ctx, 0x008655C8u + w * 4u);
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
/* a projection put in the list (0x001E42A4: r0 where, r1: 4x4, kept there by its view, r2 its header): between the step
 * before's and this one's, but for a new shot's */
static struct { uint32_t at, step; float before[16], now[16]; int moves; } g_projections[64];
RECOMP_OVERRIDE(0x001E42A4) {
    const uint32_t to = ctx->r[0], from = ctx->r[1];
    uint32_t i = 0u;
    while (i < 64u && g_projections[i].at && g_projections[i].at != from) ++i;
    if (!g_in || i == 64u) {
        CALL(RECOMP_ORIGINAL(0x001E42A4));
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
        CALL(RECOMP_ORIGINAL(0x001E42A4));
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
/* a matrix put in the list (r0 where, r1: 4x4, the translation last, r2 its header): placed, followed by its packet */
RECOMP_OVERRIDE(0x001E4268) {
    if (!g_in) {
        CALL(RECOMP_ORIGINAL(0x001E4268));
        return;
    }
    const uint32_t to = ctx->r[0], from = ctx->r[1], header = ctx->r[2], sp = ctx->r[13], rows = sp - 0x40u;
    if (g_shot_step != g_step && from == 0x008655C8u) g_shot = mpff_new_shot(ctx), g_shot_step = g_step;
    for (uint32_t i = 0; i < 3u; ++i)
        for (uint32_t k = 0; k < 4u; ++k) mem_write32(ctx, rows + (i * 4u + k) * 4u, mem_read32(ctx, from + (k * 4u + i) * 4u));
    ctx->r[13] = rows, ctx->r[1] = rows, ctx->r[3] = (g_packet + g_part++ * 0x27D4EB2Fu) | 1u;
    ctx->r[12] = 77u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[13] = sp;
    if (ctx->r[12] && !g_shot) RETURN_TO(ctx->r[14]);
    ctx->r[0] = to, ctx->r[1] = from, ctx->r[2] = header; /* a new shot: noted by the host, the step's own written over it */
    CALL(RECOMP_ORIGINAL(0x001E4268));
}
