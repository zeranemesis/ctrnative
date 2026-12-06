#include "overrides.h"
#include <stdlib.h>

/* The bottom screen drawn at every image (zero judder: the map's karts and the places moved 60 times a second);
 * CTRN_BAS_PAR_PAS=1, and on Android, at the step's last image only, as before (the GPU's cost) */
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
 * Mario Kart 7 (EUR Rev 1, 0004000000030700) — the game draws every image itself
 *
 * sead::GameFrameworkCtr::procFrame_ (0x0044EC40), decompiled, is:
 *   lockGfx; bind list[cur]; procCalc_(); procDraw_(); waitDrawDone_() (vt+0x70: waits list[1-cur], swaps the
 *   display buffers (fb+2)%3); unlockGfx; wait for the vertical blank (vt+0x74); lockGfx; bind list[cur];
 *   nngxFlush3DCommand; nngxStartCmdlist; cur = 1-cur; fb = (fb+1)%3; unlockGfx
 * Here procCalc_ (the race, at the game's 60 steps a second) runs once, and all that follows it runs once per image
 * shown: the game's own procDraw_ walks its scene again each time, the host placing the camera and each matrix the
 * game sends (by the address the game reads it from: this kart's wheel, that bone) where it is at the image's time.
 * Before (bench-ref/0004000000030700.c.avant): the finished command list replayed with its matrices paired by rank,
 * which mixed objects up (exhausts flashing, squares beside the karts).
 */

/* Set while the engine mode has procDraw_ draw an image: the right eye's scene is not drawn then (the overrides at
 * the end). Not in the game's own 60 images a second: its scene draws take numbers from the game's random sequence
 * (measured: without the right eye's, the other racers' items and places come out differently from frame 4500
 * on), and that path stays the console's own. */
static uint32_t mk7_engine_draws;

static inline int mk7_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = 0x0044EC44u;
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
         * carried on here. Returning to the game's loop instead, it ran the rest outside this override and came back
         * to the sentinel, which is no code (New Super Mario Bros. 2 stopped on half its courses that way). */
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
static inline int mk7_call_arm(Context *ctx, uint32_t entry) { return mk7_call_arm_inner(ctx, entry); }

static inline int mk7_virtual(Context *ctx, uint32_t fw, uint32_t slot) {
    ctx->r[0] = fw;
    return mk7_call_arm(ctx, mem_read32_in(FASTMEM(ctx), mem_read32_in(FASTMEM(ctx), fw) + slot));
}

static inline int mk7_lock(Context *ctx, uint32_t fw, uint32_t entry) {
    (void)fw;
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), 0x0064D2B0u);
    return mk7_call_arm(ctx, entry);
}

static inline int mk7_bind_cur(Context *ctx, uint32_t fw2k) {
    const uint32_t cur = mem_read32_in(FASTMEM(ctx), fw2k + 0x78u);
    ctx->r[0] = mem_read32_in(FASTMEM(ctx), fw2k + 0x58u + cur * 4u);
    return mk7_call_arm(ctx, 0x00109E20u); /* nngxBindCmdlist */
}

#define MK7_LOCK_GFX 0x00327D60u
#define MK7_UNLOCK_GFX 0x00327DC4u

/* sead::GameFrameworkCtr::procFrame_(r0 = this) */
RECOMP_OVERRIDE(0x0044EC40) {
    const uint32_t fw = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];
    const uint32_t fw2k = fw + 0x2000u;
    const uint8_t state = mem_read8_in(FASTMEM(ctx), fw + 0x28u);
    const uint32_t boot_cnt = mem_read32_in(FASTMEM(ctx), fw2k + 0x7Cu);

    ctx->r[12] = 50u; /* is the engine mode on? */
    SVC(0x0044EC40u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    /* booting, or the mode off: the game's own procFrame_ */
    if (!enabled || state != 2u || boot_cnt < 2u) {
        ctx->r[0] = fw;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x0044EC40));
        return;
    }

    const uint32_t threads = mem_read32_in(FASTMEM(ctx), 0x0064D27Cu);
    const uint32_t sp_save = ctx->r[13];

    if (!mk7_lock(ctx, fw, MK7_LOCK_GFX)) return;
    if (!mk7_bind_cur(ctx, fw2k)) return;
    /* the step writes its particles (smoke, sparks) into the command list itself: kept, for each image */
    const uint32_t calc_from = mem_read32_in(FASTMEM(ctx), 0x0064C928u);
    ctx->r[0] = 1u;
    ctx->r[12] = 72u;
    SVC(0x0044EC40u, 0xF0u);
    if (!mk7_virtual(ctx, fw, 0x64u)) return; /* procCalc_(): one step of the game */
    ctx->r[0] = 0u;
    ctx->r[1] = calc_from;
    ctx->r[2] = mem_read32_in(FASTMEM(ctx), 0x0064C928u);
    ctx->r[12] = 72u;
    SVC(0x0044EC40u, 0xF0u);

    ctx->r[0] = 2u; /* 2: the camera placed in what is sent only, not in the game's memory */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x0044EC40u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        if (sub > 0) {
            if (!mk7_lock(ctx, fw, MK7_LOCK_GFX)) return;
            if (!mk7_bind_cur(ctx, fw2k)) return;
            ctx->r[0] = 0x0064C928u; /* the step's own commands, at the head of this image's list too */
            ctx->r[12] = 73u;
            SVC(0x0044EC40u, 0xF0u);
        }

        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x0044EC40u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        /* The bottom screen at every image (ctrn_bottom_every; else once a step, at the step's last image). The game
         * draws it at one frame in two, 30 a second on the console: its flag at +0x2108 turned over at each frame
         * when +0x2107 says so. The host shows the last one made whatever buffer is swapped to (native 75). */
        if (mem_read8_in(FASTMEM(ctx), fw + 0x2107u))
            mem_write8_in(FASTMEM(ctx), fw2k + 0x108u, is_last || ctrn_bottom_every() ? 1u : 0u);
        ctx->r[12] = 75u;
        SVC(0x0044EC40u, 0xF0u);
        mk7_engine_draws = 1u;
        if (!mk7_virtual(ctx, fw, 0x60u)) return; /* procDraw_(): the game draws this image */
        mk7_engine_draws = 0u;

        ctx->r[12] = 53u;
        SVC(0x0044EC40u, 0xF0u);

        /* This image is sent to the GPU now, then waited for and swapped in, and shown: on the console the game sends
         * it after the vertical blank and shows it one frame later (waitDrawDone_ at the next frame); done so here,
         * each image was shown one image late, and a step's last one after the next step's update and draw (the
         * player's buttons 7 ms and more older on the display than they need be). */
        if (!mk7_call_arm(ctx, 0x00429090u)) return; /* nngxFlush3DCommand */
        if (!mk7_call_arm(ctx, 0x0057D09Cu)) return; /* nngxStartCmdlist: this image is drawn */
        mem_write32_in(FASTMEM(ctx), fw2k + 0x78u, 1u - mem_read32_in(FASTMEM(ctx), fw2k + 0x78u));
        if (!mk7_bind_cur(ctx, fw2k)) return;
        mem_write32_in(FASTMEM(ctx), fw2k + 0x54u, (mem_read32_in(FASTMEM(ctx), fw2k + 0x54u) + 1u) % 3u);

        if (!mk7_virtual(ctx, fw, 0x70u)) return; /* waitDrawDone_(): this image is finished and swapped in */

        if (!mk7_lock(ctx, fw, MK7_UNLOCK_GFX)) return;

        ctx->r[0] = 5u; /* 5: into the host's queue, shown from there at the display's own even pace */
        ctx->r[12] = 54u; /* show the image just swapped in */
        SVC(0x0044EC40u, 0xF0u);

        if (mem_read8_in(FASTMEM(ctx), fw2k + 0x88u)) {
            ctx->r[0] = fw + 0x1510u;
            ctx->r[1] = fw + 0x2080u;
            if (!mk7_call_arm(ctx, 0x00311638u)) return;
            mem_write8_in(FASTMEM(ctx), fw2k + 0x88u, 0u);
        }

        if (is_last) {
            /* the game's own wait for the vertical blank: its 60 steps a second, as on the console */
            if (threads) {
                ctx->r[0] = threads;
                if (!mk7_call_arm(ctx, 0x00309E20u)) return;
            }
            ctx->r[13] = sp_save - 8u;
            ctx->r[0] = ctx->r[13];
            ctx->r[1] = fw + 0x1FE0u;
            if (!mk7_call_arm(ctx, 0x00506450u)) return;
            const uint32_t tlo = mem_read32_in(FASTMEM(ctx), ctx->r[13]);
            const uint32_t thi = mem_read32_in(FASTMEM(ctx), ctx->r[13] + 4u);
            ctx->r[13] = sp_save;
            mem_write32_in(FASTMEM(ctx), fw + 0x1FD8u, tlo);
            mem_write32_in(FASTMEM(ctx), fw + 0x1FDCu, thi);
            ctx->r[0] = fw + 0x1FE0u;
            if (!mk7_call_arm(ctx, 0x00328590u)) return;
            if (!mk7_virtual(ctx, fw, 0x74u)) return;
            if (threads) {
                ctx->r[0] = threads;
                if (!mk7_call_arm(ctx, 0x00328588u)) return;
            }
        } else {
            /* no wait between images (the queue paces them): only, when late, straight to the step's last */
            ctx->r[12] = 63u;
            SVC(0x0044EC40u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }

        if (!mk7_lock(ctx, fw, MK7_LOCK_GFX)) return;
        if (!mem_read8_in(FASTMEM(ctx), fw2k + 0x88u)) {
            ctx->r[0] = fw + 0x1510u;
            if (!mk7_call_arm(ctx, 0x003117ACu)) return;
            mem_write8_in(FASTMEM(ctx), fw2k + 0x88u, 1u);
        }
        if (!mk7_bind_cur(ctx, fw2k)) return;

        if (!mk7_lock(ctx, fw, MK7_UNLOCK_GFX)) return;
    }

    RETURN_TO(saved_lr);
}

/* nw::gfx: a 3x4 matrix written after its index command (r0: where, r1: the matrix, r2: the command's header).
 * While the engine mode draws, the host writes it, placed at the image's time; otherwise the game's own code. */
RECOMP_OVERRIDE(0x00113878) {
    ctx->r[12] = 71u;
    SVC(0x00113878u, 0xF0u);
    if (ctx->r[12] == 0) {
        CALL(RECOMP_ORIGINAL(0x00113878));
        return;
    }
    RETURN_TO(ctx->r[14]);
}

RECOMP_OVERRIDE(0x001139EC) {
    ctx->r[12] = 71u;
    SVC(0x001139ECu, 0xF0u);
    if (ctx->r[12] == 0) {
        CALL(RECOMP_ORIGINAL(0x001139EC));
        return;
    }
    RETURN_TO(ctx->r[14]);
}

/* sead::Ptcl (exhaust smoke, drift sparks, dust): the same functions as Super Mario 3D Land's, at Mario Kart 7's
 * addresses. Each image the game draws shows the particles at its own time; the emitters advance once a step. */

/* sead::Ptcl GPU particle emitter draw (0x0032289C): save/restore emitter age & ring state on sub-frames */
RECOMP_OVERRIDE(0x0032289C) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = a2;
    ctx->r[12] = 57u;
    SVC(0x0032289Cu, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x0032289C));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    const uint32_t res = ctx->r[0];
    ctx->r[0] = a2;
    ctx->r[12] = 61u; /* ptcl_emitter_end: restore emitter */
    SVC(0x0032289Cu, 0xF0u);
    ctx->r[0] = res;
    RETURN_TO(back);
}

/* sead::Ptcl GPU particle emitter destroy (0x0031637C): defer destroy until final sub-frame (alpha=1.0) */
RECOMP_OVERRIDE(0x0031637C) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], lr = ctx->r[14];
    ctx->r[12] = 58u;
    SVC(0x0031637Cu, 0xF0u);
    if (ctx->r[12] != 0) RETURN_TO(lr);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x0031637C));
}

/* sead::Ptcl GPU particle shader uniform writer (0x003239FC): interpolate continuous float uTime */
RECOMP_OVERRIDE(0x003239FC) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = a3;
    ctx->r[12] = 59u;
    SVC(0x003239FCu, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x003239FC));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    const uint32_t res = ctx->r[0];
    ctx->r[0] = a3;
    ctx->r[12] = 62u; /* ptcl_time_end: restore float uTime */
    SVC(0x003239FCu, 0xF0u);
    ctx->r[0] = res;
    RETURN_TO(back);
}

/* sead::Ptcl CPU parent particle draw (0x00320DAC): record & patch per-particle (x,y,z,scale,alpha) at 144 Hz */
RECOMP_OVERRIDE(0x00320DAC) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = a2; /* Emitter* */
    ctx->r[1] = a1; /* cmdBuf start */
    ctx->r[2] = 0u; /* is_child = 0 */
    ctx->r[12] = 66u;
    SVC(0x00320DACu, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x00320DAC));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    const uint32_t res = ctx->r[0]; /* cmdBuf end */
    ctx->r[0] = res;
    ctx->r[12] = 67u;
    SVC(0x00320DACu, 0xF0u);
    ctx->r[0] = res;
    RETURN_TO(back);
}

/* sead::Ptcl CPU child particle draw (0x0031FF18): record & patch child particles at 144 Hz */
RECOMP_OVERRIDE(0x0031FF18) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    ctx->r[0] = a2; /* Emitter* */
    ctx->r[1] = a1; /* cmdBuf start */
    ctx->r[2] = 1u; /* is_child = 1 */
    ctx->r[12] = 66u;
    SVC(0x0031FF18u, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x0031FF18));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    const uint32_t res = ctx->r[0]; /* cmdBuf end */
    ctx->r[0] = res;
    ctx->r[12] = 67u;
    SVC(0x0031FF18u, 0xF0u);
    ctx->r[0] = res;
    RETURN_TO(back);
}

/* procDraw_ (0x0044FC30) draws three scenes an image, as Super Mario 3D Land's: the top screen's left eye, its right
 * eye, the bottom screen, each a clear (0x0044FA0C), the scene (0x0030D6D4) and a transfer. The right eye's are not
 * done while the engine mode draws (mk7_engine_draws) and the console's 3D slider (0x1FF81080) is at 0 and its 3D
 * state byte (0x1FF81084) too: the game drew it all the same, for a picture never shown. */
RECOMP_OVERRIDE(0x0030D6D4) {
    const uint32_t lr = ctx->r[14];
    if (mk7_engine_draws && lr == 0x0044FD1Cu && (mem_read32_in(FASTMEM(ctx), 0x1FF81080u) & 0x7FFFFFFFu) == 0u &&
        (mem_read32_in(FASTMEM(ctx), 0x1FF81084u) & 0xFFu) == 0u) {
        RETURN_TO(lr);
    }
    CALL(RECOMP_ORIGINAL(0x0030D6D4));
}

RECOMP_OVERRIDE(0x0044FA0C) {
    const uint32_t lr = ctx->r[14];
    if (mk7_engine_draws && lr == 0x0044FD14u && (mem_read32_in(FASTMEM(ctx), 0x1FF81080u) & 0x7FFFFFFFu) == 0u &&
        (mem_read32_in(FASTMEM(ctx), 0x1FF81084u) & 0xFFu) == 0u) {
        RETURN_TO(lr);
    }
    CALL(RECOMP_ORIGINAL(0x0044FA0C));
}

RECOMP_OVERRIDE(0x0044F8CC) {
    const uint32_t lr = ctx->r[14];
    if (mk7_engine_draws && (mem_read32_in(FASTMEM(ctx), 0x1FF81080u) & 0x7FFFFFFFu) == 0u &&
        (mem_read32_in(FASTMEM(ctx), 0x1FF81084u) & 0xFFu) == 0u) {
        RETURN_TO(lr);
    }
    CALL(RECOMP_ORIGINAL(0x0044F8CC));
}

/* A 2D layout drawn (0x00268224: r0 the drawer, r1 its root pane, r2 the draw info; Super Mario 3D Land's
 * nw::lyt::Layout::Draw at 0x002B8038 with the pane already taken from the layout): its panes placed between two
 * steps as the 3D scene is (natives 64 and 65). Without it everything 2D, the menus, the race's display, the map on
 * the bottom screen, the loading screen's wheel, moved 60 times a second among 144 images. */
RECOMP_OVERRIDE(0x00268224) {
    const uint32_t a0 = ctx->r[0], a1 = ctx->r[1], a2 = ctx->r[2], a3 = ctx->r[3], lr = ctx->r[14];
    if (!mk7_engine_draws) { /* the game's own 60 images a second: nothing added, not even a call to the host (two
                              * more calls at each layout moved where its threads take turns, and the race's
                              * random numbers came out in another order) */
        CALL(RECOMP_ORIGINAL(0x00268224));
        return;
    }
    ctx->r[0] = a1; /* the root pane */
    ctx->r[1] = 1u;
    ctx->r[12] = 64u;
    SVC(0x00268224u, 0xF0u);
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3, ctx->r[14] = lr;
    CALL(RECOMP_ORIGINAL(0x00268224));
    const uint32_t back = ctx->r[15] | (ctx->thumb ? 1u : 0u);
    const uint32_t result = ctx->r[0];
    ctx->r[12] = 65u; /* the panes as the game left them */
    SVC(0x00268224u, 0xF0u);
    ctx->r[0] = result;
    RETURN_TO(back);
}
/* (The function before it, 0x00268210, runs on into this one: its 19 callers come through here too. An override of
 * its own never came back from its call: the layout's draw returns straight to the caller's caller.) */
