#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Yoshi's New Island (EUR, 0004000000111C00) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * The main loop (f_001038B4, 60 steps a second): the update (0x00104EB0), then the drawing, a list of calls on the application
 * (sp+0x24): the left eye's scene (0x00106944(0), 0x00106AC0(1), its transfer 0x001068D4(1)), the right eye's when 0x00109A18 says
 * so (4), the bottom screen's (0x00106944(1), 2); the list before waited for (0x00113938), the display's buffers turned, the
 * refresh waited (0x00106B5C), this list run (0x00113640).
 * The update also writes the 2D into lists of their own, which the drawing calls: the sprites (0x00242664), the effects
 * (0x002340B4: their clock 0x001DD804, then 0x001EE6A0 from the list's place r1 to the one given back), a layout (0x002379A4: its
 * own update 0x00246A20, then written when +0x14 or +0x771 says it changed). They are written again for each image, what
 * moves them on left out. The renderer forgets what it has sent (0x001F6DBC, as the update's end has it do) before each.
 * The images of a step before its last are drawn by the game's own functions (image_draw below) into the step's list, run,
 * waited for and shown through the host's queue (native 54, 7: the picture the list's transfer made), the list's header put
 * back as it was; the last is the game's own, shown once its list ran. Each value sent is placed by the host at the image's
 * time, where the game reads it (natives 21, 22, 64, 68, 71, 77, 82, 83). The libraries' part is bench-ref/agent-nintendo/
 * outils/modele.c, common to the games of these libraries (nw::gfx, nw::lyt, nw::eft), their addresses found by modele.py.
 * nngx's state: +0x11 running, +0x12, +0x18, +0x9C the bound list, +0xA0 the list run.
 */

enum { G_NNGX = 0x007A87F8u, F_RUN = 0x00113884u, F_WAIT = 0x00113D24u, SENTINEL = 0x00113884u + 4u, HEADER = 0x60u, CALLS = 4096 };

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
static uint32_t g_mesh = 0u, g_pane = 0u, g_effect = 0u, g_material = 0u; /* a mesh, a pane, an effect, a material being drawn, placed */

/* A matrix sent from a copy on the stack has no address of its own: named by the call that sends it and its rank among
 * that call's in this image. shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
static uint32_t stack_name(Context *ctx, uint32_t from) {
    static uint32_t at[CALLS], gen[CALLS], n[CALLS];
    if (from - (ctx->r[13] - 0x20000u) >= 0x40000u) return 0u;
    uint32_t lr = ctx->r[14];

    uint32_t h = lr * 2654435761u >> 20;
    for (uint32_t probe = 0; probe < 64u; ++probe, h = (h + 1u) & (CALLS - 1u)) {
        if (gen[h] != g_gen) gen[h] = g_gen, at[h] = lr, n[h] = 0u;
        else if (at[h] != lr) continue;
        return ((lr * 0x9E3779B1u) ^ (++n[h] * 0x85EBCA77u)) | 1u;
    }
    return 0u;
}

RECOMP_OVERRIDE(0x0019290C) { /* a 3x4 matrix into the list (r0 where, r1 from, r2 its header) */
    if (g_draw && !g_mesh) {
        const uint32_t r3 = ctx->r[3], key = stack_name(ctx, ctx->r[1]);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        ctx->host->svc(ctx, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0019290C));
}
RECOMP_OVERRIDE(0x00192948) { /* a 4x4 one */
    if (g_draw) {
        ctx->r[12] = 22u;
        ctx->host->svc(ctx, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00192948));
}

RECOMP_OVERRIDE(0x00192A54) { /* a 3x4 one, the other writer */
    if (g_draw && !g_mesh) {
        const uint32_t r3 = ctx->r[3], key = stack_name(ctx, ctx->r[1]);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        ctx->host->svc(ctx, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00192A54));
}
RECOMP_OVERRIDE(0x00192AD8) { /* a 4x4 one, the other writer */
    if (g_draw) {
        ctx->r[12] = 22u;
        ctx->host->svc(ctx, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00192AD8));
}
RECOMP_OVERRIDE(0x00192A1C) { /* a bone of a palette (no header) */
    if (g_draw && !g_mesh && !stack_name(ctx, ctx->r[1])) {
        ctx->r[12] = 27u;
        ctx->host->svc(ctx, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00192A1C));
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
RECOMP_OVERRIDE(0x00631768) {
    const uint32_t lr = ctx->r[14], places = g_draw && !g_mesh ? mem_read32(ctx, ctx->r[2] + 0x14u) : 0u;
    if (!places) {
        CALL(RECOMP_ORIGINAL(0x00631768));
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
    if (call_placed(ctx, 0x00631768u, r, placed, &g_mesh)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x0019C494) { /* vec4s sent (r2 where, r3 how many): a material's texture matrices */
    const uint32_t lr = ctx->r[14], stack = ctx->r[2] - (ctx->r[13] - 0x20000u) < 0x40000u;
    if (!g_draw || g_material == 0x0019C494u || stack || !ctx->r[3] || ctx->r[3] > 16u) {
        CALL(RECOMP_ORIGINAL(0x0019C494));
        return;
    }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    place_texture(ctx, r[2], r[3] * 4u, 0u, 3u, 4u, 1u);
    if (call_placed(ctx, 0x0019C494u, r, 1u, &g_material)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x001E57D8) { /* the effects' camera (r2 = the view by the projection, r3 = the view) */
    const uint32_t lr = ctx->r[14];
    if (!g_draw || lr == SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x001E57D8));
        return;
    }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    uint32_t none = 0u;
    ctx->r[2] = r[2], ctx->r[3] = lr, host(ctx, 68u, 85u, 4u);
    ctx->r[2] = r[3], ctx->r[3] = lr, host(ctx, 68u, 89u, 3u);
    if (call_placed(ctx, 0x001E57D8u, r, 2u, &none)) RETURN_TO(lr);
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
RECOMP_OVERRIDE(0x00192994) { VECTOR(0x00192994, 4u); }
RECOMP_OVERRIDE(0x001929AC) { VECTOR(0x001929AC, 4u); }
RECOMP_OVERRIDE(0x001929C8) { VECTOR(0x001929C8, 8u); }
RECOMP_OVERRIDE(0x001929F0) { VECTOR(0x001929F0, 8u); }
RECOMP_OVERRIDE(0x00192B24) { VECTOR(0x00192B24, 3u); }
RECOMP_OVERRIDE(0x00192B40) { VECTOR(0x00192B40, 3u); }
RECOMP_OVERRIDE(0x00192B60) { VECTOR(0x00192B60, 6u); }
RECOMP_OVERRIDE(0x00192B8C) { VECTOR(0x00192B8C, 6u); }
/* A 2D material (its two colours at +0x6C; at +0x7C, after its textures (32 bytes each, +0x74 bits 0-1), the places of
 * its texture coordinates (5 floats each, bits 2-3); +0x9E's 4: they have been worked out, cleared by the game when it
 * changes one): placed, and worked out again */
static uint32_t pane_material(Context *ctx, uint32_t m) {
    if (!m) return 0u;
    place(ctx, m + 0x6Cu, 2u, 1u);
    const uint32_t bits = mem_read16(ctx, m + 0x74u), places = bits >> 2 & 3u;
    if (!places) return 1u;
    if (!4u) return 1u;
    place_texture(ctx, mem_read32(ctx, m + 0x7Cu) + (bits & 3u) * 32u, places * 5u, 2u, 0u, 5u, 2u);
    mem_write8(ctx, m + 0x9Eu, mem_read8(ctx, m + 0x9Eu) & ~4u);
    return 2u;
}
/* A 2D pane drawn (nw::lyt's Drawer: r2 = the pane; its place at +0x48, its opacity at +0x46, its size at +0x3C, its
 * corners' colours, its materials): on its way while it is drawn */
static int pane(Context *ctx, uint32_t entry, uint32_t colours, uint32_t words, uint32_t kind) { /* 0 a picture, 1 a text, 2 a window */
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    if (!call2(ctx, 0x00631D60u, r[2], 0u)) return 0; /* its material, or 0 */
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
        if (m[k] && mem_read16(ctx, m[k] + 0x74u) & 0xCu) mem_write8(ctx, m[k] + 0x9Eu, mem_read8(ctx, m[k] + 0x9Eu) & ~4u);
    ctx->r[0] = r0;
    return 1;
}
#define PANE(entry, colours, words, kind) do { \
    const uint32_t lr = ctx->r[14]; \
    if (!g_draw || g_pane) { CALL(RECOMP_ORIGINAL(entry)); return; } \
    if (pane(ctx, entry, colours, words, kind)) RETURN_TO(lr); \
} while (0)
RECOMP_OVERRIDE(0x002131D8) { PANE(0x002131D8, 0xA8u, 4u, 0u); }
RECOMP_OVERRIDE(0x002133A4) { PANE(0x002133A4, 0xACu, 2u, 1u); }
RECOMP_OVERRIDE(0x00212EBC) { PANE(0x00212EBC, 0xB4u, 4u, 2u); }

/* ---- this game's ---- */
static uint32_t g_regs[16];
enum { PIECES = 16 };
static struct { uint32_t entry, node; } g_pieces[PIECES];
static uint32_t g_pieces_n = 0u, g_pieces_step = 0u, g_again_pieces = 0u;
static void piece(Context *ctx, uint32_t entry) { /* one the update writes, met in this step */
    if (g_again_pieces) return;
    if (g_pieces_step != g_step) g_pieces_step = g_step, g_pieces_n = 0u;
    if (g_pieces_n < PIECES) g_pieces[g_pieces_n].entry = entry, g_pieces[g_pieces_n++].node = ctx->r[0];
}
RECOMP_OVERRIDE(0x00242664) { piece(ctx, 0x00242664u); CALL(RECOMP_ORIGINAL(0x00242664)); }
RECOMP_OVERRIDE(0x002340B4) { piece(ctx, 0x002340B4u); CALL(RECOMP_ORIGINAL(0x002340B4)); }
RECOMP_OVERRIDE(0x002379A4) { piece(ctx, 0x002379A4u); CALL(RECOMP_ORIGINAL(0x002379A4)); }
RECOMP_OVERRIDE(0x001DD804) { if (g_again_pieces) RETURN_TO(ctx->r[14]); CALL(RECOMP_ORIGINAL(0x001DD804)); }
RECOMP_OVERRIDE(0x00246A20) {
    if (g_again_pieces) { ctx->r[0] = 0u; RETURN_TO(ctx->r[14]); }
    CALL(RECOMP_ORIGINAL(0x00246A20));
}
RECOMP_OVERRIDE(0x001EE6A0) {
    const uint32_t lr = ctx->r[14], from = ctx->r[1];
    if (!g_again_pieces || lr == SENTINEL) { CALL(RECOMP_ORIGINAL(0x001EE6A0)); return; }
    if (!call_arm(ctx, 0x001EE6A0u)) return;
    const uint32_t to = ctx->r[0];
    if (to > from) host(ctx, 83u, from, to - from);
    ctx->r[0] = to;
    RETURN_TO(lr);
}
static int again_begins(Context *ctx) {
    g_again_pieces = 1u;
    for (uint32_t i = 0; g_pieces_step + 1u == g_step && i < g_pieces_n; ++i) {
        const uint32_t node = g_pieces[i].node;
        if (g_pieces[i].entry == 0x002379A4u) mem_write8(ctx, node + 0x771u, 1u);
        if (!call2(ctx, g_pieces[i].entry, node, 0u)) return 0;
    }
    g_again_pieces = 0u;
    const uint32_t renderer = mem_read32(ctx, 0x0077F178u);
    return !renderer || call2(ctx, 0x001F6DBCu, mem_read32(ctx, renderer), 0u);
}
static int image_draw(Context *ctx) {
    const uint32_t app = g_regs[0];
    if (!again_begins(ctx) || !call2(ctx, 0x00106944u, app, 0u) || !call2(ctx, 0x00106AC0u, app, 1u) || !call2(ctx, 0x001068D4u, app, 1u) ||
        !call2(ctx, 0x00109A18u, app, 0u)) return 0;
    if (ctx->r[0] && !call2(ctx, 0x00106AC0u, app, 4u)) return 0;
    return call2(ctx, 0x001068D4u, app, 4u) && call2(ctx, 0x00106944u, app, 1u) && call2(ctx, 0x00106AC0u, app, 2u) &&
           call2(ctx, 0x001068D4u, app, 2u);
}
static int last_begins(Context *ctx) { return again_begins(ctx); }

/* The step's images, at the first call of its drawing (0x00106944, return 0x001039EC): those before the last drawn here, run and
 * shown; then the last one told to the host, drawn by the game as it goes on */
static uint32_t g_shown = 1u; /* the step's last image is shown already */
static int step_images(Context *ctx) {
    host(ctx, 50u, 0u, 0u); /* engine mode on? (marks it used by the game) */
    g_engine = ctx->r[12] ? ctx->r[0] : 0u;
    const uint32_t list = mem_read32(ctx, G_NNGX + 0x9Cu);
    if (!g_engine || !list || mem_read32(ctx, list + 0x2Cu) != 0x300u || mem_read8(ctx, G_NNGX + 0x11u)) return g_engine = 0u, 1;
    host(ctx, 75u, 0u, 0u); /* the bottom screen shown is the last one made: the game turns its pictures once a step */
    host(ctx, 51u, 12u, 0u); /* the game draws every image; only the vertices it writes are blended by the host */
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t header[HEADER / 4u];
    for (uint32_t w = 0; w < HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t written = mem_read32(ctx, 0x0077F5B0u); /* where nngx writes next: its own, not the list's */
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
        mem_write32(ctx, 0x0077F5B0u, written);
        mem_write8(ctx, G_NNGX + 0x18u, was_18);
        mem_write8(ctx, G_NNGX + 0x11u, 0u), mem_write8(ctx, G_NNGX + 0x12u, 0u);
        host(ctx, 63u, 0u, 0u); /* straight to the last image when late */
        if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
    }
    host(ctx, 52u, count - 1u, count);
    g_alpha = 1.0f, g_draw = 1u, g_shown = 0u, ++g_gen;
    return last_begins(ctx);
}
RECOMP_OVERRIDE(0x00106944) {
    if (ctx->r[14] == 0x001039ECu) {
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
    CALL(RECOMP_ORIGINAL(0x00106944));
}
/* nngxRunCmdlist() of the step's list: run, waited for, its picture given to the host's queue */
RECOMP_OVERRIDE(0x00113884) {
    const uint32_t lr = ctx->r[14];
    g_draw = lr == SENTINEL ? g_draw : 0u;
    if (lr != 0x00113668u || g_shown || !g_engine) {
        CALL(RECOMP_ORIGINAL(0x00113884));
        return;
    }
    g_shown = 1u;
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    if (!call2(ctx, F_RUN, r0, r1) || !call_arm(ctx, F_WAIT)) return;
    host(ctx, 53u, 0u, 0u);
    host(ctx, 54u, 7u, 0u);
    RETURN_TO(lr);
}
/* the game waits for the refresh that ends its step: the host told first */
RECOMP_OVERRIDE(0x00113DC0) {
    if (g_engine && ctx->r[14] == 0x00106B70u) {
        const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
        host(ctx, 74u, 0u, 1u);
        for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    }
    CALL(RECOMP_ORIGINAL(0x00113DC0));
}
