#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Code Name: S.T.E.A.M. (EUR, 0004000000132500) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * The loop of 0x00104DE8: what moves, the drawing (0x00106564: the top picture, its right eye, the bottom one, into the list bound),
 * 0x00106514 (the last step's list waited for, the display's buffers turned, this one run by 0x0012B88C), the refreshes waited
 * (0x00106728).
 * The images of a step before its last are drawn by the game's own functions (image_draw below) into the step's list, run,
 * waited for and shown through the host's queue (native 54, 7: the picture the list's transfer made), the list's header put
 * back as it was; the last is the game's own, shown once its list ran. Each value sent is placed by the host at the image's
 * time, where the game reads it (natives 21, 22, 64, 68, 71, 77, 82, 83). The libraries' part is bench-ref/agent-nintendo/
 * outils/modele.c, common to the games of these libraries (nw::gfx, nw::lyt, nw::eft), their addresses found by modele.py.
 * nngx's state: +0x11 running, +0x12, +0x18, +0x9C the bound list, +0xA0 the list run.
 */

enum { G_NNGX = 0x005F3150u, F_RUN = 0x00139598u, F_WAIT = 0x00139800u, SENTINEL = 0x00139598u + 4u, HEADER = 0x60u, CALLS = 4096 };

static int call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = SENTINEL;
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
        if (ctx->r[15] == SENTINEL && !ctx->thumb) {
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
static int call2(Context *ctx, uint32_t entry, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1;
    return call_arm(ctx, entry);
}
static void host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
}

static uint32_t g_draw = 0u;  /* an image is being drawn: the values sent are the host's to place */
static uint32_t g_gen = 0u;   /* its number: the ranks below start again at each */
static uint32_t g_again = 0u; /* it is one of those before the step's last */
static uint32_t g_step = 1u, g_engine = 0u;
static float g_alpha = 1.0f;  /* how far in the step it is */
static uint32_t g_name = 0u;  /* the thing being drawn, when the game's file says it: its copies on the stack are named by it too */
static uint32_t g_mesh = 0u, g_pane = 0u, g_effect = 0u, g_material = 0u; /* a mesh, a pane, an effect, a material being drawn, placed */

/* A matrix sent from a copy on the stack has no address of its own: named by the call that sends it and its rank among
 * that call's in this image. shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
static uint32_t stack_name(Context *ctx, uint32_t from) {
    static uint32_t at[CALLS], gen[CALLS], n[CALLS];
    if (from - (ctx->r[13] - 0x20000u) >= 0x40000u) return 0u;
    uint32_t lr = ctx->r[14] ^ g_name;

    uint32_t h = lr * 2654435761u >> 20;
    for (uint32_t probe = 0; probe < 64u; ++probe, h = (h + 1u) & (CALLS - 1u)) {
        if (gen[h] != g_gen) gen[h] = g_gen, at[h] = lr, n[h] = 0u;
        else if (at[h] != lr) continue;
        return ((lr * 0x9E3779B1u) ^ (++n[h] * 0x85EBCA77u)) | 1u;
    }
    return 0u;
}

RECOMP_OVERRIDE(0x00181CD8) { /* a 3x4 matrix into the list (r0 where, r1 from, r2 its header) */
    if (g_draw && !g_mesh) {
        const uint32_t r3 = ctx->r[3], key = stack_name(ctx, ctx->r[1]);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        ctx->host->svc(ctx, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00181CD8));
}
RECOMP_OVERRIDE(0x00181D14) { /* a 4x4 one */
    if (g_draw) {
        ctx->r[12] = 22u;
        ctx->host->svc(ctx, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00181D14));
}

/* values (kind 0: texture matrices, 1: colours, 2: any) put on their way where they are, until native 69 */
static void place(Context *ctx, uint32_t address, uint32_t words, uint32_t kind) {
    ctx->r[2] = kind;
    host(ctx, 82u, address, words);
}
static void place_rows(Context *ctx, uint32_t address, uint32_t rows) {
    ctx->r[2] = address, ctx->r[3] = 0u;
    host(ctx, 68u, 0u, rows);
}
/* a texture's places (every `every` words from `from`, `axes` of them): the same, but for one that goes from a picture of
 * its texture to the next at each step (by sixteenths of it): not across them */
static void place_texture(Context *ctx, uint32_t address, uint32_t words, uint32_t kind, uint32_t from, uint32_t every, uint32_t axes) {
    float now[64], on;
    for (uint32_t k = 0; k < words && k < 64u; ++k) {
        const uint32_t w = mem_read32(ctx, address + k * 4u);
        memcpy(&now[k], &w, 4);
    }
    place(ctx, address, words, kind);
    if (g_alpha >= 1.0f) return;
    for (uint32_t k = from; k < words && k < 64u; ++k) {
        if ((k - from) % every >= axes) continue;
        const uint32_t w = mem_read32(ctx, address + k * 4u);
        memcpy(&on, &w, 4);
        const float by = (now[k] - on) / (1.0f - g_alpha) * 16.0f;
        if (on == now[k] || fabsf(now[k] * 16.0f - rintf(now[k] * 16.0f)) > 0.02f || fabsf(by) < 0.5f || fabsf(by - rintf(by)) > 0.02f) continue;
        uint32_t back;
        memcpy(&back, &now[k], 4);
        mem_write32(ctx, address + k * 4u, back);
    }
}
/* `entry` called with r (r0-r3), then the `placed` values put back; 0: the thread stopped */
static int call_placed(Context *ctx, uint32_t entry, const uint32_t *r, uint32_t placed, uint32_t *under) {
    const uint32_t outer = *under;
    for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    *under = entry;
    const int ok = call_arm(ctx, entry);
    *under = outer;
    if (!ok) return 0;
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    while (placed--) host(ctx, 69u, 0u, 0u);
    ctx->r[0] = r0, ctx->r[1] = r1;
    return 1;
}

/* A mesh with bones drawn (r0 = the mesh: its pieces at +0x10, +0x14 of them, 0x34 bytes each: how many bones at +2,
 * which ones from +4; r2 = the pose: its bones' places at +0x14): the bones it takes put on their way where they are */
RECOMP_OVERRIDE(0x0048B9E4) {
    const uint32_t lr = ctx->r[14], places = g_draw && !g_mesh ? mem_read32(ctx, ctx->r[2] + 0x14u) : 0u;
    if (!places) {
        CALL(RECOMP_ORIGINAL(0x0048B9E4));
        return;
    }
    const uint32_t pieces = mem_read32(ctx, ctx->r[0] + 0x10u), n = mem_read32(ctx, ctx->r[0] + 0x14u);
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    uint32_t placed = 0u;
    uint8_t taken[512] = {0};
    for (uint32_t p = pieces; p < pieces + (n < 256u ? n : 256u) * 0x34u; p += 0x34u) {
        const uint32_t bones = mem_read8(ctx, p) & 3u ? mem_read16(ctx, p + 2u) : 1u; /* a rigid piece: its one bone */
        for (uint32_t k = 0; k < bones && k < 20u; ++k) {
            const uint32_t bone = mem_read16(ctx, p + 4u + k * 2u);
            if (bone >= sizeof taken || taken[bone]) continue;
            taken[bone] = 1u, ++placed;
            place_rows(ctx, places + bone * 0x30u, 3u);
        }
    }
    if (call_placed(ctx, 0x0048B9E4u, r, placed, &g_mesh)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x0048A27C) { /* a model's material sent (r2: its colours at +0x24) */
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_material == 0x0048A27Cu) {
        CALL(RECOMP_ORIGINAL(0x0048A27C));
        return;
    }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    place(ctx, r[2] + 0x24u, 13u, 1u);
    if (call_placed(ctx, 0x0048A27Cu, r, 1u, &g_material)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x00368CB0) { /* vec4s sent (r2 where, r3 how many): a material's texture matrices */
    const uint32_t lr = ctx->r[14], stack = ctx->r[2] - (ctx->r[13] - 0x20000u) < 0x40000u;
    if (!g_draw || g_material == 0x00368CB0u || stack || !ctx->r[3] || ctx->r[3] > 16u) {
        CALL(RECOMP_ORIGINAL(0x00368CB0));
        return;
    }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    place_texture(ctx, r[2], r[3] * 4u, 0u, 3u, 4u, 1u);
    if (call_placed(ctx, 0x00368CB0u, r, 1u, &g_material)) RETURN_TO(lr);
}
/* An emitter's particles drawn (nw::eft: r1 = the list's cursor, the new one given back, r2 = the emitter): put on their
 * way in what was just written there. Native 83 knows a list by its vertices and its rank, and an effect over would give its
 * own to the next ones: the vertices' place is the emitter's name while it looks */
static int emitter(Context *ctx, uint32_t entry) {
    uint32_t at[16], was[16], n = 0u;
    const uint32_t from = ctx->r[1], what = ctx->r[2];
    const uint32_t name = (what ^ mem_read32(ctx, what + 0x24u) * 0x9E3779B1u ^ entry) | 1u; /* its place, its effect's number */
    g_effect = 1u;
    const int ok = call_arm(ctx, entry);
    g_effect = 0u;
    if (!ok) return 0;
    const uint32_t to = ctx->r[0];
    for (uint32_t i = from; i + 8u <= to && n < 16u;) {
        const uint32_t head = mem_read32(ctx, i + 4u);
        if ((head & 0x000FFFFFu) == 0x000F0200u) at[n] = i, was[n] = mem_read32(ctx, i), mem_write32(ctx, i, was[n] ^ name), ++n;
        i += 4u * ((2u + (head >> 20 & 0xFFu) + 1u) & ~1u);
    }
    host(ctx, 83u, from, to - from);
    while (n--) mem_write32(ctx, at[n], was[n]);
    ctx->r[0] = to;
    return 1;
}
#define EMITTER(entry) do { \
    const uint32_t lr = ctx->r[14]; \
    if (!g_draw || g_effect) { CALL(RECOMP_ORIGINAL(entry)); return; } \
    if (emitter(ctx, entry)) RETURN_TO(lr); \
} while (0)
RECOMP_OVERRIDE(0x004391F0) { EMITTER(0x004391F0); } /* simple */
RECOMP_OVERRIDE(0x00439BAC) { EMITTER(0x00439BAC); } /* compact */
RECOMP_OVERRIDE(0x0043A350) { EMITTER(0x0043A350); } /* complex */
RECOMP_OVERRIDE(0x0043A604) { EMITTER(0x0043A604); } /* complex: its children */

/* ---- this game's ---- */
static uint32_t g_regs[16];
static uint32_t refreshes(Context *ctx) {
    const uint32_t n = mem_read32(ctx, mem_read32(ctx, 0x001067C8u));
    return n >= 1u && n <= 4u ? n : 2u;
}
/* The interface, the texts, the bubbles: a queue of things (6 words each) written while things move, each with its vertices (24
 * bytes: x y z u v colour) in the step's array and, by their rank, its place (3x4), its texture's and its colour in the queue's
 * tables. Each is paired with the one of the step before (same layer, same texture, same rank), and put on its way in place at
 * each image; the last one puts back the step's own. shortcut: ITEMS things and VERTS vertices a step, past them drawn at the
 * step's; more when a scene shows more. */
#define ITEMS 512u
#define VERTS 12288u
typedef struct { uint32_t key[3], quads, verts, n, at, mtx, uvm, col, pair; uint32_t m[12], t[12], c, moved; } Item;
static Item g_items[2][ITEMS];
static uint32_t g_of[VERTS / 4u + ITEMS]; /* each picture's vertices of the step before, in g_verts; ~0: none */
static uint32_t g_verts[2][VERTS][6], g_nitems[2], g_side = 0u, g_pool = 0u, g_poured = 0u, g_sorted = 0u; /* g_sorted: the step whose queue is sorted and read */
static float as_float(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
static uint32_t as_word(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }
static int near_enough(uint32_t a, uint32_t b, float by) { const float d = as_float(b) - as_float(a); return d <= by && d >= -by; }
static uint32_t blend_colour(uint32_t a, uint32_t b) {
    uint32_t out = 0u;
    for (uint32_t k = 0; k < 32u; k += 8u) {
        const int x = (int)(a >> k & 0xFFu), y = (int)(b >> k & 0xFFu);
        if (y - x > 100 || x - y > 100) return b;
        out |= (uint32_t)((float)x + (float)(y - x) * g_alpha + 0.5f) << k;
    }
    return out;
}
/* which picture of the step before each of a thing's is: the one at the same place in it, the thing's first one telling how far it
 * went (S.T.E.A.M.'s gauge draws its puffs in another order at each step); else the one of the same rank showing the same */
static void queue_pictures(const Item *o, const Item *p) {
    const uint32_t (*now)[6] = &g_verts[g_side][o->verts], (*was)[6] = p ? &g_verts[g_side ^ 1u][p->verts] : 0;
    float by[2] = {0.0f, 0.0f};
    if (p && o->n && p->n) for (uint32_t k = 0; k < 2u; ++k) by[k] = as_float(now[0][k]) - as_float(was[0][k]);
    for (uint32_t q = 0; q < o->n; q += 4u) {
        const uint32_t m = o->n - q < 4u ? o->n - q : 4u;
        uint32_t of = ~0u;
        for (uint32_t t = 0; p && t < p->n && of == ~0u; t += 4u) {
            const uint32_t r = (q + t) % ((p->n + 3u) & ~3u); /* its own rank first */
            if (r + m > p->n) continue;
            int same = 1;
            for (uint32_t v = 0; v < m && same; ++v)
                for (uint32_t k = 0; k < 2u; ++k) same = same && near_enough(as_word(as_float(was[r + v][k]) + by[k]), now[q + v][k], 0.01f);
            if (same) of = p->verts + r;
        }
        if (of == ~0u && p && q + m <= p->n) {
            int same = 1;
            for (uint32_t v = q; v < q + m && same; ++v)
                same = near_enough(was[v][0], now[v][0], 160.0f) && near_enough(was[v][1], now[v][1], 160.0f) && near_enough(was[v][3], now[v][3], 6.0f) && near_enough(was[v][4], now[v][4], 6.0f);
            if (same) of = p->verts + q;
        }
        g_of[o->quads + q / 4u] = by[0] > 160.0f || by[0] < -160.0f || by[1] > 160.0f || by[1] < -160.0f ? ~0u : of;
    }
}
static void queue_read(Context *ctx, uint32_t queue) {
    const int follows = g_sorted + 1u == g_step;
    g_side ^= 1u;
    Item *now = g_items[g_side], *before = g_items[g_side ^ 1u];
    const uint32_t nb = follows ? g_nitems[g_side ^ 1u] : 0u;
    const uint32_t pool = mem_read32(ctx, queue + 0x3FA0u + mem_read32(ctx, queue + 0x3A90u) * 4u) + 0x10000000u; /* physical there */
    const uint32_t places = mem_read32(ctx, queue + 0x39D8u), colours = mem_read32(ctx, queue + 0x39E4u), textures = mem_read32(ctx, queue + 0x3A38u);
    static uint8_t taken[ITEMS];
    memset(taken, 0, sizeof taken);
    uint32_t n = 0u, nv = 0u, nq = 0u;
    /* in the order they were asked for: the sorted one changes from a step to the next among things of a same layer */
    const uint32_t end = mem_read32(ctx, queue + 0x2Cu);
    for (uint32_t it = mem_read32(ctx, queue + 0x28u); it < end && n < ITEMS; it += 24u) {
        const uint32_t w0 = mem_read32(ctx, it), w1 = mem_read32(ctx, it + 4u), w3 = mem_read32(ctx, it + 12u), w4 = mem_read32(ctx, it + 16u);
        Item *o = &now[n];
        o->n = w3 & 0xFF00u ? 0u : w4 >> 16, o->verts = nv, o->quads = nq;
        if (!(w4 >> 16) && !(w3 & 0xFF00u)) continue; /* drawn by the game's own function: its models, its effects */
        if (nv + o->n > VERTS) break;
        o->key[0] = w0 & 0xF03FFFFFu, o->key[1] = (w3 & 0xFFFF0000u) | (w3 & 0xFF00u ? 1u : 0u), o->key[2] = mem_read32(ctx, textures + (w3 & 0xFFu) * 4u);
        o->at = pool + (w4 & 0xFFFFu) * 24u;
        o->mtx = w1 & 0xFFu ? places + (w1 & 0xFFu) * 48u : 0u, o->uvm = w1 & 0x3F00u ? places + (w1 >> 8 & 0x3Fu) * 48u : 0u;
        o->col = w0 >> 22 & 0x3Fu ? colours + (w0 >> 22 & 0x3Fu) * 4u : 0u;
        for (uint32_t k = 0; k < 12u; ++k) o->m[k] = o->mtx ? mem_read32(ctx, o->mtx + k * 4u) : 0u, o->t[k] = o->uvm ? mem_read32(ctx, o->uvm + k * 4u) : 0u;
        o->c = o->col ? mem_read32(ctx, o->col) : 0u;
        for (uint32_t k = 0; k < o->n * 6u; ++k) g_verts[g_side][nv + k / 6u][k % 6u] = mem_read32(ctx, o->at + k * 4u);
        /* the same thing at the step before: as many vertices if there is one, else the first alike (a text being typed) */
        uint32_t found = ~0u;
        for (uint32_t j = 0; j < nb; ++j) {
            if (taken[j] || memcmp(before[j].key, o->key, sizeof o->key) || !before[j].mtx != !o->mtx) continue;
            if (found == ~0u) found = j;
            if (before[j].n == o->n) { found = j; break; }
        }
        o->pair = found;
        if (found != ~0u) taken[found] = 1u;
        queue_pictures(o, found == ~0u ? 0 : &before[found]);
        nv += o->n, nq += (o->n + 3u) / 4u, ++n;
    }
    g_nitems[g_side] = n;
    g_pool = pool, g_poured = nv;
}
static void queue_place(Context *ctx) {
    const Item *now = g_items[g_side], *before = g_items[g_side ^ 1u];
    for (uint32_t i = 0; i < g_nitems[g_side]; ++i) {
        const Item *o = &now[i], *p = o->pair == ~0u ? 0 : &before[o->pair];
        int moves = p && g_alpha < 1.0f, slides = moves;
        for (uint32_t k = 0; k < 12u && moves && o->mtx; ++k) moves = near_enough(p->m[k], o->m[k], k % 4u == 3u ? 160.0f : 0.5f);
        for (uint32_t k = 0; k < 12u && slides && o->uvm; ++k) slides = p->uvm && near_enough(p->t[k], o->t[k], 0.125f);
        for (uint32_t k = 0; k < 12u; ++k) {
            if (o->mtx) mem_write32(ctx, o->mtx + k * 4u, moves ? as_word(as_float(p->m[k]) + (as_float(o->m[k]) - as_float(p->m[k])) * g_alpha) : o->m[k]);
            if (o->uvm) mem_write32(ctx, o->uvm + k * 4u, slides ? as_word(as_float(p->t[k]) + (as_float(o->t[k]) - as_float(p->t[k])) * g_alpha) : o->t[k]);
        }
        if (o->col) mem_write32(ctx, o->col, moves && p->col ? blend_colour(p->c, o->c) : o->c);
        for (uint32_t v = 0; v < o->n; ++v) {
            const uint32_t of = moves ? g_of[o->quads + v / 4u] : ~0u, *b = g_verts[g_side][o->verts + v], *a = of == ~0u ? b : g_verts[g_side ^ 1u][of + v % 4u];
            const int same = near_enough(a[3], b[3], 6.0f) && near_enough(a[4], b[4], 6.0f); /* a texture still or sliding, not its next picture */
            for (uint32_t k = 0; k < 5u; ++k)
                mem_write32(ctx, o->at + v * 24u + k * 4u, a[k] == b[k] || (k > 2u && !same) ? b[k] : as_word(as_float(a[k]) + (as_float(b[k]) - as_float(a[k])) * g_alpha));
            mem_write32(ctx, o->at + v * 24u + 20u, a[5] == b[5] ? b[5] : blend_colour(a[5], b[5]));
        }
    }
}
static void queue_ready(Context *ctx, uint32_t queue) {
    if (g_sorted != g_step) queue_read(ctx, queue);
    g_sorted = g_step;
    if (g_poured) ctx->r[2] = 3u, host(ctx, 82u, g_pool, g_poured * 6u); /* placed here: the host's pass over the list leaves them */
    queue_place(ctx);
}
/* 0x00106564 but for its last part (the queue emptied, this step's switches cleared): the bottom picture, then the top one and its
 * right eye; what is to be drawn was queued while things moved, and is sorted once */
static int image_draw(Context *ctx) {
    const uint32_t s = mem_read32(ctx, 0x00106718u), queue = mem_read32(ctx, mem_read32(ctx, 0x0010D82Cu)), screens = mem_read32(ctx, s + 4u);
    const uint32_t eyes = mem_read8(ctx, s + 9u), at = mem_read32(ctx, 0x0010671Cu), cuts = mem_read32(ctx, mem_read32(ctx, 0x00106724u));
    if (g_sorted != g_step && !call2(ctx, 0x0012AA28u, queue, 0u)) return 0;
    queue_ready(ctx, queue);
    if (!call_arm(ctx, 0x0010B110u) || !call2(ctx, 0x00134288u, screens + 4u, mem_read32(ctx, at))) return 0;
    mem_write32(ctx, at, ctx->r[0]);
    if (!call2(ctx, 0x0010AC14u, screens, 0x401u) || (!mem_read8(ctx, s + 0xDu) && !call2(ctx, 0x0013439Cu, screens + 4u, 0u))) return 0;
    if (!call2(ctx, 0x00142FBCu, queue, 0u) || !call2(ctx, 0x0012BACCu, screens, 0u)) return 0;
    if (!call2(ctx, 0x0010D600u, mem_read8(ctx, s + 0xBu) && !eyes, 0u) || !call2(ctx, 0x0010ADC0u, cuts, 0u)) return 0;
    if (!call2(ctx, 0x0010AC14u, screens, 0x400u) || (!mem_read8(ctx, s + 0xCu) && !call2(ctx, 0x0013439Cu, screens + 4u, 0u))) return 0;
    if (!call_arm(ctx, 0x0010B140u)) return 0;
    const uint32_t from = ctx->r[0];
    if (!call2(ctx, 0x0012A978u, queue, 1u) || !call_arm(ctx, 0x0010B140u)) return 0;
    const uint32_t to = ctx->r[0];
    if (!call2(ctx, 0x0012BACCu, screens, 0u) || !call2(ctx, 0x0010AC14u, screens, 0x410u)) return 0;
    if (eyes) {
        if (!mem_read8(ctx, s + 0xCu) && !call2(ctx, 0x0013439Cu, screens + 4u, 0u)) return 0;
        ctx->r[0] = mem_read32(ctx, screens + 0x118u), ctx->r[1] = from, ctx->r[2] = to - from, ctx->r[3] = cuts;
        if (!call_arm(ctx, 0x0010B160u)) return 0;
    }
    return call2(ctx, 0x0012BACCu, screens, 0u) && call2(ctx, 0x0010D600u, 0u, 0u);
}
static int last_begins(Context *ctx) { (void)ctx; return 1; }
/* the queue sorted, in the step's last image: done already when there were others */
RECOMP_OVERRIDE(0x0010D854) {
    const uint32_t lr = ctx->r[14], queue = mem_read32(ctx, mem_read32(ctx, 0x0010D82Cu));
    if (!g_draw) { CALL(RECOMP_ORIGINAL(0x0010D854)); return; }
    if (g_sorted != g_step && !call2(ctx, 0x0012AA28u, queue, 0u)) return;
    queue_ready(ctx, queue);
    RETURN_TO(lr);
}
/* a thing of the queue's texture, place and colours sent: placed already */
RECOMP_OVERRIDE(0x00169DAC) {
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_mesh) { CALL(RECOMP_ORIGINAL(0x00169DAC)); return; }
    g_mesh = 1u;
    const int done = call2(ctx, 0x00169DACu, ctx->r[0], ctx->r[1]);
    g_mesh = 0u;
    if (done) RETURN_TO(lr);
}

/* The step's images, at the first call of its drawing (0x00106564, return 0x00105568): those before the last drawn here, run and
 * shown; then the last one told to the host, drawn by the game as it goes on */
static uint32_t g_shown = 1u; /* the step's last image is shown already */
static int step_images(Context *ctx) {
    host(ctx, 50u, 0u, 0u); /* engine mode on? (marks it used by the game) */
    g_engine = ctx->r[12] ? ctx->r[0] : 0u;
    if (g_engine && mem_read8(ctx, G_NNGX + 0x11u) && !call_arm(ctx, F_WAIT)) return 0; /* a list started at the frame's beginning */
    const uint32_t list = mem_read32(ctx, G_NNGX + 0x9Cu);
    if (!g_engine || !list || mem_read32(ctx, list + 0x2Cu) != 0x300u || mem_read8(ctx, G_NNGX + 0x11u)) return g_engine = 0u, 1;
    host(ctx, 75u, 0u, 0u); /* the bottom screen shown is the last one made: the game turns its pictures once a step */
    host(ctx, 81u, refreshes(ctx), 0u); /* the refreshes this step lasts: the game changes it */
    host(ctx, 51u, 12u, 0u); /* the game draws every image; only the vertices it writes are blended by the host */
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t header[HEADER / 4u];
    for (uint32_t w = 0; w < HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t written = mem_read32(ctx, 0x0059B5E4u); /* where nngx writes next: its own, not the list's */
    const uint8_t was_18 = mem_read8(ctx, G_NNGX + 0x18u);
    ++g_step;
    for (uint32_t sub = 0; sub + 1u < count; ++sub) {
        host(ctx, 52u, sub, count);
        memcpy(&g_alpha, &ctx->r[0], 4);
        g_draw = 1u, g_again = 1u, ++g_gen;
        int ok = image_draw(ctx);
        g_draw = 0u, g_again = 0u;
        mem_write8(ctx, G_NNGX + 0x11u, 0u), mem_write8(ctx, G_NNGX + 0x12u, 0u);
        if (ok) ok = call2(ctx, F_RUN, list, 0u) && call_arm(ctx, F_WAIT);
        host(ctx, 53u, 0u, 0u);
        if (!ok) return 0;
        host(ctx, 54u, 7u, 0u);
        for (uint32_t w = 0; w < HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]); /* the list as it was */
        mem_write32(ctx, 0x0059B5E4u, written);
        mem_write8(ctx, G_NNGX + 0x18u, was_18);
        mem_write8(ctx, G_NNGX + 0x11u, 0u), mem_write8(ctx, G_NNGX + 0x12u, 0u);
        host(ctx, 63u, 0u, 0u); /* straight to the last image when late */
        if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
    }
    host(ctx, 52u, count - 1u, count);
    g_alpha = 1.0f, g_draw = 1u, g_shown = 0u, ++g_gen;
    return last_begins(ctx);
}
RECOMP_OVERRIDE(0x00106564) {
    if (!g_again && ctx->r[14] == 0x00105568u) {
        uint32_t r[16], f[32];
        const uint8_t n = ctx->n, z = ctx->z, c = ctx->c, v = ctx->v;
        for (uint32_t i = 0; i < 16u; ++i) r[i] = ctx->r[i];
        for (uint32_t i = 0; i < 32u; ++i) f[i] = ctx->vfp[i];
        memcpy(g_regs, r, sizeof g_regs);
        if (!step_images(ctx)) return;
        for (uint32_t i = 0; i < 15u; ++i) ctx->r[i] = r[i];
        for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = f[i];
        ctx->n = n, ctx->z = z, ctx->c = c, ctx->v = v;
    }
    CALL(RECOMP_ORIGINAL(0x00106564));
}
/* nngxRunCmdlist() of the step's list: run, waited for, its picture given to the host's queue */
RECOMP_OVERRIDE(0x00139598) {
    const uint32_t lr = ctx->r[14];
    if (g_again) RETURN_TO(lr); /* an added image's end: run by step_images() */
    g_draw = lr == SENTINEL ? g_draw : 0u;
    if (lr != 0x0012B8B0u || g_shown || !g_engine) {
        CALL(RECOMP_ORIGINAL(0x00139598));
        return;
    }
    g_shown = 1u;
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    if (!call2(ctx, 0x00139598u, r0, r1) || !call_arm(ctx, F_WAIT)) return;
    host(ctx, 53u, 0u, 0u);
    host(ctx, 54u, 7u, 0u);
    RETURN_TO(lr);
}
/* the game waits for the refresh that ends its step: the host told first */
RECOMP_OVERRIDE(0x001257F0) {
    if (g_again) RETURN_TO(ctx->r[14]);
    if (g_engine && ctx->r[14] == 0x00106780u) {
        const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
        host(ctx, 74u, 0u, 1u);
        for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    }
    CALL(RECOMP_ORIGINAL(0x001257F0));
}
