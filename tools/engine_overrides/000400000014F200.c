#include "overrides.h"
#include <math.h>
#include <stdlib.h>

/*
 * Animal Crossing: Happy Home Designer (EUR, 000400000014F200) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * NintendoWare's demo framework, as New Leaf (0004000000198F00.c). The main thread's loop 0x0042FD64 calls the
 * application's frame (vt+0x64, 0x001BF17C), under the lock [0x00726D80]: the step's logic (vt+0x6C, 0x0042DCF0), its
 * draw into the bound list (vt+0x68, 0x001BF8F4), the list before waited for and cleared, the heaps of the objects'
 * lists exchanged and the framebuffers' transfer added (vt+0x78, 0x001BF2E8); then, unlocked, the present (vt+0x7C,
 * 0x0042FBB0: the refreshes counted since the last present waited up to [this+0x70], then nngxSwapBuffers
 * 0x005AF720(0x402)); locked again, the list drawn run (nngxRunCmdlist 0x005AF668), the two lists [this+0x128 + i*4]
 * exchanged ([this+0x148]) and the display ring turned ([this+0x124], mod 3).
 * Here the game keeps its steps and draws each step K times: at the frame's draw, the step's images but its last are
 * the draw, the list's end, the present (its refresh not waited) and the run again, as the frame does them; the last is
 * the frame's own. Each image waits for its list's end after its run (nngxWaitCmdlistDone, 0x005AFA0C). What moves is
 * placed between the two steps as the game sends it; the host blends the vertex arrays the step writes (native 51, 12).
 *
 * HHD_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define HHD_FRAME_DRAW 0x001BF1C4u /* the frame's return from its draw (vt+0x68) */
#define HHD_PRESENT 0x001BF21Cu    /* vt+0x7C's return from the present 0x0042FBB4 */
#define HHD_FRAME_RUN 0x001BF264u  /* the frame's return from nngxRunCmdlist */
#define HHD_LOCK 0x00726D80u       /* the frame's lock object's pointer */
#define HHD_WAIT_LIST 0x005AFA0Cu  /* nngxWaitCmdlistDone: the bound list run to its end */

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_engine; /* the engine mode on at the last step */
static uint32_t g_step;   /* counts the steps */
static void hhd_effects(Context *ctx);
static uint32_t g_last;   /* the step's last image: the frame's own, until its run */

static inline int hhd_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x001BF8F8u;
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

static inline int hhd_call1(Context *ctx, uint32_t entry, uint32_t a0) {
    ctx->r[0] = a0;
    return hhd_call(ctx, entry);
}

/* an image between two steps: the frame but its logic (0x0042F984 to 0x0042FA2C), under the frame's lock */
static int hhd_image(Context *ctx, uint32_t app) {
    const uint32_t vt = mem_read32(ctx, app), lock = mem_read32(ctx, HHD_LOCK);
    int ok = hhd_call1(ctx, mem_read32(ctx, vt + 0x68u), app);
    if (ok) ok = hhd_call1(ctx, mem_read32(ctx, vt + 0x78u), app);
    if (ok) ok = hhd_call1(ctx, 0x0011D484u, lock);
    if (ok) mem_write8(ctx, app + 0x158u, 0u), ok = hhd_call1(ctx, mem_read32(ctx, vt + 0x7Cu), app);
    if (ok) mem_write8(ctx, app + 0x158u, 1u), ok = hhd_call1(ctx, 0x0011D408u, lock);
    if (!ok) return 0;
    uint32_t i = mem_read32(ctx, app + 0x148u);
    ok = hhd_call1(ctx, 0x0010876Cu, mem_read32(ctx, app + 0x128u + i * 4u));
    if (ok) ctx->r[1] = 1u, ok = hhd_call1(ctx, 0x00435234u, mem_read32(ctx, 0x00727618u));
    if (ok) ok = hhd_call(ctx, 0x005AF668u);
    if (ok) ok = hhd_call(ctx, HHD_WAIT_LIST);
    if (!ok) return 0;
    i = 1u - i;
    mem_write32(ctx, app + 0x148u, i);
    ok = hhd_call1(ctx, 0x0010876Cu, mem_read32(ctx, app + 0x128u + i * 4u));
    mem_write32(ctx, app + 0x124u, (mem_read32(ctx, app + 0x124u) + 1u) % 3u);
    return ok;
}

/* the frame's draw (vt+0x68, r0 = the application) */
RECOMP_OVERRIDE(0x001BF8F4) {
    const uint32_t lr = ctx->r[14], app = ctx->r[0];
    if (g_in || lr != HHD_FRAME_DRAW) {
        CALL(RECOMP_ORIGINAL(0x001BF8F4));
        return;
    }
    if (!g_bypass) g_bypass = getenv("HHD_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x001BF8F4u, 0xF0u);
    g_engine = ctx->r[12] && g_bypass != 2u && ctx->r[0];
    const uint32_t refreshes = mem_read32(ctx, app + 0x70u);
    if (!g_engine || refreshes < 1u || refreshes > 3u) {
        ctx->r[0] = app, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x001BF8F4));
        return;
    }
    ctx->r[0] = refreshes;
    ctx->r[12] = 81u;
    SVC(0x001BF8F4u, 0xF0u);
    ctx->r[0] = 12u;
    ctx->r[12] = 51u;
    SVC(0x001BF8F4u, 0xF0u);
    ++g_step;
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x001BF8F4u, 0xF0u);
        const uint32_t last = ctx->r[1];
        hhd_effects(ctx);
        if (last) { /* the last: the frame's own, handed to the host after its run */
            g_last = 1u;
            ctx->r[0] = app, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x001BF8F4));
            return;
        }
        g_in = 1u;
        const int ok = hhd_image(ctx, app);
        if (ok) {
            ctx->r[0] = 5u;
            ctx->r[12] = 54u;
            SVC(0x001BF8F4u, 0xF0u);
        }
        g_in = 0u;
        ctx->r[12] = 53u;
        SVC(0x001BF8F4u, 0xF0u);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x001BF8F4u, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x001BF8F4u, 0x0Au);
        }
    }
}

/* the present: an image between two steps swaps the buffers without waiting for the refresh; the step's last tells the
 * host it waits for its step's end (native 74) */
RECOMP_OVERRIDE(0x0042FBB0) {
    if (g_in || ctx->r[14] == HHD_PRESENT) {
        if (g_in) {
            const uint32_t app = ctx->r[0], back = ctx->r[14], lock = mem_read32(ctx, HHD_LOCK);
            if ((int32_t)mem_read32(ctx, app + 0x14Cu) > 0) {
                hhd_call1(ctx, 0x0011D408u, lock);
                hhd_call1(ctx, 0x005AF720u, 0x402u);
                hhd_call1(ctx, 0x0011D484u, lock);
            }
            RETURN_TO(back);
            return;
        }
        if (g_engine) {
            const uint32_t a0 = ctx->r[0];
            ctx->r[0] = 0u, ctx->r[1] = 1u;
            ctx->r[12] = 74u;
            SVC(0x0042FBB0u, 0xF0u);
            ctx->r[0] = a0;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0042FBB0));
}

/* nngxRunCmdlist at the frame's end: the step's last image handed to the host after it */
RECOMP_OVERRIDE(0x005AF668) {
    if (!g_last || g_in || ctx->r[14] != HHD_FRAME_RUN) {
        CALL(RECOMP_ORIGINAL(0x005AF668));
        return;
    }
    g_last = 0u;
    CALL(RECOMP_ORIGINAL(0x005AF668));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    if (!hhd_call(ctx, HHD_WAIT_LIST)) return;
    ctx->r[0] = 5u;
    ctx->r[12] = 54u;
    SVC(0x005AF668u, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x005AF668u, 0xF0u);
    RETURN_TO(back);
}


static inline int hhd_drawing(void) { return g_in || g_last; }
static inline uint32_t hhd_name(uint32_t object, uint32_t part) { return ((object * 0x9E3779B1u) ^ (part * 0x85EBCA77u)) | 1u; }

static void hhd_put_back(Context *ctx) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    ctx->r[12] = 69u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1;
}

/* 3x4 rows at an address placed until hhd_put_back() */
static void hhd_matrix(Context *ctx, uint32_t at, uint32_t name) {
    uint32_t keep[4];
    for (uint32_t w = 0; w < 4u; ++w) keep[w] = ctx->r[w];
    ctx->r[0] = 0x5Au, ctx->r[1] = 3u, ctx->r[2] = at, ctx->r[3] = name, ctx->r[12] = 68u;
    ctx->host->svc(ctx, 0xF0u);
    for (uint32_t w = 0; w < 4u; ++w) ctx->r[w] = keep[w];
}
/* the game's code at entry run with what was placed, then back to its caller */
static void hhd_placed_call(Context *ctx, uint32_t entry, uint32_t placed) {
    const uint32_t back = ctx->r[14];
    const int done = hhd_call(ctx, entry);
    while (placed--) hhd_put_back(ctx);
    if (done) ctx->r[14] = back, ctx->r[15] = back & ~1u, ctx->thumb = back & 1u;
}
/* the name of a matrix sent from its copy on the stack, by its sender */
static uint32_t hhd_stack_name(Context *ctx) {
    if (ctx->r[1] - (ctx->r[13] - 0x20000u) >= 0x40000u) return 0u;
    const uint32_t lr = ctx->r[14];
    switch (lr) {
    case 0x003F7840u: return hhd_name(ctx->r[6], 1u); /* a material's own copy of the view: r6 its piece of list */
    case 0x003F7890u: return hhd_name(ctx->r[6], 2u);
    case 0x003F82B4u: return hhd_name(ctx->r[6], 3u); /* r6 the model drawn */
    case 0x003F262Cu: return hhd_name(ctx->r[4], 4u); /* r4 the object, its list kept */
    case 0x00191D5Cu: case 0x00191EDCu: return hhd_name(ctx->r[9], 5u);
    }
    return hhd_name(lr, 6u); /* one a screen (the camera's) */
}
static int hhd_rows(Context *ctx, uint32_t native) {
    if (!hhd_drawing()) return 0;
    const uint32_t name = hhd_stack_name(ctx), r3 = ctx->r[3];
    ctx->r[3] = name;
    ctx->r[12] = name && native == 71u ? 77u : native;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[3] = r3;
    return ctx->r[12] != 0u;
}
RECOMP_OVERRIDE(0x001246FC) { /* 3x4 */
    if (hhd_rows(ctx, 71u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x001246FC));
}
RECOMP_OVERRIDE(0x00124738) { /* 4x4 */
    if (hhd_rows(ctx, 22u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00124738));
}
/* a skinned shape (r0: its groups of bones from +0x10, +0x14 of them of 0x34 bytes, how many bones at +2, which from +4
 * on; r2: the skeleton, the bones' matrices at +0x14): its bones placed where the skeleton keeps them */
RECOMP_OVERRIDE(0x0053F9E4) {
    const uint32_t groups = mem_read32(ctx, ctx->r[0] + 0x10u), n = mem_read32(ctx, ctx->r[0] + 0x14u), bones = mem_read32(ctx, ctx->r[2] + 0x14u);
    if (!hhd_drawing() || ctx->r[14] == 0x001BF8F8u || n > 64u) {
        CALL(RECOMP_ORIGINAL(0x0053F9E4));
        return;
    }
    uint32_t seen[32] = {0}, placed = 0u; /* each bone once */
    for (uint32_t g = 0; g < n; ++g) {
        const uint32_t at = groups + g * 0x34u, count = mem_read8(ctx, at) & 3u ? mem_read16(ctx, at + 2u) : 1u;
        for (uint32_t k = 0; k < count && k < 20u; ++k) {
            const uint32_t b = mem_read16(ctx, at + 4u + k * 2u);
            if (b >= 1024u || seen[b >> 5] >> (b & 31u) & 1u) continue;
            seen[b >> 5] |= 1u << (b & 31u);
            hhd_matrix(ctx, bones + b * 48u, 0x0053F9E4u), ++placed;
        }
    }
    hhd_placed_call(ctx, 0x0053F9E4u, placed);
}

enum { HHD_SCROLLS = 0u, HHD_COLOURS = 1u, HHD_FLOATS = 2u };
/* values read where they are, placed until hhd_put_back() */
static void hhd_place(Context *ctx, uint32_t at, uint32_t words, uint32_t kind) {
    uint32_t keep[4];
    for (uint32_t w = 0; w < 4u; ++w) keep[w] = ctx->r[w];
    ctx->r[0] = at, ctx->r[1] = words, ctx->r[2] = kind, ctx->r[3] = 0u;
    ctx->r[12] = 82u;
    ctx->host->svc(ctx, 0xF0u);
    for (uint32_t w = 0; w < 4u; ++w) ctx->r[w] = keep[w];
}
/* a material sent (r3: its colours from +0x24, +0x54 and +0x134 on, its textures' coordinates from +0x58) */
RECOMP_OVERRIDE(0x003FAB30) {
    if (!hhd_drawing() || ctx->r[14] == 0x001BF8F8u) {
        CALL(RECOMP_ORIGINAL(0x003FAB30));
        return;
    }
    const uint32_t m = ctx->r[3];
    hhd_place(ctx, m + 0x24u, 9u, HHD_COLOURS);
    hhd_place(ctx, m + 0x54u, 1u, HHD_COLOURS);
    hhd_place(ctx, m + 0x58u, 36u, HHD_SCROLLS);
    hhd_place(ctx, m + 0x134u, 3u, HHD_COLOURS);
    hhd_placed_call(ctx, 0x003FAB30u, 4u);
}
/* the 2D: a pane drawn (r2: its matrix on the screen at +0x48, its size at +0x3C, its opacity in the word at +0x44) */
static void hhd_pane(Context *ctx, uint32_t entry) {
    const uint32_t pane = ctx->r[2];
    hhd_matrix(ctx, pane + 0x48u, 0x003CF3E4u);
    hhd_place(ctx, pane + 0x3Cu, 2u, HHD_FLOATS);
    hhd_place(ctx, pane + 0x44u, 1u, HHD_COLOURS);
    hhd_placed_call(ctx, entry, 3u);
}
RECOMP_OVERRIDE(0x003CF3E4) {
    if (!hhd_drawing() || ctx->r[14] == 0x001BF8F8u) CALL(RECOMP_ORIGINAL(0x003CF3E4));
    else hhd_pane(ctx, 0x003CF3E4u);
}
RECOMP_OVERRIDE(0x00308968) { /* a text */
    if (!hhd_drawing() || ctx->r[14] == 0x001BF8F8u) CALL(RECOMP_ORIGINAL(0x00308968));
    else hhd_pane(ctx, 0x00308968u);
}
RECOMP_OVERRIDE(0x00308430) { /* a window: its frame left behind by its text a step long */
    if (!hhd_drawing() || ctx->r[14] == 0x001BF8F8u) CALL(RECOMP_ORIGINAL(0x00308430));
    else hhd_pane(ctx, 0x00308430u);
}
/* a picture's four colours */
RECOMP_OVERRIDE(0x0030879C) {
    if (!hhd_drawing() || ctx->r[14] == 0x001BF8F8u) {
        CALL(RECOMP_ORIGINAL(0x0030879C));
        return;
    }
    hhd_place(ctx, ctx->r[2] + 0xA8u, 4u, HHD_COLOURS);
    hhd_placed_call(ctx, 0x0030879Cu, 1u);
}
/* the effects: the step writes their pieces of list (r0: the system, five pieces from +0x21C on, each where and how many
 * words), its images draw them */
static uint32_t g_effects;
RECOMP_OVERRIDE(0x003DD700) {
    g_effects = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x003DD700));
}
static void hhd_effects(Context *ctx) {
    for (uint32_t k = 0; g_effects && k < 5u; ++k) {
        ctx->r[0] = mem_read32(ctx, g_effects + 0x21Cu + k * 8u), ctx->r[1] = mem_read32(ctx, g_effects + 0x220u + k * 8u) * 4u;
        ctx->r[12] = 83u;
        if (ctx->r[0] && ctx->r[1]) ctx->host->svc(ctx, 0xF0u);
    }
}

/* a character drawn (r0): what its draw takes back once a step (+0x4C0: bit 7 hidden this time, +0x4C1 bit 2) is left to
 * the step's other images */
RECOMP_OVERRIDE(0x004D1A84) {
    const uint32_t who = ctx->r[0], back = ctx->r[14];
    if (!g_in || back == 0x001BF8F8u) {
        CALL(RECOMP_ORIGINAL(0x004D1A84));
        return;
    }
    const uint32_t flags = mem_read32(ctx, who + 0x4C0u);
    if (!hhd_call(ctx, 0x004D1A84u)) return;
    mem_write32(ctx, who + 0x4C0u, flags);
    RETURN_TO(back);
}
/* a list kept by its object until told to write it again (bit of the flags at), taken back by the step's first image:
 * written by each of its images */
static void hhd_again(Context *ctx, uint32_t at, uint32_t bit) {
    static struct { uint32_t at, step; } seen[1024];
    const uint32_t h = (at >> 2 ^ at >> 12) & 1023u;
    if (!hhd_drawing()) return;
    const uint32_t flags = mem_read32(ctx, at);
    if (flags & bit) seen[h].at = at, seen[h].step = g_step;
    else if (seen[h].at == at && seen[h].step == g_step) mem_write32(ctx, at, flags | bit);
}
RECOMP_OVERRIDE(0x00435B8C) { /* a camera's */
    hhd_again(ctx, ctx->r[0] + 0x78u, 1u);
    CALL(RECOMP_ORIGINAL(0x00435B8C));
}
RECOMP_OVERRIDE(0x0041A5A0) { /* a 2D layout's */
    hhd_again(ctx, ctx->r[0] + 0x140u, 8u);
    CALL(RECOMP_ORIGINAL(0x0041A5A0));
}
