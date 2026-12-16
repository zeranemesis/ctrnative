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
 * Land's way); the field's fade-out (0x001EEC64), the battles and the menus too; the battle steps of the game's other course ([this+0x25000]+0x63, never met in the intro) keep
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
 * At those runs, a step that is not redrawn (a start, a loading: no scene drawn) runs its own list once, waited for, its picture given to
 * the host's queue (native 54, r0 7). nngx: its state 0x00701750.
 *
 * The field's steady step (the frame function f_001F1440's state function 0x001F3718, which calls fw's vt+0xD4,
 * f_001F31EC, or 0x001F31E8 that falls into it) is one function: the step's update and the scene made ready (camera,
 * what is seen, its order) up to the return of f_002D4468 at 0x001F35C4, nothing of which goes into a list, then the
 * scene written (both worlds' vt+0x38, fw+0xBC and fw+0xC0, and fw+0xC4's vt+0x1C, into the list f_001F2010 bound and
 * emptied, fw+0x34[cur ^ 1], a world's commands in a third list called from it), run by the game one step later.
 * Here the first part runs once (the game's own function, made to return after f_002D4468 through the next
 * function's pop {r4-r8, pc} at 0x001F3770), then for each image shown the game's own writing (the function entered
 * at 0x001F35C4) into the emptied list, which is run, waited for and shown, the host placing each
 * matrix the game sends (by the address the game reads it from, the four writers below) where it is at the image's
 * time: the step's picture is shown in the step itself, one step sooner than the game's own course does. The next
 * step's f_001F2010 finds the list already run.
 */

enum {
    MLDT_G_NNGX = 0x00701750u, MLDT_RUN = 0x0010C868u, MLDT_SENTINEL = 0x0010C86Cu, MLDT_WAIT = 0x0010C984u,
    MLDT_SHOW = 0x00485C98u, MLDT_MGR = 0x006EA820u, MLDT_BIND = 0x0010AEA0u, MLDT_FLUSH = 0x006128DCu,
    MLDT_CLEAR = 0x00612720u, MLDT_STEP = 0x001F31ECu, MLDT_DRAW = 0x001F35C4u,
    MLDT_POP = 0x001F3770u, MLDT_REQS = 64, MLDT_REQ_WORDS = 7
};

static uint32_t g_mldt_reenter = 0u;
static uint32_t g_mldt_battle_flags = 0u; /* the last battle show's flags | 0x100, 0 none seen */
static uint32_t g_mldt_part = 0u; /* the field's step function is to return before it writes the scene */
static uint32_t g_mldt_draw = 0u; /* the override's own draw is under way: the matrices sent are the host's to place */
static uint32_t g_mldt_world = 0u; /* where the world matrix last set was read from, 0 when from the stack */
static void mldt_battle_names_step(void); /* a step's names of the world matrices begun (below) */
static uint32_t g_mldt_ran = 0u;  /* the list the last step ran itself, then emptied (nngx's object), 0 none */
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

/* The list bound emptied for the next image. The loading thread sends the next screen's textures through it while the
 * frame waits: what it added since the run (done at +0x28, added at +0x20) is run first, or those textures are lost. */
static int mldt_clear(Context *ctx, uint32_t list) {
    if (!mldt_call(ctx, MLDT_BIND, list)) return 0;
    const uint32_t cl = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    for (uint32_t turn = 0; ; ++turn) {
        if (!mldt_call_arm(ctx, MLDT_WAIT)) return 0;
        mem_write8(ctx, MLDT_G_NNGX + 0x12u, 0u); /* what comes from here waits for the next run */
        if (mem_read32(ctx, cl + 0x28u) >= mem_read32(ctx, cl + 0x20u) || turn == 8u) break;
        g_mldt_reenter = 1u;
        const int ok = mldt_call_arm(ctx, MLDT_RUN);
        g_mldt_reenter = 0u;
        if (!ok) return 0;
    }
    return mldt_call_arm(ctx, MLDT_CLEAR);
}
/* A step drawn: the next update, or the next module, sends its textures and models through this list before the game runs
 * it. Emptied, or they would be added to a list already run, never sent (a giant battle's models in pieces). */
static int mldt_step_end(Context *ctx, uint32_t list) {
    if (!mldt_clear(ctx, list)) return 0;
    g_mldt_ran = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    return 1;
}

/* nngxRunCmdlist() */
RECOMP_OVERRIDE(0x0010C868) {
    const uint32_t saved_lr = ctx->r[14], cl = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    if (g_mldt_reenter) {
        CALL(RECOMP_ORIGINAL(0x0010C868));
        return;
    }
    if (cl && cl != g_mldt_ran) { /* no picture for a screen (kind 3) in it, textures at most, so nothing to show: a battle step's second run, a loading (whose show is still the picture of the step before the last one) */
        const uint32_t count = mem_read32(ctx, cl + 0x20u), req_arr = mem_read32(ctx, cl + 0x18u);
        uint32_t q = 0u;
        while (q < count && (mem_read32(ctx, req_arr + q * MLDT_REQ_WORDS * 4u) & 0xFFu) != 3u) ++q;
        if (q == count) {
            CALL(RECOMP_ORIGINAL(0x0010C868));
            return;
        }
    }
    const uint32_t ran = g_mldt_ran;
    g_mldt_ran = 0u;
    if (ran && ran == cl) { /* the step before drew, ran and showed it, image by image */
        CALL(RECOMP_ORIGINAL(0x0010C868)); /* the textures sent since; and, even empty, those still to come run as they are added */
        return;
    }
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0010C868u, 0xF0u);
    if (!ctx->r[12] || !ctx->r[0] || !cl || mem_read8(ctx, MLDT_G_NNGX + 0x11u)) {
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0010C868));
        return;
    }
    g_mldt_reenter = 1u;
    int ok = mldt_call_arm(ctx, MLDT_RUN);
    if (ok) ok = mldt_call_arm(ctx, MLDT_WAIT);
    g_mldt_reenter = 0u;
    if (!ok) return;
    ctx->r[0] = 7u; /* the game's own image, shown once */
    ctx->r[12] = 54u;
    SVC(0x0010C868u, 0xF0u);
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}

/* f_00485C98(manager, flags): a battle step's show (at 0x0052970C) noted, its flags for the next steps' images */
RECOMP_OVERRIDE(0x00485C98) {
    if (ctx->r[14] == 0x00529710u) g_mldt_battle_flags = (ctx->r[1] & 0xFFu) | 0x100u;
    CALL(RECOMP_ORIGINAL(0x00485C98));
}

/* One image of the field: the list bound (just drawn and closed) run without the requests an image between two steps
 * has no use for, waited for and its pictures shown by f_00485C98, the manager's indexes and nngx's bindings put back
 * (the game's own f_00485F8C after the step shows the same buffers). */
static int mldt_image_shown(Context *ctx, uint32_t flags, uint32_t is_last, uint8_t byte_18) {
    const uint32_t cl = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    const uint32_t count = cl ? mem_read32(ctx, cl + 0x20u) : 0u, req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;
    if (count && count <= MLDT_REQS && req_arr) {
        uint32_t reqs[MLDT_REQS * MLDT_REQ_WORDS], n = 0u;
        for (uint32_t i = 0; i < count * MLDT_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        const MldtCut cut = mldt_cut(ctx, reqs, count);
        for (uint32_t i = 0; i < count; ++i) {
            /* memory fills (kind 2) kept: a buffer cleared there for the next picture; and copies (kind 0): a texture sent once */
            const uint32_t kind = reqs[i * MLDT_REQ_WORDS] & 0xFFu;
            if (!is_last && i >= cut.bot_from && i < cut.bot_to && kind != 2u && kind != 0u) continue;
            if (i >= cut.right_from && i < cut.right_to && kind != 0u) continue;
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

/* The particles of the effects (nw::gfx's sets, drawn by index): each value an array of floats, one place a particle for
 * as long as it lives, written once a step by the update in the one of two buffers the GPU does not read. The places
 * drawn at both steps are put at the image's time, then back. A set is found again by where its arrays lie (all as many
 * places apart); a particle's place taken by another is told by its move, not the step before's. */
enum { MLDT_SETS = 64, MLDT_SET_ARRAYS = 6, MLDT_SET_PLACES = 512, MLDT_SET_FLOATS = 32768 };
typedef struct { uint32_t n, places, off, va[MLDT_SET_ARRAYS], words[MLDT_SET_ARRAYS]; uint8_t live[MLDT_SET_PLACES]; } MldtSet;
typedef struct { MldtSet set[MLDT_SETS]; uint32_t n, used; float f[MLDT_SET_FLOATS]; } MldtSets; /* a step's */
static MldtSets g_mldt_sets[3];
static uint32_t g_mldt_sets_cur = 0u, g_mldt_sets_moved = 0u;

static void mldt_set_drawn(Context *ctx, const uint32_t *vr) { /* vr: the vertex registers from 0x200 */
    MldtSets *c = &g_mldt_sets[g_mldt_sets_cur];
    const uint32_t count = vr[0x28], base = ((vr[0x00] & 0x0FFFFFFFu) << 3) - 0x0C000000u, at = base + (vr[0x27] & 0x0FFFFFFFu);
    const uint64_t formats = vr[0x01] | (uint64_t)vr[0x02] << 32;
    if (!count || count > MLDT_SET_PLACES || c->n == MLDT_SETS || at < 0x14000000u || at >= 0x1C000000u) return; /* FCRAM */
    MldtSet *t = &c->set[c->n];
    uint32_t words = 0u;
    t->n = t->places = 0u;
    for (uint32_t l = 0; l < 12u; ++l) {
        const uint32_t hi = vr[0x05u + l * 3u], stride = (hi >> 16) & 0xFFu, id = vr[0x04u + l * 3u] & 0xFu;
        if (!(hi >> 28)) continue;
        const uint32_t nib = id < 12u ? (uint32_t)(formats >> (id * 4u)) & 0xFu : 0u;
        if ((hi >> 28) != 1u || (nib & 3u) != 3u || stride != ((nib >> 2) + 1u) * 4u || t->n == MLDT_SET_ARRAYS) return;
        t->va[t->n] = base + (vr[0x03u + l * 3u] & 0x0FFFFFFFu), words += t->words[t->n] = stride / 4u;
        if (t->va[t->n] < 0x14000000u || t->va[t->n++] >= 0x1C000000u) return;
    }
    if (t->n < 2u) return;
    for (uint32_t k = 0; k < c->n; ++k)
        if (c->set[k].va[0] == t->va[0]) return; /* drawn on both screens */
    memset(t->live, 0, sizeof t->live);
    for (uint32_t k = 0; k < count; ++k) {
        const uint32_t v = (vr[0x27] >> 31) ? mem_read16(ctx, at + k * 2u) : mem_read8(ctx, at + k);
        if (v >= MLDT_SET_PLACES) return;
        t->live[v] = 1u;
        if (v >= t->places) t->places = v + 1u;
    }
    if (c->used + words * t->places > MLDT_SET_FLOATS) return;
    t->off = c->used;
    for (uint32_t a = 0; a < t->n; ++a)
        for (uint32_t w = 0; w < t->places * t->words[a]; ++w) {
            const uint32_t v = mem_read32(ctx, t->va[a] + w * 4u);
            memcpy(&c->f[c->used++], &v, 4);
        }
    ++c->n;
}
static void mldt_sets_write(Context *ctx, float alpha, int back) {
    const MldtSets *c = &g_mldt_sets[g_mldt_sets_cur], *p = &g_mldt_sets[(g_mldt_sets_cur + 2u) % 3u], *pp = &g_mldt_sets[(g_mldt_sets_cur + 1u) % 3u];
    for (uint32_t k = 0; k < c->n; ++k) {
        const MldtSet *t = &c->set[k], *b = 0, *bb = 0; /* this step's, the step before's, the one before it */
        for (uint32_t j = 0; j < p->n && !b; ++j) {
            const MldtSet *o = &p->set[j];
            const int32_t apart = (int32_t)(t->va[0] - o->va[0]) / (int32_t)(t->words[0] * 4u);
            uint32_t same = o->n == t->n && (uint32_t)(apart < 0 ? -apart : apart) >= t->places && apart > -4096 && apart < 4096;
            for (uint32_t a = 0; a < t->n && same; ++a)
                same = o->words[a] == t->words[a] && o->va[a] + (uint32_t)apart * t->words[a] * 4u == t->va[a];
            if (same) b = o;
        }
        if (!b) continue;
        for (uint32_t j = 0; j < pp->n && !bb; ++j)
            if (pp->set[j].va[0] == t->va[0] && pp->set[j].n == t->n) bb = &pp->set[j];
        for (uint32_t i = 0; i < t->places && i < b->places; ++i) {
            if (!t->live[i] || !b->live[i]) continue;
            const int known = bb && i < bb->places && bb->live[i];
            uint32_t to = t->off, tb = b->off, tbb = known ? bb->off : 0u;
            for (uint32_t a = 0; a < t->n; ++a) {
                const uint32_t w = t->words[a];
                const float *now = &c->f[to + i * w], *was = &p->f[tb + i * w], *old = known ? &pp->f[tbb + i * w] : 0;
                float d2 = 0.0f, e2 = 0.0f, m2 = 0.0f;
                for (uint32_t x = 0; x < w; ++x) {
                    const float d = now[x] - was[x], e = old ? was[x] - old[x] : d;
                    d2 += d * d, e2 += e * e, m2 += (d - e) * (d - e);
                }
                if (m2 > 0.5f * (d2 + e2) + 1e-6f) { /* not as it went on: another particle, or a value that jumps */
                    if (!a) break;
                } else if (d2 > 0.0f && d2 < 1e12f)
                    for (uint32_t x = 0; x < w; ++x) {
                        const float v = back ? now[x] : was[x] + (now[x] - was[x]) * alpha;
                        uint32_t bits;
                        memcpy(&bits, &v, 4);
                        mem_write32(ctx, t->va[a] + (i * w + x) * 4u, bits);
                    }
                to += t->places * w, tb += b->places * w;
                if (known) tbb += bb->places * w;
            }
        }
    }
}

static void mldt_quads(Context *ctx, uint32_t alpha_bits, uint32_t is_last) {
    g_mldt_sets[g_mldt_sets_cur].n = g_mldt_sets[g_mldt_sets_cur].used = 0u;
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
                    if (r == 0x22Fu) mldt_set_drawn(ctx, vr);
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
        g_mldt_sets_cur = (g_mldt_sets_cur + 1u) % 3u;
        return;
    }
    float alpha;
    memcpy(&alpha, &alpha_bits, 4);
    mldt_sets_write(ctx, alpha, 0);
    g_mldt_sets_moved = 1u;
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
    if (g_mldt_sets_moved) mldt_sets_write(ctx, 1.0f, 1);
    g_mldt_sets_moved = 0u;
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
    mldt_battle_names_step();

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x001F31ECu, 0xF0u);
        const uint32_t is_last = ctx->r[1], alpha_bits = ctx->r[0];

        ok = 1;
        if (sub) ok = mldt_clear(ctx, list); /* f_001F2010 emptied the first */
        if (ok) { /* the scene written: the function's frame as its push {r4-r8, lr} leaves it, r4 = fw */
            ctx->r[13] = saved_sp - 24u;
            for (uint32_t w = 0; w < 5u; ++w) mem_write32(ctx, ctx->r[13] + w * 4u, keep[w]);
            mem_write32(ctx, ctx->r[13] + 20u, MLDT_SENTINEL);
            ctx->r[4] = fw;
            g_mldt_draw = 1u + is_last;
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
    if (!mldt_step_end(ctx, list)) return;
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

/* A thing hidden by a scale of 0 (the credits' next scenery) is there, whole, at the step that shows it: its matrix is
 * sent as it is in every image of that step, and of the one that hides it, or it would grow or shrink between the two. */
enum { MLDT_ZEROS = 256 };
static uint32_t g_mldt_zero[2][MLDT_ZEROS], g_mldt_zero_n[2], g_mldt_zero_cur = 0u;
static int mldt_pops(Context *ctx, uint32_t src, uint32_t name) { /* name: the matrix's place, or its object's when made on the stack */
    uint32_t any = 0u, c = g_mldt_zero_cur, i = 0u;
    for (uint32_t k = 0; k < 12u; ++k)
        if ((k & 3u) != 3u) any |= mem_read32(ctx, src + k * 4u) << 1;
    if (!any) { /* shortcut: 256 a step at most, the others grow as before */
        while (i < g_mldt_zero_n[c] && g_mldt_zero[c][i] != name) ++i;
        if (i == g_mldt_zero_n[c] && i < MLDT_ZEROS) g_mldt_zero[c][g_mldt_zero_n[c]++] = name;
        return 1;
    }
    c ^= 1u;
    while (i < g_mldt_zero_n[c] && g_mldt_zero[c][i] != name) ++i;
    return i < g_mldt_zero_n[c];
}

/* A 3x4 matrix written into a list after its index (r0 = the place, r1 = the matrix, r2 = the header word; the game
 * has the function twice): while the override draws, the host writes it where the matrix read from that address is
 * at the image's time. (Sent from a copy on the stack, and so left as they are: the textures' at 0x004CA0B8.) */
RECOMP_OVERRIDE(0x0014285C) {
    if (g_mldt_draw && (!mldt_pops(ctx, ctx->r[1], ctx->r[1]) || g_mldt_draw == 2u)) {
        ctx->r[12] = 71u;
        SVC(0x0014285Cu, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0014285C));
}

/* The same without a header: the bones of a skinned model after its first (0x004A91F4), each read from the model's
 * own array (native 27, which moves r1 past the matrix as the function does) */
RECOMP_OVERRIDE(0x00142824) {
    if (g_mldt_draw && (!mldt_pops(ctx, ctx->r[1], ctx->r[1]) || g_mldt_draw == 2u)) {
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
 * colour), in battle and in the field's flights (the clouds of the flight 17720 steps in) every other step or so:
 * each world matrix takes the name of the step before's nearest one (32 units at most in battle; 80 in the field: the flight's puffs rise 35 to 80 a step), its own entry's first, each
 * name once a step, else a new name (a jump, not a move: nothing drawn between the two places). Of two at one place
 * (the two halos of a hole, when a new thing shifts the entries), the one of its size: only its own entry's may have grown. */
static uint32_t g_mldt_battle; /* the battle course is drawing */
enum { MLDT_BW = 512 };
static struct { uint32_t from, name; float at[3], size; } g_mldt_bw[2][MLDT_BW];
static uint32_t g_mldt_bw_n[2], g_mldt_bw_cur, g_mldt_bw_next;

static void mldt_battle_names_step(void) {
    g_mldt_zero_cur ^= 1u, g_mldt_zero_n[g_mldt_zero_cur] = 0u;
    g_mldt_bw_cur ^= 1u;
    g_mldt_bw_n[g_mldt_bw_cur] = 0u;
}

static uint32_t mldt_battle_name(uint32_t from, const float at[3], float size) {
    const uint32_t c = g_mldt_bw_cur, p = c ^ 1u;
    for (uint32_t i = 0; i < g_mldt_bw_n[c]; ++i) /* sent again at another image of the step */
        if (g_mldt_bw[c][i].from == from && !memcmp(g_mldt_bw[c][i].at, at, sizeof(float) * 3u) && g_mldt_bw[c][i].size == size) return g_mldt_bw[c][i].name;
    uint32_t best = 0u, grown = 0u;
    const float most = g_mldt_battle ? 32.f : 80.f; /* in battle, the auras' wisps: 80 paired some with their neighbours */
    float best_d = most;
    for (uint32_t i = 0; i < g_mldt_bw_n[p]; ++i) {
        float d = 0.f;
        for (uint32_t k = 0; k < 3u; ++k) {
            const float e = at[k] - g_mldt_bw[p][i].at[k];
            d = e > d ? e : -e > d ? -e : d;
        }
        if (!(d < most)) continue;
        uint32_t taken = 0u;
        for (uint32_t j = 0; j < g_mldt_bw_n[c] && !taken; ++j) taken = g_mldt_bw[c][j].name == g_mldt_bw[p][i].name;
        if (taken) continue;
        const float was = g_mldt_bw[p][i].size; /* squared */
        const int alike = size <= 1.5f * was && was <= 1.5f * size;
        if (g_mldt_bw[p][i].from == from) {
            if (alike) { best = g_mldt_bw[p][i].name; break; }
            grown = g_mldt_bw[p][i].name;
        }
        if (!alike) continue;
        if (d < best_d) best_d = d, best = g_mldt_bw[p][i].name;
    }
    if (!best) best = grown;
    if (!best) best = 0xF0000003u + 4u * (g_mldt_bw_next++ & 0x3FFFFFFu);
    if (g_mldt_bw_n[c] < MLDT_BW) { /* shortcut: 512 objects a step at most, then the rest are not followed */
        uint32_t n = g_mldt_bw_n[c]++;
        g_mldt_bw[c][n].from = from, g_mldt_bw[c][n].name = best, g_mldt_bw[c][n].size = size;
        memcpy(g_mldt_bw[c][n].at, at, sizeof(float) * 3u);
    }
    return best;
}

static uint32_t mldt_place_name(Context *ctx, uint32_t from, uint32_t src) {
    float at[3], size = 0.f;
    for (uint32_t i = 0; i < 12u; ++i) {
        const uint32_t bits = mem_read32(ctx, src + 4u * i);
        float v;
        memcpy(&v, &bits, 4);
        if ((i & 3u) == 3u) at[i >> 2] = v;
        else size += v * v;
    }
    return mldt_battle_name(from, at, size);
}
static uint32_t mldt_world_name(Context *ctx, uint32_t src) {
    const uint32_t from = g_mldt_world & ~1u;
    return from ? mldt_place_name(ctx, from, src) : 0u;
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
    if (g_mldt_draw && (!mldt_pops(ctx, ctx->r[1], ctx->r[1]) || g_mldt_draw == 2u)) {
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

/* The game's own function at entry run nested, so that what follows it is done even when the time slice ends inside
 * (CALL would return from the override there). Its override is entered again: it takes the flag back and lets it run. */
static uint32_t g_mldt_again = 0u;
static int mldt_again(void) {
    const uint32_t again = g_mldt_again;
    g_mldt_again = 0u;
    return again != 0u;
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
    if (mldt_again() || saved_lr != MLDT_BATTLE_DRAW || g_mldt_battle || !g_mldt_battle_flags) {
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
    g_mldt_again = 1u;
    if (!mldt_call_arm(ctx, 0x002E843Cu)) return; /* the last of the update */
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
        const uint32_t is_last = ctx->r[1], alpha_bits = ctx->r[0];

        int ok = 1; /* the list and the third one emptied again, as at the step's start */
        if (sub) ok = mldt_clear(ctx, list) && mldt_call(ctx, MLDT_BATTLE_BEGIN3, third);
        if (ok) {
            for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
            ctx->r[13] = sp;
            g_mldt_draw = 1u + is_last, g_mldt_battle = 1u, g_mldt_stop = MLDT_BATTLE_DRAWN, g_mldt_ranks = 0u;
            ok = mldt_call_arm(ctx, MLDT_BATTLE_DRAW);
            g_mldt_draw = 0u, g_mldt_battle = 0u, g_mldt_stop = 0u;
        }
        if (ok) ok = mldt_call(ctx, MLDT_BIND, list) && mldt_call_arm(ctx, MLDT_FLUSH);
        if (ok) mldt_quads(ctx, alpha_bits, is_last);
        if (ok) ok = mldt_image_shown(ctx, flags, is_last, byte_18);
        mldt_quads_back(ctx);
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
    if (!mldt_step_end(ctx, list)) return;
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
enum { MLDT_WRITE_A = 0x005AC3BCu, MLDT_WRITE_B = 0x005AA760u };
static uint32_t g_mldt_fade = 0u;      /* fw of the fade step under way, 0 none */
static uint32_t g_mldt_fade_done = 0u; /* the images of this step are drawn: the writers do nothing */
static uint32_t g_mldt_fade_open = 0u; /* the host's calc bracket is open (the update part) */
static uint32_t g_mldt_multi = 0u;     /* the images are being drawn: the writers are the game's */

static uint32_t g_mldt_fade_pair = 0u;   /* the fade function under way moves each world's fade on just before it writes it */
static uint32_t g_mldt_fade_ticked = 0u; /* the fade moved on before its turn */

static void mldt_fade_images(Context *ctx, uint32_t fw, uint32_t world, int *res) {
    *res = 0;
    if (g_mldt_fade_pair && world == mem_read32(ctx, fw + 0xBCu)) {
        const uint32_t other = mem_read32(ctx, fw + 0xC0u) + 0x2C4u;
        if (!mldt_call(ctx, 0x005995C8u, other)) return;
        g_mldt_fade_ticked = other;
    }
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
    mldt_battle_names_step();
    g_mldt_multi = 1u;
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x001EEC64u, 0xF0u);
        const uint32_t is_last = ctx->r[1], alpha_bits = ctx->r[0];
        int ok = 1;
        if (sub) ok = mldt_clear(ctx, list);
        g_mldt_draw = 1u + is_last;
        for (uint32_t k = 0; ok && k < 2u; ++k) {
            const uint32_t w = mem_read32(ctx, fw + 0xBCu + 4u * k), vt = mem_read32(ctx, w);
            if (!mldt_call(ctx, mem_read32(ctx, vt + 0x3Cu), w)) ok = 0;
            else if (ctx->r[0]) ok = mldt_call(ctx, mem_read32(ctx, vt + 0x38u), w);
        }
        g_mldt_draw = 0u;
        if (ok) ok = mldt_call(ctx, MLDT_BIND, list) && mldt_call_arm(ctx, MLDT_FLUSH);
        if (ok) mldt_quads(ctx, alpha_bits, is_last);
        if (ok) ok = mldt_image_shown(ctx, 0x01u, is_last, byte_18);
        mldt_quads_back(ctx);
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
    if (!mldt_step_end(ctx, list)) return;
    *res = 1;
}

/* a fade step begins (g_mldt_fade left at 0: it is the game's own), then ends */
static void mldt_fade_begin(Context *ctx) {
    const uint32_t fw = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], a12 = ctx->r[12];
    ctx->r[12] = 50u;
    SVC(0x001EEC64u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (enabled && mem_read8(ctx, fw + 0x3Eu) && !mem_read8(ctx, fw + 0x3Du) && mem_read8(ctx, fw + 0x3Cu) <= 1u) {
        g_mldt_fade = fw, g_mldt_fade_done = 0u;
        ctx->r[0] = 1u;
        ctx->r[12] = 72u;
        SVC(0x001EEC64u, 0xF0u);
        g_mldt_fade_open = 1u;
    }
    ctx->r[0] = fw, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[12] = a12; /* the natives return in r0-r3 */
}
static void mldt_fade_end(Context *ctx) {
    if (g_mldt_fade_open) { /* no writer ran: the bracket closed all the same */
        ctx->r[0] = 0u, ctx->r[1] = 0u, ctx->r[2] = 0u;
        ctx->r[12] = 72u;
        SVC(0x001EEC64u, 0xF0u);
        g_mldt_fade_open = 0u;
    }
    g_mldt_fade = 0u, g_mldt_fade_done = 0u, g_mldt_fade_pair = 0u, g_mldt_fade_ticked = 0u;
}
/* a fade function: 0 when the step is the game's own, its function still to be run; 1 done, back to r14; -1 the run stops */
static int mldt_fade(Context *ctx, uint32_t entry, uint32_t pair) {
    const uint32_t lr = ctx->r[14];
    if (mldt_again() || g_mldt_fade) return 0;
    mldt_fade_begin(ctx);
    if (!g_mldt_fade) return 0;
    g_mldt_fade_pair = pair;
    g_mldt_again = 1u;
    const int ok = mldt_call_arm(ctx, entry);
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    if (!ok) g_mldt_fade_open = 0u; /* nothing more asked of the host */
    mldt_fade_end(ctx);
    if (!ok) return -1;
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[14] = lr;
    return 1;
}
RECOMP_OVERRIDE(0x001EEC64) {
    const int done = mldt_fade(ctx, 0x001EEC64u, 0u);
    if (done > 0) RETURN_TO(ctx->r[14]);
    if (!done) CALL(RECOMP_ORIGINAL(0x001EEC64));
}
/* The fades to and from a menu, the save and a shop: six more of the same, each moving a world's fade on (f_005995C8)
 * then writing it, one world after the other. The images being drawn at the first one's writing, the other's fade is
 * moved on there, once. */
RECOMP_OVERRIDE(0x001EDF30) {
    const int done = mldt_fade(ctx, 0x001EDF30u, 1u);
    if (done > 0) RETURN_TO(ctx->r[14]);
    if (!done) CALL(RECOMP_ORIGINAL(0x001EDF30));
}
RECOMP_OVERRIDE(0x001EE0C0) {
    const int done = mldt_fade(ctx, 0x001EE0C0u, 1u);
    if (done > 0) RETURN_TO(ctx->r[14]);
    if (!done) CALL(RECOMP_ORIGINAL(0x001EE0C0));
}
RECOMP_OVERRIDE(0x001EF7A8) {
    const int done = mldt_fade(ctx, 0x001EF7A8u, 1u);
    if (done > 0) RETURN_TO(ctx->r[14]);
    if (!done) CALL(RECOMP_ORIGINAL(0x001EF7A8));
}
RECOMP_OVERRIDE(0x001EF938) {
    const int done = mldt_fade(ctx, 0x001EF938u, 1u);
    if (done > 0) RETURN_TO(ctx->r[14]);
    if (!done) CALL(RECOMP_ORIGINAL(0x001EF938));
}
RECOMP_OVERRIDE(0x001F041C) {
    const int done = mldt_fade(ctx, 0x001F041Cu, 1u);
    if (done > 0) RETURN_TO(ctx->r[14]);
    if (!done) CALL(RECOMP_ORIGINAL(0x001F041C));
}
RECOMP_OVERRIDE(0x001F05AC) {
    const int done = mldt_fade(ctx, 0x001F05ACu, 1u);
    if (done > 0) RETURN_TO(ctx->r[14]);
    if (!done) CALL(RECOMP_ORIGINAL(0x001F05AC));
}
RECOMP_OVERRIDE(0x005995C8) {
    if (g_mldt_fade_ticked && ctx->r[0] == g_mldt_fade_ticked) { /* moved on already */
        g_mldt_fade_ticked = 0u;
        RETURN_TO(ctx->r[14]);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x005995C8));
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
        mldt_fade_images(ctx, fw, world, &ok);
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

/* The title, the file choice, the menus, the save, the shops, the colosseum and the mini-games (one module each, the same
 * scene class): its frame updates the scene (which runs the list the step before made, then binds and empties this
 * step's), then writes the list: the top screen, the right eye's, the bottom one, three functions called in a row, then
 * its end. Each image of the step writes the scene, runs and shows it as a battle's does. Before, these screens were the
 * game's own 30 images a second, and none of them reached the window once a field or a battle had been shown. */
enum { MLDT_MENU_THIRD = 0x5F85Cu };
static void mldt_menu(Context *ctx, uint32_t top, uint32_t right, uint32_t bottom, uint32_t past) { /* the three functions, then where the frame goes on */
    const uint32_t scene = ctx->r[0], lr = ctx->r[14], sp = ctx->r[13];
    uint32_t keep[8];
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    const uint32_t cl = mem_read32(ctx, MLDT_G_NNGX + 0x9Cu);
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(MLDT_RUN, 0xF0u);
    if (!ctx->r[12] || !ctx->r[0] || !cl) {
        ctx->r[0] = scene;
        if (mldt_call_arm(ctx, top)) RETURN_TO(lr); /* the two others by the frame */
        return;
    }
    const uint32_t list = mem_read32(ctx, cl), third = mem_read32(ctx, scene + MLDT_MENU_THIRD) + 4u;
    if (!mldt_call_arm(ctx, MLDT_WAIT)) return; /* the list run at the step's start */
    const uint8_t byte_18 = mem_read8(ctx, MLDT_G_NNGX + 0x18u);

    ctx->r[0] = 2u; /* one image per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u;
    SVC(MLDT_RUN, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
    SVC(MLDT_RUN, 0xF0u);

    mldt_battle_names_step();
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(MLDT_RUN, 0xF0u);
        const uint32_t is_last = ctx->r[1], alpha_bits = ctx->r[0];

        int ok = 1;
        if (sub) ok = mldt_clear(ctx, list) && mldt_call(ctx, MLDT_BATTLE_BEGIN3, third);
        g_mldt_draw = 1u + is_last;
        ok = ok && mldt_call(ctx, top, scene) && mldt_call(ctx, right, scene) && mldt_call(ctx, bottom, scene);
        g_mldt_draw = 0u;
        if (ok) ok = mldt_call(ctx, MLDT_BIND, list) && mldt_call_arm(ctx, MLDT_FLUSH);
        if (ok) mldt_quads(ctx, alpha_bits, is_last);
        if (ok) ok = mldt_image_shown(ctx, 1u, is_last, byte_18);
        mldt_quads_back(ctx);
        ctx->r[12] = 53u;
        SVC(MLDT_RUN, 0xF0u);
        if (!ok) return;

        ctx->r[0] = 5u; /* the image just shown, into the host's queue */
        ctx->r[12] = 54u;
        SVC(MLDT_RUN, 0xF0u);
        if (!is_last) {
            ctx->r[12] = 63u;
            SVC(MLDT_RUN, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    if (!mldt_step_end(ctx, list)) return;
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = sp;
    RETURN_TO(past); /* past the three calls */
}

/* the first of the three, told by the frame's return address (the same place in its page wherever the module is loaded) */
RECOMP_OVERRIDE_IN(Title, 0x00023ADC) {
    const uint32_t base = ctx->r[14] - 0x16DACu;
    if (!(base & 0xFFFu)) { mldt_menu(ctx, base + 0x23ADCu, base + 0x23DE8u, base + 0x24C84u, ctx->r[14] + 0x18u); return; }
    CALL(RECOMP_ORIGINAL_IN(Title, 0x00023ADC));
}
/* the title's own states (the logos, the pictures, the title shown) draw with three others, the last one their frame's tail
 * jump: the two first left by its end, the last not run again */
static uint32_t g_mldt_title_done = 0u;
RECOMP_OVERRIDE_IN(Title, 0x000208B4) {
    const uint32_t base = ctx->r[14] - 0x12E4Cu;
    g_mldt_title_done = 0u;
    if (!(base & 0xFFFu)) {
        g_mldt_title_done = 1u;
        mldt_menu(ctx, base + 0x208B4u, base + 0x20BC8u, base + 0x22788u, ctx->r[14] + 0xCu);
        return;
    }
    CALL(RECOMP_ORIGINAL_IN(Title, 0x000208B4));
}
RECOMP_OVERRIDE_IN(Title, 0x00022788) {
    if (g_mldt_title_done && !g_mldt_draw && g_mldt_ran) {
        g_mldt_title_done = 0u;
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL_IN(Title, 0x00022788));
}
RECOMP_OVERRIDE_IN(Load, 0x0000A584) {
    const uint32_t base = ctx->r[14] - 0xB7CCu;
    if (!(base & 0xFFFu)) { mldt_menu(ctx, base + 0xA584u, base + 0xFEA4u, base + 0x10D14u, ctx->r[14] + 0x18u); return; }
    CALL(RECOMP_ORIGINAL_IN(Load, 0x0000A584));
}
RECOMP_OVERRIDE_IN(Menu, 0x0003F130) {
    const uint32_t base = ctx->r[14] - 0x25A94u;
    if (!(base & 0xFFFu)) { mldt_menu(ctx, base + 0x3F130u, base + 0x3F43Cu, base + 0x402ECu, ctx->r[14] + 0x18u); return; }
    CALL(RECOMP_ORIGINAL_IN(Menu, 0x0003F130));
}
RECOMP_OVERRIDE_IN(Save, 0x00008CE4) {
    const uint32_t base = ctx->r[14] - 0x9BD0u;
    if (!(base & 0xFFFu)) { mldt_menu(ctx, base + 0x8CE4u, base + 0xD65Cu, base + 0xE500u, ctx->r[14] + 0x18u); return; }
    CALL(RECOMP_ORIGINAL_IN(Save, 0x00008CE4));
}
RECOMP_OVERRIDE_IN(Shop, 0x0001533C) {
    const uint32_t base = ctx->r[14] - 0xDDF0u;
    if (!(base & 0xFFFu)) { mldt_menu(ctx, base + 0x1533Cu, base + 0x15648u, base + 0x168D0u, ctx->r[14] + 0x18u); return; }
    CALL(RECOMP_ORIGINAL_IN(Shop, 0x0001533C));
}
RECOMP_OVERRIDE_IN(Colosseum, 0x000200F4) {
    const uint32_t base = ctx->r[14] - 0x205FCu;
    if (!(base & 0xFFFu)) { mldt_menu(ctx, base + 0x200F4u, base + 0x20014u, base + 0x1FD68u, ctx->r[14] + 0x18u); return; }
    CALL(RECOMP_ORIGINAL_IN(Colosseum, 0x000200F4));
}
RECOMP_OVERRIDE_IN(MiniGame, 0x0000E4BC) {
    const uint32_t base = ctx->r[14] - 0x9624u;
    if (!(base & 0xFFFu)) { mldt_menu(ctx, base + 0xE4BCu, base + 0xE7C8u, base + 0xFBE8u, ctx->r[14] + 0x18u); return; }
    CALL(RECOMP_ORIGINAL_IN(MiniGame, 0x0000E4BC));
}
/* the credits, over the pictures and the puzzle's cubes (its other states keep their own image) */
RECOMP_OVERRIDE_IN(StaffRoll, 0x00014848) {
    const uint32_t base = ctx->r[14] - 0x17E80u;
    if (!(base & 0xFFFu)) { mldt_menu(ctx, base + 0x14848u, base + 0x14BE0u, base + 0x180A0u, ctx->r[14] + 0x18u); return; }
    CALL(RECOMP_ORIGINAL_IN(StaffRoll, 0x00014848));
}

/* Giant battles, HugeBattle's frame (0x00180324, r4 = this): the list this+0x1E4[cur] made at the step before run at its
 * start, the other bound and emptied, the update; then from 0x00180574 the shadows' pass (0x00170140), what is seen,
 * sorted, recorded once for the two screens (this+0x1F0...) and written, flushed at 0x00180B0C; then the list run at the
 * start waited for and shown. Each image of the step does all that from the shadows' pass on (made to stop where the
 * flush returns), runs its list and shows it. */
enum { MLDT_HUGE_SHADOWS = 0x00170140u, MLDT_HUGE_DRAWN = 0x598u };
static uint32_t g_mldt_huge_end = 0u;  /* where the scene's writing ends, 0 when none is under way */
static uint32_t g_mldt_huge_more = 0u; /* an image before the step's last one */

static void mldt_huge(Context *ctx) {
    const uint32_t self = ctx->r[0], draw = ctx->r[14], sp = ctx->r[13], shadows = draw - 0x00180578u + MLDT_HUGE_SHADOWS;
    uint32_t keep[8];
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(MLDT_RUN, 0xF0u);
    if (!ctx->r[12] || !ctx->r[0]) {
        ctx->r[0] = self;
        CALL(RECOMP_ORIGINAL_IN(HugeBattle, 0x00170140));
        return;
    }
    const uint32_t cur = mem_read32(ctx, self + 0x1ECu) & 1u, list = mem_read32(ctx, self + 0x1E4u + (cur ^ 1u) * 4u);
    if (!mldt_call(ctx, MLDT_BIND, mem_read32(ctx, self + 0x1E4u + cur * 4u)) || !mldt_call_arm(ctx, MLDT_WAIT)) return;
    if (!mldt_call(ctx, MLDT_BIND, list)) return;
    const uint8_t byte_18 = mem_read8(ctx, MLDT_G_NNGX + 0x18u);

    ctx->r[0] = 2u; /* one image per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u;
    SVC(MLDT_RUN, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
    SVC(MLDT_RUN, 0xF0u);

    mldt_battle_names_step();
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(MLDT_RUN, 0xF0u);
        const uint32_t is_last = ctx->r[1], alpha_bits = ctx->r[0];

        int ok = sub ? mldt_clear(ctx, list) : 1;
        g_mldt_draw = 1u + is_last, g_mldt_huge_more = !is_last, g_mldt_huge_end = g_mldt_stop = draw + MLDT_HUGE_DRAWN;
        if (ok) ok = mldt_call(ctx, shadows, self);
        if (ok) {
            for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
            ctx->r[13] = sp;
            ok = mldt_call_arm(ctx, draw);
        }
        g_mldt_draw = g_mldt_huge_more = g_mldt_huge_end = g_mldt_stop = 0u;
        if (ok) mldt_quads(ctx, alpha_bits, is_last);
        if (ok) ok = mldt_image_shown(ctx, 0u, is_last, byte_18);
        mldt_quads_back(ctx);
        ctx->r[12] = 53u;
        SVC(MLDT_RUN, 0xF0u);
        if (!ok) return;

        ctx->r[0] = 5u; /* the image just shown, into the host's queue */
        ctx->r[12] = 54u;
        SVC(MLDT_RUN, 0xF0u);
        if (!is_last) {
            ctx->r[12] = 63u;
            SVC(MLDT_RUN, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }
    if (!mldt_step_end(ctx, list)) return;
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = sp;
    RETURN_TO(draw + MLDT_HUGE_DRAWN);
}

RECOMP_OVERRIDE_IN(HugeBattle, 0x00170140) {
    if (!g_mldt_draw) {
        mldt_huge(ctx);
        return;
    }
    CALL(RECOMP_ORIGINAL_IN(HugeBattle, 0x00170140));
}
RECOMP_OVERRIDE(0x006128DC) {
    const uint32_t end = g_mldt_huge_end;
    const int last = end && ctx->r[14] == end;
    CALL(RECOMP_ORIGINAL(0x006128DC));
    if (last) { /* back to mldt_call_arm, which stops there */
        ctx->exit = EXIT_UNWIND;
        ctx->r[15] = end;
    }
}
/* the frame's time left over given to the loading of what comes next: once a step */
RECOMP_OVERRIDE_IN(HugeBattle, 0x00170B10) {
    if (g_mldt_huge_more) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL_IN(HugeBattle, 0x00170B10));
}
/* its own copies of the three functions that write a matrix (0x00142824, 0x0014285C, 0x001428E0 above) */
RECOMP_OVERRIDE_IN(HugeBattle, 0x000EB7F0) {
    if (g_mldt_draw) {
        const uint32_t normal = (ctx->r[14] & 0xFFFu) == 0xC10u && ctx->r[1] - ctx->r[13] < 0x100u; /* as below */
        const uint32_t name = normal ? ctx->r[8] + 0x8Cu : ctx->r[1];
        if (!mldt_pops(ctx, ctx->r[1], name) || g_mldt_draw == 2u) {
            ctx->r[3] = normal ? (ctx->r[8] + 0x8Cu) | 2u : 0u;
            ctx->r[12] = normal ? 78u : 27u;
            SVC(0x00142824u, 0xF0u);
            if (ctx->r[12]) RETURN_TO(ctx->r[14]);
        }
    }
    CALL(RECOMP_ORIGINAL_IN(HugeBattle, 0x000EB7F0));
}
RECOMP_OVERRIDE_IN(HugeBattle, 0x000EB828) {
    if (g_mldt_draw) { /* an object's own matrix by the view, made on the stack: named by the object (r8 + 0x8C) */
        const uint32_t named = (ctx->r[14] & 0xFFFu) == 0xBE8u && ctx->r[1] - ctx->r[13] < 0x100u;
        const uint32_t name = named ? ctx->r[8] + 0x8Cu : ctx->r[1];
        if (!mldt_pops(ctx, ctx->r[1], name) || g_mldt_draw == 2u) {
            ctx->r[3] = named ? (ctx->r[8] + 0x8Cu) | 1u : 0u;
            ctx->r[12] = named ? 77u : 71u;
            SVC(0x0014285Cu, 0xF0u);
            if (ctx->r[12]) RETURN_TO(ctx->r[14]);
        }
    }
    CALL(RECOMP_ORIGINAL_IN(HugeBattle, 0x000EB828));
}
RECOMP_OVERRIDE_IN(HugeBattle, 0x000EB8AC) {
    if (g_mldt_draw) {
        ctx->r[12] = 22u;
        SVC(0x001428E0u, 0xF0u);
        if (ctx->r[12]) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL_IN(HugeBattle, 0x000EB8AC));
}

/* A material's commands written (nw::gfx, 0x004ACA1C and the giant battles' copy; r0 = the draw's context, +0x20 the
 * material): its colours (material +0x30, at +0x24: eleven of four floats, then their bytes) and the matrices of its
 * textures (material +0x38: how many at +0x168, 0x58 bytes each from +0x16C: the matrix at +0x28, made there from the
 * scale, turn and move at +0x10 when +0x24 says they changed) are written once a step by their animation: on their way
 * while the function reads them (native 82, back at 69). */
enum { MLDT_TEX_MATRIX = 0x004C8EE0u };
static uint32_t g_mldt_in_material = 0u;
static int mldt_heap(uint32_t a) { return a >= 0x08000000u && a < 0x1C000000u && !(a & 3u); }
static void mldt_value(Context *ctx, uint32_t native, uint32_t at, uint32_t words, uint32_t kind) {
    ctx->r[0] = at, ctx->r[1] = words, ctx->r[2] = kind, ctx->r[12] = native;
    SVC(MLDT_RUN, 0xF0u);
}
static int mldt_material(Context *ctx, uint32_t entry) {
    const uint32_t c = ctx->r[0], arg = ctx->r[1], mat = mem_read32(ctx, c + 0x20u);
    uint32_t held = 0u;
    if (mldt_heap(mat) && mat != mem_read32(ctx, c + 0x24u)) {
        const uint32_t colours = mem_read32(ctx, mat + 0x30u), textures = mem_read32(ctx, mat + 0x38u);
        const uint32_t n = mldt_heap(textures) ? mem_read32(ctx, textures + 0x168u) : 0u;
        for (uint32_t i = 0; i < n && n <= 3u; ++i) {
            const uint32_t t = textures + 0x16Cu + i * 0x58u;
            if (!mem_read8(ctx, t + 0x25u)) continue;
            if (mem_read8(ctx, t + 0x24u)) { /* changed: the matrix made as the function does */
                ctx->r[13] -= 0x40u;
                const uint32_t out = ctx->r[13];
                for (uint32_t w = 0; w < 5u; ++w) ctx->vfp[w] = mem_read32(ctx, t + 0x10u + w * 4u);
                ctx->r[1] = mem_read8(ctx, t + 0x0Cu);
                const int ok = mldt_call(ctx, MLDT_TEX_MATRIX, out);
                ctx->r[13] = out + 0x40u;
                if (!ok) return 0;
                for (uint32_t w = 0; w < 12u; ++w) mem_write32(ctx, t + 0x28u + w * 4u, mem_read32(ctx, out + w * 4u));
                mem_write8(ctx, t + 0x24u, 0u);
            }
            mldt_value(ctx, 82u, t + 0x28u, 12u, 0u), ++held;
        }
        if (mldt_heap(colours)) {
            mldt_value(ctx, 82u, colours + 0x24u, 44u, 2u), ++held;
            mldt_value(ctx, 82u, colours + 0xD4u, 11u, 1u), ++held;
        }
    }
    ctx->r[1] = arg;
    g_mldt_in_material = 1u;
    const int ok = mldt_call(ctx, entry, c);
    g_mldt_in_material = 0u;
    while (held--) mldt_value(ctx, 69u, 0u, 0u, 0u);
    return ok;
}
RECOMP_OVERRIDE(0x004ACA1C) {
    const uint32_t lr = ctx->r[14];
    if (g_mldt_draw && !g_mldt_in_material) {
        if (mldt_material(ctx, 0x004ACA1Cu)) RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x004ACA1C));
}
RECOMP_OVERRIDE_IN(HugeBattle, 0x000EF328) {
    const uint32_t lr = ctx->r[14], page = lr & 0xFFFu;
    const uint32_t from = page == 0x864u ? 0x00011864u : page == 0xD20u ? 0x00018D20u : page == 0x270u ? 0x00170270u : 0u;
    if (g_mldt_draw && !g_mldt_in_material && from) {
        if (mldt_material(ctx, lr - from + 0x000EF328u)) RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL_IN(HugeBattle, 0x000EF328));
}

/* A line of text drawn (f_002C1258(text, string), everywhere): where it starts (text +0x5828 and +0x582C) is made there
 * from the place its step gave it, rounded down by f_005F67E8: on its way between the two steps' once rounded, as the
 * help lines running under the menus. Named by the text and the string: one text draws many lines. */
static uint32_t g_mldt_line = 0u, g_mldt_line_round = 0u;
RECOMP_OVERRIDE(0x002C1258) {
    const uint32_t lr = ctx->r[14];
    if (g_mldt_draw && !g_mldt_line) {
        g_mldt_line = (ctx->r[0] ^ ctx->r[1] * 0x9E3779B1u) | 1u;
        const int ok = mldt_call(ctx, 0x002C1258u, ctx->r[0]);
        g_mldt_line = 0u;
        if (ok) RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x002C1258));
}
RECOMP_OVERRIDE(0x005F67E8) {
    const uint32_t lr = ctx->r[14];
    if (g_mldt_line && !g_mldt_line_round && lr >= 0x002C156Cu && lr < 0x002C1694u) {
        const uint32_t at = ctx->r[7] + (lr < 0x002C15BCu ? 0x28u : 0x2Cu);
        g_mldt_line_round = 1u;
        const int ok = mldt_call(ctx, 0x005F67E8u, ctx->r[0]);
        g_mldt_line_round = 0u;
        if (!ok) return;
        mem_write32(ctx, at, ctx->vfp[0]); /* where the function puts it on its return */
        ctx->r[3] = g_mldt_line + (at & 4u);
        mldt_value(ctx, 82u, at, 1u, 0x102u);
        ctx->vfp[0] = mem_read32(ctx, at);
        mldt_value(ctx, 69u, 0u, 0u, 0u);
        RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x005F67E8));
}

/* A battle's panel or picture set up for drawing (f_003309D0(state, piece, ..)): the piece's colours, +0x74 to +0x80,
 * written once a step (the dust and the panels that fade), on their way while the function reads them. It starts with its
 * world matrix, sent just after: known by that one's name, the pieces changing places in their list. */
static uint32_t g_mldt_piece = 0u;
RECOMP_OVERRIDE(0x003309D0) {
    const uint32_t lr = ctx->r[14], r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
    if (g_mldt_draw && !g_mldt_piece && mldt_heap(r1)) {
        ctx->r[3] = mldt_place_name(ctx, r1 & ~1u, r1);
        mldt_value(ctx, 82u, r1 + 0x74u, 4u, 0x101u);
        ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
        g_mldt_piece = 1u;
        const int ok = mldt_call(ctx, 0x003309D0u, r0);
        g_mldt_piece = 0u;
        mldt_value(ctx, 69u, 0u, 0u, 0u);
        if (ok) RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x003309D0));
}

/* A cell written (CellAnime::drawCore(cell, state, where, pattern, ..), the 2D pictures of every screen): its sixteen
 * constant colours, +0x7C, the fades and flashes of the menus, on their way while the function reads them. The same cell
 * drawn many times, its colours set before each: known by its turn in the image. */
static uint32_t g_mldt_cell = 0u;
RECOMP_OVERRIDE(0x00136978) {
    const uint32_t lr = ctx->r[14], r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
    if (g_mldt_draw && !g_mldt_cell) {
        ctx->r[3] = r0;
        mldt_value(ctx, 82u, r0 + 0x7Cu, 16u, 0x101u);
        ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
        g_mldt_cell = 1u;
        const int ok = mldt_call(ctx, 0x00136978u, r0);
        g_mldt_cell = 0u;
        const uint32_t end = ctx->r[0];
        mldt_value(ctx, 69u, 0u, 0u, 0u);
        ctx->r[0] = end;
        if (ok) RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x00136978));
}

/* A point of a plain shape coloured (PrimVtxBuf::vtxClr(buffer, colour), after its vtxPos: the veils of the menus' fades,
 * the credits'): written again for each image in a new place of the buffer, the colour on its way from the step before's
 * of the same point, known by who writes it and where it lies (the buffer's place at +0x137E0). */
RECOMP_OVERRIDE(0x001C914C) {
    const uint32_t lr = ctx->r[14], r0 = ctx->r[0], r1 = ctx->r[1];
    static uint32_t inside = 0u;
    if (g_mldt_draw && !inside) {
        const uint32_t at = mem_read32(ctx, r0 + 0x137E0u);
        uint32_t name = lr;
        for (uint32_t w = 0; w < 3u; ++w) name = (name ^ mem_read32(ctx, at + w * 4u)) * 0x9E3779B1u;
        ctx->r[3] = name | 1u;
        mldt_value(ctx, 82u, r1, 1u, 0x101u);
        ctx->r[1] = r1;
        inside = 1u;
        const int ok = mldt_call(ctx, 0x001C914Cu, r0);
        inside = 0u;
        mldt_value(ctx, 69u, 0u, 0u, 0u);
        if (ok) RETURN_TO(lr);
        return;
    }
    CALL(RECOMP_ORIGINAL(0x001C914C));
}
