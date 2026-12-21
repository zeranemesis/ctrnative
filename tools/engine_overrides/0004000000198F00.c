#include "overrides.h"
#include <math.h>
#include <stdlib.h>

/*
 * Animal Crossing: New Leaf - Welcome amiibo (EUR, 0004000000198F00) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * NintendoWare's demo framework. The main thread's loop 0x0054C474 calls the application's frame (vt+0x64,
 * 0x0054C060), under the lock [0x00974324]: the step's logic (vt+0x6C, 0x005494F0), its draw into the bound list
 * (vt+0x68, 0x0024EC80), the list before waited for and cleared and the framebuffers' transfer added (vt+0x78,
 * 0x0024EA3C); then, unlocked, the present (vt+0x7C, 0x0024EBD4 -> 0x0054C2C0: the refreshes counted since the last
 * present waited up to [this+0x70], then nngxSwapBuffers 0x007AFEB4(0x402)); locked again, the list drawn run
 * (nngxRunCmdlist 0x007AFC58), the two lists [this+0x128 + i*4] exchanged ([this+0x148]) and the display ring turned
 * ([this+0x124], mod 3).
 * Here the game keeps its steps ([this+0x70] refreshes each) and draws each step K times: at the frame's draw, the
 * step's images but its last are the draw, the list's end, the present (its refresh not waited) and the run again, as
 * the frame does them; the last is the frame's own. What moves is placed between the two steps as the game sends it
 * (the second half of this file); the host blends the vertex arrays the step writes, alone (native 51, 12).
 *
 * ACWA_NOREDRAW=1 runs the original draw (a test: the game as it is).
 *
 * Each image waits for its list's end after its run (nngxWaitCmdlistDone, the game's own, 0x007B08B0): the game sends
 * a list's requests one at a time, the first from the run, the others from its GPU interrupt thread as each ends. Not
 * waited, the last ones of the step's image before its own reached the GPU during the next step's logic, the host
 * between two steps: drawn at the step's place, unplaced, and that step's first image without its top screen (walking,
 * an image 5 px ahead then back; saccades.py "+7 -5", traced 2026-12-13). The console's GPU ends them within the image.
 */

#define ACWA_FRAME_DRAW 0x0054C0A4u /* the frame's return from its draw (vt+0x68) */
#define ACWA_PRESENT 0x0024EBE0u    /* vt+0x7C's return from the present 0x0054C2C0 */
#define ACWA_FRAME_RUN 0x0054C128u  /* the frame's return from nngxRunCmdlist */
#define ACWA_LOCK 0x00974324u       /* the frame's lock object's pointer */
#define ACWA_WAIT_LIST 0x007B08B0u  /* nngxWaitCmdlistDone: the bound list run to its end */

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_engine; /* the engine mode on at the last step */
static uint32_t g_step;   /* counts the steps */
static uint32_t g_last;   /* the step's last image: the frame's own, until its run */

static inline int acwa_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x0024EC84u;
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

static inline int acwa_call1(Context *ctx, uint32_t entry, uint32_t a0) {
    ctx->r[0] = a0;
    return acwa_call(ctx, entry);
}

/* an image between two steps: the frame but its logic (0x0054C094 to 0x0054C13C), under the frame's lock */
static int acwa_image(Context *ctx, uint32_t app) {
    const uint32_t vt = mem_read32(ctx, app), lock = mem_read32(ctx, ACWA_LOCK);
    int ok = acwa_call1(ctx, mem_read32(ctx, vt + 0x68u), app);
    if (ok) ok = acwa_call1(ctx, mem_read32(ctx, vt + 0x78u), app);
    if (ok) ok = acwa_call1(ctx, 0x00131B00u, lock);
    if (ok) mem_write8(ctx, app + 0x158u, 0u), ok = acwa_call1(ctx, mem_read32(ctx, vt + 0x7Cu), app);
    if (ok) mem_write8(ctx, app + 0x158u, 1u), ok = acwa_call1(ctx, 0x00131A90u, lock);
    if (!ok) return 0;
    uint32_t i = mem_read32(ctx, app + 0x148u);
    ok = acwa_call1(ctx, 0x00121164u, mem_read32(ctx, app + 0x128u + i * 4u));
    if (ok) ok = acwa_call(ctx, 0x007AFC58u);
    if (ok) ok = acwa_call(ctx, ACWA_WAIT_LIST);
    if (!ok) return 0;
    i = 1u - i;
    mem_write32(ctx, app + 0x148u, i);
    ok = acwa_call1(ctx, 0x00121164u, mem_read32(ctx, app + 0x128u + i * 4u));
    mem_write32(ctx, app + 0x124u, (mem_read32(ctx, app + 0x124u) + 1u) % 3u);
    return ok;
}

/* The layouts put on the screens' lists (r0 the lists, r1 the layout, r2 which screen) by the step's logic: the fades, the
 * loading icon. A draw empties the lists: they are put back for each image after the step's first (only one image in five
 * was darkened by a fade). */
static uint32_t g_laid[16][3], g_nlaid;
RECOMP_OVERRIDE(0x00568EC4) {
    if (g_engine && !g_in && !g_last && g_nlaid < 16u) {
        for (uint32_t k = 0; k < 3u; ++k) g_laid[g_nlaid][k] = ctx->r[k];
        ++g_nlaid;
    }
    CALL(RECOMP_ORIGINAL(0x00568EC4));
}
static int acwa_lay_again(Context *ctx) {
    for (uint32_t i = 0; i < g_nlaid; ++i) {
        for (uint32_t k = 0; k < 3u; ++k) ctx->r[k] = g_laid[i][k];
        if (!acwa_call(ctx, 0x00568EC4u)) return 0;
    }
    return 1;
}

/* the frame's draw (vt+0x68, r0 = the application) */
RECOMP_OVERRIDE(0x0024EC80) {
    const uint32_t lr = ctx->r[14], app = ctx->r[0];
    if (g_in || lr != ACWA_FRAME_DRAW) {
        CALL(RECOMP_ORIGINAL(0x0024EC80));
        return;
    }
    if (!g_bypass) g_bypass = getenv("ACWA_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x0024EC80u, 0xF0u);
    g_engine = ctx->r[12] && g_bypass != 2u && ctx->r[0];
    const uint32_t refreshes = mem_read32(ctx, app + 0x70u);
    if (!g_engine || refreshes < 1u || refreshes > 3u) {
        g_nlaid = 0u;
        ctx->r[0] = app, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x0024EC80));
        return;
    }
    ctx->r[0] = refreshes;
    ctx->r[12] = 81u;
    SVC(0x0024EC80u, 0xF0u);
    ctx->r[0] = 12u;
    ctx->r[12] = 51u;
    SVC(0x0024EC80u, 0xF0u);
    ++g_step;
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0024EC80u, 0xF0u);
        const uint32_t last = ctx->r[1];
        g_in = 1u;
        const int laid = !sub || acwa_lay_again(ctx);
        g_in = 0u;
        if (!laid) return;
        if (last) { /* the frame's own, handed to the host after its run */
            g_nlaid = 0u;
            g_last = 1u;
            ctx->r[0] = app, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x0024EC80));
            return;
        }
        g_in = 1u;
        const int ok = acwa_image(ctx, app);
        if (ok) {
            ctx->r[0] = 5u;
            ctx->r[12] = 54u;
            SVC(0x0024EC80u, 0xF0u);
        }
        g_in = 0u;
        ctx->r[12] = 53u;
        SVC(0x0024EC80u, 0xF0u);
        if (!ok) return;

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x0024EC80u, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x0024EC80u, 0x0Au);
        }
    }
}

/* the present: an image between two steps swaps the buffers without waiting for the refresh; the step's last tells the
 * host it waits for its step's end (native 74) */
RECOMP_OVERRIDE(0x0054C2C0) {
    if (ctx->r[14] == ACWA_PRESENT) {
        if (g_in) {
            const uint32_t app = ctx->r[0], back = ctx->r[14], lock = mem_read32(ctx, ACWA_LOCK);
            if ((int32_t)mem_read32(ctx, app + 0x14Cu) > 0) {
                acwa_call1(ctx, 0x00131A90u, lock);
                acwa_call1(ctx, 0x007AFEB4u, 0x402u);
                acwa_call1(ctx, 0x00131B00u, lock);
            }
            RETURN_TO(back);
            return;
        }
        if (g_engine) {
            const uint32_t a0 = ctx->r[0];
            ctx->r[0] = 0u, ctx->r[1] = 1u;
            ctx->r[12] = 74u;
            SVC(0x0054C2C0u, 0xF0u);
            ctx->r[0] = a0;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0054C2C0));
}

/* nngxRunCmdlist at the frame's end: the step's last image handed to the host after it */
RECOMP_OVERRIDE(0x007AFC58) {
    if (!g_last || g_in || ctx->r[14] != ACWA_FRAME_RUN) {
        CALL(RECOMP_ORIGINAL(0x007AFC58));
        return;
    }
    g_last = 0u;
    CALL(RECOMP_ORIGINAL(0x007AFC58));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    if (!acwa_call(ctx, ACWA_WAIT_LIST)) return;
    ctx->r[0] = 5u;
    ctx->r[12] = 54u;
    SVC(0x007AFC58u, 0xF0u);
    ctx->r[12] = 53u;
    SVC(0x007AFC58u, 0xF0u);
    RETURN_TO(back);
}

/* What moves is placed as the game sends it, followed by where the game reads it, or by the object it is of when it is
 * read from a copy on the stack: nothing is found again by its rank in the list. The host blends the vertex arrays the
 * step writes, alone (native 51, 12). */
static inline int acwa_drawing(void) { return g_in || g_last; }
enum { ACWA_SCROLLS = 0u, ACWA_COLOURS = 1u, ACWA_FLOATS = 2u, ACWA_CAMERA = 0x0094DDD8u };
static inline uint32_t acwa_name(uint32_t object, uint32_t part) { return ((object * 0x9E3779B1u) ^ (part * 0x85EBCA77u)) | 1u; }

/* values read where they are, placed until acwa_put_back() */
static void acwa_place(Context *ctx, uint32_t at, uint32_t words, uint32_t kind, uint32_t name) {
    uint32_t keep[4];
    for (uint32_t w = 0; w < 4u; ++w) keep[w] = ctx->r[w];
    ctx->r[0] = at, ctx->r[1] = words, ctx->r[2] = kind | (name ? 0x100u : 0u), ctx->r[3] = name;
    ctx->r[12] = 82u;
    ctx->host->svc(ctx, 0xF0u);
    for (uint32_t w = 0; w < 4u; ++w) ctx->r[w] = keep[w];
}
static void acwa_put_back(Context *ctx) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    ctx->r[12] = 69u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1;
}
/* the game's code at entry run with what was placed, then back to its caller */
static void acwa_placed_call(Context *ctx, uint32_t entry, uint32_t placed) {
    const uint32_t back = ctx->r[14];
    const int done = acwa_call(ctx, entry);
    while (placed--) acwa_put_back(ctx);
    if (done) ctx->r[14] = back, ctx->r[15] = back & ~1u, ctx->thumb = back & 1u;
}
/* the name of a matrix or a vector read from the stack, by its sender: 0: read where the object keeps it */
static uint32_t acwa_stack_name(Context *ctx) {
    if (ctx->r[1] - (ctx->r[13] - 0x20000u) >= 0x40000u) return 0u;
    switch (ctx->r[14]) {
    case 0x0028E6A4u: return acwa_name(ctx->r[4], 1u); /* the acres' plants: r4 the plant */
    case 0x002622DCu: return acwa_name(ctx->r[5], 2u); /* r5 the object drawn */
    }
    return acwa_name(ctx->r[14], 3u); /* one a screen (the camera's, the fog's) */
}
static int acwa_rows(Context *ctx, uint32_t native) {
    /* 0x0028F800 writes into an object's own piece of list, kept for the next steps: not an image's */
    if (!acwa_drawing() || ctx->r[14] == 0x0028F8A0u) return 0;
    const uint32_t name = acwa_stack_name(ctx), r3 = ctx->r[3];
    ctx->r[3] = name;
    ctx->r[12] = name && native == 71u ? 77u : native;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[3] = r3;
    return ctx->r[12] != 0u;
}
/* n words sent from the stack or an object (r1, advanced past them): rows of 4, w first; placed if words is not 0 */
static void acwa_send(Context *ctx, uint32_t to, uint32_t n, uint32_t kind, uint32_t name) {
    const uint32_t from = ctx->r[1];
    acwa_place(ctx, from, n, kind, name);
    for (uint32_t w = 0; w < n; ++w) mem_write32(ctx, to + (w & ~3u) * 4u + (3u - (w & 3u)) * 4u, mem_read32(ctx, from + w * 4u));
    acwa_put_back(ctx);
    ctx->r[1] = from + n * 4u;
}
/* a texture going round by more than an eighth of it a step (the host's limit for a scroll, native 82), as fast as the step
 * before: the landscape at the train's windows. A picture changed for the next one jumps once, then stays. */
static int acwa_fast_scroll(Context *ctx, uint32_t name) {
    static struct { uint32_t name, step; float at[2], by[2]; int fast; } seen[1024];
    const uint32_t h = (name >> 8) & 1023u;
    if (seen[h].name == name && seen[h].step == g_step) return seen[h].fast;
    const int followed = seen[h].name == name && seen[h].step + 1u == g_step;
    int fast = followed, big = 0;
    for (uint32_t k = 0; k < 2u; ++k) {
        const union { uint32_t u; float f; } at = {mem_read32(ctx, ctx->r[1] + 12u + k * 16u)};
        const float by = followed ? at.f - seen[h].at[k] : 0.0f;
        fast &= fabsf(by - seen[h].by[k]) <= 0.1f * fabsf(by) + 1e-4f, big |= fabsf(by) > 0.125f;
        seen[h].at[k] = at.f, seen[h].by[k] = by;
    }
    seen[h].name = name, seen[h].step = g_step;
    return seen[h].fast = fast && big;
}
/* a material's texture coordinates, sent by 0x004B0084 (r6 the material, r5 which of the three) from the stack: a scroll
 * (the mapping 0, by the texture's own coordinates) goes round its texture, the others follow the camera */
static int acwa_texture(Context *ctx, uint32_t n) {
    const uint32_t lr = ctx->r[14], to = ctx->r[0], header = ctx->r[2];
    if (!acwa_drawing() || (lr != 0x004B0640u && lr != 0x004B0620u)) return 0;
    const uint32_t m = ctx->r[6] + 0x16Cu + ctx->r[5] * 0x58u, name = acwa_name(m, 4u);
    const uint32_t kind = mem_read8(ctx, m + 4u) || acwa_fast_scroll(ctx, name) ? ACWA_FLOATS : ACWA_SCROLLS;
    if (n == 8u) { /* its header written by the caller */
        acwa_send(ctx, to, 8u, kind, name);
        return 1;
    }
    const uint32_t from = ctx->r[1];
    acwa_place(ctx, from, 12u, kind, name);
    for (uint32_t w = 0; w < 12u; ++w) { /* the first number, the header, the others */
        const uint32_t at = (w & ~3u) + 3u - (w & 3u);
        mem_write32(ctx, to + (at ? at + 1u : 0u) * 4u, mem_read32(ctx, from + w * 4u));
    }
    mem_write32(ctx, to + 4u, header);
    acwa_put_back(ctx);
    ctx->r[1] = from + 48u;
    return 1;
}

/* nw::gfx's writers (r0: where in the list, r1: the matrix, advanced past it, r2: the command's header) */
RECOMP_OVERRIDE(0x00148918) { /* 3x4 */
    if (acwa_rows(ctx, 71u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00148918));
}
RECOMP_OVERRIDE(0x0014DD20) { /* 3x4 */
    if (acwa_texture(ctx, 12u) || acwa_rows(ctx, 71u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0014DD20));
}
RECOMP_OVERRIDE(0x0014DCE8) { /* 3x4, a bone of a palette after its first: no header */
    if (acwa_rows(ctx, 27u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0014DCE8));
}
RECOMP_OVERRIDE(0x00148954) { /* 4x4 */
    if (acwa_rows(ctx, 22u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00148954));
}
RECOMP_OVERRIDE(0x0014DDA4) { /* 4x4 */
    if (acwa_rows(ctx, 22u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0014DDA4));
}
RECOMP_OVERRIDE(0x0014DC94) { /* two vec4, no header */
    if (acwa_texture(ctx, 8u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0014DC94));
}
RECOMP_OVERRIDE(0x0014DC60) { /* a vec4, no header: a material's colours, the fog's */
    if (acwa_drawing()) {
        acwa_send(ctx, ctx->r[0], 4u, ACWA_FLOATS, acwa_stack_name(ctx));
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0014DC60));
}

/* the lights' colours (r0 the lights: +0 the ambient one, +0x24 the others, +0xA4 how many) times the material's (r2) */
RECOMP_OVERRIDE(0x004AF6FC) {
    if (!acwa_drawing() || ctx->r[14] == 0x0024EC84u) {
        CALL(RECOMP_ORIGINAL(0x004AF6FC));
        return;
    }
    const uint32_t lights = ctx->r[0], ambient = mem_read32(ctx, lights), n = mem_read32(ctx, lights + 0xA4u);
    uint32_t placed = 1u;
    acwa_place(ctx, ctx->r[2] + 0xB0u, 5u, ACWA_COLOURS, 0u);
    if (ambient) acwa_place(ctx, mem_read32(ctx, ambient + 8u) + 0xC8u, 1u, ACWA_COLOURS, 0u), ++placed;
    for (uint32_t i = 0; i < n && i < 8u; ++i, ++placed)
        acwa_place(ctx, mem_read32(ctx, mem_read32(ctx, mem_read32(ctx, lights + 0x24u) + i * 4u) + 8u) + 0xFCu, 4u, ACWA_COLOURS, 0u);
    acwa_placed_call(ctx, 0x004AF6FCu, placed);
}
/* a light's place or direction (r1: three floats, from the stack; r4 the light) */
RECOMP_OVERRIDE(0x00498364) {
    if (!acwa_drawing() || ctx->r[14] == 0x0024EC84u) {
        CALL(RECOMP_ORIGINAL(0x00498364));
        return;
    }
    acwa_place(ctx, ctx->r[1], 3u, ACWA_FLOATS, acwa_name(ctx->r[4], 5u));
    acwa_placed_call(ctx, 0x00498364u, 1u);
}

static inline int acwa_is_colour(uint32_t reg) { /* a combiner's constant colour, their buffer's, the blending's */
    return reg == 0xC3u || reg == 0xCBu || reg == 0xD3u || reg == 0xDBu || reg == 0xF3u || reg == 0xFBu || reg == 0xFDu || reg == 0x103u;
}
/* the colours of the combiners in a piece of list the material keeps ready */
static uint32_t acwa_combiners(Context *ctx, uint32_t at, uint32_t bytes) {
    uint32_t placed = 0u;
    for (uint32_t i = 0; i + 8u <= bytes && placed < 64u;) {
        const uint32_t header = mem_read32(ctx, at + i + 4u), reg = header & 0xFFFFu, extra = header >> 20 & 0xFFu;
        if (reg >= 0x300u) break;
        for (uint32_t k = 0; k <= extra; ++k) {
            if (acwa_is_colour(header >> 31 ? reg + k : reg))
                acwa_place(ctx, at + i + (k ? 4u + k * 4u : 0u), 1u, ACWA_COLOURS, 0u), ++placed;
        }
        i += (2u + extra + (extra & 1u)) * 4u;
    }
    return placed;
}
/* a material's combiners (r1 the material, its piece at +0x7C, its size at +0x80) */
RECOMP_OVERRIDE(0x00495F88) {
    if (!acwa_drawing() || ctx->r[14] == 0x0024EC84u) {
        CALL(RECOMP_ORIGINAL(0x00495F88));
        return;
    }
    acwa_placed_call(ctx, 0x00495F88u, acwa_combiners(ctx, mem_read32(ctx, ctx->r[1] + 0x7Cu), mem_read32(ctx, ctx->r[1] + 0x80u)));
}
/* An effect's particles, 24 to 36 words each from its place and its size on: which of the step before's each one is, by
 * where it is. New ones come in at the head and push the others along (the footprints in the snow: by their rank, each
 * went to the next one's place). */
typedef struct { uint32_t effect, words, id; float at[5]; } AcwaParticle;
static AcwaParticle g_particles[2][512];
static uint32_t g_nparticles[2], g_particle_id;
static float acwa_apart(const AcwaParticle *a, const AcwaParticle *b) {
    float d = 0.0f;
    for (uint32_t k = 0; k < 5u; ++k) d += fabsf(a->at[k] - b->at[k]);
    return a->effect == b->effect && a->words == b->words ? d : INFINITY;
}
static void acwa_same_particles(uint32_t first) {
    const uint32_t s = g_step & 1u, n = g_nparticles[s], nb = g_nparticles[s ^ 1u];
    AcwaParticle *now = g_particles[s], *before = g_particles[s ^ 1u];
    uint8_t taken[512] = {0};
    for (int more = 1; more;) { /* the nearest of each other, until none is left */
        more = 0;
        for (uint32_t k = first; k < n; ++k) {
            uint32_t b = nb;
            float least = 24.0f; /* farther in a step: another one */
            for (uint32_t o = 0; !now[k].id && o < nb; ++o) {
                const float d = taken[o] ? INFINITY : acwa_apart(&now[k], &before[o]);
                if (d < least) least = d, b = o;
            }
            if (b == nb) continue;
            uint32_t o = first;
            while (o < n && (now[o].id || !(acwa_apart(&now[o], &before[b]) < least))) ++o;
            if (o == n) now[k].id = before[b].id, taken[b] = 1u, more = 1;
        }
    }
    for (uint32_t k = first; k < n; ++k) if (!now[k].id) now[k].id = ++g_particle_id;
}
static uint32_t acwa_particles(Context *ctx, uint32_t effect) {
    const uint32_t at = mem_read32(ctx, effect + 0x30u), bytes = mem_read32(ctx, effect + 0x28u) * 4u, s = g_step & 1u;
    static uint32_t step, where[512];
    if (step != g_step) step = g_step, g_nparticles[s] = 0u;
    AcwaParticle *now = g_particles[s];
    uint32_t first = 0u, n = 0u;
    while (first < g_nparticles[s] && now[first].effect != effect) ++first;
    const int known = first < g_nparticles[s]; /* the step's images draw the same ones */
    for (uint32_t i = 0; i + 8u <= bytes && first + n < 512u;) {
        const uint32_t header = mem_read32(ctx, at + i + 4u), reg = header & 0xFFFFu, extra = header >> 20 & 0xFFu;
        if (reg >= 0x300u) break;
        if (reg == 0x2C1u && extra >= 23u && extra <= 35u) {
            where[n] = at + i;
            if (!known) {
                AcwaParticle *p = &now[first + n];
                p->effect = effect, p->words = extra + 1u, p->id = 0u;
                for (uint32_t k = 0; k < 5u; ++k) {
                    const union { uint32_t u; float f; } v = {mem_read32(ctx, at + i + 8u + k * 4u)};
                    p->at[k] = v.f;
                }
            }
            ++n;
        }
        i += (2u + extra + (extra & 1u)) * 4u;
    }
    if (!known && n) g_nparticles[s] = first + n, acwa_same_particles(first);
    for (uint32_t k = 0; k < n; ++k) acwa_place(ctx, where[k], now[first + k].words + 1u, ACWA_FLOATS, acwa_name(now[first + k].id, 6u));
    return n;
}
/* an effect (r0: its piece of list at +0x30, its words at +0x28), drawn through the camera's view, copied on the stack */
RECOMP_OVERRIDE(0x0032E478) {
    if (!acwa_drawing() || ctx->r[14] == 0x0024EC84u || (int32_t)mem_read32(ctx, ctx->r[0] + 0x28u) <= 0) {
        CALL(RECOMP_ORIGINAL(0x0032E478));
        return;
    }
    const uint32_t effect = ctx->r[0], scene = mem_read32(ctx, ACWA_CAMERA), camera = scene ? mem_read32(ctx, scene + 0x18u) : 0u;
    uint32_t placed = acwa_particles(ctx, effect);
    if (camera) {
        ctx->r[0] = 0x5Au, ctx->r[1] = 3u, ctx->r[2] = camera + 0x148u, ctx->r[3] = ctx->r[14], ctx->r[12] = 68u;
        ctx->host->svc(ctx, 0xF0u);
        ctx->r[0] = effect, ++placed;
    }
    acwa_placed_call(ctx, 0x0032E478u, placed);
}

/* The 2D: each layout's list, written by the step and kept (nngxUseSavedCmdlist: r0 the list, r1 where in it, r2 its
 * bytes), drawn by 0x00567F14 (r4 the layout, + 0x100). Its colours and its uniforms are placed there (c32 the panes'
 * matrices and colours, c35 and c6 colours, c64 the backgrounds' scrolls). Which command of the step before's each one
 * is: the same from the list's start up to the first that draws something else, and from its end back (a text grows by
 * a letter a step, in the middle of its window's panes). */
enum { ACWA_LAYOUTS = 24, ACWA_WORDS = 8192, ACWA_COMMANDS = 1536 };
typedef struct {
    uint32_t layout, step, words, commands, word[ACWA_WORDS], at[ACWA_COMMANDS + 1], id[ACWA_COMMANDS], uniform[ACWA_COMMANDS];
} AcwaLayout;
static AcwaLayout g_layouts[ACWA_LAYOUTS], g_before;
static uint32_t g_command_id;

static int acwa_moves(uint32_t header, uint32_t uniform) { /* a command that sends what is placed below */
    const uint32_t reg = header & 0xFFFFu, c = uniform & 0xFFu;
    return (reg == 0x2C0u ? header >> 20 & 0xFFu : reg == 0x2C1u) && uniform >> 31 && (c == 0x20u || c == 0x23u || c == 0x06u || c == 0x40u);
}
static int acwa_same_command(const AcwaLayout *a, uint32_t i, const AcwaLayout *b, uint32_t k) {
    const uint32_t *was = a->word + a->at[i], *now = b->word + b->at[k], n = b->at[k + 1u] - b->at[k], header = now[1], c = b->uniform[k] & 0xFFu;
    if (a->at[i + 1u] - a->at[i] != n || was[1] != header || a->uniform[i] != b->uniform[k]) return 0;
    const int moves = acwa_moves(header, b->uniform[k]);
    for (uint32_t w = 0; w < n; ++w) {
        if (was[w] == now[w] || acwa_is_colour((header & 0xFFFFu) + (header >> 31 && w ? w - 1u : 0u))) continue;
        const union { uint32_t u; float f; } x = {was[w]}, y = {now[w]};
        if (!moves || (c != 0x20u && !(fabsf(y.f - x.f) <= (c == 0x40u ? 0.125f : 0.5f)))) return 0;
    }
    return 1;
}
static uint32_t acwa_layout(Context *ctx, uint32_t layout, uint32_t from, uint32_t bytes) {
    AcwaLayout *l = g_layouts;
    while (l < g_layouts + ACWA_LAYOUTS && l->layout && l->layout != layout && l->step + 2u > g_step) ++l;
    if (l == g_layouts + ACWA_LAYOUTS || bytes > ACWA_WORDS * 4u) return 0u;
    if (l->layout != layout || l->step != g_step) { /* the step's first image: the next ones draw the same list */
        g_before.commands = 0u;
        if (l->layout == layout && l->step + 1u == g_step) g_before = *l;
        l->layout = layout, l->step = g_step, l->words = bytes / 4u, l->commands = 0u;
        for (uint32_t w = 0; w < l->words; ++w) l->word[w] = mem_read32(ctx, from + w * 4u);
        uint32_t i = 0u, uniform = 0u;
        while (i + 2u <= l->words && l->commands < ACWA_COMMANDS) {
            const uint32_t header = l->word[i + 1u], extra = header >> 20 & 0xFFu;
            if ((header & 0xFFFFu) >= 0x300u || i + extra + 2u > l->words) break;
            if ((header & 0xFFFFu) == 0x2C0u) uniform = l->word[i];
            l->at[l->commands] = i, l->uniform[l->commands] = uniform, l->id[l->commands++] = 0u;
            i += 2u + extra + (extra & 1u);
        }
        l->at[l->commands] = i < l->words ? i : l->words;
        const uint32_t n = l->commands, nb = g_before.commands, least = n < nb ? n : nb;
        uint32_t k = 0u;
        while (k < least && acwa_same_command(&g_before, k, l, k)) l->id[k] = g_before.id[k], ++k;
        for (uint32_t e = 1u; e <= least - k && acwa_same_command(&g_before, nb - e, l, n - e); ++e) l->id[n - e] = g_before.id[nb - e];
        for (; k < n; ++k) if (!l->id[k]) l->id[k] = ++g_command_id;
    }
    uint32_t placed = 0u;
    for (uint32_t k = 0; k < l->commands && placed < 512u; ++k) {
        const uint32_t i = l->at[k], header = l->word[i + 1u], reg = header & 0xFFFFu, extra = header >> 20 & 0xFFu;
        if (acwa_moves(header, l->uniform[k])) {
            for (uint32_t w = reg == 0x2C0u ? 2u : 0u; w < extra + 2u; w += 56u, ++placed)
                acwa_place(ctx, from + (i + w) * 4u, extra + 2u - w < 56u ? extra + 2u - w : 56u, (l->uniform[k] & 0xFFu) == 0x40u ? ACWA_SCROLLS : ACWA_FLOATS, acwa_name(l->id[k], 16u + w));
        } else {
            for (uint32_t w = 0; w <= extra; ++w)
                if (acwa_is_colour(header >> 31 ? reg + w : reg)) acwa_place(ctx, from + (i + (w ? w + 1u : 0u)) * 4u, 1u, ACWA_COLOURS, acwa_name(l->id[k], 16u + w)), ++placed;
        }
    }
    return placed;
}
RECOMP_OVERRIDE(0x007B01A0) {
    uint32_t list = 0u;
    if (acwa_drawing() && ctx->r[14] == 0x00568020u)
        for (list = mem_read32(ctx, 0x00ADE8DCu + (ctx->r[0] & 31u) * 4u); list && mem_read32(ctx, list) != ctx->r[0];) list = mem_read32(ctx, list + 0x40u);
    if (!list) {
        CALL(RECOMP_ORIGINAL(0x007B01A0));
        return;
    }
    acwa_placed_call(ctx, 0x007B01A0u, acwa_layout(ctx, ctx->r[4], mem_read32(ctx, list + 4u) + ctx->r[1], ctx->r[2]));
}
