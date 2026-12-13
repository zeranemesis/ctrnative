#include "overrides.h"

/*
 * Yo-kai Watch (EUR, 0004000000167800) - the game draws every image itself (Super Mario 3D Land's way).
 *
 * Level-5's loop (f_00103C24, the application at 0x00601028, 30 steps a second: app+0x929 = 2 refreshes a step):
 *   0x001054E4(app)   the game's step (tail 0x001094C8: the time since the last step from the refreshes counted
 *                     at app+0x920/+0x924, then every task's update);
 *   0x00105638(app,3) the scene drawn into the current command list (tail 0x00109CD8 -> 0x0032F934(app, 3, ..));
 *   0x001058BC(app,3) 0x00331654: the renderer's vt+0x18 (0x001C9208(0x006097D8): the list run the step before
 *                     waited for and cleared, the current one marked ready), the refreshes waited, vt+0x1C
 *                     (0x0046EA50: the display buffers swapped, the picture of the list before shown);
 *   0x001057E8(app)   times;
 *   0x00104DC0(app,0) the step's refreshes waited (app+0x920 counted again), 0x00109D44: the current list run
 *                     (0x0032C598: renderer+0xA8 the list being made, +0xAC the one running, two at +0x98/+0xA0);
 *   0x00105A00(app)   times.
 * Here, at the draw (0x00105638 called from the loop), each image of the step is drawn by the game, its list run,
 * waited for, and its picture shown at once (the image just drawn, as Super Mario 3D Land); the game's own present
 * and run that follow in the loop are then left out for that step (nothing is left to show or run), the waits for
 * the refreshes and the times kept as they are.
 */

enum {
    YKW_APP = 0x00601028u, YKW_GFX = 0x006015F4u, YKW_RENDER = 0x006097D8u,
    YKW_SENTINEL = 0x0010563Cu, /* inside the draw step, never a function's start: a nested call's return */
    YKW_DRAW_LR = 0x00103D04u,  /* the loop's call of the draw step */
};

static uint32_t g_ykw_skip_present, g_ykw_skip_run;
uint32_t g_ykw_draw; /* the override's own draw is under way */
uint32_t g_ykw_image = 1u; /* the images drawn, counted */

/* a nested call of the game's code (`first`: an original to run in place of the function at `entry`) */
static int ykw_run(Context *ctx, uint32_t entry, Code first) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = YKW_SENTINEL;
    ctx->thumb = entry & 1u;
    ctx->r[15] = entry & (ctx->thumb ? ~1u : ~3u);
    for (;;) {
        ctx->exit = 0;
        if (first) first(ctx), first = 0;
        else recomp_call(ctx);
        if (ctx->exit == EXIT_BUDGET) {
            ctx->exit = 0;
            ctx->host->svc(ctx, 0xFFu);
            if (ctx->exit) return 0;
            gone = 1;
            continue;
        }
        if (ctx->r[15] == YKW_SENTINEL && !ctx->thumb) {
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

static int ykw_call(Context *ctx, uint32_t entry, uint32_t a0, uint32_t a1) {
    ctx->r[0] = a0, ctx->r[1] = a1;
    return ykw_run(ctx, entry, 0);
}

/* the draw step (r0 = app, r1 = the screens, 3) */
RECOMP_OVERRIDE(0x00105638) {
    const uint32_t app = ctx->r[0], mask = ctx->r[1], saved_lr = ctx->r[14];
    if (saved_lr != YKW_DRAW_LR) {
        CALL(RECOMP_ORIGINAL(0x00105638));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00105638u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (!enabled) {
        ctx->r[0] = app, ctx->r[1] = mask, ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00105638));
        return;
    }

    /* 11: drawn by the game, each matrix placed as sent, the lists' colours sent once a step (the fades) blended by the
     * host in each list run (frozen a step at a time with 2) */
    ctx->r[0] = 11u;
    ctx->r[12] = 51u;
    SVC(0x00105638u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x00105638u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        g_ykw_draw = 1u, ++g_ykw_image;
        ctx->r[0] = app, ctx->r[1] = mask;
        const int ok = ykw_run(ctx, 0x00105638u, RECOMP_ORIGINAL(0x00105638));
        g_ykw_draw = 0u;
        if (!ok) { ctx->r[12] = 53u; SVC(0x00105638u, 0xF0u); return; }

        /* ready, run, waited for, shown (the renderer's vt+0x18 before and after the run, then vt+0x1C) */
        if (!ykw_call(ctx, 0x001C9208u, YKW_RENDER, 0u)) return;
        g_ykw_skip_run = 0u;
        if (!ykw_call(ctx, 0x00109D44u, 0u, 0u)) return;
        if (!ykw_call(ctx, 0x001C9208u, YKW_RENDER, 0u)) return;
        g_ykw_skip_present = 0u;
        if (!ykw_call(ctx, 0x0046EA50u, YKW_GFX, mask)) return;
        ctx->r[12] = 53u; /* the image's end once its list ran: the host's list pass sees it inside the image */
        SVC(0x00105638u, 0xF0u);

        ctx->r[0] = 5u; /* 5: the image just shown, into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x00105638u, 0xF0u);

        if (!is_last) { /* no wait between images (the queue paces them): only, when late, straight to the last */
            ctx->r[12] = 63u;
            SVC(0x00105638u, 0xF0u);
            if (ctx->r[2] && sub + 1u < count - 1u) sub = count - 2u;
        }
    }
    g_ykw_skip_present = 1u, g_ykw_skip_run = 1u; /* the loop's own, this step: done here already */
    RETURN_TO(saved_lr);
}

/* the loop's run of the current list (from 0x00104DC0) */
RECOMP_OVERRIDE(0x00109D44) {
    if (g_ykw_skip_run) {
        g_ykw_skip_run = 0u;
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x00109D44));
}

/* A shader's uniforms set (r0 = the program, r1 = its slot, r2 = how many vec4, r3 = from where): every matrix the
 * game draws with goes through here, the camera's view (slot 2, from 0x0012F298) and the objects' and bones' palettes
 * (slot 8 and 0x18, through 0x002F8D1C). While the override draws, each 3x4 matrix of the block is written by the host
 * where the one read from that address is at the image's time (native 78: by the address it is read from, its rows
 * reversed as a list carries them, turned back here) into a copy below the stack, and the copy is set instead. */
/* One address can hold several matrices in an image (a scene's block used for one camera, then another): within an
 * image, the first content read from an address is followed by the address, each other one by a name of its own
 * (the address with its rank among them in the top bits), the same each step as the game draws in the same order. */
enum { YKW_SEEN = 8192, YKW_SEEN_KINDS = 4 };
static uint32_t g_ykw_seen_at[YKW_SEEN], g_ykw_seen_gen[YKW_SEEN], g_ykw_seen_sum[YKW_SEEN][YKW_SEEN_KINDS];
static uint8_t g_ykw_seen_n[YKW_SEEN];

static uint32_t ykw_name(Context *ctx, uint32_t src) {
    uint32_t sum = 0u;
    for (uint32_t w = 0; w < 12u; ++w) sum = sum * 31u + mem_read32(ctx, src + w * 4u);
    uint32_t h = (src >> 4) * 2654435761u >> 19; /* 13 bits */
    for (uint32_t probe = 0; probe < 64u; ++probe, h = (h + 1u) & (YKW_SEEN - 1u)) {
        if (g_ykw_seen_gen[h] != g_ykw_image) { /* a free slot: the address's first content this image */
            g_ykw_seen_gen[h] = g_ykw_image, g_ykw_seen_at[h] = src, g_ykw_seen_n[h] = 1u, g_ykw_seen_sum[h][0] = sum;
            return 0u;
        }
        if (g_ykw_seen_at[h] != src) continue;
        for (uint32_t k = 0; k < g_ykw_seen_n[h]; ++k)
            if (g_ykw_seen_sum[h][k] == sum) return k ? src | k << 30 : 0u;
        if (g_ykw_seen_n[h] == YKW_SEEN_KINDS) return 0xFFFFFFFFu; /* too many: not followed */
        g_ykw_seen_sum[h][g_ykw_seen_n[h]] = sum;
        return src | (uint32_t)g_ykw_seen_n[h]++ << 30;
    }
    return 0xFFFFFFFFu;
}

/* A matrix copied on the stack has no address of its own (the same place serves every object): it is named by the
 * call that sends it (its return address), its rank among that call's this image and its place in the block, the
 * same each step as the game draws in the same order (native 78's key). */
enum { YKW_CALLS = 1024 };
static uint32_t g_ykw_call_lr[YKW_CALLS], g_ykw_call_gen[YKW_CALLS], g_ykw_call_n[YKW_CALLS];

static uint32_t ykw_stack_name(uint32_t lr, uint32_t m, uint32_t first) {
    uint32_t h = lr * 2654435761u >> 22; /* 10 bits */
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (YKW_CALLS - 1u)) {
        if (g_ykw_call_gen[h] != g_ykw_image) g_ykw_call_gen[h] = g_ykw_image, g_ykw_call_lr[h] = lr, g_ykw_call_n[h] = 0u;
        else if (g_ykw_call_lr[h] != lr) continue;
        if (first) ++g_ykw_call_n[h];
        const uint32_t name = (lr * 0x9E3779B1u) ^ (g_ykw_call_n[h] * 0x85EBCA77u) ^ (m * 0xC2B2AE3Du);
        return name ? name : 1u;
    }
    return 0xFFFFFFFFu; /* too many calls: not followed */
}

RECOMP_OVERRIDE(0x00305230) {
    const uint32_t count = ctx->r[2];
    if (g_ykw_draw && count >= 3u && count % 3u == 0u && count <= 3u * 64u) {
        const uint32_t prog = ctx->r[0], slot = ctx->r[1], src = ctx->r[3], lr = ctx->r[14], sp = ctx->r[13];
        const uint32_t copy = (sp - 0x800u - count * 16u) & ~15u;
        for (uint32_t m = 0; m < count / 3u; ++m) {
            const uint32_t to = copy + m * 48u, from = src + m * 48u;
            const uint32_t name = from >= 0x0FF00000u && from < 0x10000000u ? ykw_stack_name(lr, m, !m)
                                                                           : ykw_name(ctx, from);
            if (name == 0xFFFFFFFFu) {
                for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, to + w * 4u, mem_read32(ctx, from + w * 4u));
                continue;
            }
            ctx->r[0] = to, ctx->r[1] = from, ctx->r[3] = name, ctx->r[13] = sp, ctx->r[14] = lr;
            ctx->r[12] = 78u;
            SVC(0x00305230u, 0xF0u);
            if (ctx->r[12]) {
                for (uint32_t row = 0; row < 3u; ++row) { /* (w, z, y, x) back to (x, y, z, w) */
                    const uint32_t a = to + row * 16u;
                    const uint32_t w = mem_read32(ctx, a), z = mem_read32(ctx, a + 4u);
                    mem_write32(ctx, a, mem_read32(ctx, a + 12u));
                    mem_write32(ctx, a + 4u, mem_read32(ctx, a + 8u));
                    mem_write32(ctx, a + 8u, z);
                    mem_write32(ctx, a + 12u, w);
                }
            } else {
                for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, to + w * 4u, mem_read32(ctx, from + w * 4u));
            }
        }
        ctx->r[0] = prog, ctx->r[1] = slot, ctx->r[2] = count, ctx->r[3] = copy, ctx->r[13] = sp, ctx->r[14] = lr;
    }
    CALL(RECOMP_ORIGINAL(0x00305230));
}

/* A program's scene uniforms (r0 = the program, r2 = the scene's versions): each is set again only when its version
 * changed since the program last had it (the view at +0xD8). While the override draws, the view's is forgotten: the
 * same step's view set at another image's time. */
RECOMP_OVERRIDE(0x0012F298) {
    if (g_ykw_draw) mem_write32(ctx, ctx->r[0] + 0xD8u, mem_read32(ctx, ctx->r[2] + 8u) ^ 0x80000000u);
    CALL(RECOMP_ORIGINAL(0x0012F298));
}

/* the display buffers swapped (the graphics' vt+0x1C, from 0x00331654) */
RECOMP_OVERRIDE(0x0046EA50) {
    if (g_ykw_skip_present) {
        g_ykw_skip_present = 0u;
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x0046EA50));
}
