#include "overrides.h"
#include <math.h>
#include <stdlib.h>

/*
 * Pokemon Mystery Dungeon: Gates to Infinity (EUR, 00040000000BA900) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * The main loop f_00522138 (a task of the game's own scheduler, 0x001A09E4 yields to the others): the step's updates,
 * then the draw 0x004967B0(r0 = the graphics object [0x008F0670], r1 = 2D only) at 0x00522268, 0x0049B3C0 (the parts
 * drawn, then let go) at 0x00522274, then the present 0x00496850 at 0x005222B8: its device's vt+0x18 is
 * 0x004A7D78(r1 = the refresh wait 0x0044492C, r2 = wait or not): the last list waited for (0x00190FF8), at least
 * 17 ms since the last present (a spin on the tick, [0x008EC490+0x18]), the display buffers bound and swapped,
 * 2 refreshes waited while [0x008EC490+8] is set (30 steps a second) else 1, the list run (0x004B4C74), the next
 * list bound (0x004B5298).
 * Here the game keeps its steps and draws each K times: at the loop's draw, each image is the draw, 0x0049B3C0's draws
 * only (gti_parts) and the present with no wait (r1 = r2 = 0, the last present's tick put back as 0 then as it was,
 * the refresh count it keeps too); the step's last one lets go of what the step's images drew (the 2D queues, the
 * screens' flags; the loop's 0x0049B3C0: the requests, the sprites), and the loop's own present runs an empty list,
 * the game's pace kept. What moves is placed between the two steps as the game sends it
 * (the second half of this file); the host blends the vertex arrays the step writes, alone (native 51, 12).
 * The loop's present's empty list waited for before the step's images (gti_finish): each image's lists the same.
 * The step's last image made as the others: made by the loop's own draw it showed the step before's 2D (the text
 * one step behind the images before it).
 *
 * GTI_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define GTI_LOOP_DRAW 0x0052226Cu    /* the loop's return from its draw */
#define GTI_PACE 0x008EC490u         /* +8: 30 steps a second; +0x18: the last present's tick (8 bytes) */

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_drawing; /* the images' draws, the step's last one's too */
static uint32_t g_step;   /* counts the steps */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_said;   /* the refreshes the step's present waits */

static inline int gti_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x004967B4u;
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

/* the refreshes the present will wait (0x004A7D78): 1 with one list (0x0054932C), or with [0x008EC490+8] clear; else 2,
 * or 1 when more than one refresh went by since the last present (its count at dev+0x4C4) */
static uint32_t gti_refreshes(Context *ctx, uint32_t dev) {
    const uint32_t lists = mem_read32(ctx, mem_read32(ctx, mem_read32(ctx, dev + 0x4C0u) + 4u) + 0x18u);
    if (!lists || mem_read32(ctx, lists + 0xCu) - mem_read32(ctx, lists + 8u) <= 4u || !mem_read32(ctx, GTI_PACE + 8u)) return 1u;
    const uint32_t last = mem_read32(ctx, dev + 0x4C4u), r0 = ctx->r[0];
    ctx->r[0] = 0x402u;
    const uint32_t count = gti_call(ctx, 0x005ABD80u) ? ctx->r[0] : 0u;
    ctx->r[0] = r0;
    return last && count > last + 1u ? 1u : 2u;
}

/* the list the present ran, waited for now (0x00190FF8, which the next present calls first: then nothing to wait for),
 * so that the host reads it as this image's */
static int gti_finish(Context *ctx, uint32_t dev) {
    ctx->r[0] = mem_read32(ctx, dev + 0x4C0u);
    return gti_call(ctx, 0x00190FF8u);
}

/* the 2D queues an image before the step's last drew (0x0049EBD0): their counts, put back after its parts; g_mine: the
 * step's last image made here too, the loop's own draw skipped */
enum { GTI_QUEUES = 64 };
static uint32_t g_queue_at[GTI_QUEUES], g_queue_n[GTI_QUEUES], g_queues, g_mine;

/* 0x0049B3C0's draws (0x0049CA30, the parts sorted 0x004A89C0, each screen's 0x004A88C4), not what it lets go after
 * them: 0x004A32C8's count, the requests (0x004B52B8) and the sprites ([a0+0x48]'s pool, emptied by 0x0049B408). In an
 * image before the step's last (keep), the screens' flags and the 2D queues kept too: the next image draws them again */
static int gti_parts(Context *ctx, uint32_t a0, int keep) {
    g_queues = 0u;
    int ok = 1;
    ctx->r[0] = mem_read32(ctx, a0 + 0x3Cu);
    ok = gti_call(ctx, 0x0049CA30u);
    const uint32_t owner = mem_read32(ctx, a0 + 0x38u);
    ctx->r[0] = owner;
    ok = ok && gti_call(ctx, 0x004A89C0u);
    g_in = keep ? 1u : 0u;
    for (uint32_t screen = 0; ok && screen < 2u; ++screen) {
        ctx->r[0] = owner, ctx->r[1] = screen;
        ok = gti_call(ctx, 0x004A88C4u);
    }
    g_in = 1u;
    if (keep) for (uint32_t i = 0; i < g_queues; ++i) mem_write32(ctx, g_queue_at[i], g_queue_n[i]);
    g_queues = 0u;
    return ok;
}

/* an animation's frame moved on (0x0040CD4C, called by the draw: its frame +0x38 by its rate +0x40, the frame before
 * at +0x3C, +0x58 set): once a step on the console, the step's one draw. In an image before the step's last, each
 * controller's frame put back after it (g_frames): each image draws the frame the step's own image will show, which the
 * host places between the step before's and it; moved on once a step, as on the console (5 times: Pikachu's walk ran a
 * cycle each step, its shadow drawn by the step's own image only) */
enum { GTI_FRAMES = 512 };
static uint32_t g_frames_on, g_frames, g_frame_at[GTI_FRAMES], g_frame_v[GTI_FRAMES][2];
static uint8_t g_frame_flag[GTI_FRAMES];
RECOMP_OVERRIDE(0x0040CD4C) {
    if (g_frames_on && g_frames < GTI_FRAMES) {
        const uint32_t c = ctx->r[0];
        uint32_t i = 0;
        while (i < g_frames && g_frame_at[i] != c) ++i;
        if (i == g_frames) {
            g_frame_at[i] = c, g_frame_v[i][0] = mem_read32(ctx, c + 0x38u), g_frame_v[i][1] = mem_read32(ctx, c + 0x3Cu);
            g_frame_flag[i] = mem_read8(ctx, c + 0x58u);
            ++g_frames;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0040CD4C));
}
static void gti_frames_back(Context *ctx) {
    for (uint32_t i = 0; i < g_frames; ++i) {
        mem_write32(ctx, g_frame_at[i] + 0x38u, g_frame_v[i][0]), mem_write32(ctx, g_frame_at[i] + 0x3Cu, g_frame_v[i][1]);
        mem_write8(ctx, g_frame_at[i] + 0x58u, g_frame_flag[i]);
    }
    g_frames = 0u;
}

/* the draw (r0 = the graphics object, r1 = 2D only) */
RECOMP_OVERRIDE(0x004967B0) {
    const uint32_t lr = ctx->r[14], a0 = ctx->r[0], a1 = ctx->r[1], loop = ctx->r[4];
    if (g_in || lr != GTI_LOOP_DRAW) {
        CALL(RECOMP_ORIGINAL(0x004967B0));
        return;
    }
    if (!g_bypass) g_bypass = getenv("GTI_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x004967B0u, 0xF0u);
    const uint32_t dev = mem_read32(ctx, a0 + 0x28u);
    if (!ctx->r[12] || g_bypass == 2u || !ctx->r[0] || !dev) {
        ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x004967B0));
        return;
    }
    /* the loop's present's empty list (the step before's end) run before this step's images: left to run in the
     * first image, it put the host's count of that image's lists one ahead of the others', the matrices it blends
     * paired with the step before's wrong ones, the camera left at the step's end (the picture went back after it) */
    if (!gti_finish(ctx, dev)) return;
    g_said = gti_refreshes(ctx, dev);
    /* the step's length told the host once for all (changed each step, its places start again): 2 refreshes at 30
     * steps a second, else 1 */
    ctx->r[0] = mem_read32(ctx, GTI_PACE + 8u) ? 2u : 1u;
    ctx->r[12] = 81u;
    SVC(0x004967B0u, 0xF0u);
    ctx->r[0] = 12u;
    ctx->r[12] = 51u;
    SVC(0x004967B0u, 0xF0u);
    ++g_step;
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x004967B0u, 0xF0u);
        const uint32_t last = ctx->r[1] ? 1u : 0u;
        const uint32_t tick_lo = mem_read32(ctx, GTI_PACE + 0x18u), tick_hi = mem_read32(ctx, GTI_PACE + 0x1Cu);
        const uint32_t seen = mem_read32(ctx, dev + 0x4C4u), waits = mem_read32(ctx, dev + 0x4C8u);
        g_in = 1u;
        ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[4] = loop;
        g_frames_on = !last, g_frames = 0u, g_drawing = 1u;
        int ok = gti_call(ctx, 0x004967B0u) && gti_parts(ctx, a0, !last);
        g_frames_on = 0u, g_drawing = 0u;
        gti_frames_back(ctx);
        if (ok) {
            mem_write32(ctx, GTI_PACE + 0x18u, 0u), mem_write32(ctx, GTI_PACE + 0x1Cu, 0u); /* no 17 ms spin */
            ctx->r[0] = a0, ctx->r[1] = 0u, ctx->r[2] = 0u; /* no refresh waited */
            ok = gti_call(ctx, 0x00496850u) && gti_finish(ctx, dev);
        }
        if (ok && last) { /* the step's last image: shown at its step's end */
            ctx->r[0] = 0u, ctx->r[1] = g_said;
            ctx->r[12] = 74u;
            SVC(0x004967B0u, 0xF0u);
        }
        if (ok) {
            ctx->r[0] = 7u;
            ctx->r[12] = 54u;
            SVC(0x004967B0u, 0xF0u);
        }
        g_in = 0u;
        mem_write32(ctx, GTI_PACE + 0x18u, tick_lo), mem_write32(ctx, GTI_PACE + 0x1Cu, tick_hi);
        mem_write32(ctx, dev + 0x4C4u, seen), mem_write32(ctx, dev + 0x4C8u, waits);
        ctx->r[12] = 53u;
        SVC(0x004967B0u, 0xF0u);
        if (!ok) return;
        if (last) { /* the loop's own draw: none; 0x0049B3C0 only lets go, its present only paces (an empty list) */
            g_mine = 1u;
            RETURN_TO(lr);
            return;
        }

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x004967B0u, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x004967B0u, 0x0Au);
        }
    }
}

/* the loop's parts when its draw was this override's: only what 0x0049B3C0 lets go (0x004A32C8, the requests 0x004B52B8,
 * the sprites 0x0049B408) */
RECOMP_OVERRIDE(0x0049B3C0) {
    const uint32_t lr = ctx->r[14], a0 = ctx->r[0];
    if (!g_mine || lr != 0x00522278u) {
        CALL(RECOMP_ORIGINAL(0x0049B3C0));
        return;
    }
    ctx->r[0] = a0;
    if (!gti_call(ctx, 0x004A32C8u)) return;
    ctx->r[0] = mem_read32(ctx, a0 + 0xD0u);
    if (!gti_call(ctx, 0x004B52B8u)) return;
    const uint32_t pool = mem_read32(ctx, a0 + 0x48u); /* 0x0049B408, reached by falling through: each sprite reset */
    for (uint32_t i = 0; i < mem_read32(ctx, pool + 0x80Cu); ++i) {
        ctx->r[0] = mem_read32(ctx, pool + 0xCu + i * 4u), ctx->r[1] = 1u;
        if (!gti_call(ctx, 0x0049FA48u)) return;
    }
    mem_write32(ctx, pool + 0x80Cu, 0u);
    ctx->r[0] = pool;
    RETURN_TO(lr);
}

/* a screen's parts drawn (r0 the 2D/3D parts' owner, r1 the screen): each active one's vt+8 (its draw) then vt+0xC
 * (its 2D elements drawn), then the screen's flags cleared. In an image before the step's last, not the flags: the
 * step's own image draws the same parts again */
RECOMP_OVERRIDE(0x004A88C4) {
    if (!g_in) {
        CALL(RECOMP_ORIGINAL(0x004A88C4));
        return;
    }
    const uint32_t lr = ctx->r[14], owner = ctx->r[0], screen = ctx->r[1], head = owner + 0xCu;
    for (uint32_t node = mem_read32(ctx, owner + 0x10u); node != head && node; node = mem_read32(ctx, node + 4u)) {
        const uint32_t part = node - 4u;
        if (!mem_read8(ctx, node + 0x2Du) || mem_read8(ctx, part + 0x1Cu) != screen) continue;
        ctx->r[0] = part;
        if (!gti_call(ctx, mem_read32(ctx, mem_read32(ctx, part) + 8u))) return;
        ctx->r[0] = part;
        if (!gti_call(ctx, mem_read32(ctx, mem_read32(ctx, part) + 0xCu))) return;
    }
    RETURN_TO(lr);
}

/* a 2D queue's draw (0x0049EBD0, class 0x00830610): its requests (+0x90, their count at +0x10B0) drawn, then the count
 * set to 0. In an image before the step's last, its count kept (put back by gti_parts): the step's own image draws
 * them again */
RECOMP_OVERRIDE(0x0049EBD0) {
    if (g_in && g_queues < GTI_QUEUES) {
        g_queue_at[g_queues] = ctx->r[0] + 0x10B0u;
        g_queue_n[g_queues++] = mem_read32(ctx, ctx->r[0] + 0x10B0u);
    }
    CALL(RECOMP_ORIGINAL(0x0049EBD0));
}

/* the loop's present after this override's images: its list empty, it keeps the game's pace (the 17 ms spin, the
 * refreshes waited, the next list) */
RECOMP_OVERRIDE(0x00496850) {
    g_mine = 0u;
    CALL(RECOMP_ORIGINAL(0x00496850));
}

/* What moves is placed as the game sends it, followed by where the game reads it, or by the object it is of when it is
 * read from a copy on the stack: nothing is found again by its rank in the list. */
enum { GTI_SCROLLS = 0u, GTI_COLOURS = 1u, GTI_FLOATS = 2u };
static inline uint32_t gti_name(uint32_t object, uint32_t part) { return ((object * 0x9E3779B1u) ^ (part * 0x85EBCA77u)) | 1u; }
static void gti_place(Context *ctx, uint32_t at, uint32_t words, uint32_t kind, uint32_t name) {
    uint32_t keep[4];
    for (uint32_t w = 0; w < 4u; ++w) keep[w] = ctx->r[w];
    ctx->r[0] = at, ctx->r[1] = words, ctx->r[2] = kind | (name ? 0x100u : 0u), ctx->r[3] = name;
    ctx->r[12] = 82u;
    ctx->host->svc(ctx, 0xF0u);
    for (uint32_t w = 0; w < 4u; ++w) ctx->r[w] = keep[w];
}
static void gti_put_back(Context *ctx) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    ctx->r[12] = 69u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1;
}
/* a matrix or a vector read from the stack, by its sender: 0: read where the object keeps it */
static uint32_t gti_stack_name(Context *ctx) {
    if (ctx->r[1] - (ctx->r[13] - 0x20000u) >= 0x40000u) return 0u;
    return gti_name(ctx->r[14], 3u); /* one a screen: the 2D's projection, the fog's */
}
static int gti_rows(Context *ctx, uint32_t native) {
    if (!g_drawing || ctx->r[14] == 0x004A675Cu) return 0; /* a sprite's matrix: placed below, at 0x004A6BE0 */
    const uint32_t name = gti_stack_name(ctx), r3 = ctx->r[3];
    ctx->r[3] = name;
    ctx->r[12] = name && native == 21u ? 77u : native;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[3] = r3;
    return ctx->r[12] != 0u;
}
/* n rows of 4 floats (r1, advanced past them) sent w first (r0), with the command's header (r2) after the first number,
 * or without */
static void gti_send(Context *ctx, uint32_t n, int header, uint32_t kind, uint32_t name) {
    const uint32_t from = ctx->r[1], to = ctx->r[0];
    gti_place(ctx, from, n * 4u, kind, name);
    for (uint32_t w = 0; w < n * 4u; ++w) {
        const uint32_t at = (w & ~3u) + 3u - (w & 3u);
        mem_write32(ctx, to + (header && at ? at + 1u : at) * 4u, mem_read32(ctx, from + w * 4u));
    }
    if (header) mem_write32(ctx, to + 4u, ctx->r[2]);
    gti_put_back(ctx);
    ctx->r[1] = from + n * 16u;
}
/* a texture going round by more than an eighth of it a step (the host's limit for a scroll, native 82), as fast as the
 * step before; a picture changed for the next one jumps once, then stays */
static int gti_fast_scroll(Context *ctx, uint32_t name) {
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
/* a material's texture coordinates, sent by 0x004235C4 (r6 the material, r4 which of the three) from the stack: a scroll
 * (the mapping 0, by the texture's own coordinates) goes round its texture, the others follow the camera */
static int gti_texture(Context *ctx, uint32_t n, int header) {
    if (!g_drawing || (ctx->r[14] != 0x00423BD4u && ctx->r[14] != 0x00423BB4u)) return 0;
    const uint32_t m = ctx->r[6] + 0x16Cu + ctx->r[4] * 0x58u, name = gti_name(m, 4u);
    const uint32_t kind = mem_read8(ctx, m + 4u) || gti_fast_scroll(ctx, name) ? GTI_FLOATS : GTI_SCROLLS;
    gti_send(ctx, n, header, kind, name);
    return 1;
}
RECOMP_OVERRIDE(0x002134E4) { /* 3x4 */
    if (gti_rows(ctx, 21u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x002134E4));
}
RECOMP_OVERRIDE(0x0021362C) { /* 3x4 */
    if (gti_texture(ctx, 3u, 1) || gti_rows(ctx, 21u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0021362C));
}
RECOMP_OVERRIDE(0x002135F4) { /* 3x4, no header */
    if (gti_rows(ctx, 27u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x002135F4));
}
RECOMP_OVERRIDE(0x00213520) { /* 4x4 */
    if (gti_rows(ctx, 22u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00213520));
}
RECOMP_OVERRIDE(0x002136B0) { /* 4x4 */
    if (gti_rows(ctx, 22u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x002136B0));
}
RECOMP_OVERRIDE(0x0021356C) { /* a vec4, no header: a material's colours, the fog's */
    if (g_drawing) {
        gti_send(ctx, 1u, 0, GTI_FLOATS, gti_stack_name(ctx));
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0021356C));
}
RECOMP_OVERRIDE(0x002135A0) { /* two vec4, no header */
    if (gti_texture(ctx, 2u, 0)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x002135A0));
}
/* a sprite's world matrix (r1, the sprite's own) copied into the renderer (r0, + 0x54, sent by 0x004A675C for every
 * sprite, flag + 0x4D0): placed here, where it is the sprite's. Placed as sent, the shadows on the ground, drawn in
 * another order once two characters passed each other, went to each other's place. */
RECOMP_OVERRIDE(0x004A6BE0) {
    if (!g_drawing) {
        CALL(RECOMP_ORIGINAL(0x004A6BE0));
        return;
    }
    const uint32_t renderer = ctx->r[0], from = ctx->r[1];
    ctx->r[0] = 0x56u, ctx->r[1] = 4u, ctx->r[2] = from, ctx->r[3] = ctx->r[14], ctx->r[12] = 68u;
    ctx->host->svc(ctx, 0xF0u);
    for (uint32_t w = 0; w < 16u; ++w) mem_write32(ctx, renderer + 0x54u + w * 4u, mem_read32(ctx, from + w * 4u));
    gti_put_back(ctx);
    mem_write8(ctx, renderer + 0x4D0u, 1u);
    ctx->r[0] = renderer;
    RETURN_TO(ctx->r[14]);
}
