#include "overrides.h"

/*
 * Kirby's Extra Epic Yarn (EUR, 00040000001D1F00) - engine mode: the step's command list replayed
 *
 * Good-Feel engine. Once a step (30 a second) the draw tasks record the whole frame (top screen and its transfer, then
 * the bottom screen and its transfer) into the command list gfx + 0x5C + 0x4C * gfx->0xF4 (gfx = *0x00AB0950), then
 * f_005878C4(gfx): waits for the list before (f_0058717C), shows the pictures that list made (f_0094B570 for each
 * screen), flips the display buffers, and runs the new list (f_005685C8 -> nngxRunCmdlist f_0094B114) at once when both
 * screens had a refresh since, or else from the VSync callback (f_00587C54, gfx->0x128 set).
 * Here the list is run K times where the game runs it (one image per refresh of the display), each image with its
 * moving matrices placed at its time by the host (cmdlist mode) and shown through the host's queue. Before, the four
 * draw tasks themselves were run K times: 60 % of the time in the game's code, and other threads freed between two of
 * those runs what the next one read (the game stopped reading bf32f080 at about 3000 frames).
 */

static uint32_t g_keey_reenter = 0u;

static inline int keey_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = 0x005685CCu;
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
         * carried on here (New Super Mario Bros. 2 stopped on half its courses otherwise). */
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
static inline int keey_call_arm(Context *ctx, uint32_t entry) { return keey_call_arm_inner(ctx, entry); }

/* svcGetSystemTick: 268,111,856 a second */
static inline uint64_t keey_ticks(Context *ctx) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1];
    ctx->host->svc(ctx, 0x28u); /* no wait: never an exit */
    const uint64_t t = (uint64_t)ctx->r[1] << 32 | ctx->r[0];
    ctx->r[0] = r0, ctx->r[1] = r1;
    return t;
}
enum { KEEY_MS = 268112 };
/* what an image other than the step's last costs, and the step's last (the bottom screen is in it alone): rising at
 * once, falling slowly */
static uint64_t g_keey_image = 4u * KEEY_MS, g_keey_last = 5u * KEEY_MS;
static inline void keey_note(uint64_t *ema, uint64_t took) {
    *ema = took > *ema ? took : (*ema * 15u + took) / 16u;
}

/* The lock left at 0x00587A18 in f_005878C4, before it compares the refreshes counted (gfx->0x100, 0x104) with those
 * it read before showing the pictures (r7, r8): in engine mode they are made to differ, so the game runs its list at
 * once (0x00587AA4), here, rather than from the VSync callback in another thread at the next refresh. The list is the
 * same and draws the same; only when it runs changes (the host shows the images from its own queue). */
RECOMP_OVERRIDE(0x005A07C4) {
    if (ctx->r[14] == 0x00587A1Cu) {
        const uint32_t r0 = ctx->r[0], lr = ctx->r[14];
        ctx->r[12] = 50u;
        SVC(0x005A07C4u, 0xF0u);
        const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
        ctx->r[0] = r0, ctx->r[14] = lr;
        if (enabled) { /* r4: gfx; r7, r8 kept by the lock's code (callee-saved) */
            ctx->r[7] = ~mem_read32(ctx, ctx->r[4] + 0x100u);
            ctx->r[8] = ~mem_read32(ctx, ctx->r[4] + 0x104u);
        }
    }
    CALL(RECOMP_ORIGINAL(0x005A07C4));
}

/* f_005685C8(r0 = list): the game's run of its list (nngxRunCmdlist under its lock), at 0x00587ACC in f_005878C4 */
RECOMP_OVERRIDE(0x005685C8) {
    if (g_keey_reenter || ctx->r[14] != 0x00587AD0u) {
        CALL(RECOMP_ORIGINAL(0x005685C8));
        return;
    }
    const uint32_t cl = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14];

    ctx->r[12] = 50u;
    SVC(0x005685C8u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    const uint32_t g_nngx = 0x00ADC120u; /* nngxRunCmdlist's state (literal at 0x0094B170), also the swap's */
    const uint32_t gfx = ctx->r[4];      /* f_005878C4's */
    const uint32_t saved_20 = cl ? mem_read32(ctx, cl + 0x20u) : 0u;
    const uint32_t saved_24 = cl ? mem_read32(ctx, cl + 0x24u) : 0u;
    const uint32_t saved_28 = cl ? mem_read32(ctx, cl + 0x28u) : 0u;
    const uint32_t saved_30 = cl ? mem_read32(ctx, cl + 0x30u) : 0u;
    const uint32_t saved_34 = cl ? mem_read32(ctx, cl + 0x34u) : 0u;
    const uint8_t saved_18 = mem_read8(ctx, g_nngx + 0x18u);
    const uint32_t req_arr = cl ? mem_read32(ctx, cl + 0x18u) : 0u;

    /* The requests (28 bytes each: kind, then for a transfer, kind 3, source, destination, sizes in and out):
     *  - the top screen's transfers (one, two with the 3D on) come first: the first one's picture is what is shown;
     *  - the bottom screen's transfer (320 wide out) is left out at every image but the step's last (60 pictures a
     *    second at most; the host shows the last bottom made). Its draws are not: the top screen's next run starts
     *    from the GPU state they leave (the door's sign above Kirby, drawn at another size after a run without them);
     *  - the right eye's, after the top screen's first transfer up to its second one, to another picture, are left out
     *    while the 3D slider is at 0: that picture is never shown.
     * Not laid out that way (other transfers before the bottom screen's, or none): the game's own run, once. */
    enum { KEEY_REQS = 128, KEEY_REQ_WORDS = 7 };
    uint32_t reqs[KEEY_REQS * KEEY_REQ_WORDS];
    uint32_t bot_from = 0u, bot_to = 0u, right_from = 0u, right_to = 0u, left = 0u, right = 0u;
    if (enabled && req_arr && saved_20 && saved_20 <= KEEY_REQS && !saved_24 && !saved_28) {
        int32_t top[2] = {-1, -1};
        uint32_t tops = 0u;
        for (uint32_t i = 0; i < saved_20 * KEEY_REQ_WORDS; ++i) reqs[i] = mem_read32(ctx, req_arr + i * 4u);
        for (uint32_t i = 0; i < saved_20; ++i) {
            const uint32_t *r = reqs + i * KEEY_REQ_WORDS;
            if ((r[0] & 0xFFu) != 3u) continue;
            if ((r[4] >> 16) == 0x0140u) { /* the bottom screen's */
                if (tops) {
                    bot_from = (uint32_t)top[tops - 1u] + 1u, bot_to = i + 1u;
                    left = reqs[top[0] * KEEY_REQ_WORDS + 2];
                    right = tops == 2u ? reqs[top[1] * KEEY_REQ_WORDS + 2] : left;
                }
                if (tops == 2u && !mem_read32(ctx, 0x1FF81080u) && left != right &&
                    reqs[top[0] * KEEY_REQ_WORDS + 4] == reqs[top[1] * KEEY_REQ_WORDS + 4])
                    right_from = (uint32_t)top[0] + 1u, right_to = (uint32_t)top[1] + 1u, right = left;
                break;
            }
            if (tops == 2u) break; /* not the layout known */
            top[tops++] = (int32_t)i;
        }
    }
    /* the top screen's display buffer object (gfx->0x50): its entries {address, format} at obj[0], obj[1] of them;
     * its line length at obj + 0x10. The picture's format as the game gives it (f_0057AC74 of the entry's). */
    uint32_t stride = 0u, fmt_id = 0u, found = 0u;
    if (bot_to) {
        const uint32_t obj = mem_read32(ctx, gfx + 0x50u);
        const uint32_t ents = obj ? mem_read32(ctx, obj) : 0u, count = obj ? mem_read32(ctx, obj + 4u) : 0u;
        for (uint32_t i = 0; ents && i < count && i < 4u && !found; ++i)
            if (mem_read32(ctx, ents + i * 8u) == left) fmt_id = (uint32_t)(int32_t)(int8_t)mem_read8(ctx, ents + i * 8u + 4u), found = 1u;
        stride = obj ? mem_read32(ctx, obj + 0x10u) : 0u;
    }
    if (!bot_to || !found) {
        ctx->r[0] = cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x005685C8));
        return;
    }
    ctx->r[0] = fmt_id;
    if (!keey_call_arm(ctx, 0x0057AC74u)) return;
    const uint32_t fmt = ctx->r[0];

    ctx->r[12] = 75u; /* the bottom screen kept: the last one made is shown */
    SVC(0x005685C8u, 0xF0u);

    ctx->r[0] = 3u; /* a replayed list, one image per refresh of the display */
    ctx->r[12] = 51u;
    SVC(0x005685C8u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    const uint64_t step_from = keey_ticks(ctx);

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x005685C8u, 0xF0u);
        const uint32_t is_last = ctx->r[1];
        const uint64_t image_from = keey_ticks(ctx);

        /* the list without the requests run for nothing; its last request flagged as the game flags its own last
         * (f_00949E2C: byte 1), for the end of the list to be told */
        uint32_t n = 0u;
        for (uint32_t i = 0; i < saved_20; ++i) {
            if (!is_last && i + 1u == bot_to) continue;
            if (i >= right_from && i < right_to) continue;
            for (uint32_t w = 0; w < KEEY_REQ_WORDS; ++w)
                mem_write32(ctx, req_arr + (n * KEEY_REQ_WORDS + w) * 4u, reqs[i * KEEY_REQ_WORDS + w]);
            ++n;
        }
        if (n < saved_20) mem_write8(ctx, req_arr + (n - 1u) * KEEY_REQ_WORDS * 4u + 1u, 1u);
        mem_write32(ctx, cl + 0x20u, n);
        mem_write32(ctx, cl + 0x24u, saved_24);
        mem_write32(ctx, cl + 0x28u, saved_28);
        mem_write32(ctx, cl + 0x30u, saved_30);
        mem_write32(ctx, cl + 0x34u, saved_34);
        mem_write8(ctx, g_nngx + 0x18u, saved_18);
        mem_write8(ctx, g_nngx + 0x11u, 0u);
        mem_write8(ctx, g_nngx + 0x12u, 0u);

        g_keey_reenter = 1u;
        ctx->r[0] = cl;
        int ok = keey_call_arm(ctx, 0x005685C8u);    /* the game's run of its list */
        g_keey_reenter = 0u;
        if (ok) ok = keey_call_arm(ctx, 0x0094B6BCu); /* nngxWaitCmdlistDone */

        ctx->r[12] = 53u; /* subframe_end */
        SVC(0x005685C8u, 0xF0u);
        if (!ok) return;

        /* the top screen's picture made shown (the game's swap, f_0094B570(0x400, left, right, line, format)), its
         * buffer index kept: the game's own swap, next step, shows this same picture */
        const uint32_t swap0 = mem_read32(ctx, g_nngx + 0x14Cu);
        ctx->r[13] -= 8u;
        mem_write32(ctx, ctx->r[13], fmt);
        ctx->r[0] = 0x400u, ctx->r[1] = left, ctx->r[2] = right, ctx->r[3] = stride;
        ok = keey_call_arm(ctx, 0x0094B570u);
        ctx->r[13] += 8u;
        if (!ok) return;
        mem_write32(ctx, g_nngx + 0x14Cu, swap0);

        ctx->r[0] = 2u; /* into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x005685C8u, 0xF0u);
        const uint64_t now = keey_ticks(ctx);
        keey_note(is_last ? &g_keey_last : &g_keey_image, now - image_from);

        if (!is_last) {
            ctx->r[12] = 63u; /* the time left before the next image, or straight to the last one when late */
            SVC(0x005685C8u, 0xF0u);
            const uint32_t sleep_lo = ctx->r[0], sleep_hi = ctx->r[1];
            /* an image between given up when, with it, the last would end past 32 ms into the step (the refresh comes
             * at 33.4), as Majora's Mask 3D's */
            const uint64_t sleep_ticks = ((uint64_t)sleep_hi << 32 | sleep_lo) * 268111856u / 1000000000u;
            const int late = sub + 1u < sub_count - 1u &&
                             now + sleep_ticks + g_keey_image + g_keey_last > step_from + 32u * KEEY_MS;
            if ((ctx->r[2] || late) && sub + 1u < sub_count - 1u) {
                sub = sub_count - 2u;
            } else if (sleep_lo || sleep_hi) {
                ctx->r[0] = sleep_lo;
                ctx->r[1] = sleep_hi;
                SVC(0x005685C8u, 0x0Au); /* svcSleepThread: the other threads run meanwhile */
            }
        }
    }
    /* the list as the game left it, run as the game runs it */
    for (uint32_t i = 0; i < saved_20 * KEEY_REQ_WORDS; ++i) mem_write32(ctx, req_arr + i * 4u, reqs[i]);
    mem_write32(ctx, cl + 0x20u, saved_20);

    RETURN_TO(saved_lr);
}

/* former hooks, passed through: the module is made again without translating anything */
RECOMP_OVERRIDE(0x005726C4) { CALL(RECOMP_ORIGINAL(0x005726C4)); }
RECOMP_OVERRIDE(0x0057DA6C) { CALL(RECOMP_ORIGINAL(0x0057DA6C)); }
RECOMP_OVERRIDE(0x0057DB7C) { CALL(RECOMP_ORIGINAL(0x0057DB7C)); }
RECOMP_OVERRIDE(0x005878C4) { CALL(RECOMP_ORIGINAL(0x005878C4)); }
RECOMP_OVERRIDE(0x0059EFF0) { CALL(RECOMP_ORIGINAL(0x0059EFF0)); }
RECOMP_OVERRIDE(0x0094B75C) { CALL(RECOMP_ORIGINAL(0x0094B75C)); }
