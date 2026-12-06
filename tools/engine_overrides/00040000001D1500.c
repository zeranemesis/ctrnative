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
 * Mario & Luigi: Superstar Saga + Bowser's Minions (EUR, 00040000001B9000) - engine mode: the step's list replayed
 *
 * AlphaDream's 2017 engine, not Dream Team's: 60 steps a second (a new picture at every refresh, field, battle and
 * menus alike), drawn by a render thread of its own, f_00140448(renderer): a list made by the game's thread is taken
 * from the renderer's queue (+0x17C, the one shown +0x184), run by f_002F1F34(list, 1) at 0x001406F4 (it closes the
 * list, f_002F16CC, flushes the command buffer and runs it, nngxRunCmdlist 0x0028780C(cl = list + 8), not waited
 * for), waited for at 0x00140CBC (nngxWaitCmdlistDone, 0x002879E8) and shown by f_002F1D78(display manager
 * 0x0042606C): the back buffer of each screen ((~manager+0xB8) & 1, entries of 28 bytes at manager +0x70) handed to
 * the display by 0x001118F8 (nngx's swap by address: the GSP framebuffer slot of each screen, nngx +0x14C/+0x150,
 * turned), then the buffers turned (f_002F1D64, manager +0xB8). nngx's state: 0x0042A090.
 * Here, at that run (nngxRunCmdlist called by f_002F1F34 called at 0x001406F4), the list is run K times, one image per
 * refresh of the display, each with its moving matrices placed at its time by the host, waited for, its pictures
 * shown by f_002F1D78 (the manager's and nngx's swap state put back after: the renderer's own show later shows the
 * same buffers) and handed to the host's queue. The step's last image is the game's own list.
 * The list (28-byte requests at cl+0x18, count cl+0x20): fill, top commands, top transfer (out 256x416), fill, bottom
 * commands, bottom transfer (out 256x320), as Dream Team's.
 *
 * Now the game draws every image itself (Super Mario 3D Land's way): f_00140448 is the scenes' step (virtual slot 0
 * of 12 scene classes), Paper Jam's f_001B6C54 call for call (same fields; Paper Jam's address -> this one's):
 * events cleared 0x0012715C -> 0x00278ADC, display wait cleared 0x0018ABC4 -> 0x0026DC30, list waited for 0x0010DB60
 * -> 0x002879E8, list reset 0x0011A694 -> 0x00113C60, its id [0x00728358+0xB8] -> [0x003F8DBC], screen begun
 * 0x002281DC -> 0x0026DAD8 and ended 0x00227ED4 -> 0x0026DA24, camera 0x00187710/0x0061C23C/0x001876FC ->
 * 0x0027212C/0x00342B74/0x00275384, the scene's 12 bytes 0x00594AF4/AB8/A68 -> 0x0033E564/7A4/754, right eye
 * 0x00104D70 -> 0x0028786C, 0x00187644 -> 0x00132BD8, run 0x001014B4 -> 0x00288048, events waited for 0x0012EE48 ->
 * 0x00284934, shown 0x00105248/0x00105318 -> 0x00287EDC/0x00287EC8, 0x00124110 -> 0x0027F148, 0x001C22EC ->
 * 0x0014A404, display wait 0x0018AD80 -> 0x00135194, the step's jobs 0x001EF9E8/0x001C45E0 -> 0x002D2F4C/0x0014CDF0,
 * the display 0x007C406C -> 0x0042606C (its picture index 0x0026DBDC), the screens' light 0x00659C2C -> 0x0026D9DC.
 * The step taken here is the function's course without the queue (this+0x45 0 or 1): the update once, then for each
 * image the scene's own draw, run, wait and show, the host placing each matrix the game sends (0x0026C160, 0x0026C19C
 * below) where it is at the image's time. The courses this+0x45 2 and 3 keep the replay below.
 */

enum {
    MLSS_G_NNGX = 0x0042A090u, MLSS_RUN = 0x0028780Cu, MLSS_WAIT = 0x002879E8u, MLSS_SHOW = 0x00287EDCu,
    MLSS_MGR = 0x0042606Cu, MLSS_SENTINEL = 0x00287810u, MLSS_RENDER_RUN_LR = 0x0013DEB0u
};

static uint32_t g_mlss_reenter = 0u;
static uint32_t g_mlss_from_render = 0u; /* f_002F1F34 called by the renderer's step, under way */

static inline int mlss_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MLSS_SENTINEL;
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
        if (ctx->r[15] == MLSS_SENTINEL && !ctx->thumb) {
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
static inline int mlss_call_arm(Context *ctx, uint32_t entry) { return mlss_call_arm_inner(ctx, entry); }

enum { MLSS_DISPLAY = 0x0042606Cu };

static uint32_t g_mlss_draw = 0u; /* the override's own draw is under way: the matrices sent are the host's to place */
static uint32_t g_mlss_between = 0u; /* that draw is of an image between two steps (not the step's last) */
static uint32_t g_mlss_alpha = 0u; /* that image's time in the step (native 52's r0, a float's bits) */
static uint32_t g_mlss_image_run = 0u; /* the image's list run by mlss_image, under way */

/* The fades: the colour the scene's materials blend toward, the TEV stages' constant colour (0x0C3: the Toads' room's
 * dark fade, 7920 steps in, alpha +0x20 a step), written by the step's update once a step: each image of the step had
 * the step's. The constant colours written in the list (the buffers it calls followed) are placed at the image's
 * time, from the step before's last image's, when the list wrote as many, and put back once the image has run. */
enum { MLSS_COLS = 256 };
static uint32_t g_mlss_col_prev[MLSS_COLS], g_mlss_col_cur[MLSS_COLS], g_mlss_col_va[MLSS_COLS];
static uint32_t g_mlss_col_prev_n = 0u, g_mlss_col_kept_n = 0u, g_mlss_col_kept_va[MLSS_COLS], g_mlss_col_kept[MLSS_COLS];

static void mlss_colours(Context *ctx, uint32_t cl, uint32_t alpha_bits, uint32_t is_last) {
    enum { REQS = 64, REQ_WORDS = 7 };
    const uint32_t count = cl ? mem_read32(ctx, cl + 0x20u) : 0u, req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;
    uint32_t n = 0u;
    g_mlss_col_kept_n = 0u;
    for (uint32_t q = 0; q < count && q < REQS && req_arr; ++q) {
        if ((mem_read32(ctx, req_arr + q * REQ_WORDS * 4u) & 0xFFu) != 1u) continue; /* a list run */
        uint32_t base = mem_read32(ctx, req_arr + (q * REQ_WORDS + 1u) * 4u);
        uint32_t words = (mem_read32(ctx, req_arr + (q * REQ_WORDS + 2u) * 4u) & ~3u) / 4u;
        uint32_t jsz[2] = {0u, 0u}, jad[2] = {0u, 0u};
        for (uint32_t hop = 0; hop < 64u && base; ++hop) { /* the list, then the buffers it jumps to (a call: channel 0 there, channel 1 back) */
            uint32_t next = 0u;
            for (uint32_t i = 0; i + 2u <= words && !next;) {
                const uint32_t hdr = mem_read32(ctx, base + (i + 1u) * 4u);
                const uint32_t reg = hdr & 0x3FFu, extra = (hdr >> 20) & 0xFFu;
                if (i + 2u + extra > words) break;
                for (uint32_t e = 0; e <= extra; ++e) {
                    const uint32_t r = (hdr >> 31) ? reg + e : reg, at = base + (e ? i + 1u + e : i) * 4u, v = mem_read32(ctx, at);
                    if (r == 0x238u || r == 0x239u) jsz[r - 0x238u] = v;
                    else if (r == 0x23Au || r == 0x23Bu) jad[r - 0x23Au] = v;
                    else if ((r == 0x23Cu || r == 0x23Du) && jad[r - 0x23Cu] && jsz[r - 0x23Cu] && jsz[r - 0x23Cu] < 0x10000u) {
                        const uint32_t jp = jad[r - 0x23Cu] << 3; /* FCRAM (the linear heap) or VRAM */
                        next = jp >= 0x20000000u && jp < 0x28000000u ? jp - 0x0C000000u : jp >= 0x18000000u && jp < 0x18600000u ? jp + 0x07000000u : 0u;
                        if (next) words = jsz[r - 0x23Cu] * 2u;
                    } else if (((r >= 0xC0u && r < 0xE0u) || r >= 0xF0u) && r < 0x100u && (r & 7u) == 3u && n < MLSS_COLS)
                        g_mlss_col_va[n] = at, g_mlss_col_cur[n++] = v; /* a stage's constant colour */
                }
                i += 2u + extra;
                i += i & 1u;
            }
            base = next;
        }
    }
    if (is_last || n != g_mlss_col_prev_n) { /* the step's own, kept for the next step's images */
        if (is_last) memcpy(g_mlss_col_prev, g_mlss_col_cur, n * 4u), g_mlss_col_prev_n = n;
        return;
    }
    float alpha;
    memcpy(&alpha, &alpha_bits, 4);
    for (uint32_t k = 0; k < n; ++k) {
        const uint32_t p = g_mlss_col_prev[k], c = g_mlss_col_cur[k];
        if (p == c) continue;
        uint32_t v = 0u;
        for (uint32_t s = 0; s < 32u; s += 8u) {
            const int pb = (int)(p >> s & 0xFFu), cb = (int)(c >> s & 0xFFu);
            v |= (uint32_t)(uint8_t)(pb + (cb - pb) * alpha + 0.5f) << s;
        }
        g_mlss_col_kept_va[g_mlss_col_kept_n] = g_mlss_col_va[k], g_mlss_col_kept[g_mlss_col_kept_n++] = c; /* put back after the image */
        mem_write32(ctx, g_mlss_col_va[k], v);
    }
}

static void mlss_colours_back(Context *ctx) {
    for (uint32_t k = 0; k < g_mlss_col_kept_n; ++k) mem_write32(ctx, g_mlss_col_kept_va[k], g_mlss_col_kept[k]);
    g_mlss_col_kept_n = 0u;
}

static inline int mlss_call(Context *ctx, uint32_t entry, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3;
    return mlss_call_arm(ctx, entry);
}

static inline int mlss_virtual(Context *ctx, uint32_t self, uint32_t slot, uint32_t a1, uint32_t a2) {
    return mlss_call(ctx, mem_read32(ctx, mem_read32(ctx, self) + slot), self, a1, a2, 0u);
}

/* a list back on the free ones' pile, as the game does it */
static inline void mlss_free(Context *ctx, uint32_t self, uint32_t list) {
    const uint32_t end = mem_read32(ctx, self + 0x170u);
    if (((end - mem_read32(ctx, self + 0x16Cu)) >> 2) + 1u > 2u) return;
    if (end) mem_write32(ctx, end, list);
    mem_write32(ctx, self + 0x170u, end + 4u);
}

/* the two events of this+0x368 cleared, and the display wait's (this+0x41C) */
static inline int mlss_clear_events(Context *ctx, uint32_t self) {
    if (!mlss_call(ctx, 0x00278ADCu, self + 0x368u, 0u, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x00278ADCu, self + 0x370u, 0u, 0u, 0u)) return 0;
    mem_write8(ctx, self + 0x378u, 0u);
    return mlss_call(ctx, 0x0026DC30u, self + 0x41Cu, 0u, 0u, 0u);
}

/* one screen begun (0x0026DAD8) or ended (0x0026DA24: its transfer to the display's picture `index`) */
static inline int mlss_screen_begin(Context *ctx, uint32_t self, uint32_t list, uint32_t screen, uint32_t flag) {
    if (!mlss_virtual(ctx, self, 0x4Cu, 0u, 0u)) return 0;
    mem_write32(ctx, ctx->r[13], ctx->r[0]);
    return mlss_call(ctx, 0x0026DAD8u, screen, list, flag ? 7u : 0u, 0x500u);
}

static inline int mlss_screen_end(Context *ctx, uint32_t self, uint32_t list, uint32_t screen, uint32_t index) {
    if (!mlss_virtual(ctx, self, 0x4Cu, 0u, 0u)) return 0;
    mem_write32(ctx, ctx->r[13], 0u);
    mem_write32(ctx, ctx->r[13] + 4u, ctx->r[0]);
    mem_write32(ctx, ctx->r[13] + 8u, MLSS_DISPLAY);
    return mlss_call(ctx, 0x0026DA24u, screen, list, index, 0x500u);
}

/* the camera's projection and view written at the list's place (0x00342B74, from this+0x20C) */
static inline int mlss_camera(Context *ctx, uint32_t self, uint32_t list, uint32_t screen) {
    if (!mlss_call(ctx, 0x0027212Cu, list, 0u, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x00342B74u, self + 0x20Cu, ctx->r[0], screen, 0u)) return 0;
    return mlss_call(ctx, 0x00275384u, list, ctx->r[0], 0u, 0u);
}

/* One image, as 0x001407F0..0x00140F74 with no queue: a free list taken, the three pictures drawn into it by the
 * scene, the list run, waited for and shown. The guest's stack: 0x60 bytes under the caller's, the three words at its
 * top for the arguments passed there, the scene's 12 bytes of 0x0033E564 at +0x30. The display's refresh events
 * (this+0x368) are left to the step's last image. */
static int mlss_image(Context *ctx, uint32_t self, uint32_t stereo, uint32_t is_last, uint32_t mode) {
    const uint32_t obj = ctx->r[13] + 0x30u;
    if (!mlss_call(ctx, 0x0026DBDCu, MLSS_DISPLAY, 0u, 0u, 0u)) return 0;
    const uint32_t index = ctx->r[0];
    uint32_t end = mem_read32(ctx, self + 0x170u);
    if (end == mem_read32(ctx, self + 0x16Cu)) return 0; /* no free list: never, the queue is not used here */
    end -= 4u;
    const uint32_t list = mem_read32(ctx, end);
    mem_write32(ctx, self + 0x170u, end);

    if (!mlss_call(ctx, 0x00113C60u, list, 0u, 0u, 0u)) return 0;
    mem_write32(ctx, list + 0x78u, mem_read32(ctx, 0x003F8DBCu));
    mem_write8(ctx, list + 0x7Cu, 0u);
    mem_write8(ctx, list + 0x7Du, 0u);
    if (!mlss_call(ctx, 0x00278ADCu, list + 0x80u, 0u, 0u, 0u)) return 0;
    mem_write8(ctx, list + 0x88u, 0u);
    mem_write8(ctx, list + 0x89u, 0xFFu);
    mem_write32(ctx, self + 0x188u, (list - (self + 0x4Cu)) / 0x8Cu);
    if (!mlss_virtual(ctx, self, 0x1Cu, list, 0u)) return 0;
    if (!mlss_virtual(ctx, self, 0x20u, list, 0u)) return 0;

    if (!mlss_screen_begin(ctx, self, list, 0x400u, mem_read8(ctx, self + 0x3Fu))) return 0;
    if (!mlss_camera(ctx, self, list, 0x400u)) return 0;
    if (!mlss_call(ctx, 0x0033E564u, obj, 0u, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x0033E528u, obj, list, 0u, 0u)) return 0;
    if (!mlss_virtual(ctx, self, 0x24u, list, 0u)) return 0; /* the scene draws the top screen */
    if (!mlss_call(ctx, 0x0033E4D8u, obj, list, 0u, 0u)) return 0;
    if (!mlss_screen_end(ctx, self, list, 0x400u, index)) return 0;
    if (!mlss_virtual(ctx, self, 0x28u, list, 0u)) return 0;
    if (stereo) {
        if (!mlss_screen_begin(ctx, self, list, 0x410u, mem_read8(ctx, self + 0x3Fu))) return 0;
        if (!mlss_camera(ctx, self, list, 0x410u)) return 0;
        if (!mlss_call(ctx, 0x0028786Cu, list, 0u, 0u, 0u)) return 0;
        g_mlss_draw = 2u;
        if (!mlss_virtual(ctx, self, 0x2Cu, list, obj)) return 0; /* the right eye */
        g_mlss_draw = 1u;
        if (!mlss_screen_end(ctx, self, list, 0x410u, index)) return 0;
    }
    if (!mlss_virtual(ctx, self, 0x30u, list, 0u)) return 0;
    /* the bottom screen: at every image, its matrices placed like the top's (ctrn_bottom_every); else at the step's last
     * image only (native 75: the host shows the last one made) */
    if (is_last || ctrn_bottom_every()) {
        if (!mlss_screen_begin(ctx, self, list, 0x401u, mem_read8(ctx, self + 0x40u))) return 0;
        if (!mlss_virtual(ctx, self, 0x34u, list, 0u)) return 0;
        if (!mlss_screen_end(ctx, self, list, 0x401u, index)) return 0;
    }
    if (!mlss_virtual(ctx, self, 0x38u, list, 0u)) return 0;
    if (!mlss_virtual(ctx, self, 0x3Cu, list, 0u)) return 0;

    const uint32_t id = mem_read32(ctx, self + 0x190u);
    mem_write32(ctx, list + 0x78u, id);
    mem_write8(ctx, list + 0x7Cu, (uint8_t)stereo);
    if (!mlss_call(ctx, 0x00132BD8u, list, 0u, 0u, 0u)) return 0;
    mem_write8(ctx, list + 0x88u, (uint8_t)ctx->r[0]);
    mem_write8(ctx, list + 0x7Du, 0u);
    mem_write8(ctx, list + 0x89u, (uint8_t)index);
    /* the lists' count, once per step as the game makes one list a step: copied to this+0x19C at the step's start, it
     * is the time the scene's objects animate by (0x002B424C: the effects' last drawn time) */
    if (is_last) mem_write32(ctx, self + 0x190u, id == 0xFFFFFFFFu ? 1u : id + 1u);

    /* run, waited for, shown (0x00140C44.., 0x00140EF8..) */
    mem_write32(ctx, self + 0x184u, list);
    g_mlss_image_run = 1u;
    const int ran = mlss_call(ctx, 0x00288048u, list, 1u, 0u, 0u);
    g_mlss_image_run = 0u;
    const int waited = ran && mlss_call_arm(ctx, 0x002879E8u);
    mlss_colours_back(ctx);
    if (!waited) return 0;
    mem_write32(ctx, self + 0x198u, mem_read32(ctx, list + 0x78u));
    mlss_free(ctx, self, list);
    mem_write32(ctx, self + 0x184u, 0u);
    if (is_last && mode == 1u) {
        if (!mlss_call(ctx, 0x00284934u, self + 0x368u, 0u, 0u, 0u)) return 0;
        if (!mlss_call(ctx, 0x00284934u, self + 0x370u, 0u, 0u, 0u)) return 0;
    }
    if (is_last && !mlss_clear_events(ctx, self)) return 0;
    if (!mlss_call(ctx, 0x00287EDCu, MLSS_DISPLAY, stereo, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x00287EC8u, MLSS_DISPLAY, 0u, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x0027F148u, 0x400u, 0u, 0u, 0u)) return 0;
    mem_write32(ctx, self + 0x18Cu, ctx->r[0]);
    const uint32_t heap = mem_read32(ctx, self + 0x574u);
    if (heap && !mlss_call(ctx, 0x0014A404u, mem_read32(ctx, heap + 0x10u), 0u, 0u, 0u)) return 0;
    return mlss_virtual(ctx, self, 0x40u, 0u, 0u);
}

/* the scene's step (r0 = this) */
RECOMP_OVERRIDE(0x0013DC00) {
    const uint32_t self = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14], saved_sp = ctx->r[13];
    const uint32_t mode = mem_read8(ctx, self + 0x45u);
    const uint32_t a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], a12 = ctx->r[12];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0013DC00u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    /* the mode off, or one of the loop's two other courses (this+0x45: 2 may skip a draw, 3 shows at a set time):
     * the game's own function */
    if (!enabled || mode > 1u) {
        ctx->r[0] = self, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[12] = a12; /* the natives return in r0-r3 */
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0013DC00));
        return;
    }
    ctx->r[13] = saved_sp - 0x60u;

    /* the step's start (0x0013DC00..0x00140784), the course without the queue */
    mem_write32(ctx, self + 0x19Cu, mem_read32(ctx, self + 0x190u));
    mem_write32(ctx, self + 0x1A0u, mem_read32(ctx, self + 0x194u));
    mem_write32(ctx, self + 0x1A4u, mem_read32(ctx, self + 0x198u));
    if (!mlss_virtual(ctx, self, 0x14u, 0u, 0u)) return;
    if (!mlss_clear_events(ctx, self)) return;
    const uint32_t running = mem_read32(ctx, self + 0x184u);
    if (running) { /* left by the game's own course: waited for, and what it had queued dropped, as it does itself */
        if (!mlss_call_arm(ctx, 0x002879E8u)) return;
        mem_write32(ctx, self + 0x198u, mem_read32(ctx, running + 0x78u));
        mlss_free(ctx, self, running);
        mem_write32(ctx, self + 0x184u, 0u);
    }
    for (uint32_t q = mem_read32(ctx, self + 0x17Cu); q != mem_read32(ctx, self + 0x180u); q += 4u)
        mlss_free(ctx, self, mem_read32(ctx, q));
    mem_write32(ctx, self + 0x180u, mem_read32(ctx, self + 0x17Cu));
    const uint32_t heap = mem_read32(ctx, self + 0x574u);
    if (heap && mem_read8(ctx, heap + 0x64u)) { /* the heap's two jobs (virtual slots 0x3C, 0x40 of the object at +0x44) */
        const uint32_t jobs = mem_read32(ctx, heap + 0x44u);
        if (!mlss_virtual(ctx, jobs, 0x3Cu, 0u, 0u)) return;
        if (!mlss_virtual(ctx, mem_read32(ctx, heap + 0x44u), 0x40u, 0u, 0u)) return;
        mem_write8(ctx, heap + 0x65u, 1u);
    }

    ctx->r[0] = 1u;
    ctx->r[12] = 72u; /* the game's step, from here */
    SVC(0x0013DC00u, 0xF0u);
    if (!mlss_virtual(ctx, self, 0x18u, 0u, 0u)) return; /* the scene's update: one step of the game */
    ctx->r[0] = 0u, ctx->r[1] = 0u, ctx->r[2] = 0u;
    ctx->r[12] = 72u; /* to here (nothing of it goes into a list) */
    SVC(0x0013DC00u, 0xF0u);

    ctx->r[0] = 2u; /* 2: one image per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x0013DC00u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    const uint32_t stereo = mem_read8(ctx, self + 0x47u) && !mem_read8(ctx, self + 0x49u);
    ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
    SVC(0x0013DC00u, 0xF0u);

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0013DC00u, 0xF0u);
        const uint32_t is_last = ctx->r[1];
        g_mlss_alpha = ctx->r[0];

        g_mlss_draw = 1u, g_mlss_between = !is_last;
        const int ok = mlss_image(ctx, self, stereo, is_last, mode);
        g_mlss_draw = 0u, g_mlss_between = 0u;
        ctx->r[12] = 53u;
        SVC(0x0013DC00u, 0xF0u);
        if (!ok) return;

        ctx->r[0] = 5u; /* 5: the image just shown, into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x0013DC00u, 0xF0u);

        if (!is_last) { /* no wait between images (the queue paces them): only, when late, straight to the last */
            ctx->r[12] = 63u;
            SVC(0x0013DC00u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }

    /* the step's end (0x00140F78..0x00140FF8): the screens' light, the game's own wait for the display */
    const uint32_t light = mem_read8(ctx, self + 0x4Au);
    if (light == 1u || light == 3u) {
        if (!mlss_call(ctx, 0x0026D9DCu, light == 1u ? 0x702u : 0x700u, 0u, 0u, 0u)) return;
        mem_write8(ctx, self + 0x4Au, (uint8_t)(light + 1u));
    }
    if (!mlss_call(ctx, 0x00135194u, self + 0x41Cu, 0u, 0u, 0u)) return;
    if (!mlss_call(ctx, 0x00284934u, self + 0x368u, 0u, 0u, 0u)) return;
    if (!mlss_call(ctx, 0x00284934u, self + 0x370u, 0u, 0u, 0u)) return;
    mem_write8(ctx, self + 0x46u, 0u);
    mem_write32(ctx, self + 0x578u, mem_read32(ctx, self + 0x578u) + 1u);

    ctx->r[13] = saved_sp;
    RETURN_TO(saved_lr);
}

/* a 3x4 matrix written into a list after its index (r0 = the place, r1 = the matrix, r2 = the header word): while
 * the override draws, the host writes it where the matrix read from that address is at the image's time */
RECOMP_OVERRIDE(0x0026C160) {
    if (g_mlss_draw) {
        /* the bottom screen's nodes send their matrix from a copy on the stack (0x002F90BC: this+0x20 copied; the
         * sprites' loop at 0x0032E6xx: the object in r4): followed under the object's name, which the copy lacks */
        const uint32_t lr = ctx->r[14];
        const uint32_t key = lr == 0x002F912Cu ? ctx->r[5] + 0x20u : lr == 0x0032E8D4u ? ctx->r[4] : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x0026C160u, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0026C160));
}

/* the same for a 4x4 matrix (the projection) */
RECOMP_OVERRIDE(0x0026C19C) {
    if (g_mlss_draw) {
        ctx->r[12] = 22u;
        SVC(0x0026C19Cu, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x0026C19C));
}

/* f_002F1F34(list, flush): the renderer's run noted */
RECOMP_OVERRIDE(0x00288048) {
    const uint32_t was = g_mlss_from_render;
    g_mlss_from_render = ctx->r[14] == MLSS_RENDER_RUN_LR;
    CALL(RECOMP_ORIGINAL(0x00288048));
    g_mlss_from_render = was;
}

/* nngxRunCmdlist(cl) */
RECOMP_OVERRIDE(0x0028780C) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_mlss_image_run && !g_mlss_reenter) { /* mlss_image's list, closed: its fade colours placed at the image's time */
        g_mlss_image_run = 0u; /* once an image */
        mlss_colours(ctx, ctx->r[0], g_mlss_alpha, !g_mlss_between);
    }
    if (g_mlss_reenter || !g_mlss_from_render || saved_lr != 0x0028808Cu) {
        CALL(RECOMP_ORIGINAL(0x0028780C));
        return;
    }
    const uint32_t cl = ctx->r[0];
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0028780Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t saved_20 = cl ? mem_read32(ctx, cl + 0x20u) : 0u;
    const uint32_t saved_24 = cl ? mem_read32(ctx, cl + 0x24u) : 0u;
    const uint32_t saved_28 = cl ? mem_read32(ctx, cl + 0x28u) : 0u;
    enum { MLSS_REQS = 64, MLSS_REQ_WORDS = 7 };
    const uint32_t req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;
    if (!enabled || !cl || !req_arr || mem_read8(ctx, MLSS_G_NNGX + 0x11u) || saved_20 > MLSS_REQS || saved_24 ||
        saved_28 || !saved_20) {
        ctx->r[0] = cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0028780C));
        return;
    }

    /* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
     * out). Left out as in Dream Team: the bottom screen's after the top screen's last transfer at every image but the
     * step's last (60 pictures a second there, the host shows the last bottom picture made), the right eye's at every
     * image while the 3D slider is at 0. Nothing is left out when the list is not laid out so. */
    uint32_t reqs[MLSS_REQS * MLSS_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * MLSS_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u, bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u;
    for (uint32_t i = 0; i < saved_20; ++i) {
        const uint32_t *r = reqs + i * MLSS_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) bot_from = (uint32_t)top[tops > 1u] + 1u, bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * MLSS_REQ_WORDS + 2] != reqs[top[1] * MLSS_REQ_WORDS + 2] &&
                reqs[top[0] * MLSS_REQ_WORDS + 4] == reqs[top[1] * MLSS_REQ_WORDS + 4])
                right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }

    const uint32_t saved_2c = mem_read32(ctx, cl + 0x2Cu);
    const uint32_t saved_30 = mem_read32(ctx, cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MLSS_G_NNGX + 0x18u);
    uint32_t mgr[0x30u / 4u]; /* the manager's buffer index and shown entries (+0xB8..+0xE8), put back after */
    for (uint32_t w = 0; w < 0x30u / 4u; ++w) mgr[w] = mem_read32(ctx, MLSS_MGR + 0xB8u + w * 4u);
    uint32_t slot[2]; /* nngx's framebuffer slot of each screen, put back after */
    for (uint32_t w = 0; w < 2u; ++w) slot[w] = mem_read32(ctx, MLSS_G_NNGX + 0x14Cu + w * 4u);

    if (bot_to) {
        ctx->r[12] = 75u;
        SVC(0x0028780Cu, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x0028780Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0028780Cu, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MLSS_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < MLSS_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MLSS_REQ_WORDS + w) * 4u, reqs[i * MLSS_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cl + 0x20u, n);
        mem_write32(ctx, cl + 0x24u, saved_24);
        mem_write32(ctx, cl + 0x28u, saved_28);
        mem_write32(ctx, cl + 0x2Cu, saved_2c);
        mem_write32(ctx, cl + 0x30u, saved_30);
        mem_write32(ctx, cl + 0x34u, saved_34);
        mem_write8(ctx, MLSS_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MLSS_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MLSS_G_NNGX + 0x12u, 0u);

        g_mlss_reenter = 1u;
        ctx->r[0] = cl;
        int ok = mlss_call_arm(ctx, MLSS_RUN);        /* nngxRunCmdlist */
        if (ok) ok = mlss_call_arm(ctx, MLSS_WAIT);   /* nngxWaitCmdlistDone */
        g_mlss_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0028780Cu, 0xF0u);
        if (!ok) return;

        /* the pictures made shown (f_002F1D78), the manager's and nngx's swap state put back (the renderer's own show
         * after the step shows the same buffers) */
        ctx->r[0] = MLSS_MGR;
        ctx->r[1] = 0u;
        ctx->r[2] = 1u;
        if (!mlss_call_arm(ctx, MLSS_SHOW)) return;
        for (uint32_t w = 0; w < 0x30u / 4u; ++w) mem_write32(ctx, MLSS_MGR + 0xB8u + w * 4u, mgr[w]);
        for (uint32_t w = 0; w < 2u; ++w) mem_write32(ctx, MLSS_G_NNGX + 0x14Cu + w * 4u, slot[w]);

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x0028780Cu, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x0028780Cu, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the renderer's wait right after returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}
