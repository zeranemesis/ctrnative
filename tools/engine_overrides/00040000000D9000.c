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
#include <string.h>

/*
 * Mario & Luigi: Dream Team Bros. (EUR, 00040000000D9000) - the field draws every image itself (Super Mario 3D
 * Land's way); the field's fade-out (0x001EEC64) too; the scenes' first steps (loading, 1 to 3 steps) still replay the
 * step's command list; the battle steps of the game's other course ([this+0x25000]+0x63, never met in the intro) keep
 * the game's own run
 *
 * AlphaDream's loop, 30 steps a second (the game waits for two refreshes a step). Title, intro and the field: the
 * step's list run (nngxRunCmdlist 0x0010C868 called at 0x001F2048 by f_001F2010(fw), not waited for; fw+0x34/+0x38 the
 * two lists, fw+0x3C the one drawn), then waited for (fw's vt+0xD8, nngxWaitCmdlistDone 0x0010C984) and shown by
 * f_00485F8C(display manager 0x006EA820, flags (fw+0x3E ? 0x10 : 0) | 1): f_00485C98 turns each changed screen's buffer
 * index (manager +0x150, +0x168, +0x180; the screens changed in +0x196, moved to +0x197) and binds and swaps it
 * (0x00612DA0), then nngxWaitVSync(0x402) (0x001166E8). Battles: the list made at the step before (draws and both
 * transfers, its ring at this+0x25160) run at the step's start (0x0010C850 at 0x0052D868, lr 0x0052D86C), waited for at
 * 0x0052ED18 (a second list run at 0x0052ED48 is empty), shown by f_00485C98(manager, (x ? 1 : 0) | 0x10) at
 * 0x0052970C once the next list is made.
 * Here, at those two runs (lr 0x001F204C, 0x0052D86C), the list is run K times at once, one image per refresh of the
 * display, each with its moving matrices placed at its time by the host, waited for, its pictures shown by f_00485C98
 * (the manager's indexes and flags put back after: the game's own show later in the step shows the same buffers) and
 * handed to the host's queue. The step's last image is the game's own list. In battle the show's flags are those the
 * last battle step used (noted at 0x0052970C; none yet: the game's own run) and the screens shown those the step before
 * changed too (manager +0x197): the step's own are only known once its next list is made. nngx: its state 0x00701750.
 *
 * The field's steady step (the frame function f_001F1440's state function 0x001F3718, which calls fw's vt+0xD4,
 * f_001F31EC, or 0x001F31E8 that falls into it) is one function: the step's update and the scene made ready (camera,
 * what is seen, its order) up to the return of f_002D4468 at 0x001F35C4, nothing of which goes into a list, then the
 * scene written (both worlds' vt+0x38, fw+0xBC and fw+0xC0, and fw+0xC4's vt+0x1C, into the list f_001F2010 bound and
 * emptied, fw+0x34[cur ^ 1], a world's commands in a third list called from it), run by the game one step later.
 * Here the first part runs once (the game's own function, made to return after f_002D4468 through the next
 * function's pop {r4-r8, pc} at 0x001F3770), then for each image shown the game's own writing (the function entered
 * at 0x001F35C4) into the emptied list, which is run, waited for and shown as the replay does, the host placing each
 * matrix the game sends (by the address the game reads it from, the four writers below) where it is at the image's
 * time: the step's picture is shown in the step itself, one step sooner than the game's own course does. The next
 * step's f_001F2010 finds the list already run. Before (bench-ref/00040000000D9000.c.avant-redessin):
 * the field's finished list replayed too, its matrices paired by rank.
 */

enum {
    MLDT_G_NNGX = 0x00701750u, MLDT_RUN = 0x0010C868u, MLDT_SENTINEL = 0x0010C86Cu, MLDT_WAIT = 0x0010C984u,
    MLDT_SHOW = 0x00485C98u, MLDT_MGR = 0x006EA820u, MLDT_BIND = 0x0010AEA0u, MLDT_FLUSH = 0x006128DCu,
    MLDT_CLEAR = 0x00612720u, MLDT_STEADY = 0x001F3718u, MLDT_STEP = 0x001F31ECu, MLDT_DRAW = 0x001F35C4u,
    MLDT_POP = 0x001F3770u, MLDT_REQS = 64, MLDT_REQ_WORDS = 7
};

static uint32_t g_mldt_reenter = 0u;
static uint32_t g_mldt_battle_flags = 0u; /* the last battle show's flags | 0x100, 0 none seen */
static uint32_t g_mldt_part = 0u; /* the field's step function is to return before it writes the scene */
static uint32_t g_mldt_draw = 0u; /* the override's own draw is under way: the matrices sent are the host's to place */
static uint32_t g_mldt_world = 0u; /* where the world matrix last set was read from, 0 when from the stack */
static uint32_t g_mldt_ran = 0u;  /* the list the last step ran itself (nngx's object), 0 none */
static uint32_t g_mldt_stop = 0u; /* mldt_call_arm also stops when the code reaches it (0: only at the sentinel) */

static inline int mldt_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MLDT_SENTINEL;
    ctx->thumb = entry & 1u;
    ctx->r[15] = entry & (ctx->thumb ? ~1u : ~3u);
    for (;;) {
        if (g_mldt_stop && ctx->r[15] == g_mldt_stop && !ctx->thumb) {
            ctx->exit = 0;
            if (gone) ctx->host->svc(ctx, 0xFEu);
            return 1;
        }
        ctx->exit = 0;
        recomp_call(ctx);
        if (ctx->exit == EXIT_BUDGET) {
            ctx->exit = 0;
            ctx->host->svc(ctx, 0xFFu);
            if (ctx->exit) return 0;
            gone = 1;
            continue;
        }
        if (ctx->r[15] == MLDT_SENTINEL && !ctx->thumb) {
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
static inline int mldt_call_arm(Context *ctx, uint32_t entry) { return mldt_call_arm_inner(ctx, entry); }

/* The list's requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
 * the top screen's first transfer, the right eye's (its second, to another picture), the bottom screen's (320 wide
 * out). Left out as in Mario Tennis Open: the bottom screen's after the top screen's last transfer at every image
 * but the step's last (60 pictures a second at most there, the host shows the last bottom picture made), the
 * right eye's at every image while the 3D slider is at 0. Nothing is left out when the list is not laid out so. */
typedef struct { uint32_t bot_from, bot_to, right_from, right_to; } MldtCut;

static MldtCut mldt_cut(Context *ctx, const uint32_t *reqs, uint32_t count) {
    MldtCut cut = {0u, 0u, 0u, 0u};
    int32_t top[2] = {-1, -1};
    uint32_t tops = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t *r = reqs + i * MLDT_REQ_WORDS;
        if ((r[0] & 0xFFu) != 3u) continue;
        if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
            if (tops) cut.bot_from = (uint32_t)top[tops > 1u] + 1u, cut.bot_to = i + 1u;
            if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && reqs[top[0] * MLDT_REQ_WORDS + 2] != reqs[top[1] * MLDT_REQ_WORDS + 2] &&
                reqs[top[0] * MLDT_REQ_WORDS + 4] == reqs[top[1] * MLDT_REQ_WORDS + 4])
                cut.right_from = (uint32_t)top[0] + 1u, cut.right_to = (uint32_t)top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = (int32_t)i;
    }
    if (ctrn_bottom_every()) cut.bot_from = cut.bot_to = 0u;
    return cut;
}

static inline int mldt_call(Context *ctx, uint32_t entry, uint32_t a0) {
    ctx->r[0] = a0;
    return mldt_call_arm(ctx, entry);
}

/* the field's steady step is the frame's state function */
static inline int mldt_steady(Context *ctx, uint32_t fw) {
    const uint32_t step = mem_read32(ctx, mem_read32(ctx, fw) + 0xD4u);
    return mem_read32(ctx, fw + 0x44u) == MLDT_STEADY && (step == MLDT_STEP || step == MLDT_STEP - 4u);
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x0010C868) {
    const uint32_t saved_lr = ctx->r[14];
    const int field = saved_lr == 0x001F204Cu, battle = saved_lr == 0x0052D86Cu && g_mldt_battle_flags;
    if (g_mldt_reenter || !(field || battle)) {
        CALL(RECOMP_ORIGINAL(0x0010C868));
        return;
    }
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];
    /* field: f_001F2010's this (r4) says the flags; battle: those of the last battle step's show */
    const uint32_t flags = field ? (mem_read8(ctx, ctx->r[4] + 0x3Eu) ? 0x10u : 0u) | 1u : g_mldt_battle_flags & 0xFFu;

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0010C868u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t cur_cl = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    const uint32_t ran = g_mldt_ran;
    g_mldt_ran = 0u;
    if (enabled && ran && ran == cur_cl) RETURN_TO(saved_lr); /* the step before ran and showed it, image by image */
    if (field && enabled) {
        if (mldt_steady(ctx, ctx->r[4])) { /* this step draws its own images: the game's plain run */
            ctx->r[14] = saved_lr;
            CALL(RECOMP_ORIGINAL(0x0010C868));
            return;
        }
    }
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    if (!enabled || !cur_cl || !req_arr || mem_read8(ctx, MLDT_G_NNGX + 0x11u) || saved_20 > MLDT_REQS ||
        saved_24 || saved_28 || !saved_20) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0010C868));
        return;
    }

    uint32_t reqs[MLDT_REQS * MLDT_REQ_WORDS];
    for (uint32_t i = 0; i < saved_20 * MLDT_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
    const MldtCut cut = mldt_cut(ctx, reqs, saved_20);
    const uint32_t bot_from = cut.bot_from, bot_to = cut.bot_to, right_from = cut.right_from, right_to = cut.right_to;

    const uint32_t saved_30 = mem_read32(ctx, cur_cl + 0x30u);
    const uint32_t saved_34 = mem_read32(ctx, cur_cl + 0x34u);
    const uint8_t saved_18 = mem_read8(ctx, MLDT_G_NNGX + 0x18u);
    uint32_t mgr[0x58u / 4u]; /* the manager's screens (+0x14C..+0x1A4: buffers, indexes, flags), put back after */
    for (uint32_t w = 0; w < 0x58u / 4u; ++w) mgr[w] = mem_read32(ctx, MLDT_MGR + 0x14Cu + w * 4u);
    uint32_t bound[4]; /* nngx's active display and its bound display buffers, put back after */
    for (uint32_t w = 0; w < 4u; ++w) bound[w] = mem_read32(ctx, MLDT_G_NNGX + 0x124u + w * 4u);

    if (bot_to || ctrn_bottom_every()) { /* the bottom drawn at every image too: the last made, this image's */
        ctx->r[12] = 75u;
        SVC(0x0010C868u, 0xF0u);
    }

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x0010C868u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0010C868u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        uint32_t n = 0u; /* the list without the requests run for nothing */
        for (uint32_t i = 0; i < saved_20; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= bot_from && i < bot_to && (reqs[i * MLDT_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < MLDT_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MLDT_REQ_WORDS + w) * 4u, reqs[i * MLDT_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cur_cl + 0x20u, n);
        mem_write32(ctx, cur_cl + 0x24u, saved_24);
        mem_write32(ctx, cur_cl + 0x28u, saved_28);
        mem_write32(ctx, cur_cl + 0x30u, saved_30);
        mem_write32(ctx, cur_cl + 0x34u, saved_34);
        mem_write8(ctx, MLDT_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MLDT_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MLDT_G_NNGX + 0x12u, 0u);

        g_mldt_reenter = 1u;
        int ok = mldt_call_arm(ctx, MLDT_RUN);        /* nngxRunCmdlist */
        if (ok) ok = mldt_call_arm(ctx, MLDT_WAIT);   /* nngxWaitCmdlistDone */
        g_mldt_reenter = 0u;

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x0010C868u, 0xF0u);
        if (!ok) return;

        /* the pictures made shown (f_00485C98, without the wait for the refresh f_00485F8C adds), the manager's
         * indexes and nngx's bindings put back (the game's own f_00485F8C after the step shows the same buffers) */
        if (battle) /* the step's screens not drawn yet: those the last step changed */
            mem_write8(ctx, MLDT_MGR + 0x196u, mem_read8(ctx, MLDT_MGR + 0x196u) | mem_read8(ctx, MLDT_MGR + 0x197u));
        ctx->r[0] = MLDT_MGR;
        ctx->r[1] = flags;
        if (!mldt_call_arm(ctx, MLDT_SHOW)) return;
        for (uint32_t w = 0; w < 0x58u / 4u; ++w) mem_write32(ctx, MLDT_MGR + 0x14Cu + w * 4u, mgr[w]);
        for (uint32_t w = 0; w < 4u; ++w) mem_write32(ctx, MLDT_G_NNGX + 0x124u + w * 4u, bound[w]);

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x0010C868u, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x0010C868u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    /* the list left as the last image ran it (done: the game's wait right after returns at once) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}

/* f_00485C98(manager, flags): a battle step's show (at 0x0052970C) noted, its flags for the next steps' replays */
RECOMP_OVERRIDE(0x00485C98) {
    if (ctx->r[14] == 0x00529710u) g_mldt_battle_flags = (ctx->r[1] & 0xFFu) | 0x100u;
    CALL(RECOMP_ORIGINAL(0x00485C98));
}

/* One image of the field: the list bound (just drawn and closed) run without the requests an image between two steps
 * has no use for, waited for and its pictures shown by f_00485C98, the manager's indexes and nngx's bindings put back
 * (the game's own f_00485F8C after the step shows the same buffers), as the replay above does. */
static int mldt_image_shown(Context *ctx, uint32_t flags, uint32_t is_last, uint8_t byte_18) {
    const uint32_t cl = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    const uint32_t count = cl ? mem_read32(ctx, cl + 0x20u) : 0u, req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;
    if (count && count <= MLDT_REQS && req_arr) {
        uint32_t reqs[MLDT_REQS * MLDT_REQ_WORDS], n = 0u;
        for (uint32_t i = 0; i < count * MLDT_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        const MldtCut cut = mldt_cut(ctx, reqs, count);
        for (uint32_t i = 0; i < count; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture */
            if (!is_last && i >= cut.bot_from && i < cut.bot_to && (reqs[i * MLDT_REQ_WORDS] & 0xFFu) != 2u) continue;
            if (i >= cut.right_from && i < cut.right_to) continue;
            for (uint32_t w = 0; w < MLDT_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * MLDT_REQ_WORDS + w) * 4u, reqs[i * MLDT_REQ_WORDS + w]);
            ++n;
        }
        mem_write32(ctx, cl + 0x20u, n);
    }
    uint32_t mgr[0x58u / 4u], bound[4];
    for (uint32_t w = 0; w < 0x58u / 4u; ++w) mgr[w] = mem_read32(ctx, MLDT_MGR + 0x14Cu + w * 4u);
    for (uint32_t w = 0; w < 4u; ++w) bound[w] = mem_read32(ctx, MLDT_G_NNGX + 0x124u + w * 4u);
    mem_write8(ctx, MLDT_G_NNGX + 0x18u, byte_18);
    mem_write8(ctx, MLDT_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, MLDT_G_NNGX + 0x12u, 0u);
    g_mldt_reenter = 1u;
    int ok = mldt_call_arm(ctx, MLDT_RUN);
    if (ok) ok = mldt_call_arm(ctx, MLDT_WAIT);
    g_mldt_reenter = 0u;
    if (!ok) return 0;
    ctx->r[1] = flags;
    if (!mldt_call(ctx, MLDT_SHOW, MLDT_MGR)) return 0;
    for (uint32_t w = 0; w < 0x58u / 4u; ++w) mem_write32(ctx, MLDT_MGR + 0x14Cu + w * 4u, mgr[w]);
    for (uint32_t w = 0; w < 4u; ++w) mem_write32(ctx, MLDT_G_NNGX + 0x124u + w * 4u, bound[w]);
    return 1;
}

/* The fades: a black quad (4 vertices, a colour of four bytes each) whose alpha the step's update writes once a step
 * into its vertex array (0x17461860 in the intro's scenes, -0x11 a step): each image of the step had the step's.
 * The byte fields (colours) of the small arrays drawn (8 vertices at most, not indexed) are placed here at the
 * image's time, from the step before's last image's, and put back once the image has run. */
enum { MLDT_QUADS = 32, MLDT_QUAD_BYTES = 128 };
typedef struct { uint32_t va, n; uint8_t b[MLDT_QUAD_BYTES], ub[MLDT_QUAD_BYTES]; } MldtQuad;
static MldtQuad g_mldt_quad_prev[MLDT_QUADS], g_mldt_quad_cur[MLDT_QUADS], g_mldt_quad_kept[MLDT_QUADS];
static uint32_t g_mldt_quad_prev_n = 0u, g_mldt_quad_kept_n = 0u;

static void mldt_quads(Context *ctx, uint32_t alpha_bits, uint32_t is_last) {
    const uint32_t cl = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    const uint32_t count = cl ? mem_read32(ctx, cl + 0x20u) : 0u, req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;
    uint32_t cur_n = 0u;
    g_mldt_quad_kept_n = 0u;
    for (uint32_t q = 0; q < count && q < MLDT_REQS && req_arr; ++q) {
        if ((mem_read32(ctx, req_arr + q * MLDT_REQ_WORDS * 4u) & 0xFFu) != 1u) continue; /* a list run */
        uint32_t base = mem_read32(ctx, req_arr + (q * MLDT_REQ_WORDS + 1u) * 4u);
        uint32_t words = (mem_read32(ctx, req_arr + (q * MLDT_REQ_WORDS + 2u) * 4u) & ~3u) / 4u;
        for (uint32_t hop = 0; hop < 4u && base; ++hop) { /* the list, then the one it jumps to (a world's commands) */
            uint32_t vr[0x30] = {0}, jsz = 0u, jad = 0u, next = 0u, next_words = 0u;
            for (uint32_t i = 0; i + 2u <= words;) {
                const uint32_t first = mem_read32(ctx, base + i * 4u), hdr = mem_read32(ctx, base + (i + 1u) * 4u);
                const uint32_t reg = hdr & 0x3FFu, extra = (hdr >> 20) & 0xFFu;
                if (i + 2u + extra > words) break;
                for (uint32_t e = 0; e <= extra; ++e) {
                    const uint32_t r = (hdr >> 31) ? reg + e : reg, v = e ? mem_read32(ctx, base + (i + 1u + e) * 4u) : first;
                    if (r >= 0x200u && r < 0x230u) vr[r - 0x200u] = v;
                    else if (r == 0x238u || r == 0x239u) jsz = v;
                    else if (r == 0x23Au || r == 0x23Bu) jad = v;
                    else if ((r == 0x23Cu || r == 0x23Du) && jad && jsz && jsz < 0x10000u)
                        next = (jad << 3) - 0x0C000000u, next_words = jsz * 2u; /* FCRAM: the linear heap */
                    if (r != 0x22Eu || vr[0x28] > 8u) continue; /* a draw of 8 vertices at most, not indexed */
                    const uint64_t formats = vr[0x01] | (uint64_t)vr[0x02] << 32;
                    for (uint32_t l = 0; l < 12u; ++l) {
                        const uint32_t lo = vr[0x04u + l * 3u], hi = vr[0x05u + l * 3u], ncomp = hi >> 28, stride = (hi >> 16) & 0xFFu;
                        const uint32_t pa = ((vr[0x00] & 0x0FFFFFFFu) << 3) + (vr[0x03u + l * 3u] & 0x0FFFFFFFu) + vr[0x2Au] * stride;
                        const uint32_t nbytes = vr[0x28] * stride;
                        if (!ncomp || !stride || !nbytes || nbytes > MLDT_QUAD_BYTES || pa < 0x20000000u || pa >= 0x28000000u) continue;
                        const uint32_t va = pa - 0x0C000000u;
                        uint32_t k = 0;
                        while (k < cur_n && g_mldt_quad_cur[k].va != va) ++k;
                        if (k < cur_n || cur_n == MLDT_QUADS) continue; /* drawn twice: once */
                        MldtQuad *c = &g_mldt_quad_cur[cur_n++];
                        c->va = va, c->n = nbytes;
                        memset(c->ub, 0, sizeof c->ub);
                        const uint64_t comps = lo | (uint64_t)(hi & 0xFFFFu) << 32;
                        uint32_t at = 0u;
                        for (uint32_t slot = 0; slot < ncomp && slot < 12u; ++slot) { /* which bytes are unsigned bytes */
                            const uint32_t id = (comps >> (slot * 4u)) & 0xFu;
                            if (id >= 12u) { at = (at + 3u) / 4u * 4u + (id - 11u) * 4u; continue; }
                            const uint32_t nib = (formats >> (id * 4u)) & 0xFu, type = nib & 3u, nc = (nib >> 2) + 1u;
                            const uint32_t csize = type <= 1u ? 1u : type == 2u ? 2u : 4u;
                            at = (at + csize - 1u) / csize * csize;
                            for (uint32_t vtx = 0; type == 1u && vtx < vr[0x28]; ++vtx)
                                for (uint32_t b = 0; b < nc && vtx * stride + at + b < nbytes; ++b) c->ub[vtx * stride + at + b] = 1u;
                            at += csize * nc;
                        }
                        for (uint32_t b = 0; b < nbytes; ++b) c->b[b] = mem_read8(ctx, va + b);
                    }
                }
                i += 2u + extra;
                i += i & 1u;
            }
            base = next, words = next_words;
        }
    }
    if (is_last) { /* the step's own, kept for the next step's images */
        memcpy(g_mldt_quad_prev, g_mldt_quad_cur, sizeof(MldtQuad) * cur_n);
        g_mldt_quad_prev_n = cur_n;
        return;
    }
    float alpha;
    memcpy(&alpha, &alpha_bits, 4);
    for (uint32_t k = 0; k < cur_n; ++k) {
        const MldtQuad *c = &g_mldt_quad_cur[k];
        const MldtQuad *p = 0;
        for (uint32_t j = 0; j < g_mldt_quad_prev_n && !p; ++j)
            if (g_mldt_quad_prev[j].va == c->va && g_mldt_quad_prev[j].n == c->n) p = &g_mldt_quad_prev[j];
        if (!p || !memcmp(p->b, c->b, c->n) || memcmp(p->ub, c->ub, c->n)) continue;
        g_mldt_quad_kept[g_mldt_quad_kept_n++] = *c; /* put back after the image */
        for (uint32_t b = 0; b < c->n; ++b)
            if (c->ub[b] && p->b[b] != c->b[b])
                mem_write8(ctx, c->va + b, (uint8_t)(p->b[b] + ((int)c->b[b] - (int)p->b[b]) * alpha + 0.5f));
    }
}

static void mldt_quads_back(Context *ctx) {
    for (uint32_t k = 0; k < g_mldt_quad_kept_n; ++k)
        for (uint32_t b = 0; b < g_mldt_quad_kept[k].n; ++b) mem_write8(ctx, g_mldt_quad_kept[k].va + b, g_mldt_quad_kept[k].b[b]);
    g_mldt_quad_kept_n = 0u;
}

/* The field's steady step, f_001F31EC(fw): see the top of the file. */
static void mldt_step(Context *ctx) {
    const uint32_t fw = ctx->r[0], saved_lr = ctx->r[14], saved_sp = ctx->r[13];
    if (g_mldt_part) { /* the update asked for below */
        CALL(RECOMP_ORIGINAL(0x001F31EC));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x001F31ECu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    const uint32_t cur = mem_read8(ctx, fw + 0x3Cu);
    /* the mode off, or the frame not on its two lists (fw+0x3E), or its first one (fw+0x3D): the game's own step */
    if (!enabled || !mem_read8(ctx, fw + 0x3Eu) || mem_read8(ctx, fw + 0x3Du) || cur > 1u) {
        ctx->r[0] = fw;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x001F31EC));
        return;
    }
    uint32_t keep[8]; /* r4-r11 of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    const uint32_t list = mem_read32(ctx, fw + 0x34u + ((cur ^ 1u) << 2)); /* the one drawn into */
    /* f_00485C98's flags: the frame's own are 0x11, whose 0x10 shows the picture of the list drawn one step before
     * (each screen's other buffer); without it, the buffers the list just run drew into */
    const uint32_t flags = 0x01u;

    ctx->r[0] = 1u;
    ctx->r[12] = 72u; /* the game's step, from here */
    SVC(0x001F31ECu, 0xF0u);
    g_mldt_part = 1u;
    int ok = mldt_call(ctx, MLDT_STEP, fw); /* comes back through this override, then returns from 0x001F35C4 */
    g_mldt_part = 0u;
    if (!ok) return;
    ctx->r[0] = 0u, ctx->r[1] = 0u, ctx->r[2] = 0u;
    ctx->r[12] = 72u; /* to here (nothing of it goes into a list) */
    SVC(0x001F31ECu, 0xF0u);

    /* the list the game ran at the step's start (a step that was not this override's): waited for, as the frame does
     * later (f_0010C8E0) */
    if (!mldt_call(ctx, MLDT_BIND, mem_read32(ctx, fw + 0x34u + (cur << 2)))) return;
    if (!mldt_call_arm(ctx, MLDT_WAIT)) return;
    if (!mldt_call(ctx, MLDT_BIND, list)) return;
    const uint8_t byte_18 = mem_read8(ctx, MLDT_G_NNGX + 0x18u);

    ctx->r[0] = 2u; /* 2: one image per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x001F31ECu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
    SVC(0x001F31ECu, 0xF0u);

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x001F31ECu, 0xF0u);
        const uint32_t is_last = ctx->r[1], alpha_bits = ctx->r[0];

        ok = 1;
        if (sub) ok = mldt_call(ctx, MLDT_BIND, list) && mldt_call_arm(ctx, MLDT_CLEAR); /* f_001F2010 emptied the first */
        if (ok) { /* the scene written: the function's frame as its push {r4-r8, lr} leaves it, r4 = fw */
            ctx->r[13] = saved_sp - 24u;
            for (uint32_t w = 0; w < 5u; ++w) mem_write32(ctx, ctx->r[13] + w * 4u, keep[w]);
            mem_write32(ctx, ctx->r[13] + 20u, MLDT_SENTINEL);
            ctx->r[4] = fw;
            g_mldt_draw = 1u;
            ok = mldt_call_arm(ctx, MLDT_DRAW);
            g_mldt_draw = 0u;
        }
        if (ok) ok = mldt_call(ctx, MLDT_BIND, list) && mldt_call_arm(ctx, MLDT_FLUSH);
        if (ok) mldt_quads(ctx, alpha_bits, is_last);
        if (ok) ok = mldt_image_shown(ctx, flags, is_last, byte_18);
        mldt_quads_back(ctx);
        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x001F31ECu, 0xF0u);
        if (!ok) return;

        ctx->r[0] = 5u; /* 5: the image just shown, into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x001F31ECu, 0xF0u);

        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x001F31ECu, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    g_mldt_ran = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu); /* the next step's f_001F2010 is not to run it again */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = saved_sp;
    RETURN_TO(saved_lr);
}

RECOMP_OVERRIDE(0x001F31EC) { mldt_step(ctx); }
RECOMP_OVERRIDE(0x001F31E8) { mldt_step(ctx); }

/* the last call of f_001F31EC before it writes the scene: for the override's own run, it returns to a
 * pop {r4-r8, pc} (f_001F31EC's frame is those six words), so the function ends there */
RECOMP_OVERRIDE(0x002D4468) {
    if (g_mldt_part && ctx->r[14] == MLDT_DRAW) ctx->r[14] = MLDT_POP;
    CALL(RECOMP_ORIGINAL(0x002D4468));
}

/* A 3x4 matrix written into a list after its index (r0 = the place, r1 = the matrix, r2 = the header word; the game
 * has the function twice): while the override draws, the host writes it where the matrix read from that address is
 * at the image's time. (Sent from a copy on the stack, and so left as they are: the textures' at 0x004CA0B8.) */
RECOMP_OVERRIDE(0x0014285C) {
    if (g_mldt_draw) {
        ctx->r[12] = 71u;
        SVC(0x0014285Cu, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0014285C));
}

/* The same without a header: the bones of a skinned model after its first (0x004A91F4), each read from the model's
 * own array (native 27, which moves r1 past the matrix as the function does) */
RECOMP_OVERRIDE(0x00142824) {
    if (g_mldt_draw) {
        ctx->r[12] = 27u;
        SVC(0x00142824u, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00142824));
}

/* The graphics state's world matrix (state+0x13748) is sent from that one place for every object (at 0x00111748,
 * when it changed): it is followed by the name of where f_004A230C below read it from (native 77). Those places are
 * the entries of a draw list (0x8C bytes each, set at 0x0032F4C8), and the game gives an entry another object's path
 * now and then (the castle's confetti: every 7 steps each entry takes over another's place and keeps its own
 * colour): a place more than 32 units from the entry's last one is a jump, not a move, and the entry's name changes
 * with it (its low bit), so nothing is drawn between the two places. */
/* In battle the draw list's entries change objects from one step to the next (most of them, every other step or
 * so): there each world matrix takes the name of the step before's nearest one (32 units at most), its own entry's
 * first, each name once a step, else a new name. */
static uint32_t g_mldt_battle; /* the battle course is drawing */
enum { MLDT_BW = 128 };
static struct { uint32_t from, name; float at[3]; } g_mldt_bw[2][MLDT_BW];
static uint32_t g_mldt_bw_n[2], g_mldt_bw_cur, g_mldt_bw_next;

static void mldt_battle_names_step(void) {
    g_mldt_bw_cur ^= 1u;
    g_mldt_bw_n[g_mldt_bw_cur] = 0u;
}

static uint32_t mldt_battle_name(uint32_t from, const float at[3]) {
    const uint32_t c = g_mldt_bw_cur, p = c ^ 1u;
    for (uint32_t i = 0; i < g_mldt_bw_n[c]; ++i) /* sent again at another image of the step */
        if (g_mldt_bw[c][i].from == from && !memcmp(g_mldt_bw[c][i].at, at, sizeof(float) * 3u)) return g_mldt_bw[c][i].name;
    uint32_t best = 0u;
    float best_d = 32.f;
    for (uint32_t i = 0; i < g_mldt_bw_n[p]; ++i) {
        float d = 0.f;
        for (uint32_t k = 0; k < 3u; ++k) {
            const float e = at[k] - g_mldt_bw[p][i].at[k];
            d = e > d ? e : -e > d ? -e : d;
        }
        if (!(d < 32.f)) continue;
        uint32_t taken = 0u;
        for (uint32_t j = 0; j < g_mldt_bw_n[c] && !taken; ++j) taken = g_mldt_bw[c][j].name == g_mldt_bw[p][i].name;
        if (taken) continue;
        if (g_mldt_bw[p][i].from == from) { best = g_mldt_bw[p][i].name; break; }
        if (d < best_d) best_d = d, best = g_mldt_bw[p][i].name;
    }
    if (!best) best = 0xF0000003u + 4u * (g_mldt_bw_next++ & 0x3FFFFFFu);
    if (g_mldt_bw_n[c] < MLDT_BW) { /* shortcut: 128 objects a step at most, then the rest are not followed */
        uint32_t n = g_mldt_bw_n[c]++;
        g_mldt_bw[c][n].from = from, g_mldt_bw[c][n].name = best;
        memcpy(g_mldt_bw[c][n].at, at, sizeof(float) * 3u);
    }
    return best;
}

static uint32_t mldt_world_name(Context *ctx, uint32_t src) {
    enum { NAMES = 512 };
    static struct { uint32_t from; float at[3]; } seen[NAMES];
    const uint32_t from = g_mldt_world & ~1u;
    if (!from) return 0u;
    float at[3];
    for (uint32_t i = 0; i < 3u; ++i) {
        const uint32_t bits = mem_read32(ctx, src + 12u + 16u * i);
        memcpy(&at[i], &bits, 4);
    }
    if (g_mldt_battle) return mldt_battle_name(from, at);
    uint32_t i = (from >> 2) % NAMES, tries = 0u;
    while (seen[i].from && (seen[i].from & ~1u) != from && ++tries < 16u) i = (i + 1u) % NAMES;
    if ((seen[i].from & ~1u) != from) seen[i].from = from; /* a new one (or the 16 places after its own all taken) */
    else
        for (uint32_t k = 0; k < 3u; ++k) {
            const float d = at[k] - seen[i].at[k];
            if (!(d < 32.f && d > -32.f)) {
                seen[i].from ^= 1u;
                break;
            }
        }
    memcpy(seen[i].at, at, sizeof at);
    return seen[i].from | 2u; /* never 0 */
}

/* In battle the shadows (and the menu's icons) are sent one after the other from one object's matrix (f_00136978's
 * this+0x20, set at 0x0014AB30 for each): each is named by that place and its rank among the sends from there in the
 * image, the same at every image since the scene is written again whole. */
enum { MLDT_STATE_SENT = 0x00136AD0u };
static struct { uint32_t src, n; } g_mldt_rank[16];
static uint32_t g_mldt_ranks = 0u;
static uint32_t mldt_rank_name(uint32_t src) {
    uint32_t i = 0;
    while (i < g_mldt_ranks && g_mldt_rank[i].src != src) ++i;
    if (i == g_mldt_ranks) {
        if (i == 16u) return 0u; /* shortcut: 16 places a scene at most, then sent as it is; more if a battle shows more */
        g_mldt_rank[i].src = src, g_mldt_rank[i].n = 0u, ++g_mldt_ranks;
    }
    return (src ^ (++g_mldt_rank[i].n << 24)) | 1u;
}

RECOMP_OVERRIDE(0x001273B4) {
    if (g_mldt_draw) {
        const uint32_t world = ctx->r[14] == 0x0011174Cu;
        const uint32_t ranked = g_mldt_battle && ctx->r[14] == MLDT_STATE_SENT;
        const uint32_t name = world ? mldt_world_name(ctx, ctx->r[1]) : ranked ? mldt_rank_name(ctx->r[1]) : 0u;
        if (!world || name) { /* a world matrix set from the stack goes as it is */
            ctx->r[3] = name;
            ctx->r[12] = name ? 77u : 71u;
            SVC(0x001273B4u, 0xF0u);
            if (ctx->r[12]) RETURN_TO(ctx->r[14]);
        }
    }
    CALL(RECOMP_ORIGINAL(0x001273B4));
}

/* f_004A230C(state, matrix): the world matrix set */
RECOMP_OVERRIDE(0x004A230C) {
    const uint32_t src = ctx->r[1], sp = ctx->r[13];
    g_mldt_world = src >= sp && src - sp < 0x20000u ? 0u : src;
    CALL(RECOMP_ORIGINAL(0x004A230C));
}

/* the same for a 4x4 matrix (the projections) */
RECOMP_OVERRIDE(0x001428E0) {
    if (g_mldt_draw) {
        ctx->r[12] = 22u;
        SVC(0x001428E0u, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x001428E0));
}

RECOMP_OVERRIDE(0x001273F0) {
    if (g_mldt_draw) {
        ctx->r[12] = 22u;
        SVC(0x001273F0u, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x001273F0));
}

/* Battles. The battle step f_0052D750(this): the list made at the step before run at its start (0x0052D868), the
 * list this+0x25164[this+0x25161] bound and emptied and the third list's struct this+0x2516C + 0x8C * that index begun
 * (f_002A875C), then the step's update, nothing of which goes into a list, up to the call of f_002E843C at 0x0052EC7C;
 * from 0x0052EC80 the scene written (f_0052F250, f_0052F7D0, f_0052EFC8 between two markers each, f_00221CE0), then
 * from 0x0052ED10 the list run at the start waited for, a second list run empty, and the show handed to the display
 * thread (f_0053024C, the show itself at 0x0052970C with the flags (x ? 1 : 0) | 0x10: the picture of the step before).
 * Here, once the update is done (f_002E843C called from 0x0052EC7C), each image of the step writes the scene (the
 * function entered at 0x0052EC80, the frame and registers as they are there, made to stop when f_00221CE0 returns to
 * 0x0052ED10), runs, waits for and shows it as on the field; the step goes on at 0x0052ED10 and the next step's run
 * finds its list already run. The step whose this+0x25000's +0x63 (its other course, at 0x0052D840) is set, and those
 * before the display thread's first show (no flags known), stay the game's own. */
enum { MLDT_BATTLE_DRAW = 0x0052EC80u, MLDT_BATTLE_DRAWN = 0x0052ED10u, MLDT_BATTLE_BEGIN3 = 0x002A875Cu };
 /* a battle image is being written: f_00221CE0's return ends it */

RECOMP_OVERRIDE(0x0052D750) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r12 = ctx->r[12];
    ctx->r[12] = 50u; /* engine mode on? */
    SVC(0x0052D750u, 0xF0u);
    if (ctx->r[12] && ctx->r[0] && g_mldt_battle_flags) {
        ctx->r[0] = 1u;
        ctx->r[12] = 72u; /* the step's update, from here */
        SVC(0x0052D750u, 0xF0u);
    }
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3, ctx->r[12] = r12; /* the natives return in r0-r3 */
    CALL(RECOMP_ORIGINAL(0x0052D750));
}

RECOMP_OVERRIDE(0x00221CE0) {
    if (g_mldt_battle && ctx->r[14] == MLDT_BATTLE_DRAWN) {
        CALL(RECOMP_ORIGINAL(0x00221CE0));
        ctx->exit = EXIT_UNWIND; /* back to mldt_call_arm, which stops there */
        ctx->r[15] = MLDT_BATTLE_DRAWN;
        return;
    }
    CALL(RECOMP_ORIGINAL(0x00221CE0));
}

RECOMP_OVERRIDE(0x002E843C) {
    const uint32_t saved_lr = ctx->r[14];
    if (saved_lr != MLDT_BATTLE_DRAW || g_mldt_battle || !g_mldt_battle_flags) {
        CALL(RECOMP_ORIGINAL(0x002E843C));
        return;
    }
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], a12 = ctx->r[12];
    ctx->r[12] = 50u;
    SVC(0x002E843Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[12] = a12; /* the natives return in r0-r3 */
    const uint32_t self = ctx->r[6], sp = ctx->r[13];
    if (!enabled || mem_read8(ctx, mem_read32(ctx, sp + 0x15Cu) + 0x63u)) {
        CALL(RECOMP_ORIGINAL(0x002E843C));
        return;
    }
    CALL(RECOMP_ORIGINAL(0x002E843C)); /* the last of the update */
    uint32_t keep[9]; /* r4-r11 and sp at 0x0052EC80 */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = sp;
    const uint32_t idx = mem_read8(ctx, self + 0x25161u);
    const uint32_t list = mem_read32(ctx, self + 0x25164u + idx * 4u), third = self + 0x2516Cu + idx * 0x8Cu;
    const uint32_t flags = g_mldt_battle_flags & 0x0Fu; /* the buffers just drawn, not the step before's (0x10) */

    ctx->r[0] = 0u, ctx->r[1] = 0u, ctx->r[2] = 0u;
    ctx->r[12] = 72u; /* the update is done (nothing of it in a list) */
    SVC(0x002E843Cu, 0xF0u);
    if (!mldt_call_arm(ctx, MLDT_WAIT)) return; /* the list run at the step's start */
    if (!mldt_call(ctx, MLDT_BIND, list)) return;
    const uint8_t byte_18 = mem_read8(ctx, MLDT_G_NNGX + 0x18u);

    ctx->r[0] = 2u; /* one image per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u;
    SVC(0x002E843Cu, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
    SVC(0x002E843Cu, 0xF0u);

    mldt_battle_names_step();
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x002E843Cu, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        int ok = 1; /* the list and the third one emptied again, as at the step's start */
        if (sub) ok = mldt_call(ctx, MLDT_BIND, list) && mldt_call_arm(ctx, MLDT_CLEAR) && mldt_call(ctx, MLDT_BATTLE_BEGIN3, third);
        if (ok) {
            for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
            ctx->r[13] = sp;
            g_mldt_draw = 1u, g_mldt_battle = 1u, g_mldt_stop = MLDT_BATTLE_DRAWN, g_mldt_ranks = 0u;
            ok = mldt_call_arm(ctx, MLDT_BATTLE_DRAW);
            g_mldt_draw = 0u, g_mldt_battle = 0u, g_mldt_stop = 0u;
        }
        if (ok) ok = mldt_call(ctx, MLDT_BIND, list) && mldt_call_arm(ctx, MLDT_FLUSH) && mldt_image_shown(ctx, flags, is_last, byte_18);
        ctx->r[12] = 53u;
        SVC(0x002E843Cu, 0xF0u);
        if (!ok) return;

        ctx->r[0] = 5u; /* the image just shown, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x002E843Cu, 0xF0u);
        if (!is_last) {
            ctx->r[12] = 63u;
            SVC(0x002E843Cu, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    g_mldt_ran = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = sp;
    RETURN_TO(MLDT_BATTLE_DRAWN); /* the step goes on after the scene's writing */
}

/* The field's fade-out state function f_001EEC64(fw) (what runs at the end of a scene, before the next one loads): fw+0x154 counts
 * the fade, then the two worlds (fw+0xBC, fw+0xC0) are written, each by its vt+0x38 if its vt+0x3C says so, into the list
 * f_001F2010 bound and emptied (the writers 0x005AC3BC, 0x005AA760; no camera, no fw+0xC4 part as the steady step has).
 * Then, if the fade is over (fw+0x154 < 0 and fw+0x14C == 0), the scene is changed. Here the function runs as the game
 * has it, and at the first writer call of a step that is not the last one the images of the step are drawn there instead
 * (each: the list emptied, both worlds written again, run, waited for and shown as the steady step's), the writers called
 * after that doing nothing. The last step of the fade (the scene change follows) keeps the game's own writing and run. */
enum { MLDT_FADE = 0x001EEC64u, MLDT_WRITE_A = 0x005AC3BCu, MLDT_WRITE_B = 0x005AA760u };
static uint32_t g_mldt_fade = 0u;      /* fw of the fade step under way, 0 none */
static uint32_t g_mldt_fade_done = 0u; /* the images of this step are drawn: the writers do nothing */
static uint32_t g_mldt_fade_open = 0u; /* the host's calc bracket is open (the update part) */
static uint32_t g_mldt_multi = 0u;     /* the images are being drawn: the writers are the game's */

static void mldt_fade_images(Context *ctx, uint32_t fw, int *res) {
    *res = 0;
    const uint32_t cur = mem_read8(ctx, fw + 0x3Cu);
    const uint32_t list = mem_read32(ctx, fw + 0x34u + ((cur ^ 1u) << 2));
    ctx->r[0] = 0u, ctx->r[1] = 0u, ctx->r[2] = 0u;
    ctx->r[12] = 72u; /* the update is done (nothing of it in a list) */
    SVC(0x001EEC64u, 0xF0u);
    g_mldt_fade_open = 0u;
    /* the list the game ran at the step's start (a step that was not this override's): waited for */
    if (!mldt_call(ctx, MLDT_BIND, mem_read32(ctx, fw + 0x34u + (cur << 2)))) return;
    if (!mldt_call_arm(ctx, MLDT_WAIT)) return;
    if (!mldt_call(ctx, MLDT_BIND, list)) return;
    const uint8_t byte_18 = mem_read8(ctx, MLDT_G_NNGX + 0x18u);
    ctx->r[0] = 2u;
    ctx->r[12] = 51u;
    SVC(0x001EEC64u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    ctx->r[12] = 75u;
    SVC(0x001EEC64u, 0xF0u);
    g_mldt_multi = 1u;
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x001EEC64u, 0xF0u);
        const uint32_t is_last = ctx->r[1];
        int ok = 1;
        if (sub) ok = mldt_call(ctx, MLDT_BIND, list) && mldt_call_arm(ctx, MLDT_CLEAR);
        g_mldt_draw = 1u;
        for (uint32_t k = 0; ok && k < 2u; ++k) {
            const uint32_t w = mem_read32(ctx, fw + 0xBCu + 4u * k), vt = mem_read32(ctx, w);
            if (!mldt_call(ctx, mem_read32(ctx, vt + 0x3Cu), w)) ok = 0;
            else if (ctx->r[0]) ok = mldt_call(ctx, mem_read32(ctx, vt + 0x38u), w);
        }
        g_mldt_draw = 0u;
        if (ok) ok = mldt_call(ctx, MLDT_BIND, list) && mldt_call_arm(ctx, MLDT_FLUSH) && mldt_image_shown(ctx, 0x01u, is_last, byte_18);
        ctx->r[12] = 53u;
        SVC(0x001EEC64u, 0xF0u);
        if (!ok) {
            g_mldt_multi = 0u;
            return;
        }
        ctx->r[0] = 5u;
        ctx->r[12] = 54u;
        SVC(0x001EEC64u, 0xF0u);
        if (!is_last) {
            ctx->r[12] = 63u;
            SVC(0x001EEC64u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    g_mldt_multi = 0u;
    g_mldt_ran = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    *res = 1;
}

RECOMP_OVERRIDE(0x001EEC64) {
    const uint32_t fw = ctx->r[0];
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], a12 = ctx->r[12];
    if (g_mldt_fade) {
        CALL(RECOMP_ORIGINAL(0x001EEC64));
        return;
    }
    ctx->r[12] = 50u;
    SVC(0x001EEC64u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[12] = a12; /* the natives return in r0-r3 */
    if (enabled && mem_read8(ctx, fw + 0x3Eu) && !mem_read8(ctx, fw + 0x3Du) && mem_read8(ctx, fw + 0x3Cu) <= 1u) {
        g_mldt_fade = fw, g_mldt_fade_done = 0u;
        ctx->r[0] = 1u;
        ctx->r[12] = 72u;
        SVC(0x001EEC64u, 0xF0u);
        g_mldt_fade_open = 1u;
        ctx->r[0] = fw, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[12] = a12;
    }
    CALL(RECOMP_ORIGINAL(0x001EEC64));
    if (g_mldt_fade) {
        if (g_mldt_fade_open) { /* no writer ran: the bracket closed all the same */
            ctx->r[0] = 0u, ctx->r[1] = 0u, ctx->r[2] = 0u;
            ctx->r[12] = 72u;
            SVC(0x001EEC64u, 0xF0u);
            g_mldt_fade_open = 0u;
        }
        g_mldt_fade = 0u, g_mldt_fade_done = 0u;
    }
}

static void mldt_fade_write(Context *ctx, uint32_t original) {
    const uint32_t fw = g_mldt_fade, world = ctx->r[0];
    if (!fw || g_mldt_multi || g_mldt_draw || (world != mem_read32(ctx, fw + 0xBCu) && world != mem_read32(ctx, fw + 0xC0u))) {
        if (original == MLDT_WRITE_A) CALL(RECOMP_ORIGINAL(0x005AC3BC));
        else CALL(RECOMP_ORIGINAL(0x005AA760));
        return;
    }
    const uint32_t a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], saved_lr = ctx->r[14], saved_sp = ctx->r[13];
    uint32_t keep[8];
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    const int last = (int32_t)mem_read32(ctx, fw + 0x154u) < 0 && !mem_read8(ctx, fw + 0x14Cu);
    if (g_mldt_fade_done) RETURN_TO(saved_lr);
    if (!last) {
        int ok = 0;
        mldt_fade_images(ctx, fw, &ok);
        for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
        ctx->r[13] = saved_sp;
        if (!ok) return;
        g_mldt_fade_done = 1u;
        RETURN_TO(saved_lr);
    }
    if (g_mldt_fade_open) { /* the scene change follows: the game's own writing and run */
        ctx->r[0] = 0u, ctx->r[1] = 0u, ctx->r[2] = 0u;
        ctx->r[12] = 72u;
        SVC(0x001EEC64u, 0xF0u);
        g_mldt_fade_open = 0u;
    }
    ctx->r[0] = world, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = saved_lr;
    if (original == MLDT_WRITE_A) CALL(RECOMP_ORIGINAL(0x005AC3BC));
    else CALL(RECOMP_ORIGINAL(0x005AA760));
}

RECOMP_OVERRIDE(0x005AC3BC) { mldt_fade_write(ctx, MLDT_WRITE_A); }
RECOMP_OVERRIDE(0x005AA760) { mldt_fade_write(ctx, MLDT_WRITE_B); }
