#include "overrides.h"
#include <stdlib.h>
#include <string.h>

/*
 * Kid Icarus: Uprising (EUR, 0004000000030200) - the game draws every image itself (Super Mario 3D Land's way).
 *
 * The loop (0x00102ACC) calls the phases of a step one after another (blx at 0x00102B10), 30 steps a second. Three matter:
 *   0x00BA9E20  before the draw: every render context put back to nothing known (task 0x00B6D408), the effects' time;
 *   0x00BA9F70  the draw: the scenes and the 2D of both screens, into the step's main list (bound) and the record list;
 *   0x00BA9FE0  the frame's end (0x009102A0: the list of the step before waited for; 0x00910524: the refreshes waited, the
 *               pictures swapped, the step's list run at 0x00910680, the two lists of the next step bound and emptied).
 * Here the step runs once, and the draw once per image shown: its list run, waited for and its picture given to the host's
 * queue at once, then the two lists' headers put back as they were for the next image. The frame's end does not run the
 * last one's list again. Every value is placed at the image's time where the game reads or sends it: by its address, or,
 * for the copies made on the stack (relative to the camera), by the object it belongs to. Below, one part each: the
 * particles, the 2D, the filters, the materials, the models, the sprites and rays, the lights, the textures, the texts.
 * nngx state 0x00DBC4F8: +0x9C the bound list, +0x11 running, +0x12, +0x18, +0x1C the lists by id (next at +0x40).
 */

enum { KI_NNGX = 0x00DBC4F8u, KI_SENTINEL = 0x001689E4u /* a literal, never run */, KI_DISPLAY = 0x00D63824u,
       KI_CURSOR = 0x00D4D19Cu, KI_HEADER = 0x40u, KI_DRAW_LR = 0x00102B14u };

static int ki_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = KI_SENTINEL;
    ctx->thumb = 0u;
    ctx->r[15] = entry;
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
        if (ctx->r[15] == KI_SENTINEL && !ctx->thumb) {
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

static uint32_t g_ki_step = 0u; /* the steps drawn */
static uint32_t g_ki_sub = 0u;  /* the image of the step */
static float g_ki_alpha = 1.0f; /* where the image is between the step before (0) and this one (1) */
static uint32_t g_ki_draw = 0u; /* the game's scene is being written for an image: the values sent are the host's to place */
static uint32_t g_ki_last = 0u; /* the step's last image was run and shown after its draw: the frame end's run is left out */

static uint32_t ki_list(Context *ctx, uint32_t id) {
    uint32_t list = id ? mem_read32(ctx, KI_NNGX + 0x1Cu + (id & 31u) * 4u) : 0u;
    while (list && mem_read32(ctx, list) != id) list = mem_read32(ctx, list + 0x40u);
    return list;
}

RECOMP_OVERRIDE(0x00BA9F70) {
    const uint32_t lr = ctx->r[14], display = mem_read32(ctx, KI_DISPLAY);
    g_ki_last = 0u;
    if (lr != KI_DRAW_LR || !display) {
        CALL(RECOMP_ORIGINAL(0x00BA9F70));
        return;
    }
    const uint32_t phase = ctx->r[0];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00BA9F70u, 0xF0u);
    if (!ctx->r[12] || !ctx->r[0]) {
        ctx->r[0] = phase, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x00BA9F70));
        return;
    }
    uint32_t keep_r[16], keep_vfp[32];
    for (uint32_t i = 0; i < 16u; ++i) keep_r[i] = ctx->r[i];
    for (uint32_t i = 0; i < 32u; ++i) keep_vfp[i] = ctx->vfp[i];

    ctx->r[0] = mem_read8(ctx, display + 0x54u); /* the refreshes a step lasts */
    ctx->r[12] = 81u;
    SVC(0x00BA9F70u, 0xF0u);
    ctx->r[0] = 2u; /* the game draws every image, every value placed where it reads it */
    ctx->r[12] = 51u;
    SVC(0x00BA9F70u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;

    const uint32_t at = mem_read32(ctx, display + 0x6Cu), bound = mem_read32(ctx, KI_NNGX + 0x9Cu);
    const uint32_t lists[2] = {bound, ki_list(ctx, mem_read32(ctx, display + 0x64u + (at & 1u) * 4u))};
    uint32_t header[2][KI_HEADER / 4u];
    for (uint32_t l = 0; l < 2u; ++l)
        for (uint32_t w = 0; lists[l] && w < KI_HEADER / 4u; ++w) header[l][w] = mem_read32(ctx, lists[l] + w * 4u);
    const uint32_t cursor = mem_read32(ctx, KI_CURSOR), end = mem_read32(ctx, KI_CURSOR + 4u);
    const uint8_t dirty = mem_read8(ctx, KI_NNGX + 0x18u);

    ++g_ki_step;
    for (uint32_t sub = 0; sub < count; ++sub) {
        if (sub) {
            for (uint32_t l = 0; l < 2u; ++l) /* empty again, as the frame's end left them */
                for (uint32_t w = 0; lists[l] && w < KI_HEADER / 4u; ++w) mem_write32(ctx, lists[l] + w * 4u, header[l][w]);
            mem_write32(ctx, KI_NNGX + 0x9Cu, bound);
            mem_write32(ctx, KI_CURSOR, cursor), mem_write32(ctx, KI_CURSOR + 4u, end);
            mem_write8(ctx, KI_NNGX + 0x18u, dirty);
            if (!ki_call(ctx, 0x00B6D408u)) return; /* the render contexts: nothing known of the GPU's state */
        }
        ctx->r[0] = sub, ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x00BA9F70u, 0xF0u);
        memcpy(&g_ki_alpha, &ctx->r[0], 4);
        ctx->r[0] = phase;
        g_ki_draw = 1u, g_ki_sub = sub;
        int ok = ki_call(ctx, 0x00BA9F70u);
        g_ki_draw = 0u;
        if (ok) ok = ki_call(ctx, 0x00168988u);       /* nngxRunCmdlist */
        if (ok) ok = ki_call(ctx, 0x00168F14u);       /* nngxWaitCmdlistDone */
        ctx->r[12] = 53u;
        SVC(0x00BA9F70u, 0xF0u);
        if (!ok) return;
        ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x00BA9F70u, 0xF0u);
        mem_write8(ctx, KI_NNGX + 0x11u, 0u);
        mem_write8(ctx, KI_NNGX + 0x12u, 0u);
        for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];
        for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
        if (sub + 1u == count) break;
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x00BA9F70u, 0xF0u);
        if (ctx->r[2] && sub + 1u < count - 1u) sub = count - 2u;
    }
    g_ki_last = 1u;
    RETURN_TO(lr);
}

/* nngxRunCmdlist: the frame end's, for a list already run and shown */
RECOMP_OVERRIDE(0x00168988) {
    if (g_ki_last && (ctx->r[14] == 0x00910684u || ctx->r[14] == 0x00991328u)) {
        g_ki_last = 0u;
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00168988));
}

/* The effects (nw::gfx's particle sets, drawn by 0x008DC764: r1 the model, r3 the set's rank): a set's shape holds its streams
 * (+0x34 how many, 28 bytes each from +0x38: what it is, its type, +8 how many floats, +9 written each step or not, +0xC two
 * buffers, the step's chosen by +0x30), a place a particle for its whole life, and the places alive (+0x1F8, two lists). The
 * step's values, kept at its first image, are written on their way from the step before's at each image, and as they were at
 * the last one. A particle born in a place left free by another one is where the step put it: one that jumped farther than
 * it did before and than its size. */
enum { KI_SHAPES = 512 };
typedef struct {
    uint32_t shape, step, flag, words, capacity, prev_ok;
    float *now, *before, *moved; /* capacity * words each */
    uint8_t *alive, *was;        /* a place each */
} KiParticles;
static KiParticles g_ki_parts[KI_SHAPES];

static KiParticles *ki_particles(uint32_t shape, uint32_t capacity, uint32_t words) {
    uint32_t h = shape * 2654435761u >> 23;
    KiParticles *p = 0;
    for (uint32_t k = 0; k < 64u; ++k, h = (h + 1u) & (KI_SHAPES - 1u)) {
        if (g_ki_parts[h].shape == shape) { p = &g_ki_parts[h]; break; }
        if (!p && (!g_ki_parts[h].shape || g_ki_parts[h].step + 8u < g_ki_step)) p = &g_ki_parts[h];
        if (!g_ki_parts[h].shape) break;
    }
    if (!p || (p->shape == shape && p->capacity == capacity && p->words == words)) return p;
    free(p->now), free(p->before), free(p->moved), free(p->alive), free(p->was);
    memset(p, 0, sizeof *p);
    p->now = calloc(capacity * words, 4u), p->before = calloc(capacity * words, 4u), p->moved = calloc(capacity * words, 4u);
    p->alive = calloc(capacity, 1u), p->was = calloc(capacity, 1u);
    if (!p->now || !p->before || !p->moved || !p->alive || !p->was) {
        free(p->now), free(p->before), free(p->moved), free(p->alive), free(p->was);
        memset(p, 0, sizeof *p);
        return 0;
    }
    p->shape = shape, p->capacity = capacity, p->words = words;
    return p;
}
static inline float ki_abs(float v) { return v < 0.0f ? -v : v; }
static void ki_place_particles(Context *ctx, uint32_t set, uint32_t shape) {
    const uint32_t capacity = mem_read32(ctx, shape + 0x2Cu), count = mem_read32(ctx, shape + 0x34u);
    const uint32_t second = mem_read8(ctx, shape + 0x30u) ? 4u : 0u;
    if (!capacity || capacity > 4096u || !count || count > 16u) return;
    uint32_t words = 0u, at[16], floats[16], what[16], live = 0u;
    for (uint32_t s = 0; s < count; ++s) {
        const uint32_t stream = shape + 0x38u + s * 28u;
        if (!mem_read8(ctx, stream + 9u) || mem_read32(ctx, stream + 4u) != 0x1406u) continue;
        what[live] = mem_read32(ctx, stream), floats[live] = mem_read8(ctx, stream + 8u);
        at[live] = mem_read32(ctx, stream + 0xCu + second);
        if (!at[live] || floats[live] > 4u) return;
        words += floats[live++];
    }
    if (!words) return;
    KiParticles *p = ki_particles(shape, capacity, words);
    if (!p) return;
    if (p->step != g_ki_step) { /* the step's values, kept once */
        const uint32_t went_on = p->step + 1u == g_ki_step && p->flag != second;
        float *f = p->before;
        uint8_t *a = p->was;
        p->before = p->now, p->now = f, p->was = p->alive, p->alive = a;
        const uint32_t had = p->prev_ok;
        p->prev_ok = went_on;
        for (uint32_t s = 0, w = 0; s < live; w += floats[s++])
            for (uint32_t i = 0; i < capacity; ++i)
                for (uint32_t k = 0; k < floats[s]; ++k) {
                    const uint32_t v = mem_read32(ctx, at[s] + (i * floats[s] + k) * 4u);
                    memcpy(&p->now[i * words + w + k], &v, 4);
                }
        memset(p->alive, 0, capacity);
        const uint32_t drawn = mem_read32(ctx, set + 0x4Cu), list = mem_read32(ctx, shape + 0x1F8u + second);
        uint32_t alive = mem_read32(ctx, drawn + 0xCCu), from = 0u, resource = mem_read32(ctx, set + 8u);
        if (resource && (mem_read32(ctx, resource) & 0x40000001u) == 0x40000001u && mem_read32(ctx, resource + 0x44u)) {
            const uint32_t r = resource + 0x44u + mem_read32(ctx, resource + 0x44u);
            if (!mem_read8(ctx, r + 4u)) from = mem_read32(ctx, drawn + 0xC8u) - alive;
        } else if (resource) from = 0u;
        if (alive > capacity || from + alive > capacity) alive = 0u;
        for (uint32_t i = 0; i < alive; ++i) {
            const uint32_t place = mem_read16(ctx, list + (from + i) * 2u);
            if (place < capacity) p->alive[place] = 1u;
        }
        for (uint32_t i = 0; i < capacity; ++i) {
            const float *now = p->now + i * words, *before = p->before + i * words;
            float *moved = p->moved + i * words;
            uint32_t goes_on = went_on && p->alive[i] && p->was[i];
            const uint32_t known = goes_on && had;
            float size = 0.0f;
            for (uint32_t s = 0, w = 0; s < live; w += floats[s++])
                if (what[s] == 1u) for (uint32_t k = 0; k < floats[s]; ++k) if (ki_abs(now[w + k]) > size) size = ki_abs(now[w + k]);
            for (uint32_t s = 0, w = 0; s < live && goes_on; w += floats[s++])
                for (uint32_t k = 0; what[s] == 0u && k < floats[s]; ++k) {
                    const float d = now[w + k] - before[w + k];
                    if (!(ki_abs(d) <= (known ? 4.0f * ki_abs(moved[w + k]) : 2.0f * size) + size)) goes_on = 0u;
                }
            for (uint32_t s = 0, w = 0; s < live; w += floats[s++])
                for (uint32_t k = 0; k < floats[s]; ++k) {
                    float d = goes_on ? now[w + k] - before[w + k] : 0.0f;
                    if (!(ki_abs(d) < 1e6f)) d = 0.0f;
                    if (what[s] == 2u && ki_abs(d) > 3.1415927f) d -= d > 0.0f ? 6.2831853f : -6.2831853f; /* an angle */
                    if (what[s] == 2u && ki_abs(d) > 3.1415927f) d = 0.0f;
                    if (what[s] >= 5u && what[s] <= 7u && ki_abs(d) > 0.124f) d = 0.0f; /* another picture of the texture */
                    moved[w + k] = d;
                }
        }
        p->step = g_ki_step, p->flag = second;
    }
    if (!p->prev_ok) return;
    const float back = 1.0f - g_ki_alpha;
    for (uint32_t s = 0, w = 0; s < live; w += floats[s++])
        for (uint32_t i = 0; i < capacity; ++i) {
            if (!p->alive[i]) continue;
            for (uint32_t k = 0; k < floats[s]; ++k) {
                const float v = p->now[i * words + w + k] - (back > 0.0f ? back * p->moved[i * words + w + k] : 0.0f);
                uint32_t bits;
                memcpy(&bits, &v, 4);
                mem_write32(ctx, at[s] + (i * floats[s] + k) * 4u, bits);
            }
        }
}
RECOMP_OVERRIDE(0x008DC764) {
    if (g_ki_draw && ctx->r[2])
        ki_place_particles(ctx, mem_read32(ctx, mem_read32(ctx, ctx->r[1] + 0x238u) + ctx->r[3] * 4u),
                           mem_read32(ctx, mem_read32(ctx, ctx->r[1] + 0x24Cu) + ctx->r[3] * 4u));
    CALL(RECOMP_ORIGINAL(0x008DC764));
}

/* The 2D of both screens (HUD, marks, sight, texts, fades): a layer (r0) holds the quads the draw makes again at each image
 * (4 corners of 24 bytes: x y z, colour RGBA8, u v; two buffers, the image's chosen by +0x14) and the words that draw them
 * (+0x44: a state, bit 31; or flags << 24 | arguments << 18 | first << 8 | quads, then the arguments), run by 0x0092E3AC from
 * word r1 to word r2, once an eye. Each quad is placed on its way from the same one of the step before: the one at the very
 * same place, else the nearest one showing the same piece of texture. A piece of texture only slides when it slid as much the
 * step before (else a digit that changes would). */
enum { KI_LAYERS = 4, KI_QUADS = 1024, KI_DRAWS = 512 };
#define KI_REACH 48.0f /* pixels a step */
typedef struct {
    float p[4][3], t[4][2]; /* the step's corners */
    uint32_t c[4], state;
    float slid[2], slides[2]; /* how far the texture slid this step, and what is placed of it */
    uint32_t from;            /* the same one in the step before's list, + 1 */
} KiQuad;
typedef struct { uint32_t state, shape, colours[3]; } KiDraw;
typedef struct {
    uint32_t layer, step, draws, quads;       /* the step's lists, and how many */
    uint32_t at_sub, at_word, at_draw, at_quad; /* the image placed so far (the other eye runs the same words again) */
    uint32_t old_draws, old_quads;
    KiQuad quad[2][KI_QUADS];
    KiDraw draw[2][KI_DRAWS];
    uint8_t used[KI_QUADS];
} KiLayer;
static KiLayer g_ki_layers[KI_LAYERS];

static uint32_t ki_mix8(uint32_t a, uint32_t b) { /* RGBA8, at the image's time */
    uint32_t out = 0u;
    for (uint32_t s = 0; s < 32u; s += 8u) {
        const float x = (float)(a >> s & 0xFFu), y = (float)(b >> s & 0xFFu);
        out |= (uint32_t)(x + (y - x) * g_ki_alpha + 0.5f) << s;
    }
    return out;
}
static float ki_readf(Context *ctx, uint32_t at) {
    const uint32_t v = mem_read32(ctx, at);
    float f;
    memcpy(&f, &v, 4);
    return f;
}
static void ki_writef(Context *ctx, uint32_t at, float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    mem_write32(ctx, at, v);
}
static void ki_match_quad(KiLayer *l, KiQuad *q, const KiQuad *old) {
    uint32_t best = KI_QUADS;
    float least = KI_REACH;
    for (uint32_t j = 0; j < l->old_quads; ++j) {
        if (l->used[j] || old[j].state != q->state) continue;
        float far = 0.0f;
        for (uint32_t k = 0; k < 8u; ++k) {
            const float d = ki_abs(q->p[k >> 1][k & 1u] - old[j].p[k >> 1][k & 1u]);
            if (!(d <= far)) far = d;
        }
        const uint32_t same = !memcmp(old[j].t, q->t, sizeof q->t);
        if (far == 0.0f && same) { best = j; break; }
        if (far > 0.0f && !same) continue;
        if (far < least) best = j, least = far;
    }
    if (best == KI_QUADS) return;
    l->used[best] = 1u;
    q->from = best + 1u;
    for (uint32_t k = 0; k < 2u; ++k) {
        const float d = q->t[0][k] - old[best].t[0][k], was = old[best].slid[k];
        uint32_t whole = 1u;
        for (uint32_t v = 1; v < 4u; ++v) whole &= ki_abs(q->t[v][k] - old[best].t[v][k] - d) < 1e-4f;
        q->slid[k] = whole ? d : 0.0f;
        q->slides[k] = ki_abs(d) < 0.25f && ki_abs(d) < 0.5f * (ki_abs(q->t[1][k] - q->t[0][k]) + ki_abs(q->t[2][k] - q->t[0][k])) &&
                       ki_abs(q->slid[k] - was) <= 0.25f * ki_abs(d) ? q->slid[k] : 0.0f;
    }
}
static void ki_place_2d(Context *ctx, uint32_t layer, uint32_t from, uint32_t to) {
    KiLayer *l = 0;
    for (uint32_t i = 0; i < KI_LAYERS && !l; ++i)
        if (g_ki_layers[i].layer == layer) l = &g_ki_layers[i];
    for (uint32_t i = 0; i < KI_LAYERS && !l; ++i)
        if (g_ki_layers[i].step + 8u < g_ki_step || !g_ki_layers[i].layer) l = &g_ki_layers[i], memset(l, 0, sizeof *l), l->layer = layer;
    if (!l) return;
    if (l->step != g_ki_step) {
        const uint32_t went_on = l->step + 1u == g_ki_step;
        l->old_draws = went_on ? l->draws : 0u, l->old_quads = went_on ? l->quads : 0u;
        l->step = g_ki_step, l->draws = l->quads = 0u;
        memset(l->used, 0, sizeof l->used);
        l->at_sub = ~0u;
    }
    if (l->at_sub != g_ki_sub) l->at_sub = g_ki_sub, l->at_word = l->at_draw = l->at_quad = 0u;
    if (from < l->at_word) return; /* the other eye: placed */
    l->at_word = to;
    KiQuad *now = l->quad[g_ki_step & 1u], *old = l->quad[~g_ki_step & 1u];
    KiDraw *draw = l->draw[g_ki_step & 1u], *was = l->draw[~g_ki_step & 1u];
    const uint32_t words = mem_read32(ctx, layer + 0x44u), second = mem_read32(ctx, layer + 0x14u) & 1u;
    const uint32_t corners = mem_read32(ctx, layer + 0x30u + second * 4u);
    uint32_t state = 0u;
    for (uint32_t w = from; w < to; ++w) {
        const uint32_t word = mem_read32(ctx, words + w * 4u);
        if (word >> 31) { state = word >> 20; continue; }
        const uint32_t arguments = word >> 18 & 63u, first = word >> 8 & 0x3FFu, quads = word & 0xFFu;
        const uint32_t d = l->at_draw++;
        if (d >= KI_DRAWS || l->at_quad + quads > KI_QUADS) return;
        const uint32_t fresh = d >= l->draws; /* the step's first image: kept */
        KiDraw *n = &draw[d];
        if (fresh) n->state = state, n->shape = word & 0x7F0000FFu, l->draws = d + 1u;
        /* the combiner's colours: the last arguments */
        uint32_t at = words + (w + 1u + arguments) * 4u;
        for (uint32_t k = 3u; k-- > 0u;) {
            if (!(word >> (28u + k) & 1u)) continue;
            at -= 4u;
            if (fresh) n->colours[k] = mem_read32(ctx, at);
            if (d < l->old_draws && was[d].state == n->state && was[d].shape == n->shape)
                mem_write32(ctx, at, ki_mix8(was[d].colours[k], n->colours[k]));
        }
        for (uint32_t i = 0; i < quads; ++i) {
            KiQuad *q = &now[l->at_quad++];
            const uint32_t v0 = corners + (first + i) * 96u;
            if (fresh) {
                memset(q, 0, sizeof *q);
                q->state = state;
                for (uint32_t v = 0; v < 4u; ++v) {
                    for (uint32_t k = 0; k < 3u; ++k) q->p[v][k] = ki_readf(ctx, v0 + v * 24u + k * 4u);
                    for (uint32_t k = 0; k < 2u; ++k) q->t[v][k] = ki_readf(ctx, v0 + v * 24u + 16u + k * 4u);
                    q->c[v] = mem_read32(ctx, v0 + v * 24u + 12u);
                }
                ki_match_quad(l, q, old);
                l->quads = l->at_quad;
            }
            if (!q->from || g_ki_alpha >= 1.0f) continue;
            const KiQuad *o = &old[q->from - 1u];
            const float back = 1.0f - g_ki_alpha;
            for (uint32_t v = 0; v < 4u; ++v) {
                for (uint32_t k = 0; k < 3u; ++k) ki_writef(ctx, v0 + v * 24u + k * 4u, q->p[v][k] - (q->p[v][k] - o->p[v][k]) * back);
                for (uint32_t k = 0; k < 2u; ++k) if (q->slides[k] != 0.0f) ki_writef(ctx, v0 + v * 24u + 16u + k * 4u, q->t[v][k] - q->slides[k] * back);
                if (q->c[v] != o->c[v]) mem_write32(ctx, v0 + v * 24u + 12u, ki_mix8(o->c[v], q->c[v]));
            }
        }
        w += arguments;
    }
}
RECOMP_OVERRIDE(0x0092E3AC) {
    if (g_ki_draw) ki_place_2d(ctx, ctx->r[0], ctx->r[1], ctx->r[2]);
    CALL(RECOMP_ORIGINAL(0x0092E3AC));
}

/* The full-screen filters (glow, colour, fades) build their combiner on the stack and write it by 0x001316B4 (r0 six stages of
 * 24 bytes; the colour at +0x12): placed by the filter's object, the call and how many
 * times the object made it in this image (one picture after another made smaller) */
enum { KI_COLOURS = 4096, KI_FILTERS = 128 };
typedef struct { uint32_t name, step, from, to; } KiColour;
static KiColour g_ki_colours[KI_COLOURS];
static uint32_t ki_colour(uint32_t name, uint32_t now) { /* a colour the step set, followed by its name, at the image's time */
    uint32_t h = (name |= 1u) * 2654435761u >> 20;
    KiColour *p = 0;
    for (uint32_t k = 0; k < 16u; ++k, h = (h + 1u) & (KI_COLOURS - 1u)) {
        KiColour *c = &g_ki_colours[h];
        if (c->name == name) { p = c; break; }
        if (!p && (!c->name || c->step + 8u < g_ki_step)) p = c;
    }
    if (!p) return now;
    if (p->name != name || p->step != g_ki_step) {
        p->from = p->name == name && p->step + 1u == g_ki_step ? p->to : now;
        p->name = name, p->step = g_ki_step, p->to = now;
    }
    return p->to == now ? ki_mix8(p->from, now) : now;
}
static uint32_t ki_times(uint32_t name) { /* how many times before in this image */
    static struct { uint32_t name, image, times; } seen[KI_FILTERS];
    const uint32_t image = g_ki_step << 4 | g_ki_sub;
    for (uint32_t i = 0; i < KI_FILTERS; ++i) {
        if (seen[i].name != name && seen[i].image >> 4 == g_ki_step) continue;
        if (seen[i].name != name || seen[i].image != image) seen[i].name = name, seen[i].image = image, seen[i].times = 0u;
        return seen[i].times++;
    }
    return 0u;
}
static uint32_t g_ki_filter = 0u; /* the object 0x0098E348 works for */
RECOMP_OVERRIDE(0x0098E348) {
    /* its parts that stay the same are written once and copied (+0x13128: 5 of {where, size, written}); those the step wrote
     * again are for each of its images */
    static uint32_t of = 0u, step = 0u, made = 0u;
    const uint32_t object = g_ki_filter = ctx->r[0];
    if (g_ki_draw && g_ki_sub && of == object && step == g_ki_step) {
        for (uint32_t i = 0; i < 5u; ++i)
            if (made >> i & 1u) mem_write8(ctx, object + 0x13130u + i * 12u, 0u);
    } else {
        of = object, step = g_ki_step, made = 0u;
        for (uint32_t i = 0; i < 5u; ++i) made |= (uint32_t)!mem_read8(ctx, object + 0x13130u + i * 12u) << i;
    }
    CALL(RECOMP_ORIGINAL(0x0098E348));
}
RECOMP_OVERRIDE(0x001316B4) {
    const uint32_t lr = ctx->r[14], stages = ctx->r[0];
    uint32_t object = 0u;
    switch (g_ki_draw ? lr : 0u) {
    case 0x007EE5FCu: object = ctx->r[5]; break;
    case 0x0080B028u: case 0x0080B400u: object = ctx->r[6]; break;
    case 0x00910B7Cu: case 0x00912E80u: case 0x009148C0u: case 0x0098D24Cu: object = ctx->r[4]; break;
    case 0x0098EA7Cu: case 0x0098EFC8u: case 0x0098F410u: case 0x0098F7C4u: case 0x0098FC3Cu: case 0x00990044u:
    case 0x009907F8u: object = g_ki_filter; break;
    }
    if (object) {
        uint32_t name = lr * 0x9E3779B1u ^ object * 0x85EBCA77u;
        name ^= ki_times(name) * 0xC2B2AE3Du;
        /* set up another way than the step before (a strength past 1: half of it, doubled), its colours are others */
        for (uint32_t at = stages; at < stages + 6u * 24u; at += 4u) {
            const uint32_t part = (at - stages) % 24u, v = mem_read32(ctx, at);
            name = (name ^ (part < 0x10u ? v : part == 0x10u ? v & 0xFFFFu : v >> 16)) * 0x01000193u;
        }
        for (uint32_t i = 0; i < 6u; ++i) {
            const uint32_t at = stages + i * 24u + 0x12u;
            uint32_t c = 0u;
            for (uint32_t k = 0; k < 4u; ++k) c |= (uint32_t)mem_read8(ctx, at + k) << k * 8u;
            c = ki_colour(name + i * 0x27D4EB2Eu, c);
            for (uint32_t k = 0; k < 4u; ++k) mem_write8(ctx, at + k, (uint8_t)(c >> k * 8u));
        }
    }
    CALL(RECOMP_ORIGINAL(0x001316B4));
}
/* A material's combiner, a stage (6 words copied from r1 to the list, r0; its colour the 5th), set from the model's own
 * material (r6, or r5 in the other drawer) */
RECOMP_OVERRIDE(0x005E1EA4) {
    const uint32_t lr = ctx->r[14];
    if (!g_ki_draw || (lr != 0x008EE42Cu && lr != 0x008E53BCu)) {
        CALL(RECOMP_ORIGINAL(0x005E1EA4));
        return;
    }
    const uint32_t to = ctx->r[0], from = ctx->r[1];
    uint32_t name = from * 0x9E3779B1u ^ ctx->r[lr == 0x008EE42Cu ? 6 : 5] * 0x85EBCA77u;
    for (uint32_t w = 0; w < 6u; ++w) if (w != 4u) name = (name ^ mem_read32(ctx, from + w * 4u)) * 0x01000193u;
    for (uint32_t w = 0; w < 6u; ++w) {
        const uint32_t v = mem_read32(ctx, from + w * 4u);
        mem_write32(ctx, to + w * 4u, w == 4u ? ki_colour(name, v) : v);
    }
    ctx->r[0] = to + 24u, ctx->r[1] = from + 24u;
    RETURN_TO(lr);
}

/* A copy on the stack has no address of its own: named by the call that sends it and what it is a copy for */
static uint32_t ki_name(Context *ctx, uint32_t lr) {
    uint32_t a = 0u, b = 0u;
    switch (lr) {
    case 0x008DC5F0u: case 0x008DC5A4u: /* a bone for a mesh: the skeleton's object, the bone's number */
        a = mem_read32(ctx, ctx->r[13] + 0x40u); /* the model (the r1 pushed) */
        b = mem_read32(ctx, ctx->r[9] + 4u);
        b = b ? mem_read32(ctx, ctx->r[9] + 4u + b + ctx->r[4] * 4u) + 1u : 0u;
        b = b << 1 | (ctx->r[5] != ctx->r[13]);
        break;
    case 0x008DCCC8u: a = ctx->r[8]; break;                        /* a rigid mesh: the model */
    case 0x008DFF9Cu: a = ctx->r[4]; break;                        /* a skinned model's own */
    case 0x008FC310u: case 0x008FC2F0u: case 0x008FC2D4u: /* a texture's place: the material, the unit */
        a = ctx->r[6], b = ctx->r[5] + 1u; break;
    case 0x008DC8C8u: case 0x008DC92Cu: case 0x008DC938u: case 0x008DC944u: case 0x008DCA30u: case 0x008DCA90u:
    case 0x008DCAACu: a = ctx->r[6]; break;                        /* particles: their set */
    }
    if (!a) return 0u;
    const uint32_t name = (lr * 0x9E3779B1u) ^ (a * 0x85EBCA77u) ^ (b * 0xC2B2AE3Du);
    return name ? name : 1u;
}
/* A model put away out of sight, then set in its place (the menus keep theirs high above): its name changes with the jump,
 * so nothing takes it there. A jump: much more than it moved the step before, from out of the view to its middle (a sight
 * thrown across by a blow goes on its way). */
static uint32_t ki_gone(Context *ctx, uint32_t name, uint32_t rows) {
    enum { KI_MODELS = 8192 };
    static struct { uint32_t name, step, jumps; float at[3], moved; } of[KI_MODELS];
    uint32_t h = name * 2654435761u >> 19, i = KI_MODELS;
    for (uint32_t k = 0; k < 16u; ++k, h = (h + 1u) & (KI_MODELS - 1u)) {
        if (of[h].name == name) { i = h; break; }
        if (i == KI_MODELS && (!of[h].name || of[h].step + 8u < g_ki_step)) i = h;
    }
    if (i == KI_MODELS) return name;
    if (of[i].name != name || of[i].step != g_ki_step) { /* the step's first image */
        const uint32_t known = of[i].name == name && of[i].step + 1u == g_ki_step;
        float far = 0.0f;
        const float *at = of[i].at;
        const uint32_t out = ki_abs(at[0]) > ki_abs(at[2]) || ki_abs(at[1]) > ki_abs(at[2]);
        if (of[i].name != name) of[i].name = name, of[i].jumps = 0u, of[i].moved = 0.0f;
        for (uint32_t k = 0; k < 3u; ++k) {
            const float v = ki_readf(ctx, rows + k * 16u + 12u), d = ki_abs(v - of[i].at[k]);
            if (known && d > far) far = d;
            of[i].at[k] = v;
        }
        if (far > 8.0f * of[i].moved + 10.0f && out && 2.0f * ki_abs(at[0]) < ki_abs(at[2]) &&
            2.0f * ki_abs(at[1]) < ki_abs(at[2])) ++of[i].jumps, far = 0.0f;
        of[i].moved = far, of[i].step = g_ki_step;
    }
    return name ^ of[i].jumps * 0x27D4EB2Fu;
}
/* native for a send of rows (plain by address; keyed when the source is on the stack), 0: the game's own */
static uint32_t ki_send(Context *ctx, uint32_t plain, uint32_t keyed) {
    if (!g_ki_draw) return 0u;
    const uint32_t from = ctx->r[1];
    if (from + 0x10000u < ctx->r[13] || from > ctx->r[13] + 0x10000u) return plain;
    const uint32_t name = ki_name(ctx, ctx->r[14]);
    if (!name) return plain;
    const uint32_t lr = ctx->r[14]; /* places of a texture and particles have no such rows */
    ctx->r[3] = lr == 0x008DC5F0u || lr == 0x008DC5A4u || lr == 0x008DCCC8u || lr == 0x008DFF9Cu ? ki_gone(ctx, name, from) : name;
    return keyed;
}
#define KI_SEND(address, OVERRIDE, ORIGINAL, number) \
    OVERRIDE { \
        const uint32_t n = number; \
        if (n) { \
            ctx->r[12] = n; \
            SVC(address, 0xF0u); \
            if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]); \
        } \
        CALL(ORIGINAL); \
    }
KI_SEND(0x005E1854u, RECOMP_OVERRIDE(0x005E1854), RECOMP_ORIGINAL(0x005E1854), ki_send(ctx, 27u, 78u))
KI_SEND(0x005E1910u, RECOMP_OVERRIDE(0x005E1910), RECOMP_ORIGINAL(0x005E1910), g_ki_draw ? 22u : 0u)
KI_SEND(0x005E195Cu, RECOMP_OVERRIDE(0x005E195C), RECOMP_ORIGINAL(0x005E195C), g_ki_draw ? 23u : 0u)
KI_SEND(0x001131F8u, RECOMP_OVERRIDE(0x001131F8), RECOMP_ORIGINAL(0x001131F8), ki_send(ctx, 21u, 77u))
KI_SEND(0x00113234u, RECOMP_OVERRIDE(0x00113234), RECOMP_ORIGINAL(0x00113234), g_ki_draw ? 22u : 0u)

/* What is set in the scene facing the camera, made again by the draw for each image, relative to the camera: the sprites
 * (0x006F2300: the marks over the enemies, the flares; the farthest first; 17 words: place, size, shift, turn, corners,
 * colour, piece of texture) and the rays (0x006533EC: a chain of pairs; 18 words: place, side, three directions, piece of
 * texture, colour). A sprite is the nearest one of the step before's showing the same piece, a ray's corner the same one of
 * as many. The camera's turn (a copy, and each eye's) is read here too. */
enum { KI_SPRITES = 1024 };
static void ki_place_sprites(Context *ctx, uint32_t vertices, uint32_t count, uint32_t rays) {
    static struct { uint32_t step, n[2]; uint32_t v[2][KI_SPRITES][18]; int16_t from[KI_SPRITES]; } of[2];
    const uint32_t words = 17u + rays, colour = rays ? 17u : 12u, piece = 13u;
    const uint32_t now = g_ki_step & 1u, old = now ^ 1u;
    if (count > KI_SPRITES) return;
    if (of[rays].step != g_ki_step) { /* the step's, kept once */
        static uint8_t used[KI_SPRITES];
        if (of[rays].step + 1u != g_ki_step) of[rays].n[old] = 0u;
        of[rays].step = g_ki_step, of[rays].n[now] = count;
        memset(used, 0, sizeof used);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t *v = of[rays].v[now][i];
            for (uint32_t w = 0; w < words; ++w) v[w] = mem_read32(ctx, vertices + (i * words + w) * 4u);
            float p[3], least;
            memcpy(p, v, sizeof p);
            least = 0.04f * (p[0] * p[0] + p[1] * p[1] + p[2] * p[2]); /* a fifth of how far it is */
            of[rays].from[i] = -1;
            for (uint32_t j = rays ? i : 0u; j < of[rays].n[old] && (!rays || (j == i && of[rays].n[old] == count)); ++j) {
                const uint32_t *b = of[rays].v[old][j];
                float q[3], far = 0.0f;
                if (used[j] || memcmp(b + piece, v + piece, 16u) || (!rays && memcmp(b + 8, v + 8, 16u))) continue;
                memcpy(q, b, sizeof q);
                for (uint32_t k = 0; k < 3u; ++k) far += (p[k] - q[k]) * (p[k] - q[k]);
                if (far < least) least = far, of[rays].from[i] = (int16_t)j;
            }
            if (of[rays].from[i] >= 0) used[of[rays].from[i]] = 1u;
        }
    }
    if (of[rays].n[now] != count) return;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t *v = of[rays].v[now][i], *b = of[rays].from[i] < 0 ? v : of[rays].v[old][of[rays].from[i]];
        for (uint32_t w = 0; w < words; ++w) {
            uint32_t value = v[w];
            if (w == colour) value = ki_mix8(b[w], v[w]);
            else if (b[w] != v[w] && g_ki_alpha < 1.0f) {
                float x, y;
                memcpy(&x, &b[w], 4), memcpy(&y, &v[w], 4);
                if (!rays && w == 7u && ki_abs(y - x) > 3.1415927f) x += y > x ? 6.2831853f : -6.2831853f; /* an angle */
                y -= (y - x) * (1.0f - g_ki_alpha);
                memcpy(&value, &y, 4);
            }
            mem_write32(ctx, vertices + (i * words + w) * 4u, value);
        }
    }
}
static void ki_floats(Context *ctx, uint32_t at, uint32_t words) {
    ctx->r[0] = at, ctx->r[1] = words, ctx->r[2] = 2u, ctx->r[12] = 82u;
    ctx->host->svc(ctx, 0xF0u);
}
static int ki_sprites(Context *ctx, uint32_t entry) {
    uint32_t r[4];
    for (uint32_t k = 0; k < 4u; ++k) r[k] = ctx->r[k];
    uint32_t scene = mem_read32(ctx, 0x00D63854u);
    if (scene) scene = mem_read32(ctx, mem_read32(ctx, scene + 0x44u) + 4u) + 0x5Cu;
    if (scene) {
        ki_floats(ctx, scene, 12u);
        for (uint32_t eye = 0; eye < 2u; ++eye) {
            const uint32_t camera = mem_read32(ctx, scene + 0x70u + eye * 4u);
            if (camera) ki_floats(ctx, camera + 0x148u, 16u), ki_floats(ctx, camera + 0x1A8u, 12u);
        }
    }
    for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    if (!ki_call(ctx, entry)) return 0;
    ctx->r[12] = 69u;
    ctx->host->svc(ctx, 0xF0u);
    return 1;
}
RECOMP_OVERRIDE(0x006F2300) {
    const uint32_t lr = ctx->r[14];
    if (!g_ki_draw || lr == KI_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x006F2300));
        return;
    }
    ki_place_sprites(ctx, mem_read32(ctx, ctx->r[0] + 0x210u + (mem_read32(ctx, ctx->r[0] + 0x10u) & 1u) * 4u),
                     mem_read32(ctx, ctx->r[0] + 0xCu), 0u);
    if (ki_sprites(ctx, 0x006F2300u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x006533EC) {
    const uint32_t lr = ctx->r[14];
    if (!g_ki_draw || lr == KI_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x006533EC));
        return;
    }
    /* the buffers by their physical address */
    ki_place_sprites(ctx, mem_read32(ctx, ctx->r[0] + 0x12938u + (mem_read32(ctx, ctx->r[0] + 0x14u) & 1u) * 4u) - 0x0C000000u,
                     mem_read32(ctx, ctx->r[0] + 0x10u), 1u);
    if (ki_sprites(ctx, 0x006533ECu)) RETURN_TO(lr);
}

/* Values the draw makes on the stack (r1) for a leaf that sends them, placed by a name while it does */
static int ki_named_call(Context *ctx, uint32_t entry, uint32_t words, uint32_t kind, uint32_t name) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
    ctx->r[0] = r1, ctx->r[1] = words, ctx->r[2] = kind, ctx->r[3] = name | 1u, ctx->r[12] = 82u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
    if (!ki_call(ctx, entry)) return 0;
    const uint32_t end0 = ctx->r[0], end1 = ctx->r[1];
    ctx->r[12] = 69u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = end0, ctx->r[1] = end1;
    return 1;
}
/* a light's direction, turned with the camera (r0 which of the GPU's, r6 the light, r7 as r0) */
RECOMP_OVERRIDE(0x008E1764) {
    const uint32_t lr = ctx->r[14];
    if (!g_ki_draw || lr == KI_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x008E1764));
        return;
    }
    if (ki_named_call(ctx, 0x008E1764u, 3u, 0x102u, lr * 0x9E3779B1u ^ ctx->r[6] * 0x85EBCA77u ^ ctx->r[0] << 8)) RETURN_TO(lr);
}
/* a texture's place (a row of 4 for each coordinate), on the stack: named by its material and unit. It goes on only as it
 * did at the step before, else the pictures of one another in a texture would slide (the menus' turning figure) */
static int ki_texture(Context *ctx, uint32_t entry, uint32_t words) {
    const uint32_t lr = ctx->r[14];
    if (!g_ki_draw || (lr != 0x008FC2D4u && lr != 0x008FC2F0u && lr != 0x008FC310u)) return 0;
    const uint32_t name = ki_name(ctx, lr);
    if (!name || !ki_named_call(ctx, entry, words, 0x100u, name)) return !!name;
    ctx->r[14] = lr;
    return 2;
}
#define KI_TEXTURE(address, OVERRIDE, ORIGINAL, words, number) \
    OVERRIDE { \
        const int texture = ctx->r[14] == KI_SENTINEL ? 0 : ki_texture(ctx, address, words); \
        if (texture == 2) RETURN_TO(ctx->r[14]); \
        if (texture) return; \
        const uint32_t n = ctx->r[14] == KI_SENTINEL ? 0u : number; \
        if (n) { \
            ctx->r[12] = n; \
            SVC(address, 0xF0u); \
            if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]); \
        } \
        CALL(ORIGINAL); \
    }
KI_TEXTURE(0x005E188Cu, RECOMP_OVERRIDE(0x005E188C), RECOMP_ORIGINAL(0x005E188C), 12u, ki_send(ctx, 21u, 77u))
KI_TEXTURE(0x005E17CCu, RECOMP_OVERRIDE(0x005E17CC), RECOMP_ORIGINAL(0x005E17CC), 8u, g_ki_draw ? 28u : 0u)
KI_TEXTURE(0x005E1800u, RECOMP_OVERRIDE(0x005E1800), RECOMP_ORIGINAL(0x005E1800), 8u, 0u)

/* The texts: printed again for each image into a writer (r1; its glyphs at [+0x44]+0x20, 44 bytes each: place and size,
 * two colours, the piece of the font's picture, its sheet), then turned into commands by 0x005C7ACC. A glyph follows the one
 * the same writer held at the step before, by the longest run of the same letters, the nearest one first. */
enum { KI_WRITERS = 64, KI_GLYPHS = 256, KI_GLYPH = 11 };
typedef struct {
    uint32_t name, step, n[2];
    uint32_t g[2][KI_GLYPHS][KI_GLYPH];
    int16_t from[KI_GLYPHS];
} KiText;
static KiText g_ki_texts[KI_WRITERS];
static float ki_glyph_far(const uint32_t *a, const uint32_t *b) { /* how far apart, or -1: another letter */
    float far = 0.0f, p[2], q[2];
    if (memcmp(a + 6, b + 6, 20u)) return -1.0f;
    memcpy(p, a, sizeof p), memcpy(q, b, sizeof q);
    for (uint32_t k = 0; k < 2u; ++k) if (!(ki_abs(p[k] - q[k]) <= far)) far = ki_abs(p[k] - q[k]);
    return far < KI_REACH ? far : -1.0f;
}
static void ki_place_text(Context *ctx, uint32_t writer) {
    const uint32_t held = mem_read32(ctx, writer + 0x44u), name = writer | 1u;
    uint32_t count = mem_read16(ctx, held + 4u);
    if (count > mem_read16(ctx, held + 6u)) count = mem_read16(ctx, held + 6u);
    if (!count || count > KI_GLYPHS) return;
    const uint32_t key = name ^ ki_times(name) * 0x9E3779B1u;
    KiText *t = 0;
    for (uint32_t i = 0; i < KI_WRITERS && !t; ++i) if (g_ki_texts[i].name == key) t = &g_ki_texts[i];
    for (uint32_t i = 0; i < KI_WRITERS && !t; ++i)
        if (!g_ki_texts[i].name || g_ki_texts[i].step + 8u < g_ki_step) t = &g_ki_texts[i], t->name = key, t->step = 0u, t->n[0] = t->n[1] = 0u;
    if (!t) return;
    const uint32_t now = g_ki_step & 1u, old = now ^ 1u;
    if (t->step != g_ki_step) { /* the step's, kept once */
        uint8_t used[KI_GLYPHS] = {0};
        if (t->step + 1u != g_ki_step) t->n[old] = 0u;
        t->step = g_ki_step, t->n[now] = count;
        for (uint32_t i = 0; i < count * KI_GLYPH; ++i) t->g[now][0][i] = mem_read32(ctx, held + 0x20u + i * 4u);
        for (uint32_t i = 0; i < count;) {
            uint32_t run = 0u, at = 0u;
            float least = 0.0f;
            for (uint32_t j = 0; j < t->n[old]; ++j) {
                const float far = used[j] ? -1.0f : ki_glyph_far(t->g[now][i], t->g[old][j]);
                uint32_t r = far >= 0.0f;
                if (!r) continue;
                while (i + r < count && j + r < t->n[old] && !used[j + r] && ki_glyph_far(t->g[now][i + r], t->g[old][j + r]) >= 0.0f) ++r;
                if (r > run || (r == run && far < least)) run = r, at = j, least = far;
            }
            if (!run) { t->from[i++] = -1; continue; }
            for (uint32_t r = 0; r < run; ++r) t->from[i++] = (int16_t)(at + r), used[at + r] = 1u;
        }
    }
    if (t->n[now] != count || g_ki_alpha >= 1.0f) return;
    for (uint32_t i = 0; i < count; ++i) {
        if (t->from[i] < 0) continue;
        const uint32_t *v = t->g[now][i], *b = t->g[old][t->from[i]], to = held + 0x20u + i * 44u;
        for (uint32_t k = 0; k < 4u; ++k) {
            float x, y;
            memcpy(&x, &b[k], 4), memcpy(&y, &v[k], 4);
            if (x != y) ki_writef(ctx, to + k * 4u, y - (y - x) * (1.0f - g_ki_alpha));
        }
        for (uint32_t k = 4; k < 6u; ++k) if (b[k] != v[k]) mem_write32(ctx, to + k * 4u, ki_mix8(b[k], v[k]));
    }
}
RECOMP_OVERRIDE(0x005C7ACC) {
    if (g_ki_draw) ki_place_text(ctx, ctx->r[1]);
    CALL(RECOMP_ORIGINAL(0x005C7ACC));
}
