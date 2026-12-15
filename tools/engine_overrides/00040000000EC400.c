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
 * The Legend of Zelda: A Link Between Worlds (EUR, 00040000000EC400) - the game draws every image itself (Super Mario
 * 3D Land's way)
 *
 * sead's GameFrameworkCtr (60 steps a second): procFrame_ f_0032243C(fw) runs the game (vt+0x6C, f_00323140), draws
 * (vt+0x68, f_0032315C: the left eye, the right eye, the bottom screen, each transferred into the display buffers of the
 * slot fw+0x124), then (vt+0x78, f_00322578) waits for the list before, binds the slot (fw+0x124 + 2) % 3 and swaps
 * (nngxSwapBuffers 0x00601630 called at 0x0032262C), waits for the display (vt+0x7C, f_0032285C) and runs the step's
 * list (nngxRunCmdlist 0x00601368 called at 0x003224F8, not waited for).
 * Here its draw runs once per image shown, right after the game's step: each image drawn, its list run and waited for,
 * its buffers swapped in and handed to the host's queue. The host places each matrix the game sends (all go through
 * f_001150CC, 3x4, and f_00115108, 4x4) where it is at the image's time, followed by the address the game reads it
 * from; so are the bones, the texture matrices and colours of the materials, the effects' view and the 2D panes, put on
 * their way where the game reads them.
 * The step's last image is the game's own, to the pixel. The list's run and the swap at the step's end are then
 * left out. nngx: its state 0x0079CAB8, the list's next place 0x00715480.
 * Before (bench-ref/avant-manques/00040000000EC400.c.avant-redessin): the finished command list replayed with its
 * matrices paired by rank, which mixed objects up when one appeared (the grass gone for a whole step, blue ground).
 */

enum { ALBW_G_NNGX = 0x0079CAB8u, ALBW_RUN = 0x00601368u, ALBW_SENTINEL = 0x0060136Cu, ALBW_WAIT = 0x006017C8u };

static uint32_t g_albw_shown = 0u; /* the step's pictures were drawn, run and shown by its procDraw_ */

static inline int albw_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = ALBW_SENTINEL;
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
        if (ctx->r[15] == ALBW_SENTINEL && !ctx->thumb) {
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
static inline int albw_call_arm(Context *ctx, uint32_t entry) { return albw_call_arm_inner(ctx, entry); }

static uint32_t g_albw_draw = 0u; /* the game draws an image: the matrices it sends are the host's to place */
static uint32_t g_albw_gen = 0u;  /* the image's number: the ranks below start again at each */

/* A matrix sent from a copy on the stack has no address of its own: named by the call that sends it (its return
 * address) and its rank among that call's in this image, the same each step as the game draws in the same order.
 * shortcut: an object appearing or leaving shifts the ranks of its call site for that step. */
enum { ALBW_CALLS = 64 };
static uint32_t albw_stack_name(uint32_t lr) {
    static uint32_t at[ALBW_CALLS], gen[ALBW_CALLS], n[ALBW_CALLS];
    for (uint32_t h = 0; h < ALBW_CALLS; ++h) {
        if (at[h] && at[h] != lr) continue;
        if (gen[h] != g_albw_gen) at[h] = lr, gen[h] = g_albw_gen, n[h] = 0u;
        return ((lr * 0x9E3779B1u) ^ (++n[h] * 0x85EBCA77u)) | 1u;
    }
    return 0u;
}

/* every matrix the game draws with goes through these two: (r0 = where in the list, r1 = the matrix, r2 = the header) */
RECOMP_OVERRIDE(0x001150CC) { /* 3x4 */
    if (g_albw_draw && ctx->r[14] != 0x005686A4u) {
        const uint32_t from = ctx->r[1], r3 = ctx->r[3];
        const uint32_t key = from - (ctx->r[13] - 0x20000u) < 0x40000u ? albw_stack_name(ctx->r[14]) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x001150CCu, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x001150CC));
}

RECOMP_OVERRIDE(0x00115108) { /* 4x4 */
    if (g_albw_draw) {
        ctx->r[12] = 22u;
        SVC(0x00115108u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00115108));
}

/* a framework call in which the thread stopped gives 0: the override returns at once */
#define ALBW_ARM(entry) do { if (!albw_call_arm(ctx, (entry))) return; } while (0)

/* What else a model sends, read in place: the host puts it on its way between the two steps in the game's memory while
 * the sender reads it, and back after (natives 68 and 82, ended by 69), followed by that address */
static void albw_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1, uint32_t r2) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = lr;
    ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
}

/* f_005683A8, a model's bones (r0 = the shape: its groups at +0x10, +0x14 of them, 0x34 bytes each; r2 = the model, its
 * bones at +0x14): sent by the rest place (a group's bit 0), copied as they are (bit 1) or alone. All of them put on their
 * way around the call, each once; the lone one's send (below) then takes it as it lies. */
RECOMP_OVERRIDE(0x005683A8) {
    const uint32_t back = ctx->r[14], shape = ctx->r[0], bones = mem_read32(ctx, ctx->r[2] + 0x14u);
    if (!g_albw_draw || back == ALBW_SENTINEL || !bones) {
        CALL(RECOMP_ORIGINAL(0x005683A8));
        return;
    }
    uint32_t seen[32] = {0}, placed = 0u, group = mem_read32(ctx, shape + 0x10u);
    for (uint32_t g = mem_read32(ctx, shape + 0x14u); g; --g, group += 0x34u) {
        const uint32_t many = mem_read8(ctx, group) & 3u ? mem_read16(ctx, group + 2u) : 1u;
        for (uint32_t k = 0; k < many; ++k) {
            const uint32_t bone = mem_read16(ctx, group + 4u + k * 2u);
            if (bone >= 1024u || (seen[bone >> 5] >> (bone & 31u) & 1u)) continue;
            seen[bone >> 5] |= 1u << (bone & 31u);
            albw_host(ctx, 68u, 25u, 3u, bones + bone * 0x30u), ++placed;
        }
    }
    const int sent = albw_call_arm(ctx, 0x005683A8u);
    while (placed--) albw_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    RETURN_TO(back);
}

/* (r0 = where, r1 = register, r2 = vec4s, r3 = how many): for f_005651DC, a material's texture matrices (the water) */
RECOMP_OVERRIDE(0x003CBE60) {
    const uint32_t back = ctx->r[14];
    if (!g_albw_draw || back != 0x00565364u) {
        CALL(RECOMP_ORIGINAL(0x003CBE60));
        return;
    }
    albw_host(ctx, 82u, ctx->r[2], ctx->r[3] * 4u, 0u);
    const int sent = albw_call_arm(ctx, 0x003CBE60u);
    albw_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    RETURN_TO(back);
}

/* a material's values that change (r2 = the material): its colours at +0x24, the last the blending's at +0x50 */
RECOMP_OVERRIDE(0x005651DC) {
    const uint32_t back = ctx->r[14];
    if (!g_albw_draw || back == ALBW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x005651DC));
        return;
    }
    albw_host(ctx, 82u, ctx->r[2] + 0x24u, 12u, 1u);
    const int sent = albw_call_arm(ctx, 0x005651DCu);
    albw_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    RETURN_TO(back);
}

/* the effects' view (r1 = where, r2 = the view by the projection, r3 = the view, sp+0 the eye's place) */
RECOMP_OVERRIDE(0x003EF0D8) {
    const uint32_t back = ctx->r[14];
    if (!g_albw_draw || back == ALBW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x003EF0D8));
        return;
    }
    albw_host(ctx, 68u, 85u, 4u, ctx->r[2]), albw_host(ctx, 68u, 89u, 3u, ctx->r[3]);
    const int sent = albw_call_arm(ctx, 0x003EF0D8u);
    albw_host(ctx, 69u, 0u, 0u, 0u), albw_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    RETURN_TO(back);
}

/* a 2D pane drawn (r1), by its kind: its matrix is at +0x48, its opacity at +0x46 */
static int albw_pane(Context *ctx, uint32_t entry) { /* 0: not an image's, or this override's own call below */
    const uint32_t back = ctx->r[14], a0 = ctx->r[0], pane = ctx->r[1];
    if (!g_albw_draw || back == ALBW_SENTINEL) return 0;
    ctx->r[0] = pane, ctx->r[1] = 2u, ctx->r[2] = 0x48u, ctx->r[3] = 0x46u;
    ctx->r[12] = 64u;
    ctx->host->svc(ctx, 0xF0u);
    albw_host(ctx, 82u, pane + 0x3Cu, 2u, 2u); /* its size: a message box opening */
    ctx->r[0] = a0, ctx->r[1] = pane;
    const int drawn = albw_call_arm(ctx, entry);
    const uint32_t result = ctx->r[0];
    albw_host(ctx, 69u, 0u, 0u, 0u);
    ctx->r[12] = 65u;
    ctx->host->svc(ctx, 0xF0u);
    if (drawn) ctx->r[0] = result, ctx->r[14] = back, ctx->r[15] = back & ~1u, ctx->thumb = back & 1u;
    return 1;
}
RECOMP_OVERRIDE(0x00437224) { /* a picture */
    if (!albw_pane(ctx, 0x00437224u)) CALL(RECOMP_ORIGINAL(0x00437224));
}
RECOMP_OVERRIDE(0x0043727C) { /* a text */
    if (!albw_pane(ctx, 0x0043727Cu)) CALL(RECOMP_ORIGINAL(0x0043727C));
}
RECOMP_OVERRIDE(0x004372D4) { /* a window */
    if (!albw_pane(ctx, 0x004372D4u)) CALL(RECOMP_ORIGINAL(0x004372D4));
}
/* the same three of the library's other drawer */
RECOMP_OVERRIDE(0x003FF5B8) {
    if (!albw_pane(ctx, 0x003FF5B8u)) CALL(RECOMP_ORIGINAL(0x003FF5B8));
}
RECOMP_OVERRIDE(0x003FF610) {
    if (!albw_pane(ctx, 0x003FF610u)) CALL(RECOMP_ORIGINAL(0x003FF610));
}
RECOMP_OVERRIDE(0x003FF668) {
    if (!albw_pane(ctx, 0x003FF668u)) CALL(RECOMP_ORIGINAL(0x003FF668));
}

/* (r1 = the list, r2 = what to draw): a quad of the game's own drawer (Triforce Heroes' words over the heads), its view at
 * +8, its matrix at +0xC */
RECOMP_OVERRIDE(0x0041F950) {
    const uint32_t back = ctx->r[14], what = ctx->r[2];
    if (!g_albw_draw || back == ALBW_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x0041F950));
        return;
    }
    /* a matrix on the stack goes by what it draws (its texture, the text in r4), not by its rank: a text that goes away
     * would give the next one its place */
    ctx->r[14] = mem_read32(ctx, what);
    uint32_t placed = 0u;
    for (uint32_t at = what + 8u; at <= what + 12u; at += 4u) {
        const uint32_t matrix = mem_read32(ctx, at);
        if (matrix) albw_host(ctx, 68u, 32u, 3u, matrix), ++placed;
    }
    ctx->r[14] = back;
    const int sent = albw_call_arm(ctx, 0x0041F950u);
    const uint32_t result = ctx->r[0];
    while (placed--) albw_host(ctx, 69u, 0u, 0u, 0u);
    if (!sent) return;
    ctx->r[0] = result;
    RETURN_TO(back);
}

/* the display buffers this image was transferred into (slot fw+0x124) bound and swapped, as f_00322578 does at the
 * next step (0x003225E0): the display's format is the picture's (the title screen changes it). Between two steps
 * nngx's own count of its swaps is left as it was */
static int albw_swap(Context *ctx, uint32_t fw, uint32_t is_last) {
    const uint32_t slot = fw + mem_read32(ctx, fw + 0x124u) * 4u, top_only = mem_read8(ctx, fw + 0x18Au);
    const uint32_t bound[3][2] = {{0x400u, 0x130u}, {0x410u, 0x15Cu}, {0x401u, 0x13Cu}};
    const uint32_t swap0 = mem_read32(ctx, ALBW_G_NNGX + 0x14Cu), swap1 = mem_read32(ctx, ALBW_G_NNGX + 0x150u);
    for (uint32_t i = 0; i < (top_only ? 2u : 3u); ++i) {
        ctx->r[0] = bound[i][0];
        if (!albw_call_arm(ctx, 0x005FEF04u)) return 0; /* nngxActiveDisplay */
        ctx->r[0] = mem_read32(ctx, slot + bound[i][1]);
        if (!albw_call_arm(ctx, 0x005FF5B4u)) return 0; /* nngxBindDisplaybuffer */
    }
    ctx->r[0] = top_only ? 0x400u : 0x402u;
    if (!albw_call_arm(ctx, 0x00601630u)) return 0; /* nngxSwapBuffers */
    if (!is_last) mem_write32(ctx, ALBW_G_NNGX + 0x14Cu, swap0), mem_write32(ctx, ALBW_G_NNGX + 0x150u, swap1);
    return 1;
}

/* procDraw_(r0 = the framework), called by procFrame_ only (0x0032247C): the left eye, the right eye, the bottom screen,
 * each scene drawn then transferred into the display buffers of the slot fw+0x124 */
RECOMP_OVERRIDE(0x0032315C) {
    const uint32_t fw = ctx->r[0], saved_lr = ctx->r[14];
    if (saved_lr != 0x00322480u) { /* this override's own calls below */
        CALL(RECOMP_ORIGINAL(0x0032315C));
        return;
    }
    const uint32_t cl = mem_read32(ctx, ALBW_G_NNGX + 0x9Cu);
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x0032315Cu, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    g_albw_shown = 0u;
    if (!enabled || !cl || (int32_t)mem_read32(ctx, fw + 0x14Cu) <= 0) { /* off, or booting */
        ctx->r[0] = fw, ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0032315C));
        return;
    }
    ctx->r[0] = 12u; /* the game draws every image, one per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u;
    SVC(0x0032315Cu, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    if (!ctrn_bottom_every()) {
        ctx->r[12] = 75u; /* the host shows the last bottom picture made */
        SVC(0x0032315Cu, 0xF0u);
    }
    for (uint32_t sub = 0; sub < count; ++sub) {
        ++g_albw_gen;
        ctx->r[0] = sub, ctx->r[1] = count;
        ctx->r[12] = 52u;
        SVC(0x0032315Cu, 0xF0u);
        const uint32_t is_last = ctx->r[1];
        /* the bottom screen left out as the game itself does (fw+0x189) */
        const uint8_t no_bottom = mem_read8(ctx, fw + 0x189u);
        if (!is_last && !ctrn_bottom_every()) mem_write8(ctx, fw + 0x189u, 1u);
        ctx->r[0] = fw;
        g_albw_draw = 1u;
        const int drawn = albw_call_arm(ctx, 0x0032315Cu);
        g_albw_draw = 0u;
        mem_write8(ctx, fw + 0x189u, no_bottom);
        if (!drawn) return;
        /* sent as procFrame_ does (0x003224E4): its commands flushed, the list run; then waited for and emptied */
        ALBW_ARM(0x001022F4u);
        const uint32_t size = ctx->r[0];
        ALBW_ARM(0x0010EE40u);
        ctx->r[1] = size;
        ALBW_ARM(0x003E35BCu);
        ALBW_ARM(ALBW_RUN);
        ALBW_ARM(ALBW_WAIT);
        ctx->r[12] = 53u; /* after the run: the host reads the step's own list in its image */
        SVC(0x0032315Cu, 0xF0u);
        ALBW_ARM(0x006015D8u); /* as 0x003225BC, the wait's end */
        ALBW_ARM(0x005FF738u); /* nngxClearCmdlist */
        if (!albw_swap(ctx, fw, is_last)) return;
        ctx->r[0] = 5u; /* the image just swapped in, into the host's queue */
        ctx->r[12] = 54u;
        SVC(0x0032315Cu, 0xF0u);
        if (!is_last) { /* straight to the last image when late */
            ctx->r[12] = 63u;
            SVC(0x0032315Cu, 0xF0u);
            if (ctx->r[2] && sub + 1u < count - 1u) sub = count - 2u;
        }
    }
    g_albw_shown = 1u;
    ctx->r[4] = fw;
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist() at the step's end (0x003224F8): its images ran above, nothing left but what calc wrote */
RECOMP_OVERRIDE(0x00601368) {
    const uint32_t cl = mem_read32(ctx, ALBW_G_NNGX + 0x9Cu);
    if (g_albw_shown && ctx->r[14] == 0x003224FCu && cl && !mem_read32(ctx, cl + 0x20u)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00601368));
}

/* nngxSwapBuffers(r0 = displays): f_00322578's left out when the step's pictures were shown above */
RECOMP_OVERRIDE(0x00601630) {
    if (g_albw_shown && ctx->r[14] == 0x00322630u) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00601630));
}

/* the right eye's scene, its clear and its transfer (in procDraw_): not drawn while the console's 3D slider is at 0 */
static int albw_no_right_eye(Context *ctx) { return g_albw_draw && !(mem_read32(ctx, 0x1FF81080u) & 0x7FFFFFFFu); }
RECOMP_OVERRIDE(0x00490B30) {
    if (ctx->r[14] == 0x0032321Cu && albw_no_right_eye(ctx)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00490B30));
}
RECOMP_OVERRIDE(0x00496330) {
    if (ctx->r[14] == 0x00323214u && albw_no_right_eye(ctx)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00496330));
}
RECOMP_OVERRIDE(0x0049AE30) {
    if (albw_no_right_eye(ctx)) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x0049AE30));
}

/* f_0032285C (vt+0x7C): waits until the display's refresh count (nngx +0x154) has moved fw+0x70 refreshes past the one
 * it kept last (fw+0xA0). The host is told first: the refresh it held back for the step's last image may come */
RECOMP_OVERRIDE(0x0032285C) {
    if (g_albw_shown) {
        const uint32_t fw = ctx->r[0];
        const uint32_t counted = mem_read32(ctx, ALBW_G_NNGX + 0x154u) - mem_read32(ctx, fw + 0xA0u);
        ctx->r[0] = (int32_t)counted > 0 ? counted : 0u;
        ctx->r[1] = mem_read32(ctx, fw + 0x70u);
        ctx->r[12] = 74u;
        SVC(0x0032285Cu, 0xF0u);
        ctx->r[0] = fw;
    }
    CALL(RECOMP_ORIGINAL(0x0032285C));
}
/* the effects' draw f_002E3A00: its call to the list its step wrote (r2 where, r3 bytes) */
RECOMP_OVERRIDE(0x003CC20C) {
    if (g_albw_draw && ctx->r[14] == 0x002E3BC8u) {
        const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r12 = ctx->r[12];
        ctx->r[0] = ctx->r[2], ctx->r[1] = ctx->r[3];
        ctx->r[12] = 83u;
        SVC(0x003CC20Cu, 0xF0u);
        ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = r12;
    }
    CALL(RECOMP_ORIGINAL(0x003CC20C));
}
