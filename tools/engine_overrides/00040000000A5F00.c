#include "overrides.h"
#include <stdlib.h>
#include <string.h>

/*
 * Paper Mario: Sticker Star (EUR, 00040000000A5F00) - engine mode: the game draws every image itself (Super Mario 3D
 * Land's way)
 *
 * Each frame (30 a second, step counter 0x0043E77C), the main loop calls the frame's draw f_00325B94(fw) (each
 * screen's scene into its lists, f_00228814 then its objects' calc for the next one), then the step f_00325EC4(fw), a
 * virtual: each screen's draw f_003232D4 (fw+0x74, two screens, the phase 0x0043E0C8 at 5 meanwhile, then 3), the
 * wait for a refresh (f_0025567C(0x402)), the list of fw's ring ([fw+0x80]: two lists, its index +0x18) bound
 * (f_002ADBE4 the list's id, f_002ADA7C nngxBindCmdlist) and run (nngxRunCmdlist 0x0011E6F8 called at 0x00325FCC), not
 * waited for, the ring turned (f_00323DF0), then the update of each screen (f_00322F28). nngx's state 0x00488D38 (the
 * same code as Mario Tennis Open's for the list); nngxWaitCmdlistDone 0x002ACEC0, nngxClearCmdlist 0x002ACE30.
 * The game's own course shows a draw's picture a step later (the step runs what the frame before left in the list).
 * Here the override of the frame's draw makes every image of the step itself: the frame's draw, the two screens'
 * (f_003232D4), the bound list run, waited for, handed to the host (54: the top picture the transfer made), cleared;
 * the last one is the game's own draw (the matrices noted for the next step). The step's own run is left out (its
 * list emptied): the step's picture comes out a step sooner than the game's own course. The host places each matrix
 * the game sends (nw::gfx's writers 0x0025BA4C..0x0025BBDC, the same as Mario Tennis Open's) where it is at the
 * image's time: by the address it is read from, or, copied on the stack, by its call and its rank in the draw. The
 * smoke and the other nw::gfx particles (f_003144C0's draw) are placed by this override (below).
 * Before (bench-ref/avant-manques/00040000000A5F00.c.avant-redessin): the finished list replayed (mode 3).
 */

enum {
    PMSS_RUN = 0x0011E6F8u, PMSS_SENTINEL = 0x0011E6FCu, PMSS_WAIT = 0x002ACEC0u, PMSS_RUN_LR = 0x00325FD0u,
    PMSS_CLEAR = 0x002ACE30u, PMSS_RING_LIST = 0x002ADBE4u, PMSS_BIND = 0x002ADA7Cu, PMSS_SCREEN_DRAW = 0x003232D4u,
    PMSS_PHASE = 0x0043E0C8u
};

static uint32_t g_pmss_reenter = 0u;
static uint32_t g_pmss_draw = 0u;   /* a draw under way: the matrices sent are the host's to place */
static uint32_t g_pmss_nested = 0u; /* the game's own step called from the override below */
static uint32_t g_pmss_last = 0u;   /* the step's last image (the game's own course) under way */

static inline int pmss_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = PMSS_SENTINEL;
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
        if (ctx->r[15] == PMSS_SENTINEL && !ctx->thumb) {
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
static inline int pmss_call_arm(Context *ctx, uint32_t entry) { return pmss_call_arm_inner(ctx, entry); }

/* Tests only (load any map directly, bench-ref/agent-pmss/tp-carte.py). f_00334F28(field, r1) loads the map the field
 * was asked for: kind +4 (1: through a link), the map's name +0x90, the link it enters by +0x94. A link, loaded from
 * Data/kdm_link_data.bin: 0, n, -1, then map A and its entrance, map B and its entrance, the events; the field enters
 * map A by entrance A. While the last 256 bytes of the game's .bss, never used by it, hold "PMTP" then a map name (+4),
 * that map is loaded instead of the one named at +0x20 of that box (see below for the link it is entered by).
 * Without that word (the game's own run) nothing changes. */
enum { PMSS_TP_BOX = 0x00495F00u, PMSS_TP_MAGIC = 0x50544D50u };

static int pmss_same(Context *ctx, uint32_t a, uint32_t b) {
    uint32_t i = 0u;
    if (!a || !b) return 0;
    while (i < 28u && mem_read8(ctx, a + i) && mem_read8(ctx, a + i) == mem_read8(ctx, b + i)) ++i;
    return i && !mem_read8(ctx, a + i) && !mem_read8(ctx, b + i);
}

RECOMP_OVERRIDE(0x00334F28) {
    const uint32_t f = ctx->r[0];
    if (f && mem_read32(ctx, PMSS_TP_BOX) == PMSS_TP_MAGIC && mem_read8(ctx, PMSS_TP_BOX + 4u) &&
        pmss_same(ctx, mem_read32(ctx, f + 0x90u), PMSS_TP_BOX + 0x20u)) {
        /* entered by no link, or with +0x1C of the box set by the first loaded link whose map A it is (searched near
         * the link the game gave). Some maps want one, some the other: by a link whose enter event (+0x1C) is not one
         * of the map's script (the houses), the field calls a function not found (f_002B30E8 on a null); without a
         * link, World 1's levels go back to the opening */
        uint32_t link = 0u;
        const uint32_t given = mem_read32(ctx, f + 0x94u);
        if (mem_read8(ctx, PMSS_TP_BOX + 0x1Cu) && given >= 0x14000000u)
            for (uint32_t a = given - 0x10000u; a < given + 0x14000u && !link; a += 4u)
                if (mem_read32(ctx, a) == 0xFFFFFFFFu && mem_read32(ctx, a - 8u) == 0u && mem_read32(ctx, a + 4u) >= 0x14000000u &&
                    pmss_same(ctx, mem_read32(ctx, a + 4u), PMSS_TP_BOX + 4u))
                    link = a - 8u;
        mem_write32(ctx, f + 0x90u, link ? mem_read32(ctx, link + 0xCu) : PMSS_TP_BOX + 4u);
        mem_write32(ctx, f + 0x94u, link);
        mem_write32(ctx, f + 0x9Cu, 0u);
        /* the field's fade ([[0x0043E75C]+0x10]): its fade-in started by itself again (+0), which the opening turns
         * off (FIELD_FADE_SET_NEXT_FADE_IN_IGNORE_AUTO_START, f_002D3C14) for the town's own script to start it */
        const uint32_t g = mem_read32(ctx, 0x0043E75Cu);
        const uint32_t fade = g ? mem_read32(ctx, g + 0x10u) : 0u;
        if (fade) mem_write8(ctx, fade, 1u);
    }
    CALL(RECOMP_ORIGINAL(0x00334F28));
}


/* the screens' draw as f_00325EC4 makes it (0x00325F38..0x00325F64) */
static int pmss_draw(Context *ctx, uint32_t fw) {
    mem_write32(ctx, PMSS_PHASE, 5u);
    const uint32_t screens = mem_read32(ctx, fw + 0x74u);
    for (uint32_t i = 0; i < 2u; ++i) {
        ctx->r[0] = mem_read32(ctx, screens + i * 4u);
        if (!pmss_call_arm(ctx, PMSS_SCREEN_DRAW)) return 0;
    }
    mem_write32(ctx, PMSS_PHASE, 3u);
    return 1;
}

static uint32_t g_pmss_gen = 0u; /* the draw's number: the ranks below start again at each */
enum { PMSS_CALLS = 1024 };
static uint32_t g_pmss_call_lr[PMSS_CALLS], g_pmss_call_gen[PMSS_CALLS], g_pmss_call_n[PMSS_CALLS];
/* A matrix copied on the stack has no address of its own: named by the call that sends it, the mesh and the model it is
 * sent for and its rank among theirs in this draw (Mario Tennis Open's way). By the call's rank alone, an object appearing
 * or leaving gave every other another's place for a step: the coloured lights over the map, torn or gone.
 * shortcut: any other call goes by its rank alone, which shifts so (none seen in the tour's maps). */
static uint32_t pmss_stack_name(Context *ctx) {
    uint32_t lr = ctx->r[14];
    const uint32_t sp = ctx->r[13];
    if (lr == 0x003146D0u || lr == 0x003146F8u) /* f_003144C0's r1 and r2, pushed */
        lr ^= mem_read32(ctx, sp + 0x8Cu) * 0x85EBCA77u ^ mem_read32(ctx, sp + 0x90u) * 0xC2B2AE3Du;
    else if (lr == 0x00258880u) /* f_002582C4's: its caller's r4 (the mesh), its r2 */
        lr ^= mem_read32(ctx, sp + 0x134u) * 0x85EBCA77u ^ mem_read32(ctx, sp + 0x130u) * 0xC2B2AE3Du;
    uint32_t h = lr * 2654435761u >> 22;
    for (uint32_t probe = 0; probe < 32u; ++probe, h = (h + 1u) & (PMSS_CALLS - 1u)) {
        if (g_pmss_call_gen[h] != g_pmss_gen) g_pmss_call_gen[h] = g_pmss_gen, g_pmss_call_lr[h] = lr, g_pmss_call_n[h] = 0u;
        else if (g_pmss_call_lr[h] != lr) continue;
        const uint32_t name = (lr * 0x9E3779B1u) ^ (++g_pmss_call_n[h] * 0x85EBCA77u);
        return name ? name : 1u;
    }
    return 0u;
}

/* the image drawn ended: handed to the host (its run waited for before) */
#define PMSS_IMAGE_SHOWN(at) do { \
        ctx->r[12] = 53u; \
        SVC(at, 0xF0u); \
        ctx->r[0] = 7u; /* 7: the top screen's picture the last transfer made, into the host's queue */ \
        ctx->r[12] = 54u; \
        SVC(at, 0xF0u); \
    } while (0)

/* nw::gfx particles (the smoke, f_003144C0's draw): each attribute has two arrays, the step writing one from the
 * other in turn; the object's byte +0x30 says which one is drawn (0: A, 1: B), the other one holds the step before.
 * On an added image the drawn one gets, slot by slot, the step before's value moved to the image's time; a slot
 * born again in the step (its age, attribute 4, back down) keeps its own. Given back once the image is drawn. */
static float g_pmss_alpha = 1.0f;
static uint32_t g_pmss_fw = 0u;
static uint32_t g_pmss_step_run = 0u; /* the step's run to leave out */ /* the frame's framework (its ring at +0x80) */
#define PMSS_SAVED 32768u
static uint32_t g_pmss_saved_at[PMSS_SAVED], g_pmss_saved_word[PMSS_SAVED], g_pmss_saved_n = 0u;
static uint32_t g_pmss_ptcl_obj[64], g_pmss_ptcl_n = 0u; /* the objects placed in this image */

static float pmss_f(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static uint32_t pmss_u(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }

static void pmss_ptcl_place(Context *ctx, uint32_t obj) {
    for (uint32_t i = 0; i < g_pmss_ptcl_n; ++i) if (g_pmss_ptcl_obj[i] == obj) return;
    if (g_pmss_ptcl_n >= 64u) return;
    g_pmss_ptcl_obj[g_pmss_ptcl_n++] = obj;
    const uint32_t side_b = mem_read8(ctx, obj + 0x30u) != 0u, count = mem_read32(ctx, obj + 0x34u);
    if (count == 0u || count > 16u) return;
    uint32_t cap = 0u, age_cur = 0u, age_prev = 0u;
    for (uint32_t pass = 0; pass < 2u; ++pass)
        for (uint32_t e = 0; e < count; ++e) {
            const uint32_t at = obj + 0x38u + e * 28u;
            const uint32_t usage = mem_read32(ctx, at), type = mem_read32(ctx, at + 4u), n = mem_read32(ctx, at + 8u) & 0xFFu;
            const uint32_t a = mem_read32(ctx, at + 12u), b = mem_read32(ctx, at + 16u);
            if (type != 0x1406u || n == 0u || n > 4u || a == 0u || b == 0u || b <= a) continue;
            const uint32_t slots = (b - a) / (4u * n);
            if (pass == 0u) { /* the slots: the position's arrays apart; the age's arrays */
                if (usage == 0u) cap = slots;
                if (usage == 4u && n == 1u) age_cur = side_b ? b : a, age_prev = side_b ? a : b;
                continue;
            }
            if (cap == 0u || cap > 1024u || slots < cap) return;
            const uint32_t cur = side_b ? b : a, prev = side_b ? a : b;
            for (uint32_t k = 0; k < cap; ++k) {
                if (age_cur && pmss_f(mem_read32(ctx, age_cur + k * 4u)) < pmss_f(mem_read32(ctx, age_prev + k * 4u))) continue;
                for (uint32_t c = 0; c < n; ++c) {
                    const uint32_t w = cur + (k * n + c) * 4u, now = mem_read32(ctx, w);
                    const float p = pmss_f(mem_read32(ctx, prev + (k * n + c) * 4u)), q = pmss_f(now);
                    const uint32_t placed = pmss_u(p + (q - p) * g_pmss_alpha);
                    if (placed == now) continue;
                    if (g_pmss_saved_n >= PMSS_SAVED) return;
                    g_pmss_saved_at[g_pmss_saved_n] = w, g_pmss_saved_word[g_pmss_saved_n++] = now;
                    mem_write32(ctx, w, placed);
                }
            }
        }
}

/* the arrays given back, last written first */
static void pmss_ptcl_restore(Context *ctx) {
    while (g_pmss_saved_n) --g_pmss_saved_n, mem_write32(ctx, g_pmss_saved_at[g_pmss_saved_n], g_pmss_saved_word[g_pmss_saved_n]);
    g_pmss_ptcl_n = 0u;
}

RECOMP_OVERRIDE(0x003144C0) {
    if (g_pmss_draw && g_pmss_alpha < 1.0f) {
        const uint32_t list = mem_read32(ctx, ctx->r[2] + 0x240u);
        const uint32_t obj = list ? mem_read32(ctx, list + mem_read32(ctx, ctx->r[1] + 0x18u) * 4u) : 0u;
        if (obj) pmss_ptcl_place(ctx, obj);
    }
    CALL(RECOMP_ORIGINAL(0x003144C0));
}

/* the frame's draw (f_00325B94, called by the main loop before the step): K images a step */
/* f_003135A0(owner) draws what the step queued with f_0027327C (the battle's shadows, ...): its count +0x7600 and its
 * two items +0x7604, +0x7608, emptied as it draws them; the step's later images would have none (the shadows only on
 * the first). The owner is noted here; the queue is read before a step's first image and put back before each of the
 * others: each draws it, the last empties it as the game's own course does. */
static uint32_t g_pmss_queue_owner = 0u;

RECOMP_OVERRIDE(0x003135A0) {
    g_pmss_queue_owner = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x003135A0));
}

RECOMP_OVERRIDE(0x00325B94) {
    const uint32_t fw = ctx->r[0], saved_lr = ctx->r[14];
    pmss_ptcl_restore(ctx); /* (none left but by an image cut short) */
    g_pmss_fw = fw;
    if (g_pmss_nested) {
        CALL(RECOMP_ORIGINAL(0x00325B94));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00325B94u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    if (!enabled) {
        ctx->r[0] = fw, ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00325B94));
        return;
    }
    uint32_t keep[9]; /* r4-r11 and sp of the caller */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];

    ctx->r[0] = 2u; /* 2: one image per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u;
    SVC(0x00325B94u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
    SVC(0x00325B94u, 0xF0u);

    /* each image, the step's last one (the game's own draw, the matrices noted for the next step) too: drawn, sent
     * (as the step does, 0x00325F38..0x00325FE8, without its waits and counters), run, waited for, handed to the host */
    const uint32_t queue_owner = g_pmss_queue_owner;
    uint32_t queue[3] = {0u, 0u, 0u};
    for (uint32_t w = 0; queue_owner && w < 3u; ++w) queue[w] = mem_read32(ctx, queue_owner + 0x7600u + w * 4u);
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        const uint32_t last = sub + 1u == sub_count;
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00325B94u, 0xF0u);
        g_pmss_alpha = pmss_f(ctx->r[0]);
        if (sub && queue_owner && queue_owner == g_pmss_queue_owner)
            for (uint32_t w = 0; w < 3u; ++w) mem_write32(ctx, queue_owner + 0x7600u + w * 4u, queue[w]);
        ++g_pmss_gen, g_pmss_draw = 1u, g_pmss_last = last, g_pmss_nested = 1u;
        ctx->r[0] = fw;
        int ok = pmss_call_arm(ctx, 0x00325B94u);
        g_pmss_nested = 0u;
        if (ok) ok = pmss_draw(ctx, fw);
        g_pmss_draw = 0u, g_pmss_last = 0u;
        const uint32_t ring = mem_read32(ctx, fw + 0x80u);
        if (ok) {
            ctx->r[0] = ring, ctx->r[1] = 0u;
            ok = pmss_call_arm(ctx, PMSS_RING_LIST);
        }
        if (ok) ok = pmss_call_arm(ctx, PMSS_BIND);
        g_pmss_reenter = 1u;
        if (ok) ok = pmss_call_arm(ctx, PMSS_RUN);
        g_pmss_reenter = 0u;
        if (ok) ok = pmss_call_arm(ctx, PMSS_WAIT);
        pmss_ptcl_restore(ctx);
        if (!ok) return;
        PMSS_IMAGE_SHOWN(0x00325B94u);
        if (!pmss_call_arm(ctx, PMSS_CLEAR)) return;
        ctx->r[0] = 0u;
        if (!pmss_call_arm(ctx, PMSS_BIND)) return;
        if (last) break;
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x00325B94u, 0xF0u);
        if (ctx->r[2]) sub = sub_count - 2u;
    }
    g_pmss_step_run = 1u; /* the step's own run: none (what it would run was this frame's, run above) */
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist() of the step (0x00325FD0): the ring's list as the frame before left it, a step behind on its own (the
 * picture of a draw came out a step later). Every image of the frame was run by the override above: the list emptied
 * instead of run. */
RECOMP_OVERRIDE(0x0011E6F8) {
    if (g_pmss_reenter || !g_pmss_step_run || ctx->r[14] != PMSS_RUN_LR) {
        CALL(RECOMP_ORIGINAL(0x0011E6F8));
        return;
    }
    g_pmss_step_run = 0u;
    const uint32_t saved_lr = ctx->r[14];
    uint32_t keep[9];
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];
    if (!pmss_call_arm(ctx, PMSS_CLEAR)) return;
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}

/* nw::gfx's writers of a matrix into the list (Mario Tennis Open's natives): given to the host while a draw is under way */
RECOMP_OVERRIDE(0x0025BB0C) {
    if (g_pmss_draw) {
        const uint32_t from = ctx->r[1];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? pmss_stack_name(ctx) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 21u;
        SVC(0x0025BB0Cu, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0025BB0C));
}

RECOMP_OVERRIDE(0x0025BB90) {
    if (g_pmss_draw) {
        ctx->r[12] = 22u;
        SVC(0x0025BB90u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0025BB90));
}

RECOMP_OVERRIDE(0x0025BBDC) {
    if (g_pmss_draw) {
        ctx->r[12] = 23u;
        SVC(0x0025BBDCu, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0025BBDC));
}

RECOMP_OVERRIDE(0x0025BAD4) {
    if (g_pmss_draw) {
        const uint32_t from = ctx->r[1]; /* a copy on the stack (f_003144C0's bubbles): named as for 0x0025BB0C */
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? pmss_stack_name(ctx) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 78u : 27u;
        SVC(0x0025BAD4u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0025BAD4));
}

RECOMP_OVERRIDE(0x0025BA4C) {
    if (g_pmss_draw) {
        ctx->r[12] = 28u;
        SVC(0x0025BA4Cu, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0025BA4C));
}
