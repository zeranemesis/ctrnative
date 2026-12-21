#include "overrides.h"
#include <stdlib.h>

/*
 * Metroid: Samus Returns (EUR, 00040000001BFB00) - the game's own logic at the display's rate (144 on PC)
 *
 * MercurySteam's engine steps by the time measured: each frame, f_0013C608 reads the clock (0x0019E1E8) and gives the
 * time gone since the frame before (at most 1/30 s, times the game's speed) to all the update (s16 of f_001099B0's
 * loop, s0 of the step f_00112B80, of f_0012BAB0 ...). The rate is set by the frame end only: f_00156450 (called by
 * f_0012BB0C's 0x0013FDC4) shows the frame (0x00171DF8), then, less than 33 ms (0x21) after the frame before
 * (0x0017AB90: ms, kept at 0x0070AE50+0x44), sleeps the rest (0x0015237C, ms): 30 frames a second on the console.
 * With the console's refresh made faster by the host (CTRN_VBLANK_HZ, 144 in lancer-metroid-samus-returns-fluide.bat)
 * that sleep is left out: the game waits for the refresh only, each frame's time is 1/144 s (measured: 0.006944) and
 * all moves 144 times a second, its own logic (no image made between two steps).
 * At the console's refresh (no CTRN_VBLANK_HZ, or 60 and less) the game is as on the console.
 */

/* the frame limiter's sleep (from f_00156450 only): left out when the refresh is the host's faster one */
RECOMP_OVERRIDE(0x0015237C) {
    static int faster = -1;
    if (faster < 0) faster = getenv("CTRN_VBLANK_HZ") && atof(getenv("CTRN_VBLANK_HZ")) > 61.0;
    if (faster && ctx->r[14] == 0x00156498u) {
        /* the frame's start as if it had slept none: the time gone counted from it */
        mem_write32(ctx, 0x0070AE50u + 0x44u, mem_read32(ctx, 0x0070AE50u + 0x44u) - ctx->r[0]);
        RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0015237C));
}
