#include "overrides.h"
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
 * the game's pace kept. The host places the matrices and uniforms of each image's list between the two steps
 * (native 51, 9).
 * The loop's present's empty list waited for before the step's images (gti_finish): each image's lists the same.
 * The step's last image made as the others: made by the loop's own draw it showed the step before's 2D (the text
 * one step behind the images before it).
 *
 * GTI_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define GTI_LOOP_DRAW 0x0052226Cu    /* the loop's return from its draw */
#define GTI_PACE 0x008EC490u         /* +8: 30 steps a second; +0x18: the last present's tick (8 bytes) */

static uint32_t g_in;     /* an image made by this override */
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

/* the matrices the draw writes into the list are the game's own: the host places each image's list between the two
 * steps' (native 51, 9). Sent to the host as the draw went (natives 21, 22, 77), they were placed twice: the matrices
 * copied on the stack, named by their call and rank, paired with another object's (Pikachu standing up and its shadow
 * darkening in the images between two steps) */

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
    ctx->r[0] = 9u;
    ctx->r[12] = 51u;
    SVC(0x004967B0u, 0xF0u);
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
        g_frames_on = !last, g_frames = 0u;
        int ok = gti_call(ctx, 0x004967B0u) && gti_parts(ctx, a0, !last);
        g_frames_on = 0u;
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
