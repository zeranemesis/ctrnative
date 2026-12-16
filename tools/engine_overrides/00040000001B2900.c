#include "overrides.h"

/*
 * Yo-kai Watch 2 - Psychic Specters (EUR, 00040000001B2900) - the game draws every image itself (Super Mario 3D Land's
 * way). Bony Spirits' override (000400000019AB00.c) with this version's addresses, its functions found by their
 * instructions (the same but for branches and literal pools); the renderer read from the game's literal pool
 * (0x0061C840, Bony's 0x005EAAE8) and the graphics at the application + 0x5D0, as in Bony.
 *
 * The same Level-5 loop as Yo-kai Watch (0004000000167800.c), built again (f_00104BC0, the application at 0x008250D8 in Bony,
 * 30 steps a second):
 *   0x001069E8(app)   the game's step;
 *   0x0010AA50(app,3) the scene drawn into the current command list (-> 0x00110BB0(app, 3, ..));
 *   0x0010A8C0(app,3) 0x0010ACF8: the graphics' (app+0x5D0) vt+0x18 (0x0061C838 -> 0x002303F4(the
 *                     renderer): the list run the step before waited for, the current one marked ready), the
 *                     refreshes waited, vt+0x1C (0x0061C738: the display buffers swapped);
 *   0x0010A7F0(app)   times;
 *   0x001060B8(app,0) the step's refreshes waited, 0x00112EC8: the current list run;
 *   0x0010AA08(app)   times.
 * Here, at the draw (0x0010AA50 called from the loop), each image of the step is drawn by the game, its list run,
 * waited for, and its picture shown at once; the game's own present and run that follow in the loop are then left
 * out for that step, the waits for the refreshes and the times kept as they are.
 */

enum {
    YKW_RENDER_AT = 0x0061C840u, /* the renderer's pointer (0x002303F4's argument from the graphics' vt+0x18) */
    YKW_SENTINEL = 0x0010AA54u, /* inside the draw step, never a function's start: a nested call's return */
    YKW_DRAW_LR = 0x00104CA0u,  /* the loop's call of the draw step */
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
RECOMP_OVERRIDE(0x0010AA50) {
    const uint32_t app = ctx->r[0], mask = ctx->r[1], saved_lr = ctx->r[14];
    if (saved_lr != YKW_DRAW_LR) {
        CALL(RECOMP_ORIGINAL(0x0010AA50));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0010AA50u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (!enabled) {
        ctx->r[0] = app, ctx->r[1] = mask, ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0010AA50));
        return;
    }

    /* 12: drawn by the game, each matrix, colour and camera placed at the image's time where the game sends it; the host
     * only follows the vertices rewritten at each step */
    ctx->r[0] = 12u;
    ctx->r[12] = 51u;
    SVC(0x0010AA50u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x0010AA50u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        g_ykw_draw = 1u, ++g_ykw_image;
        ctx->r[0] = app, ctx->r[1] = mask;
        const int ok = ykw_run(ctx, 0x0010AA50u, RECOMP_ORIGINAL(0x0010AA50));
        g_ykw_draw = 0u;
        if (!ok) { ctx->r[12] = 53u; SVC(0x0010AA50u, 0xF0u); return; }

        /* ready, run, waited for, shown (the renderer's wait before and after the run, then the graphics' vt+0x1C) */
        if (!ykw_call(ctx, 0x002303F4u, mem_read32(ctx, YKW_RENDER_AT), 0u)) return;
        g_ykw_skip_run = 0u;
        if (!ykw_call(ctx, 0x00112EC8u, 0u, 0u)) return;
        if (!ykw_call(ctx, 0x002303F4u, mem_read32(ctx, YKW_RENDER_AT), 0u)) return;
        g_ykw_skip_present = 0u;
        if (!ykw_call(ctx, 0x0061C738u, app + 0x5D0u, mask)) return;
        ctx->r[12] = 53u; /* the image's end once its list ran: the host's list pass sees it inside the image */
        SVC(0x0010AA50u, 0xF0u);

        ctx->r[0] = 5u; /* 5: the image just shown, into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x0010AA50u, 0xF0u);

        if (!is_last) { /* no wait between images (the queue paces them): only, when late, straight to the last */
            ctx->r[12] = 63u;
            SVC(0x0010AA50u, 0xF0u);
            if (ctx->r[2] && sub + 1u < count - 1u) sub = count - 2u;
        }
    }
    g_ykw_skip_present = 1u, g_ykw_skip_run = 1u; /* the loop's own, this step: done here already */
    RETURN_TO(saved_lr);
}

/* the loop's run of the current list (from 0x001060B8) */
RECOMP_OVERRIDE(0x00112EC8) {
    if (g_ykw_skip_run) {
        g_ykw_skip_run = 0u;
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x00112EC8));
}

/* A shader's vec4 uniforms set (r0 = the program, r1 = its slot, r2 = how many vec4, r3 = from where; 0x0016EBE4,
 * Yo-kai Watch's 0x00305230): the camera's view (from 0x00161040) and the objects' and bones' palettes. While the
 * override draws, each 3x4 matrix of the block is written by the host where the one read from that address is at the
 * image's time (native 78, rows reversed as a list carries them, turned back here) into a copy below the stack. One
 * address holding several matrices in an image: each content after the first gets a name of its own (its rank). */
enum { YKW_SEEN = 8192, YKW_SEEN_KINDS = 4 };
static uint32_t g_ykw_seen_at[YKW_SEEN], g_ykw_seen_gen[YKW_SEEN], g_ykw_seen_sum[YKW_SEEN][YKW_SEEN_KINDS];
static uint8_t g_ykw_seen_n[YKW_SEEN];

static uint32_t ykw_name(Context *ctx, uint32_t key, uint32_t src) {
    uint32_t sum = 0u;
    for (uint32_t w = 0; w < 12u; ++w) sum = sum * 31u + mem_read32(ctx, src + w * 4u);
    uint32_t h = (key >> 4) * 2654435761u >> 19; /* 13 bits */
    for (uint32_t probe = 0; probe < 64u; ++probe, h = (h + 1u) & (YKW_SEEN - 1u)) {
        if (g_ykw_seen_gen[h] != g_ykw_image) { /* a free slot: the address's first content this image */
            g_ykw_seen_gen[h] = g_ykw_image, g_ykw_seen_at[h] = key, g_ykw_seen_n[h] = 1u, g_ykw_seen_sum[h][0] = sum;
            return key;
        }
        if (g_ykw_seen_at[h] != key) continue;
        for (uint32_t k = 0; k < g_ykw_seen_n[h]; ++k)
            if (g_ykw_seen_sum[h][k] == sum) return key ^ k << 30;
        if (g_ykw_seen_n[h] == YKW_SEEN_KINDS) return 0xFFFFFFFFu; /* too many: not followed */
        g_ykw_seen_sum[h][g_ykw_seen_n[h]] = sum;
        return key ^ (uint32_t)g_ykw_seen_n[h]++ << 30;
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

/* at `to`, the 3x4 at `from` at the image's time, followed by `name` */
static void ykw_place34(Context *ctx, uint32_t to, uint32_t from, uint32_t name) {
    ctx->r[0] = to, ctx->r[1] = from, ctx->r[3] = name;
    ctx->r[12] = 78u;
    SVC(0x0016EBE4u, 0xF0u);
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

RECOMP_OVERRIDE(0x0016EBE4) {
    const uint32_t count = ctx->r[2];
    /* slot 3's and slot 5's, from the scene's uniforms, are the objects' places and their pictures': placed when the game
     * set them (0x00132504, 0x00131C68); one from the copy below: entered again, the host having taken over before the
     * original began */
    if (g_ykw_draw && ctx->r[14] != 0x001610C4u && ctx->r[14] != 0x00161120u && ctx->r[3] != ((ctx->r[13] - 0x800u - count * 16u) & ~15u) && count >= 3u && count % 3u == 0u && count <= 3u * 64u) {
        const uint32_t prog = ctx->r[0], slot = ctx->r[1], src = ctx->r[3], lr = ctx->r[14], sp = ctx->r[13];
        const uint32_t copy = (sp - 0x800u - count * 16u) & ~15u;
        for (uint32_t m = 0; m < count / 3u; ++m) {
            const uint32_t to = copy + m * 48u, from = src + m * 48u;
            const uint32_t name = from >= 0x0FF00000u && from < 0x10000000u ? ykw_stack_name(lr, m, !m)
                                                                           : ykw_name(ctx, from, from);
            if (name == 0xFFFFFFFFu) {
                for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, to + w * 4u, mem_read32(ctx, from + w * 4u));
                continue;
            }
            ctx->r[13] = sp, ctx->r[14] = lr;
            ykw_place34(ctx, to, from, name);
        }
        ctx->r[0] = prog, ctx->r[1] = slot, ctx->r[2] = count, ctx->r[3] = copy, ctx->r[13] = sp, ctx->r[14] = lr;
    }
    CALL(RECOMP_ORIGINAL(0x0016EBE4));
}

/* at `to`, the `words` values at `from` at the image's time, followed by `name` (native 82; `kind` 1 a colour, 2 floats),
 * kept there once the host has let go of them (69) */
static void ykw_place(Context *ctx, uint32_t to, uint32_t from, uint32_t words, uint32_t kind, uint32_t name) {
    uint32_t v[16];
    for (uint32_t w = 0; w < words; ++w) mem_write32(ctx, to + w * 4u, mem_read32(ctx, from + w * 4u));
    ctx->r[0] = to, ctx->r[1] = words, ctx->r[2] = 0x100u | kind, ctx->r[3] = name;
    ctx->r[12] = 82u;
    SVC(0x001423FCu, 0xF0u);
    for (uint32_t w = 0; w < words; ++w) v[w] = mem_read32(ctx, to + w * 4u);
    ctx->r[12] = 69u;
    SVC(0x001423FCu, 0xF0u);
    for (uint32_t w = 0; w < words; ++w) mem_write32(ctx, to + w * 4u, v[w]);
}

/* The drawing colour set (r0 = the graphics, r1 = a vec4: the fades, the objects that appear): each object's has its own
 * place, read by the game at each image, and is followed by it (the full-screen fade's, on the stack, by its caller). */
RECOMP_OVERRIDE(0x001423FC) {
    const uint32_t from = ctx->r[1], at = (ctx->r[13] - 0x40u) & ~15u;
    if (g_ykw_draw && from != at) { /* at: entered again, the host having taken over before the original began */
        const uint32_t gfx = ctx->r[0], lr = ctx->r[14], sp = ctx->r[13];
        ykw_place(ctx, at, from, 4u, 2u, from >= 0x0FF00000u && from < 0x10000000u ? lr : from);
        ctx->r[0] = gfx, ctx->r[1] = at, ctx->r[13] = sp, ctx->r[14] = lr;
    }
    CALL(RECOMP_ORIGINAL(0x001423FC));
}

/* at `to`, the three axes and the place at `from` at the image's time, followed by `name`: turned into a matrix's
 * columns for the host, and back (below `to`, 0x40 bytes of its own) */
static void ykw_place_axes(Context *ctx, uint32_t to, uint32_t from, uint32_t name) {
    const uint32_t at = to - 0x40u;
    for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, to + w % 3u * 16u + w / 3u * 4u, mem_read32(ctx, from + w * 4u));
    ykw_place34(ctx, at, to, name);
    for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, to + w * 4u, mem_read32(ctx, at + w % 3u * 16u + w / 3u * 4u));
}

/* the same, for the one graphics there is: the game jumps to it from inside, past its override */
RECOMP_OVERRIDE(0x0012C4C4) {
    ctx->r[0] = 0x00867CF8u;
    CALL(override_0x001423FC);
}

/* Where an object stands, set for what is drawn next (r0 = the graphics, r1 = its three axes, then its place): followed
 * by where the object keeps it; one made on the stack (the 2D elements'), by the call that sets it and the object it
 * works on (r4 to r6). */
RECOMP_OVERRIDE(0x00132504) {
    const uint32_t from = ctx->r[1], at = (ctx->r[13] - 0x800u) & ~15u;
    if (g_ykw_draw && from != at) { /* as above */
        const uint32_t gfx = ctx->r[0], lr = ctx->r[14], sp = ctx->r[13];
        const uint32_t key = from < 0x0FF00000u || from >= 0x10000000u ? from
                           : (lr * 0x9E3779B1u) ^ (ctx->r[4] * 0x85EBCA77u) ^ (ctx->r[5] * 0xC2B2AE3Du) ^ ctx->r[6];
        const uint32_t name = ykw_name(ctx, key, from);
        if (name != 0xFFFFFFFFu) {
            ykw_place_axes(ctx, at, from, name);
            ctx->r[0] = gfx, ctx->r[1] = at, ctx->r[13] = sp, ctx->r[14] = lr;
        }
    }
    CALL(RECOMP_ORIGINAL(0x00132504));
}

/* the same, for the one graphics there is: the game jumps to it from inside, past its override */
RECOMP_OVERRIDE(0x0012CAF4) {
    ctx->r[0] = 0x00867CF8u;
    CALL(override_0x00132504);
}

/* at `at`, the picture's matrix at `from` (two rows of two, then where it starts) at the image's time, followed by `name`:
 * made two rows of four for the host, the starts 4th, where they wrap (native 82); one more than a picture away does not
 * wrap (Yo-kai Watch 3's hot pot's rings' trail: 57, 1.15 further each step) and is followed as any value */
static void ykw_place_picture(Context *ctx, uint32_t at, uint32_t from, uint32_t name) {
    static const uint32_t place[6] = {0u, 1u, 4u, 5u, 3u, 7u};
    const uint32_t rows = at + 0x20u;
    mem_write32(ctx, at + 8u, 0u), mem_write32(ctx, at + 24u, 0u);
    for (uint32_t w = 0; w < 6u; ++w) mem_write32(ctx, at + place[w] * 4u, mem_read32(ctx, from + w * 4u));
    const int far = (mem_read32(ctx, at + 12u) & 0x7FFFFFFFu) > 0x3F800000u || (mem_read32(ctx, at + 28u) & 0x7FFFFFFFu) > 0x3F800000u; /* 1.0f */
    ykw_place(ctx, rows, at, 8u, far ? 2u : 0u, name);
    for (uint32_t w = 0; w < 6u; ++w) mem_write32(ctx, at + w * 4u, mem_read32(ctx, rows + place[w] * 4u));
}

/* A texture unit's picture set for what is drawn next (r0 = the graphics, r1 = the unit, r2 = the picture, r3 = how it is
 * laid, on the stack = its matrix): the matrix followed by where the material keeps it, or by the call and what it works
 * on when it is made on the stack. */
RECOMP_OVERRIDE(0x00131C68) {
    const uint32_t sp = ctx->r[13], from = mem_read32(ctx, sp), at = (sp - 0x800u) & ~15u;
    if (g_ykw_draw && from && from != at) { /* as above */
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], lr = ctx->r[14];
        const uint32_t name = from < 0x0FF00000u || from >= 0x10000000u ? from
                            : (lr * 0x9E3779B1u) ^ (ctx->r[4] * 0x85EBCA77u) ^ (ctx->r[5] * 0xC2B2AE3Du) ^ ctx->r[6];
        ykw_place_picture(ctx, at, from, name);
        mem_write32(ctx, sp, at);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[13] = sp, ctx->r[14] = lr;
    }
    CALL(RECOMP_ORIGINAL(0x00131C68));
}

/* A material's picture matrix (r0 = its settings), asked for by 0x0022FE68, which sets the units' pictures itself, with no
 * call of the function above: it is given the matrix at the image's time, under its stack, read before any other call. */
RECOMP_OVERRIDE(0x0013C0DC) {
    const uint32_t lr = ctx->r[14], sp = ctx->r[13];
    if (g_ykw_draw && lr == 0x0022FEBCu) {
        if (!ykw_run(ctx, 0x0013C0DCu, RECOMP_ORIGINAL(0x0013C0DC))) return;
        const uint32_t from = ctx->r[0], at = (sp - 0x800u) & ~15u;
        ykw_place_picture(ctx, at, from, from);
        ctx->r[0] = at, ctx->r[13] = sp, ctx->r[14] = lr;
        RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x0013C0DC));
}

/* A camera taken for what is drawn next (r0 = the graphics, r1 = which, r2 = its projection, r3 = where it stands, as an
 * object): it stands where it is at the image's time, its zoom too, as do then all that the game makes of it: the block
 * the shaders read, the lights' directions. */
RECOMP_OVERRIDE(0x00132044) {
    const uint32_t cam = ctx->r[3];
    if (g_ykw_draw && (cam < 0x0FF00000u || cam >= 0x10000000u)) {
        const uint32_t gfx = ctx->r[0], which = ctx->r[1], proj = ctx->r[2], lr = ctx->r[14], sp = ctx->r[13];
        const uint32_t at = (sp - 0x800u) & ~15u, zoom = at + 0x40u;
        ykw_place_axes(ctx, at, cam, cam);
        ykw_place(ctx, zoom, proj, 16u, 2u, proj);
        ctx->r[0] = gfx, ctx->r[1] = which, ctx->r[2] = zoom, ctx->r[3] = at, ctx->r[13] = sp, ctx->r[14] = lr;
    }
    CALL(RECOMP_ORIGINAL(0x00132044));
}

/* the game's own cameras (r1 = the camera, r2 = which of its three pairs): 0x00121210 then jumps to the function above
 * from inside, past its override; done here, so that it goes through it */
static int ykw_camera(Context *ctx) {
    const uint32_t cam = ctx->r[1], which = ctx->r[2];
    if (!g_ykw_draw || !cam || mem_read8(ctx, cam + 0x2D0u) >= 2u) return 0;
    const uint32_t at = which == 2u ? 0xF0u : which == 3u ? 0x1DCu : 4u;
    ctx->r[0] = 0x00867CF8u, ctx->r[1] = which, ctx->r[2] = cam + at, ctx->r[3] = cam + at + 0x40u;
    return 1;
}

RECOMP_OVERRIDE(0x0011EE3C) {
    CALL((ykw_camera(ctx) ? override_0x00132044 : RECOMP_ORIGINAL(0x0011EE3C)));
}

RECOMP_OVERRIDE(0x0011EE58) {
    CALL((ykw_camera(ctx) ? override_0x00132044 : RECOMP_ORIGINAL(0x0011EE58)));
}

/* A program's scene uniforms (r0 = the program, r2 = the scene's versions; the view's at +0xD8): while the override
 * draws, the view's version is forgotten, the same step's view set at another image's time. */
RECOMP_OVERRIDE(0x00161040) {
    if (g_ykw_draw) mem_write32(ctx, ctx->r[0] + 0xD8u, mem_read32(ctx, ctx->r[2] + 8u) ^ 0x80000000u);
    CALL(RECOMP_ORIGINAL(0x00161040));
}

/* the display buffers swapped (the graphics' vt+0x1C, from 0x0010ACF8) */
RECOMP_OVERRIDE(0x0061C738) {
    if (g_ykw_skip_present) {
        g_ykw_skip_present = 0u;
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x0061C738));
}
