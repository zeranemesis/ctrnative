#include "overrides.h"
#include <stdlib.h>

/*
 * Poochy & Yoshi's Woolly World (EUR, 00040000001A4200) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * Good-Feel engine (as Kirby's Extra Epic Yarn). The main loop runs a tree of tasks (0x002BEC94: a task's functor,
 * then its children): the update phase (the objects' logic, frame-counted: a step a refresh pair, 30 a second), then two
 * draw phases (the first's first task 0x002D1420; each layer's draw 0x002C4BA4, 0x002C4EE4) that record the frame into
 * the command list, then the scene's manager (0x002CE510), a resource task (0x002B7F0C) and the frame's end 0x002BAD90
 * (gfx): it waits for the list before (0x002BA3F0), shows the pictures that list made, flips the buffers and runs the
 * new list at once when both screens had a refresh since (else from the VSync callback, gfx->0x128 set).
 * Here the game keeps its 30 steps a second and draws each step K times: at the first draw phase, the step's images but
 * its last are the two draw phases and the frame's end again (the scene's manager and the resource task are the step's
 * alone), each list run at once, waited for and its pictures shown; the last is the loop's own. The matrices are put on
 * their way from the step before where the game sends them, followed by their address, or by the call that sends them and
 * their rank there for a copy on the stack (natives 71, 77 and 22; 51, 12: the host blends the vertices the draws compute).
 *
 * POOCHY_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define POOCHY_FIRST_DRAW 0x002D1420u

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_last;   /* the step's last image: the loop's own, until its frame's end */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_engine; /* the engine mode on at the last step */
static uint32_t g_gfx;    /* the frame's end's object (0x002BAD90's r0) */
static uint32_t g_draw;   /* the game draws an image: what it sends is the host's to place */
static uint32_t g_image;  /* the image's number: the ranks start again at each */
static uint32_t g_pane;   /* a 2D pane is being drawn */
static uint32_t g_bones;  /* a mesh is being drawn, its bones placed */
static uint32_t g_effect; /* an effect's emitters are being drawn */
static uint32_t g_bottom; /* the second draw phase's node (0x002AF67C's r0: the bottom screen's) */

static inline int poochy_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x002BEC98u;
    ctx->r[14] = sentinel;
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
        if (ctx->r[15] == sentinel && !ctx->thumb) {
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

static inline int poochy_ok(uint32_t a) { return ((a >= 0x08000000u && a < 0x18000000u) || (a >= 0x30000000u && a < 0x38000000u)) && !(a & 3u); }

/* a task's member functor's code (node+0xC object, +0x10 function or vtable offset, +0x14 adjust, odd: virtual) */
static uint32_t poochy_target(Context *ctx, uint32_t node) {
    if (!poochy_ok(node) || !mem_read32(ctx, node + 8u)) return 0u;
    const uint32_t obj = mem_read32(ctx, node + 0xCu), fn = mem_read32(ctx, node + 0x10u), adj = mem_read32(ctx, node + 0x14u);
    if (!(adj & 1u)) return fn;
    const uint32_t self = obj + (uint32_t)((int32_t)adj >> 1);
    if (!poochy_ok(self)) return 0u;
    const uint32_t vt = mem_read32(ctx, self);
    return vt >= 0x00100000u && vt < 0x01000000u ? mem_read32(ctx, vt + fn) : 0u;
}

/* a task's first child task (its link at node+4: the first child's link at +0x20, the next one's at +0x1C, the task
 * at +0x24) */
static uint32_t poochy_first_child(Context *ctx, uint32_t node) {
    const uint32_t link = mem_read32(ctx, node + 4u);
    if (!poochy_ok(link)) return 0u;
    const uint32_t c = mem_read32(ctx, link + 0x20u);
    return poochy_ok(c) ? mem_read32(ctx, c + 0x24u) : 0u;
}

/* the picture a screen's list was just sent into made shown, as the frame's end does for the one before:
 * f_00A81F84(screen, left, right, line, format) */
static uint32_t poochy_entry(Context *ctx, uint32_t obj) { return mem_read32(ctx, obj) + mem_read32(ctx, obj + 8u) * 8u; }
static int poochy_swap(Context *ctx, uint32_t screen, uint32_t entry, uint32_t right, uint32_t line) {
    ctx->r[0] = (uint32_t)(int32_t)(int8_t)mem_read8(ctx, entry + 4u);
    if (!poochy_call(ctx, 0x002ACA2Cu)) return 0;
    ctx->r[13] -= 8u;
    mem_write32(ctx, ctx->r[13], ctx->r[0]);
    ctx->r[0] = screen, ctx->r[1] = mem_read32(ctx, entry), ctx->r[2] = right ? mem_read32(ctx, right) : 0u, ctx->r[3] = line;
    const int ok = poochy_call(ctx, 0x00A81F84u);
    ctx->r[13] += 8u;
    return ok;
}
/* the two screens' pictures being made (the frame's end goes on to the next ones) */
typedef struct { uint32_t top, right, top_line, bottom, bottom_line; } PoochyShow;
static void poochy_show(Context *ctx, PoochyShow *s) {
    const uint32_t top = mem_read32(ctx, g_gfx + 0x50u), bottom = mem_read32(ctx, g_gfx + 0x54u), eye = mem_read32(ctx, g_gfx + 0x58u);
    const int both = mem_read8(ctx, g_gfx + 0x10Cu) && mem_read32(ctx, g_gfx + 0x108u) >= 2u && eye;
    s->top = poochy_entry(ctx, top), s->right = both ? poochy_entry(ctx, eye) : s->top, s->top_line = mem_read32(ctx, top + 0x10u);
    s->bottom = poochy_entry(ctx, bottom), s->bottom_line = mem_read32(ctx, bottom + 0x10u);
}
static int poochy_swaps(Context *ctx, const PoochyShow *s) {
    return poochy_swap(ctx, 0x400u, s->top, s->right, s->top_line) && poochy_swap(ctx, 0x401u, s->bottom, 0u, s->bottom_line);
}

/* the frame's end, its list run to its end and its pictures shown (the game's own end shows those of the list before) */
static int poochy_end(Context *ctx) {
    PoochyShow show;
    poochy_show(ctx, &show);
    ctx->r[0] = g_gfx;
    return poochy_call(ctx, 0x002BAD90u) && poochy_call(ctx, 0x00A8242Cu) && poochy_swaps(ctx, &show);
}
/* an image before the step's last: the two draw phases and the frame's end */
static int poochy_image(Context *ctx, uint32_t first, uint32_t second) {
    ++g_image, g_draw = 1u;
    ctx->r[0] = first;
    int ok = poochy_call(ctx, 0x002A24B0u);
    if (ok) ctx->r[0] = second, ok = poochy_call(ctx, 0x002AF67Cu);
    g_draw = 0u;
    return ok && poochy_end(ctx);
}

/* a draw phase's node (vt+8): its screen begun (0x002BAFE4), its tasks (0x002BEC94), its screen ended: the screen's
 * transfer added to the list and the list run so far (0x002BA564) */
RECOMP_OVERRIDE(0x002A24B0) {
    const uint32_t node = ctx->r[0], lr = ctx->r[14];
    if (g_in || mem_read32(ctx, node + 8u) || poochy_target(ctx, poochy_first_child(ctx, node)) != POOCHY_FIRST_DRAW) {
        CALL(RECOMP_ORIGINAL(0x002A24B0));
        return;
    }
    /* the first draw phase */
    if (!g_bypass) g_bypass = getenv("POOCHY_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x002BEC94u, 0xF0u);
    g_engine = ctx->r[12] && g_bypass != 2u && ctx->r[0];
    const uint32_t second = g_bottom;
    if (!g_engine || !g_gfx || !second) {
        ctx->r[0] = node, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x002A24B0));
        return;
    }
    ctx->r[0] = 2u; /* a step two refreshes long */
    ctx->r[12] = 81u;
    SVC(0x002BEC94u, 0xF0u);
    ctx->r[0] = 12u;
    ctx->r[12] = 51u;
    SVC(0x002BEC94u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x002BEC94u, 0xF0u);
        if (ctx->r[1]) { /* the last: the loop's own, handed to the host at its frame's end */
            g_last = 1u, g_draw = 1u, ++g_image;
            ctx->r[0] = node, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x002A24B0));
            return;
        }
        g_in = 1u;
        const int ok = poochy_image(ctx, node, second);
        g_in = 0u;
        if (!ok) return;
        ctx->r[0] = 5u;
        ctx->r[12] = 54u;
        SVC(0x002BEC94u, 0xF0u);
        ctx->r[12] = 53u;
        SVC(0x002BEC94u, 0xF0u);

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x002BEC94u, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x002BEC94u, 0x0Au);
        }
    }
}

/* the second draw phase (the bottom screen: its screen begun 0x002BB230, its tasks, its screen ended 0x002BAD64) */
RECOMP_OVERRIDE(0x002AF67C) {
    if (!g_in) g_bottom = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x002AF67C));
}

/* the frame's end: the step's last image run to its end, shown and handed to the host after it (the game's own end shows
 * the pictures of the step before) */
RECOMP_OVERRIDE(0x002BAD90) {
    const uint32_t lr = ctx->r[14], gfx = ctx->r[0];
    g_draw = 0u;
    if (!g_in) g_gfx = gfx;
    if (!g_last || g_in) {
        CALL(RECOMP_ORIGINAL(0x002BAD90));
        return;
    }
    g_last = 0u;
    if (!poochy_end(ctx)) return;
    ctx->r[0] = 5u;
    ctx->r[12] = 54u;
    SVC(0x002BAD90u, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x002BAD90u, 0xF0u);
    RETURN_TO(lr);
}

/* The lock taken at 0x002BAEA0 in the frame's end, once it read the refreshes counted (gfx->0x100, 0x104 into r7, r8):
 * in engine mode they are made to differ from those it reads again after, so the game runs its list at once, here,
 * rather than from the VSync callback at the next refresh (as Kirby's Extra Epic Yarn) */
RECOMP_OVERRIDE(0x002D0F14) {
    if (ctx->r[14] == 0x002BAEA4u && g_engine) {
        ctx->r[7] = ~mem_read32(ctx, ctx->r[4] + 0x100u);
        ctx->r[8] = ~mem_read32(ctx, ctx->r[4] + 0x104u);
    }
    CALL(RECOMP_ORIGINAL(0x002D0F14));
}

/* A matrix sent from a copy on the stack has no address of its own: named by the call that sends it (its return address)
 * and its rank among that call's in this image */
static uint32_t poochy_stack_name(uint32_t lr) {
    static uint32_t at[64], image[64], n[64];
    for (uint32_t h = 0; h < 64u; ++h) {
        if (at[h] && at[h] != lr) continue;
        if (image[h] != g_image) at[h] = lr, image[h] = g_image, n[h] = 0u;
        return ((lr * 0x9E3779B1u) ^ (++n[h] * 0x85EBCA77u)) | 1u;
    }
    return 0u;
}
/* the matrices sent: (r0 = where in the list, r1 = the matrix, r2 = the header) */
RECOMP_OVERRIDE(0x001058BC) { /* 3x4 */
    if (g_draw && !(g_bones && ctx->r[14] == 0x009406CCu)) { /* not a bone: placed with its mesh */
        const uint32_t r3 = ctx->r[3], key = ctx->r[1] - (ctx->r[13] - 0x20000u) < 0x40000u ? poochy_stack_name(ctx->r[14]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x001058BCu, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x001058BC));
}
RECOMP_OVERRIDE(0x001058F8) { /* 4x4 */
    if (g_draw) {
        ctx->r[12] = 22u;
        SVC(0x001058F8u, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x001058F8));
}

/* A mesh drawn (r1 = the mesh: its pieces at +0x10, +0x14 of them, 0x34 bytes each: how many bones at +2, which ones from
 * +4; r2 = the model: its bones' places at +0x40): the bones it takes put on their way where they are while it is drawn */
RECOMP_OVERRIDE(0x002ACF9C) {
    if (!g_draw || g_bones || !(mem_read8(ctx, mem_read32(ctx, ctx->r[2] + 0x1Cu)) & 2u)) { /* bit 1: a model with bones */
        CALL(RECOMP_ORIGINAL(0x002ACF9C));
        return;
    }
    const uint32_t lr = ctx->r[14], pieces = mem_read32(ctx, ctx->r[1] + 0x10u), n = mem_read32(ctx, ctx->r[1] + 0x14u);
    const uint32_t places = mem_read32(ctx, ctx->r[2] + 0x40u);
    uint32_t r[4], placed = 0u;
    uint8_t taken[512] = {0};
    for (uint32_t k = 0; k < 4u; ++k) r[k] = ctx->r[k];
    for (uint32_t p = pieces; places && p < pieces + (n < 256u ? n : 256u) * 0x34u; p += 0x34u) {
        const uint32_t bones = mem_read16(ctx, p + 2u);
        for (uint32_t k = 0; k < bones && k < 20u; ++k) {
            const uint32_t bone = mem_read16(ctx, p + 4u + k * 2u);
            if (bone >= sizeof taken || taken[bone]) continue;
            taken[bone] = 1u, ++placed;
            ctx->r[0] = 0u, ctx->r[1] = 3u, ctx->r[2] = places + bone * 0x30u, ctx->r[3] = 0u, ctx->r[12] = 68u;
            ctx->host->svc(ctx, 0xF0u);
        }
    }
    for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    if (!placed) {
        CALL(RECOMP_ORIGINAL(0x002ACF9C));
        return;
    }
    g_bones = 1u;
    const int ok = poochy_call(ctx, 0x002ACF9Cu);
    g_bones = 0u;
    if (!ok) return;
    const uint32_t r0 = ctx->r[0];
    while (placed--) ctx->r[12] = 69u, ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0;
    RETURN_TO(lr);
}

/* An effect's emitters drawn (nn::eft: r1 = the list's cursor, the new one given back): its particles put on their way in
 * what was just written there */
RECOMP_OVERRIDE(0x0025AE20) {
    if (!g_draw || g_effect) {
        CALL(RECOMP_ORIGINAL(0x0025AE20));
        return;
    }
    const uint32_t lr = ctx->r[14], from = ctx->r[1];
    g_effect = 1u;
    const int ok = poochy_call(ctx, 0x0025AE20u);
    g_effect = 0u;
    if (!ok) return;
    const uint32_t to = ctx->r[0];
    ctx->r[0] = from, ctx->r[1] = to - from;
    ctx->r[12] = 83u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = to;
    RETURN_TO(lr);
}

/* A 2D pane drawn (nw::lyt: r2 = the pane; its place at +0x48, its opacity at +0x46, its corners' colours): on its way
 * while it is drawn */
static int poochy_pane(Context *ctx, uint32_t entry, uint32_t colours) {
    uint32_t r[4];
    for (uint32_t k = 0; k < 4u; ++k) r[k] = ctx->r[k];
    ctx->r[0] = r[2], ctx->r[1] = 2u, ctx->r[2] = 0x48u, ctx->r[3] = 0x46u, ctx->r[12] = 64u;
    ctx->host->svc(ctx, 0xF0u);
    if (colours) {
        ctx->r[0] = r[2] + colours, ctx->r[1] = 4u, ctx->r[2] = 1u, ctx->r[12] = 82u;
        ctx->host->svc(ctx, 0xF0u);
    }
    for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    g_pane = 1u;
    const int ok = poochy_call(ctx, entry);
    g_pane = 0u;
    if (!ok) return 0;
    const uint32_t r0 = ctx->r[0];
    if (colours) ctx->r[12] = 69u, ctx->host->svc(ctx, 0xF0u);
    ctx->r[12] = 65u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0;
    return 1;
}
RECOMP_OVERRIDE(0x0026521C) { /* a text */
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_pane) {
        CALL(RECOMP_ORIGINAL(0x0026521C));
        return;
    }
    if (poochy_pane(ctx, 0x0026521Cu, 0u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x00265050) { /* a picture */
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_pane) {
        CALL(RECOMP_ORIGINAL(0x00265050));
        return;
    }
    if (poochy_pane(ctx, 0x00265050u, 0xA8u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x00264CD4) { /* a window, or a picture of its own corners */
    const uint32_t lr = ctx->r[14];
    if (!g_draw || g_pane) {
        CALL(RECOMP_ORIGINAL(0x00264CD4));
        return;
    }
    if (poochy_pane(ctx, 0x00264CD4u, 0xB4u)) RETURN_TO(lr);
}
