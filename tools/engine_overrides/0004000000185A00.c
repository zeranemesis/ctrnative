#include "overrides.h"

/*
 * Pokemon Rumble World (EUR, 0004000000185A00) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * Ambrella's engine over nngx of the 2012 SDK (Super Pokemon Rumble's). One step (30 a second), from f_0010B4B0: the
 * scene's draw f_0011375C (called at 0x0010B554) writes the whole list of the step (both screens, its requests: the
 * commands, the top screen's transfers, the bottom's commands and transfer) into the bound list (nngx state 0x0067D930,
 * +0x9C), then the frame end f_00111134 (at 0x0010B55C) renders: f_001194A8 waits for the list of the step before
 * (nngxWaitCmdlistDone 0x0014E300, return 0x00129328), turns the draw queues, swaps the display's buffers and starts the
 * step's list (nngxRunCmdlist 0x0015CD64, return 0x001292C8).
 *
 * Here the draw runs once per image shown. The step's own image first, where the console draws it; then the images
 * before it, drawn again by nested calls, each after the one before in the list's command buffer (2 MiB, a step's list
 * some 20 KiB), its requests after the step's own (kept, then left out of the list), its models' commands from the start
 * of the two lists a draw records them in (0x0067A4C8, set up by f_0011D884: 2 of 0x4C bytes, +4 where, +0xC how much),
 * since the request that runs them always points at that start: they are kept aside and put back as each image runs
 * (rw_rec_keep; left after the step's own, every image ran the step's own models). Then all is put back as the step's own draw left it
 * (the list's 0x60-byte header, the game's command cursor 0x00622EB8, those buffers: left advanced, the console's draw
 * wrote elsewhere and Pikachu's pose came out other). At the start of the step's list, past the game's wait for the
 * display's refresh, the images before the last are run from their requests (native 80: none of their interrupts given
 * to the game, as the console never drew them) and shown through the host's queue (native 54, r0 7); the step's own
 * list is waited for and its picture shown at the next step's draw, before that step's images. Run at the draw
 * instead, the images took the 17 ms a step's refresh had left and the game waited for one refresh more (50 ms steps,
 * 2.1 images a step in a window). The host puts each value the game sends where it is
 * at the image's time, as it is read, followed by its address or by what sends it, never by its rank in the list (mode
 * 2): matrices, bones, 2D panes, fades, scrolling textures and planes, effects' particles and ribbons.
 * Before (bench-ref/avant-manques/0004000000185A00.c.avant-redessin-rumble): the finished list replayed (mode 3).
 *
 * The requests (28 bytes: kind, then its words) made into the GPU queue's own (id, its 7 words), as London 2012's:
 * 1 commands (address, size) -> 0x01; 2 a fill (start, value, size | width << 23 for each of two banks) -> 0x02;
 * 3 a transfer (in, out, in dims, out dims, 8) -> 0x03 with flags 0x1000.
 * shortcut: the transfer's flags are this game's (its word 8 only is known; anything else: the step is one image).
 * In an image before the last: every request but the bottom screen's transfer (the last bottom picture made is shown,
 * native 75; the right eye's transfer the host leaves out with the 3D slider down).
 */

enum {
    RW_G_NNGX = 0x0067D930u, RW_G_SL = 0x006229E8u, RW_CURSOR = 0x00622EB8u, RW_DRAW = 0x0011375Cu,
    RW_DRAW_LR = 0x0010B558u, RW_KICK_LR = 0x001292C8u, RW_WAIT = 0x0014E300u, RW_WAIT_LR = 0x00129328u,
    RW_SENTINEL = 0x0015CD60u, RW_REQS = 64, RW_REQ_WORDS = 7, RW_HEADER = 0x60,
    RW_DYN = 0x0067A4C8u, RW_DYN_SIZE = 2 * 0x4C
};

static uint32_t g_rw_shown = 1u; /* the step's own picture shown (at the wait for its run) */
static uint32_t g_rw_inner = 0u; /* the override's own call of the draw: the game's code runs as it is */
static uint32_t g_rw_draw = 0u;  /* the draw is under way: the matrices sent are the host's to place */
static uint32_t g_rw_gen = 0u;   /* the draw's number: the ranks below start again at each */

static inline int rw_call_arm(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = RW_SENTINEL;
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
        if (ctx->r[15] == RW_SENTINEL && !ctx->thumb) {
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
static int rw_job(const uint32_t *r, uint32_t *j) {
    for (uint32_t w = 0; w < 8u; ++w) j[w] = 0u;
    switch (r[0] & 0xFFu) {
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
enum { RW_IMAGES = 8 };
static uint32_t g_rw_kept[RW_IMAGES][RW_REQS * RW_REQ_WORDS], g_rw_kept_n[RW_IMAGES];
static uint32_t g_rw_pending = 0u, g_rw_count = 1u;

/* the jobs of an image before the last: its requests, every one but the bottom screen's transfer; 0: not the kind laid
 * out, or no top screen's picture (a loading) */
static uint32_t g_rw_jobs[RW_REQS][8];
static uint32_t rw_jobs(const uint32_t *reqs, uint32_t n) {
    uint32_t nj = 0u, tops = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t *r = reqs + i * RW_REQ_WORDS;
        const int top = (r[0] & 0xFFu) == 3u && (r[4] >> 16) == 0x0190u;
        if ((r[0] & 0xFFu) == 3u && !top) continue; /* the bottom screen's */
        if (!rw_job(r, g_rw_jobs[nj])) return 0u;
        ++nj;
        tops += top;
    }
    return tops ? nj : 0u;
}

/* the matrices a draw writes into the list (tools/ctrn.py's natives 21 and 22), given to the host while the draw is
 * under way: a 3x4 and a 4x4 matrix written after their index command (r0 the list's place, r1 the matrix, r2 the
 * command). A matrix copied on the stack has no address of its own: named by the call that sends it and its rank
 * among that call's in this draw. shortcut: an object appearing or leaving shifts the ranks of its call site. */
enum { RW_CALLS = 1024 };
static uint32_t g_rw_call_lr[RW_CALLS], g_rw_call_gen[RW_CALLS], g_rw_call_n[RW_CALLS];
static uint32_t rw_stack_name(uint32_t lr) {
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (RW_CALLS - 1u)) {
        if (g_rw_call_gen[h] != g_rw_gen) g_rw_call_gen[h] = g_rw_gen, g_rw_call_lr[h] = lr, g_rw_call_n[h] = 0u;
        else if (g_rw_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_rw_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}
static void rw_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
}
/* Values read in place by what sends them: the host puts them on their way between the two steps in the game's memory
 * (82: r1 words at r0, kind 1 colours, 2 floats; 68: 3x4 matrices), and back after (69); followed by that address. */
static void rw_place(Context *ctx, uint32_t at, uint32_t words, uint32_t kind) {
    ctx->r[2] = kind;
    rw_host(ctx, 82u, at, words);
}
/* The others that send values read in place: those on their way around the call, when their address is their name (a copy
 * on the stack has none). */
static int rw_heap(Context *ctx, uint32_t at) { return at >= 0x00100000u && !(at + 0x20000u >= ctx->r[13] && at <= ctx->r[13] + 0x20000u); }
static void rw_around(Context *ctx, uint32_t entry, const uint32_t *args, uint32_t placed) {
    const uint32_t back = args[4];
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = args[i];
    if (!rw_call_arm(ctx, entry)) return;
    const uint32_t result = ctx->r[0];
    while (placed--) rw_host(ctx, 69u, 0u, 0u);
    ctx->r[0] = result;
    RETURN_TO(back);
}
#define RW_ARGS const uint32_t args[5] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3], ctx->r[14]}

static void rw_matrix(Context *ctx, uint32_t pc, uint32_t native) {
    if (g_rw_draw && ctx->r[14] != RW_SENTINEL) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? rw_stack_name(ctx->r[14]) : 0u;
        if (key && native == 22u) { /* no keyed 4x4 native (77 writes a 3x4): the copy itself put on its way */
            RW_ARGS;
            ctx->r[3] = key;
            rw_place(ctx, from, 16u, 0x102u);
            rw_around(ctx, 0x00182064u, args, 1u);
            return;
        }
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : native;
        SVC(pc, 0xF0u);
        if (ctx->r[12] != 0) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    if (pc == 0x00182028u) CALL(RECOMP_ORIGINAL(0x00182028));
    else CALL(RECOMP_ORIGINAL(0x00182064));
}
RECOMP_OVERRIDE(0x00182028) { rw_matrix(ctx, 0x00182028u, 21u); }
RECOMP_OVERRIDE(0x00182064) { rw_matrix(ctx, 0x00182064u, 22u); }


/* A shape's commands built with its skeleton (f_00495118: r0 the shape, r2 + 0x14 the bones' matrices; its primitives,
 * 52 bytes each from +0x10, +0x14 of them: +2 how many bones, +4 their numbers): the bones it reads on their way. */
RECOMP_OVERRIDE(0x00495118) {
    if (!g_rw_draw || ctx->r[14] == RW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00495118));
        return;
    }
    const uint32_t shape = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], back = ctx->r[14];
    const uint32_t prims = mem_read32(ctx, shape + 0x10u), n = mem_read32(ctx, shape + 0x14u), bones = mem_read32(ctx, r2 + 0x14u);
    uint32_t placed = 0u, lo = 0xFFFFu, hi = 0u;
    for (uint32_t p = 0; p < n; ++p)
        for (uint32_t i = 0, at = prims + p * 52u, k = mem_read16(ctx, at + 2u); i < k; ++i) {
            const uint32_t bone = mem_read16(ctx, at + 4u + i * 2u);
            lo = bone < lo ? bone : lo, hi = bone > hi ? bone : hi;
        }
    for (; lo <= hi; lo += 32u, ++placed) {
        const uint32_t k = hi - lo + 1u < 32u ? hi - lo + 1u : 32u;
        ctx->r[2] = bones + lo * 48u, ctx->r[3] = back;
        rw_host(ctx, 68u, 0u, k * 3u);
    }
    ctx->r[0] = shape, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
    if (!rw_call_arm(ctx, 0x00495118u)) return; /* not CALL: it leaves when a slice ends inside, the 69s skipped */
    const uint32_t result = ctx->r[0];
    while (placed--) rw_host(ctx, 69u, 0u, 0u);
    ctx->r[0] = result;
    RETURN_TO(back);
}

RECOMP_OVERRIDE(0x001457D4) { /* a material's texture matrices: r2, r3 vec4s */
    if (!g_rw_draw || ctx->r[14] == RW_SENTINEL || !rw_heap(ctx, ctx->r[2]) || ctx->r[3] - 1u > 15u) {
        CALL(RECOMP_ORIGINAL(0x001457D4));
        return;
    }
    RW_ARGS;
    rw_place(ctx, args[2], args[3] * 4u, 0u);
    rw_around(ctx, 0x001457D4u, args, 1u);
}
RECOMP_OVERRIDE(0x0014271C) { /* a model's own matrix, 3x4: r2 */
    if (!g_rw_draw || ctx->r[14] == RW_SENTINEL || !rw_heap(ctx, ctx->r[2])) {
        CALL(RECOMP_ORIGINAL(0x0014271C));
        return;
    }
    RW_ARGS;
    ctx->r[3] = args[4];
    rw_host(ctx, 68u, 0u, 3u);
    rw_around(ctx, 0x0014271Cu, args, 1u);
}
RECOMP_OVERRIDE(0x001FAFFC) { /* the planes' camera: r1 a 4x4, r2 a 3x4, copies of the step's */
    if (!g_rw_draw || ctx->r[14] == RW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x001FAFFC));
        return;
    }
    RW_ARGS;
    const uint32_t name = rw_stack_name(args[4]);
    ctx->r[3] = name;
    rw_place(ctx, args[1], 16u, 0x102u);
    ctx->r[3] = name ^ 0x55000001u;
    rw_place(ctx, args[2], 12u, 0x102u);
    rw_around(ctx, 0x001FAFFCu, args, 2u);
}
RECOMP_OVERRIDE(0x00219154) { /* a scrolling plane (r0): its size and phases, +0x6C its count of layers, +0xC0 its flags */
    if (!g_rw_draw || ctx->r[14] == RW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00219154));
        return;
    }
    RW_ARGS;
    rw_place(ctx, args[0] + 0x54u, 6u, 2u);
    rw_place(ctx, args[0] + 0x70u, 20u, 2u);
    rw_around(ctx, 0x00219154u, args, 2u);
}
RECOMP_OVERRIDE(0x003528E0) { /* a plain colour over the whole screen (a fade): r1 its colour and opacity */
    if (!g_rw_draw || ctx->r[14] == RW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x003528E0));
        return;
    }
    RW_ARGS;
    const uint32_t name = rw_heap(ctx, args[1]) ? 0u : rw_stack_name(args[4]);
    ctx->r[3] = name;
    rw_place(ctx, args[1], 4u, name ? 0x102u : 2u);
    rw_around(ctx, 0x003528E0u, args, 1u);
}
/* An effect's particles (nn::eft's): each written into the list by one of the four functions below (r0 the particle: its
 * floats from +0x0C, its two matrices at +0xD4, or its emitter's at +0x134 and +0x138), then by one of its kind's: its values
 * are put on their way at the first and back at the next particle's, or past the last (f_002EABE4, a group's effects).
 * Followed by its address and how many were born there: a particle's age (+4) going back is another one's. */
enum { RW_PTCLS = 4096 };
static struct { uint32_t at, age, born; } g_rw_ptcl[RW_PTCLS];
static const struct { uint8_t at, n; } g_rw_ptcl_part[4] = {{0x0C, 50}, {0xD4, 24}, {0, 12}, {0, 12}};
static uint32_t g_rw_part_at[4], g_rw_part_was[4][50];
static void rw_ptcl_back(Context *ctx) {
    for (uint32_t p = 4u; p-- > 0u; g_rw_part_at[p] = 0u)
        for (uint32_t i = 0; g_rw_part_at[p] && i < g_rw_ptcl_part[p].n; ++i) mem_write32(ctx, g_rw_part_at[p] + i * 4u, g_rw_part_was[p][i]);
}
static void rw_ptcl(Context *ctx) {
    RW_ARGS;
    const uint32_t ptcl = args[0], age = mem_read32(ctx, ptcl + 4u), k = (ptcl * 2654435761u) >> 20;
    rw_ptcl_back(ctx);
    if (g_rw_ptcl[k].at != ptcl || age < g_rw_ptcl[k].age) ++g_rw_ptcl[k].born;
    g_rw_ptcl[k].at = ptcl, g_rw_ptcl[k].age = age;
    for (uint32_t p = 0; p < 4u; ++p) {
        const uint32_t n = g_rw_ptcl_part[p].n, at = p < 2u ? ptcl + g_rw_ptcl_part[p].at : mem_read32(ctx, ptcl + 0x12Cu + p * 4u);
        if (p >= 2u && (!rw_heap(ctx, at) || at - ptcl < 0x134u || at == g_rw_part_at[2])) continue;
        uint32_t moved[50];
        for (uint32_t i = 0; i < n; ++i) g_rw_part_was[p][i] = mem_read32(ctx, at + i * 4u);
        ctx->r[3] = at ^ g_rw_ptcl[k].born * 0x9E3779B1u;
        rw_place(ctx, at, n, p < 2u ? 0x102u : 2u);
        for (uint32_t i = 0; i < n; ++i) moved[i] = mem_read32(ctx, at + i * 4u);
        rw_host(ctx, 69u, 0u, 0u);
        for (uint32_t i = 0; i < n; ++i) mem_write32(ctx, at + i * 4u, moved[i]);
        g_rw_part_at[p] = at;
    }
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = args[i];
}
RECOMP_OVERRIDE(0x002E3A5C) { if (g_rw_draw) rw_ptcl(ctx); CALL(RECOMP_ORIGINAL(0x002E3A5C)); }
RECOMP_OVERRIDE(0x002E3D0C) { if (g_rw_draw) rw_ptcl(ctx); CALL(RECOMP_ORIGINAL(0x002E3D0C)); }
RECOMP_OVERRIDE(0x002E3E7C) { if (g_rw_draw) rw_ptcl(ctx); CALL(RECOMP_ORIGINAL(0x002E3E7C)); }
RECOMP_OVERRIDE(0x002E38C4) { if (g_rw_draw) rw_ptcl(ctx); CALL(RECOMP_ORIGINAL(0x002E38C4)); }
RECOMP_OVERRIDE(0x002EABE4) {
    if (!g_rw_draw || ctx->r[14] == RW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x002EABE4));
        return;
    }
    const uint32_t back = ctx->r[14];
    if (!rw_call_arm(ctx, 0x002EABE4u)) return;
    rw_ptcl_back(ctx);
    RETURN_TO(back);
}
RECOMP_OVERRIDE(0x002E551C) { /* an effect's emitter (r2): its colours and texture places, and its resource's */
    if (!g_rw_draw || ctx->r[14] == RW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x002E551C));
        return;
    }
    RW_ARGS;
    rw_place(ctx, args[2] + 0x74u, 14u, 2u);
    rw_place(ctx, mem_read32(ctx, args[2] + 0x148u) + 0x58u, 16u, 2u);
    rw_around(ctx, 0x002E551Cu, args, 2u);
}
/* A point of an effect's ribbon (r2; its points a ring of 88 bytes each, r3 which, s0 and s1 its fade and its place along
 * it), called at 0x002E4520 with r4 = how far from the head: that is what is followed, a point of the ring never moves. */
RECOMP_OVERRIDE(0x002E48CC) {
    if (!g_rw_draw || ctx->r[14] != 0x002E4524u || !ctx->r[2]) {
        CALL(RECOMP_ORIGINAL(0x002E48CC));
        return;
    }
    RW_ARGS;
    const uint32_t at = args[2] + args[3] * 88u, scratch = (ctx->r[13] - 0x80u) & ~7u;
    static const uint8_t off[10] = {0x0C, 0x10, 0x14, 0x18, 0x4C, 0x50, 0x54, 0x58, 0x5C, 0x60};
    uint32_t keep[10];
    mem_write32(ctx, scratch, ctx->vfp[0]), mem_write32(ctx, scratch + 4u, ctx->vfp[1]);
    for (uint32_t i = 0; i < 10u; ++i) keep[i] = mem_read32(ctx, at + off[i]), mem_write32(ctx, scratch + 8u + i * 4u, keep[i]);
    ctx->r[3] = args[2] ^ (ctx->r[4] + 1u) * 0x9E3779B1u;
    rw_place(ctx, scratch, 12u, 0x102u);
    ctx->vfp[0] = mem_read32(ctx, scratch), ctx->vfp[1] = mem_read32(ctx, scratch + 4u);
    for (uint32_t i = 0; i < 10u; ++i) mem_write32(ctx, at + off[i], mem_read32(ctx, scratch + 8u + i * 4u));
    rw_host(ctx, 69u, 0u, 0u);
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = args[i];
    if (!rw_call_arm(ctx, 0x002E48CCu)) return;
    for (uint32_t i = 0; i < 10u; ++i) mem_write32(ctx, at + off[i], keep[i]);
    RETURN_TO(args[4]);
}
/* the fades that call it, drawn only past no opacity: noted at none too, or their first step has nothing to come from */
static void rw_fade(Context *ctx, uint32_t colour) {
    if (!g_rw_draw) return;
    RW_ARGS;
    rw_place(ctx, args[0] + colour, 4u, 2u);
    rw_host(ctx, 69u, 0u, 0u);
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = args[i];
}
RECOMP_OVERRIDE(0x0035277C) { rw_fade(ctx, 0x0Cu); CALL(RECOMP_ORIGINAL(0x0035277C)); }
RECOMP_OVERRIDE(0x0035283C) { rw_fade(ctx, 0x0Cu); CALL(RECOMP_ORIGINAL(0x0035283C)); }
RECOMP_OVERRIDE(0x00352C7C) { rw_fade(ctx, 0x74u); CALL(RECOMP_ORIGINAL(0x00352C7C)); }
RECOMP_OVERRIDE(0x002E1788) { /* the effects' camera: r2 a 4x4, r3 a 3x4, the word on the stack its place: copies of the step's */
    if (!g_rw_draw || ctx->r[14] == RW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x002E1788));
        return;
    }
    RW_ARGS;
    const uint32_t eye = mem_read32(ctx, ctx->r[13]);
    const uint32_t name = rw_stack_name(args[4]);
    ctx->r[3] = name;
    rw_place(ctx, args[2], 16u, 0x102u);
    ctx->r[3] = name ^ 0x55000001u;
    rw_place(ctx, args[3], 12u, 0x102u);
    ctx->r[3] = name ^ 0x55000002u;
    rw_place(ctx, eye, 3u, 0x102u);
    rw_around(ctx, 0x002E1788u, args, 3u);
}

/* A 2D pane drawn (nw::lyt's drawer: r2 = the pane: its size at +0x3C, its matrix at +0x48, its opacity at +0x46), by its
 * kind: its corners' colours, its material (a text's two colours more in it). Its texture places (+0x64 vec4s from +4)
 * are worked out inside the draw by f_00495A40: put on their way right after it, and back once the pane is drawn. */
enum { RW_UVS = 16 };
static struct { uint32_t at, n, was[64]; } g_rw_uv[RW_UVS];
static uint32_t g_rw_uvs = 0u, g_rw_in_pane = 0u;
static void rw_uv(Context *ctx, uint32_t mat) {
    const uint32_t n = mem_read8(ctx, mat + 0x64u) * 4u;
    if (!n || n > 64u || g_rw_uvs == RW_UVS) return;
    uint32_t moved[64];
    for (uint32_t i = 0; i < n; ++i) g_rw_uv[g_rw_uvs].was[i] = mem_read32(ctx, mat + 4u + i * 4u);
    rw_place(ctx, mat + 4u, n, 2u);
    for (uint32_t i = 0; i < n; ++i) moved[i] = mem_read32(ctx, mat + 4u + i * 4u);
    rw_host(ctx, 69u, 0u, 0u); /* not left under way: the pane's own places would be given back before it */
    for (uint32_t i = 0; i < n; ++i) mem_write32(ctx, mat + 4u + i * 4u, moved[i]);
    g_rw_uv[g_rw_uvs].at = mat + 4u, g_rw_uv[g_rw_uvs++].n = n;
}
RECOMP_OVERRIDE(0x00495A40) {
    if (!g_rw_in_pane || ctx->r[14] == RW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00495A40));
        return;
    }
    const uint32_t back = ctx->r[14], mat = ctx->r[3];
    if (!rw_call_arm(ctx, 0x00495A40u)) return;
    const uint32_t result = ctx->r[0];
    rw_uv(ctx, mat);
    ctx->r[0] = result;
    RETURN_TO(back);
}
static void rw_pane(Context *ctx, uint32_t entry, uint32_t colours, uint32_t n_colours, uint32_t material, int text) {
    const uint32_t back = ctx->r[14], r0 = ctx->r[0], r1 = ctx->r[1], pane = ctx->r[2], r3 = ctx->r[3];
    const uint32_t mat = mem_read32(ctx, pane + material);
    uint32_t place[3], placed = 2u, still = 1u;
    for (uint32_t i = 0; i < 3u; ++i) place[i] = mem_read32(ctx, pane + 0x54u + i * 0x10u);
    ctx->r[2] = 0x48u, ctx->r[3] = 0x46u;
    rw_host(ctx, 64u, pane, 2u);
    /* a matrix that turns too far in a step the host leaves as it is: its place moves all the same */
    for (uint32_t i = 0; i < 3u; ++i) still &= place[i] == mem_read32(ctx, pane + 0x54u + i * 0x10u);
    for (uint32_t i = 0; still && i < 3u; ++i) rw_place(ctx, pane + 0x54u + i * 0x10u, 1u, 2u), ++placed;
    rw_place(ctx, pane + 0x3Cu, 2u, 2u);
    rw_place(ctx, pane + colours, n_colours, 1u);
    if (mat && text) rw_place(ctx, mat + 0x6Cu, 2u, 1u), ++placed;
    g_rw_uvs = 0u;
    if (mat && !text && (mem_read8(ctx, mat + 0x7Cu) & 8u) && !mem_read8(ctx, mat + 0x66u)) rw_uv(ctx, mat); /* worked out before */
    g_rw_in_pane = 1u;
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = pane, ctx->r[3] = r3;
    if (!rw_call_arm(ctx, entry)) return;
    const uint32_t result = ctx->r[0];
    g_rw_in_pane = 0u;
    while (g_rw_uvs--)
        for (uint32_t i = 0; i < g_rw_uv[g_rw_uvs].n; ++i) mem_write32(ctx, g_rw_uv[g_rw_uvs].at + i * 4u, g_rw_uv[g_rw_uvs].was[i]);
    g_rw_uvs = 0u;
    while (placed--) rw_host(ctx, 69u, 0u, 0u);
    rw_host(ctx, 65u, 0u, 0u);
    ctx->r[0] = result;
    RETURN_TO(back);
}
RECOMP_OVERRIDE(0x002F6BE4) { /* a picture */
    if (g_rw_draw && ctx->r[14] != RW_SENTINEL) rw_pane(ctx, 0x002F6BE4u, 0xA8u, 4u, 0xA4u, 0);
    else CALL(RECOMP_ORIGINAL(0x002F6BE4));
}
RECOMP_OVERRIDE(0x002F6DB0) { /* a text */
    if (g_rw_draw && ctx->r[14] != RW_SENTINEL) rw_pane(ctx, 0x002F6DB0u, 0xACu, 2u, 0xF4u, 1);
    else CALL(RECOMP_ORIGINAL(0x002F6DB0));
}
RECOMP_OVERRIDE(0x002F68C8) { /* a window */
    if (g_rw_draw && ctx->r[14] != RW_SENTINEL) rw_pane(ctx, 0x002F68C8u, 0xB4u, 4u, 0xD4u, 0);
    else CALL(RECOMP_ORIGINAL(0x002F68C8));
}

/* The scene's models are recorded apart from the step's list, which runs them where they lie: one of two lists of 512 KiB
 * (RW_DYN), from its start, emptied once a step. Each image is recorded at the same place; what it wrote there is kept
 * here and put back as it starts, the step's own last. */
enum { RW_REC_WORDS = 0x80000 / 4 };
static uint32_t g_rw_rec[RW_IMAGES + 1][RW_REC_WORDS], g_rw_rec_n[RW_IMAGES + 1], g_rw_rec_at;
static void rw_rec_keep(Context *ctx, uint32_t k) {
    const uint32_t list = mem_read32(ctx, RW_DYN + 4u) == g_rw_rec_at ? RW_DYN : RW_DYN + RW_DYN_SIZE / 2u;
    const uint32_t n = mem_read32(ctx, list + 0xCu) / 4u;
    g_rw_rec_n[k] = n < RW_REC_WORDS ? n : RW_REC_WORDS;
    for (uint32_t w = 0; w < g_rw_rec_n[k]; ++w) g_rw_rec[k][w] = mem_read32(ctx, g_rw_rec_at + w * 4u);
}
static void rw_rec_back(Context *ctx, uint32_t k) {
    for (uint32_t w = 0; w < g_rw_rec_n[k]; ++w) mem_write32(ctx, g_rw_rec_at + w * 4u, g_rw_rec[k][w]);
}

/* the scene's draw (f_0010B4B0 calls it at 0x0010B554) */
RECOMP_OVERRIDE(0x0011375C) {
    const uint32_t a0 = ctx->r[0], saved_lr = ctx->r[14];
    if (g_rw_inner || saved_lr != RW_DRAW_LR) {
        CALL(RECOMP_ORIGINAL(0x0011375C));
        return;
    }
    const uint32_t sl = mem_read32(ctx, RW_G_SL);
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0011375Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[14] = saved_lr;
    const uint32_t list = mem_read32(ctx, RW_G_NNGX + 0x9Cu);
    if (!enabled || !sl || (int32_t)mem_read32(ctx, sl) < 1 || !list) {
        CALL(RECOMP_ORIGINAL(0x0011375C));
        return;
    }

    /* the step before's list waited for and its picture shown before this step's images begin (the game waits for it in
     * the frame end, after this draw): the host reads that list as the step's last, not as one of this step's images */
    if (!g_rw_shown) {
        g_rw_shown = 1u;
        if (!rw_call_arm(ctx, RW_WAIT)) return;
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0011375Cu, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0011375Cu, 0xF0u);
    }
    ctx->r[0] = 2u; /* the game draws every image; the host places what the overrides above hand it, by its address or
                     * name, and blends nothing of the list */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x0011375Cu, 0xF0u);
    const uint32_t count = ctx->r[0] ? (ctx->r[0] < RW_IMAGES ? ctx->r[0] : RW_IMAGES) : 1u;

    uint32_t dyn0[RW_DYN_SIZE / 4u];
    for (uint32_t w = 0; w < RW_DYN_SIZE / 4u; ++w) dyn0[w] = mem_read32(ctx, RW_DYN + w * 4u);

    /* the step's own image first, drawn where the console draws it */
    ctx->r[0] = count - 1u;
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x0011375Cu, 0xF0u);
    ++g_rw_gen;
    g_rw_inner = 1u, g_rw_draw = 1u;
    ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
    if (!rw_call_arm(ctx, RW_DRAW)) return;
    g_rw_draw = 0u, g_rw_inner = 0u;

    /* the images before it, each after it in the command buffer, the requests and the changing data's buffers; all put
     * back as the step's own draw left them */
    uint32_t header[RW_HEADER / 4u];
    for (uint32_t w = 0; w < RW_HEADER / 4u; ++w) header[w] = mem_read32(ctx, list + w * 4u);
    const uint32_t cursor = mem_read32(ctx, RW_CURSOR), base = header[1], room = header[2], own_n = header[8];
    const uint8_t n11 = mem_read8(ctx, RW_G_NNGX + 0x11u), n12 = mem_read8(ctx, RW_G_NNGX + 0x12u),
                  n18 = mem_read8(ctx, RW_G_NNGX + 0x18u);
    uint32_t dyn[RW_DYN_SIZE / 4u];
    for (uint32_t w = 0; w < RW_DYN_SIZE / 4u; ++w) dyn[w] = mem_read32(ctx, RW_DYN + w * 4u);
    uint32_t at = (header[3] + 0xFFu) & ~0xFFu; /* where the next image writes its commands */
    g_rw_pending = 0u, g_rw_count = count;
    g_rw_rec_at = 0u;
    for (uint32_t i = 0, arr = header[6]; i < own_n; ++i) {
        const uint32_t from = mem_read32(ctx, arr + i * RW_REQ_WORDS * 4u + 4u);
        if (mem_read32(ctx, arr + i * RW_REQ_WORDS * 4u) == 1u && (from == dyn[1] || from == dyn[1 + RW_DYN_SIZE / 8u])) g_rw_rec_at = from;
    }
    if (g_rw_rec_at) rw_rec_keep(ctx, RW_IMAGES);
    else g_rw_rec_n[RW_IMAGES] = 0u;
    for (uint32_t sub = 0; sub + 1u < count && at < room / 2u && header[3] == header[5]; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x0011375Cu, 0xF0u);
        mem_write32(ctx, list + 0xCu, at), mem_write32(ctx, list + 0x14u, at);
        mem_write32(ctx, RW_CURSOR, base + at);
        for (uint32_t w = 0; w < RW_DYN_SIZE / 4u; ++w) mem_write32(ctx, RW_DYN + w * 4u, dyn0[w]);
        ++g_rw_gen;
        g_rw_inner = 1u, g_rw_draw = 1u;
        ctx->r[0] = a0, ctx->r[1] = ctx->r[2] = ctx->r[3] = 0u;
        const int ok = rw_call_arm(ctx, RW_DRAW);
        g_rw_draw = 0u, g_rw_inner = 0u;
        if (!ok) return;
        const uint32_t n = mem_read32(ctx, list + 0x20u), arr = mem_read32(ctx, list + 0x18u), end = mem_read32(ctx, list + 0xCu);
        const uint32_t mine = n > own_n ? n - own_n : 0u;
        uint32_t *kept = g_rw_kept[g_rw_pending];
        for (uint32_t i = 0; i < mine && mine <= RW_REQS; ++i)
            for (uint32_t w = 0; w < RW_REQ_WORDS; ++w)
                kept[i * RW_REQ_WORDS + w] = mem_read32(ctx, arr + ((own_n + i) * RW_REQ_WORDS + w) * 4u);
        mem_write32(ctx, list + 0x20u, own_n);
        mem_write8(ctx, RW_G_NNGX + 0x11u, n11), mem_write8(ctx, RW_G_NNGX + 0x12u, n12), mem_write8(ctx, RW_G_NNGX + 0x18u, n18);
        if (!mine || mine > RW_REQS || mem_read32(ctx, list + 0x2Cu) != 0x300u || end >= room || !rw_jobs(kept, mine))
            break; /* not a list laid out as this game's: the images before the last left out */
        g_rw_rec_n[g_rw_pending] = 0u;
        if (g_rw_rec_at) rw_rec_keep(ctx, g_rw_pending);
        g_rw_kept_n[g_rw_pending++] = mine;
        at = (end + 0xFFu) & ~0xFFu;
    }
    for (uint32_t w = 0; w < RW_HEADER / 4u; ++w) mem_write32(ctx, list + w * 4u, header[w]);
    mem_write32(ctx, RW_CURSOR, cursor);
    mem_write8(ctx, RW_G_NNGX + 0x11u, n11), mem_write8(ctx, RW_G_NNGX + 0x12u, n12), mem_write8(ctx, RW_G_NNGX + 0x18u, n18);
    for (uint32_t w = 0; w < RW_DYN_SIZE / 4u; ++w) mem_write32(ctx, RW_DYN + w * 4u, dyn[w]);
    rw_rec_back(ctx, RW_IMAGES);
    ctx->r[0] = count - 1u; /* the host told again: the step's own image is the one under way */
    ctx->r[1] = count;
    ctx->r[12] = 52u;
    SVC(0x0011375Cu, 0xF0u);
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist(): the step's list started by the frame end (return 0x001292C8), past the game's wait for the display's
 * refresh: the images before the step's last run and shown first, then the step's own, its picture shown at the wait
 * for it */
RECOMP_OVERRIDE(0x0015CD64) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr == RW_KICK_LR && g_rw_pending) {
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
        const uint32_t scratch = (ctx->r[13] - 0x80u) & ~7u; /* below the stack's top: the words handed to native 80 */
        const uint32_t pending = g_rw_pending;
        g_rw_pending = 0u;
        for (uint32_t k = 0; k < pending; ++k) {
            ctx->r[0] = k;
            ctx->r[1] = g_rw_count;
            ctx->r[12] = 52u;
            SVC(0x0015CD64u, 0xF0u);
            const uint32_t nj = rw_jobs(g_rw_kept[k], g_rw_kept_n[k]);
            rw_rec_back(ctx, k);
            ctx->r[12] = 75u; /* the bottom screen: the last picture made */
            SVC(0x0015CD64u, 0xF0u);
            for (uint32_t j = 0; j < nj; ++j) {
                for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, g_rw_jobs[j][w]);
                ctx->r[0] = scratch;
                ctx->r[12] = 80u;
                SVC(0x0015CD64u, 0xF0u);
            }
            ctx->r[12] = 53u; /* subframe_end */
            SVC(0x0015CD64u, 0xF0u);
            ctx->r[0] = 7u; /* the picture this image's transfer made, into the host's queue */
            ctx->r[12] = 54u;
            SVC(0x0015CD64u, 0xF0u);
            /* no native 63 here: the step's timing starts at the draw (native 51), so after the vsync wait every
               image looked late and was given up (2695 in 6000 frames); the host's queue paces them */
        }
        rw_rec_back(ctx, RW_IMAGES);
        ctx->r[0] = g_rw_count - 1u; /* the step's own image again */
        ctx->r[1] = g_rw_count;
        ctx->r[12] = 52u;
        SVC(0x0015CD64u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[14] = saved_lr;
    }
    if (saved_lr == RW_KICK_LR) g_rw_shown = 0u; /* before CALL: what follows it is skipped when a slice ends inside */
    CALL(RECOMP_ORIGINAL(0x0015CD64));
}

/* nngxWaitCmdlistDone(): the game waits for the step's list at the next step (return 0x00129328): its picture is made,
 * shown now (when the draw above has not shown it already) */
RECOMP_OVERRIDE(0x0014E300) {
    const uint32_t saved_lr = ctx->r[14];
    CALL(RECOMP_ORIGINAL(0x0014E300));
    if (saved_lr == RW_WAIT_LR && !g_rw_shown) {
        g_rw_shown = 1u;
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0014E300u, 0xF0u);
        ctx->r[0] = 7u;
        ctx->r[12] = 54u;
        SVC(0x0014E300u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12;
    }
    RETURN_TO(saved_lr);
}
