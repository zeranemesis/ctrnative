#include "overrides.h"
#include <stdlib.h>
#include <time.h>
#include <string.h>

/* the images' budget (a real window only): the render waits for the display's refresh, then starts the list; the images
 * before the step's own run there, and what the step does after them (its update, its draws, the next render up to its
 * wait) must still fit before the next refresh of the step (30 a second), or the step waits one refresh more (50 ms
 * steps). The time after them is kept (an average of the last steps); an image is made only when it fits too */
static double spr_now_ms(void) { struct timespec t; timespec_get(&t, TIME_UTC); return t.tv_sec * 1000.0 + t.tv_nsec / 1e6; }
static void spr_render_at(double t);
/* an image is begun when this share of its cost still fits before the refresh: the time left over at each step is then
 * half an image less on average (a whole one: 4.2 ms waited a step), the kick at most half an image late, made up at the
 * next step (the refresh's time kept on the display's own grid) */
static const double g_spr_frac = 0.5;
static double g_spr_image = 4.0;
static int g_spr_budget = -1;

/*
 * Super Pokemon Rumble (EUR Rev 1, 0004000000066D00) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * Pokemon Rumble World's engine (Ambrella) over nngx of the 2011 SDK (state 0x007CCB50, Mario Tennis Open's code). One
 * step (f_0024753C, 30 a second): first the render f_001779B8 (waits for the list of the step before at its start,
 * f_00391CAC: nngxWaitCmdlistDone 0x00329E98, return 0x003917BC; the display's refresh waited for; the list drawn at the
 * step before started, f_00391C50: nngxRunCmdlist 0x00329EC4, return 0x0039175C; the lists turned), then the game's
 * update, then the scene's draw f_0045D394 (a virtual call at 0x002479B4, return 0x002479B8) into the bound list.
 * Laid out as Rumble World's (see 0004000000185A00.c): the draw runs once per image shown, the step's own first, the
 * images before it after it in the list, run and shown when the game starts the list. The draw moves nothing on but the
 * trails' turn (f_001A1EF0). Each value is put on its way in the game's memory while it is read (native 51 mode 2): the
 * matrices and vectors by their senders, the effects, the 2D's panes.
 * Before (bench-ref/avant-manques/0004000000066D00.c.avant-redessin-rumble): the finished list replayed (mode 3).
 */

enum {
    SPR_G_NNGX = 0x007CCB50u, SPR_G_SL = 0x006C7000u, SPR_CURSOR = 0x006CB188u, SPR_DRAW = 0x0045CDB4u,
    SPR_DRAW_LR = 0x002479B8u, SPR_KICK_LR = 0x0039175Cu, SPR_WAIT = 0x00329E98u, SPR_WAIT_LR = 0x003917BCu,
    SPR_SENTINEL = 0x00329E94u, SPR_REQS = 64, SPR_REQ_WORDS = 7, SPR_HEADER = 0x60
};

static uint32_t g_spr_shown = 1u; /* the step's own picture shown (at the wait for its run) */
static uint32_t g_spr_inner = 0u; /* the override's own call of the draw: the game's code runs as it is */
static uint32_t g_spr_draw = 0u;  /* the draw is under way: the matrices sent are the host's to place */
static uint32_t g_spr_added = 0u; /* an image before the step's own is being drawn */

static inline int spr_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = SPR_SENTINEL;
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
        if (ctx->r[15] == SPR_SENTINEL && !ctx->thumb) {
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

/* a request of the list as the GPU queue's own (id, its 7 words); 0: not one of the known ones */
static int spr_job(const uint32_t *r, uint32_t *j) {
    for (uint32_t w = 0; w < 8u; ++w) j[w] = 0u;
    switch (r[0] & 0xFFu) {
    case 0u: /* a copy to the GPU's memory (source, destination, size) */
        j[0] = 0x00u, j[1] = r[1], j[2] = r[2], j[3] = r[3];
        return 1;
    case 1u:
        j[0] = 0x01u, j[1] = r[1], j[2] = r[2];
        return 1;
    case 2u:
        j[0] = 0x02u;
        j[1] = r[1], j[2] = r[2], j[3] = r[1] ? r[1] + (r[3] & 0x7FFFFFu) : 0u;
        j[4] = r[4], j[5] = r[5], j[6] = r[4] ? r[4] + (r[6] & 0x7FFFFFu) : 0u;
        j[7] = (r[1] ? 1u | (r[3] >> 23) << 8 : 0u) | (r[4] ? 1u | (r[6] >> 23) << 8 : 0u) << 16;
        return 1;
    case 3u:
        if (r[5] != 8u) return 0;
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = 0x1000u;
        return 1;
    }
    return 0;
}

/* the images before the last, drawn into the list's command buffer past the step's own commands, their requests
 * kept here until the step's list starts */
enum { SPR_IMAGES = 8 };
static uint32_t g_spr_at[SPR_IMAGES], g_spr_end[SPR_IMAGES], g_spr_s1 = 0u, g_spr_first = 0u;
/* room left after the step's scene for what the render writes there (the top screen's end, the bottom screen; some
 * 0x2900 bytes), and after each image for the top screen's end copied */
enum { SPR_RENDER_ROOM = 0x20000u, SPR_TAIL_ROOM = 0x4000u };
static uint32_t g_spr_pending = 0u, g_spr_count = 1u;
/* each image before the step's own drawn at the same place past the render's room (one image's room is all the list
 * needs: with one copy of the scene each, 2 MB held 3 images of a heavy scene, 4 a step shown instead of 5), its
 * commands kept here and put back there before it runs */
static uint8_t *g_spr_kept[SPR_IMAGES];
static uint32_t g_spr_kept_room[SPR_IMAGES];

/* the jobs of an image before the last: its requests, every one but the bottom screen's transfer; 0: not the kind laid
 * out, or no top screen's picture (a loading) */
static uint32_t g_spr_jobs[SPR_REQS][8];
static uint32_t spr_jobs(const uint32_t *reqs, uint32_t n) {
    uint32_t nj = 0u, tops = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = reqs + i * SPR_REQ_WORDS;
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) continue; /* the bottom screen's */
        if (!spr_job(r, g_spr_jobs[nj])) return 0u;
        ++nj;
        tops += top;
    }
    return tops ? nj : 0u;
}

static void spr_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
}

/* What a draw writes into the list, given to the host while the draw is under way: r0 the list's place, r1 the value,
 * r2 its index command. Followed by the address it is read at; a copy on the stack has none: named by the call that
 * sends it and the object it is made from (the register that holds it there; the host numbers a name said again). */
static uint32_t spr_stack_name(Context *ctx) { /* 0: not on the stack */
    const uint32_t lr = ctx->r[14];
    if (ctx->r[1] - (ctx->r[13] - 0x20000u) >= 0x40000u) return 0u;
    const uint32_t of = lr - 0x0020A6B0u < 0x2C0u ? ctx->r[7]   /* a model's matrix and bones */
                      : lr - 0x0020A980u < 0x200u || lr - 0x002123B0u < 0x300u || lr - 0x00231EB0u < 0x600u ? ctx->r[6] /* a light, a material */
                      : ctx->r[4];
    return ((lr * 0x9E3779B1u) ^ (of * 0x85EBCA77u)) | 1u;
}
/* the value put on its way where it lies (native 82), sent, given back (69); 0: not this draw's. Nested calls, not
 * CALL: CALL leaves when a slice ends inside, the 69 skipped */
static int spr_send(Context *ctx, uint32_t entry, uint32_t words) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], back = ctx->r[14];
    if (!g_spr_draw || back == SPR_SENTINEL) return 0;
    const uint32_t name = spr_stack_name(ctx);
    ctx->r[2] = name ? 0x102u : 2u, ctx->r[3] = name;
    spr_host(ctx, 82u, r1, words);
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2;
    if (!spr_call_arm(ctx, entry)) return 1;
    const uint32_t result = ctx->r[0];
    spr_host(ctx, 69u, 0u, 0u);
    ctx->r[0] = result, ctx->r[14] = back;
    return 1;
}
#define SPR_SEND(entry, words) do { \
    const uint32_t back = ctx->r[14]; \
    if (spr_send(ctx, entry, words)) { if (ctx->exit) return; RETURN_TO(back); } \
    CALL(RECOMP_ORIGINAL(entry)); \
} while (0)
/* a matrix that has an address: 1 when the host wrote it */
static int spr_matrix(Context *ctx, uint32_t native) {
    if (!g_spr_draw || ctx->r[14] == SPR_SENTINEL || spr_stack_name(ctx)) return 0;
    ctx->r[3] = 0u;
    ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
    return ctx->r[12] != 0;
}
RECOMP_OVERRIDE(0x002F2FA8) { /* a 3x4 matrix */
    if (spr_matrix(ctx, 21u)) RETURN_TO(ctx->r[14]);
    SPR_SEND(0x002F2FA8, 12u);
}
RECOMP_OVERRIDE(0x002F302C) { /* a 4x4 one */
    if (spr_matrix(ctx, 22u)) RETURN_TO(ctx->r[14]);
    SPR_SEND(0x002F302C, 16u);
}
RECOMP_OVERRIDE(0x002F2F70) { /* a bone of a palette */
    if (spr_matrix(ctx, 27u)) RETURN_TO(ctx->r[14]);
    SPR_SEND(0x002F2F70, 12u);
}
RECOMP_OVERRIDE(0x002F2EE8) { SPR_SEND(0x002F2EE8, 4u); } /* a vec4, two, a vec3 */
RECOMP_OVERRIDE(0x002F2F1C) { SPR_SEND(0x002F2F1C, 8u); }
RECOMP_OVERRIDE(0x002F3078) { SPR_SEND(0x002F3078, 3u); }

/* the value at r0 (r1 words) put on its way, to give back by a 69 */
static void spr_place(Context *ctx, uint32_t at, uint32_t words, uint32_t kind) {
    ctx->r[2] = kind;
    spr_host(ctx, 82u, at, words);
}
/* the function itself, with what was placed for it (native 68 or 82) given back after */
static void spr_around(Context *ctx, uint32_t entry, const uint32_t *args, uint32_t placed) {
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = args[i];
    if (!spr_call_arm(ctx, entry)) return;
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    while (placed--) spr_host(ctx, 69u, 0u, 0u);
    ctx->r[0] = r0, ctx->r[1] = r1;
    RETURN_TO(args[4]);
}
#define SPR_ARGS const uint32_t args[5] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3], ctx->r[14]}
#define SPR_OWN(entry) if (!g_spr_draw || ctx->r[14] == SPR_SENTINEL) { CALL(RECOMP_ORIGINAL(entry)); return; }

/* the effects' lists sent with the camera (r1 its projection, r2 its view) */
static void spr_camera(Context *ctx, uint32_t entry) {
    SPR_ARGS;
    ctx->r[2] = args[1];
    spr_host(ctx, 68u, 0u, 4u);
    ctx->r[2] = args[2];
    spr_host(ctx, 68u, 0u, 3u);
    spr_around(ctx, entry, args, 2u);
}
RECOMP_OVERRIDE(0x001BA724) { SPR_OWN(0x001BA724) spr_camera(ctx, 0x001BA724u); }
RECOMP_OVERRIDE(0x001BC58C) { SPR_OWN(0x001BC58C) spr_camera(ctx, 0x001BC58Cu); }
RECOMP_OVERRIDE(0x00394508) { SPR_OWN(0x00394508) spr_camera(ctx, 0x00394508u); }

/* an effect of particles (r0): its size, phase and colour, its turn, its tint, its axes; then each particle of its list
 * (+0x28: nodes of a ring, +0x10 dead): its size and its place */
RECOMP_OVERRIDE(0x001C4504) {
    SPR_OWN(0x001C4504)
    SPR_ARGS;
    const uint32_t ring = mem_read32(ctx, args[0] + 0x28u);
    uint32_t placed = 4u, n = 0u;
    spr_place(ctx, args[0] + 0x4Cu, 6u, 2u);
    spr_place(ctx, args[0] + 0x68u, 1u, 2u);
    spr_place(ctx, args[0] + 0x6Cu, 4u, 2u);
    spr_place(ctx, args[0] + 0x88u, 12u, 2u);
    for (uint32_t p = ring && mem_read32(ctx, args[0] + 0x2Cu) ? mem_read32(ctx, ring) : ring; p != ring && n < 1024u; p = mem_read32(ctx, p), ++n) {
        if (mem_read8(ctx, p + 0x10u)) continue;
        spr_place(ctx, p + 0x8u, 1u, 2u);
        spr_place(ctx, p + 0x14u, 4u, 2u);
        placed += 2u;
    }
    spr_around(ctx, 0x001C4504u, args, placed);
}
/* an effect of cubes (r0; r1 the view): its scale, its place (a 3x4 matrix), and the view */
RECOMP_OVERRIDE(0x003655F8) {
    SPR_OWN(0x003655F8)
    SPR_ARGS;
    const uint32_t node = mem_read32(ctx, args[0] + 0x100u), m = node ? mem_read32(ctx, node + 0x18u) : 0u;
    spr_place(ctx, args[0] + 0x50u, 3u, 2u);
    if (m) ctx->r[2] = m, spr_host(ctx, 68u, 0u, 3u);
    spr_around(ctx, 0x003655F8u, args, m ? 2u : 1u);
}

/* A trail (r0): its points (+0xC to +0x10, 12 bytes each, the newest last), width, colour. It writes its vertices at each
 * draw (20 bytes each, +0x1C) in one half of two, the other one the next time (+0x28): an image before the step's own
 * leaves the turn as the step's own draw had it, so all write the half the step's own does not use; what each wrote is
 * kept, and put back before its list runs. */
enum { SPR_TRAILS = 64, SPR_TRAIL_BYTES = 0x20000 };
struct spr_trails { uint32_t n, used, at[SPR_TRAILS], len[SPR_TRAILS]; uint8_t bytes[SPR_TRAIL_BYTES]; };
static struct spr_trails g_spr_trails[SPR_IMAGES];
RECOMP_OVERRIDE(0x001A1D94) {
    SPR_OWN(0x001A1D94)
    SPR_ARGS;
    const uint32_t t = args[0], from = mem_read32(ctx, t + 0xCu), n = (mem_read32(ctx, t + 0x10u) - from) / 12u;
    const uint32_t turn = mem_read32(ctx, t + 0x28u);
    uint32_t placed = 1u;
    spr_place(ctx, t + 0x30u, 1u, 2u);
    spr_place(ctx, t + 0x38u, 4u, 2u), ++placed;
    for (uint32_t i = 0; i < n && n <= 256u; ++i, ++placed) {
        ctx->r[3] = t ^ (n - i) * 0x9E3779B1u; /* followed by how far from the newest: a point itself does not move */
        spr_place(ctx, from + i * 12u, 3u, 0x102u);
    }
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = args[i];
    if (!spr_call_arm(ctx, 0x001A1D94u)) return;
    while (placed--) spr_host(ctx, 69u, 0u, 0u);
    if (g_spr_added && n >= 2u) {
        struct spr_trails *v = &g_spr_trails[g_spr_pending];
        const uint32_t at = mem_read32(ctx, t + 0x1Cu) + mem_read32(ctx, t + 0x28u) * mem_read32(ctx, t + 0x2Cu) * 20u, len = n * 40u;
        if (v->n < SPR_TRAILS && v->used + len <= SPR_TRAIL_BYTES) {
            memcpy(v->bytes + v->used, mem_read_span(ctx, at, len), len);
            v->at[v->n] = at, v->len[v->n++] = len, v->used += len;
        }
        mem_write32(ctx, t + 0x28u, turn);
    }
    RETURN_TO(args[4]);
}
static void spr_quiet(Context *ctx, uint32_t scratch, uint32_t w0, uint32_t w1, uint32_t w2) {
    for (uint32_t w = 3; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, 0u);
    mem_write32(ctx, scratch, w0), mem_write32(ctx, scratch + 4u, w1), mem_write32(ctx, scratch + 8u, w2);
    spr_host(ctx, 80u, scratch, 0u);
}
static void spr_trails_back(Context *ctx, uint32_t k, uint32_t scratch) {
    const struct spr_trails *v = &g_spr_trails[k];
    if (!v->n) return;
    spr_quiet(ctx, scratch, 0x101u, 0u, 0u); /* the lists before it done with them */
    for (uint32_t b = 0, o = 0; b < v->n; o += v->len[b++]) {
        memcpy(mem_write_span(ctx, v->at[b], v->len[b]), v->bytes + o, v->len[b]);
        if (v->at[b] - 0x14000000u < 0x08000000u) /* FlushDataCache: the GPU's copy taken again */
            spr_quiet(ctx, scratch, 0x108u, 0x20000000u + (v->at[b] - 0x14000000u), v->len[b]);
    }
}

/* A 2D pane drawn (nw::lyt; r0 = the pane: its size at +0x48, its matrix at +0x80, its opacity at +0xB5), by its kind:
 * the colours of its corners, its material's seven from the material's +0x10, a text's two and its letters' two. The
 * texture places (n vec4s) are worked out from the material inside the draw that first needs them: noted after the
 * step's own image, placed in the others. */
static void spr_pane(Context *ctx, uint32_t entry, uint32_t colours, uint32_t n_colours, uint32_t material, uint32_t uv) {
    SPR_ARGS;
    const uint32_t pane = args[0];
    uint32_t place[3], placed = 2u, still = 1u;
    for (uint32_t i = 0; i < 3u; ++i) place[i] = mem_read32(ctx, pane + 0x8Cu + i * 0x10u);
    ctx->r[2] = 0x80u, ctx->r[3] = 0xB5u;
    spr_host(ctx, 64u, pane, 2u);
    /* a matrix that turns too far in a step the host leaves as it is: its place moves all the same */
    for (uint32_t i = 0; i < 3u; ++i) still &= place[i] == mem_read32(ctx, pane + 0x8Cu + i * 0x10u);
    for (uint32_t i = 0; still && i < 3u; ++i) spr_place(ctx, pane + 0x8Cu + i * 0x10u, 1u, 2u), ++placed;
    spr_place(ctx, pane + 0x48u, 2u, 2u);
    spr_place(ctx, pane + colours, n_colours, 1u);
    const uint32_t mat = material ? mem_read32(ctx, pane + material) : 0u;
    if (mat) spr_place(ctx, mat + 0x10u, 7u, 1u), ++placed;
    const uint32_t letters = material ? 0u : mem_read32(ctx, pane + 0x100u);
    if (letters) spr_place(ctx, letters + 0x10u, 2u, 1u), ++placed;
    const uint32_t n_uv = uv ? mem_read32(ctx, pane + uv) : 0u;
    if (n_uv && n_uv <= 16u && g_spr_added) spr_place(ctx, pane + uv + 4u, n_uv * 4u, 2u), ++placed;
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = args[i];
    if (!spr_call_arm(ctx, entry)) return;
    const uint32_t made = uv && !g_spr_added ? mem_read32(ctx, pane + uv) : 0u;
    if (made && made <= 16u) spr_place(ctx, pane + uv + 4u, made * 4u, 2u), ++placed;
    while (placed--) spr_host(ctx, 69u, 0u, 0u);
    spr_host(ctx, 65u, 0u, 0u);
    RETURN_TO(args[4]);
}
RECOMP_OVERRIDE(0x00434CA0) { SPR_OWN(0x00434CA0) spr_pane(ctx, 0x00434CA0u, 0x13Cu, 4u, 0x138u, 0xD4u); } /* a picture */
RECOMP_OVERRIDE(0x00435044) { SPR_OWN(0x00435044) spr_pane(ctx, 0x00435044u, 0xD8u, 2u, 0u, 0u); } /* a text */
RECOMP_OVERRIDE(0x00433F84) { SPR_OWN(0x00433F84) spr_pane(ctx, 0x00433F84u, 0x148u, 4u, 0x168u, 0xD4u); } /* a window */

/* f_002FCE3C(scene, ...): a scene's objects drawn; it keeps where in the list its commands begin and end (+0xC8,
 * +0xCC: the game's cursor), which the game reads after. An image before the step's own leaves them as they were:
 * pointing into that image, the step's own picture came out other (the town's neon sign) */
RECOMP_OVERRIDE(0x002FC95C) {
    if (!g_spr_added || ctx->r[14] == SPR_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x002FC95C));
        return;
    }
    const uint32_t scene = ctx->r[0], c8 = mem_read32(ctx, scene + 0xC8u), cc = mem_read32(ctx, scene + 0xCCu), back = ctx->r[14];
    if (!spr_call_arm(ctx, 0x002FC95Cu)) return; /* not CALL: it leaves when a slice ends inside */
    mem_write32(ctx, scene + 0xC8u, c8), mem_write32(ctx, scene + 0xCCu, cc);
    RETURN_TO(back);
}

/* the scene's draw (f_0010B4B0 calls it at 0x0010B54C) */
RECOMP_OVERRIDE(0x0045CDB4) {
    const uint32_t a0 = ctx->r[0], saved_lr = ctx->r[14];
    if (g_spr_inner || saved_lr != SPR_DRAW_LR) {
        CALL(RECOMP_ORIGINAL(0x0045CDB4));
        return;
    }
    const uint32_t sl = mem_read32(ctx, SPR_G_SL);
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0045CDB4u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[14] = saved_lr;
    const uint32_t list = mem_read32(ctx, SPR_G_NNGX + 0x9Cu);
    if (!enabled || !sl || (int32_t)mem_read32(ctx, sl) < 1 || !list) {
        CALL(RECOMP_ORIGINAL(0x0045CDB4));
        return;
    }

    /* the step before's list waited for and its picture shown before this step's images begin (the game waits for it in
     * the frame end, after this draw): the host reads that list as the step's last, not as one of this step's images */
    if (!g_spr_shown) {
        g_spr_shown = 1u;
        if (!spr_call_arm(ctx, SPR_WAIT)) return;
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0045CDB4u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0045CDB4u, 0xF0u);
    }
    ctx->r[0] = 2u; /* the game draws each image: each value followed by where it is read */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x0045CDB4u, 0xF0u);
    const uint32_t count = ctx->r[0] ? (ctx->r[0] < SPR_IMAGES ? ctx->r[0] : SPR_IMAGES) : 1u;

    /* the step's own image first, drawn where the console draws it */
    ctx->r[0] = count - 1u;
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x0045CDB4u, 0xF0u);
    const uint32_t base = mem_read32(ctx, list + 4u), s0 = mem_read32(ctx, SPR_CURSOR) - base;
    g_spr_inner = 1u, g_spr_draw = 1u;
    ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
    if (!spr_call_arm(ctx, SPR_DRAW)) return;
    g_spr_draw = 0u, g_spr_inner = 0u;

    /* the images before it: each the list's start (what was written before the draw) copied, then its scene drawn,
     * past where the render goes on writing the step's list (its top screen's end, the bottom screen); all put back
     * as the step's own draw left it */
    uint32_t header[SPR_HEADER / 4u];
    for (uint32_t w = 0; w < SPR_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t cursor = mem_read32(ctx, SPR_CURSOR), room = header[2], own_n = header[8];
    const uint8_t n11 = mem_read8(ctx, SPR_G_NNGX + 0x11u), n12 = mem_read8(ctx, SPR_G_NNGX + 0x12u),
                  n18 = mem_read8(ctx, SPR_G_NNGX + 0x18u);
    g_spr_s1 = cursor - base;
    uint32_t at = (g_spr_s1 + SPR_RENDER_ROOM + 0xFFu) & ~0xFFu;
    g_spr_first = at;
    g_spr_pending = 0u, g_spr_count = count;
    for (uint32_t sub = 0; sub + 1u < count && s0 < 0x10000u && at + s0 + g_spr_s1 + SPR_TAIL_ROOM < room; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x0045CDB4u, 0xF0u);
        for (uint32_t o = 0; o < s0; o += 4u) mem_write32(ctx, base + at + o, mem_read32(ctx, base + o));
        mem_write32(ctx, list + 0xCu, at + s0), mem_write32(ctx, list + 0x14u, at);
        mem_write32(ctx, SPR_CURSOR, base + at + s0);
        g_spr_trails[g_spr_pending].n = g_spr_trails[g_spr_pending].used = 0u;
        g_spr_inner = 1u, g_spr_draw = 1u, g_spr_added = 1u;
        ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
        const int ok = spr_call_arm(ctx, SPR_DRAW);
        g_spr_draw = 0u, g_spr_inner = 0u, g_spr_added = 0u;
        if (!ok) return;
        const uint32_t end = mem_read32(ctx, SPR_CURSOR) - base, n = mem_read32(ctx, list + 0x20u);
        mem_write32(ctx, list + 0x20u, own_n);
        mem_write8(ctx, SPR_G_NNGX + 0x11u, n11), mem_write8(ctx, SPR_G_NNGX + 0x12u, n12), mem_write8(ctx, SPR_G_NNGX + 0x18u, n18);
        if (n != own_n || end <= at + s0 || end + SPR_TAIL_ROOM >= room || (end & 7u))
            break; /* a draw that made requests of its own, or past the list: the images before the last left out */
        const uint32_t bytes = end - at;
        if (g_spr_kept_room[g_spr_pending] < bytes) {
            uint8_t *more = (uint8_t *)realloc(g_spr_kept[g_spr_pending], bytes);
            if (!more) break;
            g_spr_kept[g_spr_pending] = more, g_spr_kept_room[g_spr_pending] = bytes;
        }
        memcpy(g_spr_kept[g_spr_pending], mem_read_span(ctx, base + at, bytes), bytes);
        g_spr_at[g_spr_pending] = at, g_spr_end[g_spr_pending++] = end;
    }
    for (uint32_t w = 0; w < SPR_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
    mem_write32(ctx, SPR_CURSOR, cursor);
    mem_write8(ctx, SPR_G_NNGX + 0x11u, n11), mem_write8(ctx, SPR_G_NNGX + 0x12u, n12), mem_write8(ctx, SPR_G_NNGX + 0x18u, n18);
    ctx->r[0] = count - 1u; /* the host told again: the step's own image is the one under way */
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x0045CDB4u, 0xF0u);
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist(): the step's list started by the frame end (return 0x001292C8), past the game's wait for the display's
 * refresh: the images before the step's last run and shown first, then the step's own, its picture shown at the wait
 * for it */
/* the images before the step's own, run where the step's work is done and the render waits for the display's refresh
 * (f_00119240 called at 0x00177C40, the step's list already made): up to the refresh, the time left known instead of
 * guessed. The order shown is the same (the step before's own picture, these, then this step's own) */
static void spr_images(Context *ctx, double deadline) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12], saved_lr = ctx->r[14], r15 = ctx->r[15];
    const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
    uint32_t pending = g_spr_pending;
    g_spr_pending = 0u;
    /* the step's list as the render made it: its first request the top screen's commands from the list's start
     * (the scene, then what the render wrote after it), then the top screen's transfers */
    const uint32_t list = mem_read32(ctx, SPR_G_NNGX + 0x9Cu);
    const uint32_t n = list ? mem_read32(ctx, list + 0x20u) : 0u, arr = list ? mem_read32(ctx, list + 0x18u) : 0u;
    const uint32_t base = list ? mem_read32(ctx, list + 4u) : 0u, used = list ? mem_read32(ctx, list + 0xCu) : 0u;
    uint32_t reqs[SPR_REQS * SPR_REQ_WORDS];
    for (uint32_t k = 0; k < n && n <= SPR_REQS; ++k)
        for (uint32_t w = 0; w < SPR_REQ_WORDS; ++w) reqs[k * SPR_REQ_WORDS + w] = mem_read32(ctx, arr + (k * SPR_REQ_WORDS + w) * 4u);
    /* the top screen's commands: first, or after the copies to the GPU's memory of a step that sends new textures (an
     * area entered: its images were all left out, a hole of 35 ms) */
    uint32_t f = 0u;
    while (f < n && n <= SPR_REQS && (reqs[f * SPR_REQ_WORDS] & 0xFFu) == 0u) ++f;
    const uint32_t top_end = n && n <= SPR_REQS && f < n && (reqs[f * SPR_REQ_WORDS] & 0xFFu) == 1u &&
                             reqs[f * SPR_REQ_WORDS + 1u] == base ? reqs[f * SPR_REQ_WORDS + 2u] : 0u;
    if (!top_end || top_end < g_spr_s1 || top_end - g_spr_s1 > SPR_TAIL_ROOM - 8u || used > g_spr_first ||
        mem_read32(ctx, list + 0x2Cu) != 0x300u)
        pending = 0u; /* not laid out as this game's, or the render wrote over the images: the step is one image */
    if (g_spr_budget < 0) g_spr_budget = getenv("CTRN_FIXED_STEP") ? 0 : 1;
    /* those copies first, once: the images draw with what they send, as the step's own does (its list sends them again) */
    for (uint32_t q = 0; q < f && pending; ++q) {
        spr_job(reqs + q * SPR_REQ_WORDS, g_spr_jobs[0]);
        for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_spr_jobs[0][w]);
        ctx->r[0] = scratch;
        ctx->r[12] = 80u;
        SVC(0x00329EC4u, 0xF0u);
    }
    for (uint32_t k = 0; k < pending; ++k) {
        /* the more urgent threads woken meanwhile run first, as on the console where the sound thread has its own
         * core: held up for the 15 to 20 ms of these images, it missed audio frames, its stream then added a
         * buffer still queued (a list closed on itself at 0x0014F128, thread 107 turning there forever) */
        ctx->host->svc(ctx, 0xFFu);
        if (ctx->exit) return;
        const double ti = spr_now_ms();
        if (g_spr_budget && ti + g_spr_image * g_spr_frac > deadline) { g_spr_image *= 0.98; break; } /* late: straight to the step's own image (the cost thought a little lower, so that one spike does not stop them all) */
        /* the image's list: its start and scene, then the top screen's end copied (8 bytes of nothing before it
         * when its size would not be a multiple of 16) */
        uint32_t end = g_spr_end[k];
        memcpy(mem_write_span(ctx, base + g_spr_at[k], end - g_spr_at[k]), g_spr_kept[k], end - g_spr_at[k]);
        if ((end - g_spr_at[k] + top_end - g_spr_s1) & 8u) mem_write32(ctx, base + end, 0u), mem_write32(ctx, base + end + 4u, 0u), end += 8u;
        for (uint32_t o = g_spr_s1; o < top_end; o += 4u) mem_write32(ctx, base + end + o - g_spr_s1, mem_read32(ctx, base + o));
        uint32_t mine[SPR_REQS * SPR_REQ_WORDS], m = 0u;
        for (uint32_t w = 0; w < SPR_REQ_WORDS; ++w) mine[w] = reqs[f * SPR_REQ_WORDS + w];
        mine[1] = base + g_spr_at[k], mine[2] = end + top_end - g_spr_s1 - g_spr_at[k];
        for (uint32_t q = f + 1u; q < n; ++q) { /* the top screen's transfers, up to the bottom screen's commands */
            if ((reqs[q * SPR_REQ_WORDS] & 0xFFu) != 3u) break;
            ++m;
            for (uint32_t w = 0; w < SPR_REQ_WORDS; ++w) mine[m * SPR_REQ_WORDS + w] = reqs[q * SPR_REQ_WORDS + w];
        }
        ctx->r[0] = k;
        ctx->r[1] = g_spr_count;
        ctx->r[12] = 52u;
        SVC(0x00329EC4u, 0xF0u);
        spr_trails_back(ctx, k, scratch);
        const uint32_t nj = spr_jobs(mine, m + 1u);
        ctx->r[12] = 75u; /* the bottom screen: the last picture made */
        SVC(0x00329EC4u, 0xF0u);
        for (uint32_t q = 0; q < nj; ++q) {
            for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_spr_jobs[q][w]);
            ctx->r[0] = scratch;
            ctx->r[12] = 80u;
            SVC(0x00329EC4u, 0xF0u);
        }
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00329EC4u, 0xF0u);
        ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x00329EC4u, 0xF0u);
        const double took = spr_now_ms() - ti;
        g_spr_image = took > g_spr_image ? g_spr_image * 0.7 + took * 0.3 : g_spr_image * 0.9 + took * 0.1;
    }
    ctx->r[0] = g_spr_count - 1u; /* the step's own image again */
    ctx->r[1] = g_spr_count;
    ctx->r[12] = 52u;
    SVC(0x00329EC4u, 0xF0u);
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12, ctx->r[14] = saved_lr, ctx->r[15] = r15;
}

RECOMP_OVERRIDE(0x00329EC4) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr == SPR_KICK_LR && g_spr_pending) { /* not run at the refresh's wait (fixed step): here, with no time limit */
        spr_images(ctx, 1e300);
        if (ctx->exit) return;
    }
    if (saved_lr == 0x003917B4u) spr_render_at(spr_now_ms());
    if (saved_lr == SPR_KICK_LR) g_spr_shown = 0u; /* before CALL: what follows it is skipped when a slice ends inside */
    CALL(RECOMP_ORIGINAL(0x00329EC4));
}

/* The game paces itself on time (0x00106538 to 0x00106578): its render (the list run at 0x003917B4) comes when a
 * step's time has gone by since the last, sleeping a refresh at a time (f_0010A1B0) until then. Then the render
 * waits for the display's refresh (f_00119240 called at 0x00177C40) and kicks the step's list. The images before the
 * step's own are run in that wait, up to when the next render is due less the step's work after them (the kick, the
 * update and the draw), and the wait is not waited: what the step had left before its next render goes to the images
 * instead of a refresh waited for there and another in the pacing (a step's render at the refresh after its draw
 * left 13 ms for the images, at the next one 20). The game's own time is its pacing's, as before */
static double g_spr_L = 0.0, g_spr_period = 1000.0 / 30.0, g_spr_post = 12.0, g_spr_kick_at = 0.0, g_spr_lim = 0.0;

/* f_0010A1B0: the pacing's sleep of a refresh; its first of a step, where the step's work ended */
RECOMP_OVERRIDE(0x0010A1A8) {
    if (g_spr_lim == 0.0) g_spr_lim = spr_now_ms();
    CALL(RECOMP_ORIGINAL(0x0010A1A8));
}

/* the render's list run (at 0x003917B4, f_00391CAC): the pacing let the step's render go */
static void spr_render_at(double t) {
    if (g_spr_kick_at > 0.0) {
        const double post = (g_spr_lim > 0.0 && g_spr_lim < t ? g_spr_lim : t) - g_spr_kick_at;
        if (post > 0.0 && post < 30.0) g_spr_post = post > g_spr_post ? g_spr_post * 0.5 + post * 0.5 : g_spr_post * 0.9 + post * 0.1;
    }
    if (g_spr_L > 0.0 && t - g_spr_L > 25.0 && t - g_spr_L < 45.0) g_spr_period = g_spr_period * 0.95 + (t - g_spr_L) * 0.05;
    g_spr_L = t, g_spr_lim = 0.0;
}

RECOMP_OVERRIDE(0x00119238) {
    const uint32_t back = ctx->r[14];
    if (back != 0x00177C44u) {
        CALL(RECOMP_ORIGINAL(0x00119238));
        return;
    }
    if (g_spr_pending && g_spr_L > 0.0 && !getenv("CTRN_FIXED_STEP")) {
        spr_images(ctx, g_spr_L + g_spr_period - g_spr_post - 1.0);
        if (ctx->exit) return;
        g_spr_kick_at = spr_now_ms();
        ctx->r[0] = mem_read32(ctx, SPR_G_NNGX + 0x158u); /* as the wait leaves it */
        RETURN_TO(back);
    }
    CALL(RECOMP_ORIGINAL(0x00119238));
    g_spr_kick_at = spr_now_ms();
}

/* nngxWaitCmdlistDone(): the game waits for the step's list at the next step (return 0x00129328): its picture is made,
 * shown now (when the draw above has not shown it already) */
RECOMP_OVERRIDE(0x00329E98) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x00329E98));
    if (saved_lr == SPR_WAIT_LR && !g_spr_shown) {
        g_spr_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00329E98u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x00329E98u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}
