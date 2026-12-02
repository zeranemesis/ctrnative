/* ===================================================================================================================
 * TRUE 120 Hz LOGIC, STEP 1 (agent-120, 2 December 2026): the scheduler. NOTHING IS CONVERTED YET (see the list at the end).
 * Needs CTRN_VBLANK_HZ=120 (one procCalc_ per 1/120 s) and CTRN_LOGIC_HZ=120; without the second variable none of this
 * runs and the game is untouched.
 *
 * The game's frame (sead procCalc_ 0x464EF4) runs a method tree of 4 real phases (guest methods 0x137554 "calc 1",
 * 0x137DFC via the thunk 0x47ABF0 "calc 2", 0x138074 "calc 3", 0x137B84 "calc 4"); 0x45CD60 is the controller update, the
 * other tree nodes are empty (bx lr). All actors run inside "calc 1": the actor manager (0x1C6418, singleton 0x1C5794())
 * loops over a flat list and calls 0x1C68E8(actor) for each; an actor is [r0] = its class's vtable; a class has 4 groups of
 * 3 virtual methods (create 0x0C/0x08/0x10, 0x18/0x14/0x1C, execute 0x24/0x20/0x28, draw 0x30/0x2C/0x34). The base
 * actor's move step is 0x430518 (pos += the displacement accumulator at +0x80/+0x84, pos at +0x34/+0x38/+0x3C).
 * Calc 2/3/4 and the draw prepare the picture from the current state: skipping any of them makes the picture black or
 * halves the game (0x137DFC and 0x138074 only work as a pair), so they run on every procCalc_.
 *
 * A procCalc_ pair = one 60 Hz game tick. The first of the pair (g_odd = 0) is the game as it was. On the second
 * (g_odd = 1) the controller update and "calc 1" (every actor) are skipped: what is not converted keeps stepping 60 times
 * a second at exactly its real speed. A converted class would be run on the second step from here (0x1C6418 with a
 * filter in 0x1C68E8 on [actor]) with its half-step constants.
 * ================================================================================================================= */
#include <stdlib.h>
#include <stdio.h>

static int g_l120 = -1;     /* CTRN_LOGIC_HZ=120 */
static uint32_t g_calc_n;   /* procCalc_ calls so far */
static int g_odd;           /* 1 during the second procCalc_ of a pair */

static inline int nsmb2_l120(void) {
    if (g_l120 < 0) {
        const char *e = getenv("CTRN_LOGIC_HZ");
        g_l120 = e && atoi(e) >= 120;
    }
    return g_l120;
}

/* sead::GameFrameworkCtr::procCalc_ : the parity of the 120 Hz steps */
RECOMP_OVERRIDE(0x00464EF4) {
    g_odd = nsmb2_l120() ? (int)(g_calc_n++ & 1u) : 0;
    if (getenv("NSMB2_DBG") && (g_calc_n & 0x3FF) == 0) fprintf(stderr, "[120] procCalc %u\n", g_calc_n);
    CALL(RECOMP_ORIGINAL(0x00464EF4));
}

/* controller update: once per 60 Hz tick. On the second step the controllers' edges (sead::Controller +0x04 pressed,
 * +0x08 released, +0x0C repeat) are cleared, so that a press is seen once; what is held stays. */
RECOMP_OVERRIDE(0x0045CD60) {
    if (g_odd) {
        const uint32_t m = ctx->r[0], n = mem_read32(ctx, m + 0xD0u), arr = mem_read32(ctx, m + 0xD8u);
        for (uint32_t i = 0; i < n && i < 8; i++) {
            const uint32_t c = mem_read32(ctx, arr + 4u * i);
            if (c) mem_write32(ctx, c + 4u, 0), mem_write32(ctx, c + 8u, 0), mem_write32(ctx, c + 0xCu, 0);
        }
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0045CD60));
}

/* calc phase 1 (all the actors): nothing is converted yet, so nothing runs on the second step */
static void nsmb2_calc1_odd(Context *ctx);
RECOMP_OVERRIDE(0x00137554) {
    if (g_odd) { nsmb2_calc1_odd(ctx); RETURN_TO(ctx->r[14]); }
    CALL(RECOMP_ORIGINAL(0x00137554));
}

/* ===================================================================================================================
 * TRUE 120 Hz LOGIC, STEP 2 (2 December 2026): converted classes run on BOTH steps of a pair, at half a tick each.
 * Units stay those of the original 60 Hz tick (a speed is still "per tick"); what applies a rate applies half of it:
 * position += speed / 2, speed += acceleration / 2, and the frame counters of the class tick once per pair (a +-1 change
 * made on the second step is taken back). Assignments (a jump's starting speed, a state change) stay as they are.
 * Converted: Mario (class 0x5A9B48).
 * ================================================================================================================= */
#include <string.h>
#include <stdio.h>
static float f_rd(Context *c, uint32_t a) { uint32_t u = mem_read32(c, a); float f; memcpy(&f, &u, 4); return f; }
static void f_wr(Context *c, uint32_t a, float f) { uint32_t u; memcpy(&u, &f, 4); mem_write32(c, a, u); }

#define MARIO_VT 0x005A9B48u
static int g_actloop;        /* inside the actor loop of "calc 1" */
static uint32_t g_half;      /* the converted actor being run (its half-step hooks apply), else 0 */
static float g_v0[2];        /* its speed (+0x40, +0x44) when its speed step began */

#define CAMERA_VT 0x005CBF50u   /* the camera (view rect at +0x10: left, top, right, bottom); execute 0x42B9B8 */
static int nsmb2_conv(uint32_t vt) {
    static int off = -1;
    if (off < 0) off = getenv("NSMB2_NOCONV") != 0;
    return !off && (vt == MARIO_VT || (vt == CAMERA_VT && !getenv("NSMB2_NOCAM")));
}

/* Mario's frame counters (found by tracing his object frame by frame in 1-1: fields that move by one a frame) */
static const uint16_t k_mario_cnt[] = { 0x1100, 0x14E8, 0x1578, 0x15C8 };

/* calc phase 1 on the second step: only the actor loop, where only converted classes run */
/* The manager step 0x1C6418 itself must not run twice a tick (its create and delete stages crash), so the second step
 * walks its execute list as its stage 3 does (list at mgr+0xD00C: node +4 next, +8 actor; an actor is skipped while its
 * byte +0xF is set or its slot's pause bit 2 is) and runs the execute thunk 0x1C68E8 of the converted actors only. */
static void nsmb2_calc1_odd(Context *ctx) {
    const uint32_t lr = ctx->r[14], sp = ctx->r[13];
    const uint32_t mgr = mem_read32(ctx, 0x005F28A0u);   /* what 0x1C5794 returns */
    if (!mgr || (mem_read8(ctx, mgr + 0x1142Du) & 4u)) return;
    const uint8_t stage = mem_read8(ctx, mgr + 0x1142Cu);
    mem_write8(ctx, mgr + 0x1142Cu, 3);
    for (uint32_t node = mem_read32(ctx, mgr + 0xD00Cu), guard = 0; node && guard < 4096; guard++) {
        const uint32_t next = mem_read32(ctx, node + 4u), actor = mem_read32(ctx, node + 8u);
        if (actor && !mem_read8(ctx, actor + 0xFu) && nsmb2_conv(mem_read32(ctx, actor))) {
            uint32_t id = mem_read32(ctx, actor + 4u) & 0x3FFu;
            if (mem_read32(ctx, actor + 4u) >= 0x400u && id < 0x200u) id += 0x200u;
            if (!(mem_read8(ctx, mgr + 0x1102Cu + id) & 2u)) {
                ctx->r[0] = actor;
                if (!nsmb2_call_arm(ctx, 0x001C68E8u)) break;
            }
        }
        node = next;
    }
    mem_write8(ctx, mgr + 0x1142Cu, stage);
    ctx->r[13] = sp, ctx->r[14] = lr;
}

RECOMP_OVERRIDE(0x001C6418) {
    const uint32_t lr = ctx->r[14];
    g_actloop = 1;
    CALL(RECOMP_ORIGINAL(0x001C6418));
    g_actloop = 0;
    ctx->r[14] = lr;
}

/* one actor's execute: 0x1C67F8(actor, pre, execute, post) entered from the execute thunk 0x1C68E8 (return 0x1C6910), which
 * the manager's execute loop 0x1C6140 calls (it goes on when the result is 2). The draw dispatcher is 0x1C68E8 and runs for every actor on both steps. */
RECOMP_OVERRIDE(0x001C67F8) {
    const uint32_t a = ctx->r[0], lr = ctx->r[14];
    if (getenv("NSMB2_DBG")) { static int k; if (k++ < 6) fprintf(stderr, "[120] 1C67F8 actor %08X lr %08X\n", a, lr); }
    if (lr != 0x001C6910u) { CALL(RECOMP_ORIGINAL(0x001C67F8)); ctx->r[14] = lr; return; }   /* not the execute thunk */
    const uint32_t vt = (nsmb2_l120() && a >= 0x08000000u && a < 0x20000000u) ? mem_read32(ctx, a) : 0;
    const int conv = vt && nsmb2_conv(vt);
    if (getenv("NSMB2_DBG")) { static unsigned n[4]; n[g_odd * 2 + conv]++; if (((n[0] + n[1] + n[2] + n[3]) & 0x3FFF) == 0 || (conv && n[1] + n[3] < 4)) fprintf(stderr, "[120] actors even %u+%u odd %u+%u actloop %d\n", n[0], n[1], n[2], n[3], g_actloop); }
    if (g_odd && !conv) { ctx->r[0] = 2; RETURN_TO(lr); }
    uint32_t cnt[sizeof k_mario_cnt / sizeof k_mario_cnt[0]];
    if (conv && g_odd)
        for (unsigned i = 0; i < sizeof cnt / sizeof cnt[0]; i++) cnt[i] = mem_read32(ctx, a + k_mario_cnt[i]);
    g_half = conv ? a : 0;
    CALL(RECOMP_ORIGINAL(0x001C67F8));
    g_half = 0;
    if (conv && g_odd)
        for (unsigned i = 0; i < sizeof cnt / sizeof cnt[0]; i++) {
            const int32_t now = (int32_t)mem_read32(ctx, a + k_mario_cnt[i]), d = now - (int32_t)cnt[i];
            if (d == 1 || d == -1) mem_write32(ctx, a + k_mario_cnt[i], cnt[i]);
        }
    ctx->r[14] = lr;   /* r0: the dispatcher's own result */
}

/* Mario's speed step (forward speed towards its target by +0x28, then speed.y += gravity +0x24 down to +0x20):
 * half the accelerations */
RECOMP_OVERRIDE(0x001F4608) {
    const uint32_t a = ctx->r[0], lr = ctx->r[14];
    if (g_half != a) { CALL(RECOMP_ORIGINAL(0x001F4608)); ctx->r[14] = lr; return; }
    const float ax = f_rd(ctx, a + 0x28), g = f_rd(ctx, a + 0x24);
    g_v0[0] = f_rd(ctx, a + 0x40), g_v0[1] = f_rd(ctx, a + 0x44);
    f_wr(ctx, a + 0x28, ax * 0.5f), f_wr(ctx, a + 0x24, g * 0.5f);
    CALL(RECOMP_ORIGINAL(0x001F4608));
    if (f_rd(ctx, a + 0x28) == ax * 0.5f) f_wr(ctx, a + 0x28, ax);
    if (f_rd(ctx, a + 0x24) == g * 0.5f) f_wr(ctx, a + 0x24, g);
    ctx->r[14] = lr;
}

/* Mario's move 0x1F6274(mario, const Vec3 *step): pos += the step (after slope handling), called at the end of his speed
 * step with the speed of this tick: half the step, plus a quarter of what the speed gained in this half step. With a
 * constant acceleration a the two halves then add up to v0 + a, the 60 Hz tick's move, exactly (v/2 alone gives
 * v0 + 3a/4: Mario would lag and jump lower). */
RECOMP_OVERRIDE(0x001F6274) {
    const uint32_t a = ctx->r[0], v = ctx->r[1], lr = ctx->r[14];
    if (g_half == a && v) {
        const float dvx = f_rd(ctx, a + 0x40) - g_v0[0], dvy = f_rd(ctx, a + 0x44) - g_v0[1];
        f_wr(ctx, v, f_rd(ctx, v) * 0.5f + dvx * 0.25f);
        f_wr(ctx, v + 4u, f_rd(ctx, v + 4u) * 0.5f + dvy * 0.25f);
        f_wr(ctx, v + 8u, f_rd(ctx, v + 8u) * 0.5f);
    }
    CALL(RECOMP_ORIGINAL(0x001F6274));
    ctx->r[14] = lr;
}
