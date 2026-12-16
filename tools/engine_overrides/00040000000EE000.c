#include "overrides.h"
#include <stdlib.h>
#include <string.h>

/*
 * Super Smash Bros. for Nintendo 3DS (EUR, 00040000000EE000) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * The game's loop (called at 0x00107118) calls its draw, 0x0053F470 (RenderSystem 0x00BE0898: both screens' lists written
 * into nngx's, 0x00C4E728), then the frame's end, 0x0010B11C (called at 0x001071B4: the lists sent; waited for by
 * 0x00172A24). The step runs once, as on the console; here its draw, its sending and the wait are done once per image shown
 * (native 51, 12), each image given to the host's queue (54, 7), and the loop's own frame's end skipped: done already.
 * What moves is placed where it is at the image's time before the draw reads it, and put back after the list ran (53):
 *   the cameras (RenderSystem +0x754), unless they were cut;
 *   the models (0x0077F5D8, 0x0077F370 for their shadow): bones, place and colour, by their address;
 *   the materials' texture coordinates (0x00991394): grounds, rails, skies;
 *   the particles (nn::eft, 0x0038FF70): moved on once a step, their list placed by the host (83);
 *   the 2D (Lumen, its texts, flx): its vertices as the draw writes them, by the node that draws them.
 * The host's list pass blends the rest of the vertex arrays (the train's smoke: a mesh a step), not these (82, kind 3).
 * What the draw uses up (2D queues, counters, the bottom screen's turn) is put back before an added image.
 * Needs of the host: one interrupt for a fill of two buffers, or the top screen stops at the choice of characters.
 * SSB_TEST (a test): 1 camera at the step's, 2 no list pass, 4 nothing placed, 8 particles at the step's.
 */
enum { SSB_SENTINEL = 0x0053F4E0u, SSB_RS = 0x00BE0898u };
static inline int ssb_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    ctx->r[14] = SSB_SENTINEL;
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
        if (ctx->r[15] == SSB_SENTINEL && !ctx->thumb) {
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

#define SSB_HOST(n, next) do { ctx->r[12] = (n); SVC(next, 0xF0u); } while (0)
enum { SSB_DRAW = 0x0053F470u, SSB_END = 0x0010B11Cu, SSB_WAIT = 0x00172A24u };
static uint32_t g_sub, g_draw, g_added, g_gen, g_shown;
static int g_test = -1;

/* RenderSystem's cameras: floats +0x754 to +0x844 (projections, eyes, targets, ups), set by each step, read by 0x0075F17C */
enum { CAM_AT = 0x754u, CAM_N = 60 };
static float g_cam_prev[CAM_N], g_cam_cur[CAM_N];
static uint32_t g_cam_ok;
static float ssb_dist(const float *a, const float *b) {
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z;
}

/* a model's matrices placed at the image's time the first time the image reads them (r0: the model) */
enum { SSB_MODELS = 2048 };
static uint32_t g_model[SSB_MODELS], g_model_gen[SSB_MODELS];
static void ssb_place(Context *ctx, uint32_t address, uint32_t vec4s) {
    ctx->r[0] = 0u, ctx->r[1] = vec4s, ctx->r[2] = address, ctx->r[3] = 0u;
    SSB_HOST(68u, SSB_DRAW);
}
static void ssb_model(Context *ctx, uint32_t m) {
    if (g_test & 4) return;
    if (!g_draw || m < 0x00100000u) return;
    uint32_t h = m * 2654435761u >> 21;
    for (uint32_t k = 0; k < SSB_MODELS; ++k, h = (h + 1u) & (SSB_MODELS - 1u)) {
        if (g_model_gen[h] != g_gen) break;
        if (g_model[h] == m) return;
    }
    g_model[h] = m, g_model_gen[h] = g_gen;
    uint32_t r[16], f[32];
    for (int i = 0; i < 16; ++i) r[i] = ctx->r[i];
    for (int i = 0; i < 32; ++i) f[i] = ctx->vfp[i];
    const uint32_t sk = m + 0x50u;
    int ok = 1;
    if (mem_read8(ctx, mem_read32(ctx, m + 0xCu)) && !mem_read8(ctx, m + 0xFFu)) { /* its bones' matrices, made as the draw would */
        ctx->r[0] = sk, ctx->r[1] = m + 0x94u, ctx->r[2] = 0u;
        ok = ssb_call(ctx, 0x0098D438u);
        if (ok) mem_write8(ctx, m + 0xFFu, 1u);
    }
    if (ok) {
        const uint32_t n = mem_read32(ctx, sk + 8u), at = mem_read32(ctx, sk + 0x14u);
        ssb_place(ctx, m + 0x94u, 3u);
        ctx->r[0] = m + 0x20u, ctx->r[1] = 3u, ctx->r[2] = 2u, ctx->r[3] = 0u; /* its colour */
        SSB_HOST(82u, SSB_DRAW);
        if (at && n < 1024u)
            for (uint32_t i = 0; i < n; i += 32u) ssb_place(ctx, at + i * 0x30u, (n - i < 32u ? n - i : 32u) * 3u);
    }
    if (mem_read8(ctx, m + 0xFCu)) mem_write8(ctx, m + 0xFEu, 1u); /* it turns to the camera (0x0077FADC, in place): each image, its bones being put back as they were */
    for (int i = 0; i < 16; ++i) ctx->r[i] = r[i];
    for (int i = 0; i < 32; ++i) ctx->vfp[i] = f[i];
}
RECOMP_OVERRIDE(0x0077F370) { ssb_model(ctx, ctx->r[0]); CALL(RECOMP_ORIGINAL(0x0077F370)); } /* its shadow's place */
RECOMP_OVERRIDE(0x0077F5D8) { ssb_model(ctx, ctx->r[0]); CALL(RECOMP_ORIGINAL(0x0077F5D8)); }

/* the materials' texture coordinates (nw::h3d, three of 0x18 bytes at r0 +0x94: scale, angle, place from +4), sent by 0x00991394
 * with each material: grounds, rivers and skies slide by them. Placed for the send alone */
enum { UV_N = 8192 };
typedef struct { uint32_t at, step; float was[5], now[5], by[2]; } Uv;
static Uv g_uv[UV_N];
static uint32_t g_step;
static float g_alpha;
static float ssb_abs(float f) { return f < 0.0f ? -f : f; }
static Uv *ssb_uv(Context *ctx, uint32_t at) {
    uint32_t h = at * 2654435761u >> 19, k = 0;
    while (k < 16u && g_uv[h].at && g_uv[h].at != at && g_uv[h].step + 1u >= g_step) h = (h + 1u) & (UV_N - 1u), ++k;
    if (k == 16u) return 0;
    Uv *u = &g_uv[h];
    float f[5];
    for (uint32_t i = 0; i < 5u; ++i) { const uint32_t w = mem_read32(ctx, at + 4u + i * 4u); memcpy(&f[i], &w, 4); }
    if (u->at != at || u->step + 1u < g_step) { /* not drawn the step before */
        memset(u, 0, sizeof *u);
        u->at = at;
        memcpy(u->was, f, sizeof f), memcpy(u->now, f, sizeof f);
    } else if (u->step != g_step) {
        for (uint32_t i = 0; i < 2u; ++i) { const float d = u->now[3u + i] - u->was[3u + i]; u->by[i] = d - (float)(int)(d + (d < 0.0f ? -0.5f : 0.5f)); }
        memcpy(u->was, u->now, sizeof f), memcpy(u->now, f, sizeof f);
    }
    u->step = g_step;
    return u;
}
RECOMP_OVERRIDE(0x00991394) {
    const uint32_t lr = ctx->r[14], n = mem_read32(ctx, ctx->r[13]), at = ctx->r[0] + 0x94u;
    if (!g_draw || lr == SSB_SENTINEL || n > 3u) { CALL(RECOMP_ORIGINAL(0x00991394)); return; }
    uint32_t kept[15], placed = 0u;
    for (uint32_t c = 0; c < n; ++c) {
        const uint32_t to = at + c * 0x18u;
        const Uv *u = ssb_uv(ctx, to);
        if (!u || g_alpha > 0.999f || (g_test & 4) || !memcmp(u->was, u->now, sizeof u->was)) continue;
        float v[5];
        int jumps = 0;
        for (uint32_t i = 0; i < 5u; ++i) {
            float d = u->now[i] - u->was[i];
            if (i >= 3u) { /* it starts again from the other side of its texture; by jumps, it is another picture of it */
                d -= (float)(int)(d + (d < 0.0f ? -0.5f : 0.5f));
                jumps |= ssb_abs(d) > 0.03f && ssb_abs(d - u->by[i - 3u]) > 0.5f * ssb_abs(d);
            }
            v[i] = u->now[i] - d * (1.0f - g_alpha);
        }
        if (jumps) continue;
        for (uint32_t i = 0; i < 5u; ++i) {
            uint32_t w;
            memcpy(&w, &v[i], 4);
            kept[c * 5u + i] = mem_read32(ctx, to + 4u + i * 4u);
            mem_write32(ctx, to + 4u + i * 4u, w);
        }
        placed |= 1u << c;
    }
    if (!placed) { CALL(RECOMP_ORIGINAL(0x00991394)); return; }
    const int ok = ssb_call(ctx, 0x00991394u);
    for (uint32_t i = 0; i < n * 5u; ++i)
        if (placed >> i / 5u & 1u) mem_write32(ctx, at + i / 5u * 0x18u + 4u + i % 5u * 4u, kept[i]);
    if (ok) RETURN_TO(lr);
}

/* left to the step's last image: the queues the draw empties, the frees counted in frames */
RECOMP_OVERRIDE(0x00762C18) { if (g_added) RETURN_TO(ctx->r[14]); CALL(RECOMP_ORIGINAL(0x00762C18)); }
RECOMP_OVERRIDE(0x007858E8) { if (g_added) RETURN_TO(ctx->r[14]); CALL(RECOMP_ORIGINAL(0x007858E8)); }
/* the loading picture's fade: once a step */
RECOMP_OVERRIDE(0x0075EBC0) { if (g_added) RETURN_TO(ctx->r[14]); CALL(RECOMP_ORIGINAL(0x0075EBC0)); }

/* the particles (nn::eft): moved on by their draw (0x0038FF70, r3 set: drawn only), once a step, at its first image; their
 * list (made whole each draw, r0 +8 where it starts) placed at the image's time by the host before it is linked */
RECOMP_OVERRIDE(0x0038FF70) { if (g_draw && g_sub) ctx->r[3] = 1u; CALL(RECOMP_ORIGINAL(0x0038FF70)); }
RECOMP_OVERRIDE(0x007B04A8) {
    if (!g_draw || ctx->r[14] == SSB_SENTINEL) { CALL(RECOMP_ORIGINAL(0x007B04A8)); return; }
    const uint32_t lr = ctx->r[14], start = mem_read32(ctx, ctx->r[0] + 8u);
    uint32_t r[16];
    for (int i = 4; i < 14; ++i) r[i] = ctx->r[i];
    if (!ssb_call(ctx, 0x007B04A8u)) return;
    const uint32_t size = ctx->r[0], end = ctx->r[1];
    if (!(g_test & 12)) {
        ctx->r[0] = start, ctx->r[1] = size;
        SSB_HOST(83u, 0x007B04A8u);
    }
    for (int i = 4; i < 14; ++i) ctx->r[i] = r[i];
    ctx->r[0] = size, ctx->r[1] = end;
    RETURN_TO(lr);
}

/* the 2D: every picture of Lumen (the game's Flash), of its texts and of flx is a few vertices the draw writes itself, on the
 * CPU, into the batches' arrays (0x007768E4 gives room for TextureVertex, 6 words: x y z u v colour; 0x00776754 for
 * ColorVertex, 4: x y z colour), each image anew. Placed there just before they are drawn (0x0077668C): followed by what
 * draws them (a Lumen node, 0x0087756C; an flx system, 0x007EC02C) and their rank in it */
enum { E2D = 4096, W2D = 98304 };
typedef struct { uint32_t name, at, n, per, words, next; float dx, dy, du, dv; } Elem2d;
typedef struct { Elem2d e[E2D]; uint32_t w[W2D], head[4096], count, used; } Set2d;
static Set2d g_2d[2];
static uint32_t g_2d_now, g_2d_placed, g_2d_node, g_2d_rank;
static void ssb_2d_start(uint32_t step) {
    if (step) g_2d_now ^= 1u;
    g_2d[g_2d_now].count = g_2d[g_2d_now].used = g_2d_placed = g_2d_node = g_2d_rank = 0u;
    memset(g_2d[g_2d_now].head, 0, sizeof g_2d[0].head);
}
static void ssb_2d_add(uint32_t at, uint32_t n, uint32_t per) {
    Set2d *s = &g_2d[g_2d_now];
    if (s->count >= E2D || s->used + n * per > W2D) return; /* shortcut: 4096 pictures an image, the others at the step's place */
    Elem2d *e = &s->e[s->count++];
    e->name = (g_2d_node ^ per) * 2654435761u + g_2d_rank++ * 40503u;
    e->at = at, e->n = n, e->per = per, e->words = s->used, e->dx = e->dy = e->du = e->dv = 0.0f;
    s->used += n * per;
    e->next = s->head[e->name >> 20], s->head[e->name >> 20] = s->count;
}
static float ssb_f(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
static uint32_t ssb_w(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }
/* went farther than a picture does in a step, and not as the step before: put elsewhere */
static int ssb_put(float d, float before) { return !(ssb_abs(d) <= 32.0f) && !(ssb_abs(d - before) <= 0.5f * ssb_abs(d)); }
/* told to the host, whose list pass (native 51, 12: the smoke's meshes, one a step) would place these vertices a second time */
static void ssb_2d_placed(Context *ctx, uint32_t from, uint32_t to) {
    if (from == to) return;
    ctx->r[0] = from, ctx->r[1] = (to - from) / 4u, ctx->r[2] = 3u, ctx->r[3] = 0u;
    SSB_HOST(82u, SSB_DRAW);
}
static void ssb_2d_place(Context *ctx) {
    Set2d *s = &g_2d[g_2d_now], *was = &g_2d[g_2d_now ^ 1u];
    uint32_t from = 0u, to = 0u;
    for (; g_2d_placed < s->count; ++g_2d_placed) {
        Elem2d *e = &s->e[g_2d_placed];
        if (e->at != to) { ssb_2d_placed(ctx, from, to); from = e->at; }
        to = e->at + e->n * e->per * 4u;
        uint32_t *now = &s->w[e->words];
        for (uint32_t i = 0; i < e->n * e->per; ++i) now[i] = mem_read32(ctx, e->at + i * 4u);
        uint32_t b = was->head[e->name >> 20];
        while (b && was->e[b - 1u].name != e->name) b = was->e[b - 1u].next;
        if (!b || was->e[b - 1u].n != e->n || was->e[b - 1u].per != e->per) continue;
        const Elem2d *p = &was->e[b - 1u];
        const uint32_t *old = &was->w[p->words], per = e->per;
        e->dx = ssb_f(now[0]) - ssb_f(old[0]), e->dy = ssb_f(now[1]) - ssb_f(old[1]);
        if (per == 6u) e->du = ssb_f(now[3]) - ssb_f(old[3]), e->dv = ssb_f(now[4]) - ssb_f(old[4]);
        if (g_alpha > 0.999f || (g_test & 4) || ssb_put(e->dx, p->dx) || ssb_put(e->dy, p->dy)) continue;
        int slides = per == 6u && e->n > 1u; /* its texture slides: by the same step at each corner, small before its size, as the step before */
        float lo = 1e9f, hi = -1e9f, top = 1e9f, low = -1e9f;
        for (uint32_t v = 0; slides && v < e->n; ++v) {
            const float x = ssb_f(now[v * per + 3u]), y = ssb_f(now[v * per + 4u]);
            slides = ssb_abs(x - ssb_f(old[v * per + 3u]) - e->du) < 1e-4f && ssb_abs(y - ssb_f(old[v * per + 4u]) - e->dv) < 1e-4f;
            lo = x < lo ? x : lo, hi = x > hi ? x : hi, top = y < top ? y : top, low = y > low ? y : low;
        }
        slides = slides && ssb_abs(e->du) < 0.25f * (hi - lo) + 1e-6f && ssb_abs(e->dv) < 0.25f * (low - top) + 1e-6f &&
                 ssb_abs(e->du - p->du) <= 0.5f * ssb_abs(e->du) && ssb_abs(e->dv - p->dv) <= 0.5f * ssb_abs(e->dv);
        for (uint32_t v = 0; v < e->n; ++v)
            for (uint32_t i = 0; i < per; ++i) {
                const uint32_t k = v * per + i, a = old[k], c = now[k];
                if (a == c || ((i == 3u || i == 4u) && per == 6u && !slides)) continue;
                uint32_t out = 0u;
                if (i + 1u == per) {
                    for (uint32_t q = 0; q < 32u; q += 8u) {
                        const float x = (float)(a >> q & 0xFFu), y = (float)(c >> q & 0xFFu);
                        out |= (uint32_t)(x + (y - x) * g_alpha + 0.5f) << q;
                    }
                } else out = ssb_w(ssb_f(a) + (ssb_f(c) - ssb_f(a)) * g_alpha);
                mem_write32(ctx, e->at + k * 4u, out);
            }
    }
    ssb_2d_placed(ctx, from, to);
}
static void ssb_2d_room(Context *ctx, uint32_t entry, uint32_t per) {
    const uint32_t lr = ctx->r[14], n = ctx->r[3];
    if (!ssb_call(ctx, entry)) return;
    if (ctx->r[0]) ssb_2d_add(mem_read32(ctx, ctx->r[0]), n, per);
    RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x007768E4) {
    if (!g_draw || ctx->r[14] == SSB_SENTINEL) { CALL(RECOMP_ORIGINAL(0x007768E4)); return; }
    ssb_2d_room(ctx, 0x007768E4u, 6u);
}
RECOMP_OVERRIDE(0x00776754) {
    if (!g_draw || ctx->r[14] == SSB_SENTINEL) { CALL(RECOMP_ORIGINAL(0x00776754)); return; }
    ssb_2d_room(ctx, 0x00776754u, 4u);
}
RECOMP_OVERRIDE(0x0087756C) { g_2d_node = ctx->r[1], g_2d_rank = 0u; CALL(RECOMP_ORIGINAL(0x0087756C)); }
RECOMP_OVERRIDE(0x007EC02C) { g_2d_node = ctx->r[0], g_2d_rank = 0u; CALL(RECOMP_ORIGINAL(0x007EC02C)); }
RECOMP_OVERRIDE(0x0077668C) {
    if (g_draw) {
        uint32_t r[4] = { ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3] };
        const uint32_t ip = ctx->r[12];
        ssb_2d_place(ctx);
        for (int i = 0; i < 4; ++i) ctx->r[i] = r[i];
        ctx->r[12] = ip;
    }
    CALL(RECOMP_ORIGINAL(0x0077668C));
}

/* what the draw and the frame's end change in RenderSystem and the next step would find moved twice */
static const uint16_t g_kept[] = { 0x28, 0x2C, 0x3C0, 0x3C4, 0xAC0 };
enum { KEPT = sizeof g_kept / sizeof g_kept[0] };

/* the 2D (Lumen) queues: the draw itself fills them from the movies' state and 0x00762C18 empties them once a step (the bottom
 * screen's one step in two). Put back as they were before an added image: its elements were drawn again over the next one's.
 * Eight batches (RenderSystem +0x9C0 and +0xA5C, four each: +0xFB4 how many, +0xFB8 vertices, +0xFBC indices) and two
 * lists of ten layers (+0x98C, +0xA28: counts at +0x70, the last element's at +0x98) */
enum { QUEUE_N = 8 * 3 + 2 * 11 };
static uint32_t g_queue_at[QUEUE_N], g_queue_was[QUEUE_N];
static void ssb_queues(Context *ctx, int back) {
    uint32_t n = 0;
    if (!back) {
        for (uint32_t q = 0; q < 8u; ++q) {
            const uint32_t p = mem_read32(ctx, SSB_RS + (q < 4u ? 0x9C0u + q * 4u : 0xA5Cu + (q - 4u) * 4u));
            for (uint32_t k = 0; k < 3u; ++k) g_queue_at[n++] = p ? p + 0xFB4u + k * 4u : 0u;
        }
        for (uint32_t q = 0; q < 2u; ++q)
            for (uint32_t k = 0; k < 11u; ++k) g_queue_at[n++] = SSB_RS + (q ? 0xA28u : 0x98Cu) + 0x70u + k * 4u;
    }
    for (n = 0; n < QUEUE_N; ++n)
        if (g_queue_at[n]) {
            if (back) mem_write32(ctx, g_queue_at[n], g_queue_was[n]);
            else g_queue_was[n] = mem_read32(ctx, g_queue_at[n]);
        }
}

/* one image: the game's draw, its transfers, waited for, given to the host's queue */
static uint32_t g_ok;
static void ssb_image(Context *ctx, uint32_t sub, uint32_t count, const uint32_t *r) {
    g_ok = 0u;
    ctx->r[0] = sub, ctx->r[1] = count;
    SSB_HOST(52u, SSB_DRAW);
    float alpha;
    memcpy(&alpha, &ctx->r[0], 4);
    const uint32_t added = sub + 1u < count;
    uint32_t kept[KEPT], cam[CAM_N];
    const uint8_t once = mem_read8(ctx, SSB_RS + 0xF91u), bottom = mem_read8(ctx, SSB_RS + 0xCB9u);
    const uint32_t apart = mem_read8(ctx, SSB_RS + 0xCB8u);
    if (apart && sub && mem_read8(ctx, SSB_RS + 0xCBBu) == 2u) mem_write8(ctx, SSB_RS + 0xCBBu, 1u); /* the bottom screen's picture, left by the step before, went with the first */
    if (apart && added) mem_write8(ctx, SSB_RS + 0xCB9u, 0u);
    for (uint32_t i = 0; i < KEPT; ++i) kept[i] = mem_read32(ctx, SSB_RS + g_kept[i]);
    for (uint32_t i = 0; i < CAM_N; ++i) cam[i] = mem_read32(ctx, SSB_RS + CAM_AT + i * 4u);
    if (g_cam_ok && alpha < 0.999f)
        for (uint32_t i = 0; i < CAM_N; ++i) {
            const float v = g_cam_prev[i] + (g_cam_cur[i] - g_cam_prev[i]) * alpha;
            uint32_t w;
            memcpy(&w, &v, 4);
            if (g_cam_prev[i] != g_cam_cur[i]) mem_write32(ctx, SSB_RS + CAM_AT + i * 4u, w);
        }
    if (added) ssb_queues(ctx, 0);
    for (int i = 0; i < 14; ++i) ctx->r[i] = r[i];
    g_alpha = alpha;
    ssb_2d_start(!sub);
    g_sub = sub, g_draw = 1u, g_added = added, ++g_gen;
    int ok = ssb_call(ctx, SSB_DRAW);
    g_draw = g_added = 0u;
    ctx->r[0] = SSB_RS;
    if (!ok || !ssb_call(ctx, SSB_END) || !ssb_call(ctx, SSB_WAIT)) return;
    SSB_HOST(53u, SSB_DRAW); /* after the list ran: it reads the particles' list where it was placed */
    ctx->r[0] = 7u;
    SSB_HOST(54u, SSB_DRAW);
    if (added) {
        ssb_queues(ctx, 1);
        if (once) mem_write8(ctx, SSB_RS + 0xF91u, once);
        if (apart) mem_write8(ctx, SSB_RS + 0xCB9u, bottom);
        for (uint32_t i = 0; i < KEPT; ++i) mem_write32(ctx, SSB_RS + g_kept[i], kept[i]);
        for (uint32_t i = 0; i < CAM_N; ++i) mem_write32(ctx, SSB_RS + CAM_AT + i * 4u, cam[i]);
    }
    g_ok = 1u;
}

RECOMP_OVERRIDE(0x0053F470) {
    const uint32_t lr = ctx->r[14];
    if (g_draw || lr != 0x00107118u) { CALL(RECOMP_ORIGINAL(0x0053F470)); return; }
    if (g_test < 0) g_test = getenv("SSB_TEST") ? atoi(getenv("SSB_TEST")) : 0;
    uint32_t r[16], f[32];
    for (int i = 0; i < 16; ++i) r[i] = ctx->r[i];
    for (int i = 0; i < 32; ++i) f[i] = ctx->vfp[i];
    g_shown = 0u;
    SSB_HOST(50u, SSB_DRAW);
    const uint32_t on = ctx->r[12] ? ctx->r[0] : 0u;
    if (!on) {
        for (int i = 0; i < 16; ++i) ctx->r[i] = r[i];
        CALL(RECOMP_ORIGINAL(0x0053F470));
        return;
    }
    ctx->r[0] = (g_test & 2) ? 2u : 12u;
    SSB_HOST(51u, SSB_DRAW);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    memcpy(g_cam_prev, g_cam_cur, sizeof g_cam_prev);
    for (uint32_t i = 0; i < CAM_N; ++i) { const uint32_t w = mem_read32(ctx, SSB_RS + CAM_AT + i * 4u); memcpy(&g_cam_cur[i], &w, 4); }
    { /* a cut: the eye went farther in this step than a tenth of its distance to what it looks at, and four times the step before's */
        static float before;
        const float *p = g_cam_prev + 8, *c = g_cam_cur + 8;
        const float moved = ssb_dist(p, c), far = ssb_dist(c, c + 3);
        g_cam_ok = !(moved > far * 0.01f && moved > before * 16.0f);
        before = g_cam_ok ? moved : 0.0f;
        if (g_test & 5) g_cam_ok = 0u;
    }
    ++g_step;
    for (uint32_t sub = 0; sub < count; ++sub) {
        ssb_image(ctx, sub, count, r);
        for (int i = 4; i < 14; ++i) ctx->r[i] = r[i];
        for (int i = 0; i < 32; ++i) ctx->vfp[i] = f[i];
        if (!g_ok) return;
        if (sub + 1u < count) {
            SSB_HOST(63u, SSB_DRAW);
            if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
        }
    }
    g_shown = 1u;
    RETURN_TO(lr);
}
/* the frame's end: the step's last image went through it right after its draw */
RECOMP_OVERRIDE(0x0010B11C) {
    const uint32_t lr = ctx->r[14];
    if (lr == 0x001071B4u && g_shown) { g_shown = 0u; RETURN_TO(lr); }
    CALL(RECOMP_ORIGINAL(0x0010B11C));
}
