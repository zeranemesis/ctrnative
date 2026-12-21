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
 * The Legend of Zelda: Tri Force Heroes (EUR, 0004000000177000) - the game draws every image itself (Super Mario 3D
 * Land's way), as A Link Between Worlds (00040000000EC400.c, which says how): the same framework and libraries, at
 * other addresses. procFrame_ f_0025E4CC: the game (vt+0x6C, f_00519F20), the draw (vt+0x68, f_0025F0D0), the wait for
 * the list before and the swap (vt+0x78, f_0025E650), the wait for the display (vt+0x7C, f_0025E738), the list's run
 * (nngxRunCmdlist 0x00620FD4 called at 0x0025E5CC). fw+0x176: no bottom screen, +0x177: its swap left out.
 * Before (bench-ref/avant-manques/0004000000177000.c.avant-redessin): the finished command list replayed.
 */

enum { TFH_G_NNGX = 0x007CB7F0u, TFH_RUN = 0x00620FD4u, TFH_SENTINEL = 0x00620FD8u, TFH_WAIT = 0x006213D8u };

static uint32_t g_tfh_shown = 0u; /* the step's pictures were drawn, run and shown by its procDraw_ */

static inline int tfh_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = TFH_SENTINEL;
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
        if (ctx->r[15] == TFH_SENTINEL && !ctx->thumb) {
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
static inline int tfh_call_arm(Context *ctx, uint32_t entry) { return tfh_call_arm_inner(ctx, entry); }

static uint32_t g_tfh_draw = 0u; /* the game draws an image: the matrices it sends are the host's to place */
static uint32_t g_tfh_gen = 0u;  /* the image's number: the ranks below start again at each */

/* A matrix sent from a copy on the stack has no address of its own: named by the call that sends it (its return
 * address) and its rank among that call's in this image, the same each step as the game draws in the same order.
 * shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
enum { TFH_CALLS = 64 };
static uint32_t tfh_stack_name(uint32_t lr) {
    static uint32_t at[TFH_CALLS], gen[TFH_CALLS], n[TFH_CALLS];
    for (uint32_t h = 0; h < TFH_CALLS; ++h) {
        if (at[h] && at[h] != lr) continue;
        if (gen[h] != g_tfh_gen) at[h] = lr, gen[h] = g_tfh_gen, n[h] = 0u;
        return ((lr * 0x9E3779B1u) ^ (++n[h] * 0x85EBCA77u)) | 1u;
    }
    return 0u;
}

/* every matrix the game draws with goes through these two: (r0 = where in the list, r1 = the matrix, r2 = the header) */
RECOMP_OVERRIDE(0x0012F4A4) { /* 3x4 */
    if (g_tfh_draw && ctx->r[14] != 0x005C15B0u) {
        const uint32_t from = ctx->r[1], r3 = ctx->r[3];
        /* sent at 0x002147B8 for the object in r4 (the arrows over a totem), named by it: by rank, one that went gave the
         * others its place for a step */
        const uint32_t key = from - (ctx->r[13] - 0x20000u) >= 0x40000u ? 0u
                           : ctx->r[14] == 0x002147BCu ? (ctx->r[4] * 0x85EBCA77u) | 1u : tfh_stack_name(ctx->r[14]);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x0012F4A4u, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0012F4A4));
}

RECOMP_OVERRIDE(0x0012F4E0) { /* 4x4 */
    if (g_tfh_draw) {
        ctx->r[12] = 22u;
        SVC(0x0012F4E0u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0012F4E0));
}

/* a framework call in which the thread stopped gives 0: the override returns at once */
#define TFH_ARM(entry) do { if (!tfh_call_arm(ctx, (entry))) return; } while (0)

/* What else a model sends, read in place: the host puts it on its way between the two steps in the game's memory while
 * the sender reads it, and back after (natives 68 and 82, ended by 69), followed by that address */
static void tfh_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1, uint32_t r2) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = lr;
    ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
}

/* f_005C12B4, a model's bones (r0 = the shape: its groups at +0x10, +0x14 of them, 0x34 bytes each; r2 = the model, its
 * bones at +0x14): sent by the rest place (a group's bit 0), copied as they are (bit 1) or alone. All of them put on their
 * way around the call, each once; the lone one's send (below) then takes it as it lies. */
RECOMP_OVERRIDE(0x005C12B4) {
    const uint32_t back = ctx->r[14], shape = ctx->r[0], bones = mem_read32(ctx, ctx->r[2] + 0x14u);
    if (!g_tfh_draw || back == TFH_SENTINEL || !bones) {
        CALL(RECOMP_ORIGINAL(0x005C12B4));
        return;
    }
    uint32_t seen[32] = {0}, placed = 0u, group = mem_read32(ctx, shape + 0x10u);
    for (uint32_t g = mem_read32(ctx, shape + 0x14u); g; --g, group += 0x34u) {
        const uint32_t many = mem_read8(ctx, group) & 3u ? mem_read16(ctx, group + 2u) : 1u;
        for (uint32_t k = 0; k < many; ++k) {
            const uint32_t bone = mem_read16(ctx, group + 4u + k * 2u);
            if (bone >= 1024u || (seen[bone >> 5] >> (bone & 31u) & 1u)) continue;
            seen[bone >> 5] |= 1u << (bone & 31u);
            tfh_host(ctx, 68u, 25u, 3u, bones + bone * 0x30u), ++placed;
        }
    }
    const int sent = tfh_call_arm(ctx, 0x005C12B4u);
    while (placed--) tfh_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    RETURN_TO(back);
}

/* (r0 = where, r1 = register, r2 = vec4s, r3 = how many): for f_005BDE40, a material's texture matrices (the water) */
RECOMP_OVERRIDE(0x003AADDC) {
    const uint32_t back = ctx->r[14];
    if (!g_tfh_draw || back != 0x005BE010u) {
        CALL(RECOMP_ORIGINAL(0x003AADDC));
        return;
    }
    tfh_host(ctx, 82u, ctx->r[2], ctx->r[3] * 4u, 0u);
    const int sent = tfh_call_arm(ctx, 0x003AADDCu);
    tfh_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    RETURN_TO(back);
}

/* a material's values that change (r2 = the material): its colours at +0x24, the last the blending's at +0x54 */
RECOMP_OVERRIDE(0x005BDE40) {
    const uint32_t back = ctx->r[14];
    if (!g_tfh_draw || back == TFH_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x005BDE40));
        return;
    }
    tfh_host(ctx, 82u, ctx->r[2] + 0x24u, 13u, 1u);
    const int sent = tfh_call_arm(ctx, 0x005BDE40u);
    tfh_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    RETURN_TO(back);
}

/* the effects' view (r1 = where, r2 = the view by the projection, r3 = the view, sp+0 the eye's place) */
RECOMP_OVERRIDE(0x004C6CB0) {
    const uint32_t back = ctx->r[14];
    if (!g_tfh_draw || back == TFH_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x004C6CB0));
        return;
    }
    tfh_host(ctx, 68u, 85u, 4u, ctx->r[2]), tfh_host(ctx, 68u, 89u, 3u, ctx->r[3]);
    const int sent = tfh_call_arm(ctx, 0x004C6CB0u);
    tfh_host(ctx, 69u, 0u, 0u, 0u), tfh_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    RETURN_TO(back);
}

/* a 2D pane drawn (r1), by its kind: its matrix is at +0x48, its opacity at +0x46 */
static int tfh_pane(Context *ctx, uint32_t entry) { /* 0: not an image's, or this override's own call below */
    const uint32_t back = ctx->r[14], a0 = ctx->r[0], pane = ctx->r[1];
    if (!g_tfh_draw || back == TFH_SENTINEL) return 0;
    ctx->r[0] = pane, ctx->r[1] = 2u, ctx->r[2] = 0x48u, ctx->r[3] = 0x46u;
    ctx->r[12] = 64u;
    ctx->host->svc(ctx, 0xF0u);
    tfh_host(ctx, 82u, pane + 0x3Cu, 2u, 2u); /* its size: a message box opening */
    ctx->r[0] = a0, ctx->r[1] = pane;
    const int drawn = tfh_call_arm(ctx, entry);
    const uint32_t result = ctx->r[0];
    tfh_host(ctx, 69u, 0u, 0u, 0u);
    ctx->r[12] = 65u;
    ctx->host->svc(ctx, 0xF0u);
    if (drawn) ctx->r[0] = result, ctx->r[14] = back, ctx->r[15] = back & ~1u, ctx->thumb = back & 1u;
    return 1;
}
RECOMP_OVERRIDE(0x004D8E94) { /* a picture */
    if (!tfh_pane(ctx, 0x004D8E94u)) CALL(RECOMP_ORIGINAL(0x004D8E94));
}
RECOMP_OVERRIDE(0x004D8EEC) { /* a text */
    if (!tfh_pane(ctx, 0x004D8EECu)) CALL(RECOMP_ORIGINAL(0x004D8EEC));
}
RECOMP_OVERRIDE(0x004D8F44) { /* a window */
    if (!tfh_pane(ctx, 0x004D8F44u)) CALL(RECOMP_ORIGINAL(0x004D8F44));
}
/* the same three of the library's other drawer */
RECOMP_OVERRIDE(0x005097E8) {
    if (!tfh_pane(ctx, 0x005097E8u)) CALL(RECOMP_ORIGINAL(0x005097E8));
}
RECOMP_OVERRIDE(0x00509840) {
    if (!tfh_pane(ctx, 0x00509840u)) CALL(RECOMP_ORIGINAL(0x00509840));
}
RECOMP_OVERRIDE(0x00509898) {
    if (!tfh_pane(ctx, 0x00509898u)) CALL(RECOMP_ORIGINAL(0x00509898));
}

/* (r1 = the list, r2 = what to draw): a quad of the game's own drawer (the players' words over their heads), its view at
 * +8, its matrix at +0xC */
RECOMP_OVERRIDE(0x004FB6C0) {
    const uint32_t back = ctx->r[14], what = ctx->r[2];
    if (!g_tfh_draw || back == TFH_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x004FB6C0));
        return;
    }
    /* a matrix on the stack goes by what it draws (its texture, the text in r4), not by its rank: a text that goes away
     * would give the next one its place */
    ctx->r[14] = mem_read32(ctx, what) ^ (back == 0x0015072Cu ? ctx->r[4] * 0x9E3779B1u : 0u);
    uint32_t placed = 0u;
    for (uint32_t at = what + 8u; at <= what + 12u; at += 4u) {
        const uint32_t matrix = mem_read32(ctx, at);
        if (matrix) tfh_host(ctx, 68u, 32u, 3u, matrix), ++placed;
    }
    ctx->r[14] = back;
    const int sent = tfh_call_arm(ctx, 0x004FB6C0u);
    const uint32_t result = ctx->r[0];
    while (placed--) tfh_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    ctx->r[0] = result;
    RETURN_TO(back);
}

/* the display buffers this image was transferred into (slot fw+0x124) bound and swapped, as f_0025E650 does at the
 * next step (0x0025E6B4): the display's format is the picture's (the title screen changes it). Between two steps
 * nngx's own count of its swaps is left as it was */
static int tfh_swap(Context *ctx, uint32_t fw, uint32_t is_last) {
    const uint32_t slot = fw + mem_read32(ctx, fw + 0x124u) * 4u, top_only = mem_read8(ctx, fw + 0x177u);
    const uint32_t bound[3][2] = {{0x400u, 0x130u}, {0x410u, 0x15Cu}, {0x401u, 0x13Cu}};
    const uint32_t swap0 = mem_read32(ctx, TFH_G_NNGX + 0x14Cu), swap1 = mem_read32(ctx, TFH_G_NNGX + 0x150u);
    for (uint32_t i = 0; i < (top_only ? 2u : 3u); ++i) {
        ctx->r[0] = bound[i][0];
        if (!tfh_call_arm(ctx, 0x0010ACC4u)) return 0; /* nngxActiveDisplay */
        ctx->r[0] = mem_read32(ctx, slot + bound[i][1]);
        if (!tfh_call_arm(ctx, 0x0010AD50u)) return 0; /* nngxBindDisplaybuffer */
    }
    ctx->r[0] = top_only ? 0x400u : 0x402u;
    if (!tfh_call_arm(ctx, 0x006210ECu)) return 0; /* nngxSwapBuffers */
    if (!is_last) mem_write32(ctx, TFH_G_NNGX + 0x14Cu, swap0), mem_write32(ctx, TFH_G_NNGX + 0x150u, swap1);
    return 1;
}

/* procDraw_(r0 = the framework), called by procFrame_ only (0x0025E520): the left eye, the right eye, the bottom screen,
 * each scene drawn then transferred into the display buffers of the slot fw+0x124 */
RECOMP_OVERRIDE(0x0025F0D0) {
    const uint32_t fw = ctx->r[0], saved_lr = ctx->r[14];
    if (saved_lr != 0x0025E524u) { /* this override's own calls below */
        CALL(RECOMP_ORIGINAL(0x0025F0D0));
        return;
    }
    const uint32_t cl = mem_read32(ctx, TFH_G_NNGX + 0x9Cu);
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0025F0D0u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    g_tfh_shown = 0u;
    if (!enabled || !cl || (int32_t)mem_read32(ctx, fw + 0x14Cu) <= 0) { /* off, or booting */
        ctx->r[0] = fw, ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0025F0D0));
        return;
    }
    ctx->r[0] = 12u; /* the game draws every image, one per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u;
    SVC(0x0025F0D0u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    if (!ctrn_bottom_every()) {
        ctx->r[12] = 75u; /* the host shows the last bottom picture made */
        SVC(0x0025F0D0u, 0xF0u);
    }
    for (uint32_t sub = 0; sub < count; ++sub) {
        ++g_tfh_gen;
        ctx->r[0] = sub, ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x0025F0D0u, 0xF0u);
        const uint32_t is_last = ctx->r[1];
        /* the bottom screen left out as the game itself does (fw+0x176) */
        const uint8_t no_bottom = mem_read8(ctx, fw + 0x176u);
        if (!is_last && !ctrn_bottom_every()) mem_write8(ctx, fw + 0x176u, 1u);
        ctx->r[0] = fw;
        g_tfh_draw = 1u;
        const int drawn = tfh_call_arm(ctx, 0x0025F0D0u);
        g_tfh_draw = 0u;
        mem_write8(ctx, fw + 0x176u, no_bottom);
        if (!drawn) return;
        /* sent as procFrame_ does (0x0025E5B8): its commands flushed, the list run; then waited for and emptied */
        TFH_ARM(0x0011C6F0u);
        const uint32_t size = ctx->r[0];
        TFH_ARM(0x0012AB20u);
        ctx->r[1] = size;
        TFH_ARM(0x00621284u);
        TFH_ARM(TFH_RUN);
        TFH_ARM(TFH_WAIT);
        ctx->r[12] = 53u; /* after the run: the host reads the step's own list in its image */
        SVC(0x0025F0D0u, 0xF0u);
        TFH_ARM(0x00621094u); /* as 0x0025E690, the wait's end */
        TFH_ARM(0x0062077Cu); /* nngxClearCmdlist */
        if (!tfh_swap(ctx, fw, is_last)) return;
        ctx->r[0] = 5u; /* the image just swapped in, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x0025F0D0u, 0xF0u);
        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x0025F0D0u, 0xF0u);
            if (ctx->r[2] && sub + 1u < count - 1u) sub = count - 2u;
        }
    }
    g_tfh_shown = 1u;
    ctx->r[4] = fw;
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist() at the step's end (0x0025E5CC): its images ran above, nothing left but what calc wrote */
RECOMP_OVERRIDE(0x00620FD4) {
    const uint32_t cl = mem_read32(ctx, TFH_G_NNGX + 0x9Cu);
    if (g_tfh_shown && ctx->r[14] == 0x0025E5D0u && cl && !mem_read32(ctx, cl + 0x20u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00620FD4));
}

/* nngxSwapBuffers(r0 = displays): f_0025E650's left out when the step's pictures were shown above */
RECOMP_OVERRIDE(0x006210EC) {
    if (g_tfh_shown && ctx->r[14] == 0x0025E704u) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x006210EC));
}

/* the right eye's scene, its clear and its transfer (in procDraw_): not drawn while the console's 3D slider is at 0 */
static int tfh_no_right_eye(Context *ctx) { return g_tfh_draw && !(mem_read32(ctx, 0x1FF81080u) & 0x7FFFFFFFu); }
RECOMP_OVERRIDE(0x00513074) {
    if (ctx->r[14] == 0x0025F190u && tfh_no_right_eye(ctx)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00513074));
}
RECOMP_OVERRIDE(0x00519CBC) {
    if (ctx->r[14] == 0x0025F188u && tfh_no_right_eye(ctx)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00519CBC));
}
RECOMP_OVERRIDE(0x0051C258) {
    if (tfh_no_right_eye(ctx)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0051C258));
}

/* A test's warp (bench-ref/agent-tfh/tour.py): the input script writes the game's own course request R = *(G+0x1C),
 * G = *(0x00701F50) (u32 course, u16 stage, then 0x7E57, a mark the game never writes there); here, once a step, the
 * mark is cleared and the game's changeScene f_0053948C(G, 1) called, as f_002003E0 does after its request. Kept while
 * the game refuses (it returns 0 during a change already under way). Nothing happens without the mark. */
static void tfh_test_warp(Context *ctx) {
    const uint32_t g = mem_read32(ctx, 0x00701F50u);
    const uint32_t req = g ? mem_read32(ctx, g + 0x1Cu) : 0u;
    if (!req || (mem_read32(ctx, req + 4u) >> 16) != 0x7E57u) return;
    uint32_t saved[4] = {ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]};
    const uint32_t lr = ctx->r[14], r12 = ctx->r[12];
    ctx->r[0] = g;
    ctx->r[1] = 1u;
    const int ok = tfh_call_arm(ctx, 0x0053948Cu);
    if (ok && ctx->r[0]) mem_write32(ctx, req + 4u, mem_read32(ctx, req + 4u) & 0xFFFFu);
    for (int i = 0; i < 4; ++i) ctx->r[i] = saved[i];
    ctx->r[14] = lr, ctx->r[12] = r12;
}

/* f_0025E738 (vt+0x7C, before the list's run): waits until the display's refresh count (nngx +0x154, the top
 * screen's) has moved fw+0x70 refreshes past the one it kept last (fw+0xA0). In engine mode the host is told first
 * (native 74) that the game goes to wait: the refresh it held back for the step's last image may come. */
RECOMP_OVERRIDE(0x0025E738) {
    tfh_test_warp(ctx);
    if (ctx->exit) return;
    if (g_tfh_shown) {
        const uint32_t fw = ctx->r[0];
        const uint32_t counted = mem_read32(ctx, TFH_G_NNGX + 0x154u) - mem_read32(ctx, fw + 0xA0u);
        ctx->r[0] = (int32_t)counted > 0 ? counted : 0u;
        ctx->r[1] = mem_read32(ctx, fw + 0x70u);
        ctx->r[12] = 74u;
        SVC(0x0025E738u, 0xF0u);
        ctx->r[0] = fw;
    }
    CALL(RECOMP_ORIGINAL(0x0025E738));
}

/* the effects' draw f_0033E528: its call to the list its step wrote (r2 where, r3 bytes) */
RECOMP_OVERRIDE(0x003AB0A0) {
    if (g_tfh_draw && ctx->r[14] == 0x0033E750u) {
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r12 = ctx->r[12];
        ctx->r[0] = ctx->r[2], ctx->r[1] = ctx->r[3];
        ctx->r[12] = 83u;
        SVC(0x003AB0A0u, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = r12;
    }
    CALL(RECOMP_ORIGINAL(0x003AB0A0));
}
