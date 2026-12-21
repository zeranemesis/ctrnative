#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Fire Emblem Awakening (EUR) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * The main loop (0x00100114) steps by the refreshes counted since the last frame (0x001008A4: kept at 0x004BEF04, at
 * least 1), in 1/60 s units everywhere (timers, the held key's repeat of 0x001060BC): a faster refresh makes all of it
 * faster. So the game keeps the console's 60 steps a second and this override draws each step K times.
 * The loop's draw is the three layers 0x003160F4(0), (1), (2), then 0x00315F54 (the list ended and sent), the refresh
 * waits (0x00315ECC from 0x0010024C), 0x00315E7C (the swap) and 0x00100900 (a refresh waited again: left out between
 * images, the game's time standing still there). A layer
 * (the tree at 0x004FE530[i]+0x18) is first processed (0x00314F14: the objects' own logic, the menus' keys) then drawn
 * (0x00314ECC). At the first layer's call this override processes the three layers, then makes the step's images but
 * its last (draw only); the last one is the loop's own, its layers drawn only, handed to the host at its swap.
 *
 * FEA_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define FEA_LAYERS 0x004FE530u
#define FEA_FRAME 0x004BEEF0u /* the frame's counts: +4 refreshes, +8 the last's, +0xC least, +0x10 most, +0x14 elapsed */
#define FEA_GFX_LOCK 0x004EB040u /* the recursive lock of 0x00315E18: owner at +4, count at +8 */

static uint32_t g_in;      /* a draw run by this override */
static uint32_t g_last;    /* the step's last image: the loop's own, until its swap */
static uint32_t g_bypass;  /* test: the original, whatever the engine mode */
static uint32_t g_engine;
static float g_alpha = 1.0f; /* the image under way's place between two steps (native 52) */
static void fea_2d_image(int last);
static void fea_2d_done(Context *ctx, int last);

static inline int fea_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x003160F8u;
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

static inline int fea_call1(Context *ctx, uint32_t entry, uint32_t a0) {
    ctx->r[0] = a0;
    return fea_call(ctx, entry);
}

/* layer i's tree (0: none), processed (0x00314F14) or drawn (0x00314ECC) */
static inline int fea_layer(Context *ctx, uint32_t i, uint32_t entry) {
    const uint32_t tree = mem_read32(ctx, mem_read32(ctx, FEA_LAYERS + 4u * i) + 0x18u);
    if (!tree) return 1;
    ctx->r[0] = tree;
    return fea_call(ctx, entry);
}

/* a layer of the loop (r0 = 0, 1, 2) */
RECOMP_OVERRIDE(0x003160F4) {
    const uint32_t lr = ctx->r[14];
    if (g_last && !g_in) { /* the step's last image: drawn only, its layers processed before */
        g_in = 1u;
        const int ok = fea_layer(ctx, ctx->r[0], 0x00314ECCu);
        g_in = 0u;
        if (!ok) return;
        RETURN_TO(lr);
        return;
    }
    if (g_in || ctx->r[0] != 0u || lr != 0x00100228u) {
        CALL(RECOMP_ORIGINAL(0x003160F4));
        return;
    }
    if (!g_bypass) g_bypass = getenv("FEA_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x003160F4u, 0xF0u);
    const uint32_t enabled = (ctx->r[12] && g_bypass != 2u) ? ctx->r[0] : 0u;
    g_engine = enabled;
    if (!enabled) {
        ctx->r[0] = 0u;
        ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x003160F4));
        return;
    }
    g_in = 1u;
    int ok = fea_layer(ctx, 0u, 0x00314F14u) && fea_layer(ctx, 1u, 0x00314F14u) && fea_layer(ctx, 2u, 0x00314F14u);
    g_in = 0u;
    if (!ok) return;

    /* its step, as many refreshes long as the frame's least (0x004BEEFC): 2 in the menus, 1 on the map */
    ctx->r[0] = mem_read32(ctx, FEA_FRAME + 0xCu);
    ctx->r[12] = 81u;
    SVC(0x003160F4u, 0xF0u);
    ctx->r[0] = 2u;
    ctx->r[12] = 51u;
    SVC(0x003160F4u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    /* the graphics lock (0x00315E18, recursive) taken for the images between two steps while the game's time still
     * runs: one of them, its time standing still, waiting for another thread holding it (a loading one, the avatar's
     * portrait) would wait forever. Given back before the step's last image */
    uint32_t locked = 0;
    if (sub_count > 1u) {
        g_in = 1u;
        locked = fea_call1(ctx, 0x00315E18u, FEA_GFX_LOCK);
        g_in = 0u;
        if (!locked) return;
    }

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x003160F4u, 0xF0u);
        memcpy(&g_alpha, &ctx->r[0], 4); /* the image's place between the two steps */
        if (ctx->r[1]) { /* the last: the loop's own draw, its end at the swap (0x00315E7C) */
            if (locked) {
                locked = 0;
                g_in = 1u;
                const int freed = fea_call1(ctx, 0x00315954u, FEA_GFX_LOCK);
                g_in = 0u;
                if (!freed) return;
            }
            g_last = 1u;
            fea_2d_image(1);
            g_in = 1u;
            ok = fea_layer(ctx, 0u, 0x00314ECCu);
            g_in = 0u;
            if (!ok) return;
            RETURN_TO(lr);
            return;
        }
        fea_2d_image(0);
        g_in = 1u;
        ok = fea_layer(ctx, 0u, 0x00314ECCu) && fea_layer(ctx, 1u, 0x00314ECCu) && fea_layer(ctx, 2u, 0x00314ECCu) &&
             fea_call(ctx, 0x00315F54u) && fea_call(ctx, 0x00315E7Cu);
        if (ok) {
            ctx->r[0] = 5u;
            ctx->r[12] = 54u;
            SVC(0x003160F4u, 0xF0u);
        }
        g_in = 0u;
        ctx->r[12] = 53u;
        SVC(0x003160F4u, 0xF0u);
        fea_2d_done(ctx, 0);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x003160F4u, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo;
            ctx->r[1] = sleep_hi;
            SVC(0x003160F4u, 0x0Au);
        }
    }
    RETURN_TO(lr);
}

/* the swap: the step's last image handed to the host */
RECOMP_OVERRIDE(0x00315E7C) {
    if (!g_last || g_in) {
        CALL(RECOMP_ORIGINAL(0x00315E7C));
        return;
    }
    g_last = 0u;
    CALL(RECOMP_ORIGINAL(0x00315E7C));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    ctx->r[0] = 5u;
    ctx->r[12] = 54u;
    SVC(0x00315E7Cu, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x00315E7Cu, 0xF0u);
    fea_2d_done(ctx, 1);
    RETURN_TO(back);
}

/* a matrix written into the list by the game's uniform writers: the host places it at the image's time (natives
 * 68/69: the source patched in memory while the writer reads it, put back after) */
static inline void fea_mtx_begin(Context *ctx, uint32_t reg, uint32_t count, uint32_t src, uint32_t lr) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3];
    ctx->r[0] = reg, ctx->r[1] = count, ctx->r[2] = src, ctx->r[3] = lr;
    ctx->r[12] = 68u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
}

static inline void fea_mtx_end(Context *ctx) {
    const uint32_t a0 = ctx->r[0];
    ctx->r[12] = 69u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = a0;
}

/* (register, 3x4 matrix) */
RECOMP_OVERRIDE(0x00309000) {
    const uint32_t back = ctx->r[14];
    if ((!g_in && !g_last) || back == 0x003160F8u) { /* the step's last image: its list ended by the loop's own 0x00315F54; or fea_call() */
        CALL(RECOMP_ORIGINAL(0x00309000));
        return;
    }
    fea_mtx_begin(ctx, ctx->r[0] & 0xFFu, 3u, ctx->r[1], back);
    const int sent = fea_call(ctx, 0x00309000u); /* not CALL: it leaves when the slice ends, the matrix never put back */
    fea_mtx_end(ctx);
    if (!sent) return;
    RETURN_TO(back);
}

/* (register, 4x4 matrix) */
RECOMP_OVERRIDE(0x00308E38) {
    const uint32_t back = ctx->r[14];
    if ((!g_in && !g_last) || back == 0x003160F8u) { /* the step's last image: its list ended by the loop's own 0x00315F54; or fea_call() */
        CALL(RECOMP_ORIGINAL(0x00308E38));
        return;
    }
    fea_mtx_begin(ctx, ctx->r[0] & 0xFFu, 4u, ctx->r[1], back);
    const int sent = fea_call(ctx, 0x00308E38u); /* not CALL: it leaves when the slice ends, the matrix never put back */
    fea_mtx_end(ctx);
    if (!sent) return;
    RETURN_TO(back);
}


/* an event waited for (0x400/0x401: a screen's refresh, 0x402: either): from 0x00100900 after the step's swap, the
 * refresh that ends the step. The host is told first (native 74: the refresh it holds back for the step's end may
 * come; r0 the refreshes counted since the step began, r1 those it takes) */
RECOMP_OVERRIDE(0x00315ECC) {
    if (g_engine && ctx->r[14] == 0x0010092Cu) {
        const uint32_t a0 = ctx->r[0], lr = ctx->r[14];
        ctx->r[0] = mem_read32(ctx, 0x004BEEF4u) - mem_read32(ctx, 0x004BEEF8u);
        ctx->r[1] = mem_read32(ctx, FEA_FRAME + 0xCu);
        ctx->r[12] = 74u;
        ctx->host->svc(ctx, 0xF0u);
        ctx->r[0] = a0, ctx->r[14] = lr;
    }
    CALL(RECOMP_ORIGINAL(0x00315ECC));
}

/* nw::gfx's matrix writers (r0: where in the list, r1: the matrix, advanced past it, r2: the command's header): while
 * this override draws, the host writes the matrix placed at the image's time (natives 21, 22, 27: those Super Mario 3D
 * Land's gfx natives use; the camera's view and projection, the models', the skeletons' palettes) */
RECOMP_OVERRIDE(0x0028B9FC) { /* 3x4, after its header */
    if (g_in || g_last) {
        /* a copy on the stack (0x00377418's sprites, 0x00353824's): followed by the call's place, not by where it lies */
        const uint32_t src = ctx->r[1], sp = ctx->r[13];
        const int stack = src >= sp - 0x20000u && src <= sp + 0x20000u;
        ctx->r[3] = stack ? (ctx->r[14] | 1u) : 0u;
        /* 0x00377418's, by its r2 (the model, pushed) too: by the call alone, a model appearing or leaving gave the
         * others its place for a step, a face drawn with another's texture */
        if (stack && ctx->r[14] == 0x00377A1Cu) ctx->r[3] = (ctx->r[3] ^ mem_read32(ctx, sp + 0x130u) * 0xC2B2AE3Du) | 1u;
        ctx->r[12] = stack ? 77u : 21u;
        SVC(0x0028B9FCu, 0xF0u);
        if (ctx->r[12] != 0) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0028B9FC));
}

RECOMP_OVERRIDE(0x0028BA80) { /* 4x4, after its header */
    if (g_in || g_last) {
        ctx->r[12] = 22u;
        SVC(0x0028BA80u, 0xF0u);
        if (ctx->r[12] != 0) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0028BA80));
}

RECOMP_OVERRIDE(0x0028B9C4) { /* 3x4 of a palette, no header */
    if (g_in || g_last) {
        /* a copy on the stack (0x00377418's sprites, 0x00353824's): followed by the call's place, not by where it lies */
        const uint32_t src = ctx->r[1], sp = ctx->r[13];
        const int stack = src >= sp - 0x20000u && src <= sp + 0x20000u;
        ctx->r[3] = stack ? (ctx->r[14] | 1u) : 0u;
        ctx->r[12] = stack ? 78u : 27u;
        SVC(0x0028B9C4u, 0xF0u);
        if (ctx->r[12] != 0) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0028B9C4));
}

/* The 2D (menus, cursor, windows, text): 0x00112D7C (r0 the renderer, r1 a draw's record) draws a range of the
 * renderer's vertices (24 bytes each), which the game writes once a step: each image between two steps showed the
 * step's places. There each such draw gets its vertices placed at the image's time between the step before's (kept at
 * its last image, draw by draw) and this one's, put back once the image's list has run (native 53). Only for a draw
 * like the step before's at its rank (same record, same range), and in it for a sprite with the same picture and not
 * put elsewhere (fea_2d_mix); else the step's own. */
#define FEA_2D_DRAWS 4096u
#define FEA_2D_POOL (1u << 18) /* words */
typedef struct { uint32_t obj, rec[5], n, off; } Fea2dDraw;
static Fea2dDraw g_2d[3][FEA_2D_DRAWS];
static uint32_t g_2d_count[3], g_2d_used[3], g_2d_words[3][FEA_2D_POOL];
static uint32_t g_2d_set;  /* the set the step's last image records into; the one before it the step before's, and so on */
static uint32_t g_2d_rank; /* the draw's rank in the image under way */
static struct { uint32_t at, n, off; } g_2d_saved[FEA_2D_DRAWS];
static uint32_t g_2d_nsaved, g_2d_saved_used, g_2d_saved_words[FEA_2D_POOL];

/* a range of the game's memory (its heaps, its data): not a stray pointer */
static int fea_mem(uint32_t at, uint32_t bytes) {
    const uint32_t end = at + bytes;
    return bytes < 0x01000000u && end >= at &&
           ((at >= 0x00100000u && end <= 0x10000000u) || (at >= 0x14000000u && end <= 0x1C000000u));
}

/* how far a vertex (x, y, z, u, v: floats, then its colour, RGBA) moved from a to b; -1 when it is no more the same
 * picture (u, v) or not a place */
static float fea_2d_moved(const uint32_t *a, const uint32_t *b) {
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
static int fea_2d_mix(const uint32_t *a2, const uint32_t *a, uint32_t *cur, uint32_t n, float t) {
    const uint32_t group = n % 24u == 0u ? 24u : 6u;
    if (!memcmp(a, cur, n * 4u)) return 0;
    for (uint32_t g = 0; g < n; g += group) {
        int same = 1;
        for (uint32_t v = g; v < g + group && same; v += 6u) {
            const float d = fea_2d_moved(a + v, cur + v);
            same = d >= 0.0f && d <= 64.0f;
            if (same && d > 8.0f && a2) {
                const float before = fea_2d_moved(a2 + v, a + v);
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
static void fea_2d_image(int last) {
    g_2d_rank = 0;
    if (last) g_2d_count[g_2d_set] = 0, g_2d_used[g_2d_set] = 0;
}

/* the image's list has run: the game's own vertices back; after the step's last, its set is the step before's */
static void fea_2d_done(Context *ctx, int last) {
    while (g_2d_nsaved) {
        --g_2d_nsaved;
        for (uint32_t k = 0; k < g_2d_saved[g_2d_nsaved].n; ++k)
            mem_write32(ctx, g_2d_saved[g_2d_nsaved].at + 4u * k, g_2d_saved_words[g_2d_saved[g_2d_nsaved].off + k]);
    }
    g_2d_saved_used = 0;
    if (last) g_2d_set = (g_2d_set + 1u) % 3u;
}

RECOMP_OVERRIDE(0x00112D7C) {
    const uint32_t obj = ctx->r[0], rec = ctx->r[1];
    const uint32_t which = (g_in || g_last) && fea_mem(obj, 0xB3A4u) && fea_mem(rec, 0x14u) ? mem_read32(ctx, obj + 0xAF94u) : 2u;
    /* the buffers' places are the GPU's (FCRAM, 0x20000000 on): the game sees them in its linear heap (0x14000000 on) */
    const uint32_t phys = which <= 1u ? mem_read32(ctx, obj + 0xB39Cu + 4u * which) : 0u;
    const uint32_t base = phys >= 0x20000000u && phys < 0x28000000u ? phys - 0x0C000000u : phys;
    const uint32_t at = which <= 1u ? base + 24u * mem_read16(ctx, rec + 0x10u) : 0u, n = which <= 1u ? 6u * mem_read16(ctx, rec + 0x12u) : 0u;
    if (which <= 1u && n && n <= 0x6000u && fea_mem(at, 4u * n) && !(mem_read32(ctx, rec) & 0x1F000u) && !mem_read8(ctx, rec + 0xDu)) {
        uint32_t r[5];
        for (int k = 0; k < 5; ++k) r[k] = mem_read32(ctx, rec + 4u * k);
        const uint32_t rank = g_2d_rank++;
        if (g_last) {
            const uint32_t s = g_2d_set;
            if (rank == g_2d_count[s] && rank < FEA_2D_DRAWS && g_2d_used[s] + n <= FEA_2D_POOL) {
                Fea2dDraw *d = &g_2d[s][rank];
                d->obj = obj, d->n = n, d->off = g_2d_used[s];
                memcpy(d->rec, r, sizeof r);
                for (uint32_t k = 0; k < n; ++k) g_2d_words[s][d->off + k] = mem_read32(ctx, at + 4u * k);
                g_2d_used[s] += n, ++g_2d_count[s];
            }
        } else if (rank < g_2d_count[(g_2d_set + 2u) % 3u] && g_2d_nsaved < FEA_2D_DRAWS && g_2d_saved_used + n <= FEA_2D_POOL) {
            const uint32_t s = (g_2d_set + 2u) % 3u, s2 = (g_2d_set + 1u) % 3u;
            const Fea2dDraw *d = &g_2d[s][rank], *d2 = &g_2d[s2][rank];
            if (d->obj == obj && d->n == n && !memcmp(d->rec, r, sizeof r)) {
                static uint32_t out[FEA_2D_POOL];
                const uint32_t *a = &g_2d_words[s][d->off];
                /* the step before that one's, when the same draw: whether a sprite was still then */
                const uint32_t *a2 = rank < g_2d_count[s2] && d2->obj == obj && d2->n == n && !memcmp(d2->rec, r, sizeof r) ? &g_2d_words[s2][d2->off] : NULL;
                for (uint32_t k = 0; k < n; ++k) out[k] = mem_read32(ctx, at + 4u * k);
                if (fea_2d_mix(a2, a, out, n, g_alpha)) {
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
    CALL(RECOMP_ORIGINAL(0x00112D7C));
}
