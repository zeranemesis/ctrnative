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
 * list, f_002F16CC, flushes the command buffer and runs it, nngxRunCmdlist 0x002F165C(cl = list + 8), not waited
 * for), waited for at 0x00140CBC (nngxWaitCmdlistDone, 0x002F1838) and shown by f_002F1D78(display manager
 * 0x004B4058): the back buffer of each screen ((~manager+0xB8) & 1, entries of 28 bytes at manager +0x70) handed to
 * the display by 0x001118F8 (nngx's swap by address: the GSP framebuffer slot of each screen, nngx +0x14C/+0x150,
 * turned), then the buffers turned (f_002F1D64, manager +0xB8). nngx's state: 0x004B8090.
 * Here, at that run (nngxRunCmdlist called by f_002F1F34 called at 0x001406F4), the list is run K times, one image per
 * refresh of the display, each with its moving matrices placed at its time by the host, waited for, its pictures
 * shown by f_002F1D78 (the manager's and nngx's swap state put back after: the renderer's own show later shows the
 * same buffers) and handed to the host's queue. The step's last image is the game's own list.
 * The list (28-byte requests at cl+0x18, count cl+0x20): fill, top commands, top transfer (out 256x416), fill, bottom
 * commands, bottom transfer (out 256x320), as Dream Team's.
 *
 * Now the game draws every image itself (Super Mario 3D Land's way): f_00140448 is the scenes' step (virtual slot 0
 * of 12 scene classes), Paper Jam's f_001B6C54 call for call (same fields; Paper Jam's address -> this one's):
 * events cleared 0x0012715C -> 0x002ECCE0, display wait cleared 0x0018ABC4 -> 0x002ECCD8, list waited for 0x0010DB60
 * -> 0x002F1838, list reset 0x0011A694 -> 0x00112910, its id [0x00728358+0xB8] -> [0x004A0DF8], screen begun
 * 0x002281DC -> 0x002D7048 and ended 0x00227ED4 -> 0x002D6F94, camera 0x00187710/0x0061C23C/0x001876FC ->
 * 0x002DCF78/0x00409950/0x002DF0F4, the scene's 12 bytes 0x00594AF4/AB8/A68 -> 0x003F77E0/7A4/754, right eye
 * 0x00104D70 -> 0x002F16BC, 0x00187644 -> 0x00135EC0, run 0x001014B4 -> 0x002F1F34, events waited for 0x0012EE48 ->
 * 0x002EE8F4, shown 0x00105248/0x00105318 -> 0x002F1D78/0x002F1D64, 0x00124110 -> 0x002E8B70, 0x001C22EC ->
 * 0x0014AF88, display wait 0x0018AD80 -> 0x00138C1C, the step's jobs 0x001EF9E8/0x001C45E0 -> 0x002D2F4C/0x0014CDF0,
 * the display 0x007C406C -> 0x004B4058 (its picture index 0x002D714C), the screens' light 0x00659C2C -> 0x002D6F4C.
 * The step taken here is the function's course without the queue (this+0x45 0 or 1): the update once, then for each
 * image the scene's own draw, run, wait and show, the host placing each matrix the game sends (0x002D5EF8, 0x002D5F34
 * below) where it is at the image's time. The courses this+0x45 2 and 3 keep the replay below.
 */

enum {
    MLSS_G_NNGX = 0x004B8090u, MLSS_RUN = 0x002F165Cu, MLSS_WAIT = 0x002F1838u, MLSS_SHOW = 0x002F1D78u,
    MLSS_MGR = 0x004B4058u, MLSS_SENTINEL = 0x002F1660u, MLSS_RENDER_RUN_LR = 0x001406F8u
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

enum { MLSS_DISPLAY = 0x004B4058u };

static uint32_t g_mlss_draw = 0u; /* the override's own draw is under way: the matrices sent are the host's to place */
static uint32_t g_mlss_between = 0u; /* that draw is of an image between two steps (not the step's last) */

/* The sprites (f_00153550, f_00153A1C: an animation player r0, one of its nodes r1, drawn at the player's time
 * +0x1280) are written into draw entries of 0x94 bytes taken one after the other ([[player+0x1180]+0x10]), each
 * entry's matrix sent later from the entry (0x001552B4). An entry's place is only its rank in the image: when one
 * sprite goes (the oldest firework of the title), all those after it move up one, and the host, following matrices
 * by address, would place each between two different sprites. So each sprite gets a name kept from step to step:
 * the same player and node at the latest time not after its own (an animation runs forward), or the only one of
 * them (a loop starting again); a new name otherwise. Its entries are followed by that name (native 77). */
enum { MLSS_SPR_MAX = 1024, MLSS_SPR_SUB = 64, MLSS_ENTRY = 0x94u };
typedef struct { uint32_t player, node, time, name, from, to; } MlssSpr;
static MlssSpr g_spr_cur[MLSS_SPR_MAX], g_spr_prev[MLSS_SPR_MAX]; /* this image's, the last step's last image's */
static uint8_t g_spr_taken[MLSS_SPR_MAX];
static uint32_t g_spr_ncur, g_spr_nprev, g_spr_next;

static void mlss_spr_begin(void) {
    g_spr_ncur = 0u;
    memset(g_spr_taken, 0, sizeof g_spr_taken);
}

static void mlss_spr_commit(void) {
    memcpy(g_spr_prev, g_spr_cur, g_spr_ncur * sizeof *g_spr_cur);
    g_spr_nprev = g_spr_ncur;
}

static uint32_t mlss_spr_name(uint32_t player, uint32_t node, uint32_t time) {
    uint32_t best = MLSS_SPR_MAX, alone = MLSS_SPR_MAX, same = 0u;
    for (uint32_t i = 0; i < g_spr_nprev; ++i) {
        const MlssSpr *p = &g_spr_prev[i];
        if (p->player != player || p->node != node) continue;
        ++same, alone = i;
        if (g_spr_taken[i] || p->time > time) continue;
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
    s->player = player, s->node = node, s->time = mem_read32(ctx, player + 0x1280u);
    s->name = mlss_spr_name(player, node, s->time);
    s->from = s->to = from;
    if (!mlss_call_arm(ctx, fn)) return 0;
    s->to = mem_read32(ctx, alloc + 0x10u);
    return 1;
}

/* the name an entry's matrix is followed by, 0 for none: the latest sprite holding it (the entries are taken again
 * from the start when the game starts over) */
static uint32_t mlss_spr_key(uint32_t entry) {
    for (uint32_t i = g_spr_ncur; i-- > 0u;) {
        const MlssSpr *s = &g_spr_cur[i];
        if (entry < s->from || entry >= s->to) continue;
        const uint32_t sub = (entry - s->from) / MLSS_ENTRY;
        /* shortcut: a sprite of more than 64 entries, or an entry not on the 0x94 grid, keeps its address */
        if (sub >= MLSS_SPR_SUB || (entry - s->from) % MLSS_ENTRY) return 0u;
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
    if (!mlss_call(ctx, 0x002ECCE0u, self + 0x368u, 0u, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x002ECCE0u, self + 0x370u, 0u, 0u, 0u)) return 0;
    mem_write8(ctx, self + 0x378u, 0u);
    return mlss_call(ctx, 0x002ECCD8u, self + 0x41Cu, 0u, 0u, 0u);
}

/* one screen begun (0x002D7048) or ended (0x002D6F94: its transfer to the display's picture `index`) */
static inline int mlss_screen_begin(Context *ctx, uint32_t self, uint32_t list, uint32_t screen, uint32_t flag) {
    if (!mlss_virtual(ctx, self, 0x4Cu, 0u, 0u)) return 0;
    mem_write32(ctx, ctx->r[13], ctx->r[0]);
    return mlss_call(ctx, 0x002D7048u, screen, list, flag ? 7u : 0u, 0x500u);
}

static inline int mlss_screen_end(Context *ctx, uint32_t self, uint32_t list, uint32_t screen, uint32_t index) {
    if (!mlss_virtual(ctx, self, 0x4Cu, 0u, 0u)) return 0;
    mem_write32(ctx, ctx->r[13], 0u);
    mem_write32(ctx, ctx->r[13] + 4u, ctx->r[0]);
    mem_write32(ctx, ctx->r[13] + 8u, MLSS_DISPLAY);
    return mlss_call(ctx, 0x002D6F94u, screen, list, index, 0x500u);
}

/* the camera's projection and view written at the list's place (0x00409950, from this+0x20C) */
static inline int mlss_camera(Context *ctx, uint32_t self, uint32_t list, uint32_t screen) {
    if (!mlss_call(ctx, 0x002DCF78u, list, 0u, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x00409950u, self + 0x20Cu, ctx->r[0], screen, 0u)) return 0;
    return mlss_call(ctx, 0x002DF0F4u, list, ctx->r[0], 0u, 0u);
}

/* One image, as 0x001407F0..0x00140F74 with no queue: a free list taken, the three pictures drawn into it by the
 * scene, the list run, waited for and shown. The guest's stack: 0x60 bytes under the caller's, the three words at its
 * top for the arguments passed there, the scene's 12 bytes of 0x003F77E0 at +0x30. The display's refresh events
 * (this+0x368) are left to the step's last image. */
static int mlss_image(Context *ctx, uint32_t self, uint32_t stereo, uint32_t is_last, uint32_t mode) {
    const uint32_t obj = ctx->r[13] + 0x30u;
    if (!mlss_call(ctx, 0x002D714Cu, MLSS_DISPLAY, 0u, 0u, 0u)) return 0;
    const uint32_t index = ctx->r[0];
    uint32_t end = mem_read32(ctx, self + 0x170u);
    if (end == mem_read32(ctx, self + 0x16Cu)) return 0; /* no free list: never, the queue is not used here */
    end -= 4u;
    const uint32_t list = mem_read32(ctx, end);
    mem_write32(ctx, self + 0x170u, end);

    if (!mlss_call(ctx, 0x00112910u, list, 0u, 0u, 0u)) return 0;
    mem_write32(ctx, list + 0x78u, mem_read32(ctx, 0x004A0DF8u));
    mem_write8(ctx, list + 0x7Cu, 0u);
    mem_write8(ctx, list + 0x7Du, 0u);
    if (!mlss_call(ctx, 0x002ECCE0u, list + 0x80u, 0u, 0u, 0u)) return 0;
    mem_write8(ctx, list + 0x88u, 0u);
    mem_write8(ctx, list + 0x89u, 0xFFu);
    mem_write32(ctx, self + 0x188u, (list - (self + 0x4Cu)) / 0x8Cu);
    if (!mlss_virtual(ctx, self, 0x1Cu, list, 0u)) return 0;
    if (!mlss_virtual(ctx, self, 0x20u, list, 0u)) return 0;

    if (!mlss_screen_begin(ctx, self, list, 0x400u, mem_read8(ctx, self + 0x3Fu))) return 0;
    if (!mlss_camera(ctx, self, list, 0x400u)) return 0;
    if (!mlss_call(ctx, 0x003F77E0u, obj, 0u, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x003F77A4u, obj, list, 0u, 0u)) return 0;
    if (!mlss_virtual(ctx, self, 0x24u, list, 0u)) return 0; /* the scene draws the top screen */
    if (!mlss_call(ctx, 0x003F7754u, obj, list, 0u, 0u)) return 0;
    if (!mlss_screen_end(ctx, self, list, 0x400u, index)) return 0;
    if (!mlss_virtual(ctx, self, 0x28u, list, 0u)) return 0;
    if (stereo) {
        if (!mlss_screen_begin(ctx, self, list, 0x410u, mem_read8(ctx, self + 0x3Fu))) return 0;
        if (!mlss_camera(ctx, self, list, 0x410u)) return 0;
        if (!mlss_call(ctx, 0x002F16BCu, list, 0u, 0u, 0u)) return 0;
        g_mlss_draw = 2u;
        if (!mlss_virtual(ctx, self, 0x2Cu, list, obj)) return 0; /* the right eye */
        g_mlss_draw = 1u;
        if (!mlss_screen_end(ctx, self, list, 0x410u, index)) return 0;
    }
    if (!mlss_virtual(ctx, self, 0x30u, list, 0u)) return 0;
    /* the bottom screen, at the step's last image only (native 75: the host shows the last one made) */
    if (is_last) {
        if (!mlss_screen_begin(ctx, self, list, 0x401u, mem_read8(ctx, self + 0x40u))) return 0;
        if (!mlss_virtual(ctx, self, 0x34u, list, 0u)) return 0;
        if (!mlss_screen_end(ctx, self, list, 0x401u, index)) return 0;
    }
    if (!mlss_virtual(ctx, self, 0x38u, list, 0u)) return 0;
    if (!mlss_virtual(ctx, self, 0x3Cu, list, 0u)) return 0;

    const uint32_t id = mem_read32(ctx, self + 0x190u);
    mem_write32(ctx, list + 0x78u, id);
    mem_write8(ctx, list + 0x7Cu, (uint8_t)stereo);
    if (!mlss_call(ctx, 0x00135EC0u, list, 0u, 0u, 0u)) return 0;
    mem_write8(ctx, list + 0x88u, (uint8_t)ctx->r[0]);
    mem_write8(ctx, list + 0x7Du, 0u);
    mem_write8(ctx, list + 0x89u, (uint8_t)index);
    /* the lists' count, once per step as the game makes one list a step: copied to this+0x19C at the step's start, it
     * is the time the scene's objects animate by (0x002B424C: the effects' last drawn time) */
    if (is_last) mem_write32(ctx, self + 0x190u, id == 0xFFFFFFFFu ? 1u : id + 1u);

    /* run, waited for, shown (0x00140C44.., 0x00140EF8..) */
    mem_write32(ctx, self + 0x184u, list);
    if (!mlss_call(ctx, 0x002F1F34u, list, 1u, 0u, 0u)) return 0;
    if (!mlss_call_arm(ctx, 0x002F1838u)) return 0;
    mem_write32(ctx, self + 0x198u, mem_read32(ctx, list + 0x78u));
    mlss_free(ctx, self, list);
    mem_write32(ctx, self + 0x184u, 0u);
    if (is_last && mode == 1u) {
        if (!mlss_call(ctx, 0x002EE8F4u, self + 0x368u, 0u, 0u, 0u)) return 0;
        if (!mlss_call(ctx, 0x002EE8F4u, self + 0x370u, 0u, 0u, 0u)) return 0;
    }
    if (is_last && !mlss_clear_events(ctx, self)) return 0;
    if (!mlss_call(ctx, 0x002F1D78u, MLSS_DISPLAY, stereo, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x002F1D64u, MLSS_DISPLAY, 0u, 0u, 0u)) return 0;
    if (!mlss_call(ctx, 0x002E8B70u, 0x400u, 0u, 0u, 0u)) return 0;
    mem_write32(ctx, self + 0x18Cu, ctx->r[0]);
    const uint32_t heap = mem_read32(ctx, self + 0x574u);
    if (heap && !mlss_call(ctx, 0x0014AF88u, mem_read32(ctx, heap + 0x24u), 0u, 0u, 0u)) return 0;
    return mlss_virtual(ctx, self, 0x40u, 0u, 0u);
}

/* the scene's step (r0 = this) */
RECOMP_OVERRIDE(0x00140448) {
    const uint32_t self = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14], saved_sp = ctx->r[13];
    const uint32_t mode = mem_read8(ctx, self + 0x45u);
    const uint32_t a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], a12 = ctx->r[12];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00140448u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    /* the mode off, or one of the loop's two other courses (this+0x45: 2 may skip a draw, 3 shows at a set time):
     * the game's own function */
    if (!enabled || mode > 1u) {
        ctx->r[0] = self, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[12] = a12; /* the natives return in r0-r3 */
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00140448));
        return;
    }
    ctx->r[13] = saved_sp - 0x60u;

    /* the step's start (0x00140448..0x00140784), the course without the queue */
    mem_write32(ctx, self + 0x19Cu, mem_read32(ctx, self + 0x190u));
    mem_write32(ctx, self + 0x1A0u, mem_read32(ctx, self + 0x194u));
    mem_write32(ctx, self + 0x1A4u, mem_read32(ctx, self + 0x198u));
    if (!mlss_virtual(ctx, self, 0x14u, 0u, 0u)) return;
    if (!mlss_clear_events(ctx, self)) return;
    const uint32_t running = mem_read32(ctx, self + 0x184u);
    if (running) { /* left by the game's own course: waited for, and what it had queued dropped, as it does itself */
        if (!mlss_call_arm(ctx, 0x002F1838u)) return;
        mem_write32(ctx, self + 0x198u, mem_read32(ctx, running + 0x78u));
        mlss_free(ctx, self, running);
        mem_write32(ctx, self + 0x184u, 0u);
    }
    for (uint32_t q = mem_read32(ctx, self + 0x17Cu); q != mem_read32(ctx, self + 0x180u); q += 4u)
        mlss_free(ctx, self, mem_read32(ctx, q));
    mem_write32(ctx, self + 0x180u, mem_read32(ctx, self + 0x17Cu));
    const uint32_t heap = mem_read32(ctx, self + 0x574u);
    if (heap && mem_read8(ctx, heap + 0x44u)) {
        const uint32_t jobs = mem_read32(ctx, mem_read32(ctx, heap + 0x38u) + 0xA8u);
        if (!mlss_call(ctx, 0x002D2F4Cu, jobs, 0u, 0u, 0u)) return;
        if (!mlss_call(ctx, 0x0014CDF0u, jobs, 0u, 0u, 0u)) return;
        mem_write8(ctx, heap + 0x45u, 1u);
    }

    ctx->r[0] = 1u;
    ctx->r[12] = 72u; /* the game's step, from here */
    SVC(0x00140448u, 0xF0u);
    if (!mlss_virtual(ctx, self, 0x18u, 0u, 0u)) return; /* the scene's update: one step of the game */
    ctx->r[0] = 0u, ctx->r[1] = 0u, ctx->r[2] = 0u;
    ctx->r[12] = 72u; /* to here (nothing of it goes into a list) */
    SVC(0x00140448u, 0xF0u);

    ctx->r[0] = 2u; /* 2: one image per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x00140448u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    const uint32_t stereo = mem_read8(ctx, self + 0x47u) && !mem_read8(ctx, self + 0x49u);
    ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
    SVC(0x00140448u, 0xF0u);

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00140448u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        g_mlss_draw = 1u, g_mlss_between = !is_last;
        mlss_spr_begin();
        const int ok = mlss_image(ctx, self, stereo, is_last, mode);
        if (ok && is_last) mlss_spr_commit();
        g_mlss_draw = 0u, g_mlss_between = 0u;
        ctx->r[12] = 53u;
        SVC(0x00140448u, 0xF0u);
        if (!ok) return;

        ctx->r[0] = 5u; /* 5: the image just shown, into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x00140448u, 0xF0u);

        if (!is_last) { /* no wait between images (the queue paces them): only, when late, straight to the last */
            ctx->r[12] = 63u;
            SVC(0x00140448u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }

    /* the step's end (0x00140F78..0x00140FF8): the screens' light, the game's own wait for the display */
    const uint32_t light = mem_read8(ctx, self + 0x4Au);
    if (light == 1u || light == 3u) {
        if (!mlss_call(ctx, 0x002D6F4Cu, light == 1u ? 0x702u : 0x700u, 0u, 0u, 0u)) return;
        mem_write8(ctx, self + 0x4Au, (uint8_t)(light + 1u));
    }
    if (!mlss_call(ctx, 0x00138C1Cu, self + 0x41Cu, 0u, 0u, 0u)) return;
    if (!mlss_call(ctx, 0x002EE8F4u, self + 0x368u, 0u, 0u, 0u)) return;
    if (!mlss_call(ctx, 0x002EE8F4u, self + 0x370u, 0u, 0u, 0u)) return;
    mem_write8(ctx, self + 0x46u, 0u);
    mem_write32(ctx, self + 0x578u, mem_read32(ctx, self + 0x578u) + 1u);

    ctx->r[13] = saved_sp;
    RETURN_TO(saved_lr);
}

/* a 3x4 matrix written into a list after its index (r0 = the place, r1 = the matrix, r2 = the header word): while
 * the override draws, the host writes it where the matrix read from that address is at the image's time */
RECOMP_OVERRIDE(0x002D5EF8) {
    if (g_mlss_draw) {
        const uint32_t key = ctx->r[14] == 0x001552B4u ? mlss_spr_key(ctx->r[1] - 0x10u) : 0u; /* a sprite's entry */
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x002D5EF8u, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x002D5EF8));
}

/* the two sprite drawers, while the override draws: each sprite's name and entries noted (mlss_spr_draw) */
RECOMP_OVERRIDE(0x00153550) {
    static uint32_t inside = 0u;
    if (!g_mlss_draw || inside || g_spr_ncur >= MLSS_SPR_MAX) {
        CALL(RECOMP_ORIGINAL(0x00153550));
        return;
    }
    const uint32_t lr = ctx->r[14];
    inside = 1u;
    const int ok = mlss_spr_draw(ctx, 0x00153550u);
    inside = 0u;
    if (ok) RETURN_TO(lr);
}

RECOMP_OVERRIDE(0x00153A1C) {
    static uint32_t inside = 0u;
    if (!g_mlss_draw || inside || g_spr_ncur >= MLSS_SPR_MAX) {
        CALL(RECOMP_ORIGINAL(0x00153A1C));
        return;
    }
    const uint32_t lr = ctx->r[14];
    inside = 1u;
    const int ok = mlss_spr_draw(ctx, 0x00153A1Cu);
    inside = 0u;
    if (ok) RETURN_TO(lr);
}

/* the same for a 4x4 matrix (the projection) */
RECOMP_OVERRIDE(0x002D5F34) {
    if (g_mlss_draw) {
        ctx->r[12] = 22u;
        SVC(0x002D5F34u, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x002D5F34));
}

/* f_0014FC54(queue, list): a queue of things to draw written into the list, which the game consumes as it draws it:
 * its own flags cleared or set (+0x171, +0x172, +0x1AC..+0x1AE, +0x1E0, +0x240, [+0x244]+0x6C0), each entry (a ring
 * from +4: next +0, previous +4) drawn while +0xD8, +0xD8 then set to +0x7E & 1, and the entries not drawn or marked
 * +0xD9 taken out of the ring and given back to their pool. The game draws once a step; at an image between two
 * steps the queue is drawn as it is and left as it was: only the drawn entries in the ring, none marked, then the
 * ring, the marks and the flags put back. The step's last image is the game's own, once, as on the console. */
RECOMP_OVERRIDE(0x0014FC54) {
    enum { MLSS_FX_MAX = 1024 };
    static uint32_t inside = 0u; /* the game's function called from here */
    if (!g_mlss_draw || !g_mlss_between || inside) {
        CALL(RECOMP_ORIGINAL(0x0014FC54));
        return;
    }
    const uint32_t q = ctx->r[0], list = ctx->r[1], ring = q + 4u, lr = ctx->r[14];
    static uint32_t node[MLSS_FX_MAX], link[MLSS_FX_MAX][2];
    static uint8_t mark[MLSS_FX_MAX][2];
    uint32_t n = 0u;
    for (uint32_t e = mem_read32(ctx, ring); e != ring; e = mem_read32(ctx, e)) {
        if (n == MLSS_FX_MAX) { /* shortcut: a longer queue is drawn as the game does (consumed), seen at most ~200 */
            CALL(RECOMP_ORIGINAL(0x0014FC54));
            return;
        }
        node[n] = e, link[n][0] = mem_read32(ctx, e), link[n][1] = mem_read32(ctx, e + 4u);
        mark[n][0] = mem_read8(ctx, e + 0xD8u), mark[n][1] = mem_read8(ctx, e + 0xD9u), ++n;
    }
    const uint32_t ring_next = mem_read32(ctx, ring), ring_prev = mem_read32(ctx, ring + 4u);
    const uint32_t sub = mem_read32(ctx, q + 0x244u);
    const uint8_t f171 = mem_read8(ctx, q + 0x171u), f172 = mem_read8(ctx, q + 0x172u), f240 = mem_read8(ctx, q + 0x240u);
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
    const int ok = mlss_call_arm(ctx, 0x0014FC54u);
    inside = 0u;

    for (uint32_t i = 0; i < n; ++i) {
        mem_write32(ctx, node[i], link[i][0]), mem_write32(ctx, node[i] + 4u, link[i][1]);
        mem_write8(ctx, node[i] + 0xD8u, mark[i][0]), mem_write8(ctx, node[i] + 0xD9u, mark[i][1]);
    }
    mem_write32(ctx, ring, ring_next), mem_write32(ctx, ring + 4u, ring_prev);
    mem_write8(ctx, q + 0x171u, f171), mem_write8(ctx, q + 0x172u, f172), mem_write8(ctx, q + 0x240u, f240);
    mem_write8(ctx, q + 0x1ACu, f1ac), mem_write8(ctx, q + 0x1ADu, f1ad), mem_write8(ctx, q + 0x1AEu, f1ae);
    mem_write32(ctx, q + 0x1E0u, f1e0);
    if (sub) mem_write8(ctx, sub + 0x6C0u, f6c0);
    if (!ok) return;
    RETURN_TO(lr);
}

/* f_002F1F34(list, flush): the renderer's run noted */
RECOMP_OVERRIDE(0x002F1F34) {
    const uint32_t was = g_mlss_from_render;
    g_mlss_from_render = ctx->r[14] == MLSS_RENDER_RUN_LR;
    CALL(RECOMP_ORIGINAL(0x002F1F34));
    g_mlss_from_render = was;
}

/* nngxRunCmdlist(cl) */
RECOMP_OVERRIDE(0x002F165C) {
    const uint32_t saved_lr = ctx->r[14];
    if (g_mlss_reenter || !g_mlss_from_render || saved_lr != 0x002F1F78u) {
        CALL(RECOMP_ORIGINAL(0x002F165C));
        return;
    }
    const uint32_t cl = ctx->r[0];
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x002F165Cu, 0xF0u);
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
        CALL(RECOMP_ORIGINAL(0x002F165C));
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
        SVC(0x002F165Cu, 0xF0u);
    }
    if (ctrn_bottom_every()) bot_from = bot_to = 0u; /* the host still shows the last bottom made: this image's */

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x002F165Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x002F165Cu, 0xF0u);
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
        SVC(0x002F165Cu, 0xF0u);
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
        SVC(0x002F165Cu, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x002F165Cu, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the renderer's wait right after returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}
