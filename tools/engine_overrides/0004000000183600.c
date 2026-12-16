#include "overrides.h"

/*
 * Kirby: Planet Robobot (EUR, 0004000000183600) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * HAL Laboratory's loop (f_0x00101C20, once per step, 60 a second), decompiled:
 *   the scene's draw (f_0x00101908(this, scene): for each of the three views, the scene's own draw, vt+0x18, into the
 *   command list; the list is started at once (mode 0 of the GFX object, f_0x0040A25C) or at the submit);
 *   the scene's logic (vt+0x0C), the list submitted (f_0x0040A2B0: split, run, waited for, stopped) and shown
 *   (f_0x00409CB0); the scene's logic (vt+0x10).
 * Here the draw runs once per image shown (K a step, 2 or 3 at 144): the images before the last are drawn into a list
 * that is not started early, submitted at once (as the submit does it with the GFX object's mode forced to 2), the
 * transfer published, the image given to the host's queue; the last one is the game's own course (its submit and
 * present, f_0x0040A2B0 and f_0x00409CB0 below). The logic runs once. The host places each matrix the game sends
 * (by the address the game reads it from) where it is at the image's time.
 * Before (bench-ref/avant-manques/0004000000183600.c.avant-redessin): the finished list replayed, its matrices paired by rank.
 */

enum { kpr_SENTINEL = 0x00101DCCu };

static uint32_t g_kpr_inner = 0u;   /* the override's own call of the draw: the game's code runs as it is */
static uint32_t g_kpr_defer = 0u;   /* the draw of an image before the last: its list is not started early */
static uint32_t g_kpr_gfx = 0u;     /* the GFX object, seen by the draw's call of the begin */
static uint32_t g_kpr_need_present = 0u;
static uint32_t g_kpr_draw = 0u;    /* the override's own draw is under way: the matrices sent are the host's to place */
static uint32_t g_kpr_image = 0u;   /* the images drawn, counted */
static uint32_t g_kpr_n54 = 0u, g_kpr_nlast = 0u;
static uint32_t g_kpr_tick = 0u;    /* the steps drawn, counted */
static uint32_t g_kpr_alpha = 0x3F800000u; /* this image's place between the step before and this one (float bits) */

#include <stdlib.h>
static void kpr_listpass(Context *ctx, uint32_t a, uint32_t b, uint32_t alpha_bits, uint32_t salt);
static void kpr_reqpass(Context *ctx, uint32_t lp0);
static void kpr_undo(Context *ctx);
static void kpr_walk(Context *ctx, uint32_t a, uint32_t bytes, int depth, uint32_t *seen, uint32_t *jr);

static inline int kpr_call_arm_inner(Context *ctx, uint32_t entry, uint32_t sentinel) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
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
        /* the translated code came all the way back for the host to carry on from r15 (calls nested too deep, say):
         * carried on here (New Super Mario Bros. 2 stopped on half its courses without it) */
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
static inline int kpr_call_arm(Context *ctx, uint32_t entry, uint32_t sentinel) { return kpr_call_arm_inner(ctx, entry, sentinel); }

/* the begin of a list (r0 = GFX object): not started early while an image before the last is drawn */
RECOMP_OVERRIDE(0x0040A25C) {
    g_kpr_gfx = ctx->r[0];
    if (g_kpr_defer) {
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x0040A25C));
}

/* the scene's draw (r0 = this, r1 = the scene) */
RECOMP_OVERRIDE(0x00101908) {
    if (g_kpr_inner) {
        CALL(RECOMP_ORIGINAL(0x00101908));
        return;
    }
    const uint32_t self = ctx->r[0], scene = ctx->r[1];
    const uint32_t saved_lr = ctx->r[14];
    kpr_undo(ctx); /* anything left by a step cut short */
    

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00101908u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (!enabled || !(int8_t)mem_read8(ctx, self + 4u + 0x11u)) { /* no draw this step: the game's own function */
        ctx->r[0] = self, ctx->r[1] = scene;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00101908));
        return;
    }

    ctx->r[0] = 2u; /* 2: the game draws every image itself, one image per refresh of the display */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x00101908u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    
    const uint32_t g_nngx = mem_read32(ctx, 0x005D8524u);
    const uint32_t g_nngx_swap = mem_read32(ctx, 0x00105B44u);

    ++g_kpr_tick;
    
    for (uint32_t sub = 0; sub + 1u < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00101908u, 0xF0u);
        g_kpr_alpha = ctx->r[0];

        g_kpr_gfx = 0u;
        g_kpr_defer = 1u, g_kpr_inner = 1u, g_kpr_draw = 1u, ++g_kpr_image;
        ctx->r[0] = self, ctx->r[1] = scene;
        
        
        const uint32_t lp0 = mem_read32(ctx, 0x006E8104u);
        const int drawn = kpr_call_arm(ctx, 0x00101908u, kpr_SENTINEL);
        
        kpr_listpass(ctx, lp0, mem_read32(ctx, 0x006E8104u), g_kpr_alpha, 0u); kpr_reqpass(ctx, lp0);
        
        g_kpr_defer = 0u, g_kpr_inner = 0u, g_kpr_draw = 0u;
        const uint32_t gfx = g_kpr_gfx;
        if (!drawn) { kpr_undo(ctx); return; }
        if (!gfx) { /* nothing drawn after all */
            
            ctx->r[12] = 53u;
            SVC(0x00101908u, 0xF0u);
            break;
        }

        /* the list submitted: the game's own, with the GFX object's mode forced to 2 (started here, run, waited for) */
        if (!kpr_call_arm(ctx, 0x004F8580u, kpr_SENTINEL)) { kpr_undo(ctx); return; }
        const uint8_t orig_mode = mem_read8(ctx, gfx + 0xC0u);
        mem_write8(ctx, gfx + 0xC0u, 2u);
        g_kpr_inner = 1u;
        ctx->r[0] = gfx;
        const int ok = kpr_call_arm(ctx, 0x0040A2B0u, 0x0040A2B4u);
        g_kpr_inner = 0u;
        mem_write8(ctx, gfx + 0xC0u, orig_mode);

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x00101908u, 0xF0u);
        if (!ok) { kpr_undo(ctx); return; }

        /* publish the transfer by nngxSwapbuffers(0x402) WITHOUT flipping the swap index */
        const uint32_t swap0 = g_nngx_swap ? mem_read32(ctx, g_nngx_swap + 0x14Cu) : 0u;
        const uint32_t swap1 = g_nngx_swap ? mem_read32(ctx, g_nngx_swap + 0x150u) : 0u;
        ctx->r[0] = 0x00000402u;
        if (!kpr_call_arm(ctx, 0x001059B4u, 0x0040A2B4u)) { kpr_undo(ctx); return; }
        if (g_nngx_swap) {
            mem_write32(ctx, g_nngx_swap + 0x14Cu, swap0);
            mem_write32(ctx, g_nngx_swap + 0x150u, swap1);
        }

        
        ctx->r[0] = 5u; /* 5: the image just drawn, into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u; ++g_kpr_n54;
        SVC(0x00101908u, 0xF0u);

        /* budget guard without a mid-step sleep: when late, straight to the step's last image */
        kpr_undo(ctx);
        ctx->r[12] = 63u;
        SVC(0x00101908u, 0xF0u);
        if (ctx->r[2]) break;
    }
    (void)g_nngx;

    /* the last image: the game's own draw (and, after it, its own submit and present) */
    ctx->r[0] = sub_count - 1u;
    ctx->r[1] = sub_count;
    ctx->r[12] = 52u;
    SVC(0x00101908u, 0xF0u);
    g_kpr_alpha = ctx->r[0]; /* the last image's own place: below 1 when the display's refreshes do not fall on the step's end */
    
    g_kpr_draw = 1u, ++g_kpr_image;
    ctx->r[0] = self, ctx->r[1] = scene;
    ctx->r[14] = saved_lr;
    
        const uint32_t lp0 = mem_read32(ctx, 0x006E8104u);
    /* the game's own draw, called as the others (a slice ended inside it: the frames below are the run loop's, and the
     * end of this function would never run: the last image's present was lost on 6 % of the steps) */
    g_kpr_inner = 1u;
    const int last_ok = kpr_call_arm(ctx, 0x00101908u, kpr_SENTINEL);
    g_kpr_inner = 0u;
    if (!last_ok) { kpr_undo(ctx); return; }
    const uint32_t ret_pc = saved_lr;
    
        kpr_listpass(ctx, lp0, mem_read32(ctx, 0x006E8104u), g_kpr_alpha, 0u); kpr_reqpass(ctx, lp0);
    g_kpr_draw = 0u;
    kpr_undo(ctx);
    ctx->r[12] = 53u; /* the last image is drawn */
    SVC(0x00101908u, 0xF0u);
    g_kpr_need_present = 1u;
    
    
    
    RETURN_TO(ret_pc);
}

/* the present (right after the submit): the last image of the step, into the host's queue */
RECOMP_OVERRIDE(0x00409CB0) {
    
    CALL(RECOMP_ORIGINAL(0x00409CB0));
    if (g_kpr_need_present) {
        const uint32_t ret_pc = ctx->r[15] | (ctx->thumb ? 1u : 0u);
        const uint32_t ret_r0 = ctx->r[0];
        g_kpr_need_present = 0u;

        ctx->r[0] = 5u;
        ctx->r[12] = 54u; ++g_kpr_n54; ++g_kpr_nlast;
        SVC(0x00409CB0u, 0xF0u);

        ctx->r[0] = ret_r0;
        RETURN_TO(ret_pc);
    }
}

/* a 3x4 matrix written into a list (r0 = the place, r1 = the matrix, r2 = the header word): while the override draws,
 * the host writes it where the matrix read from that address is at the image's time */
RECOMP_OVERRIDE(0x004F8E44) {
    
    if (g_kpr_draw) {
        const uint32_t dst = ctx->r[0], src = ctx->r[1];
        const uint32_t lr = ctx->r[14];
        /* the sends from a copy on the stack are followed by a name: the pass's object (r4 of the pass: the view),
         * the mesh (r7 of the mesh's draw: its first matrix, and +1 its second) */
        /* the matrix at f_0052E2.. is the one result in a scratch place, the same for each object: followed by its place in
         * the finished list instead (hook-list.c) */
        /* Planet Robobot draws the scene into lists of its own, outside the one the pass reads: there each such matrix
         * (a skinned model's bones, Kirby's pose on the map) is followed by its place in the list, the same from step to step */
        if (lr == 0x00567A34u) {
            ctx->r[3] = dst;
            ctx->r[12] = 77u;
            SVC(0x004F8E44u, 0xF0u);
            if (ctx->r[12]) { RETURN_TO(ctx->r[14]); return; }
            CALL(RECOMP_ORIGINAL(0x004F8E44)); return;
        }
        /* named only when copied on the stack: a matrix read from its own place is followed by that place (the mesh's name
         * is shared by its draws: its second matrix, from an object, put the glass bulbs' reflections wrong) */
        const int on_stack = src + 0x20000u - ctx->r[13] < 0x40000u;
        /* a mesh's two matrices copied on the stack (lr 0x471CAC, 0x471CD0) are named by their place in the list: r7 there is the
         * material, shared by tens of meshes (named by it, the far background of level 1-1 was put out of sight, and those
         * meshes moved only at the steps) */
        const uint32_t key = !on_stack ? 0u : lr == 0x00471DCCu ? ctx->r[4] : (lr == 0x00471CACu || lr == 0x00471CD0u) ? ctx->r[0] ^ 0x80000000u : 0u;
        
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x004F8E44u, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x004F8E44));
}

/* the same for a 4x4 matrix (the projection) */
RECOMP_OVERRIDE(0x004F8E80) {
    
    if (g_kpr_draw) {
        const uint32_t dst = ctx->r[0], src = ctx->r[1];
        ctx->r[12] = 22u;
        SVC(0x004F8E80u, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x004F8E80));
}
/* the Mtx34 copy (f_0040EED4: 12 floats from r1 to r0, row by row): at the two places where the draw copies an
 * object's world matrix (object+0x80) into the shader's matrix pool / a temporary, the host places it (by the object's
 * address) where it is at the image's time; its rows come back in the order the host writes uniforms (w first) and
 * are turned round into the game's */
RECOMP_OVERRIDE(0x0051D760) {
    const uint32_t lr = ctx->r[14];
    
    if (g_kpr_draw && (lr == 0x00657080u || lr == 0x006571A0u)) {
        const uint32_t dst = ctx->r[0], src = ctx->r[1], tmp = ctx->r[13] - 0x40u;
        ctx->r[0] = tmp;
        ctx->r[3] = 0u;
        ctx->r[12] = 78u;
        SVC(0x0051D760u, 0xF0u);
        if (ctx->r[12]) {
            for (uint32_t i = 0; i < 3u; ++i)
                for (uint32_t k = 0; k < 4u; ++k) mem_write32(ctx, dst + (i * 4u + k) * 4u, mem_read32(ctx, tmp + (i * 4u + 3u - k) * 4u));
            ctx->r[0] = dst, ctx->r[1] = src + 24u, ctx->r[2] = dst + 24u;
            RETURN_TO(lr);
            return;
        }
        ctx->r[0] = dst, ctx->r[1] = src;
    }
    CALL(RECOMP_ORIGINAL(0x0051D760));
}

/* the UI quad's caller (f_00587CD4(this, list, node, colours, ..)): the quad's opacity (node+0xB5) and colours
 * (colours+0x10..0x17) are the step's; while the override draws they are given the value between the step before's and
 * this step's, by the image's place (fades, menu transitions), then put back. Named by the node */
enum { KPR_Q_N = 4096, KPR_Q_B = 9 };
static struct { uint32_t obj, tick; uint8_t prev[KPR_Q_B], cur[KPR_Q_B]; } g_kpr_q[KPR_Q_N];
RECOMP_OVERRIDE(0x0063D78C) {
    if (!g_kpr_draw) {
        CALL(RECOMP_ORIGINAL(0x0063D78C));
        return;
    }
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], node = ctx->r[2], col = ctx->r[3], lr = ctx->r[14];
    float alpha;
    memcpy(&alpha, &g_kpr_alpha, 4);
    uint8_t saved[KPR_Q_B], now[KPR_Q_B];
    now[0] = mem_read8(ctx, node + 0xB5u);
    for (uint32_t i = 0; i < 8u; ++i) now[1u + i] = mem_read8(ctx, col + 0x10u + i);
    typeof(g_kpr_q[0]) *e = &g_kpr_q[(node >> 4) % KPR_Q_N];
    if (e->obj != node || e->tick != g_kpr_tick) {
        const int follows = e->obj == node && e->tick + 1u == g_kpr_tick;
        if (follows) memcpy(e->prev, e->cur, KPR_Q_B);
        memcpy(e->cur, now, KPR_Q_B);
        if (!follows) memcpy(e->prev, e->cur, KPR_Q_B);
        e->obj = node, e->tick = g_kpr_tick;
    }
    for (uint32_t i = 0; i < KPR_Q_B; ++i) {
        saved[i] = now[i];
        const float v = (float)e->prev[i] + ((float)e->cur[i] - (float)e->prev[i]) * alpha;
        const uint8_t b = (uint8_t)(v + 0.5f);
        if (i == 0) mem_write8(ctx, node + 0xB5u, b); else mem_write8(ctx, col + 0x10u + i - 1u, b);
    }
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = node, ctx->r[3] = col, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x0063D78C));
    const uint32_t ret_pc = ctx->r[15] | (ctx->thumb ? 1u : 0u), result = ctx->r[0];
    mem_write8(ctx, node + 0xB5u, saved[0]);
    for (uint32_t i = 0; i < 8u; ++i) mem_write8(ctx, col + 0x10u + i, saved[1u + i]);
    ctx->r[0] = result;
    RETURN_TO(ret_pc);
}

/* what the game leaves at the step's rate in the list it builds for an image: its shader uniform blocks (a colour, a
 * fade's, a scroll: 1 or 2 vec4; a 3x4 or 4x4 matrix; a palette of bones, 3 vec4 each), that the host's own
 * blending of command lists puts between the step before's and this step's. Read off the finished list, before it is
 * submitted: each block is paired with the same one of the step before (same register, size, textures set up for the
 * draw and place among those), and given the value by the image's place. A step's own image is only noted.
 *  - 1 or 2 vec4: a value that jumps (more than 0.4 of its size) or goes from a whole number to another is left at
 *    the step's;
 *  - matrices: the same for each, and a rotation turning by more than 0.3 an element in a step is left;
 *  - a block that already differs between the images of a step was placed by the game itself (the sends it follows
 *    through the host): left alone, and so is one that did the step before.
 * Layout of a block: [param = the first word][header 0x2C1..0x2C8][the other words], w z y x for each vec4, after a
 * 0x2C0 command naming the register and the word type. */
enum { KPR_L_SMALL = 32, KPR_L_BIG = 384, KPR_L_NS = 65536, KPR_L_NB = 1024, KPR_L_CNT = 4096, KPR_L_WAYS = 8 };
typedef struct { uint64_t key; uint32_t tick, nv; uint8_t varied, pvaried; float prev[KPR_L_SMALL], cur[KPR_L_SMALL]; } kpr_lent_s;
typedef struct { uint64_t key; uint32_t tick, nv; uint8_t varied, pvaried; float prev[KPR_L_BIG], cur[KPR_L_BIG]; } kpr_lent_b;
static kpr_lent_s g_kpr_ls[KPR_L_NS];
static kpr_lent_b g_kpr_lb[KPR_L_NB];
/* a block's entry: one of KPR_L_WAYS places after its slot, its own or else the one unused the longest (a level's chained
 * lists hold far more blocks than one place each can keep: level 3-6's water was thrown out before its next step) */
#define KPR_L_FIND(T, N, KEY) do { \
        const uint32_t h_ = (uint32_t)((KEY) >> 24) % (N); e = &T[h_]; \
        for (uint32_t p_ = 0; p_ < KPR_L_WAYS; ++p_) { \
            const uint32_t s_ = (h_ + p_) % (N); \
            if (T[s_].key == (KEY)) { e = &T[s_]; break; } \
            if (g_kpr_tick - T[s_].tick > g_kpr_tick - e->tick) e = &T[s_]; \
        } \
    } while (0)
static struct { uint64_t base; uint32_t count, image; } g_kpr_lcnt[KPR_L_CNT];
static uint32_t g_kpr_limage;
/* the words the pass changes in the lists a list runs (kept from step to step: the game does not write them again), with
 * the game's: put back once the image is sent */
enum { KPR_UNDO_N = 65536 };
static struct { uint32_t addr, val; } g_kpr_undo[KPR_UNDO_N];
static uint32_t g_kpr_nundo;
static void kpr_put(uint32_t *w, uint32_t a, uint32_t idx, uint32_t v, uint32_t salt) {
    if (w[idx] == v) return;
    if (salt >> 31) {
        if (g_kpr_nundo >= KPR_UNDO_N) return; /* no room to put it back: left as the game wrote it */
        g_kpr_undo[g_kpr_nundo].addr = a + idx * 4u, g_kpr_undo[g_kpr_nundo].val = w[idx], ++g_kpr_nundo;
    }
    w[idx] = v;
}
static void kpr_putf(uint32_t *w, uint32_t a, uint32_t idx, float f, uint32_t salt) { uint32_t v; memcpy(&v, &f, 4); kpr_put(w, a, idx, v, salt); }
static void kpr_undo(Context *ctx) {
    while (g_kpr_nundo) { --g_kpr_nundo; mem_write32(ctx, g_kpr_undo[g_kpr_nundo].addr, g_kpr_undo[g_kpr_nundo].val); }
}
/* a combiner stage's constant colour (Planet Robobot's stage marker pulsing on the area map), the same way */
enum { KPR_L_NC = 4096 };
static struct { uint64_t key; uint32_t tick, prev, cur; uint8_t varied, pvaried; } g_kpr_lc[KPR_L_NC];
/* one register's word paired with the step before's: its entry when the image is placed and it moved over the step
 * (and not within either step), else 0 */
static const typeof(g_kpr_lc[0]) *kpr_lc(uint32_t salt, uint32_t reg, const uint32_t tex[3], uint32_t now, int place) {
    uint64_t base = (((uint64_t)salt << 20) ^ (0x10000u | reg)) * 0x9E3779B97F4A7C15ull;
    for (uint32_t u = 0; u < 3u; ++u) base = (base ^ (tex[u] & 0x0FFFFFFFu)) * 0x9E3779B97F4A7C15ull;
    typeof(g_kpr_lcnt[0]) *c = &g_kpr_lcnt[(base >> 20) % KPR_L_CNT];
    if (c->image != g_kpr_limage || c->base != base) c->image = g_kpr_limage, c->base = base, c->count = 0;
    const uint64_t key = base ^ ((uint64_t)(c->count++) * 0xC2B2AE3D27D4EB4Full);
    typeof(g_kpr_lc[0]) *e = &g_kpr_lc[(key >> 24) % KPR_L_NC];
    if (e->key != key) e->key = key, e->tick = g_kpr_tick - 1u, e->cur = now, e->varied = e->pvaried = 0u;
    if (e->tick != g_kpr_tick) {
        const int follows = e->tick + 1u == g_kpr_tick;
        e->prev = follows ? e->cur : now, e->cur = now;
        e->pvaried = follows ? e->varied : 0u, e->varied = 0u, e->tick = g_kpr_tick;
    } else if (e->cur != now) {
        e->varied = 1u;
        if (!place) e->cur = now;
    }
    return place && !e->varied && !e->pvaried && e->prev != e->cur ? e : 0;
}
/* half floats (the noise phase): normal numbers only, the rest as zero; rounded to the nearest */
static float kpr_h2f(uint32_t h) {
    const uint32_t ex = h >> 10 & 0x1Fu;
    if (!ex || ex == 0x1Fu) return 0.0f;
    const uint32_t b = (h & 0x8000u) << 16 | (ex + 112u) << 23 | (h & 0x3FFu) << 13;
    float f; memcpy(&f, &b, 4); return f;
}
static uint16_t kpr_f2h(float f) {
    uint32_t b; memcpy(&b, &f, 4);
    const int ex = (int)(b >> 23 & 0xFFu) - 112;
    if (ex <= 0 || ex >= 0x1F) return (uint16_t)(b >> 16 & 0x8000u);
    const uint32_t h = (b >> 16 & 0x8000u) | (uint32_t)ex << 10 | (b >> 13 & 0x3FFu);
    return (uint16_t)(h + ((b >> 12 & 1u) && ((b & 0xFFFu) || (h & 1u)) ? 1u : 0u)); /* to the nearest, ties to even */
}


/* a 3x4 matrix (rows of x y z w, w the translation) between two: the translation and the scales each on a line, the
   rotation by its quaternion on the short way; 0 where it is not a rotation with scales (the caller then blends the
   elements, or leaves them) */
static int kpr_m34lerp(const float *a, const float *b, float t, float *o) {
    float q[2][4], sc[2][3], tr[2][3];
    for (int m = 0; m < 2; ++m) {
        const float *x = m ? b : a;
        float r[3][3];
        for (int c = 0; c < 3; ++c) {
            const float l = sqrtf(x[c] * x[c] + x[4 + c] * x[4 + c] + x[8 + c] * x[8 + c]);
            if (!(l > 1e-6f)) return 0;
            sc[m][c] = l;
            for (int rr = 0; rr < 3; ++rr) r[rr][c] = x[rr * 4 + c] / l;
        }
        for (int c = 0; c < 3; ++c) tr[m][c] = x[c * 4 + 3];
        const float d01 = r[0][0] * r[0][1] + r[1][0] * r[1][1] + r[2][0] * r[2][1];
        const float d02 = r[0][0] * r[0][2] + r[1][0] * r[1][2] + r[2][0] * r[2][2];
        const float d12 = r[0][1] * r[0][2] + r[1][1] * r[1][2] + r[2][1] * r[2][2];
        const float det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) + r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
        if (fabsf(d01) > 0.02f || fabsf(d02) > 0.02f || fabsf(d12) > 0.02f || det < 0.9f) return 0;
        const float tc = r[0][0] + r[1][1] + r[2][2];
        float w, xx, yy, zz;
        if (tc > 0.0f) { const float sq = sqrtf(tc + 1.0f) * 2.0f; w = 0.25f * sq; xx = (r[2][1] - r[1][2]) / sq; yy = (r[0][2] - r[2][0]) / sq; zz = (r[1][0] - r[0][1]) / sq; }
        else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) { const float sq = sqrtf(1.0f + r[0][0] - r[1][1] - r[2][2]) * 2.0f; w = (r[2][1] - r[1][2]) / sq; xx = 0.25f * sq; yy = (r[0][1] + r[1][0]) / sq; zz = (r[0][2] + r[2][0]) / sq; }
        else if (r[1][1] > r[2][2]) { const float sq = sqrtf(1.0f + r[1][1] - r[0][0] - r[2][2]) * 2.0f; w = (r[0][2] - r[2][0]) / sq; xx = (r[0][1] + r[1][0]) / sq; yy = 0.25f * sq; zz = (r[1][2] + r[2][1]) / sq; }
        else { const float sq = sqrtf(1.0f + r[2][2] - r[0][0] - r[1][1]) * 2.0f; w = (r[1][0] - r[0][1]) / sq; xx = (r[0][2] + r[2][0]) / sq; yy = (r[1][2] + r[2][1]) / sq; zz = 0.25f * sq; }
        q[m][0] = w, q[m][1] = xx, q[m][2] = yy, q[m][3] = zz;
    }
    float dot = q[0][0] * q[1][0] + q[0][1] * q[1][1] + q[0][2] * q[1][2] + q[0][3] * q[1][3];
    float sgn = 1.0f;
    if (dot < 0.0f) dot = -dot, sgn = -1.0f;
    float k0 = 1.0f - t, k1 = t;
    if (dot < 0.9995f) { const float om = acosf(dot), so = sinf(om); k0 = sinf((1.0f - t) * om) / so; k1 = sinf(t * om) / so; }
    float qq[4];
    for (int i = 0; i < 4; ++i) qq[i] = k0 * q[0][i] + sgn * k1 * q[1][i];
    const float n = sqrtf(qq[0] * qq[0] + qq[1] * qq[1] + qq[2] * qq[2] + qq[3] * qq[3]);
    if (!(n > 1e-6f)) return 0;
    for (int i = 0; i < 4; ++i) qq[i] /= n;
    const float w = qq[0], x = qq[1], y = qq[2], z = qq[3];
    const float R[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                           {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                           {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    for (int c = 0; c < 3; ++c) {
        const float s = sc[0][c] + (sc[1][c] - sc[0][c]) * t;
        for (int rr = 0; rr < 3; ++rr) o[rr * 4 + c] = R[rr][c] * s;
    }
    for (int c = 0; c < 3; ++c) o[c * 4 + 3] = tr[0][c] + (tr[1][c] - tr[0][c]) * t;
    return 1;
}

static void kpr_listpass(Context *ctx, uint32_t a, uint32_t b, uint32_t alpha_bits, uint32_t salt) {
    float alpha;
    memcpy(&alpha, &alpha_bits, 4);
    if (!salt) ++g_kpr_limage;
    if (b <= a || b - a > 0x400000u) return;
    uint32_t *w = (uint32_t *)(FASTMEM(ctx) + a);
    const uint32_t n = (b - a) >> 2;
    const int place = alpha < 0.999f;
    uint32_t tex[3] = {0, 0, 0}, cur_reg = 0, cur_f32 = 0;
    for (uint32_t i = 0; i + 1u < n;) {
        const uint32_t hdr = w[i + 1u], reg = hdr & 0xFFFFu, extra = (hdr >> 20) & 0x7FFu, consec = hdr >> 31, mask = (hdr >> 16) & 0xFu;
        if (i + 2u + extra > n) break;
        if (reg == 0x2C0u) {
            cur_f32 = w[i] >> 31, cur_reg = w[i] & 0xFFu;
        } else if (reg <= 0x9Du && reg + (consec ? extra : 0u) >= 0x85u) {
            const uint32_t bits = ((mask & 1u) ? 0xFFu : 0u) | ((mask & 2u) ? 0xFF00u : 0u) | ((mask & 4u) ? 0xFF0000u : 0u) | ((mask & 8u) ? 0xFF000000u : 0u);
            static const uint32_t regs[3] = {0x85u, 0x95u, 0x9Du};
            for (uint32_t u = 0; u < 3u; ++u) {
                if (regs[u] < reg || regs[u] > reg + (consec ? extra : 0u)) continue;
                const uint32_t off = consec ? regs[u] - reg : extra;
                tex[u] = (tex[u] & ~bits) | ((off ? w[i + 1u + off] : w[i]) & bits);
            }
        } else if ((reg == 0xC3u || reg == 0xCBu || reg == 0xD3u || reg == 0xDBu || reg == 0xF3u || reg == 0xFBu) && extra == 0u && mask == 0xFu) {
            /* paired as the blocks are; each channel that moves by less than 0.4 by the image's place, the rest left */
            const typeof(g_kpr_lc[0]) *e = kpr_lc(salt, reg, tex, w[i], place);
            if (e) {
                uint32_t v = 0;
                for (uint32_t k = 0; k < 32u; k += 8u) {
                    const int x = (int)(e->prev >> k & 0xFFu), y = (int)(e->cur >> k & 0xFFu);
                    const int o = abs(y - x) > 102 ? y : (int)((float)x + (float)(y - x) * alpha + 0.5f);
                    v |= (uint32_t)o << k;
                }
                kpr_put(w, a, i, v, salt);
            }
        }
        if (reg <= 0xAAu && reg + (consec ? extra : 0u) >= 0xA9u && mask == 0xFu) {
            /* the procedural texture's noise phase (0xA9 u, 0xAA v: a half float over the amplitude), paired the same way:
             * placed when the amplitude stays and the phase moves a little (the circuit behind levels 6-5 and 6-8) */
            for (uint32_t r = 0xA9u; r <= 0xAAu; ++r) {
                if (r < reg || r > reg + (consec ? extra : 0u)) continue;
                const uint32_t off = consec ? r - reg : extra, at = off ? i + 1u + off : i;
                if (!consec && r != reg) continue;
                const typeof(g_kpr_lc[0]) *e = kpr_lc(salt, r, tex, w[at], place);
                if (!e || (e->prev & 0xFFFFu) != (e->cur & 0xFFFFu)) continue;
                const float x = kpr_h2f(e->prev >> 16), y = kpr_h2f(e->cur >> 16);
                if (!(x == x && y == y) || fabsf(y - x) > 0.4f * fmaxf(1.0f, fmaxf(fabsf(x), fabsf(y)))) continue;
                kpr_put(w, a, at, (e->cur & 0xFFFFu) | (uint32_t)kpr_f2h(x + (y - x) * alpha) << 16, salt);
            }
        }
        /* a block, or a vec4 or two sent in the same command as their register's number (0x2C0, then 0x2C1...: level 3-6) */
        const int inl = reg == 0x2C0u && consec && cur_f32 && extra >= 4u && extra <= 8u;
        if (inl || (reg >= 0x2C1u && reg <= 0x2C8u && cur_f32 && !consec)) {
            const uint32_t nw = inl ? extra : extra + 1u, nv = nw >> 2;
            const int pal = nv >= 6u && nv <= 96u && nv % 3u == 0u;
            const int blk = nv >= 5u && nv <= 32u && !pal; /* a layout's pane: its matrices and values, then the four corners' colours */
            /* in a skinned mesh's part (an odd name) only its palette: its other blocks put the next step's image wrong */
            if ((nw & 3u) == 0u && (pal || (!(salt & 1u) && (nv <= 4u || blk)))) {
                /* the block's place among the ones set up for the same draw */
                uint64_t base = (((uint64_t)salt << 16) ^ ((uint64_t)cur_reg << 8 | nv)) * 0x9E3779B97F4A7C15ull; /* the name in the low bits: the slot is taken from the middle ones */
                for (uint32_t u = 0; u < 3u; ++u) base = (base ^ (tex[u] & 0x0FFFFFFFu)) * 0x9E3779B97F4A7C15ull;
                typeof(g_kpr_lcnt[0]) *c = &g_kpr_lcnt[(base >> 20) % KPR_L_CNT];
                if (c->image != g_kpr_limage || c->base != base) c->image = g_kpr_limage, c->base = base, c->count = 0;
                const uint64_t key = base ^ ((uint64_t)(c->count++) * 0xC2B2AE3D27D4EB4Full);
                const uint32_t r0 = 0u, rows = nv, nf = rows * 4u, cf = blk ? (nv - 4u) * 4u : 0u; /* a pane: its values, then (from cf) its corners' colours */
                uint32_t at[KPR_L_BIG];
                float now[KPR_L_BIG];
                for (uint32_t r = 0; r < rows; ++r)
                    for (uint32_t k = 0; k < 4u; ++k) {
                        const uint32_t widx = (r0 + r) * 4u + (3u - k);
                        at[r * 4u + k] = inl ? i + 2u + widx : widx ? i + 1u + widx : i;
                        memcpy(&now[r * 4u + k], &w[at[r * 4u + k]], 4);
                    }
                float *prev, *cur;
                uint8_t *varied, *pvaried;
                uint32_t *tick;
                if (nf <= KPR_L_SMALL) {
                    kpr_lent_s *e; KPR_L_FIND(g_kpr_ls, KPR_L_NS, key);
                    if (e->key != key || e->nv != nv) { e->key = key, e->nv = nv, e->tick = g_kpr_tick - 1u, e->varied = e->pvaried = 0u; memcpy(e->cur, now, nf * 4u); }
                    prev = e->prev, cur = e->cur, varied = &e->varied, pvaried = &e->pvaried, tick = &e->tick;
                } else {
                    kpr_lent_b *e; KPR_L_FIND(g_kpr_lb, KPR_L_NB, key);
                    if (e->key != key || e->nv != nv) { e->key = key, e->nv = nv, e->tick = g_kpr_tick - 1u, e->varied = e->pvaried = 0u; memcpy(e->cur, now, nf * 4u); }
                    prev = e->prev, cur = e->cur, varied = &e->varied, pvaried = &e->pvaried, tick = &e->tick;
                }
                if (*tick != g_kpr_tick) {
                    const int follows = *tick + 1u == g_kpr_tick;
                    if (follows) memcpy(prev, cur, nf * 4u);
                    memcpy(cur, now, nf * 4u);
                    if (!follows) memcpy(prev, cur, nf * 4u);
                    *pvaried = follows ? *varied : 0u, *varied = 0u, *tick = g_kpr_tick;
                } else if (memcmp(cur, now, nf * 4u)) {
                    *varied = 1u;
                    if (!place) memcpy(cur, now, nf * 4u); /* the step's own image: what the game ended at */
                }
                if (blk) {
                    /* the corners' colours, when all of them are in 0-1: each value that moves a little on its way, the rest left at the step's;
                     * a tail out of 0-1 is no colour (a material's texture scroll, the water of level 3-6) and is placed as the values are */
                    int colours = 1;
                    for (uint32_t k = cf; k < nf && colours; ++k) colours = prev[k] >= 0.0f && prev[k] <= 1.0f && cur[k] >= 0.0f && cur[k] <= 1.0f;
                    const int unit = colours && place && memcmp(prev + cf, cur + cf, (nf - cf) * 4u) != 0;
                    const uint32_t vend = colours ? cf : nf;
                    for (uint32_t k = cf; unit && k < nf; ++k) {
                        const float x = prev[k], y = cur[k];
                        if (x == y || fabsf(y - x) > 0.4f || (x == floorf(x) && y == floorf(y))) continue;
                        const float v = x + (y - x) * alpha;
                        kpr_putf(w, a, at[k], v, salt);
                    }
                    /* its values (a layer's scroll, its place): each that moves a little, by the image's place; one that jumps or
                     * goes from a whole number to another is left at the step's (Planet Robobot's sky behind Kirby on the map) */
                    for (uint32_t k = 0; place && !*varied && !*pvaried && k < vend; ++k) {
                        const float x = prev[k], y = cur[k];
                        if (!(x == x && y == y) || x == y || fabsf(y - x) > 0.4f * fmaxf(1.0f, fmaxf(fabsf(x), fabsf(y))) || (x == floorf(x) && y == floorf(y))) continue;
                        const float v = x + (y - x) * alpha;
                        kpr_putf(w, a, at[k], v, salt);
                    }
                } else if (place && !(nv > 2u && (*varied || *pvaried))) {
                    const uint32_t piece = nv <= 2u ? nf : nv == 4u ? 16u : 12u;
                    for (uint32_t p = 0; p * piece < nf; ++p) {
                        const float *x = prev + p * piece, *y = cur + p * piece;
                        int ok = 1, changed = 0;
                        for (uint32_t k = 0; k < piece && ok; ++k) {
                            if (!(x[k] == x[k] && y[k] == y[k])) { ok = 0; break; }
                            if (x[k] == y[k]) continue;
                            changed = 1;
                            /* a vec4 or the 4x4's last row: a value that jumps, or goes from a whole number to another, is left;
                               a matrix: only its translation is judged that way */
                            if (nv <= 2u || k >= 12u) { if (fabsf(y[k] - x[k]) > 0.4f * fmaxf(1.0f, fmaxf(fabsf(x[k]), fabsf(y[k]))) || (x[k] == floorf(x[k]) && y[k] == floorf(y[k]))) ok = 0; }
                            else if ((k & 3u) == 3u && fabsf(y[k] - x[k]) > 0.4f * fmaxf(1.0f, fmaxf(fabsf(x[k]), fabsf(y[k])))) ok = 0;
                        }
                        if (!ok || !changed) continue;
                        float o[16];
                        if (nv > 2u && kpr_m34lerp(x, y, alpha, o)) {
                            for (uint32_t k = 12u; k < piece; ++k) o[k] = x[k] + (y[k] - x[k]) * alpha;
                        } else {
                            int rot = 1;
                            for (uint32_t k = 0; k < piece; ++k) if (nv > 2u && (k & 3u) < 3u && k < 12u && fabsf(y[k] - x[k]) > 0.3f) rot = 0;
                            if (!rot) continue;
                            for (uint32_t k = 0; k < piece; ++k) o[k] = x[k] + (y[k] - x[k]) * alpha;
                        }
                        for (uint32_t k = 0; k < piece; ++k) kpr_putf(w, a, at[p * piece + k], o[k], salt);
                    }
                }
            }
        }
        i += 2u + extra;
        i += i & 1u;
    }
}



/* a skinned mesh's bones (f_0013EE18, f_0013F1E0: r1 = the list's cursor, r3 = the mesh): written straight into the
 * scene's own list, out of the pass's reach; the part written is given to the pass, named by the mesh (Kirby's pose) */
static void kpr_skin(Context *ctx, void (*fn)(Context *)) {
    if (!g_kpr_draw) { CALL(fn); return; }
    const uint32_t cp = ctx->r[1], a = mem_read32(ctx, cp), salt = ctx->r[3] | 1u;
    CALL(fn);
    const uint32_t ret_pc = ctx->r[15] | (ctx->thumb ? 1u : 0u), result = ctx->r[0];
    kpr_listpass(ctx, a, mem_read32(ctx, cp), g_kpr_alpha, salt);
    ctx->r[0] = result;
    RETURN_TO(ret_pc);
}
RECOMP_OVERRIDE(0x0013EE18) { kpr_skin(ctx, RECOMP_ORIGINAL(0x0013EE18)); }
RECOMP_OVERRIDE(0x0013F1E0) { kpr_skin(ctx, RECOMP_ORIGINAL(0x0013F1E0)); }

/* the scene's own lists (requests to run a list, 7 words each, at the bound list's +0x18, their count at +0x20): built
 * apart from the one the pass reads (Planet Robobot's area maps: the sparkles' uniforms, the materials' colours); each
 * given to the pass, named by its place among the requests */
static void kpr_reqpass(Context *ctx, uint32_t lp0) {
    const uint32_t cl = mem_read32(ctx, 0x0070B3F0u + 0x9Cu), lp1 = mem_read32(ctx, 0x006E8104u);
    if (!cl) return;
    const uint32_t ra = mem_read32(ctx, cl + 0x18u), rn = mem_read32(ctx, cl + 0x20u);
    uint32_t jr[4] = {0, 0, 0, 0}; /* the jump registers, kept by the GPU from one request to the next */
    for (uint32_t q = 0; ra && q < rn && q < 64u; ++q) {
        const uint32_t at = ra + q * 28u, a = mem_read32(ctx, at + 4u), size = mem_read32(ctx, at + 8u);
        if (mem_read32(ctx, at) != 1u) continue;
        if (size >= 0x40u && size <= 0x100000u && !(a < lp1 && a + size > lp0)) kpr_listpass(ctx, a, a + size, g_kpr_alpha, (q + 1u) << 1);
        uint32_t seen = 0;
        kpr_walk(ctx, a, size, 0, &seen, jr);
    }
}

/* the lists a list runs (a size and a place written to 0x238-0x23B, then a write to 0x23C/0x23D; the GPU keeps those
 * registers from one list to the next): the area map's materials, each a few commands run from the scene's small lists.
 * Each is given to the pass, named by its own place (the same from step to step): the stage marker's turning ring, the
 * materials' colours. Named by their place along the chain instead, some were paired wrong (white images) */
static void kpr_walk(Context *ctx, uint32_t a, uint32_t bytes, int depth, uint32_t *seen, uint32_t *jr) {
    /* a jump does not come back: the chain is followed list after list */
    const uint32_t heap = a >= 0x30000000u ? 0x30000000u : 0x14000000u; /* where the linear heap is (0x14000000: a state saved before 2026-12-16) */
    for (; a && bytes >= 8u && bytes <= 0x100000u && ++*seen <= 20000u; ++depth) {
        if (depth) kpr_listpass(ctx, a, a + bytes, g_kpr_alpha, 0x80000000u | ((a >> 1) & ~1u)); /* even: not a skinned mesh's */
        const uint32_t *w = (const uint32_t *)(FASTMEM(ctx) + a), nn = bytes >> 2;
        uint32_t next = 0, nbytes = 0;
        for (uint32_t i = 0; i + 1u < nn && !next;) {
            const uint32_t h = w[i + 1u], r = h & 0xFFFFu, ex = (h >> 20) & 0x7FFu, cs = h >> 31;
            if (i + 2u + ex > nn) break;
            for (uint32_t k = 0; k <= ex && !next; ++k) {
                const uint32_t rr = cs ? r + k : r, v = k ? w[i + 1u + k] : w[i];
                if (rr >= 0x238u && rr <= 0x23Bu) jr[rr - 0x238u] = v * 8u;
                else if (rr == 0x23Cu || rr == 0x23Du) {
                    const uint32_t p = jr[2u + rr - 0x23Cu];
                    next = p >= 0x18000000u && p < 0x18600000u ? p - 0x18000000u + 0x1F000000u : p >= 0x20000000u && p < 0x28000000u ? p - 0x20000000u + heap : 0u;
                    nbytes = jr[rr - 0x23Cu];
                    if (!next) nbytes = 0, next = 1u; /* a place out of reach: the chain ends */
                }
            }
            i += 2u + ex;
            i += i & 1u;
        }
        a = next > 1u ? next : 0u, bytes = nbytes;
    }
}
