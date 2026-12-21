#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Fire Emblem Echoes (EUR) - 144 Hz mode, the Super Mario 3D Land way. As Fates (0004000000179500.c), the same engine; the models are NintendoWare H3D's, as Happy Home Designer's (000400000014F200.c).
 *
 * The loop (0x0010406C): the three layers 0x00105158(0), (1), (2), each first processed (0x00109B54: the objects' own
 * logic) then drawn (0x0010A098), their tree at [0x0063BE28 + i*4]+0x14; the end of the list and the screens' transfers
 * (0x00105EB8); the list before waited for and cleared (0x00105D34); the buffers swapped (0x00105D94: a refresh waited
 * when none came since the last swap, the count 0x005C84EC against [0x005C6CD4+0x30]); the list run and the other one
 * bound (0x00105CC8); the step's refreshes waited (0x00106104: at least [0x005C84F8], counted from [0x005C84F0]).
 * At the first layer's call this override processes the three layers, then makes the step's images but its last (draw
 * only); the last one is the loop's own, its layers drawn only, handed to the host after its run.
 *
 * FEE_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define FEE_LAYERS 0x0063BE28u
#define FEE_VBLANKS 0x005C84ECu /* the refreshes counted; +4 at the step's begin, +0xC the step's least */
#define FEE_ELAPSED 0x005C8504u /* how many sixtieths the step lasts: what moves in a draw (windows, portraits) adds it */
#define FEE_GFX 0x005C6CD4u     /* +0x30: the count at the last swap */
#define FEE_WAIT_LIST 0x00114B34u /* nngxWaitCmdlistDone */
#define FEE_LIST_AT 0x005C8B08u /* where the list is being written */
#define FEE_SENTINEL 0x0010515Cu

static uint32_t g_in;      /* a draw run by this override */
static uint32_t g_last;    /* the step's last image: the loop's own, until its run */
static uint32_t g_bypass;  /* test: the original, whatever the engine mode */
static uint32_t g_engine;
static uint32_t g_step;
static uint32_t g_movie;     /* a movie plays: one image a step, its pictures at their rate */
static uint32_t g_later;     /* the image under way is not the step's first: nothing moves in its draw */
static float g_share;        /* the image's part of the step, since the one drawn before it */
static uint32_t g_elapsed;   /* the step's FEE_ELAPSED, 0 in the game's memory for its later images */
static float g_alpha = 1.0f; /* the image under way's place between two steps (native 52) */
static void fee_2d_image(int last);
static void fee_2d_done(Context *ctx, int last);

static inline int fee_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    ctx->r[14] = FEE_SENTINEL;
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
        if (ctx->r[15] == FEE_SENTINEL && !ctx->thumb) {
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
static inline int fee_call1(Context *ctx, uint32_t entry, uint32_t a0) {
    ctx->r[0] = a0;
    return fee_call(ctx, entry);
}

/* layer i's tree (0: none), processed (0x00109B54) or drawn (0x0010A098) */
static inline int fee_layer(Context *ctx, uint32_t i, uint32_t entry) {
    const uint32_t tree = mem_read32(ctx, mem_read32(ctx, FEE_LAYERS + 4u * i) + 0x14u);
    return tree ? fee_call1(ctx, entry, tree) : 1;
}

/* an image between two steps, after its layers: the loop's own end of a frame, no refresh waited */
static int fee_finish(Context *ctx) {
    if (!fee_call(ctx, 0x00105EB8u) || !fee_call(ctx, 0x00105D34u)) return 0;
    const uint32_t now = mem_read32(ctx, FEE_VBLANKS), swapped = mem_read32(ctx, FEE_GFX + 0x30u);
    if (swapped == now) mem_write32(ctx, FEE_GFX + 0x30u, now - 1u);
    return fee_call(ctx, 0x00105D94u) && fee_call(ctx, 0x00105CC8u) && fee_call(ctx, FEE_WAIT_LIST); /* run to its end: the picture shown is the one its transfer makes */
}

/* a layer of the loop (r0 = 0, 1, 2) */
RECOMP_OVERRIDE(0x00105158) {
    const uint32_t lr = ctx->r[14];
    if (g_last && !g_in) { /* the step's last image: drawn only, its layers processed before */
        g_in = 1u;
        const int ok = fee_layer(ctx, ctx->r[0], 0x0010A098u);
        g_in = 0u;
        if (ok) RETURN_TO(lr);
        return;
    }
    if (g_in || ctx->r[0] != 0u || lr != 0x00104110u) {
        CALL(RECOMP_ORIGINAL(0x00105158));
        return;
    }
    if (!g_bypass) g_bypass = getenv("FEE_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x00105158u, 0xF0u);
    g_engine = ctx->r[12] && g_bypass != 2u && ctx->r[0];
    if (!g_engine) {
        ctx->r[0] = 0u, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x00105158));
        return;
    }
    g_in = 1u;
    g_later = 0u, g_movie = 0u;
    int ok = fee_layer(ctx, 0u, 0x00109B54u) && fee_layer(ctx, 1u, 0x00109B54u) && fee_layer(ctx, 2u, 0x00109B54u);
    g_in = 0u;
    if (!ok) return;

    ctx->r[0] = mem_read32(ctx, FEE_VBLANKS + 0xCu);
    ctx->r[12] = 81u;
    SVC(0x00105158u, 0xF0u);
    ctx->r[0] = 2u; /* no list pass: what this override does not place is the step's, the 2D's vertices are placed here (fee_2d_mix) */
    ctx->r[12] = 51u;
    SVC(0x00105158u, 0xF0u);
    ++g_step;
    const uint32_t sub_count = ctx->r[0] && !g_movie ? ctx->r[0] : 1u;

    uint32_t kept = 0u;
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub, ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00105158u, 0xF0u);
        const uint32_t last = ctx->r[1];
        const float before = sub ? g_alpha : 0.0f;
        memcpy(&g_alpha, &ctx->r[0], 4);
        g_share = g_alpha - before;
        if (sub && !g_later) g_elapsed = mem_read32(ctx, FEE_ELAPSED), mem_write32(ctx, FEE_ELAPSED, 0u);
        g_later = sub;
        fee_2d_image(last != 0u);
        /* a screen already filled (a movie's picture) is not cleared this once (+3, +4: 2, put to 0 by the list's end): by
         * none of the step's images */
        if (!sub) kept = mem_read16(ctx, FEE_GFX + 3u);
        else mem_write16(ctx, FEE_GFX + 3u, (uint16_t)kept);
        g_in = 1u;
        if (last) { /* the loop's own, its end after the run (0x00105CC8) */
            g_last = 1u;
            ok = fee_layer(ctx, 0u, 0x0010A098u);
            g_in = 0u;
            if (ok) RETURN_TO(lr);
            return;
        }
        ok = fee_layer(ctx, 0u, 0x0010A098u) && fee_layer(ctx, 1u, 0x0010A098u) && fee_layer(ctx, 2u, 0x0010A098u) && fee_finish(ctx);
        if (ok) {
            ctx->r[0] = 7u;
            ctx->r[12] = 54u;
            SVC(0x00105158u, 0xF0u);
        }
        g_in = 0u;
        ctx->r[12] = 53u;
        SVC(0x00105158u, 0xF0u);
        fee_2d_done(ctx, 0);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x00105158u, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x00105158u, 0x0Au);
        }
    }
}

/* a movie's object (0x00429F88; the movie at +0x58) puts its picture in the list as it is processed: only the step's first
 * image had it, the others were black */
RECOMP_OVERRIDE(0x00429F88) {
    if (mem_read32(ctx, ctx->r[0] + 0x58u)) g_movie = 1u;
    CALL(RECOMP_ORIGINAL(0x00429F88));
}

/* the list run: the step's last image handed to the host, which is told the loop goes to wait for the step's end */
RECOMP_OVERRIDE(0x00105CC8) {
    if (!g_last || g_in) {
        CALL(RECOMP_ORIGINAL(0x00105CC8));
        return;
    }
    const uint32_t back = ctx->r[14];
    g_in = 1u;
    const int ok = fee_call(ctx, 0x00105CC8u) && fee_call(ctx, FEE_WAIT_LIST);
    g_in = 0u, g_last = 0u;
    if (g_later) mem_write32(ctx, FEE_ELAPSED, g_elapsed), g_later = 0u;
    if (!ok) return;
    ctx->r[0] = mem_read32(ctx, FEE_VBLANKS) - mem_read32(ctx, FEE_VBLANKS + 4u);
    ctx->r[1] = mem_read32(ctx, FEE_VBLANKS + 0xCu);
    ctx->r[12] = 74u;
    SVC(0x00105CC8u, 0xF0u);
    ctx->r[0] = 7u;
    ctx->r[12] = 54u;
    SVC(0x00105CC8u, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x00105CC8u, 0xF0u);
    fee_2d_done(ctx, 1);
    RETURN_TO(back);
}

/* the map's camera moves (0x00363F6C: its speed, its eye, then its view) when the map is drawn: once a step, by its first
 * image; the others keep it as it is */
RECOMP_OVERRIDE(0x00363F6C) {
    if ((g_in || g_last) && g_later) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00363F6C));
}

/* a battle's effects (0x001B6248: s0 the time gone, their particles moved by it as they are drawn): each image's own part
 * of the step, their logic run at the display's rate */
RECOMP_OVERRIDE(0x001B6248) {
    if (g_in || g_last) {
        float gone;
        memcpy(&gone, &ctx->vfp[0], 4);
        gone *= g_share;
        memcpy(&ctx->vfp[0], &gone, 4);
    }
    CALL(RECOMP_ORIGINAL(0x001B6248));
}
/* the battle's quake (0x00177A50: where the picture is put, at random): the same for all the step's images */
RECOMP_OVERRIDE(0x00177A50) {
    if ((g_in || g_last) && g_later) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00177A50));
}
/* drawn once a frame (its count 0x005C84E8, kept at +0x5C): each image's */
RECOMP_OVERRIDE(0x001C0AE0) {
    if ((g_in || g_last) && g_later) mem_write32(ctx, ctx->r[0] + 0x5Cu, mem_read32(ctx, FEE_VBLANKS - 4u) - 1u);
    CALL(RECOMP_ORIGINAL(0x001C0AE0));
}

RECOMP_OVERRIDE(0x001C0EE4) {
    if ((g_in || g_last) && g_later) mem_write32(ctx, ctx->r[0] + 0x58u, mem_read32(ctx, FEE_VBLANKS - 4u) - 1u);
    CALL(RECOMP_ORIGINAL(0x001C0EE4));
}
/* a blinking mark (it counts its draws at +0x1C): counted once a step */
RECOMP_OVERRIDE(0x001E259C) {
    const uint32_t count = mem_read32(ctx, ctx->r[0] + 0x1Cu);
    if ((g_in || g_last) && g_later && count) mem_write32(ctx, ctx->r[0] + 0x1Cu, count - 1u);
    CALL(RECOMP_ORIGINAL(0x001E259C));
}

/* an animation moved by no time (0x003DE868: r0 the animation, s0 the time gone) forgets that it ended (+0x12, 8), which the
 * logic waits for: the step's later images, which have no time, leave it as it is */
RECOMP_OVERRIDE(0x003DE868) {
    if ((g_in || g_last) && g_later && !(ctx->vfp[0] << 1)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x003DE868));
}
static inline int fee_drawing(void) { return g_in || g_last; }
static inline uint32_t fee_name(uint32_t object, uint32_t part) { return ((object * 0x9E3779B1u) ^ (part * 0x85EBCA77u)) | 1u; }

static void fee_put_back(Context *ctx) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    ctx->r[12] = 69u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1;
}
/* a matrix's rows at an address placed until fee_put_back() */
static void fee_matrix_rows(Context *ctx, uint32_t at, uint32_t name, uint32_t rows) {
    uint32_t keep[4];
    for (uint32_t w = 0; w < 4u; ++w) keep[w] = ctx->r[w];
    ctx->r[0] = 0x5Au, ctx->r[1] = rows, ctx->r[2] = at, ctx->r[3] = name, ctx->r[12] = 68u;
    ctx->host->svc(ctx, 0xF0u);
    for (uint32_t w = 0; w < 4u; ++w) ctx->r[w] = keep[w];
}
static void fee_matrix(Context *ctx, uint32_t at, uint32_t name) { fee_matrix_rows(ctx, at, name, 3u); }
/* the game's code at entry run with what was placed, then back to its caller */
static void fee_placed_call(Context *ctx, uint32_t entry, uint32_t placed) {
    const uint32_t back = ctx->r[14];
    const int done = fee_call(ctx, entry);
    while (placed--) fee_put_back(ctx);
    if (done) ctx->r[14] = back, ctx->r[15] = back & ~1u, ctx->thumb = back & 1u;
}
/* the name of a matrix sent from its copy on the stack, by its sender */
static uint32_t fee_stack_name(Context *ctx) {
    if (ctx->r[1] - (ctx->r[13] - 0x20000u) >= 0x40000u) return 0u;
    return fee_name(ctx->r[14], 6u);
}
static int fee_rows(Context *ctx, uint32_t native) {
    if (!fee_drawing()) return 0;
    uint32_t name = fee_stack_name(ctx);
    const uint32_t r3 = ctx->r[3];
    if (!name && ctx->r[14] == 0x00134908u) name = fee_name(ctx->r[1], 7u); /* a unit of the map, its place in itself */
    ctx->r[3] = name;
    ctx->r[12] = name && native == 71u ? 77u : native;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[3] = r3;
    return ctx->r[12] != 0u;
}
RECOMP_OVERRIDE(0x0012FCE8) { /* 3x4 */
    if (fee_rows(ctx, 71u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0012FCE8));
}
RECOMP_OVERRIDE(0x0012FD24) { /* 4x4 */
    if (fee_drawing() && ctx->r[14] == 0x001328B0u) { /* the 2D renderers' view: the map's units and their life bars stand in it */
        fee_matrix_rows(ctx, ctx->r[1], fee_name(ctx->r[1], 8u), 4u);
        fee_placed_call(ctx, 0x0012FD24u, 1u);
        return;
    }
    if (fee_rows(ctx, 22u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0012FD24));
}
/* a skinned shape (r0: its groups of bones from +0x10, +0x14 of them of 0x34 bytes, how many bones at +2, which from +4
 * on; r2: the skeleton, the bones' matrices at +0x14): its bones placed where the skeleton keeps them */
RECOMP_OVERRIDE(0x00441E68) {
    const uint32_t groups = mem_read32(ctx, ctx->r[0] + 0x10u), n = mem_read32(ctx, ctx->r[0] + 0x14u), bones = mem_read32(ctx, ctx->r[2] + 0x14u);
    if (!fee_drawing() || ctx->r[14] == FEE_SENTINEL || n > 64u) {
        CALL(RECOMP_ORIGINAL(0x00441E68));
        return;
    }
    uint32_t seen[32] = {0}, placed = 0u; /* each bone once */
    for (uint32_t g = 0; g < n; ++g) {
        const uint32_t at = groups + g * 0x34u, count = mem_read8(ctx, at) & 3u ? mem_read16(ctx, at + 2u) : 1u;
        for (uint32_t k = 0; k < count && k < 20u; ++k) {
            const uint32_t b = mem_read16(ctx, at + 4u + k * 2u);
            if (b >= 1024u || seen[b >> 5] >> (b & 31u) & 1u) continue;
            seen[b >> 5] |= 1u << (b & 31u);
            fee_matrix(ctx, bones + b * 48u, 0x00441E68u), ++placed;
        }
    }
    fee_placed_call(ctx, 0x00441E68u, placed);
}

/* The 2D (menus, cursor, windows, text): 0x001247EC (r0 the renderer, r1 a draw's record) draws a range of the
 * renderer's vertices (24 bytes each), which the game writes once a step: each image between two steps showed the
 * step's places. There each such draw gets its vertices placed at the image's time between the step before's (kept at
 * its last image, draw by draw) and this one's, put back once the image's list has run (native 53). Only for a draw
 * like one of the step before's (fee_2d_like), and in it for a sprite with the same picture and not
 * put elsewhere (fee_2d_mix); else the step's own. */
#define FEE_2D_DRAWS 4096u
#define FEE_2D_POOL (1u << 18) /* words */
typedef struct { uint32_t obj, rec[4], n, off; } Fef2dDraw;
static Fef2dDraw g_2d[3][FEE_2D_DRAWS];
static uint32_t g_2d_count[3], g_2d_used[3], g_2d_words[3][FEE_2D_POOL];
static uint32_t g_2d_set;  /* the set the step's last image records into; the one before it the step before's, and so on */
static uint32_t g_2d_rank; /* the draw's rank in the image under way */
static struct { uint32_t at, n, off; } g_2d_saved[FEE_2D_DRAWS];
static uint32_t g_2d_nsaved, g_2d_saved_used, g_2d_saved_words[FEE_2D_POOL];

/* a range of the game's memory (its heaps, its data): not a stray pointer */
static int fee_mem(uint32_t at, uint32_t bytes) {
    const uint32_t end = at + bytes;
    return bytes < 0x01000000u && end >= at &&
           ((at >= 0x00100000u && end <= 0x10000000u) || (at >= 0x14000000u && end <= 0x1C000000u) || (at >= 0x30000000u && end <= 0x38000000u));
}

/* how far a vertex (x, y, z, u, v: floats, then its colour, RGBA) moved from a to b; -1 when it is no more the same
 * picture (u, v) or not a place */
static float fee_2d_moved(const uint32_t *a, const uint32_t *b) {
    float pa[3], pb[3];
    memcpy(pa, a, 12), memcpy(pb, b, 12);
    if (a[3] != b[3] || a[4] != b[4]) return -1.0f;
    float d = 0.0f;
    for (int c = 0; c < 3; ++c) {
        if (!isfinite(pa[c]) || !isfinite(pb[c])) return -1.0f;
        d = fmaxf(d, fabsf(pb[c] - pa[c]));
    }
    return d;
}

/* cur (the step's vertices) placed at t between a (the step before's) and it, a sprite (4 vertices) at a time, when
 * it is the same sprite moving: the same picture, not 64 pixels away, and not one that stood still the step before
 * (a2, when known) and is now more than 8 pixels away (the menu cursor put on another line: the console shows it
 * there at once, a slide between the two was never on its screen). Else the step's own. Colours too, a channel at a
 * time, when they fade (no more than 64 a step; a colour switched is the step's). 1: something moved */
static int fee_2d_mix(const uint32_t *a2, const uint32_t *a, uint32_t *cur, uint32_t n, float t) {
    const uint32_t group = n % 24u == 0u ? 24u : 6u;
    if (!memcmp(a, cur, n * 4u)) return 0;
    for (uint32_t g = 0; g < n; g += group) {
        int same = 1;
        for (uint32_t v = g; v < g + group && same; v += 6u) {
            const float d = fee_2d_moved(a + v, cur + v);
            same = d >= 0.0f && d <= 64.0f;
            if (same && d > 8.0f && a2) {
                const float before = fee_2d_moved(a2 + v, a + v);
                same = !(before >= 0.0f && before < 1.0f);
            }
        }
        if (!same) continue;
        for (uint32_t v = g; v < g + group; v += 6u) {
            for (int c = 0; c < 3; ++c) {
                float fa, fb;
                memcpy(&fa, &a[v + c], 4), memcpy(&fb, &cur[v + c], 4);
                const float o = fa + (fb - fa) * t;
                memcpy(&cur[v + c], &o, 4);
            }
            uint32_t col = 0;
            int fades = 1;
            for (int c = 0; c < 4 && fades; ++c) {
                const int ca = a[v + 5u] >> (8 * c) & 0xFF, cb = cur[v + 5u] >> (8 * c) & 0xFF;
                fades = abs(cb - ca) <= 64;
                col |= (uint32_t)(ca + (int)lroundf((cb - ca) * t)) << (8 * c);
            }
            if (fades) cur[v + 5u] = col;
        }
    }
    return 1;
}

/* the image's draws begin (sub-frame or the step's last) */
static void fee_2d_image(int last) {
    g_2d_rank = 0;
    if (last) g_2d_count[g_2d_set] = 0, g_2d_used[g_2d_set] = 0;
}

/* the image's list has run: the game's own vertices back; after the step's last, its set is the step before's */
static void fee_2d_done(Context *ctx, int last) {
    while (g_2d_nsaved) {
        --g_2d_nsaved;
        for (uint32_t k = 0; k < g_2d_saved[g_2d_nsaved].n; ++k)
            mem_write32(ctx, g_2d_saved[g_2d_nsaved].at + 4u * k, g_2d_saved_words[g_2d_saved[g_2d_nsaved].off + k]);
    }
    g_2d_saved_used = 0;
    if (last) g_2d_set = (g_2d_set + 1u) % 3u;
}

/* in a step's set, the draw like this one (same renderer, same state, as many vertices) nearest to its rank: a window
 * opened or a letter more shifts the ranks, and where the vertices are (the record's last word) */
static const Fef2dDraw *fee_2d_like(uint32_t set, uint32_t rank, uint32_t obj, uint32_t n, const uint32_t *r) {
    for (uint32_t d = 0; d <= 16u; ++d)
        for (int side = 0; side < (d ? 2 : 1); ++side) {
            const uint32_t at = side ? rank - d : rank + d;
            if (at >= g_2d_count[set]) continue;
            const Fef2dDraw *o = &g_2d[set][at];
            if (o->obj == obj && o->n == n && !memcmp(o->rec, r, sizeof o->rec)) return o;
        }
    return NULL;
}

RECOMP_OVERRIDE(0x001247EC) {
    const uint32_t obj = ctx->r[0], rec = ctx->r[1];
    const uint32_t which = fee_drawing() && fee_mem(obj, 0x3100u) && fee_mem(rec, 0x14u) ? mem_read32(ctx, obj + 0x25D8u) : 2u;
    /* the buffers' places are the GPU's (FCRAM, 0x20000000 on): the game sees them in its linear heap (0x30000000 on) */
    const uint32_t phys = which <= 1u ? mem_read32(ctx, obj + 0x30E8u + 4u * which) : 0u;
    const uint32_t base = phys >= 0x20000000u && phys < 0x28000000u ? phys + 0x10000000u : phys;
    const uint32_t at = which <= 1u ? base + 24u * mem_read16(ctx, rec + 0x10u) : 0u, n = which <= 1u ? 6u * mem_read16(ctx, rec + 0x12u) : 0u;
    if (which <= 1u && n && n <= 0x6000u && fee_mem(at, 4u * n) && !mem_read8(ctx, rec + 0xDu)) {
        uint32_t r[4];
        for (int k = 0; k < 4; ++k) r[k] = mem_read32(ctx, rec + 4u * k);
        const uint32_t rank = g_2d_rank++;
        if (g_last) {
            const uint32_t s = g_2d_set;
            if (rank == g_2d_count[s] && rank < FEE_2D_DRAWS && g_2d_used[s] + n <= FEE_2D_POOL) {
                Fef2dDraw *d = &g_2d[s][rank];
                d->obj = obj, d->n = n, d->off = g_2d_used[s];
                memcpy(d->rec, r, sizeof r);
                for (uint32_t k = 0; k < n; ++k) g_2d_words[s][d->off + k] = mem_read32(ctx, at + 4u * k);
                g_2d_used[s] += n, ++g_2d_count[s];
            }
        } else if (g_2d_nsaved < FEE_2D_DRAWS && g_2d_saved_used + n <= FEE_2D_POOL) {
            const uint32_t s = (g_2d_set + 2u) % 3u, s2 = (g_2d_set + 1u) % 3u;
            const Fef2dDraw *d = fee_2d_like(s, rank, obj, n, r);
            if (d) {
                const Fef2dDraw *d2 = fee_2d_like(s2, (uint32_t)(d - g_2d[s]), obj, n, r); /* the step before that one's: whether a sprite was still then */
                static uint32_t out[FEE_2D_POOL];
                const uint32_t *a = &g_2d_words[s][d->off];
                const uint32_t *a2 = d2 ? &g_2d_words[s2][d2->off] : NULL;
                for (uint32_t k = 0; k < n; ++k) out[k] = mem_read32(ctx, at + 4u * k);
                if (fee_2d_mix(a2, a, out, n, g_alpha)) {
                    /* a pulsing highlight passes the alpha test only from its own opacity on (the list's last command, register
                     * 0x104): that moves with it */
                    const uint32_t test = mem_read32(ctx, FEE_LIST_AT) - 8u, was = mem_read32(ctx, at + 20u) >> 24;
                    if (fee_mem(test, 8u) && mem_read32(ctx, test + 4u) == 0x00030104u && (mem_read32(ctx, test) & 1u) && (mem_read32(ctx, test) >> 8) == was)
                        mem_write32(ctx, test, (mem_read32(ctx, test) & 0xFFu) | (out[5] >> 24) << 8);
                    g_2d_saved[g_2d_nsaved].at = at, g_2d_saved[g_2d_nsaved].n = n, g_2d_saved[g_2d_nsaved].off = g_2d_saved_used;
                    for (uint32_t k = 0; k < n; ++k) {
                        g_2d_saved_words[g_2d_saved_used + k] = mem_read32(ctx, at + 4u * k);
                        mem_write32(ctx, at + 4u * k, out[k]);
                    }
                    g_2d_saved_used += n, ++g_2d_nsaved;
                }
            }
        }
    }
    CALL(RECOMP_ORIGINAL(0x001247EC));
}
