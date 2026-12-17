#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Detective Pikachu (EUR, 00040000001C1E00) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * The loop of 0x00108064: 0x00109C20 (the tasks by the names of their stage: what moves, then what draws the top picture, then the
 *  bottom one, into the step's list: the game's own two, 0x44 bytes each, no list bound in nngx), 0x002C6E90 (the list of the step
 *  before waited for, two refreshes waited, this one run).
 * The images of a step before its last are drawn by the game's own functions (image_draw below) into the step's list, run,
 * waited for and shown through the host's queue (native 54, 7: the picture the list's transfer made), the list's header put
 * back as it was; the last is the game's own, shown once its list ran. Each value sent is placed by the host at the image's
 * time, where the game reads it (natives 21, 22, 64, 68, 71, 77, 82, 83). The libraries' part is bench-ref/agent-nintendo/
 * outils/modele.c, common to the games of these libraries (nw::gfx, nw::lyt, nw::eft), their addresses found by modele.py.
 * nngx's state: +0x11 running, +0x12, +0x18, +0x9C the bound list, +0xA0 the list run.
 */

enum { G_NNGX = 0x00462A80u, F_RUN = 0x00119038u, F_WAIT = 0x002C72A4u, SENTINEL = 0x00119038u + 4u, HEADER = 0x44u, CALLS = 4096 };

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

RECOMP_OVERRIDE(0x00295454) { /* a 3x4 matrix into the list (r0 where, r1 from, r2 its header) */
    if (g_draw && !g_mesh) {
        const uint32_t r3 = ctx->r[3], key = stack_name(ctx, ctx->r[1]);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        ctx->host->svc(ctx, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00295454));
}
RECOMP_OVERRIDE(0x00295490) { /* a 4x4 one */
    if (g_draw && g_mesh != 0x00295490u) {
        ctx->r[12] = 22u;
        ctx->host->svc(ctx, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00295490));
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

/* One piece of a mesh (r2) sent by itself (r3 = the pose): the same */
RECOMP_OVERRIDE(0x00285C4C) {
    const uint32_t lr = ctx->r[14], places = g_draw && !g_mesh ? mem_read32(ctx, ctx->r[3] + 0x14u) : 0u;
    if (!places) {
        CALL(RECOMP_ORIGINAL(0x00285C4C));
        return;
    }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    const uint32_t bones = mem_read8(ctx, r[2]) & 3u ? mem_read16(ctx, r[2] + 2u) : 1u;
    uint32_t placed = 0u;
    for (; placed < bones && placed < 20u; ++placed) place_rows(ctx, places + mem_read16(ctx, r[2] + 4u + placed * 2u) * 0x30u, 3u);
    if (call_placed(ctx, 0x00285C4Cu, r, placed, &g_mesh)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x003AF170) { /* a model's material sent (r2: its colours at +0x24) */
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_material == 0x003AF170u) {
        CALL(RECOMP_ORIGINAL(0x003AF170));
        return;
    }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    place(ctx, r[2] + 0x24u, 13u, 1u);
    if (call_placed(ctx, 0x003AF170u, r, 1u, &g_material)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x00232208) { /* vec4s sent (r2 where, r3 how many): a material's texture matrices */
    const uint32_t lr = ctx->r[14], stack = ctx->r[2] - (ctx->r[13] - 0x20000u) < 0x40000u;
    if (!g_draw || g_material == 0x00232208u || stack || !ctx->r[3] || ctx->r[3] > 16u) {
        CALL(RECOMP_ORIGINAL(0x00232208));
        return;
    }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    place_texture(ctx, r[2], r[3] * 4u, 0u, 3u, 4u, 1u);
    if (call_placed(ctx, 0x00232208u, r, 1u, &g_material)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x003349B8) { /* the effects' camera (r2 = the view by the projection, r3 = the view) */
    const uint32_t lr = ctx->r[14];
    if (!g_draw || lr == SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x003349B8));
        return;
    }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    uint32_t none = 0u;
    ctx->r[2] = r[2], ctx->r[3] = lr, host(ctx, 68u, 85u, 4u);
    ctx->r[2] = r[3], ctx->r[3] = lr, host(ctx, 68u, 89u, 3u);
    if (call_placed(ctx, 0x003349B8u, r, 2u, &none)) RETURN_TO(lr);
}
/* A 2D material (its two colours at +0x6C; at +0x78, after its textures (32 bytes each, +0x74 bits 0-1), the places of
 * its texture coordinates (5 floats each, bits 2-3); +0x7C's 8: they have been worked out, cleared by the game when it
 * changes one): placed, and worked out again */
static uint32_t pane_material(Context *ctx, uint32_t m) {
    if (!m) return 0u;
    place(ctx, m + 0x6Cu, 2u, 1u);
    const uint32_t bits = mem_read16(ctx, m + 0x74u), places = bits >> 2 & 3u;
    if (!places) return 1u;
    if (!8u) return 1u;
    place_texture(ctx, mem_read32(ctx, m + 0x78u) + (bits & 3u) * 32u, places * 5u, 2u, 0u, 5u, 2u);
    mem_write8(ctx, m + 0x7Cu, mem_read8(ctx, m + 0x7Cu) & ~8u);
    return 2u;
}
/* A 2D pane drawn (nw::lyt's Drawer: r2 = the pane; its place at +0x48, its opacity at +0x46, its size at +0x3C, its
 * corners' colours, its materials): on its way while it is drawn */
static int pane(Context *ctx, uint32_t entry, uint32_t colours, uint32_t words, uint32_t kind) { /* 0 a picture, 1 a text, 2 a window */
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    if (!call2(ctx, 0x0024081Cu, r[2], 0u)) return 0; /* its material, or 0 */
    uint32_t m[9] = {ctx->r[0]}, n = 1u, placed = 1u;
    if (kind == 2u) /* a window: its frames' materials */
        for (uint32_t f = mem_read32(ctx, r[2] + 0xD0u), k = mem_read8(ctx, r[2] + 0xCDu); f && k && n < 9u; --k, f += 8u)
            m[n++] = mem_read32(ctx, f + 4u);
    ctx->r[2] = 0x48u, ctx->r[3] = 0x46u;
    host(ctx, 64u, r[2], 2u);
    place(ctx, r[2] + colours, words, 1u);
    if (kind != 1u) place(ctx, r[2] + 0x3Cu, 2u, 2u), ++placed; /* not a text: its lines are cut to its size */
    for (uint32_t k = 0; k < n; ++k) placed += pane_material(ctx, m[k]);
    if (!call_placed(ctx, entry, r, placed, &g_pane)) return 0;
    const uint32_t r0 = ctx->r[0];
    host(ctx, 65u, 0u, 0u);
    for (uint32_t k = 0; k < n; ++k)
        if (m[k] && mem_read16(ctx, m[k] + 0x74u) & 0xCu) mem_write8(ctx, m[k] + 0x7Cu, mem_read8(ctx, m[k] + 0x7Cu) & ~8u);
    ctx->r[0] = r0;
    return 1;
}
#define PANE(entry, colours, words, kind) do { \
    const uint32_t lr = ctx->r[14]; \
    if (!g_draw || g_pane) { CALL(RECOMP_ORIGINAL(entry)); return; } \
    if (pane(ctx, entry, colours, words, kind)) RETURN_TO(lr); \
} while (0)
RECOMP_OVERRIDE(0x0034652C) { PANE(0x0034652C, 0xA8u, 4u, 0u); }
RECOMP_OVERRIDE(0x003466F8) { PANE(0x003466F8, 0xACu, 2u, 1u); }
RECOMP_OVERRIDE(0x003461B0) { PANE(0x003461B0, 0xB4u, 4u, 2u); }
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
RECOMP_OVERRIDE(0x00339EBC) { EMITTER(0x00339EBC); } /* simple */
RECOMP_OVERRIDE(0x0033A888) { EMITTER(0x0033A888); } /* compact */
RECOMP_OVERRIDE(0x0033AA28) { EMITTER(0x0033AA28); } /* complex */
RECOMP_OVERRIDE(0x0033ACF0) { EMITTER(0x0033ACF0); } /* complex: its children */

/* A particle shape's double buffer opened (nw::gfx; r0: its side at +0x48, what each side holds at +0x1C + 0x20 a side): the
 * game empties a side once a step only, so each image starts from what it held before the step's first */
RECOMP_OVERRIDE(0x002860AC) {
    static struct { uint32_t buffer, step, gen, held; } seen[256];
    if (g_draw) {
        const uint32_t buffer = ctx->r[0], held = buffer + 0x1Cu + (mem_read32(ctx, buffer + 0x48u) << 5);
        uint32_t i = 0;
        while (i < 255u && seen[i].buffer != buffer && seen[i].step == g_step) ++i;
        if (seen[i].buffer != buffer || seen[i].step != g_step)
            seen[i].buffer = buffer, seen[i].step = g_step, seen[i].held = mem_read32(ctx, held);
        else if (seen[i].gen != g_gen)
            mem_write32(ctx, held, seen[i].held);
        seen[i].gen = g_gen;
    }
    CALL(RECOMP_ORIGINAL(0x002860AC));
}

/* ---- this game's ---- */
static uint32_t g_regs[16];
static uint32_t g_scene = 0u; /* where the scene's view is kept */
static uint32_t screens(Context *ctx) { return mem_read32(ctx, g_regs[4] + 0x10Cu); }
static int stage(Context *ctx, uint32_t name) { /* every task of this stage: 0x002C89A4(name, the top screen, 0) */
    ctx->r[2] = 0u;
    return call2(ctx, 0x002C89A4u, name, 0u);
}
/* the top picture: 0x00109E64 to 0x0010A0FC */
static int image_draw(Context *ctx) {
    static const uint32_t models[6] = {0x0010A014u, 0x00109FE4u, 0x0010A020u, 0x00109FF0u, 0x00109FFCu, 0x0010A008u};
    static const uint32_t flat[4] = {0x0010A02Cu, 0x0010A038u, 0x0010A044u, 0x0010A050u};
    const uint32_t app = g_regs[4], s = screens(ctx);
    if (!call2(ctx, 0x0010DD80u, app, 0u) || !call2(ctx, 0x0010E780u, s, 0u)) return 0;
    if (mem_read32(ctx, app + 0x124u) == 2u) { /* the picture kept */
        if (!call2(ctx, 0x0010FF78u, s, 0u)) return 0;
    } else {
        for (uint32_t k = 0; k < 6u; ++k) if (!stage(ctx, models[k])) return 0;
        if (!call2(ctx, 0x0010E8ECu, s, 0u) || !call2(ctx, 0x0010E194u, s, 0u) || !call2(ctx, 0x0010FA70u, s, 0u)) return 0;
        for (uint32_t k = 0; k < 4u; ++k) if (!stage(ctx, flat[k])) return 0;
    }
    const uint32_t shade = mem_read32(ctx, app + 0xF0u), by = mem_read32(ctx, app + 0xFCu);
    if ((int32_t)shade > 0) { /* the fade: its step is +0xFC */
        const float at = (float)shade - (float)(int32_t)by * (1.0f - g_alpha);
        const uint32_t a = at < 0.0f ? 0u : at > 255.0f ? 255u : (uint32_t)(at + 0.5f), size = mem_read32(ctx, 0x0010A2FCu), quad = mem_read32(ctx, app + 0x108u);
        ctx->vfp[0] = ctx->vfp[1] = mem_read32(ctx, 0x0010A2F8u);
        ctx->vfp[2] = mem_read32(ctx, size), ctx->vfp[3] = mem_read32(ctx, size + 0xCu);
        const uint32_t colour = a << 24 | (uint32_t)mem_read8(ctx, app + 0x11Au) << 16 | (uint32_t)mem_read8(ctx, app + 0x119u) << 8 | mem_read8(ctx, app + 0x118u);
        if (!call2(ctx, 0x002C5DCCu, quad + 4u, colour) || !call2(ctx, 0x00116A64u, quad, app + 4u)) return 0;
    }
    return stage(ctx, 0x0010A300u) && call2(ctx, 0x0010DFC0u, s, 0u);
}
static int last_begins(Context *ctx) { (void)ctx; return 1; }
/* A model's round shadows (r1 = the view: its projections at +0x1137C, +0x113BC, its matrices at +0x113FC, +0x1142C, one an eye;
 * the model's bones at +0x38, its shadows' ones at +0x9C4, their sizes at +0x9C8, +0x9BC of them): one 4x4 worked out on the stack
 * from all of that, put on its way first, and sent as it is */
RECOMP_OVERRIDE(0x0018E854) {
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_mesh) { CALL(RECOMP_ORIGINAL(0x0018E854)); return; }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]}, m = r[0], bones = mem_read32(ctx, m + 0x38u), n = mem_read32(ctx, m + 0x9BCu);
    const uint32_t view = mem_read32(ctx, m + 0xE0u) + r[1] * mem_read32(ctx, 0x0018ECDCu) * 4u + 0x50u, which = mem_read32(ctx, m + 0x9C4u);
    uint32_t placed = 4u;
    place_rows(ctx, view + 0x1137Cu, 4u), place_rows(ctx, view + 0x113BCu, 4u);
    place_rows(ctx, view + 0x113FCu, 3u), place_rows(ctx, view + 0x1142Cu, 3u);
    if (bones && which && n && n <= 16u) {
        uint32_t taken[17], t = 0u;
        for (uint32_t k = 0; k <= n; ++k) {
            const uint32_t bone = k < n ? mem_read32(ctx, which + k * 4u) : mem_read32(ctx, m + 0x9C0u);
            uint32_t i = 0u;
            while (i < t && taken[i] != bone) ++i;
            if (i < t || bone >= 512u) continue;
            taken[t++] = bone, ++placed;
            place_rows(ctx, bones + bone * 0x30u, 3u);
        }
        if (mem_read32(ctx, m + 0x9C8u)) place(ctx, mem_read32(ctx, m + 0x9C8u), n, 2u), ++placed;
    }
    const uint32_t outer = g_mesh;
    for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    g_mesh = 0x00295490u;
    const int ok = call_arm(ctx, 0x0018E854u);
    g_mesh = outer;
    if (!ok) return;
    while (placed--) host(ctx, 69u, 0u, 0u);
    RETURN_TO(lr);
}
/* the scene's shadow map, drawn in each image (r0 the scene, r1 the view) */
RECOMP_OVERRIDE(0x00164248) {
    if (g_draw && ctx->r[1] == 0u) g_scene = ctx->r[0] + 0x50u + 0x113FCu;
    CALL(RECOMP_ORIGINAL(0x00164248));
}

/* The step's images, at the first call of its drawing (0x0010DD80, return 0x00109E70): those before the last drawn here, run and
 * shown; then the last one told to the host, drawn by the game as it goes on */
static uint32_t g_shown = 1u; /* the step's last image is shown already */
/* A new shot: the view (3x4) looks from elsewhere at once, or turns away at once, not gone on as it moved the step before. On its
 * way it would sweep across the scene: that step has its own image only */
static int new_shot(Context *ctx) {
    static float view[12], moved, turned;
    static uint32_t step;
    const uint32_t at = g_scene;
    float now[12], eye = 0.0f, turn = 1.0f;
    if (!at) return 0;
    for (uint32_t w = 0; w < 12u; ++w) { const uint32_t bits = mem_read32(ctx, at + w * 4u); memcpy(&now[w], &bits, 4); }
    for (uint32_t i = 0; i < 3u; ++i) {
        float a = 0.0f, b = 0.0f, c = 0.0f;
        for (uint32_t k = 0; k < 3u; ++k) a += view[k * 4u + i] * view[k * 4u + 3u], b += now[k * 4u + i] * now[k * 4u + 3u], c += view[i * 4u + k] * now[i * 4u + k];
        eye += (b - a) * (b - a);
        if (c < turn) turn = c;
    }
    eye = sqrtf(eye), turn = acosf(turn < -1.0f ? -1.0f : turn);
    const int cut = step + 1u != g_step || (eye > 0.3f && eye > 3.0f * moved) || (turn > 0.15f && turn > 3.0f * turned);
    moved = cut ? 0.0f : eye, turned = cut ? 0.0f : turn, step = g_step;
    memcpy(view, now, sizeof view);
    return cut;
}
static int step_images(Context *ctx) {
    host(ctx, 50u, 0u, 0u); /* engine mode on? (marks it used by the game) */
    g_engine = ctx->r[12] ? ctx->r[0] : 0u;
    if (g_engine && mem_read8(ctx, G_NNGX + 0x11u) && !call_arm(ctx, F_WAIT)) return 0; /* a list started at the frame's beginning */
    const uint32_t list = screens(ctx) + 0xC4u + mem_read32(ctx, screens(ctx) + 0x9Cu) * 0x44u;
    if (!g_engine || !list || mem_read32(ctx, list + 0x2Cu) != 0x300u || mem_read8(ctx, G_NNGX + 0x11u)) return g_engine = 0u, 1;
    host(ctx, 75u, 0u, 0u); /* the bottom screen shown is the last one made: the game turns its pictures once a step */
    host(ctx, 51u, 12u, 0u); /* the game draws every image; only the vertices it writes are blended by the host */
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t header[HEADER / 4u];
    for (uint32_t w = 0; w < HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint8_t was_18 = mem_read8(ctx, G_NNGX + 0x18u);
    ++g_step;
    const int cut = new_shot(ctx);
    for (uint32_t sub = 0; sub + 1u < count && !cut; ++sub) {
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
        mem_write8(ctx, G_NNGX + 0x18u, was_18);
        mem_write8(ctx, G_NNGX + 0x11u, 0u), mem_write8(ctx, G_NNGX + 0x12u, 0u);
        host(ctx, 63u, 0u, 0u); /* straight to the last image when late */
        if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
    }
    host(ctx, 52u, count - 1u, count);
    g_alpha = 1.0f, g_draw = 1u, g_shown = 0u, ++g_gen;
    return last_begins(ctx);
}
RECOMP_OVERRIDE(0x0010DD80) {
    if (!g_again && ctx->r[14] == 0x00109E70u) {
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
    CALL(RECOMP_ORIGINAL(0x0010DD80));
}
/* nngxRunCmdlist() of the step's list: run, waited for, its picture given to the host's queue */
RECOMP_OVERRIDE(0x00119038) {
    const uint32_t lr = ctx->r[14];
    if (g_again) RETURN_TO(lr); /* an added image's end: run by step_images() */
    g_draw = lr == SENTINEL ? g_draw : 0u;
    if (lr != 0x002C7120u || g_shown || !g_engine) {
        CALL(RECOMP_ORIGINAL(0x00119038));
        return;
    }
    g_shown = 1u;
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    if (!call2(ctx, 0x00119038u, r0, r1) || !call_arm(ctx, F_WAIT)) return;
    host(ctx, 53u, 0u, 0u);
    host(ctx, 54u, 7u, 0u);
    RETURN_TO(lr);
}
/* the game waits for the refresh that ends its step: the host told first */
RECOMP_OVERRIDE(0x002C22BC) {
    if (g_again) RETURN_TO(ctx->r[14]);
    if (g_engine && ctx->r[14] == 0x002C6F74u) {
        const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
        host(ctx, 74u, 0u, 1u);
        for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    }
    CALL(RECOMP_ORIGINAL(0x002C22BC));
}
