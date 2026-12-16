#include "overrides.h"
#include <stdlib.h>
#include <string.h>

/*
 * Star Fox 64 3D (EUR Rev 3, 0004000000049100) - 144 Hz mode, the Super Mario 3D Land way: the game draws every image.
 *
 * The game's threads are run one at a time by its own scheduler. The drawing one (0x00211006) waits its turn, then draws
 * the step's picture (0x0020EEBC: both screens' scenes recorded, the list sent) and marks the picture's buffer 2; the
 * showing one (0x0020EBF4) waits for that list and the picture before it (0x00210DFC), shows it (0x0039EE64, at once or
 * at the refresh, as 0x001F91BC says) and frees the buffer (0x0020ED28, 0x0021470C, 0x00210D30). Two refreshes a step.
 * Here the drawing thread makes the step's images but its last itself, the showing one at rest: the picture drawn again,
 * then shown and freed as that one does, no refresh waited. The last one is the game's own.
 *
 * SF_NOREDRAW=1 runs the original draw (a test: the game as it is).
 */

#define SF_LOOP_DRAW 0x002112E9u   /* the drawing loop's return from the picture */
#define SF_LOOP_SIGNAL 0x0021135Bu /* its return from waking the showing thread */

static uint32_t g_in;     /* an image made by this override */
static uint32_t g_bypass; /* test: the original, whatever the engine mode */
static uint32_t g_draw;   /* the game draws an image: what it sends is the host's to place */
static uint32_t g_image;  /* the image's number */
static uint32_t g_first;  /* the step's first image's */
static uint32_t g_last;   /* the step's last image: the game's own, until it is shown */
static uint32_t g_buffer; /* the buffer it is in */
static uint32_t g_app;

static float g_alpha = 1.0f; /* where the image is between the step before (0) and this one (1) */
static int sf_call(Context *ctx, uint32_t entry) {
    uint32_t gone = 0;
    const uint32_t sentinel = 0x0020EEBCu; /* an ARM return: no code of the game comes back there */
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
        if (ctx->exit == EXIT_UNWIND && ctx->host->lookup(ctx, ctx->r[15] | ctx->thumb)) {
            gone = 1;
            ctx->host->svc(ctx, 0xFEu);
            continue;
        }
        if (ctx->exit) return 0;
        if (gone) ctx->host->svc(ctx, 0xFEu);
    }
}
static int sf_call2(Context *ctx, uint32_t entry, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1;
    return sf_call(ctx, entry);
}
static void sf_native(Context *ctx, uint32_t number, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = number;
    ctx->host->svc(ctx, 0xF0u);
}
/* waits for the showing thread to be done with a buffer, as the drawing loop does (0x00211070) */
static int sf_wait_free(Context *ctx, uint32_t app, uint32_t buffer) {
    while (mem_read8(ctx, app + 0x19Cu + buffer) > 1u) {
        const uint32_t self = mem_read32(ctx, mem_read32(ctx, 0x007A9D6Cu) + 0x2BCu);
        if (!sf_call2(ctx, 0x0037925Du, self, 1u) || !sf_call2(ctx, 0x002BDAA5u, self, 0u) || !sf_call2(ctx, 0x0037925Du, self, 0u)) return 0;
    }
    return 1;
}
/* the showing thread's turn for one picture (0x0020EC6A), shown at once */
static int sf_show(Context *ctx, uint32_t app, uint32_t buffer) {
    const uint8_t f9 = mem_read8(ctx, app + 0x269u), fb = mem_read8(ctx, app + 0x26Bu);
    mem_write8(ctx, app + 0x269u, 1u), mem_write8(ctx, app + 0x26Bu, 1u); /* 0x001F6FFC: the list run without a refresh waited before */
    const int ran = sf_call2(ctx, 0x00210DFDu, app, 0u);
    mem_write8(ctx, app + 0x269u, f9), mem_write8(ctx, app + 0x26Bu, fb);
    if (!ran || !sf_call2(ctx, 0x0039EE65u, app, 0u)) return 0;
    mem_write8(ctx, app + 0xECu, 0u); /* shown: no refresh waited after */
    return sf_call2(ctx, 0x0020ED29u, app, buffer) &&
           sf_call2(ctx, 0x0021470Du, mem_read32(ctx, mem_read32(ctx, 0x0020ED24u)), mem_read32(ctx, app + 4u * buffer + 0x1F8u)) &&
           sf_call2(ctx, 0x00210D31u, app, buffer);
}

#define SF_NNGX 0x009F9F88u /* the library's state: +0x9C the list bound */
#define SF_RUN_WAIT 0x007AA5D5u /* the list run is waited for (0x001F722A) */

/* a request of a list as the GPU queue's own (id, its 7 words); 0: not one of the known ones */
static int sf_job(const uint32_t *r, uint32_t *j) {
    for (uint32_t w = 0; w < 8u; ++w) j[w] = 0u;
    switch (r[0] & 0xFFu) {
    case 0u:
        j[1] = r[1], j[2] = r[2], j[3] = r[3];
        return 1;
    case 1u:
        j[0] = 0x01u, j[1] = r[1], j[2] = r[2];
        return 1;
    case 2u:
        j[0] = 0x02u;
        j[1] = r[1], j[2] = r[2], j[3] = r[1] ? r[1] + (r[3] & 0x7FFFFFu) : 0u;
        j[4] = r[4], j[5] = r[5], j[6] = r[4] ? r[4] + (r[6] & 0x7FFFFFu) : 0u;
        j[7] = (r[1] ? 1u | (r[3] >> 23) << 8 : 0u) | (r[4] ? 1u | (r[6] >> 23) << 8 : 0u) << 16;
        return 1;
    case 3u: { /* the flags from its mode, as the game's own (0x00605AB8) */
        const uint32_t m = r[5];
        j[0] = 0x03u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4];
        j[5] = (m >> 6 & 1u) | (m << 8 & 0x700u) | (m << 9 & 0x7000u) | (m << 17 & 0x3000000u) | (m << 7 & 0x10000u) |
               (m >> 9 & 2u) | (m >> 6 & 0x20u) |
               ((r[4] & 0xFFFFu) >= (r[3] & 0xFFFFu) && r[4] >> 16 >= r[3] >> 16 ? 0u : 4u);
        return 1;
    }
    case 4u: /* a texture's copy */
        j[0] = 0x04u, j[1] = r[1], j[2] = r[2], j[3] = r[3], j[4] = r[4], j[5] = r[5];
        j[6] = 8u | ((r[4] & 0xFFFFu) || (r[5] & 0xFFFFu) ? 4u : 0u);
        return 1;
    }
    return 0;
}

/* nngxRunCmdlist(): an added image's list, run at once by the host, no interrupt raised: the game's time stands still,
 * its own threads are run in turn by this one, which would wait for that interrupt for ever */
RECOMP_OVERRIDE(0x0039F6C8) {
    if (!g_in) {
        CALL(RECOMP_ORIGINAL(0x0039F6C8));
        return;
    }
    const uint32_t lr = ctx->r[14], list = mem_read32(ctx, SF_NNGX + 0x9Cu), n = mem_read32(ctx, list + 0x20u);
    const uint32_t at = mem_read32(ctx, list + 0x18u), scratch = (ctx->r[13] - 0x80u) & ~7u;
    for (uint32_t i = mem_read32(ctx, list + 0x28u); i < n; ++i) {
        uint32_t r[7], j[8];
        for (uint32_t w = 0; w < 7u; ++w) r[w] = mem_read32(ctx, at + (i * 7u + w) * 4u);
        if (!sf_job(r, j)) continue;
        for (uint32_t w = 0; w < 8u; ++w) mem_write32(ctx, scratch + w * 4u, j[w]);
        sf_native(ctx, 80u, scratch, 0u);
    }
    mem_write32(ctx, list + 0x24u, n), mem_write32(ctx, list + 0x28u, n);
    mem_write32(ctx, SF_NNGX + 0xA0u, list);
    mem_write8(ctx, SF_RUN_WAIT, 0u); /* run: as its end's callback says */
    RETURN_TO(lr);
}

/* the picture (r0 = the application, r1 = 0) */
RECOMP_OVERRIDE(0x0020EEBD) {
    const uint32_t lr = ctx->r[14], app = ctx->r[0], a1 = ctx->r[1];
    if (g_in || lr != SF_LOOP_DRAW) {
        CALL(RECOMP_ORIGINAL(0x0020EEBD));
        return;
    }
    if (!g_bypass) g_bypass = getenv("SF_NOREDRAW") ? 2u : 1u;
    sf_native(ctx, 50u, app, a1);
    if (!ctx->r[12] || !ctx->r[0] || g_bypass == 2u) {
        ctx->r[0] = app, ctx->r[1] = a1, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x0020EEBD));
        return;
    }
    const uint32_t buffer = mem_read32(ctx, app + 0x200u) & 1u;
    if (!sf_wait_free(ctx, app, buffer ^ 1u)) return;
    /* the step before's last picture shown, at its refresh, as the showing thread waits for it (0x00210EC0) */
    while (mem_read8(ctx, app + 0xECu))
        if (!sf_call2(ctx, 0x002CBE99u, mem_read32(ctx, mem_read32(ctx, 0x007A9D6Cu) + 0x2BCu), 1000u)) return;
    sf_native(ctx, 81u, 2u, 0u); /* a step: two refreshes */
    sf_native(ctx, 51u, 12u, 0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        sf_native(ctx, 52u, sub, sub_count);
        memcpy(&g_alpha, &ctx->r[0], 4);
        g_draw = 1u, ++g_image;
        if (!sub) g_first = g_image;
        if (ctx->r[1]) {
            g_last = 1u, g_buffer = buffer, g_app = app;
            ctx->r[0] = app, ctx->r[1] = a1, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x0020EEBD));
            return;
        }
        g_in = 1u;
        int ok = sf_call2(ctx, 0x0020EEBDu, app, a1);
        g_draw = 0u;
        ok = ok && sf_show(ctx, app, buffer);
        g_in = 0u;
        if (ok) sf_native(ctx, 54u, 5u, 0u);
        sf_native(ctx, 53u, 0u, 0u);
        if (!ok) return;
        sf_native(ctx, 63u, 0u, 0u); /* no refresh waited between images (the host's queue paces them); when late, straight to the last */
        if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
    }
}

/* the showing thread woken for the step's last image: shown, then told to the host */
RECOMP_OVERRIDE(0x002BDAE9) {
    g_draw = g_last ? 0u : g_draw;
    if (!g_last || ctx->r[14] != SF_LOOP_SIGNAL) {
        CALL(RECOMP_ORIGINAL(0x002BDAE9));
        return;
    }
    const uint32_t lr = ctx->r[14];
    g_last = 0u;
    if (!sf_call2(ctx, 0x002BDAE9u, ctx->r[0], ctx->r[1]) || !sf_wait_free(ctx, g_app, g_buffer)) return;
    sf_native(ctx, 54u, 5u, 0u);
    sf_native(ctx, 53u, 0u, 0u);
    RETURN_TO(lr);
}

/*
 * Names. What is drawn is the step's own copy, at another address each step: each is named by what it copies.
 * The game's objects are drawn into a list of models (0x002BAA00: model, matrix), drawn later (0x00149704); a model's
 * parts (0x001F54A0) become the drawn items (0x00204B98), whose matrices the meshes send (0x0058A714).
 */
static uint32_t g_skeleton;         /* the object whose limbs are being drawn */
static uint32_t g_model_name[1024]; /* the list of models: whose each is */
static uint32_t g_model_rank[1024];
static uint32_t g_whose, g_part, g_scene, g_scene_n;
typedef struct { uint32_t item, name, image; } SfItem; /* image: the last drawn when it was made (its place is used again) */
static SfItem g_items[16384];

static uint32_t sf_mix(uint32_t h, uint32_t v) {
    h ^= v * 0x9E3779B1u;
    h = (h << 13 | h >> 19) * 0x85EBCA77u;
    return h ^ h >> 15;
}
/* several of the same name in one step (one image's): told apart by their rank */
static uint32_t sf_rank(uint32_t name, uint32_t tick, uint32_t reset) {
    static uint32_t names[4096], ticks[4096], n[4096];
    (void)reset;
    for (uint32_t h = name & 4095u, k = 0; k < 4096u; ++k, h = (h + 1u) & 4095u) {
        if (ticks[h] == tick && names[h] != name) continue;
        if (ticks[h] != tick) names[h] = name, ticks[h] = tick, n[h] = 0u;
        return sf_mix(name, n[h]++) | 1u;
    }
    return name | 1u;
}
static uint32_t g_step_tick = 1u, g_image_tick = 0x80000001u;

/* a skeleton's limbs: whose (its joints' table, its object) */
RECOMP_OVERRIDE(0x002BF10C) {
    g_skeleton = sf_mix(ctx->r[2], mem_read32(ctx, ctx->r[13] + 4u));
    CALL(RECOMP_ORIGINAL(0x002BF10C));
}
/* a model put in the list, for the object the game's registers point at (its arrays, its heap) */
RECOMP_OVERRIDE(0x002BAA00) {
    const uint32_t i = mem_read32(ctx, 0x00785320u);
    if (i < 1024u) {
        if (!i) ++g_step_tick;
        uint32_t name = sf_mix(ctx->r[0], ctx->r[14]);
        for (uint32_t k = 4; k < 12u; ++k) {
            const uint32_t v = ctx->r[k];
            if ((v >= 0x00700000u && v < 0x00C00000u) || (v >= 0x14000000u && v < 0x18000000u)) name = sf_mix(name, v);
        }
        if (ctx->r[14] == 0x00367D14u) name = sf_mix(name, g_skeleton);
        g_model_name[i] = sf_rank(name, g_step_tick, 0u);
    }
    CALL(RECOMP_ORIGINAL(0x002BAA00));
}
/* a model drawn: from the list (r5 its place there), or an object's own (r4) */
/* an explosion's pieces (0x0056F1B0: r6 theirs, r5 its place among them, the last taking an ended one's): by its life and
 * the step it was born at */
RECOMP_OVERRIDE(0x00304900) {
    const uint32_t lr = ctx->r[14];
    if (lr == 0x0056F410u) {
        static uint32_t step, steps;
        const uint32_t p = mem_read32(ctx, ctx->r[6] + 0x24u) + ctx->r[5] * 0x50u;
        if (step != g_first) step = g_first, ++steps;
        g_whose = sf_rank(sf_mix(sf_mix(ctx->r[6], mem_read32(ctx, p + 0x3Cu)), steps - mem_read32(ctx, p + 0x38u)), steps | 0x20000000u, 0u);
    } else
    g_whose = lr == 0x0014981Bu && ctx->r[5] < 1024u ? g_model_name[ctx->r[5]] : sf_mix(sf_mix(ctx->r[0], ctx->r[4]), lr);
    CALL(RECOMP_ORIGINAL(0x00304900));
}
RECOMP_OVERRIDE(0x001F54A1) {
    g_part = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x001F54A1));
}
RECOMP_OVERRIDE(0x00204B99) {
    const uint32_t item = (mem_read32(ctx, 0x007AB2C8u + 0x7Cu) + 3u) & ~3u, name = sf_mix(sf_mix(g_whose, g_part), ctx->r[1]);
    for (uint32_t h = (item >> 2) * 0x9E3779B1u >> 18, k = 0; k < 64u; ++k, h = (h + 1u) & 16383u)
        if (!g_items[h].item || g_items[h].item == item || k == 63u) {
            g_items[h].item = item, g_items[h].name = name, g_items[h].image = g_image;
            break;
        }
    CALL(RECOMP_ORIGINAL(0x00204B99));
}
static uint32_t sf_item_name(uint32_t item) {
    for (uint32_t h = (item >> 2) * 0x9E3779B1u >> 18, k = 0; k < 64u && g_items[h].item; ++k, h = (h + 1u) & 16383u)
        if (g_items[h].item == item) return g_items[h].image + 1u >= g_first ? g_items[h].name : 0u; /* this step's */
    return 0u;
}
static uint32_t sf_layer(uint32_t object);
static uint32_t g_key; /* the next matrix's name */
/* an item's, or, for the few not made by 0x00204B98, what it shows */
static uint32_t sf_item_key(Context *ctx, uint32_t item, uint32_t salt) {
    const uint32_t name = sf_item_name(item);
    return sf_rank(sf_mix(sf_mix(name ? name : mem_read32(ctx, item), g_scene), salt), g_image | 0x80000000u, 0u);
}
/* a mesh's own matrix (r5 its item) */
RECOMP_OVERRIDE(0x0058A714) {
    g_key = g_draw ? sf_item_key(ctx, ctx->r[5], 0u) : 0u;
    CALL(RECOMP_ORIGINAL(0x0058A714));
}
/* an effect's own (r5 its item) */
RECOMP_OVERRIDE(0x00596D18) {
    g_key = g_draw && !sf_layer(mem_read32(ctx, ctx->r[5] + 4u)) ? sf_item_key(ctx, ctx->r[5], 1u) : 0u;
    CALL(RECOMP_ORIGINAL(0x00596D18));
}
/* the view, sent for each eye (r5 in the loop): the meshes', the effects' */
static uint32_t g_view;
RECOMP_OVERRIDE(0x0058A5DC) {
    g_view = g_draw ? sf_rank(sf_mix(0x56494557u, g_scene), g_image | 0x80000000u, 0u) : 0u;
    CALL(RECOMP_ORIGINAL(0x0058A5DC));
}
RECOMP_OVERRIDE(0x00596BC0) {
    g_view = g_draw ? sf_rank(sf_mix(0x56494558u, g_scene), g_image | 0x80000000u, 0u) : 0u;
    CALL(RECOMP_ORIGINAL(0x00596BC0));
}
/* the time the materials' pictures scroll by, seconds (it starts over: not followed back). Read while the step is drawn,
 * a refresh sooner or later than the step before's: a thirtieth a step, as the console's, brought slowly to the game's */
RECOMP_OVERRIDE(0x005A9D50) {
    if (g_draw && ctx->r[14] == 0x0058A8A0u) {
        static float read, before, now;
        static uint32_t step;
        const float v = vfp_s(ctx, 0);
        if (step != g_first) {
            const float next = now + 1.0f / 30.0f, off = v - next;
            before = now, read = v, step = g_first;
            now = off > -0.1f && off < 0.1f ? next + off * 0.05f : v;
            if (now == v) before = v;
        }
        if (v == read) vfp_set_s(ctx, 0, before + (now - before) * g_alpha);
    }
    CALL(RECOMP_ORIGINAL(0x005A9D50));
}
/* a scene drawn (r0, r1: which of the two steps' items): its count goes back to none once drawn, and each item's sort key
 * (+4) is written over; the step's other images draw the same list again */
RECOMP_OVERRIDE(0x0036E2A9) {
    static struct { uint32_t at, image, n, list[2048]; } seen[32];
    const uint32_t at = ctx->r[0] + ctx->r[1] * 4u + 0x668u;
    g_scene = ctx->r[0];
    if (g_draw)
        for (uint32_t i = 0; i < 32u; ++i) {
            if (seen[i].at && seen[i].at != at) continue;
            const uint32_t list = ctx->r[0] + (ctx->r[1] << 13) + 0x678u;
            if (seen[i].at && seen[i].image == g_first && g_image != g_first) {
                mem_write32(ctx, at, seen[i].n);
                for (uint32_t w = 0; w < seen[i].n * 2u; ++w) mem_write32(ctx, list + 4u * w, seen[i].list[w]);
            } else {
                const uint32_t n = mem_read32(ctx, at);
                seen[i].at = at, seen[i].image = g_first, seen[i].n = n <= 1024u ? n : 0u;
                for (uint32_t w = 0; w < seen[i].n * 2u; ++w) seen[i].list[w] = mem_read32(ctx, list + 4u * w);
            }
            break;
        }
    CALL(RECOMP_ORIGINAL(0x0036E2A9));
}
/*
 * The 2D and the texts (0x00598B78): an object of its own each (r1; a text's is made anew at each step), its vertices
 * (+0x2C, as many as +0x1C) already where they are on the screen: x, y, z, a colour, u, v. Put there at the image's time
 * just before they are drawn; the step's last image puts back the game's own.
 */
enum { SF_VERTEX = 6u /* words */, SF_VERTICES = 2048u };
typedef struct { uint32_t name, step, image, n, fits, *was, *now; } Sf2D;
static Sf2D g_2d[2048];

static float sf_f(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static uint32_t sf_w(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
static uint32_t sf_between(uint32_t a, uint32_t b) { return sf_w(sf_f(a) + (sf_f(b) - sf_f(a)) * g_alpha); }
static uint32_t sf_tint(uint32_t a, uint32_t b) {
    uint32_t v = 0;
    for (uint32_t s = 0; s < 32u; s += 8u) {
        const float x = (float)(a >> s & 0xFFu), y = (float)(b >> s & 0xFFu);
        v |= (uint32_t)(x + (y - x) * g_alpha + 0.5f) << s;
    }
    return v;
}

/* is it the step before's, moved (the same piece of picture, or another of the same shape: an animation's next), not
 * another thing in its place, nor one put elsewhere at once? */
static uint32_t sf_2d_fits(const uint32_t *was, const uint32_t *now, uint32_t n) {
    const uint32_t *const was0 = was, *const now0 = now;
    for (uint32_t i = 0; i < n; ++i, was += SF_VERTEX, now += SF_VERTEX) {
        const uint32_t other = now[4] != was[4] || now[5] != was[5];
        for (uint32_t k = 0; k < 3u; ++k) {
            const float d = sf_f(now[k]) - sf_f(was[k]), d0 = sf_f(now0[k]) - sf_f(was0[k]);
            if (!(d > -160.0f && d < 160.0f) || (other && !(d - d0 > -1.0f && d - d0 < 1.0f))) return 0u;
        }
    }
    return 1u;
}
/* an object's name: its own address; the step's own copies (the texts), their letters (their places in the font) */
static uint32_t sf_2d_name(Context *ctx, uint32_t object) {
    static uint32_t objects[256], names[256], image, count;
    if (object < 0x16000000u) return object;
    if (image != g_image) image = g_image, count = 0u;
    for (uint32_t i = 0; i < count; ++i)
        if (objects[i] == object) return names[i]; /* drawn in several pieces */
    const uint32_t at = mem_read32(ctx, object + 0x2Cu), n = mem_read32(ctx, object + 0x1Cu);
    uint32_t name = sf_mix(n, g_scene);
    if (at >= 0x14000000u && at < 0x18000000u)
        for (uint32_t i = 0; i < n && i < SF_VERTICES; ++i)
            name = sf_mix(sf_mix(name, mem_read32(ctx, at + 24u * i + 16u)), mem_read32(ctx, at + 24u * i + 20u));
    name = sf_rank(name, g_image | 0x80000000u, 0u);
    if (count < 256u) objects[count] = object, names[count++] = name;
    return name;
}
static void sf_placed(Context *ctx, uint32_t at, uint32_t words) { /* the host leaves it */
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3];
    ctx->r[2] = 3u;
    sf_native(ctx, 82u, at, words);
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
}
static void sf_2d_place(Context *ctx, uint32_t object) {
    const uint32_t at = mem_read32(ctx, object + 0x2Cu), n = mem_read32(ctx, object + 0x1Cu), words = n * SF_VERTEX;
    if (!n || n > SF_VERTICES || at < 0x14000000u || at >= 0x18000000u) return;
    const uint32_t name = sf_2d_name(ctx, object);
    Sf2D *q = 0;
    for (uint32_t h = (name ^ name >> 13) & 2047u, k = 0; k < 16u; ++k, h = (h + 1u) & 2047u)
        if (g_2d[h].name == name) { q = &g_2d[h]; break; }
        else if (!q && g_2d[h].step + 1u < g_first && g_2d[h].image + 60u < g_image) q = &g_2d[h];
    if (!q || (q->name == name && q->image == g_image)) return;
    if (q->name != name || q->n != n) {
        uint32_t *room = realloc(q->was < q->now ? q->was : q->now, words * 8u);
        if (!room) return;
        q->was = room, q->now = room + words;
        q->name = name, q->n = n, q->step = 0u, q->image = 0u, q->fits = 0u;
    }
    if (q->step != g_first) { /* the step's: kept as the game wrote it */
        uint32_t *const t = q->was;
        const uint32_t known = q->image && q->image + 1u >= g_first;
        q->was = q->now, q->now = t, q->step = g_first;
        for (uint32_t w = 0; w < words; ++w) q->now[w] = mem_read32(ctx, at + 4u * w);
        q->fits = known && sf_2d_fits(q->was, q->now, n);
    }
    q->image = g_image;
    for (uint32_t w = 0; w < words; ++w) {
        const uint32_t a = q->was[w], b = q->now[w];
        uint32_t v = b;
        if (q->fits && a != b && g_alpha < 1.0f) {
            if (w % SF_VERTEX == 3u)
                v = sf_tint(a, b);
            else if (w % SF_VERTEX < 3u) v = sf_between(a, b);
        }
        mem_write32(ctx, at + 4u * w, v);
    }
    sf_placed(ctx, at, words);
}
/*
 * The particles: each step, 0x005817E0 makes a layer's quads anew (an object of the step's, around the layer's centre), one
 * for each of its particles in sight (0x30 bytes each, r5; the last takes the place of one that ends): each is followed by
 * what does not change in it, its life's length and its picture drawn at random, its age one step more.
 */
enum { SF_QUAD = 4u * SF_VERTEX };
typedef struct { uint32_t name, tick, age, known, was[SF_QUAD], now[SF_QUAD]; } SfParticle; /* around the world's centre */
static SfParticle g_particle[4096];
static struct { uint32_t object, tick, n; uint16_t of[512]; } g_layer[256];
static uint32_t g_quad_n, g_quad_at, g_quad_tick = 1u, g_layer_i;
static uint16_t g_quad[512];
static float g_centre[256][3];

/* a quad about to be written (r4; r5 its particle) */
RECOMP_OVERRIDE(0x002BA3F8) {
    if (ctx->r[14] == 0x005821B8u && g_quad_n < 512u) {
        static uint32_t image;
        if (image != g_image) image = g_image, ++g_quad_tick;
        if (!g_quad_n) g_quad_at = ctx->r[4];
        const uint32_t p = ctx->r[5], life = mem_read32(ctx, p + 40u), layer = mem_read32(ctx, ctx->r[13] + 0x94u);
        const uint32_t name = sf_rank(sf_mix(sf_mix(layer, life >> 16), mem_read32(ctx, p + 44u) >> 16), g_quad_tick | 0x40000000u, 0u);
        SfParticle *q = 0;
        for (uint32_t h = (name ^ name >> 13) & 4095u, k = 0; k < 16u; ++k, h = (h + 1u) & 4095u)
            if (g_particle[h].name == name) { q = &g_particle[h]; break; }
            else if (!q && g_particle[h].tick + 2u < g_quad_tick) q = &g_particle[h];
        if (q) {
            q->known = q->name == name && q->tick + 1u == g_quad_tick && q->age + 1u == (life & 0xFFFFu);
            q->name = name, q->tick = g_quad_tick, q->age = life & 0xFFFFu;
        }
        g_quad[g_quad_n++] = q ? (uint16_t)(q - g_particle) : 0xFFFFu;
    }
    CALL(RECOMP_ORIGINAL(0x002BA3F8));
}
/* a layer's quads written (r0 its object, its centre on the stack) */
RECOMP_OVERRIDE(0x002F2879) {
    if (ctx->r[14] == 0x00582428u && g_quad_n) {
        g_layer_i = (g_layer_i + 1u) & 255u;
        for (uint32_t i = 0; i < 256u; ++i) if (g_layer[i].object == ctx->r[0]) g_layer[i].object = 0u;
        g_layer[g_layer_i].object = ctx->r[0], g_layer[g_layer_i].tick = g_quad_tick, g_layer[g_layer_i].n = g_quad_n;
        for (uint32_t k = 0; k < 3u; ++k) g_centre[g_layer_i][k] = sf_f(mem_read32(ctx, ctx->r[13] + 0x6Cu + 4u * k));
        for (uint32_t i = 0; i < g_quad_n; ++i) {
            g_layer[g_layer_i].of[i] = g_quad[i];
            if (g_quad[i] == 0xFFFFu) continue;
            SfParticle *const q = &g_particle[g_quad[i]];
            memcpy(q->was, q->now, sizeof q->was);
            for (uint32_t w = 0; w < SF_QUAD; ++w) {
                const uint32_t v = mem_read32(ctx, g_quad_at + (i * SF_QUAD + w) * 4u), k = w % SF_VERTEX;
                q->now[w] = k < 3u ? sf_w(sf_f(v) + g_centre[g_layer_i][k]) : v;
            }
        }
        g_quad_n = 0u;
    }
    CALL(RECOMP_ORIGINAL(0x002F2879));
}
static uint32_t sf_layer(uint32_t object) {
    for (uint32_t i = 0; i < 256u; ++i)
        if (object && g_layer[i].object == object && g_layer[i].tick + 2u > g_quad_tick) return i + 1u;
    return 0u;
}
/* its quads put at the image's time, its centre (the matrix sent for it) left at the step's */
static void sf_layer_place(Context *ctx, uint32_t object) {
    const uint32_t l = sf_layer(object), at = mem_read32(ctx, object + 0x2Cu);
    if (!l || at < 0x14000000u || at >= 0x18000000u) return;
    for (uint32_t i = 0; i < g_layer[l - 1u].n; ++i) {
        if (g_layer[l - 1u].of[i] == 0xFFFFu) continue;
        const SfParticle *const q = &g_particle[g_layer[l - 1u].of[i]];
        if (!q->known || q->tick != g_layer[l - 1u].tick) continue;
        for (uint32_t w = 0; w < SF_QUAD; ++w) {
            const uint32_t k = w % SF_VERTEX, a = at + (i * SF_QUAD + w) * 4u;
            if (k < 3u) mem_write32(ctx, a, sf_w(sf_f(sf_between(q->was[w], q->now[w])) - g_centre[l - 1u][k]));
            else if (k == 3u) mem_write32(ctx, a, sf_tint(q->was[w], q->now[w]));
        }
    }
    sf_placed(ctx, at, g_layer[l - 1u].n * SF_QUAD);
}
RECOMP_OVERRIDE(0x001E7335) {
    if (g_draw && (ctx->r[14] & ~1u) == 0x00599110u) sf_2d_place(ctx, ctx->r[1]);
    if (g_draw && (ctx->r[14] & ~1u) == 0x0059519Cu) sf_layer_place(ctx, ctx->r[1]);
    CALL(RECOMP_ORIGINAL(0x001E7335));
}
/* what is sent with them: opacities, tints, by whose they are (r6 its item) */
static uint32_t sf_value(uint32_t name, uint32_t value, uint32_t colour) {
    static struct { uint32_t name, step, was, now, known; } v[4096];
    for (uint32_t h = (name ^ name >> 13) & 4095u, k = 0; k < 16u; ++k, h = (h + 1u) & 4095u) {
        if (v[h].name != name && v[h].name && v[h].step + 60u > g_first) continue;
        if (v[h].name != name) v[h].name = name, v[h].step = 0u;
        if (v[h].step != g_first) {
            v[h].known = v[h].step && v[h].step + 14u > g_first; /* drawn at the step before */
            v[h].was = v[h].now, v[h].now = value, v[h].step = g_first;
        }
        if (!v[h].known || v[h].now != value || v[h].was == value || g_alpha >= 1.0f) return value;
        if (!colour) return sf_between(v[h].was, value);
        return sf_tint(v[h].was, value);
    }
    return value;
}
static uint32_t sf_value_name(Context *ctx, uint32_t salt) {
    return sf_rank(sf_mix(sf_mix(sf_2d_name(ctx, mem_read32(ctx, ctx->r[6] + 4u)), g_scene), salt), g_image | 0x80000000u, 0u);
}
RECOMP_OVERRIDE(0x005991A8) {
    if (g_draw && ctx->r[14] == 0x00598D38u) vfp_set_s(ctx, 0, sf_f(sf_value(sf_value_name(ctx, 2u), sf_w(vfp_s(ctx, 0)), 0u)));
    CALL(RECOMP_ORIGINAL(0x005991A8));
}
RECOMP_OVERRIDE(0x00571A30) {
    if (g_draw && ctx->r[14] == 0x0058D260u) vfp_set_s(ctx, 0, sf_f(sf_value(sf_value_name(ctx, 3u), sf_w(vfp_s(ctx, 0)), 0u)));
    CALL(RECOMP_ORIGINAL(0x00571A30));
}
RECOMP_OVERRIDE(0x001EC151) {
    if (g_draw && ctx->r[14] == 0x0058D28Cu) ctx->r[1] = sf_value(sf_value_name(ctx, 4u), ctx->r[1], 1u);
    CALL(RECOMP_ORIGINAL(0x001EC151));
}
/* a thing put elsewhere at once (the ground's slabs, brought back ahead): another one from there on */
static uint32_t sf_far(Context *ctx, uint32_t key, uint32_t matrix) {
    static struct { uint32_t key, step, salt; float at[3]; } v[4096];
    for (uint32_t h = (key ^ key >> 13) & 4095u, k = 0; k < 16u; ++k, h = (h + 1u) & 4095u) {
        if (v[h].key != key && v[h].key && v[h].step + 60u > g_first) continue;
        if (v[h].step != g_first || v[h].key != key) {
            const uint32_t known = v[h].key == key;
            uint32_t far = 0u;
            for (uint32_t i = 0; i < 3u; ++i) {
                const float at = sf_f(mem_read32(ctx, matrix + 48u + 4u * i)), d = at - v[h].at[i];
                far |= !(d > -5000.0f && d < 5000.0f), v[h].at[i] = at;
            }
            v[h].salt = known ? v[h].salt + far : 0u, v[h].key = key, v[h].step = g_first;
        }
        return v[h].salt ? sf_mix(key, v[h].salt) | 1u : key;
    }
    return key;
}
/* a 4x4 matrix sent, by columns (r0: +8 its register, r1: the matrix): one that places (its last row 0 0 0 1) is put at
 * the image's time, under its name */
RECOMP_OVERRIDE(0x00376045) {
    const uint32_t r0 = ctx->r[0], r1 = ctx->r[1], lr = ctx->r[14];
    const uint32_t view = g_view && (lr & ~1u) == 0x0058A674u || g_view && (lr & ~1u) == 0x00596C78u;
    const uint32_t flat = g_draw && ((lr & ~1u) == 0x00229846u || (lr & ~1u) == 0x001EC114u); /* the 2D's (r6 its item) */
    const uint32_t key = view ? sf_mix(g_view, ctx->r[5])
                         : flat ? sf_rank(sf_mix(sf_2d_name(ctx, mem_read32(ctx, ctx->r[6] + 4u)), g_scene), g_image | 0x80000000u, 0u) : g_draw && g_key ? sf_far(ctx, g_key, r1) : 0u;
    g_key = 0u;
    if (!g_draw || !key || mem_read32(ctx, r1 + 12u) || mem_read32(ctx, r1 + 28u) || mem_read32(ctx, r1 + 44u) || mem_read32(ctx, r1 + 60u) != 0x3F800000u) {
        CALL(RECOMP_ORIGINAL(0x00376045));
        return;
    }
    const uint32_t r2 = ctx->r[2], r3 = ctx->r[3], rows = (ctx->r[13] - 0x100u) & ~15u, out = rows + 0x40u;
    for (uint32_t i = 0; i < 3u; ++i)
        for (uint32_t k = 0; k < 4u; ++k) mem_write32(ctx, rows + 16u * i + 4u * k, mem_read32(ctx, r1 + 16u * k + 4u * i));
    ctx->r[3] = key;
    sf_native(ctx, 78u, out, rows);
    const uint32_t done = ctx->r[12];
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[2] = r2, ctx->r[3] = r3;
    if (!done) {
        CALL(RECOMP_ORIGINAL(0x00376045));
        return;
    }
    const uint32_t at = mem_read32(ctx, 0x007AA5F4u); /* the list's cursor */
    mem_write32(ctx, at, mem_read32(ctx, r0 + 8u) | 0x80000000u), mem_write32(ctx, at + 4u, 0x000F02C0u);
    mem_write32(ctx, at + 8u, mem_read32(ctx, out)), mem_write32(ctx, at + 12u, 0x00FF02C1u);
    for (uint32_t i = 1; i < 12u; ++i) mem_write32(ctx, at + 12u + 4u * i, mem_read32(ctx, out + 4u * i));
    for (uint32_t k = 0; k < 4u; ++k) mem_write32(ctx, at + 60u + 4u * k, k ? 0u : 0x3F800000u);
    mem_write32(ctx, at + 76u, 0u);
    mem_write32(ctx, 0x007AA5F4u, at + 80u);
    RETURN_TO(lr);
}
