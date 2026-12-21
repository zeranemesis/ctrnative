#include "overrides.h"
#include <stdlib.h>

/* The bottom screen drawn at every image (zero judder: its maps, menus and scrolling backgrounds moved 30 times a
 * second); CTRN_BAS_PAR_PAS=1, and on Android, at the step's last image only, as before (the GPU's cost) */
static int ctrn_bottom_every(void) {
    static int every = -1;
#if defined(__ANDROID__)
    if (every < 0) every = getenv("CTRN_BAS_PAR_PAS") ? atoi(getenv("CTRN_BAS_PAR_PAS")) == 0 : 0;
#else
    if (every < 0) every = !(getenv("CTRN_BAS_PAR_PAS") && atoi(getenv("CTRN_BAS_PAR_PAS")) != 0);
#endif
    return every;
}

/*
 * Super Mario Maker for Nintendo 3DS (EUR, 00040000001A0500) - the game draws every image itself
 *
 * The main loop (f_00104190) runs, once a step, the scene's calc (vt+0x48) then its draw (vt+0x6C = f_00138E60, at
 * 0x00104420): lists emptied and built (vt+0x4C), top screen (vt+0x50, vt+0x54, the fade, the transfer), right eye
 * (vt+0x58), bottom screen (vt+0x5C), then the end (vt+0x60 -> f_00107EB8: the list run, the next step's buffers).
 * Calc stays at once a step. Here the draw without its end is called for each image added, its list run, waited for,
 * emptied, its pictures shown; the step's last image is the game's own draw, end included, nothing around it changed.
 *
 * What moves is placed as the game sends it, followed by where the game reads it: the matrices of everything
 * (f_00118C70, f_00118CAC), the materials (f_004BD2AC, f_004A310C), the 2D panes (the three drawers of nw::lyt) and the
 * fades. The sprites' vertices, written in arrays by calc, are the host's to blend (native 51, r0 = 12).
 *
 * The draw moves on three things of its own (SmmTurns), put back after each added image, and turns the animated tiles'
 * textures (smm_no_copies). No memory is restored otherwise. No list is ever replayed: a step the game draws before its
 * render system is up (booting) is its own single image.
 */

enum {
    SMM_G_NNGX = 0x00740700u, SMM_RUN = 0x0010C90Cu, SMM_WAIT = 0x00108D08u, SMM_SHOW = 0x00108BDCu,
    SMM_SENTINEL = 0x0010C910u, SMM_RENDER_RUN_LR = 0x00107F5Cu
};

static inline int smm_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = SMM_SENTINEL;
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
        if (ctx->r[15] == SMM_SENTINEL && !ctx->thumb) {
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

/* the nested call spends the caller's budget: at each exit the kernel charges the slice and gives a new one
 * (svc 0xFF); past it, each return comes back here as it would to the host's run loop, which gives it a new
 * slice, uncharged (svc 0xFE): charged, Mario Kart 7's race loading took 0.5 s longer at 144 than with the
 * mode off. An added image's work costs the game's time nothing (set_time_still) */
static inline int smm_call_arm(Context *ctx, uint32_t entry) { return smm_call_arm_inner(ctx, entry); }

/* 0x00108BDC(display, left, right, stride, [sp] format): one screen's picture shown */
static int smm_show(Context *ctx, uint32_t display, uint32_t left, uint32_t right, uint32_t stride, uint32_t format) {
    const uint32_t sp = ctx->r[13];
    ctx->r[13] = sp - 8u;
    mem_write32(ctx, ctx->r[13], format);
    ctx->r[0] = display, ctx->r[1] = left, ctx->r[2] = right, ctx->r[3] = stride & 0xFFFFu;
    const int ok = smm_call_arm(ctx, SMM_SHOW);
    ctx->r[13] = sp;
    return ok;
}


/* a game call in which the thread stopped gives 0: the override returns at once */
#define SMM_ARM(entry) do { if (!smm_call_arm(ctx, (entry))) return 0; } while (0)

static uint32_t g_smm_draw = 0u;  /* the game draws an image: what it sends is the host's to place */
static uint32_t g_smm_count = 0u; /* the step's images, 0: not drawn here */

/* the pictures of the list just run shown as the display thread (f_00218BC4) shows them, nngx's slots put back */
static int smm_present(Context *ctx, uint32_t rs, uint32_t list, int bottom) {
    const uint32_t idx = mem_read8(ctx, list + 0x22u);
    uint32_t slot[2];
    for (uint32_t w = 0; w < 2u; ++w) slot[w] = mem_read32(ctx, SMM_G_NNGX + 0x14Cu + w * 4u);
    if (!smm_show(ctx, 0x400u, mem_read32(ctx, rs + 0x10u + idx * 4u), mem_read32(ctx, rs + 0x80u + idx * 4u),
                  mem_read32(ctx, rs + 0x18u), mem_read32(ctx, rs + 0x20u))) return 0;
    if (bottom && !smm_show(ctx, 0x401u, mem_read32(ctx, rs + 0x48u + idx * 4u), 0u,
                  mem_read32(ctx, rs + 0x50u), mem_read32(ctx, rs + 0x58u))) return 0;
    for (uint32_t w = 0; w < 2u; ++w) mem_write32(ctx, SMM_G_NNGX + 0x14Cu + w * 4u, slot[w]);
    ctx->r[0] = 5u;
    ctx->r[12] = 54u;
    ctx->host->svc(ctx, 0xF0u);
    return 1;
}

/* What the draw itself moves on, put back after each added image so that the step's last draw starts as the console's:
 * - the world's (0x0068BF2C) nine batches of sprites, +0x17C8, 0x190 bytes each: their cursors, the draw writing its
 *   own commands after the step's (+0x74..+0x17C; the next step turns the two buffers, f_004A4610);
 * - which of its two lists the world's objects are written in (f_004A6FA4: [+0x14C]+0xD0);
 * - which of its two lists the background is written in (f_004AAC24: [[0x0068D55C]+0x18]+0x2024) */
typedef struct { uint32_t world, objects, ground, batch[9][66], turn[2]; } SmmTurns;
static void smm_turns_keep(Context *ctx, SmmTurns *t) {
    const uint32_t ground = mem_read32(ctx, 0x0068D55Cu);
    t->world = mem_read32(ctx, 0x0068BF2Cu);
    t->objects = t->world ? mem_read32(ctx, t->world + 0x14Cu) : 0u;
    t->ground = ground ? mem_read32(ctx, ground + 0x18u) : 0u;
    for (uint32_t b = 0; t->world && b < 9u; ++b)
        for (uint32_t w = 0; w < 66u; ++w) t->batch[b][w] = mem_read32(ctx, t->world + 0x17C8u + b * 0x190u + 0x74u + w * 4u);
    if (t->objects) t->turn[0] = mem_read8(ctx, t->objects + 0xD0u);
    if (t->ground) t->turn[1] = mem_read32(ctx, t->ground + 0x2024u);
}
static void smm_turns_back(Context *ctx, const SmmTurns *t) {
    for (uint32_t b = 0; t->world && b < 9u; ++b)
        for (uint32_t w = 0; w < 66u; ++w) mem_write32(ctx, t->world + 0x17C8u + b * 0x190u + 0x74u + w * 4u, t->batch[b][w]);
    if (t->objects) mem_write8(ctx, t->objects + 0xD0u, (uint8_t)t->turn[0]);
    if (t->ground) mem_write32(ctx, t->ground + 0x2024u, t->turn[1]);
}

/* A matrix sent from a copy on the stack has no address of its own: named by the call that sends it and its rank among
 * that call's in this image. shortcut: only for sites sending one or two an image (seen: two, in the editor); one sending
 * a matrix per object needs the object's name, as f_00211734's below, or one coming in shifts all the next. */
enum { SMM_CALLS = 64 };
static uint32_t g_smm_gen = 0u; /* the image's number: the ranks start again at each */
static uint32_t smm_stack_name(uint32_t lr) {
    static uint32_t at[SMM_CALLS], gen[SMM_CALLS], n[SMM_CALLS];
    for (uint32_t h = 0; h < SMM_CALLS; ++h) {
        if (at[h] && at[h] != lr) continue;
        if (gen[h] != g_smm_gen) at[h] = lr, gen[h] = g_smm_gen, n[h] = 0u;
        return ((lr * 0x9E3779B1u) ^ (++n[h] * 0x85EBCA77u)) | 1u;
    }
    return 0u;
}

/* values the game reads where they are: placed until smm_put_back(), followed by their address, or by name when given */
enum { SMM_COLOURS = 1u, SMM_FLOATS = 2u };
static void smm_place(Context *ctx, uint32_t at, uint32_t words, uint32_t kind, uint32_t name) {
    uint32_t keep[4];
    for (uint32_t w = 0; w < 4u; ++w) keep[w] = ctx->r[w];
    ctx->r[0] = at, ctx->r[1] = words, ctx->r[2] = kind | (name ? 0x100u : 0u), ctx->r[3] = name;
    ctx->r[12] = 82u;
    ctx->host->svc(ctx, 0xF0u);
    for (uint32_t w = 0; w < 4u; ++w) ctx->r[w] = keep[w];
}
static void smm_put_back(Context *ctx) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    ctx->r[12] = 69u;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1;
}
/* A sprite's or the camera's matrix on whole pixels (no turn, whole numbers)? The host keeps such a one on whole pixels
 * between two steps, and the world, walking a pixel a step or less, would move at the steps only. */
static int smm_whole(Context *ctx, uint32_t at) {
    for (uint32_t w = 0; w < 11u; ++w) {
        const union { uint32_t u; float f; } v = {mem_read32(ctx, at + w * 4u)};
        if (w % 5u && w % 4u != 3u ? v.u << 1 != 0u : !(v.f > -1e6f && v.f < 1e6f) || v.f != (float)(int32_t)v.f) return 0;
    }
    return mem_read32(ctx, at) << 1 != 0u;
}
/* a place of the list put on the pixels of the image drawn (CTRN_SCALE times the console's), no finer: between them, the
 * tiles' edges would show their neighbours' colours */
static void smm_to_pixel(Context *ctx, uint32_t at) {
    static float scale = 0.0f;
    if (scale == 0.0f) scale = getenv("CTRN_SCALE") && atoi(getenv("CTRN_SCALE")) > 1 ? (float)atoi(getenv("CTRN_SCALE")) : 1.0f;
    union { uint32_t u; float f; } v = {mem_read32(ctx, at)};
    const float n = v.f * scale;
    v.f = (float)(int32_t)(n + (n < 0.0f ? -0.5f : 0.5f)) / scale;
    mem_write32(ctx, at, v.u);
}

/* every matrix the game draws with goes through these two (r0 = where in the list, r1 = the matrix, r2 = the header) */
RECOMP_OVERRIDE(0x00118C70) { /* 3x4 */
    if (!g_smm_draw) {
        CALL(RECOMP_ORIGINAL(0x00118C70));
        return;
    }
    const uint32_t to = ctx->r[0], from = ctx->r[1], r3 = ctx->r[3];
    /* from f_00211734 (the objects, the score's signs): named by the object, its caller's r4, pushed first; by rank, a sign
     * coming in (the gauge flashing) sent each of the next ones towards its neighbour's place */
    const uint32_t key = from - (ctx->r[13] - 0x20000u) >= 0x40000u ? 0u
                         : ctx->r[14] == 0x002117ACu ? (mem_read32(ctx, ctx->r[13]) * 0x9E3779B1u) | 1u : smm_stack_name(ctx->r[14]);
    const uint32_t whole = smm_whole(ctx, from) ? mem_read32(ctx, from) : 0u;
    if (whole) mem_write32(ctx, from, whole + 1u); /* no whole number to the host: placed between the pixels */
    ctx->r[3] = key;
    ctx->r[12] = key ? 77u : 71u;
    SVC(0x00118C70u, 0xF0u);
    ctx->r[3] = r3;
    if (whole) mem_write32(ctx, from, whole);
    if (!ctx->r[12]) {
        CALL(RECOMP_ORIGINAL(0x00118C70));
        return;
    }
    if (whole) {
        static const uint8_t word[12] = {4, 3, 2, 0, 8, 7, 6, 5, 12, 11, 10, 9}; /* each number's place in the list */
        for (uint32_t w = 0; w < 11u; ++w)
            if (w % 4u != 3u) mem_write32(ctx, to + word[w] * 4u, mem_read32(ctx, from + w * 4u));
        smm_to_pixel(ctx, to), smm_to_pixel(ctx, to + 20u);
    }
    RETURN_TO(ctx->r[14]);
}
RECOMP_OVERRIDE(0x00118CAC) { /* 4x4 */
    if (g_smm_draw) {
        /* the game makes its projections (a level, its score, the bottom screen) one after the other at one address, by
         * which the host would follow them: followed by who sends them, and given placed from the free end of the stack */
        const uint32_t from = ctx->r[1], copy = ctx->r[13] - 0x40u;
        smm_place(ctx, from, 16u, SMM_FLOATS, ((ctx->r[14] * 0x9E3779B1u) ^ from) | 1u);
        for (uint32_t w = 0; w < 16u; ++w) mem_write32(ctx, copy + w * 4u, mem_read32(ctx, from + w * 4u));
        smm_put_back(ctx);
        ctx->r[1] = copy;
        ctx->r[12] = 22u;
        SVC(0x00118CACu, 0xF0u);
        ctx->r[1] = from;
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00118CAC));
}

/* the game's code at entry run with what was placed, then back to its caller */
static void smm_placed_call(Context *ctx, uint32_t entry, uint32_t placed) {
    const uint32_t back = ctx->r[14];
    const int done = smm_call_arm(ctx, entry);
    while (placed--) smm_put_back(ctx);
    if (done) RETURN_TO(back);
}

/* a vec4 of a material sent (r2 = where it is read) */
RECOMP_OVERRIDE(0x004BD2AC) {
    if (!g_smm_draw || ctx->r[14] == SMM_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x004BD2AC));
        return;
    }
    const uint32_t from = ctx->r[2];
    smm_place(ctx, from, 4u, SMM_FLOATS, from - (ctx->r[13] - 0x20000u) < 0x40000u ? smm_stack_name(ctx->r[14]) : 0u);
    smm_placed_call(ctx, 0x004BD2ACu, 1u);
}
/* the material of an object of the world (r0): its colours +0x24..+0x54 */
RECOMP_OVERRIDE(0x004A310C) {
    if (!g_smm_draw || ctx->r[14] == SMM_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x004A310C));
        return;
    }
    const uint32_t all = mem_read32(ctx, mem_read32(ctx, mem_read32(ctx, ctx->r[0] + 0x8Cu) + 0x20u));
    smm_place(ctx, all + mem_read16(ctx, mem_read32(ctx, ctx->r[0] + 0x90u)) * 0x158u + 0x24u, 13u, SMM_COLOURS, 0u);
    smm_placed_call(ctx, 0x004A310Cu, 1u);
}

static int smm_virtual(Context *ctx, uint32_t object, uint32_t at) {
    ctx->r[0] = object;
    return smm_call_arm(ctx, mem_read32(ctx, mem_read32(ctx, object) + at));
}

/* a 2D pane drawn (r1): its matrix is at +0x48, its opacity at +0x46, its size at +0x3C, its
 * material's two colours at +0x6C and the places of its textures (x, y, turn, width, height) at [+0x78]; 0: not an
 * image's, or this override's own call */
static int smm_pane(Context *ctx, uint32_t entry) {
    const uint32_t back = ctx->r[14], a0 = ctx->r[0], pane = ctx->r[1];
    if (!g_smm_draw || back == SMM_SENTINEL) return 0;
    ctx->r[0] = pane, ctx->r[1] = 2u, ctx->r[2] = 0x48u, ctx->r[3] = 0x46u;
    const uint32_t tilt = mem_read32(ctx, pane + 0x6Cu), depth = mem_read32(ctx, pane + 0x74u);
    ctx->r[12] = 64u;
    ctx->host->svc(ctx, 0xF0u);
    uint32_t material = 0u, placed = 1u;
    smm_place(ctx, pane + 0x3Cu, 2u, SMM_FLOATS, 0u); /* its width and height */
    /* leaning into the screen (a sign turning over): the host takes such a matrix for a table and leaves it */
    if ((tilt << 1) && tilt == mem_read32(ctx, pane + 0x6Cu) && depth == mem_read32(ctx, pane + 0x74u))
        smm_place(ctx, pane + 0x48u, 12u, SMM_FLOATS, 0u), ++placed;
    int drawn = smm_virtual(ctx, pane, 0x24u); /* how many materials */
    if (drawn && ctx->r[0]) {
        ctx->r[1] = 0u;
        drawn = smm_virtual(ctx, pane, 0x28u);
        if (drawn) material = ctx->r[0];
    }
    if (material) {
        const uint32_t flags = mem_read16(ctx, material + 0x74u), maps = flags & 3u, moves = flags >> 2 & 3u;
        smm_place(ctx, material + 0x6Cu, 2u, SMM_COLOURS, 0u), ++placed;
        if (moves) {
            smm_place(ctx, mem_read32(ctx, material + 0x78u) + maps * 0x20u, moves * 5u, SMM_FLOATS, 0u), ++placed;
            /* f_004C462C keeps the matrices made from them until calc moves them (+0x7C, 8): made again for each image */
            mem_write8(ctx, material + 0x7Cu, mem_read8(ctx, material + 0x7Cu) & 0xF7u);
        }
    }
    ctx->r[0] = a0, ctx->r[1] = pane;
    drawn = drawn && smm_call_arm(ctx, entry);
    const uint32_t result = ctx->r[0];
    while (placed--) smm_put_back(ctx);
    ctx->r[12] = 65u;
    ctx->host->svc(ctx, 0xF0u);
    if (drawn) ctx->r[0] = result, ctx->r[14] = back, ctx->r[15] = back & ~1u, ctx->thumb = back & 1u;
    return 1;
}
RECOMP_OVERRIDE(0x001D2F34) { /* a window */
    if (!smm_pane(ctx, 0x001D2F34u)) CALL(RECOMP_ORIGINAL(0x001D2F34));
}
RECOMP_OVERRIDE(0x001D2F8C) { /* a picture */
    if (!smm_pane(ctx, 0x001D2F8Cu)) CALL(RECOMP_ORIGINAL(0x001D2F8C));
}
RECOMP_OVERRIDE(0x001D2FE4) { /* a text */
    if (!smm_pane(ctx, 0x001D2FE4u)) CALL(RECOMP_ORIGINAL(0x001D2FE4));
}

/* The console's 3D slider at 0: the right eye is not drawn. The flag the draw reads ([rs+0x200]) is put out from the end
 * of the left eye's (f_00218E98) to the start of the bottom screen's (f_00219630), no other code of the game running. */
static uint32_t g_smm_right = 0u;
RECOMP_OVERRIDE(0x00218E98) {
    const uint32_t rs = ctx->r[0];
    if (g_smm_draw && ctx->r[1] == 0x400u && !(mem_read32(ctx, 0x1FF81080u) & 0x7FFFFFFFu)) {
        g_smm_right = mem_read8(ctx, rs + 0x200u);
        mem_write8(ctx, rs + 0x200u, 0u);
    }
    CALL(RECOMP_ORIGINAL(0x00218E98));
}
RECOMP_OVERRIDE(0x00219630) {
    if (g_smm_right && ctx->r[1] == 0x401u) mem_write8(ctx, ctx->r[0] + 0x200u, (uint8_t)g_smm_right), g_smm_right = 0u;
    CALL(RECOMP_ORIGINAL(0x00219630));
}
/* a fade drawn: a colour over a whole screen, read at where (f_00217A10: fader, screen; f_0021690C: the bottom's own) */
static int smm_fade(Context *ctx, uint32_t entry, uint32_t fader, uint32_t screen) {
    smm_place(ctx, fader + screen * 24u, 1u, SMM_COLOURS, 0u);
    ctx->r[0] = fader, ctx->r[1] = screen;
    const int done = smm_call_arm(ctx, entry);
    smm_put_back(ctx);
    return done;
}
RECOMP_OVERRIDE(0x00217A10) {
    const uint32_t back = ctx->r[14];
    if (!g_smm_draw || back == SMM_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00217A10));
        return;
    }
    if (smm_fade(ctx, 0x00217A10u, ctx->r[0], ctx->r[1])) RETURN_TO(back);
}
RECOMP_OVERRIDE(0x0021690C) {
    const uint32_t back = ctx->r[14];
    if (!g_smm_draw || back == SMM_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x0021690C));
        return;
    }
    if (smm_fade(ctx, 0x0021690Cu, ctx->r[0], 0u)) RETURN_TO(back);
}

/* The save's check at start-up ("Acces a la carte SD"), a step of its scene (r0). It leaves once its bar is full, the bar
 * following the number of the last course read (+0x45C, of 219), looked at once a step. The console reads less than one
 * a step; here several are, the last ones could go unseen and the bar stay at 99 % for ever. All read (+0x460 = 3): full. */
RECOMP_OVERRIDE(0x00150AC0) {
    const uint32_t scene = ctx->r[0];
    if (mem_read8(ctx, scene + 0x450u) == 0xEu && mem_read32(ctx, scene + 0x460u) == 3u) mem_write32(ctx, scene + 0x45Cu, 219u);
    CALL(RECOMP_ORIGINAL(0x00150AC0));
}

/* f_00138E60 without its end (the scene's vt+0x60: the list run, the next step's buffers): both screens drawn into the
 * render system's current list, its commands closed */
static int smm_draw(Context *ctx, uint32_t scene, uint32_t rs) {
    const uint32_t fade = mem_read32(ctx, 0x00691AF4u), top2 = mem_read32(ctx, 0x0068BCDCu);
    if (!smm_virtual(ctx, scene, 0x4Cu)) return 0;
    ctx->r[0] = rs, ctx->r[1] = 0x400u, ctx->r[2] = 0u;
    SMM_ARM(0x00219630u);
    if (!smm_virtual(ctx, scene, 0x50u) || !smm_virtual(ctx, scene, 0x54u)) return 0;
    if (!smm_fade(ctx, 0x00217A10u, fade, 0u)) return 0;
    ctx->r[0] = rs, ctx->r[1] = 0x400u;
    SMM_ARM(0x00218E98u);
    if (mem_read8(ctx, rs + 0x200u)) { /* the right eye */
        ctx->r[0] = rs, ctx->r[1] = 0x410u, ctx->r[2] = 0u;
        SMM_ARM(0x00219630u);
        if (!smm_virtual(ctx, scene, 0x58u)) return 0;
        if (!smm_fade(ctx, 0x00217A10u, fade, 0u)) return 0;
        ctx->r[0] = rs, ctx->r[1] = 0x410u;
        SMM_ARM(0x00218E98u);
    }
    if (!ctrn_bottom_every()) { /* left out: the host shows the last one made */
        if (g_smm_right) mem_write8(ctx, rs + 0x200u, (uint8_t)g_smm_right), g_smm_right = 0u;
        return 1;
    }
    ctx->r[0] = rs, ctx->r[1] = 0x401u, ctx->r[2] = 0u;
    SMM_ARM(0x00219630u);
    if (!smm_virtual(ctx, scene, 0x5Cu)) return 0;
    if (!smm_fade(ctx, 0x00217A10u, fade, 1u)) return 0;
    if (top2 && !smm_fade(ctx, 0x0021690Cu, top2, 0u)) return 0;
    ctx->r[0] = rs, ctx->r[1] = 0x401u;
    SMM_ARM(0x00218E98u);
    return 1;
}

/* The textures of the animated tiles turned to their next picture (requests 4, copies into their atlas) are left out of an
 * added image's list: they come in the middle of it, and the console draws the shadows before, with the pictures of the
 * step before. Done at the step's last image only, as on the console. Those from or to the video memory stay: a picture
 * drawn once and kept (a course's thumbnail), that the next draw does not ask for again. */
static void smm_no_copies(Context *ctx, uint32_t cl) {
    const uint32_t req = mem_read32(ctx, cl + 0x18u), n = mem_read32(ctx, cl + 0x20u);
    uint32_t kept = 0u;
    for (uint32_t q = 0; q < n && q < 0x200u; ++q) {
        if ((mem_read32(ctx, req + q * 28u) & 0xFFu) == 4u && mem_read32(ctx, req + q * 28u + 4u) < 0x1F000000u && mem_read32(ctx, req + q * 28u + 8u) < 0x1F000000u) continue;
        for (uint32_t w = 0; w < 7u && kept != q; ++w) mem_write32(ctx, req + kept * 28u + w * 4u, mem_read32(ctx, req + q * 28u + w * 4u));
        ++kept;
    }
    mem_write32(ctx, cl + 0x20u, kept);
}

/* the draw of a step (r0 = the scene, its vt+0x6C, called by the main loop only) */
RECOMP_OVERRIDE(0x00138E60) {
    const uint32_t scene = ctx->r[0], saved_lr = ctx->r[14];
    const uint32_t cl = mem_read32(ctx, SMM_G_NNGX + 0x9Cu), owner = mem_read32(ctx, 0x00691AF0u);
    const uint32_t rs = owner ? mem_read32(ctx, owner + 0x14u) : 0u, list = rs ? mem_read32(ctx, rs + 0x23Cu) : 0u;
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];
    if (saved_lr == SMM_SENTINEL) { /* the step's last image, called below */
        CALL(RECOMP_ORIGINAL(0x00138E60));
        return;
    }
    g_smm_count = 0u;
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00138E60u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (!enabled || saved_lr != 0x00104424u || !cl || !list || !mem_read32(ctx, rs + 0x1FCu)) {
        ctx->r[0] = scene, ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00138E60));
        return;
    }
    ctx->r[0] = 12u; /* the game draws every image, one per refresh of the display, each value placed as it is sent */
    ctx->r[12] = 51u;
    SVC(0x00138E60u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    if (!ctrn_bottom_every()) {
        ctx->r[12] = 75u;
        SVC(0x00138E60u, 0xF0u);
    }
    if (!smm_call_arm(ctx, SMM_WAIT)) return; /* a list still running, sent while the mode was off */
    SmmTurns turns;
    if (count > 1u) smm_turns_keep(ctx, &turns);
    for (uint32_t sub = 0; sub < count; ++sub) {
        ++g_smm_gen;
        ctx->r[0] = sub, ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x00138E60u, 0xF0u);
        if (ctx->r[1]) break; /* the step's last image: the game's own draw, below */
        g_smm_draw = 1u;
        const int drawn = smm_draw(ctx, scene, rs);
        g_smm_draw = 0u;
        if (!drawn) return;
        /* run as f_00107EB8 does, waited for and emptied as f_00105890 does at the next step */
        ctx->r[0] = mem_read32(ctx, list);
        if (!smm_call_arm(ctx, 0x0010C6D0u)) return;
        smm_no_copies(ctx, mem_read32(ctx, SMM_G_NNGX + 0x9Cu));
        if (!smm_call_arm(ctx, SMM_RUN) || !smm_call_arm(ctx, SMM_WAIT)) return;
        ctx->r[12] = 53u;
        SVC(0x00138E60u, 0xF0u);
        if (!smm_call_arm(ctx, 0x00108B84u) || !smm_call_arm(ctx, 0x0010894Cu)) return;
        smm_turns_back(ctx, &turns);
        if (!smm_present(ctx, rs, list, ctrn_bottom_every())) return;
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x00138E60u, 0xF0u);
        if (ctx->r[2] && sub + 1u < count - 1u) sub = count - 2u;
    }
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    g_smm_count = count;
    g_smm_draw = 1u;
    ctx->r[0] = scene;
    const int drawn = smm_call_arm(ctx, 0x00138E60u);
    g_smm_draw = 0u;
    if (!drawn) return;
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist() by f_00107EB8 (r4 = the render system): the step's last image, its own list */
RECOMP_OVERRIDE(0x0010C90C) {
    const uint32_t saved_lr = ctx->r[14], rs = ctx->r[4];
    if (!g_smm_count || saved_lr != SMM_RENDER_RUN_LR) {
        CALL(RECOMP_ORIGINAL(0x0010C90C));
        return;
    }
    uint32_t keep[9];
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];
    g_smm_count = 0u;
    if (!smm_call_arm(ctx, SMM_RUN) || !smm_call_arm(ctx, SMM_WAIT)) return;
    ctx->r[12] = 53u;
    SVC(0x0010C90Cu, 0xF0u);
    if (!smm_present(ctx, rs, mem_read32(ctx, rs + 0x244u), 1)) return;
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}
