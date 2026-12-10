#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "overrides.h"

/*
 * Téléportation des essais de zones (bench-ref/zones-jeux.py, rien sans le réglage) : Inazuma Eleven 3, les trois
 * versions (module ina_main3ogre). Changement de carte en cours de partie : 0x13B314(objet, entrée de 0x78 octets)
 * est appelé à chaque image de jeu libre avec l'entrée de saut en attente, 0 s'il n'y en a pas. Une entrée : x, y, z
 * fx32 à +0x44..+0x4F, nom de la carte d'arrivée à +0x22, -1 à +0x43. INAZUMA3_WARP=<fichier> (lignes « appel carte
 * [x y z] ») ou INAZUMA3_WARPS (les mêmes, séparées par ';') : à l'appel n° <appel> sans saut en attente, on passe
 * une telle entrée, écrite dans le tampon de saut du jeu lui-même (objet carte 0x087DFAC0 + 0x5B1C).
 * (bench-ref/agent-inazuma : 340, 207 et 216 cartes atteintes ainsi dans Bomb Blast, Lightning Bolt et Ogre.)
 */
typedef struct { unsigned at; char map[16]; float x, y, z; int pos; } Warp3;
static Warp3 g_w3[1024];
static int g_n3 = -1, g_next3;
static unsigned g_f;

static void w3_add(const char *line) {
    Warp3 w = {0};
    const int k = sscanf(line, "%u %15[^; \t\r\n] %f %f %f", &w.at, w.map, &w.x, &w.y, &w.z);
    if (k >= 2 && g_n3 < 1024) { w.pos = k == 5; g_w3[g_n3++] = w; }
}

static void w3_load(void) {
    g_n3 = 0;
    for (const char *q = getenv("INAZUMA3_WARPS"); q && *q;) {
        w3_add(q);
        q = strchr(q, ';');
        if (q) ++q;
    }
    const char *p = getenv("INAZUMA3_WARP");
    FILE *f = p ? fopen(p, "r") : 0;
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) w3_add(line);
        fclose(f);
    }
    if (g_n3) fprintf(stderr, "[ie3warp] %d sauts\n", g_n3);
}

RECOMP_OVERRIDE_IN(ina_main3ogre, 0x13B314) {
    ++g_f;
    if (g_n3 < 0) w3_load();
    if (!ctx->r[1] && g_next3 < g_n3 && g_f >= g_w3[g_next3].at) {
        const Warp3 *w = &g_w3[g_next3++];
        const uint32_t e = 0x087DFAC0u + 0x5B1Cu;
        for (uint32_t i = 0; i < 0x78; ++i) mem_write8(ctx, e + i, 0);
        for (int i = 0; i < 15 && w->map[i]; ++i) mem_write8(ctx, e + 0x22 + i, (uint8_t)w->map[i]);
        mem_write8(ctx, e + 0x43, 0xFF);
        if (w->pos) {
            mem_write32(ctx, e + 0x44, (uint32_t)(int32_t)(w->x * 4096.f));
            mem_write32(ctx, e + 0x48, (uint32_t)(int32_t)(w->y * 4096.f));
            mem_write32(ctx, e + 0x4C, (uint32_t)(int32_t)(w->z * 4096.f));
        }
        ctx->r[1] = e;
        fprintf(stderr, "[ie3warp] appel %u : -> %s\n", g_f, w->map);
    }
    CALL(RECOMP_ORIGINAL_IN(ina_main3ogre, 0x13B314));
}
