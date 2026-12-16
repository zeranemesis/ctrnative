#include "overrides.h"
#include <stdlib.h>

/*
 * Donkey Kong Country Returns 3D (EUR) - 144 Hz mode, the Super Mario 3D Land way.
 *
 * The game steps a fixed 1/30 s a frame (constants everywhere, the invincibility's blink counted in frames): a
 * faster refresh makes all of it faster. So it keeps the console's 30 steps a second (60 in its films: the byte
 * 0x0044F5C8 says 2 refreshes a frame when set) and this override draws each step K times.
 * The main loop (0x001177xx): the game's step (r6's vt+0x18), the draw 0x0029DFCC(r7, r6), 0x002A75F4, then the
 * frame's end 0x002A75A8 (a frame counter, 0x00111A94: the lists ended and sent, the refreshes waited by asking
 * 0x002A99E4 for their count, the buffers swapped, the next list begun). At the loop's draw this override makes the
 * step's images but its last: both screens cleared as a frame's begin does (0x002A7858), the draw, then 0x00111A94 with
 * the refresh already there (0x002A99E4 answers so), its picture waited for (0x0011D104, its list's end) and shown, and
 * the frame end's own counts and times put back after (the step's time and pacing are the loop's). The last image is
 * the loop's own. The models', camera's and bones' matrices are put on their way from the step before where the game
 * reads them, followed by the object they are of (native 77; 51, 12: the host blends the vertex arrays alone).
 *
 * DKCR_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define DKCR_FRAME 0x0044F5C8u /* the frame end's: +0 30-a-second byte, +0x20 the refresh count last seen, ... */

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_engine; /* the engine mode on at the last step */
static uint32_t g_last;   /* the step's last image: the loop's own, until its frame's end */
static uint32_t g_shown;  /* the image's list ran to its end and its picture was swapped in */

static inline int dkcr_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x0029DFD0u;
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

/* the frame end's counts and times (0x00111A94), not the buffers it swaps (+0x90) */
static const uint32_t g_kept[] = {0x1Cu, 0x20u, 0x28u, 0x2Cu, 0x94u, 0xA4u, 0xA8u, 0xACu, 0xB0u, 0xB4u};

static uint32_t g_new_step; /* the step's camera not seen yet */
static uint32_t g_cut;      /* the step begins a new shot: drawn as it is */
/* The engine's matrices (three columns then a place, 12 floats) put at the image's time, each followed by its name: the
 * host's native 77 takes rows and gives them back in a command's order. At the step's last image it only notes them. */
static void dkcr_place(Context *ctx, uint32_t from, uint32_t to, uint32_t name) {
    static const uint8_t back[12] = {4, 8, 12, 3, 7, 11, 2, 6, 10, 0, 5, 9}; /* the command's word of each float */
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
    const uint32_t rows = ctx->r[13] - 0x100u, sent = rows + 0x40u;
    for (uint32_t k = 0; k < 12u; ++k) mem_write32(ctx, rows + (k % 3u) * 16u + k / 3u * 4u, mem_read32(ctx, from + k * 4u));
    ctx->r[0] = sent, ctx->r[1] = rows, ctx->r[2] = 0u, ctx->r[3] = name, ctx->r[12] = 77u;
    ctx->host->svc(ctx, 0xF0u);
    if (ctx->r[12] && !(g_cut && g_in)) for (uint32_t k = 0; k < 12u; ++k) mem_write32(ctx, to + k * 4u, mem_read32(ctx, sent + back[k] * 4u));
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
}
static inline int dkcr_drawing(void) { return g_in || g_last; }

/* Who a matrix is of: the object it is drawn for, and its rank among that object's. A copy on the stack, and the models
 * many objects share (0x0021749C, 0x002180B0: their caller's object) have no address of their own to be followed by. */
static uint32_t g_image; /* the image's number: the ranks start again at each */
static uint32_t g_owner; /* the caller's object, for a shared model's draw */
static uint32_t dkcr_heap(uint32_t a) { return a - 0x08000000u < 0x07F00000u || a - 0x14000000u < 0x08000000u ? a : 0u; }
static uint32_t dkcr_rank(uint32_t of) {
    static uint32_t name[4096], image[4096], n[4096];
    uint32_t h = of * 0x9E3779B1u >> 20;
    for (uint32_t k = 0; k < 64u; ++k, h = (h + 1u) & 4095u) {
        if (image[h] != g_image) image[h] = g_image, name[h] = of, n[h] = 0u;
        if (name[h] == of) return n[h]++;
    }
    return 0u;
}
static uint32_t dkcr_name(Context *ctx, uint32_t of) { return ((of ^ dkcr_rank(of) * 0x85EBCA77u) * 0x9E3779B1u) | 1u; }
static void dkcr_owner(Context *ctx) {
    g_owner = ctx->r[14] ^ ctx->r[0] * 0x9E3779B1u ^ dkcr_heap(ctx->r[4]) * 0x85EBCA77u ^ dkcr_heap(ctx->r[5]) * 0xC2B2AE35u;
}
RECOMP_OVERRIDE(0x0021749C) {
    dkcr_owner(ctx);
    CALL(RECOMP_ORIGINAL(0x0021749C));
}
RECOMP_OVERRIDE(0x002180B0) {
    dkcr_owner(ctx);
    CALL(RECOMP_ORIGINAL(0x002180B0));
}

/* r0's matrix, the model's (copied to 0x004F3F8C) or the camera's (to 0x004F3EF0), every draw's: the engine multiplies
 * them itself, for the places, the lights and the textures projected */
static uint32_t g_model; /* the model's matrix last set */
static uint32_t dkcr_matrix(Context *ctx, uint32_t of) {
    const uint32_t to = ctx->r[13] - 0x180u, name = dkcr_name(ctx, of);
    for (uint32_t k = 0; k < 12u; ++k) mem_write32(ctx, to + k * 4u, mem_read32(ctx, ctx->r[0] + k * 4u));
    dkcr_place(ctx, to, to, name);
    ctx->r[0] = to;
    return name;
}
RECOMP_OVERRIDE(0x0029733C) {
    if (dkcr_drawing())
        g_model = dkcr_matrix(ctx, ctx->r[14] == 0x002174DCu || ctx->r[14] == 0x00218100u ? g_owner : ctx->r[14] ^ ctx->r[4] * 0x85EBCA77u);
    CALL(RECOMP_ORIGINAL(0x0029733C));
}
/* A cut: the camera elsewhere at once, not gone on as it moved the step before. The whole step is drawn as it is (on its
 * way, the view swept across the scene between the two shots). */
static void dkcr_cut(Context *ctx) {
    static float was[12], moved;
    float now[12], far = 0.0f, turn = 0.0f;
    for (uint32_t k = 0; k < 12u; ++k) ((uint32_t *)now)[k] = mem_read32(ctx, ctx->r[0] + k * 4u);
    for (uint32_t k = 0; k < 12u; ++k) *(k < 9u ? &turn : &far) += (now[k] - was[k]) * (now[k] - was[k]);
    const float move = __builtin_sqrtf(far) + 10.0f * __builtin_sqrtf(turn);
    g_cut = move > 5.0f && move > 3.0f * moved;
    moved = move;
    __builtin_memcpy(was, now, sizeof was);
}
RECOMP_OVERRIDE(0x002A2000) { /* the camera's, kept for the culling too (0x004E3DDC) */
    if (dkcr_drawing()) {
        if (ctx->r[14] == 0x00188804u && g_new_step) g_new_step = 0u, dkcr_cut(ctx);
        dkcr_matrix(ctx, ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x002A2000));
}

/* a model's bones (0x001778F8: r0 = their count, then the matrices), which each draw computes again elsewhere */
RECOMP_OVERRIDE(0x001778F8) {
    if (dkcr_drawing() && ctx->r[0]) {
        const uint32_t at = ctx->r[0] + 4u;
        uint32_t n = mem_read32(ctx, ctx->r[0]) & 0xFFu;
        if (dkcr_rank(at)) n = 0u; /* bones of several draws: placed already */
        for (uint32_t k = 0; k < n; ++k) dkcr_place(ctx, at + k * 48u, at + k * 48u, (g_model + (k + 1u) * 0xC2B2AE35u) | 1u);
    }
    CALL(RECOMP_ORIGINAL(0x001778F8));
}

/* the image's list run to its end and its picture swapped in, by the game's own callback (0x0011D104, in nngx's thread),
 * waited for on an event of its own: a sleep is no wait while an added image holds the game's time still */
static uint32_t g_event;
static int dkcr_wait_shown(Context *ctx) {
    for (uint32_t k = 0; k < 4u && !g_shown; ++k) {
        if (!g_event) {
            ctx->r[1] = 0u; /* one thread woken a signal */
            ctx->host->svc(ctx, 0x17u);
            if (ctx->exit) return 0;
            g_event = ctx->r[0] ? 0u : ctx->r[1];
        }
        ctx->r[0] = g_event, ctx->r[2] = 100000000u, ctx->r[3] = 0u; /* 0.1 s at most */
        ctx->host->svc(ctx, 0x24u);
        if (ctx->exit) return 0;
        if ((int32_t)ctx->r[0] < 0) g_event = 0u; /* a saved game put back, from before the event was made */
    }
    return 1;
}
RECOMP_OVERRIDE(0x0011D104) {
    static uint32_t in = 0u;
    const uint32_t lr = ctx->r[14];
    if (in || !g_engine || ctx->r[0] != mem_read32(ctx, DKCR_FRAME + 0x34u)) {
        CALL(RECOMP_ORIGINAL(0x0011D104));
        return;
    }
    in = 1u;
    const int ok = dkcr_call(ctx, 0x0011D104u);
    in = 0u;
    if (!ok) return;
    g_shown = 1u;
    if (g_event) ctx->r[0] = g_event, ctx->host->svc(ctx, 0x18u);
    if (ctx->exit) return;
    RETURN_TO(lr);
}

/* The bones' jobs (0x003861F8, one per model) go to a thread of core 1 that turns round its queue without ever waiting
 * (0x001156B8), and the draw turns round their results (0x0021AC40): two loops side by side on the console, one host
 * thread here, each in the other's way for most of a step. Each job is done where it is handed over instead, before
 * anything asks for its result, and the thread ends as it begins. */
RECOMP_OVERRIDE(0x001156B8) {
    RETURN_TO(ctx->r[14]);
}
RECOMP_OVERRIDE(0x001158C4) { /* r0 = the queue, r1 = the job (none: the thread's end asked for) */
    const uint32_t lr = ctx->r[14], queue = ctx->r[0], job = ctx->r[1];
    if (job) {
        if (mem_read32(ctx, job) == 1u) { /* the only kind handed over */
            ctx->r[0] = mem_read32(ctx, job + 0x10u), ctx->r[1] = mem_read32(ctx, job + 0xCu);
            ctx->r[2] = mem_read32(ctx, job + 0x14u), ctx->r[3] = mem_read32(ctx, job + 0x18u);
            if (!dkcr_call(ctx, 0x00121F48u)) return;
            mem_write32(ctx, mem_read32(ctx, job + 4u), mem_read32(ctx, job + 8u));
        }
        /* among the jobs done, which the game frees (0x002A9050) */
        const uint32_t done = queue + 0x8C1Cu, at = mem_read32(ctx, queue + 0x9824u);
        mem_write32(ctx, done + at * 4u, job);
        mem_write32(ctx, queue + 0x9824u, (at + 1u) % 0x300u);
        mem_write32(ctx, queue + 0x981Cu, mem_read32(ctx, queue + 0x981Cu) + 1u);
        ctx->r[0] = queue;
        if (!dkcr_call(ctx, 0x002A9050u)) return;
    }
    RETURN_TO(lr);
}

/* The films' thread (0x002B4DF0) turns without a wait on this, its turn (r0 = the film: +0x10 its state, +0x47C the
 * pictures ready of both tracks), in what the console's core 0 has left; nothing new in a turn, it rests a little. */
RECOMP_OVERRIDE(0x002B6424) {
    static uint32_t in;
    if (in) {
        CALL(RECOMP_ORIGINAL(0x002B6424));
        return;
    }
    const uint32_t lr = ctx->r[14], film = ctx->r[0];
    const uint32_t state = mem_read32(ctx, film + 0x10u), one = mem_read32(ctx, film + 0x47Cu), two = mem_read32(ctx, film + 0x480u);
    in = 1u;
    const int ok = dkcr_call(ctx, 0x002B6424u);
    in = 0u;
    if (!ok) return;
    if (state == mem_read32(ctx, film + 0x10u) && one == mem_read32(ctx, film + 0x47Cu) && two == mem_read32(ctx, film + 0x480u)) {
        ctx->r[0] = 500000u, ctx->r[1] = 0u, ctx->r[14] = lr; /* ns, as it waits elsewhere (0x002B6408) */
        RETURN_TO(0x002A5F38u); /* the game's sleep, back to the thread's loop: no override waited in, for save states */
    }
    RETURN_TO(lr);
}

/* the draw (r0 = r7, r1 = r6 of the loop) */
RECOMP_OVERRIDE(0x0029DFCC) {
    const uint32_t lr = ctx->r[14], a0 = ctx->r[0], a1 = ctx->r[1];
    if (g_in || lr != 0x00117800u) {
        CALL(RECOMP_ORIGINAL(0x0029DFCC));
        return;
    }
    if (!g_bypass) g_bypass = getenv("DKCR_NOREDRAW") ? 2u : 1u;
    ctx->r[12] = 50u;
    SVC(0x0029DFCCu, 0xF0u);
    /* the films, the only scenes at 60 steps a second (the byte has one writer, 0x00178848, the film player's: 0x001C7630
       as it plays, 0x001C79B4 at its end): their pictures at their own rate, one a step, as the game draws them. An added
       image would take one more from the film, and wait for it (0x002B6408) while the game's time stands still */
    g_engine = ctx->r[12] && g_bypass != 2u && ctx->r[0] && mem_read8(ctx, DKCR_FRAME);
    if (!g_engine) {
        ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x0029DFCC));
        return;
    }
    ctx->r[0] = 2u; /* its step, in refreshes */
    ctx->r[12] = 81u;
    SVC(0x0029DFCCu, 0xF0u);
    ctx->r[0] = 12u;
    ctx->r[12] = 51u;
    SVC(0x0029DFCCu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    g_new_step = 1u, g_cut = 0u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0029DFCCu, 0xF0u);
        ++g_image;
        const uint32_t last = ctx->r[1];
        if (sub) { /* begun as the loop begins the first: both pictures cleared (what is drawn through, a speech bubble,
                      built up from image to image otherwise), the drawing's state new; its count of frames left alone */
            const uint32_t frames = mem_read32(ctx, 0x0044F270u);
            mem_write32(ctx, 0x0044F270u, 0u);
            if (!dkcr_call(ctx, 0x002A7858u)) return;
            mem_write32(ctx, 0x0044F270u, frames);
        }
        if (last) { /* the last: the loop's own draw, its end the loop's (0x002A75A8) */
            g_last = 1u;
            ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x0029DFCC));
            return;
        }
        uint32_t kept[sizeof g_kept / sizeof g_kept[0]];
        for (uint32_t k = 0; k < sizeof g_kept / sizeof g_kept[0]; ++k) kept[k] = mem_read32(ctx, DKCR_FRAME + g_kept[k]);
        g_in = 1u;
        ctx->r[0] = a0, ctx->r[1] = a1;
        int ok = dkcr_call(ctx, 0x0029DFCCu) && dkcr_call(ctx, 0x002A75F4u);
        if (ok) g_shown = 0u, ok = dkcr_call(ctx, 0x00111A94u);
        if (ok) ok = dkcr_wait_shown(ctx);
        g_in = 0u;
        for (uint32_t k = 0; k < sizeof g_kept / sizeof g_kept[0]; ++k) mem_write32(ctx, DKCR_FRAME + g_kept[k], kept[k]);
        ctx->r[12] = 53u;
        SVC(0x0029DFCCu, 0xF0u);
        if (!ok) return;
        ctx->r[0] = 5u;
        ctx->r[12] = 54u;
        SVC(0x0029DFCCu, 0xF0u);

        ctx->r[12] = 63u; /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        SVC(0x0029DFCCu, 0xF0u);
        const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
        if (ctx->r[2] && sub + 1u < sub_count - 1u) {
            sub = sub_count - 2u;
        } else if (sleep_lo || sleep_hi) {
            ctx->r[0] = sleep_lo, ctx->r[1] = sleep_hi;
            SVC(0x0029DFCCu, 0x0Au);
        }
    }
}

/* the refresh count (r0 = 0x400): for an image between two steps, one more than the frame end saw last and one
 * more again, so that it waits for none */
RECOMP_OVERRIDE(0x002A99E4) {
    if (g_in && ctx->r[0] == 0x400u) {
        ctx->r[0] = mem_read32(ctx, DKCR_FRAME + 0x20u) + 2u;
        RETURN_TO(ctx->r[14]);
        return;
    }
    if (g_engine && ctx->r[14] == 0x00111C2Cu) { /* the step's last image goes to wait for its refresh (native 74) */
        const uint32_t a0 = ctx->r[0];
        ctx->r[0] = 0u, ctx->r[1] = mem_read8(ctx, DKCR_FRAME) ? 2u : 1u;
        ctx->r[12] = 74u;
        SVC(0x002A99E4u, 0xF0u);
        ctx->r[0] = a0;
    }
    CALL(RECOMP_ORIGINAL(0x002A99E4));
}

/* the loop's frame end: the step's last image handed to the host after it */
RECOMP_OVERRIDE(0x002A75A8) {
    const uint32_t lr = ctx->r[14];
    if (!g_last) {
        CALL(RECOMP_ORIGINAL(0x002A75A8));
        return;
    }
    g_last = 0u, g_shown = 0u;
    if (!dkcr_call(ctx, 0x002A75A8u)) return;
    const uint32_t r0 = ctx->r[0];
    if (!dkcr_wait_shown(ctx)) return;
    ctx->r[12] = 53u;
    SVC(0x002A75A8u, 0xF0u);
    ctx->r[0] = 5u;
    ctx->r[12] = 54u;
    SVC(0x002A75A8u, 0xF0u);
    ctx->r[0] = r0;
    RETURN_TO(lr);
}
