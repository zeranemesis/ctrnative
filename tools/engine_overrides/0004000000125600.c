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
 * The Legend of Zelda: Majora's Mask 3D (EUR, 0004000000125600) - engine mode: the step's command list replayed
 *
 * Grezzo gzw engine, as Ocarina of Time 3D's (0004000000033600.c, the reference):
 *   - f_0010677C RenderFrame: once a step (30 a second), records the whole frame (bottom screen first, then the top
 *     screen and its transfers) into the command list pair->cl[pair->cur] (pair = app + 0xAC), then calls
 *   - f_00124EE8(app, mask 0x402, wait 1) SwapAndWaitVSync, which in the game: app->vt[0x14] (3D slider),
 *     app->vt[0x0C]/[0x10] (flip and bind the top/bottom display buffers), f_00131998(pair) (split the current list,
 *     wait for and clear the other one, bind the current one again), f_00131D6C(app) (frees whose frames are over),
 *     nngxSwapbuffers f_001489C4(mask), the wait for the refresh (f_0013765C) and its counters, f_00140B38(pair)
 *     (runs the current list, flips the pair, binds the other), app->vt[0x18].
 * Here the current list is run K times at once (one image per refresh of the display), each image with its moving
 * matrices placed at its time by the host (cmdlist mode) and shown through the host's queue, then the rest of the
 * function as the game's. Before, RenderFrame itself was run K times: 58 % of the time in the game's draw code, steps
 * of 41 ms for 33.4, and no matrix placed (the same picture drawn five times).
 */

static inline int mm3d_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = 0x00124EECu;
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
static inline int mm3d_call_arm(Context *ctx, uint32_t entry) { return mm3d_call_arm_inner(ctx, entry); }

/* a display buffer object (app + 0x24 top left, + 0x50 top right, + 0x7C bottom): byte +1 the index, +4 the ids */
static inline int mm3d_bind(Context *ctx, uint32_t display, uint32_t obj) {
    const int8_t idx = (int8_t)mem_read8(ctx, obj + 1u);
    const uint32_t id = mem_read32(ctx, obj + 4u + (uint32_t)idx * 4u);
    ctx->r[0] = display;
    if (!mm3d_call_arm(ctx, 0x0011ADF8u)) return 0; /* nngxActiveDisplay */
    ctx->r[0] = id;
    return mm3d_call_arm(ctx, 0x001292B0u);          /* nngxBindDisplaybuffer */
}

/* svcGetSystemTick: 268,111,856 a second */
static inline uint64_t mm3d_ticks(Context *ctx) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    ctx->host->svc(ctx, 0x28u); /* no wait: never an exit */
    const uint64_t t = (uint64_t)ctx->r[1] << 32 | ctx->r[0];
    ctx->r[0] = r0, ctx->r[1] = r1;
    return t;
}
enum { MM3D_MS = 268112 };
/* what an image other than the step's last costs, and the step's last (the bottom screen and the screen effect's
 * copies are in it alone): rising at once, falling slowly */
static uint64_t g_mm3d_image = 6u * MM3D_MS, g_mm3d_last = 6u * MM3D_MS;
static inline void mm3d_note(uint64_t *ema, uint64_t took) {
    *ema = took > *ema ? took : (*ema * 15u + took) / 16u;
}

static inline int mm3d_call_vt(Context *ctx, uint32_t app, uint32_t slot) {
    const uint32_t fn = mem_read32(ctx, mem_read32(ctx, app) + slot);
    ctx->r[0] = app;
    return mm3d_call_arm(ctx, fn);
}

/* SwapAndWaitVSync(r0 = app, r1 = display mask (0x402), r2 = wait for the refresh (1)) */
RECOMP_OVERRIDE(0x00124EE8) {
    const uint32_t app = ctx->r[0];
    const uint32_t mask = ctx->r[1];
    const uint32_t wait_vsync = ctx->r[2];
    const uint32_t saved_lr = ctx->r[14];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00124EE8u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    if (!enabled || !mem_read8(ctx, app + 0x04u) || mask != 0x00000402u || !wait_vsync) {
        ctx->r[0] = app;
        ctx->r[1] = mask;
        ctx->r[2] = wait_vsync;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00124EE8));
        return;
    }

    const uint32_t pair = app + 0xACu;
    const uint32_t g_nngx = 0x007B2700u; /* literal of nngxRunCmdlist (0x0015BC5C), also nngxSwapbuffers' state */

    /* 1. split the current list, wait for and clear the other one, bind the current one again; the frees due */
    ctx->r[0] = pair;
    if (!mm3d_call_arm(ctx, 0x00131998u)) return;
    ctx->r[0] = app;
    if (!mm3d_call_arm(ctx, 0x00131D6Cu)) return;

    /* 2. the display buffers the current list transfers into (not flipped yet), as app->vt[0x0C]/[0x10] bind them */
    {
        const uint32_t right = (mem_read8(ctx, app + 0xC5u) && (int8_t)mem_read8(ctx, app + 0xC6u) <= 0) ? 0x50u : 0x24u;
        if (!mm3d_bind(ctx, 0x400u, app + 0x24u)) return;
        if (!mm3d_bind(ctx, 0x410u, app + right)) return;
        if (!mm3d_bind(ctx, 0x401u, app + 0x7Cu)) return;
    }

    const uint32_t cur_cl_idx = mem_read32(ctx, pair);
    const uint32_t cur_cl = mem_read32(ctx, g_nngx + 0x9Cu);
    const uint32_t saved_20 = cur_cl ? mem_read32(ctx, cur_cl + 0x20u) : 0u;
    const uint32_t saved_24 = cur_cl ? mem_read32(ctx, cur_cl + 0x24u) : 0u;
    const uint32_t saved_28 = cur_cl ? mem_read32(ctx, cur_cl + 0x28u) : 0u;
    const uint32_t saved_30 = cur_cl ? mem_read32(ctx, cur_cl + 0x30u) : 0u;
    const uint32_t saved_34 = cur_cl ? mem_read32(ctx, cur_cl + 0x34u) : 0u;
    const uint8_t  saved_18 = mem_read8(ctx, g_nngx + 0x18u);
    const int has_reqs = cur_cl && (int32_t)saved_28 < (int32_t)saved_20 && (int32_t)saved_24 < (int32_t)saved_20;

    /* The bottom screen at the step's last image only (60 pictures a second at most; the game makes 30), the one at the
     * step's own time: its requests, first in this game's list, are those up to its own transfer (320 out) from the
     * transfer before it if any, left out at the other images. The host shows the last bottom picture made (native
     * 75). Not at the first image as Ocarina of Time's (its bottom screen comes after the top's): the top screen's
     * command buffers would be counted from another place at the first image than at the last, and the host, which
     * finds each matrix of an image by that place in the previous step's last image, placed none. Nothing is left out
     * when the list is not laid out that way. */
    enum { MM3D_REQS = 64, MM3D_REQ_WORDS = 7 };
    uint32_t reqs[MM3D_REQS * MM3D_REQ_WORDS];
    const uint32_t req_arr = cur_cl ? mem_read32(ctx, cur_cl + 0x18u) : 0u;
    uint32_t bot_from = 0u, bot_to = 0u, fx_from = 0u, fx_to = 0u, noop_at = 0u, hud_from = 0u;
    if (has_reqs && req_arr && saved_20 <= MM3D_REQS && !saved_24 && !saved_28) {
        uint32_t from = 0u;
        for (uint32_t i = 0; i < saved_20 * MM3D_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * MM3D_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if ((r[4] >> 16) == 0x0140u) {
                bot_from = from, bot_to = i + 1u;
                break;
            }
            from = i + 1u;
        }
        /* the screen effect's (bosses' lairs, the Moon, fairy fountains, the intro): the top screen's picture copied to
         * VRAM (512 x 400 in and out) up to the last transfer to VRAM before the top screen's own */
        for (uint32_t i = bot_to; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * MM3D_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if (r[2] < 0x1F000000u || r[2] >= 0x1F600000u) break; /* the top screen's own */
            if (fx_to) fx_to = i + 1u;
            else if (r[3] == 0x01900200u && r[4] == 0x01900200u) fx_from = i, fx_to = i + 1u;
        }
        /* A command buffer left out is run as one doing nothing, not taken out of the list: the host finds each
         * matrix of an image by its command buffer's place in the image's list, and with the bottom screen's nine
         * taken out (first in the list) every one of the top screen's was looked for at another place than the one
         * the step's last image (bottom screen in) had it at; the HUD's, all on the same texture, were matched with
         * others: the action button's name and icons drawn in pieces at the wrong place between the step's images.
         * The one doing nothing: the first 8 bytes of a buffer of the bottom screen's that no other request runs, a
         * write to no register (0x001, no byte of it), put there for the images between and the game's bytes put
         * back for the last. Without such a buffer, nothing is left out. */
        for (uint32_t i = bot_from; i < bot_to && !noop_at; ++i) {
            const uint32_t *r = reqs + i * MM3D_REQ_WORDS;
            if ((r[0] & 0xFFu) != 1u || r[2] < 8u || (r[1] & 7u)) continue;
            int shared = 0;
            for (uint32_t k = 0; k < saved_20 && !shared; ++k)
                shared = (k < bot_from || k >= bot_to) && (reqs[k * MM3D_REQ_WORDS] & 0xFFu) == 1u && reqs[k * MM3D_REQ_WORDS + 1u] == r[1];
            if (!shared) noop_at = r[1];
        }
        if (!noop_at) bot_from = bot_to = fx_from = fx_to = 0u;
        /* The HUD's command buffers: the top screen's last layer, from the last run of the layers' setup buffer (the
         * first one the top screen runs twice with flags 6: 0x1432E610, 0x5C0 bytes) to the top screen's transfer.
         * Their matrices are paired with the previous step's by place, texture and order: the action button's, on the
         * same texture as other HUD parts that come and go, were paired with another part's and drawn sliding through
         * the texture between the step's images ("Ranger" seen as pieces of other words). Run at those images after
         * one more buffer doing nothing, they are at other places than at the step's last image: nothing paired,
         * the HUD as the step left it, as the console shows it for the whole step. */
        for (uint32_t i = bot_to, top_end = saved_20; i < top_end && noop_at && !hud_from; ++i) {
            const uint32_t *r = reqs + i * MM3D_REQ_WORDS;
            if ((r[0] & 0xFFu) == 3u && (r[2] < 0x1F000000u || r[2] >= 0x1F600000u)) break;
            if ((r[0] & 0xFFu) != 1u || r[3] != 6u) continue;
            uint32_t last = i;
            for (uint32_t k = i + 1u; k < saved_20; ++k) {
                const uint32_t *q = reqs + k * MM3D_REQ_WORDS;
                if ((q[0] & 0xFFu) == 3u && (q[2] < 0x1F000000u || q[2] >= 0x1F600000u)) break;
                if ((q[0] & 0xFFu) == 1u && q[1] == r[1]) last = k;
            }
            if (last != i) hud_from = last;
        }
    }
    const uint32_t noop_was[2] = {noop_at ? mem_read32(ctx, noop_at) : 0u, noop_at ? mem_read32(ctx, noop_at + 4u) : 0u};
    /* MM3D_FX_SKIP=1: the effect's copies left out of the images between, as before (to compare) */
    static int fx_skip = -1;
    if (fx_skip < 0) fx_skip = getenv("MM3D_FX_SKIP") != 0;
    /* the bottom screen drawn at every image: its requests kept, the HUD left unpaired by its setup buffer run once
     * more (the places after it shifted by one, as by the buffer doing nothing, which is the bottom screen's) */
    const int bot_every = ctrn_bottom_every();
    if (bot_to) { /* drawn at every image too: the last bottom made is this image's */
        ctx->r[12] = 75u;
        SVC(0x00124EE8u, 0xF0u);
    }

    if (has_reqs) {
        ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
        ctx->r[12] = 51u;
        SVC(0x00124EE8u, 0xF0u);
        const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
        const uint64_t step_from = mm3d_ticks(ctx);

        for (uint32_t sub = 0; sub < sub_count; ++sub) {
            ctx->r[0] = sub;
            ctx->r[1] = sub_count;
            ctx->r[12] = 52u;
            SVC(0x00124EE8u, 0xF0u);
            const uint32_t is_last = ctx->r[1];
            const uint64_t image_from = mm3d_ticks(ctx);

            if (bot_to) { /* the list without the bottom screen's requests (nor the effect's), whole at the step's last image */
                if (!bot_every) {
                    mem_write32(ctx, noop_at, is_last ? noop_was[0] : 0u);
                    mem_write32(ctx, noop_at + 4u, is_last ? noop_was[1] : 0x00000001u);
                }
                uint32_t n = 0u;
                for (uint32_t i = 0; i < saved_20; ++i) {
                    const uint32_t *r = reqs + i * MM3D_REQ_WORDS;
                    if (!is_last && hud_from && i == hud_from) {
                        for (uint32_t w = 0; w < MM3D_REQ_WORDS; ++w)
                            mem_write32(ctx, req_arr + (n * MM3D_REQ_WORDS + w) * 4u, bot_every ? r[w] : w == 0u ? 1u : w == 1u ? noop_at : w == 2u ? 8u : 0u);
                        ++n;
                    }
                    /* the screen effect's copies at every image: left out, the images between had no effect at all
                     * (the Giants' chamber, the Moon, the lairs dark and sharp 4 images in 5, the step's own hazy) */
                    const int out = !is_last && !bot_every && ((i >= bot_from && i < bot_to) || (fx_skip && i >= fx_from && i < fx_to));
                    if (out && (r[0] & 0xFFu) != 1u) continue;
                    for (uint32_t w = 0; w < MM3D_REQ_WORDS; ++w)
                        mem_write32(ctx, req_arr + (n * MM3D_REQ_WORDS + w) * 4u, out && w == 1u ? noop_at : out && w == 2u ? 8u : r[w]);
                    ++n;
                }
                mem_write32(ctx, cur_cl + 0x20u, n);
            } else
                mem_write32(ctx, cur_cl + 0x20u, saved_20);
            mem_write32(ctx, cur_cl + 0x24u, saved_24);
            mem_write32(ctx, cur_cl + 0x28u, saved_28);
            mem_write32(ctx, cur_cl + 0x30u, saved_30);
            mem_write32(ctx, cur_cl + 0x34u, saved_34);
            mem_write8(ctx, g_nngx + 0x18u, saved_18);
            mem_write8(ctx, g_nngx + 0x11u, 0u);
            mem_write8(ctx, g_nngx + 0x12u, 0u);

            int ok = mm3d_call_arm(ctx, 0x0015BC00u);     /* nngxRunCmdlist */
            if (ok) ok = mm3d_call_arm(ctx, 0x00148B5Cu); /* nngxWaitCmdlistDone */

            ctx->r[12] = 53u; /* subframe_end */
            SVC(0x00124EE8u, 0xF0u);
            if (!ok) return;

            /* the pictures made shown (nngxSwapbuffers), its buffer index kept but at the step's last image */
            const uint32_t swap0 = !is_last ? mem_read32(ctx, g_nngx + 0x14Cu) : 0u;
            const uint32_t swap1 = !is_last ? mem_read32(ctx, g_nngx + 0x150u) : 0u;
            ctx->r[0] = mask;
            if (!mm3d_call_arm(ctx, 0x001489C4u)) return;
            if (!is_last) {
                mem_write32(ctx, g_nngx + 0x14Cu, swap0);
                mem_write32(ctx, g_nngx + 0x150u, swap1);
            }

            ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
            ctx->r[12] = 54u;
            SVC(0x00124EE8u, 0xF0u);
            const uint64_t now = mm3d_ticks(ctx);
            mm3d_note(is_last ? &g_mm3d_last : &g_mm3d_image, now - image_from);

            if (!is_last) {
                ctx->r[12] = 63u; /* the time left before the next image, or straight to the last one when late */
                SVC(0x00124EE8u, 0xF0u);
                const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
                /* the host counts every image at the cost of the others: the step's last one, dearer (8 to 9 ms in
                 * the bosses' lairs for 5), ended past the refresh that ends the step, and the step took two more
                 * (42 ms, 4 steps a second). An image between given up when, with it, the last would end past 32 ms
                 * into the step (the refresh comes at 33.4). */
                const uint64_t sleep_ticks = ((uint64_t)sleep_hi << 32 | sleep_lo) * 268111856u / 1000000000u;
                const int late = sub + 1u < sub_count - 1u &&
                                 now + sleep_ticks + g_mm3d_image + g_mm3d_last > step_from + 32u * MM3D_MS;
                if ((ctx->r[2] || late) && sub + 1u < sub_count - 1u) {
                    sub = sub_count - 2u;
                } else if (sleep_lo || sleep_hi) {
                    ctx->r[0] = sleep_lo;
                    ctx->r[1] = sleep_hi;
                    SVC(0x00124EE8u, 0x0Au); /* svcSleepThread: the other threads run meanwhile */
                }
            }
        }
        if (bot_to) { /* the list as the game left it */
            mem_write32(ctx, noop_at, noop_was[0]);
            mem_write32(ctx, noop_at + 4u, noop_was[1]);
            for (uint32_t i = 0; i < saved_20 * MM3D_REQ_WORDS; ++i) mem_write32(ctx, req_arr + i * 4u, reqs[i]);
            mem_write32(ctx, cur_cl + 0x20u, saved_20);
        }
    } else {
        /* nothing in the list: run once and swap */
        if (!mm3d_call_arm(ctx, 0x0015BC00u)) return;
        if (!mm3d_call_arm(ctx, 0x00148B5Cu)) return;
        ctx->r[0] = mask;
        if (!mm3d_call_arm(ctx, 0x001489C4u)) return;
    }

    /* 3. the game's 3D slider, then its display buffers flipped and bound for the next step (app->vt[0x14], [0x0C], [0x10]) */
    if (!mm3d_call_vt(ctx, app, 0x14u)) return;
    if (!mm3d_call_vt(ctx, app, 0x0Cu)) return;
    if (!mm3d_call_vt(ctx, app, 0x10u)) return;

    /* 4. the wait for the refresh and its counters (0x00124F78..0x00124FE8) */
    {
        const uint32_t vbl = 0x006A3A08u; /* the refreshes counted; + 0x0C the step's own */
        for (;;) {
            /* about to wait for the refresh: the host may send the one it held back for the step's last image
             * (r0: the refreshes the game counted since its last step, of the 2 a step takes) */
            const int32_t due = (int32_t)mem_read32(ctx, app + 0xD0u);
            const int32_t now = (int32_t)mem_read32(ctx, vbl);
            ctx->r[0] = now - (due - 2) > 0 ? (uint32_t)(now - (due - 2)) : 0u;
            ctx->r[1] = 2u;
            ctx->r[12] = 74u;
            SVC(0x00124EE8u, 0xF0u);
            ctx->r[0] = mask;
            if (!mm3d_call_arm(ctx, 0x0013765Cu)) return; /* WaitVBlank */
            if (!((int32_t)mem_read32(ctx, app + 0xD0u) > (int32_t)mem_read32(ctx, vbl))) break;
        }
        uint32_t r0 = mem_read32(ctx, app + 0xCCu);
        r0 += mem_read32(ctx, vbl) - mem_read32(ctx, app + 0xD0u) + mem_read32(ctx, vbl + 0x0Cu);
        const int32_t cap = (int32_t)mem_read32(ctx, app + 0xC8u);
        if ((int32_t)r0 > cap) r0 = (uint32_t)cap;
        mem_write32(ctx, app + 0xCCu, r0);

        uint8_t fade = mem_read8(ctx, app + 0x05u);
        if (fade) {
            fade = (uint8_t)(fade - 1u);
            mem_write8(ctx, app + 0x05u, fade);
            if (!fade) {
                ctx->r[0] = 0u;
                if (!mm3d_call_arm(ctx, 0x00154168u)) return;
            }
        }
    }

    /* 5. f_00140B38(pair) but the run (done above): the list run noted, the pair flipped, the other list bound */
    mem_write32(ctx, 0x006A39F0u, cur_cl_idx);
    const uint32_t next_cl_idx = 1u - cur_cl_idx;
    mem_write32(ctx, pair, next_cl_idx);
    ctx->r[0] = mem_read32(ctx, pair + 0x04u + next_cl_idx * 4u);
    if (!mm3d_call_arm(ctx, 0x00136A1Cu)) return; /* nngxBindCmdlist */
    ctx->r[0] = 0x7FFFFFFFu;
    if (!mm3d_call_arm(ctx, 0x00132B44u)) return;

    /* 6. the game's tail call app->vt[0x18](app) */
    if (!mm3d_call_vt(ctx, app, 0x18u)) return;

    RETURN_TO(saved_lr);
}

/* former hooks, passed through: the module is made again without translating anything */
RECOMP_OVERRIDE(0x0010677C) { CALL(RECOMP_ORIGINAL(0x0010677C)); }
RECOMP_OVERRIDE(0x001489C4) { CALL(RECOMP_ORIGINAL(0x001489C4)); }
