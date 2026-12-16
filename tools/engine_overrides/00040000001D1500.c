#include "overrides.h"
#include <stdlib.h>

/*
 * Mario & Luigi: Superstar Saga + Bowser's Minions (EUR, 00040000001B9000) - the game draws every image itself
 *
 * AlphaDream's 2017 engine, not Dream Team's: 60 steps a second (a new picture at every refresh, field, battle and
 * menus alike), drawn by a render thread of its own, f_00140448(renderer): a list made by the game's thread is taken
 * from the renderer's queue (+0x17C, the one shown +0x184), run by f_002F1F34(list, 1) at 0x001406F4 (it closes the
 * list, f_002F16CC, flushes the command buffer and runs it, nngxRunCmdlist 0x0028780C(cl = list + 8), not waited
 * for), waited for at 0x00140CBC (nngxWaitCmdlistDone, 0x002879E8) and shown by f_002F1D78(display manager
 * 0x0042606C): the back buffer of each screen ((~manager+0xB8) & 1, entries of 28 bytes at manager +0x70) handed to
 * the display by 0x001118F8 (nngx's swap by address: the GSP framebuffer slot of each screen, nngx +0x14C/+0x150,
 * turned), then the buffers turned (f_002F1D64, manager +0xB8). nngx's state: 0x0042A090.
 * At that run (called by f_002F1F34 called at 0x001406F4: those courses), a step that is not redrawn (a start, a loading: no scene drawn) runs its own list once, waited for, its picture given to
 * the host's queue (native 54, r0 7).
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
 * below) where it is at the image's time. The courses this+0x45 2 and 3 (never met) keep
 * the game's own images.
 */

enum {
    MLSS_G_NNGX = 0x0042A090u, MLSS_RUN = 0x0028780Cu, MLSS_WAIT = 0x002879E8u, 
    MLSS_SENTINEL = 0x00287810u, MLSS_RENDER_RUN_LR = 0x0013DEB0u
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
/* the sprites turned along their move (sparks, stars): where each was when last drawn, kept by the draw itself */
enum { MLSS_TRAIL_MAX = 512 };
static uint32_t g_trail_at[MLSS_TRAIL_MAX], g_trail[MLSS_TRAIL_MAX][4], g_trail_n = 0u;
static uint32_t g_mlss_bottom = 0u; /* the bottom screen is being drawn */
static uint32_t g_mlss_clear = 0u, g_mlss_clear_what, g_mlss_clear_self; /* the clearing it asked for, 0 for none, and whose */
static uint32_t g_mlss_alpha = 0u; /* that image's time in the step (native 52's r0, a float's bits) */
static uint32_t g_mlss_image_run = 0u; /* the image's list run by mlss_image, under way */

/* The fades: the colour the scene's materials blend toward, the TEV stages' constant colour (0x0C3: the Toads' room's
 * dark fade, 7920 steps in, alpha +0x20 a step), written by the step's update once a step: each image of the step had
 * the step's. The constant colours written in the list (the buffers it calls followed) are placed at the image's
 * time, from the step before's last image's, and put back once the image has run: the top screen's only (the first list
 * run of the image; the bottom one is drawn at the step's last image). Each is known by the texture drawn with, the
 * stage and its turn among those. */
enum { MLSS_COLS = 1024 }; /* shortcut: as many stages set on the top screen at most, the rest keep the step's colour */
static uint32_t g_mlss_col_prev[MLSS_COLS], g_mlss_col_cur[MLSS_COLS], g_mlss_col_va[MLSS_COLS];
static uint32_t g_mlss_col_prev_name[MLSS_COLS], g_mlss_col_name[MLSS_COLS];
static uint8_t g_mlss_col_reg[MLSS_COLS];
static float mlss_half(uint32_t h) {
    const uint32_t bits = h & 0x7FFFu ? (h & 0x8000u) << 16 | ((h & 0x7FFFu) + (112u << 10)) << 13 : 0u;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static uint32_t mlss_to_half(float f) {
    uint32_t bits;
    memcpy(&bits, &f, 4);
    const uint32_t e = bits >> 23 & 0xFFu;
    return e < 113u ? 0u : (bits >> 16 & 0x8000u) | ((bits & 0x7FFFFFFFu) >> 13) - (112u << 10);
}
static uint32_t g_mlss_col_prev_n = 0u, g_mlss_col_kept_n = 0u, g_mlss_col_kept_va[MLSS_COLS], g_mlss_col_kept[MLSS_COLS];

static void mlss_colours(Context *ctx, uint32_t cl, uint32_t alpha_bits, uint32_t is_last) {
    enum { REQS = 64, REQ_WORDS = 7 };
    const uint32_t count = cl ? mem_read32(ctx, cl + 0x20u) : 0u, req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;
    uint32_t n = 0u, texture = 0u;
    g_mlss_col_kept_n = 0u;
    uint32_t q = 0u;
    while (q < count && q < REQS && req_arr && (mem_read32(ctx, req_arr + q * REQ_WORDS * 4u) & 0xFFu) != 1u) ++q; /* a list run */
    if (q < count && q < REQS && req_arr) {
        uint32_t base = mem_read32(ctx, req_arr + (q * REQ_WORDS + 1u) * 4u);
        uint32_t words = (mem_read32(ctx, req_arr + (q * REQ_WORDS + 2u) * 4u) & ~3u) / 4u;
        uint32_t jsz[2] = {0u, 0u}, jad[2] = {0u, 0u};
        const uint32_t heap = base >= 0x30000000u ? 0x30000000u : 0x14000000u; /* where the linear heap is (0x14000000: a state saved before 2026-12-16) */
        for (uint32_t hop = 0; hop < 4096u && base; ++hop) { /* the list, then the buffers it jumps to (a call: channel 0 there, channel 1 back) */
            uint32_t next = 0u;
            for (uint32_t i = 0; i + 2u <= words && !next;) {
                const uint32_t hdr = mem_read32(ctx, base + (i + 1u) * 4u);
                const uint32_t reg = hdr & 0x3FFu, extra = (hdr >> 20) & 0xFFu;
                if (i + 2u + extra > words) break;
                for (uint32_t e = 0; e <= extra; ++e) {
                    const uint32_t r = (hdr >> 31) ? reg + e : reg, at = base + (e ? i + 1u + e : i) * 4u, v = mem_read32(ctx, at);
                    if (r == 0x238u || r == 0x239u) jsz[r - 0x238u] = v;
                    else if (r == 0x85u) texture = v;
                    else if (r == 0x23Au || r == 0x23Bu) jad[r - 0x23Au] = v;
                    else if ((r == 0x23Cu || r == 0x23Du) && jad[r - 0x23Cu] && jsz[r - 0x23Cu] && jsz[r - 0x23Cu] < 0x10000u) {
                        const uint32_t jp = jad[r - 0x23Cu] << 3; /* FCRAM (the linear heap) or VRAM */
                        next = jp >= 0x20000000u && jp < 0x28000000u ? jp - 0x20000000u + heap : jp >= 0x18000000u && jp < 0x18600000u ? jp + 0x07000000u : 0u;
                        if (next) words = jsz[r - 0x23Cu] * 2u;
                    } else if (((((r >= 0xC0u && r < 0xE0u) || r >= 0xF0u) && r < 0x100u && (r & 7u) == 3u) || r == 0xA9u || r == 0xAAu) && n < MLSS_COLS)
                        g_mlss_col_name[n] = texture << 8 ^ r, g_mlss_col_reg[n] = (uint8_t)r, g_mlss_col_va[n] = at, g_mlss_col_cur[n++] = v; /* a stage's constant colour, or the noise's phases */
                }
                i += 2u + extra;
                i += i & 1u;
            }
            base = next;
        }
    }
    if (is_last) { /* the step's own, kept for the next step's images */
        memcpy(g_mlss_col_prev, g_mlss_col_cur, n * 4u), memcpy(g_mlss_col_prev_name, g_mlss_col_name, n * 4u), g_mlss_col_prev_n = n;
        return;
    }
    float alpha;
    memcpy(&alpha, &alpha_bits, 4);
    for (uint32_t k = 0; k < n; ++k) {
        uint32_t turn = 0u, w = 0u;
        for (uint32_t j = 0; j < k; ++j) turn += g_mlss_col_name[j] == g_mlss_col_name[k];
        while (w < g_mlss_col_prev_n && (g_mlss_col_prev_name[w] != g_mlss_col_name[k] || turn--)) ++w;
        if (w == g_mlss_col_prev_n) continue;
        const uint32_t p = g_mlss_col_prev[w], c = g_mlss_col_cur[k];
        if (p == c) continue;
        uint32_t v = 0u, jumps = 0u; /* a component that jumps is another thing's colour, or a flash */
        if (g_mlss_col_reg[k] < 0xC0u) { /* a made-up texture's noise (the darkened skies): amplitude, then phase (a 16-bit float) */
            const float pf = mlss_half(p >> 16), cf = mlss_half(c >> 16);
            jumps = (p ^ c) & 0xFFFFu || cf - pf > 0.5f || pf - cf > 0.5f;
            v = (c & 0xFFFFu) | mlss_to_half(pf + (cf - pf) * alpha) << 16;
        } else for (uint32_t s = 0; s < 32u; s += 8u) {
            const int pb = (int)(p >> s & 0xFFu), cb = (int)(c >> s & 0xFFu);
            jumps |= cb - pb > 100 || pb - cb > 100;
            v |= (uint32_t)(uint8_t)(pb + (cb - pb) * alpha + 0.5f) << s;
        }
        if (jumps) continue;
        g_mlss_col_kept_va[g_mlss_col_kept_n] = g_mlss_col_va[k], g_mlss_col_kept[g_mlss_col_kept_n++] = c; /* put back after the image */
        mem_write32(ctx, g_mlss_col_va[k], v);
    }
}

static void mlss_colours_back(Context *ctx) {
    for (uint32_t k = 0; k < g_mlss_col_kept_n; ++k) mem_write32(ctx, g_mlss_col_kept_va[k], g_mlss_col_kept[k]);
    g_mlss_col_kept_n = 0u;
}

/* The sprites (f_001531CC, f_001536B4: an animation player r0, one of its nodes r1, drawn at the player's time
 * +0x1284) are written into draw entries of 0x98 bytes taken one after the other ([[player+0x1180]+0x10]), each
 * entry's matrix sent later from the entry (0x00154FEC). An entry's place is only its rank in the image: when one
 * sprite goes (Superstar Saga's oldest firework of the title), all those after it move up one, and the host, following matrices
 * by address, would place each between two different sprites. So each sprite gets a name kept from step to step:
 * the same player, node and particle (its own state, [player+0x1190]: many drawn at the same time 0 exchanged their
 * names when one died, and jumped) at the latest time not after its own (an animation runs forward), or the only one of
 * them (a loop starting again); a new name otherwise. Its entries are followed by that name (native 77). */
enum { MLSS_SPR_MAX = 1024, MLSS_SPR_SUB = 64, MLSS_ENTRY = 0x98u };
typedef struct { uint32_t player, node, part, time, name, from, to, turned; } MlssSpr;
static MlssSpr g_spr_cur[MLSS_SPR_MAX], g_spr_prev[MLSS_SPR_MAX]; /* this image's, the last step's last image's */
static uint8_t g_spr_taken[MLSS_SPR_MAX];
static uint32_t g_spr_ncur, g_spr_nprev, g_spr_next;
static uint32_t g_spr_key_turned; /* the sprite of the last mlss_spr_key is one turned along its move */

static void mlss_spr_begin(void) {
    g_spr_ncur = 0u;
    memset(g_spr_taken, 0, sizeof g_spr_taken);
}

static void mlss_spr_commit(void) {
    memcpy(g_spr_prev, g_spr_cur, g_spr_ncur * sizeof *g_spr_cur);
    g_spr_nprev = g_spr_ncur;
}

static uint32_t mlss_spr_name(uint32_t player, uint32_t node, uint32_t part, uint32_t time) {
    uint32_t best = MLSS_SPR_MAX, alone = MLSS_SPR_MAX, same = 0u;
    for (uint32_t i = 0; i < g_spr_nprev; ++i) {
        const MlssSpr *p = &g_spr_prev[i];
        if (p->player != player || p->node != node) continue;
        ++same, alone = i;
        if (g_spr_taken[i] || p->part != part || p->time > time) continue;
        if (best == MLSS_SPR_MAX || p->time > g_spr_prev[best].time) best = i;
    }
    if (best == MLSS_SPR_MAX && same == 1u && !g_spr_taken[alone]) best = alone;
    if (best != MLSS_SPR_MAX) {
        g_spr_taken[best] = 1u;
        return g_spr_prev[best].name;
    }
    return g_spr_next = (g_spr_next + MLSS_SPR_SUB) & 0x0FFFFFFFu;
}

/* one sprite drawn by fn (the override's own call of it), its name and entries noted; 0 if the game stopped */
static int mlss_spr_draw(Context *ctx, uint32_t fn) {
    const uint32_t player = ctx->r[0], node = ctx->r[1];
    const uint32_t alloc = mem_read32(ctx, player + 0x1180u), from = mem_read32(ctx, alloc + 0x10u);
    MlssSpr *s = &g_spr_cur[g_spr_ncur++];
    s->player = player, s->node = node, s->part = mem_read32(ctx, player + 0x1190u), s->time = mem_read32(ctx, player + 0x1284u);
    s->name = mlss_spr_name(player, node, s->part, s->time);
    s->from = s->to = from, s->turned = 0u;
    if (!mlss_call_arm(ctx, fn)) return 0;
    s->to = mem_read32(ctx, alloc + 0x10u);
    return 1;
}

/* the name an entry's matrix is followed by, 0 for none: the latest sprite holding it (the entries are taken again
 * from the start when the game starts over) */
static uint32_t mlss_spr_key(uint32_t entry) {
    g_spr_key_turned = 0u;
    for (uint32_t i = g_spr_ncur; i-- > 0u;) {
        const MlssSpr *s = &g_spr_cur[i];
        if (entry < s->from || entry >= s->to) continue;
        const uint32_t sub = (entry - s->from) / MLSS_ENTRY;
        /* shortcut: a sprite of more than 64 entries, or an entry not on the 0x98 grid, keeps its address */
        if (sub >= MLSS_SPR_SUB || (entry - s->from) % MLSS_ENTRY) return 0u;
        g_spr_key_turned = s->turned;
        return 0xF0000000u | ((s->name + sub) & 0x0FFFFFFFu);
    }
    return 0u;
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
    /* the bottom screen, at the step's last image only (native 75: the host shows the last one made) */
    if (is_last) {
        g_mlss_clear_self = self, g_mlss_clear = 0u, g_mlss_bottom = 1u;
        const int drawn = mlss_screen_begin(ctx, self, list, 0x401u, mem_read8(ctx, self + 0x40u)) &&
                          mlss_virtual(ctx, self, 0x34u, list, 0u);
        g_mlss_bottom = 0u;
        if (!drawn) return 0;
        if (!mlss_screen_end(ctx, self, list, 0x401u, index)) return 0;
    } else if (g_mlss_clear && g_mlss_clear_self == self) {
        /* the bottom screen clears the picture both are drawn in: without it each image was drawn over the one before
         * (the field's shadows and text boxes, half clear, darker at each image of a step) */
        if (!mlss_call(ctx, 0x00347268, g_mlss_clear, list + 8u, g_mlss_clear_what, 0u)) return 0;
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
        mlss_spr_begin();
        const int ok = mlss_image(ctx, self, stereo, is_last, mode);
        if (ok && is_last) mlss_spr_commit();
        g_mlss_draw = 0u, g_mlss_between = 0u;
        while (g_trail_n) {
            --g_trail_n;
            for (uint32_t w = 0; w < 4u; ++w) mem_write32(ctx, g_trail_at[g_trail_n] + w * 4u, g_trail[g_trail_n][w]);
        }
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

/* f_(target + 0x24, list + 8, what, 0): the target cleared, put into the list */
RECOMP_OVERRIDE(0x00347268) {
    if (g_mlss_bottom) g_mlss_clear = ctx->r[0], g_mlss_clear_what = ctx->r[2];
    CALL(RECOMP_ORIGINAL(0x00347268));
}

/* a sprite standing in the tilted scene (its height goes to y and to the depth alike, its own depth is flat): its 3x3
 * rows 1 and 2 lean together, which the host takes for a table sent as a matrix and leaves as it is */
static int mlss_leans(Context *ctx, uint32_t m) {
    float v[2][3], d = 0.0f, n1 = 0.0f, n2 = 0.0f;
    for (uint32_t k = 0; k < 3u; ++k) {
        const uint32_t a = mem_read32(ctx, m + 16u + k * 4u), b = mem_read32(ctx, m + 32u + k * 4u);
        memcpy(&v[0][k], &a, 4), memcpy(&v[1][k], &b, 4);
        d += v[0][k] * v[1][k], n1 += v[0][k] * v[0][k], n2 += v[1][k] * v[1][k];
    }
    return d * d > 0.2f * n1 * n2;
}

/* a 3x4 matrix written into a list after its index (r0 = the place, r1 = the matrix, r2 = the header word): while
 * the override draws, the host writes it where the matrix read from that address is at the image's time */
RECOMP_OVERRIDE(0x0026C160) {
    static uint32_t inside = 0u;
    if (g_mlss_draw && !inside) {
        const uint32_t key = ctx->r[14] == 0x00154FECu ? mlss_spr_key(ctx->r[1] - 0x10u) : 0u; /* a sprite's entry */
        if (key && (g_spr_key_turned || mlss_leans(ctx, ctx->r[1]))) { /* no turn and scale: placed number by number */
            const uint32_t at = ctx->r[0], from = ctx->r[1], head = ctx->r[2], lr = ctx->r[14];
            ctx->r[0] = from, ctx->r[1] = 12u, ctx->r[2] = 0x102u, ctx->r[3] = key, ctx->r[12] = 82u;
            SVC(0x0026C160u, 0xF0u);
            ctx->r[0] = at, ctx->r[1] = from, ctx->r[2] = head;
            inside = 1u;
            const int ok = mlss_call_arm(ctx, 0x0026C160u);
            inside = 0u;
            const uint32_t r0 = ctx->r[0];
            ctx->r[12] = 69u;
            SVC(0x0026C160u, 0xF0u);
            if (!ok) return;
            ctx->r[0] = r0;
            RETURN_TO(lr);
            return;
        }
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

/* the two sprite drawers, while the override draws: each sprite's name and entries noted (mlss_spr_draw) */
RECOMP_OVERRIDE(0x001531CC) {
    static uint32_t inside = 0u;
    if (!g_mlss_draw || inside || g_spr_ncur >= MLSS_SPR_MAX) {
        CALL(RECOMP_ORIGINAL(0x001531CC));
        return;
    }
    const uint32_t lr = ctx->r[14];
    inside = 1u;
    const int ok = mlss_spr_draw(ctx, 0x001531CCu);
    inside = 0u;
    if (ok) RETURN_TO(lr);
}

RECOMP_OVERRIDE(0x001536B4) {
    static uint32_t inside = 0u;
    if (!g_mlss_draw || inside || g_spr_ncur >= MLSS_SPR_MAX) {
        CALL(RECOMP_ORIGINAL(0x001536B4));
        return;
    }
    const uint32_t lr = ctx->r[14];
    inside = 1u;
    const int ok = mlss_spr_draw(ctx, 0x001536B4u);
    inside = 0u;
    if (ok) RETURN_TO(lr);
}

/* f_00269B08(player, out, node, kind, matrix): a sprite's matrix turned to the camera. Kind 7 turns it along its move
 * since it was last drawn (12 bytes and a first-time flag at [player+0x1190], written by the draw): drawn again in the
 * same step it had not moved, and the sparks of the images after the first stood upright. At an image between two steps
 * the place is put back once the image is drawn: the step's last image is the game's own, once, as on the console. */
RECOMP_OVERRIDE(0x00269B08) {
    if (g_mlss_draw && ctx->r[3] == 7u && g_spr_ncur) g_spr_cur[g_spr_ncur - 1u].turned = 1u;
    if (g_mlss_between && ctx->r[3] == 7u) {
        const uint32_t at = mem_read32(ctx, ctx->r[0] + 0x1190u);
        uint32_t i = 0u;
        while (i < g_trail_n && g_trail_at[i] != at) ++i;
        if (i == g_trail_n && i < MLSS_TRAIL_MAX) { /* shortcut: past 512 of them in an image, the rest stand upright */
            g_trail_at[i] = at, ++g_trail_n;
            for (uint32_t w = 0; w < 4u; ++w) g_trail[i][w] = mem_read32(ctx, at + w * 4u);
        }
    }
    CALL(RECOMP_ORIGINAL(0x00269B08));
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
/* f_0014F800(queue, list): a queue of things to draw written into the list, which the game consumes as it draws it:
 * its own flags cleared or set (+0x172, +0x173, +0x1AC..+0x1AE, +0x1E0, +0x240, [+0x244]+0x6C0), each entry (a ring
 * from +4: next +0, previous +4) drawn while +0xD8, +0xD8 then set to +0x7E & 1, and the entries not drawn or marked
 * +0xD9 taken out of the ring and given back to their pool. The game draws once a step; at an image between two
 * steps the queue is drawn as it is and left as it was: only the drawn entries in the ring, none marked, then the
 * ring, the marks and the flags put back. The step's last image is the game's own, once, as on the console. */
RECOMP_OVERRIDE(0x0014F800) {
    enum { MLSS_FX_MAX = 1024 };
    static uint32_t inside = 0u; /* the game's function called from here */
    if (!g_mlss_draw || !g_mlss_between || inside) {
        CALL(RECOMP_ORIGINAL(0x0014F800));
        return;
    }
    const uint32_t q = ctx->r[0], list = ctx->r[1], ring = q + 4u, lr = ctx->r[14];
    static uint32_t node[MLSS_FX_MAX], link[MLSS_FX_MAX][2];
    static uint8_t mark[MLSS_FX_MAX][2];
    uint32_t n = 0u;
    for (uint32_t e = mem_read32(ctx, ring); e != ring; e = mem_read32(ctx, e)) {
        if (n == MLSS_FX_MAX) { /* shortcut: a longer queue is drawn as the game does (consumed), seen at most ~200 */
            CALL(RECOMP_ORIGINAL(0x0014F800));
            return;
        }
        node[n] = e, link[n][0] = mem_read32(ctx, e), link[n][1] = mem_read32(ctx, e + 4u);
        mark[n][0] = mem_read8(ctx, e + 0xD8u), mark[n][1] = mem_read8(ctx, e + 0xD9u), ++n;
    }
    const uint32_t ring_next = mem_read32(ctx, ring), ring_prev = mem_read32(ctx, ring + 4u);
    const uint32_t sub = mem_read32(ctx, q + 0x244u);
    const uint8_t f171 = mem_read8(ctx, q + 0x172u), f172 = mem_read8(ctx, q + 0x173u), f240 = mem_read8(ctx, q + 0x240u);
    const uint8_t f1ac = mem_read8(ctx, q + 0x1ACu), f1ad = mem_read8(ctx, q + 0x1ADu), f1ae = mem_read8(ctx, q + 0x1AEu);
    const uint32_t f1e0 = mem_read32(ctx, q + 0x1E0u);
    const uint8_t f6c0 = sub ? mem_read8(ctx, sub + 0x6C0u) : 0u;

    /* the ring of the drawn entries only, none marked to go */
    uint32_t prev = ring;
    for (uint32_t i = 0; i < n; ++i) {
        if (!mark[i][0]) continue;
        mem_write32(ctx, prev, node[i]);
        mem_write32(ctx, node[i] + 4u, prev);
        mem_write8(ctx, node[i] + 0xD9u, 0u);
        prev = node[i];
    }
    mem_write32(ctx, prev, ring);
    mem_write32(ctx, ring + 4u, prev);

    ctx->r[0] = q, ctx->r[1] = list;
    inside = 1u;
    const int ok = mlss_call_arm(ctx, 0x0014F800u);
    inside = 0u;

    for (uint32_t i = 0; i < n; ++i) {
        mem_write32(ctx, node[i], link[i][0]), mem_write32(ctx, node[i] + 4u, link[i][1]);
        mem_write8(ctx, node[i] + 0xD8u, mark[i][0]), mem_write8(ctx, node[i] + 0xD9u, mark[i][1]);
    }
    mem_write32(ctx, ring, ring_next), mem_write32(ctx, ring + 4u, ring_prev);
    mem_write8(ctx, q + 0x172u, f171), mem_write8(ctx, q + 0x173u, f172), mem_write8(ctx, q + 0x240u, f240);
    mem_write8(ctx, q + 0x1ACu, f1ac), mem_write8(ctx, q + 0x1ADu, f1ad), mem_write8(ctx, q + 0x1AEu, f1ae);
    mem_write32(ctx, q + 0x1E0u, f1e0);
    if (sub) mem_write8(ctx, sub + 0x6C0u, f6c0);
    if (!ok) return;
    RETURN_TO(lr);
}

RECOMP_OVERRIDE(0x00288048) {
    static uint32_t again = 0u; /* nested: the note taken back even when the time slice ends inside */
    const uint32_t lr = ctx->r[14], was = g_mlss_from_render;
    if (again) {
        again = 0u;
        CALL(RECOMP_ORIGINAL(0x00288048));
        return;
    }
    again = 1u;
    g_mlss_from_render = lr == MLSS_RENDER_RUN_LR;
    const int ok = mlss_call_arm(ctx, 0x00288048u);
    g_mlss_from_render = was;
    if (ok) RETURN_TO(lr);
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

    if (!enabled || !cl || mem_read8(ctx, MLSS_G_NNGX + 0x11u)) {
        ctx->r[0] = cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0028780C));
        return;
    }
    g_mlss_reenter = 1u;
    ctx->r[0] = cl;
    int ok = mlss_call_arm(ctx, MLSS_RUN);      /* nngxRunCmdlist */
    if (ok) ok = mlss_call_arm(ctx, MLSS_WAIT); /* nngxWaitCmdlistDone */
    g_mlss_reenter = 0u;
    if (!ok) return;
    ctx->r[0] = 7u; /* the game's own image, shown once */
    ctx->r[12] = 54u;
    SVC(0x0028780Cu, 0xF0u);
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}

/* TEST teleport (bench-ref/zones-jeux.py): MLBIS_TP=<nth call>:<map>[:<point>] (hex), the nth call of the room
 * request 0x00219438 (r1 the map, r2 the entry point, FFFF its default) asks for that room instead: the 3rd, from a
 * new game with A pressed, is the first room played (598 of the 712 maps give a picture: agent-mlbis/salles-ok.txt) */
RECOMP_OVERRIDE(0x00219438) {
    static uint32_t calls = 0u;
    const char *tp = getenv("MLBIS_TP");
    if (tp) {
        char *end;
        const unsigned long nth = strtoul(tp, &end, 10);
        if (*end == ':' && nth == ++calls) {
            ctx->r[1] = (uint32_t)strtoul(end + 1, &end, 16);
            ctx->r[2] = *end == ':' ? (uint32_t)strtoul(end + 1, NULL, 16) : 0xFFFFu;
        }
    }
    CALL(RECOMP_ORIGINAL(0x00219438));
}
