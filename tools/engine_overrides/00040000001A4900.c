#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Ever Oasis (EUR, 00040000001A4900) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * Grezzo's gzw, as in Majora's Mask 3D and Luigi's Mansion: the loop 0x0010369C moves everything, then from 0x00103A44 draws the
 * bottom screen (0x00105AA8(0x401)), the top one (0x400), the right eye (0x410), and calls SwapAndWaitVSync 0x0010EE58 (return
 * 0x00103BBC): the other list waited for, the display's buffers turned at the refresh, this one run. Two lists in turn at
 * gzw + 0xAC. An image is the loop's own code from 0x00103A44, in its frame, up to the swap.
 * Every uniform goes through 0x0021D410. The camera (a layer's, +0x28, from +0x814: projections, views, the world's origin) and the
 * bones of a pose (+0x1C) are put where they are at their source, before the game makes the palettes of them; all the rest as it is sent.
 * The images of a step before its last are drawn by the game's own functions (image_draw below) into the step's list, run,
 * waited for and shown through the host's queue (native 54, 7: the picture the list's transfer made), the list's header put
 * back as it was; the last is the game's own, shown once its list ran. Each value sent is placed by the host at the image's
 * time, where the game reads it (natives 21, 22, 64, 68, 71, 77, 82, 83). The libraries' part is bench-ref/agent-nintendo/
 * outils/modele.c, common to the games of these libraries (nw::gfx, nw::lyt, nw::eft), their addresses found by modele.py.
 * nngx's state: +0x11 running, +0x12, +0x18, +0x9C the bound list, +0xA0 the list run.
 */

enum { G_NNGX = 0x00728738u, F_RUN = 0x0013165Cu, F_WAIT = 0x00123080u, SENTINEL = 0x0013165Cu + 4u, HEADER = 0x60u, CALLS = 4096 };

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

RECOMP_OVERRIDE(0x001F2B88) { /* the effects' camera (r2 = the view by the projection, r3 = the view) */
    const uint32_t lr = ctx->r[14];
    if (!g_draw || lr == SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x001F2B88));
        return;
    }
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    uint32_t none = 0u;
    ctx->r[2] = r[2], ctx->r[3] = lr, host(ctx, 68u, 85u, 4u);
    ctx->r[2] = r[3], ctx->r[3] = lr, host(ctx, 68u, 89u, 3u);
    if (call_placed(ctx, 0x001F2B88u, r, 2u, &none)) RETURN_TO(lr);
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
RECOMP_OVERRIDE(0x001F9298) { EMITTER(0x001F9298); } /* simple */
RECOMP_OVERRIDE(0x001F9C64) { EMITTER(0x001F9C64); } /* compact */
RECOMP_OVERRIDE(0x001FA468) { EMITTER(0x001FA468); } /* complex */
RECOMP_OVERRIDE(0x001FA730) { EMITTER(0x001FA730); } /* complex: its children */

/* ---- this game's ---- */
static uint32_t g_regs[16];
static int image_draw(Context *ctx) {
    for (uint32_t i = 0; i < 13u; ++i) ctx->r[i] = g_regs[i];
    return call_arm(ctx, 0x00103A44u);
}
static int last_begins(Context *ctx) { (void)ctx; return 1; }
/* the middle of the loop, made an entry of its own */
RECOMP_OVERRIDE(0x00103A44) { CALL(RECOMP_ORIGINAL(0x00103A44)); }
RECOMP_OVERRIDE(0x0010EE58) {
    if (g_again && ctx->r[14] == 0x00103BBCu) RETURN_TO(SENTINEL); /* an added image is whole: run by step_images() */
    CALL(RECOMP_ORIGINAL(0x0010EE58));
}

/* 0x00302830(layer, screen): its camera sent: projections (4x4, both eyes), views and their inverses (3x4), the world's origin */
RECOMP_OVERRIDE(0x00302830) {
    g_name = 0u;
    if (!g_draw || g_mesh) { CALL(RECOMP_ORIGINAL(0x00302830)); return; }
    const uint32_t lr = ctx->r[14], r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]}, c = mem_read32(ctx, r[0] + 0x28u) + 0x814u;
    place_rows(ctx, c + 0x30u, 4u), place_rows(ctx, c + 0x70u, 4u);
    for (uint32_t k = 0; k < 4u; ++k) place_rows(ctx, c + 0xB0u + k * 0x30u, 3u);
    place(ctx, c + 0x1A0u, 3u, 2u);
    if (call_placed(ctx, 0x00302830u, r, 7u, &g_mesh)) RETURN_TO(lr);
}
/* 0x00221628, 0x002201D0(pose, palette, how many, which bones): a piece's palette made from the pose's bones */
static int palette(Context *ctx, uint32_t entry) {
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]}, bones = mem_read32(ctx, r[0] + 0x1Cu);
    for (uint32_t k = 0; k < r[2]; ++k) place_rows(ctx, bones + (uint32_t)(int16_t)mem_read16(ctx, r[3] + k * 2u) * 0x30u, 3u);
    return call_placed(ctx, entry, r, r[2], &g_mesh);
}
RECOMP_OVERRIDE(0x00221628) {
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_mesh) { CALL(RECOMP_ORIGINAL(0x00221628)); return; }
    if (palette(ctx, 0x00221628u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x002201D0) {
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_mesh) { CALL(RECOMP_ORIGINAL(0x002201D0)); return; }
    if (palette(ctx, 0x002201D0u)) RETURN_TO(lr);
}
/* 0x00214738(model): what it sends from copies on the stack is named by it */
RECOMP_OVERRIDE(0x00214738) { g_name = ctx->r[0]; CALL(RECOMP_ORIGINAL(0x00214738)); }
/* 0x002173B4(batch): the interface's pictures of one material (+0x30C), four vec4s each, sent together */
RECOMP_OVERRIDE(0x002173B4) { g_name = mem_read32(ctx, ctx->r[0] + 0x30Cu); CALL(RECOMP_ORIGINAL(0x002173B4)); }
/* 0x0021D410, 0x0021E5F8(cursor, register, vec4s, from): uniforms into the list, but the palettes made above. From register 0x12 up
 * to 0x55: the interface's pictures, four vec4s each (place and size, colour, its part of two textures). Several together are a text's
 * letters: known by their part of the font, a letter that turns into another doesn't slide there. A buffer of the code's own
 * (0x00727A0C...) is as shared as the stack */
static int uniforms(Context *ctx, uint32_t entry) {
    const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]}, pictures = r[3] == 0x00727A0Cu;
    uint32_t n = 0u;
    for (uint32_t k = 0; k < r[2]; k += 4u) {
        const uint32_t at = r[3] + k * 16u, words = (r[2] - k < 4u ? r[2] - k : 4u) * 4u;
        uint32_t name = stack_name(ctx, r[3] < 0x08000000u ? ctx->r[13] : r[3]);
        if (name) name += r[1];
        if (pictures && r[2] > 4u) {
            name = g_name * 31u + r[2];
            for (uint32_t i = 8u; i < 16u; ++i) name = name * 0x01000193u ^ mem_read32(ctx, at + i * 4u);
        }
        ctx->r[2] = name ? 0x102u : 2u, ctx->r[3] = name;
        host(ctx, 82u, at, pictures ? 8u : words), ++n;
        if (pictures) ctx->r[2] = 0x100u, ctx->r[3] = name + 1u, host(ctx, 82u, at + 32u, 8u), ++n;
    }
    return call_placed(ctx, entry, r, n, &g_mesh);
}
RECOMP_OVERRIDE(0x0021D410) {
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_mesh || ctx->r[3] == 0x00729104u) { CALL(RECOMP_ORIGINAL(0x0021D410)); return; }
    if (uniforms(ctx, 0x0021D410u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x0021E5F8) {
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_mesh || ctx->r[3] == 0x00729104u) { CALL(RECOMP_ORIGINAL(0x0021E5F8)); return; }
    if (uniforms(ctx, 0x0021E5F8u)) RETURN_TO(lr);
}
/* 0x0021D3FC(cursor, projection) */
RECOMP_OVERRIDE(0x0021D3FC) {
    const uint32_t lr = ctx->r[14], r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    if (!g_draw || g_mesh) { CALL(RECOMP_ORIGINAL(0x0021D3FC)); return; }
    const uint32_t name = stack_name(ctx, r[1]);
    ctx->r[2] = name ? 0x102u : 2u, ctx->r[3] = name;
    host(ctx, 82u, r[1], 16u);
    if (call_placed(ctx, 0x0021D3FCu, r, 1u, &g_mesh)) RETURN_TO(lr);
}
/* The effects (nw::eft) are advanced by their draw (s0 the time passed; r3 not 0: drawn as they are): by the step's first image only */
RECOMP_OVERRIDE(0x001FD118) {
    static uint32_t step, gen;
    if (g_draw && step != g_step) step = g_step, gen = g_gen;
    else if (g_draw && gen != g_gen) ctx->r[3] = 1u;
    CALL(RECOMP_ORIGINAL(0x001FD118));
}

/* The step's images, at the first call of its drawing (0x00105AA8, return 0x00103A48): those before the last drawn here, run and
 * shown; then the last one told to the host, drawn by the game as it goes on */
static uint32_t g_shown = 1u; /* the step's last image is shown already */
static int step_images(Context *ctx) {
    host(ctx, 50u, 0u, 0u); /* engine mode on? (marks it used by the game) */
    g_engine = ctx->r[12] ? ctx->r[0] : 0u;
    if (g_engine && mem_read8(ctx, G_NNGX + 0x11u) && !call_arm(ctx, F_WAIT)) return 0; /* a list started at the frame's beginning */
    const uint32_t list = mem_read32(ctx, G_NNGX + 0x9Cu);
    if (!g_engine || !list || mem_read32(ctx, list + 0x2Cu) != 0x300u || mem_read8(ctx, G_NNGX + 0x11u)) return g_engine = 0u, 1;
    host(ctx, 75u, 0u, 0u); /* the bottom screen shown is the last one made: the game turns its pictures once a step */
    host(ctx, 81u, mem_read32(ctx, 0x005DE558u), 0u); /* the refreshes this step lasts: the game changes it */
    host(ctx, 51u, 12u, 0u); /* the game draws every image; only the vertices it writes are blended by the host */
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t header[HEADER / 4u];
    for (uint32_t w = 0; w < HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t written = mem_read32(ctx, 0x005DF130u); /* where nngx writes next: its own, not the list's */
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
        mem_write32(ctx, 0x005DF130u, written);
        mem_write8(ctx, G_NNGX + 0x18u, was_18);
        mem_write8(ctx, G_NNGX + 0x11u, 0u), mem_write8(ctx, G_NNGX + 0x12u, 0u);
        host(ctx, 63u, 0u, 0u); /* straight to the last image when late */
        if (ctx->r[2] && sub + 2u < count) sub = count - 2u;
    }
    host(ctx, 52u, count - 1u, count);
    g_alpha = 1.0f, g_draw = 1u, g_shown = 0u, ++g_gen;
    return last_begins(ctx);
}
RECOMP_OVERRIDE(0x00105AA8) {
    if (!g_again && ctx->r[14] == 0x00103A48u) {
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
    CALL(RECOMP_ORIGINAL(0x00105AA8));
}
/* nngxRunCmdlist() of the step's list: run, waited for, its picture given to the host's queue */
RECOMP_OVERRIDE(0x0013165C) {
    const uint32_t lr = ctx->r[14];
    if (g_again) RETURN_TO(lr); /* an added image's end: run by step_images() */
    g_draw = lr == SENTINEL ? g_draw : 0u;
    if (lr != 0x0011CC3Cu || g_shown || !g_engine) {
        CALL(RECOMP_ORIGINAL(0x0013165C));
        return;
    }
    g_shown = 1u;
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    if (!call2(ctx, 0x0013165Cu, r0, r1) || !call_arm(ctx, F_WAIT)) return;
    host(ctx, 53u, 0u, 0u);
    host(ctx, 54u, 7u, 0u);
    RETURN_TO(lr);
}
/* the game waits for the refresh that ends its step: the host told first */
RECOMP_OVERRIDE(0x0012311C) {
    if (g_again) RETURN_TO(ctx->r[14]);
    if (g_engine && ctx->r[14] == 0x0010EF04u) {
        const uint32_t r[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
        host(ctx, 74u, 0u, 1u);
        for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    }
    CALL(RECOMP_ORIGINAL(0x0012311C));
}
