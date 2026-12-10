#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "overrides.h"

/*
 * Téléportation des essais de zones (bench-ref/zones-jeux.py, rien sans le réglage) : téléportation dans Inazuma Eleven GO Chrono Stones Thunderflash/Wildfire (EUR), natif.
 * INAZUMA_WARP=<fichier> : lignes « appel carte x y z roty » ; à l'appel n° <appel> de la fonction
 * nngx « liste vidée » (une fois par image du jeu), le jeu reçoit la même réservation de saut de carte que
 * la commande de script qui appelle 0x003D8E40 depuis 0x002D9C20 : chaîne de la carte (0x001650A0), structure
 * {MapID, x, y, z, roty, soccer 0, RetMapID 0, ret pos 0} passée à 0x003D8E40(gestionnaire, &info, 0, 0),
 * gestionnaire = *(0x006146A4). La chaîne est rendue ensuite (0x0017D65C), comme le fait la commande.
 */

enum { W_HOOK = 0x005AA0D0u, W_SENTINEL = 0x005AA0D8u, W_GLOBAL = 0x006146A4u, W_STRMAKE = 0x001650A0u,
       W_RESERVE = 0x003D8E40u, W_STRFREE = 0x0017D65Cu };

typedef struct { unsigned at; char map[16]; float x, y, z, r; } Warp;
static Warp g_w[512];
static int g_n = -1, g_next;
static unsigned g_calls;

static void w_load(void) {
    g_n = 0;
    /* INAZUMA_WARPS: the same lines in the setting itself, separated by ';' (the Thor's tests: no file to push) */
    for (const char *q = getenv("INAZUMA_WARPS"); q && *q && g_n < 512;) {
        Warp w = {0};
        if (sscanf(q, "%u %15s %f %f %f %f", &w.at, w.map, &w.x, &w.y, &w.z, &w.r) >= 2) g_w[g_n++] = w;
        q = strchr(q, ';');
        if (q) ++q;
    }
    const char *p = getenv("INAZUMA_WARP");
    FILE *f = p ? fopen(p, "r") : 0;
    if (!f) return;
    char line[256];
    while (g_n < 512 && fgets(line, sizeof line, f)) {
        Warp w = {0};
        if (sscanf(line, "%u %15s %f %f %f %f", &w.at, w.map, &w.x, &w.y, &w.z, &w.r) >= 2) g_w[g_n++] = w;
    }
    fclose(f);
    fprintf(stderr, "[warp] %d sauts lus dans %s\n", g_n, p);
}

/* un appel imbriqué du code du jeu (repris de la surcharge de Yo-kai Watch) */
static int w_run(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    ctx->r[14] = W_SENTINEL;
    ctx->thumb = 0;
    ctx->r[15] = entry;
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
        if (ctx->r[15] == W_SENTINEL && !ctx->thumb) {
            ctx->exit = 0;
            if (gone) ctx->host->svc(ctx, 0xFEu);
            return 1;
        }
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) {
            gone = 1;
            ctx->host->svc(ctx, 0xFEu);
            continue;
        }
        if (ctx->exit) return 0;
        if (gone) ctx->host->svc(ctx, 0xFEu);
    }
}

static void w_jump(Context *ctx, const Warp *w) {
    uint32_t saved[16];
    memcpy(saved, ctx->r, sizeof saved);
    const uint32_t sp = (ctx->r[13] - 0x100u) & ~7u, s = sp + 0x80u, str = sp + 0x40u, info = sp + 0x10u;
    ctx->r[13] = sp;
    for (int i = 0; i < 16; ++i) mem_write8(ctx, s + i, (uint8_t)w->map[i]);
    mem_write32(ctx, str, 0);
    ctx->r[0] = str, ctx->r[1] = s, ctx->r[2] = sp + 0x60u;
    int ok = w_run(ctx, W_STRMAKE);
    const uint32_t mgr = mem_read32(ctx, W_GLOBAL);
    if (ok && mgr) {
        float v[4] = {w->x, w->y, w->z, w->r};
        mem_write32(ctx, info, mem_read32(ctx, str));
        for (int i = 0; i < 4; ++i) { uint32_t b; memcpy(&b, &v[i], 4); mem_write32(ctx, info + 4 + 4 * i, b); }
        for (uint32_t o = 0x14; o < 0x2C; o += 4) mem_write32(ctx, info + o, 0);
        ctx->r[0] = mgr, ctx->r[1] = info, ctx->r[2] = 0, ctx->r[3] = 0;
        ok = w_run(ctx, W_RESERVE);
        fprintf(stderr, "[warp] appel %u : %s (%.1f %.1f %.1f %.0f) gestionnaire %08X état %u -> %s\n", g_calls, w->map,
                w->x, w->y, w->z, w->r, mgr, mem_read32(ctx, mgr + 0x14), ok && ctx->r[0] ? "réservé" : "refusé");
        ctx->r[0] = str;
        w_run(ctx, W_STRFREE);
    } else {
        fprintf(stderr, "[warp] appel %u : %s impossible (chaîne %d, gestionnaire %08X)\n", g_calls, w->map, ok, mgr);
    }
    memcpy(ctx->r, saved, sizeof saved);
}

RECOMP_OVERRIDE(0x005AA0D0) {
    ++g_calls;
    if (g_n < 0) w_load();
    if (g_next < g_n && g_calls >= g_w[g_next].at) {
        const uint32_t ret = ctx->r[14];
        w_jump(ctx, &g_w[g_next++]);
        ctx->r[14] = ret;
        ctx->thumb = 0;
    }
    CALL(RECOMP_ORIGINAL(0x005AA0D0));
}
