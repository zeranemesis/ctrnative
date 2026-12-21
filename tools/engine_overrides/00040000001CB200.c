#include "overrides.h"
#include <stdlib.h>

/* The bottom screen shows the level again (the right eye's picture, a ripple under the stylus): drawn at the step's last
 * image only, 30 times a second as the game; CTRN_BAS_PAR_PAS=0: at every image */
static int ct_bottom_every(void) {
    static int every = -1;
    if (every < 0) every = getenv("CTRN_BAS_PAR_PAS") && atoi(getenv("CTRN_BAS_PAR_PAS")) == 0;
    return every;
}

/*
 * Captain Toad: Treasure Tracker (EUR, 00040000001CB200) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * sead's framework, as SM3DL's: procFrame_ (f_002480DC) runs once a step the fader, the list emptied (f_003764B4), its
 * first commands, the game (vt+0x6C, f_00248748), the draw (vt+0x68, f_002487D8: left eye, right eye, bottom screen,
 * each scene then its transfer), then the end (vt+0x70, f_0037580C: the list before waited for, two refreshes, the list
 * run by f_002E4704 and its pictures handed to the display thread f_0011842C). The display's library is Super Mario
 * Maker's (00040000001A0500.c). Here the draw is called once per image: an added image's list is run, waited for,
 * emptied and its pictures shown; the step's last image is the game's own draw, end included.
 */
enum {
    CT_G_NNGX = 0x005409E8u, CT_CURSOR = 0x004F8720u, CT_RUN = 0x00450DA0u, CT_WAIT = 0x00303704u, CT_SHOW = 0x00303548u, CT_STOP = 0x002718D4u, CT_CLEAR = 0x0027192Cu,
    CT_SENTINEL = 0x00450DA4u, CT_DRAW_LR = 0x00248220u, CT_RUN_LR = 0x002E47A8u
};

static int ct_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = CT_SENTINEL;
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
        if (ctx->r[15] == CT_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            if (gone) ctx->host->svc(ctx, 0xFEu);
            return 1;
        }
        /* the translated code came back for the host to carry on from r15 (calls nested too deep): carried on here */
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) {
            gone = 1;
            ctx->host->svc(ctx, 0xFEu);
            continue;
        }
        if (ctx->exit) return 0;
        if (gone) ctx->host->svc(ctx, 0xFEu);
    }
}

static uint32_t g_ct_draw = 0u;      /* the game draws an image: what it sends is the host's to place */
static uint32_t g_ct_no_bottom = 0u; /* ... without the bottom screen */
static uint32_t g_ct_count = 0u;     /* the step's images, 0: not drawn here */
static uint32_t g_ct_gen = 0u;       /* the image's number: the ranks below start again at each */

/* one of the host's natives, the registers kept */
static void ct_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    uint32_t keep[4];
    for (uint32_t w = 0; w < 4u; ++w) keep[w] = ctx->r[w];
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
    ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
    for (uint32_t w = 0; w < 4u; ++w) ctx->r[w] = keep[w];
}
/* what the game reads in place: put on its way between the two steps until ct_put_back(), followed by its address or by
 * name when given */
enum { CT_COLOURS = 1u, CT_FLOATS = 2u };
static void ct_place(Context *ctx, uint32_t at, uint32_t words, uint32_t kind, uint32_t name) {
    ct_host(ctx, 82u, at, words, kind | (name ? 0x100u : 0u), name);
}
static void ct_place_rows(Context *ctx, uint32_t at, uint32_t rows) { ct_host(ctx, 68u, 85u, rows, at, ctx->r[14]); }
static void ct_put_back(Context *ctx) { ct_host(ctx, 69u, 0u, 0u, 0u, 0u); }
/* the game's code at entry run with what was placed, then back to its caller */
static void ct_placed_call(Context *ctx, uint32_t entry, uint32_t placed) {
    const uint32_t back = ctx->r[14];
    const int done = ct_call(ctx, entry);
    while (placed--) ct_put_back(ctx);
    if (done) RETURN_TO(back);
}
static int ct_on_stack(Context *ctx, uint32_t at) { return at - (ctx->r[13] - 0x20000u) < 0x40000u; }

/* A matrix sent from a copy on the stack has no address of its own: named by the call that sends it and its rank among
 * that call's in this image. shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
enum { CT_CALLS = 64 };
static uint32_t ct_stack_name(uint32_t lr) {
    static uint32_t at[CT_CALLS], gen[CT_CALLS], n[CT_CALLS];
    for (uint32_t h = 0; h < CT_CALLS; ++h) {
        if (at[h] && at[h] != lr) continue;
        if (gen[h] != g_ct_gen) at[h] = lr, gen[h] = g_ct_gen, n[h] = 0u;
        return ((lr * 0x9E3779B1u) ^ (++n[h] * 0x85EBCA77u)) | 1u;
    }
    return 0u;
}

/* every matrix the game draws with goes through these (r0 = where in the list, r1 = the matrix, r2 = the header) */
RECOMP_OVERRIDE(0x003091CC) { /* 3x4 */
    if (g_ct_draw) {
        const uint32_t r3 = ctx->r[3], key = ct_on_stack(ctx, ctx->r[1]) ? ct_stack_name(ctx->r[14]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x003091CCu, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x003091CC));
}
RECOMP_OVERRIDE(0x00309208) { /* 4x4 */
    if (g_ct_draw) {
        ctx->r[12] = 22u;
        SVC(0x00309208u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00309208));
}

/* f_00402B00, a model's bones (r0 = the shape: its groups at +0x10, +0x14 of them, 0x34 bytes each; r2 = the model, its
 * bones at +0x14), as Tri Force Heroes' f_005C12B4: all of them put on their way around the call, each once */
RECOMP_OVERRIDE(0x00402B00) {
    const uint32_t shape = ctx->r[0], bones = mem_read32(ctx, ctx->r[2] + 0x14u);
    if (!g_ct_draw || ctx->r[14] == CT_SENTINEL || !bones) {
        CALL(RECOMP_ORIGINAL(0x00402B00));
        return;
    }
    uint32_t seen[32] = {0}, placed = 0u, group = mem_read32(ctx, shape + 0x10u);
    for (uint32_t g = mem_read32(ctx, shape + 0x14u); g; --g, group += 0x34u) {
        const uint32_t many = mem_read8(ctx, group) & 3u ? mem_read16(ctx, group + 2u) : 1u;
        for (uint32_t k = 0; k < many; ++k) {
            const uint32_t bone = mem_read16(ctx, group + 4u + k * 2u);
            if (bone >= 1024u || (seen[bone >> 5] >> (bone & 31u) & 1u)) continue;
            seen[bone >> 5] |= 1u << (bone & 31u);
            ct_place_rows(ctx, bones + bone * 0x30u, 3u), ++placed;
        }
    }
    ct_placed_call(ctx, 0x00402B00u, placed);
}

/* A material's values that change (r0: [0] = the material): its colours at +0x24, the last the blending's, then the
 * matrices of its textures at +0x58, which f_00373594 makes again, called first, when something moved them: placed only
 * once made, or the put back would undo what it made */
static uint32_t g_ct_maps = 0u;
RECOMP_OVERRIDE(0x00374094) {
    if (!g_ct_draw || ctx->r[14] == CT_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00374094));
        return;
    }
    const uint32_t back = ctx->r[14];
    ct_place(ctx, mem_read32(ctx, ctx->r[0]) + 0x24u, 13u, CT_COLOURS, 0u);
    g_ct_maps = 0u;
    const int done = ct_call(ctx, 0x00374094u);
    while (g_ct_maps) ct_put_back(ctx), --g_ct_maps;
    ct_put_back(ctx);
    if (done) RETURN_TO(back);
}

/* Texture i's matrix is [0x0049D2F4+i] rows from row [0x0049D2F7+i]. One projected from a camera (mode 3 of its coordinates
 * at +0xEC, 0x18 bytes each: the water over the picture behind it) is the product of that camera's two matrices (r1+0x68,
 * 0x6C bytes each, made again at every draw): these are put on their way instead, or the water's picture was the step's end's
 * over an image between two. */
RECOMP_OVERRIDE(0x00373594) {
    const uint32_t back = ctx->r[14], material = mem_read32(ctx, ctx->r[0]), cameras = mem_read32(ctx, ctx->r[1] + 0x68u);
    if (!g_ct_draw || back != 0x003741CCu) {
        CALL(RECOMP_ORIGINAL(0x00373594));
        return;
    }
    const uint32_t where = mem_read16(ctx, 0x0049D2E8u + mem_read8(ctx, material + 3u) * 2u);
    uint32_t projected = 0u, seen = 0u, placed = 0u;
    for (uint32_t i = 0; i < 3u; ++i) {
        const uint32_t coordinates = material + 0xECu + i * 0x18u, n = (mem_read8(ctx, coordinates + 3u) + 1u) & 0xFFu; /* -1: the one that looks */
        if (mem_read8(ctx, coordinates + 2u) != 3u || n >= 32u) continue;
        projected |= where >> i * 4u & 7u;
        if (seen >> n & 1u) continue;
        seen |= 1u << n;
        const uint32_t camera = cameras + n * 0x6Cu;
        ct_place_rows(ctx, camera + 4u, 3u), ct_place_rows(ctx, camera + 0x34u, 3u), placed += 2u;
    }
    const int done = ct_call(ctx, 0x00373594u);
    while (placed--) ct_put_back(ctx);
    if (!done) return;
    for (uint32_t i = 0; i < 3u; ++i)
        if (!(projected >> i & 1u))
            ct_place(ctx, material + 0x58u + mem_read8(ctx, 0x0049D2F7u + i) * 16u, mem_read8(ctx, 0x0049D2F4u + i) * 4u, 0u, 0u), ++g_ct_maps;
    ct_place(ctx, material + 0xD8u, 4u, 0u, 0u), ++g_ct_maps;
    RETURN_TO(back);
}

/* One group of effects drawn (r1 = the list being written, r2 = the group, r3 = 1: drawn only). The first draw of a step
 * moves its particles on (a bit a group, +0x13F4), so the first image does, and the next ones find them moved: what it
 * wrote is then followed by the host, particle by particle (native 83, as Tri Force Heroes' f_003AB0A0). */
RECOMP_OVERRIDE(0x00352CD4) {
    const uint32_t back = ctx->r[14], list = ctx->r[1], from = g_ct_draw ? mem_read32(ctx, list) : 0u;
    if (!from || back == CT_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00352CD4));
        return;
    }
    if (!ct_call(ctx, 0x00352CD4u)) return;
    const uint32_t to = mem_read32(ctx, list);
    if (to > from) ct_host(ctx, 83u, from, to - from, 0u, 0u);
    RETURN_TO(back);
}

/* the effects' view (r2 = the view by the projection, r3 = the view, sp+0 = the eye's place), as Tri Force Heroes'
 * f_004C6CB0 */
RECOMP_OVERRIDE(0x002BA644) {
    const uint32_t sp = ctx->r[13], eye = mem_read32(ctx, sp);
    if (!g_ct_draw || ctx->r[14] == CT_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x002BA644));
        return;
    }
    ct_place_rows(ctx, ctx->r[2], 4u), ct_place_rows(ctx, ctx->r[3], 3u), ct_place(ctx, eye, 3u, CT_FLOATS, 0u);
    ct_placed_call(ctx, 0x002BA644u, 3u);
}

/* The lights of the scene, put in the view and into the list's 16-bit numbers (f_002373A4: r0 = a set of them, 16 times
 * 300 bytes at [+8], those in use in +0xC; each 8 lights of 32 bytes at +0x24, those in use in +0x125) */
RECOMP_OVERRIDE(0x002373A4) {
    const uint32_t set = ctx->r[0], used = mem_read32(ctx, set + 0xCu), all = mem_read32(ctx, set + 8u);
    if (!g_ct_draw || ctx->r[14] == CT_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x002373A4));
        return;
    }
    uint32_t placed = 0u;
    for (uint32_t k = 0; k < 32u && k < mem_read16(ctx, set + 0x12u); ++k)
        for (uint32_t l = 0; (used >> k & 1u) && l < 8u; ++l)
            if (mem_read8(ctx, all + k * 300u + 0x125u) >> l & 1u)
                ct_place(ctx, all + k * 300u + 0x24u + l * 0x20u, 3u, CT_FLOATS, 0u), ++placed;
    ct_placed_call(ctx, 0x002373A4u, placed);
}
/* ... one that follows an object (r0) is read again there, from [+0xC]: its direction and place at +0xC, by the matrix at
 * [+0x2C] if it has one (a headlamp's), and where it fades from and to at +0x68 */
RECOMP_OVERRIDE(0x00255750) {
    const uint32_t from = mem_read32(ctx, ctx->r[0] + 0xCu), by = mem_read32(ctx, from + 0x2Cu);
    if (!g_ct_draw || ctx->r[14] == CT_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00255750));
        return;
    }
    ct_place(ctx, from + 0xCu, 6u, CT_FLOATS, 0u);
    ct_place(ctx, from + 0x68u, 2u, CT_FLOATS, 0u);
    if (by) ct_place_rows(ctx, by, 3u);
    ct_placed_call(ctx, 0x00255750u, by ? 3u : 2u);
}
/* ... by the view (r1) and what turns their directions (r2) */
RECOMP_OVERRIDE(0x0022C1C0) {
    const uint32_t view = ctx->r[1], turn = ctx->r[2];
    if (!g_ct_draw || ctx->r[14] == CT_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x0022C1C0));
        return;
    }
    ct_place_rows(ctx, view, 3u);
    if (turn != view) ct_place_rows(ctx, turn, 3u);
    ct_placed_call(ctx, 0x0022C1C0u, turn != view ? 2u : 1u);
}

/* a count of steps at at, over period: the part of a turn it is at, placed. The count is, then the rest taken again */
static uint32_t ct_turn(Context *ctx, uint32_t at, uint32_t period) {
    union { float f; uint32_t u; } count = {(float)mem_read32(ctx, at)};
    const uint32_t scratch = ctx->r[13] - 8u;
    mem_write32(ctx, scratch, count.u);
    ct_place(ctx, scratch, 1u, CT_FLOATS, at);
    count.u = mem_read32(ctx, scratch);
    ct_put_back(ctx);
    count.f = (count.f - (float)period * (float)(uint32_t)(count.f / (float)period)) / (float)period;
    return count.u;
}
/* what a material's glow goes round by (f_0038A1B0: r0 = it, r1 = the list's cursor, r2 = its period in steps, 0xFFFF: the
 * one in +0x7C): its count of steps is at +0x88, the part of a turn sent last */
RECOMP_OVERRIDE(0x0038A1B0) {
    const uint32_t glow = ctx->r[0], list = ctx->r[1], back = ctx->r[14];
    const uint32_t period = ctx->r[2] == 0xFFFFu ? mem_read32(ctx, glow + 0x7Cu) : ctx->r[2];
    if (!g_ct_draw || back == CT_SENTINEL || !mem_read8(ctx, glow + 0x78u) || !period || period > 0xFFFFu) {
        CALL(RECOMP_ORIGINAL(0x0038A1B0));
        return;
    }
    if (!ct_call(ctx, 0x0038A1B0u)) return;
    mem_write32(ctx, mem_read32(ctx, list) - 4u, ct_turn(ctx, glow + 0x88u, period));
    RETURN_TO(back);
}
/* four values sent (r2): by f_0038AA18 (r4 = it), what the heat shakes the whole picture by: its count at +0x264, its
 * period after it */
RECOMP_OVERRIDE(0x0026E330) {
    const uint32_t heat = ctx->r[4];
    if (g_ct_draw && ctx->r[14] == 0x0038AAC0u && mem_read32(ctx, heat + 0x268u))
        mem_write32(ctx, ctx->r[2], ct_turn(ctx, heat + 0x264u, mem_read32(ctx, heat + 0x268u)));
    CALL(RECOMP_ORIGINAL(0x0026E330));
}

/* a 2D pane drawn (r1), as Super Mario Maker's: its matrix is at +0x48, its opacity at +0x46, its size at +0x3C, its
 * material's two colours at +0x6C and the places of its textures (x, y, turn, width, height) at [+0x78] */
static int ct_virtual(Context *ctx, uint32_t object, uint32_t at) {
    ctx->r[0] = object;
    return ct_call(ctx, mem_read32(ctx, mem_read32(ctx, object) + at));
}
static int ct_pane(Context *ctx, uint32_t entry) { /* 0: not an image's, or this override's own call below */
    const uint32_t back = ctx->r[14], a0 = ctx->r[0], pane = ctx->r[1];
    if (!g_ct_draw || back == CT_SENTINEL) return 0;
    uint32_t material = 0u, placed = 2u;
    ct_host(ctx, 64u, pane, 2u, 0x48u, 0x46u);
    ct_place(ctx, pane + 0x3Cu, 2u, CT_FLOATS, 0u);
    int drawn = ct_virtual(ctx, pane, 0x24u); /* how many materials */
    if (drawn && ctx->r[0]) {
        ctx->r[1] = 0u;
        drawn = ct_virtual(ctx, pane, 0x28u);
        if (drawn) material = ctx->r[0];
    }
    if (material) {
        const uint32_t flags = mem_read16(ctx, material + 0x74u), maps = flags & 3u, moves = flags >> 2 & 3u;
        ct_place(ctx, material + 0x6Cu, 2u, CT_COLOURS, 0u), ++placed;
        if (moves) {
            ct_place(ctx, mem_read32(ctx, material + 0x78u) + maps * 0x20u, moves * 5u, CT_FLOATS, 0u), ++placed;
            /* f_00403070 keeps the matrices made from them until calc moves them (+0x7C, 8): made again for each image */
            mem_write8(ctx, material + 0x7Cu, mem_read8(ctx, material + 0x7Cu) & 0xF7u);
        }
    }
    ctx->r[0] = a0, ctx->r[1] = pane;
    drawn = drawn && ct_call(ctx, entry);
    while (--placed) ct_put_back(ctx);
    ct_host(ctx, 65u, 0u, 0u, 0u, 0u);
    if (drawn) ctx->r[14] = back, ctx->r[15] = back & ~1u, ctx->thumb = back & 1u;
    return 1;
}
RECOMP_OVERRIDE(0x00358890) {
    if (!ct_pane(ctx, 0x00358890u)) CALL(RECOMP_ORIGINAL(0x00358890));
}
RECOMP_OVERRIDE(0x003588E8) {
    if (!ct_pane(ctx, 0x003588E8u)) CALL(RECOMP_ORIGINAL(0x003588E8));
}
RECOMP_OVERRIDE(0x00358838) {
    if (!ct_pane(ctx, 0x00358838u)) CALL(RECOMP_ORIGINAL(0x00358838));
}

/* the fade, a colour over the whole screen (r0 = the fader, its colour at +4) */
RECOMP_OVERRIDE(0x00376018) {
    if (!g_ct_draw || ctx->r[14] == CT_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00376018));
        return;
    }
    ct_place(ctx, ctx->r[0] + 4u, 1u, CT_COLOURS, 0u);
    ct_placed_call(ctx, 0x00376018u, 1u);
}

/* What a model sends for all its parts is written once an image, in two pieces of list called from the main one, the
 * image told by its number (D+0x18: f_0028B198). The pieces go into a buffer of two halves, one a step (the display's,
 * the scene's: f_0037580C and f_0022C158 turn and empty them), opened by f_003555C4. Here each added image gets its own
 * number, and each half it wrote in is put back as the step left it (five images in one overran it in PullUpStage). */
enum { CT_HALVES = 8 };
static struct { uint32_t at, used[3]; } g_ct_half[CT_HALVES];
static uint32_t g_ct_halves = 0u;
RECOMP_OVERRIDE(0x003555C4) {
    const uint32_t at = ctx->r[0] + 8u + mem_read32(ctx, ctx->r[0] + 0x48u) * 0x20u;
    uint32_t i = 0;
    while (i < g_ct_halves && g_ct_half[i].at != at) ++i;
    /* shortcut: 8 buffers an image (2 seen); a ninth would keep growing, raise CT_HALVES then */
    if (g_ct_draw && i == g_ct_halves && i < CT_HALVES) {
        g_ct_half[i].at = at, ++g_ct_halves;
        for (uint32_t w = 0; w < 3u; ++w) g_ct_half[i].used[w] = mem_read32(ctx, at + 0x10u + w * 4u);
    }
    CALL(RECOMP_ORIGINAL(0x003555C4));
}
static void ct_next_image(Context *ctx) {
    const uint32_t models = mem_read32(ctx, mem_read32(ctx, 0x004F811Cu) + 0x5Cu);
    if (models) mem_write32(ctx, models + 0x18u, mem_read32(ctx, models + 0x18u) + 1u);
    for (uint32_t i = 0; i < g_ct_halves; ++i)
        for (uint32_t w = 0; w < 3u; ++w) mem_write32(ctx, g_ct_half[i].at + 0x10u + w * 4u, g_ct_half[i].used[w]);
    g_ct_halves = 0u;
}

/* Left out of f_002487D8 in an added image: the bottom screen and, while the console's 3D slider is at 0, the right eye:
 * the target bound (f_0028AEB4), cleared (f_002E3D40), its scene and its transfer (f_0028ADA4). Both are drawn together
 * in the step's last image: the bottom screen shows the right eye's picture, copied as its scene ends. */
static int ct_left_out(Context *ctx, uint32_t right_lr, uint32_t bottom_lr) {
    const uint32_t lr = ctx->r[14];
    return g_ct_no_bottom && (lr == bottom_lr || (lr == right_lr && !(mem_read32(ctx, 0x1FF81080u) & 0x7FFFFFFFu)));
}
#define CT_LEFT_OUT(original, right_lr, bottom_lr) \
    do { \
        if (ct_left_out(ctx, right_lr, bottom_lr)) RETURN_TO(ctx->r[14]); \
        CALL(original); \
    } while (0)
RECOMP_OVERRIDE(0x0028AEB4) { CT_LEFT_OUT(RECOMP_ORIGINAL(0x0028AEB4), 0x002488A4u, 0x002488F4u); }
RECOMP_OVERRIDE(0x002E3D40) { CT_LEFT_OUT(RECOMP_ORIGINAL(0x002E3D40), 0x002488C4u, 0x00248914u); }
RECOMP_OVERRIDE(0x0026AE10) { CT_LEFT_OUT(RECOMP_ORIGINAL(0x0026AE10), 0x002488CCu, 0u); }
RECOMP_OVERRIDE(0x0039FBDC) { CT_LEFT_OUT(RECOMP_ORIGINAL(0x0039FBDC), 0u, 0x0024891Cu); }
RECOMP_OVERRIDE(0x0028ADA4) { CT_LEFT_OUT(RECOMP_ORIGINAL(0x0028ADA4), 0x002488D8u, 0x00248978u); }

/* f_00303548(display, left, right, stride, [sp] format): one screen's picture shown */
static int ct_show(Context *ctx, uint32_t display, uint32_t left, uint32_t right, uint32_t stride, uint32_t format) {
    const uint32_t sp = ctx->r[13];
    ctx->r[13] = sp - 8u;
    mem_write32(ctx, ctx->r[13], format);
    ctx->r[0] = display, ctx->r[1] = left, ctx->r[2] = right, ctx->r[3] = stride & 0xFFFFu;
    const int ok = ct_call(ctx, CT_SHOW);
    ctx->r[13] = sp;
    return ok;
}
/* the pictures of the list just run shown as the display thread (f_0011842C) shows them, nngx's slots put back */
static int ct_present(Context *ctx, uint32_t gfx, uint32_t list, int bottom) {
    const uint32_t idx = mem_read8(ctx, list + 0x22u) * 4u;
    const uint32_t slot0 = mem_read32(ctx, CT_G_NNGX + 0x14Cu), slot1 = mem_read32(ctx, CT_G_NNGX + 0x150u);
    if (!ct_show(ctx, 0x400u, mem_read32(ctx, gfx + 0x10u + idx), mem_read32(ctx, gfx + 0x80u + idx), mem_read32(ctx, gfx + 0x18u),
                 mem_read32(ctx, gfx + 0x20u))) return 0;
    if (bottom && !ct_show(ctx, 0x401u, mem_read32(ctx, gfx + 0x48u + idx), 0u, mem_read32(ctx, gfx + 0x50u), mem_read32(ctx, gfx + 0x58u))) return 0;
    mem_write32(ctx, CT_G_NNGX + 0x14Cu, slot0), mem_write32(ctx, CT_G_NNGX + 0x150u, slot1);
    ctx->r[0] = 5u; /* into the host's queue */
    ctx->r[12] = 54u;
    ctx->host->svc(ctx, 0xF0u);
    return 1;
}

/* the draw (r0 = the framework), called by procFrame_ only (0x0024821C) */
RECOMP_OVERRIDE(0x002487D8) {
    enum { HEAD = 1024 }; /* what the step wrote into the list before its draw: its first commands */
    static uint32_t head[HEAD];
    const uint32_t fw = ctx->r[0], saved_lr = ctx->r[14], gfx = mem_read32(ctx, fw + 0xA4u);
    const uint32_t cl = mem_read32(ctx, CT_G_NNGX + 0x9Cu), list = gfx ? mem_read32(ctx, gfx + 0x23Cu) : 0u;
    if (saved_lr == CT_SENTINEL) { /* this override's own calls below */
        CALL(RECOMP_ORIGINAL(0x002487D8));
        return;
    }
    g_ct_count = 0u;
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x002487D8u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    const uint32_t from = cl ? mem_read32(ctx, cl + 4u) : 0u, words = cl ? (mem_read32(ctx, CT_CURSOR) - from) / 4u : 0u;
    if (!enabled || saved_lr != CT_DRAW_LR || !cl || !list || mem_read8(ctx, fw + 0x94u) <= 2u || words > HEAD || mem_read32(ctx, cl + 0x20u)) {
        ctx->r[0] = fw, ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x002487D8));
        return;
    }
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];
    ctx->r[0] = 12u; /* the game draws every image, one per refresh of the display, each value placed as it is sent */
    ctx->r[12] = 51u;
    SVC(0x002487D8u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    if (!ct_bottom_every()) {
        ctx->r[12] = 75u; /* the host shows the last bottom picture made */
        SVC(0x002487D8u, 0xF0u);
    }
    if (!ct_call(ctx, CT_WAIT)) return; /* a list still running, sent while the mode was off */
    for (uint32_t w = 0; w < words && count > 1u; ++w) head[w] = mem_read32(ctx, from + w * 4u);
    g_ct_halves = 0u;
    for (uint32_t sub = 0; sub < count; ++sub) {
        ++g_ct_gen;
        ctx->r[0] = sub, ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x002487D8u, 0xF0u);
        if (ctx->r[1]) break; /* the step's last image, below */
        g_ct_draw = 1u, g_ct_no_bottom = !ct_bottom_every();
        ctx->r[0] = fw;
        int ok = ct_call(ctx, 0x002487D8u);
        g_ct_draw = 0u, g_ct_no_bottom = 0u;
        if (!ok) return;
        /* run as f_002E4704 does, waited for and emptied as f_003764B4 does at the next step */
        ctx->r[0] = mem_read32(ctx, list);
        if (!ct_call(ctx, 0x0030880Cu) || !ct_call(ctx, CT_RUN) || !ct_call(ctx, CT_WAIT)) return;
        ctx->r[12] = 53u; /* after the run: the host reads the step's own values in its image */
        SVC(0x002487D8u, 0xF0u);
        if (!ct_call(ctx, CT_STOP) || !ct_call(ctx, CT_CLEAR)) return; /* as f_003765B8, or the next commands would run as they are written */
        ctx->r[0] = gfx;
        if (!ct_call(ctx, 0x003764B4u)) return;
        for (uint32_t w = 0; w < words; ++w) mem_write32(ctx, from + w * 4u, head[w]);
        mem_write32(ctx, CT_CURSOR, from + words * 4u);
        ct_next_image(ctx);
        if (!ct_present(ctx, gfx, list, ct_bottom_every())) return;
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x002487D8u, 0xF0u);
        if (ctx->r[2] && sub + 1u < count - 1u) sub = count - 2u;
    }
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    g_ct_count = count;
    g_ct_draw = 1u;
    ctx->r[0] = fw;
    const int drawn = ct_call(ctx, 0x002487D8u);
    g_ct_draw = 0u;
    if (!drawn) return;
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist() by f_002E4704 (r4 = the display): the step's last image, its own list */
RECOMP_OVERRIDE(0x00450DA0) {
    const uint32_t saved_lr = ctx->r[14], gfx = ctx->r[4];
    if (!g_ct_count || saved_lr != CT_RUN_LR) {
        CALL(RECOMP_ORIGINAL(0x00450DA0));
        return;
    }
    uint32_t keep[9];
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];
    g_ct_count = 0u;
    if (!ct_call(ctx, CT_RUN) || !ct_call(ctx, CT_WAIT)) return;
    ctx->r[12] = 53u;
    SVC(0x00450DA0u, 0xF0u);
    if (!ct_present(ctx, gfx, mem_read32(ctx, gfx + 0x244u), 1)) return;
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}
