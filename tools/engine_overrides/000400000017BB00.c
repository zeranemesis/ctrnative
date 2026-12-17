#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Bravely Second: End Layer (EUR, 000400000017BB00) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * The loop of 0x00104194: what moves (0x001047F4), the drawing (0x001047AC, the innermost module's +0x10, into the step's list: two,
 * turned at the step's end), 0x00106B44 (the last step's list waited for, the refresh waited, this one run). The scene's models are
 * not in that list: 0x003CB3F4 sorts what the camera sees and writes it into a list of its own (one of the scene's two) while things
 * move, and the drawing takes the pieces of it (nngxUseSavedCmdlist).
 * The images of a step before its last are drawn by the game's own functions (image_draw below) into the step's list, run,
 * waited for and shown through the host's queue (native 54, 7: the picture the list's transfer made), the list's header put
 * back as it was; the last is the game's own, shown once its list ran. Each value sent is placed by the host at the image's
 * time, where the game reads it (natives 21, 22, 64, 68, 71, 77, 82, 83). The libraries' part is bench-ref/agent-nintendo/
 * outils/modele.c, common to the games of these libraries (nw::gfx, nw::lyt, nw::eft), their addresses found by modele.py.
 * nngx's state: +0x11 running, +0x12, +0x18, +0x9C the bound list, +0xA0 the list run.
 */

enum { G_NNGX = 0x0073B1E0u, F_RUN = 0x0010F304u, F_WAIT = 0x0010F738u, SENTINEL = 0x0010F304u + 4u, HEADER = 0x60u, CALLS = 4096 };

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

RECOMP_OVERRIDE(0x0016371C) { /* a 3x4 matrix into the list (r0 where, r1 from, r2 its header) */
    if (g_draw && !g_mesh) {
        const uint32_t r3 = ctx->r[3], key = stack_name(ctx, ctx->r[1]);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        ctx->host->svc(ctx, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0016371C));
}
RECOMP_OVERRIDE(0x00163758) { /* a 4x4 one */
    if (g_draw && g_mesh != 0x00163758u) {
        ctx->r[12] = 22u;
        ctx->host->svc(ctx, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00163758));
}

RECOMP_OVERRIDE(0x00164004) { /* a 3x4 one, the other writer */
    if (g_draw && !g_mesh) {
        const uint32_t r3 = ctx->r[3], key = stack_name(ctx, ctx->r[1]);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        ctx->host->svc(ctx, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00164004));
}
RECOMP_OVERRIDE(0x00164088) { /* a 4x4 one, the other writer */
    if (g_draw) {
        ctx->r[12] = 22u;
        ctx->host->svc(ctx, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00164088));
}
RECOMP_OVERRIDE(0x00163FCC) { /* a bone of a palette (no header) */
    if (g_draw && !g_mesh && !stack_name(ctx, ctx->r[1])) {
        ctx->r[12] = 27u;
        ctx->host->svc(ctx, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00163FCC));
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

/* vectors sent one at a time, read in place (a vec4, two, a vec3, two; without their index command, and with) */
static int vector(Context *ctx, uint32_t entry, uint32_t words) {
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    if (!g_draw || g_pane || g_material || ctx->r[14] == SENTINEL || r[1] - (ctx->r[13] - 0x20000u) < 0x40000u) return 0;
    uint32_t none = 0u;
    place(ctx, r[1], words, 2u);
    return call_placed(ctx, entry, r, 1u, &none) ? 1 : 2;
}
#define VECTOR(entry, words) do { \
    const uint32_t lr = ctx->r[14]; \
    const int did = vector(ctx, entry, words); \
    if (did == 2) return; \
    if (did) RETURN_TO(lr); \
    CALL(RECOMP_ORIGINAL(entry)); \
} while (0)
RECOMP_OVERRIDE(0x00163F44) { VECTOR(0x00163F44, 4u); }
RECOMP_OVERRIDE(0x00163F5C) { VECTOR(0x00163F5C, 4u); }
RECOMP_OVERRIDE(0x00163F78) { VECTOR(0x00163F78, 8u); }
RECOMP_OVERRIDE(0x00163FA0) { VECTOR(0x00163FA0, 8u); }
RECOMP_OVERRIDE(0x001640D4) { VECTOR(0x001640D4, 3u); }
RECOMP_OVERRIDE(0x001640F0) { VECTOR(0x001640F0, 3u); }
RECOMP_OVERRIDE(0x00164110) { VECTOR(0x00164110, 6u); }
RECOMP_OVERRIDE(0x0016413C) { VECTOR(0x0016413C, 6u); }
/* A 2D pane drawn (the older nw::lyt; r0 = the pane: its size at +0x48, its matrix at +0x80, its opacity at +0xB5), by its
 * kind: a picture's corners' colours at +0x140, its material's seven from the material's +0x10, a text's two at +0xD8 and
 * its letters' two. The texture places (n vec4s) are worked out inside the first draw that needs them: in the others, placed. */
static int old_pane(Context *ctx, uint32_t entry, uint32_t colours, uint32_t words, uint32_t material, uint32_t uv) {
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]}, p = r[0];
    uint32_t at[3], placed = 1u, still = 1u;
    for (uint32_t i = 0; i < 3u; ++i) at[i] = mem_read32(ctx, p + 0x8Cu + i * 0x10u);
    ctx->r[2] = 0x80u, ctx->r[3] = 0xB5u;
    host(ctx, 64u, p, 2u);
    /* a matrix that turns too far in a step the host leaves as it is: its place moves all the same */
    for (uint32_t i = 0; i < 3u; ++i) still &= at[i] == mem_read32(ctx, p + 0x8Cu + i * 0x10u);
    for (uint32_t i = 0; still && i < 3u; ++i) place(ctx, p + 0x8Cu + i * 0x10u, 1u, 2u), ++placed;
    place(ctx, p + 0x48u, 2u, 2u);
    if (words) place(ctx, p + colours, words, 1u), ++placed;
    const uint32_t m = material ? mem_read32(ctx, p + material) : 0u, letters = material ? 0u : mem_read32(ctx, p + 0x100u);
    if (m) place(ctx, m + 0x10u, 7u, 1u), ++placed;
    if (letters) place(ctx, letters + 0x10u, 2u, 1u), ++placed;
    if (uv && mem_read32(ctx, p + uv) && mem_read32(ctx, p + uv) <= 4u) place(ctx, p + uv + 4u, mem_read32(ctx, p + uv) * 4u, 2u), ++placed;
    if (!call_placed(ctx, entry, r, placed, &g_pane)) return 0;
    const uint32_t r0 = ctx->r[0];
    host(ctx, 65u, 0u, 0u);
    ctx->r[0] = r0;
    return 1;
}
#define OLD_PANE(entry, colours, words, material, uv) do { \
    const uint32_t lr = ctx->r[14]; \
    if (!g_draw || g_pane) { CALL(RECOMP_ORIGINAL(entry)); return; } \
    if (old_pane(ctx, entry, colours, words, material, uv)) RETURN_TO(lr); \
} while (0)
RECOMP_OVERRIDE(0x00537EDC) { OLD_PANE(0x00537EDC, 0x140u, 4u, 0x13Cu, 0xD8u); }
RECOMP_OVERRIDE(0x0053848C) { OLD_PANE(0x0053848C, 0xD8u, 2u, 0u, 0u); }
RECOMP_OVERRIDE(0x00537068) { OLD_PANE(0x00537068, 0u, 0u, 0x164u, 0xD4u); }

/* ---- this game's ---- */
static uint32_t g_regs[16];
/* The scenes written while things moved, this step: what 0x003CB3F4 was given, and what it had to sort (16 bytes each) */
static struct { uint32_t r[4], n; uint32_t (*seen)[4]; } g_scenes[8];
static uint32_t g_nscenes = 0u, g_camera = 0u;
static int scenes(Context *ctx) {
    for (uint32_t i = 0; i < g_nscenes; ++i) {
        const uint32_t list = mem_read32(ctx, g_scenes[i].r[0] + 0xCu), at = mem_read32(ctx, list + 0xCu);
        for (uint32_t k = 0; k < g_scenes[i].n * 4u; ++k) mem_write32(ctx, at + k * 4u, g_scenes[i].seen[k >> 2][k & 3u]);
        mem_write32(ctx, list + 0x10u, at + g_scenes[i].n * 16u);
        if (!call2(ctx, 0x0049E090u, mem_read32(ctx, g_scenes[i].r[0]), 0u)) return 0; /* what the renderer believes sent already: nothing */
        for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = g_scenes[i].r[k];
        if (!call_arm(ctx, 0x003CB3F4u)) return 0;
    }
    return 1;
}
static int image_draw(Context *ctx) {
    return scenes(ctx) && call2(ctx, 0x001047ACu, g_regs[0], g_regs[1]) && call2(ctx, 0x0011F324u, 0u, 0u);
}
static int last_begins(Context *ctx) {
    return scenes(ctx);
}
RECOMP_OVERRIDE(0x00106B44) { /* the step's end */
    g_nscenes = 0u;
    CALL(RECOMP_ORIGINAL(0x00106B44));
}
RECOMP_OVERRIDE(0x003CB3F4) {
    if (!g_draw && g_nscenes < 8u) /* the others are the drawing's own */ {
        const uint32_t list = mem_read32(ctx, ctx->r[0] + 0xCu), from = mem_read32(ctx, list + 0xCu), n = (mem_read32(ctx, list + 0x10u) - from) >> 4;
        void *seen = n < 65536u ? realloc(g_scenes[g_nscenes].seen, n * 16u + 16u) : 0;
        if (seen) {
            g_scenes[g_nscenes].seen = seen, g_scenes[g_nscenes].n = n;
            for (uint32_t k = 0; k < 4u; ++k) g_scenes[g_nscenes].r[k] = ctx->r[k];
            for (uint32_t k = 0; k < n * 4u; ++k) g_scenes[g_nscenes].seen[k >> 2][k & 3u] = mem_read32(ctx, from + k * 4u);
            ++g_nscenes, g_camera = ctx->r[1] + 0x148u;
        }
    }
    CALL(RECOMP_ORIGINAL(0x003CB3F4));
}
/* A fight's drawing (r0 = it): done once for what moved, the byte at [+0x78]+5 cleared at its end: kept for the next image */
RECOMP_OVERRIDE(0x001C831C) {
    const uint32_t lr = ctx->r[14], flag = mem_read32(ctx, ctx->r[0] + 0x78u) + 5u, was = mem_read8(ctx, flag);
    if (!g_again || lr == SENTINEL) { CALL(RECOMP_ORIGINAL(0x001C831C)); return; }
    if (!call_arm(ctx, 0x001C831Cu)) return;
    mem_write8(ctx, flag, was);
    RETURN_TO(lr);
}
/* A material's texture places (r2 = it: +0x168 of them from +0x16C, 0x58 bytes each: how it is mapped at +4, 0: by the vertices' own;
 * scale, turn, place at +0x10; +0x24: to work out again), each matrix sent from the stack: put on their way where they are, a
 * jump (the next picture of a texture, a place that comes round) not crossed */
RECOMP_OVERRIDE(0x004C0790) {
    const uint32_t lr = ctx->r[14], m = ctx->r[2], n = g_draw && !g_mesh ? mem_read32(ctx, m + 0x168u) : 0u;
    uint32_t own = n && n <= 3u;
    for (uint32_t k = 0; own && k < n; ++k) own = mem_read32(ctx, m + 0x170u + k * 0x58u) == 0u;
    if (!own) { CALL(RECOMP_ORIGINAL(0x004C0790)); return; }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    for (uint32_t k = 0, at = m + 0x17Cu; k < n; ++k, at += 0x58u)
        place(ctx, at, 3u, 2u), place_texture(ctx, at + 12u, 2u, 0u, 0u, 2u, 2u), mem_write8(ctx, at + 0x14u, 1u);
    if (!call_placed(ctx, 0x004C0790u, r, n * 2u, &g_mesh)) return;
    for (uint32_t k = 0; k < n; ++k) mem_write8(ctx, m + 0x190u + k * 0x58u, 1u);
    RETURN_TO(lr);
}

/* The step's images, at the first call of its drawing (0x001047AC, return 0x00104300): those before the last drawn here, run and
 * shown; then the last one told to the host, drawn by the game as it goes on */
static uint32_t g_shown = 1u; /* the step's last image is shown already */
/* A new shot: the view (3x4) looks from elsewhere at once, or turns away at once, not gone on as it moved the step before. On its
 * way it would sweep across the scene: that step has its own image only */
static int new_shot(Context *ctx) {
    static float view[12], moved, turned;
    static uint32_t step;
    static int was;
    const uint32_t at = g_camera;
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
    const int cut = step + 1u != g_step || (eye > 1.0f && eye > 3.0f * moved) || (turn > 0.15f && turn > 3.0f * turned);
    moved = cut && !was ? 0.0f : eye, turned = cut && !was ? 0.0f : turn, was = cut, step = g_step; /* two in a row: it moves fast */
    memcpy(view, now, sizeof view);
    return cut;
}
static int step_images(Context *ctx) {
    host(ctx, 50u, 0u, 0u); /* engine mode on? (marks it used by the game) */
    g_engine = ctx->r[12] ? ctx->r[0] : 0u;
    if (g_engine && mem_read8(ctx, G_NNGX + 0x11u) && !call_arm(ctx, F_WAIT)) return 0; /* a list started at the frame's beginning */
    const uint32_t list = mem_read32(ctx, G_NNGX + 0x9Cu);
    if (!g_engine || !list || mem_read32(ctx, list + 0x2Cu) != 0x300u || mem_read8(ctx, G_NNGX + 0x11u)) return g_engine = 0u, 1;
    host(ctx, 75u, 0u, 0u); /* the bottom screen shown is the last one made: the game turns its pictures once a step */
    host(ctx, 51u, 12u, 0u); /* the game draws every image; only the vertices it writes are blended by the host */
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t header[HEADER / 4u];
    for (uint32_t w = 0; w < HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t written = mem_read32(ctx, 0x0071D0D4u); /* where nngx writes next: its own, not the list's */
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
        mem_write32(ctx, 0x0071D0D4u, written);
        mem_write8(ctx, G_NNGX + 0x18u, was_18);
        mem_write8(ctx, G_NNGX + 0x11u, 0u), mem_write8(ctx, G_NNGX + 0x12u, 0u);
        host(ctx, 63u, 0u, 0u); /* straight to the last image when late */
        if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
    }
    host(ctx, 52u, count - 1u, count);
    g_alpha = 1.0f, g_draw = 1u, g_shown = 0u, ++g_gen;
    return last_begins(ctx);
}
RECOMP_OVERRIDE(0x001047AC) {
    if (!g_again && ctx->r[14] == 0x00104300u) {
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
    CALL(RECOMP_ORIGINAL(0x001047AC));
}
/* nngxRunCmdlist() of the step's list: run, waited for, its picture given to the host's queue */
RECOMP_OVERRIDE(0x0010F304) {
    const uint32_t lr = ctx->r[14];
    if (g_again) RETURN_TO(lr); /* an added image's end: run by step_images() */
    g_draw = lr == SENTINEL ? g_draw : 0u;
    if (lr != 0x001072F8u || g_shown || !g_engine) {
        CALL(RECOMP_ORIGINAL(0x0010F304));
        return;
    }
    g_shown = 1u;
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    if (!call2(ctx, 0x0010F304u, r0, r1) || !call_arm(ctx, F_WAIT)) return;
    host(ctx, 53u, 0u, 0u);
    host(ctx, 54u, 7u, 0u);
    RETURN_TO(lr);
}
/* the game waits for the refresh that ends its step: the host told first */
RECOMP_OVERRIDE(0x0010F7D4) {
    if (g_again) RETURN_TO(ctx->r[14]);
    if (g_engine && ctx->r[14] == 0x001072ECu) {
        const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
        host(ctx, 74u, 0u, 1u);
        for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    }
    CALL(RECOMP_ORIGINAL(0x0010F7D4));
}
