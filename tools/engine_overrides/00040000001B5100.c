#include "overrides.h"
#include <math.h>
#include <string.h>

enum { PK_SENTINEL = 0x00547A48u, PK_NNGX = 0x006AF110u, PK_DEVICE = 0x006A3958u, PK_STATE = 0x0066ED30u, PK_BUFFERS = 0x0066ED34u };

static inline int pk_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = PK_SENTINEL;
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
        if (ctx->r[15] == PK_SENTINEL && !ctx->thumb) {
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

static inline int pk_call(Context *ctx, uint32_t entry, uint32_t a0) {
    ctx->r[0] = a0;
    return pk_call_arm_inner(ctx, entry);
}

static inline int pk_native(Context *ctx, uint32_t number) {
    ctx->r[12] = number;
    ctx->r[15] = 0x00400FA8u;
    ctx->host->svc(ctx, 0xF0u);
    return !ctx->exit;
}

static uint32_t g_pk_draw;  /* an image is being drawn: the matrices sent are the host's to place */
static float g_pk_alpha = 1.0f; /* how far in the step that image is */
static uint32_t g_pk_again; /* that image is not the step's first: what the draw itself advances was advanced already */
static uint32_t g_pk_cut;   /* the camera was cut to another place at this step: all its images are the step's own */
static uint32_t g_pk_seen;  /* the step's camera was looked at */
static uint32_t g_pk_step;  /* its number */
static uint32_t g_pk_shown; /* the step's last image was run and shown after its draw: the frame's end does not run it */

/* The way into a fight blurs each frame over the one before: the screen copied to a place that the next frame draws back
 * over itself, as much as its material's constant alpha says. The copy is kept once a step, as the game does, so the images
 * added do not blur it further: by the step's last image, or by its first at the step it starts (it is the picture). Each
 * image goes from that kept picture (the step before's) to the step's own by the time gone: what alpha leaves grows with it. */
static uint32_t pk_reads(Context *ctx, uint32_t at, uint32_t end, uint32_t place, float part) {
    static const uint32_t colours[6] = {0xC3u, 0xCBu, 0xD3u, 0xDBu, 0xF3u, 0xFBu};
    uint32_t where[6] = {0}, reads = 0u;
    while (at + 8u <= end) {
        const uint32_t header = mem_read32(ctx, at + 4u), extra = header >> 20 & 0xFFu;
        for (uint32_t w = 0; w <= extra; ++w) {
            const uint32_t reg = (header & 0xFFFFu) + (header >> 31 ? w : 0u), word = w ? at + 4u + w * 4u : at;
            for (uint32_t c = 0; c < 6u; ++c) if (reg == colours[c]) where[c] = word;
            if ((reg != 0x85u && reg != 0x95u && reg != 0x9Du) || mem_read32(ctx, word) != place) continue;
            reads = 1u;
            for (uint32_t c = 0; c < 6u && part > 0.0f; ++c) {
                const uint32_t colour = where[c] ? mem_read32(ctx, where[c]) : 0u, alpha = colour >> 24;
                if (!alpha || alpha == 0xFFu) continue;
                mem_write32(ctx, where[c], (colour & 0xFFFFFFu) | (uint32_t)(255.5f - (float)(255u - alpha) * part) << 24);
                where[c] = 0u;
            }
        }
        at += ((2u + extra + 1u) & ~1u) * 4u;
    }
    return reads;
}

static void pk_blur(Context *ctx, uint32_t list, uint32_t last) {
    static struct { uint32_t to, step, start; } known[4];
    uint32_t copy = 0u, to = 0u, begin = 0u, middle = 0u, end = 0u, sent = 0u;
    for (uint32_t k = 0, at = mem_read32(ctx, list + 0x18u); k < mem_read32(ctx, list + 0x20u); ++k, at += 28u) {
        const uint32_t kind = mem_read8(ctx, at), from = mem_read32(ctx, at + 4u);
        if (kind == 4u && !sent) copy = at, to = mem_read32(ctx, at + 8u), middle = 0u;
        else if (kind == 3u && copy) sent = 1u;
        if (kind != 1u) continue;
        /* a request goes up to the next one's start: what a list it calls comes back to is written after it */
        if (!begin) begin = from;
        if (copy && !middle) middle = from;
        if (sent) { end = from; break; }
    }
    if (!copy || !begin || middle < begin || end < middle || end - begin > 0x200000u) return;
    const uint32_t place = (to - 0x07000000u) >> 3;
    if (pk_reads(ctx, middle, end, place, 0.0f)) return; /* for this frame itself */
    uint32_t e = 0u;
    for (uint32_t k = 0; k < 4u; ++k) {
        if (known[k].to == to) { e = k; break; }
        if (known[k].step < known[e].step) e = k;
    }
    const uint32_t goes = known[e].to == to && known[e].step + 1u >= g_pk_step, again = goes && known[e].step == g_pk_step;
    if (!goes) known[e].start = g_pk_step;
    known[e].to = to, known[e].step = g_pk_step;
    if (goes && !last) pk_reads(ctx, begin, middle, place, g_pk_alpha);
    if (known[e].start == g_pk_step ? again : !last) mem_write32(ctx, copy + 4u, to);
}

/* the step's list run, waited for, its picture given to the host's queue */
static int pk_image(Context *ctx, uint32_t list, uint32_t last) {
    pk_blur(ctx, list, last);
    int ok = pk_call(ctx, 0x00547A44u, list);         /* nngxRunCmdlist(list) */
    if (ok) ok = pk_call(ctx, 0x005487C0u, 0u);       /* nngxWaitCmdlistDone */
    if (ok) ok = pk_call(ctx, 0x00547E64u, 0u);       /* nngxStopCmdlist: a request added later does not start it */
    if (!ok || !pk_native(ctx, 53u)) return 0;
    ctx->r[0] = 7u;
    return pk_native(ctx, 54u);
}

enum { PK_DRAWS = 1024, PK_WORDS = 1 << 19 };
static struct { uint32_t emitter, entry, at, words, image; } g_pk_drawn[PK_DRAWS];
static uint32_t g_pk_ndrawn, g_pk_word[PK_WORDS], g_pk_nword, g_pk_image;

enum { PK_DEVICE_WORDS = 0x334u / 4u };

/* 0x00400FA8(graphics): the three screens drawn into the step's list, after its update */
RECOMP_OVERRIDE(0x00400FA8) {
    const uint32_t lr = ctx->r[14], self = ctx->r[0];
    if (lr != 0x00401560u) {
        CALL(RECOMP_ORIGINAL(0x00400FA8));
        return;
    }
    ctx->r[12] = 50u;
    SVC(0x00400FA8u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    const uint32_t device = mem_read32(ctx, PK_DEVICE), buffers = mem_read32(ctx, PK_BUFFERS);
    ctx->r[0] = self, ctx->r[14] = lr;
    if (!enabled || mem_read32(ctx, device + 0xE8u)) {
        CALL(RECOMP_ORIGINAL(0x00400FA8));
        return;
    }
    const uint32_t list = device + 0x50u + mem_read32(ctx, device + 0xE0u) * 0x4Cu;
    /* the step before's list is over (it was waited for): not running */
    uint32_t keep[PK_DEVICE_WORDS];
    for (uint32_t w = 0; w < PK_DEVICE_WORDS; ++w) keep[w] = mem_read32(ctx, device + w * 4u);
    const uint32_t vb0 = mem_read32(ctx, buffers + 0x204u), vb1 = mem_read32(ctx, buffers + 0x24Cu);

    ctx->r[0] = 12u;
    ctx->r[12] = 51u;
    SVC(0x00400FA8u, 0xF0u);
    const uint32_t count = ctx->r[0] ? ctx->r[0] : 1u;
    for (uint32_t sub = 0; sub < count; ++sub) {
        const uint32_t last = sub + 1u == count;
        ctx->r[0] = sub, ctx->r[1] = count;
        if (!pk_native(ctx, 52u)) return;
        memcpy(&g_pk_alpha, &ctx->r[0], 4);
        g_pk_draw = 1u, g_pk_again = sub != 0u, ++g_pk_image;
        if (!sub) ++g_pk_step;
        if (!sub) g_pk_ndrawn = g_pk_nword = g_pk_cut = g_pk_seen = 0u;
        int ok = pk_call(ctx, 0x00400FA8u, self);
        g_pk_draw = 0u, g_pk_again = 0u;
        if (!ok || !pk_image(ctx, list, last)) return;
        if (last) break;
        for (uint32_t w = 0; w < PK_DEVICE_WORDS; ++w) mem_write32(ctx, device + w * 4u, keep[w]);
        mem_write32(ctx, buffers + 0x204u, vb0);
        mem_write32(ctx, buffers + 0x24Cu, vb1);
        ctx->r[0] = 0u;
        if (!pk_native(ctx, 63u)) return;
        if (ctx->r[2]) sub = count - 2u; /* late: straight to the last */
    }
    g_pk_shown = list;
    RETURN_TO(lr);
}

/* nngxRunCmdlist(list), at the frame's end */
RECOMP_OVERRIDE(0x00547A44) {
    if (g_pk_shown && ctx->r[14] == 0x00353CF4u) {
        const uint32_t mine = g_pk_shown == ctx->r[0];
        g_pk_shown = 0u;
        if (mine) { RETURN_TO(ctx->r[14]); return; }
    }
    CALL(RECOMP_ORIGINAL(0x00547A44));
}

/* A name for what the game computes on its stack just before sending it: what it is made from. Above the guest's
 * addresses, so never one a value is sent from. */
static uint32_t pk_name(uint32_t a, uint32_t b) { return 0x80000000u | ((a ^ b * 0x9E3779B1u) & 0x7FFFFFFFu); }

/* The matrix of a bone (its place times the inverse of the one its mesh was made in, that one at the bone +0xA8) turns
 * about the mesh's origin: between two steps a hand that turns fast would leave its arm, its fingers drawn out. Its
 * translation is put at the joint (sign 1) while the host places it, then taken back by the turn it was given (-1). */
static void pk_joint(Context *ctx, uint32_t bone, const uint32_t place[12], float sign) {
    float m[12], bind[12];
    for (uint32_t k = 0; k < 12u; ++k) {
        const uint32_t w = mem_read32(ctx, place[k]), b = mem_read32(ctx, bone + 0xA8u + k * 4u);
        memcpy(&m[k], &w, 4), memcpy(&bind[k], &b, 4);
    }
    float joint[3];
    for (uint32_t c = 0; c < 3u; ++c) joint[c] = -(bind[c] * bind[3] + bind[4u + c] * bind[7] + bind[8u + c] * bind[11]);
    for (uint32_t r = 0; r < 12u; r += 4u) {
        const float by = m[r + 3u] + sign * (m[r] * joint[0] + m[r + 1u] * joint[1] + m[r + 2u] * joint[2]);
        uint32_t w;
        memcpy(&w, &by, 4);
        mem_write32(ctx, place[r + 3u], w);
    }
}

RECOMP_OVERRIDE(0x00109328) { /* 3x4, with its header */
    if (g_pk_draw) {
        const uint32_t lr = ctx->r[14];
        if (lr == PK_SENTINEL) {
            CALL(RECOMP_ORIGINAL(0x00109328));
            return;
        }
        if (lr == 0x004B144Cu || lr == 0x004B14E4u) { /* f_004B0FA8: a texture's scale, rotation and place (r6 in the material) */
            uint32_t keep[4];
            for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
            ctx->r[0] = keep[1], ctx->r[1] = 12u, ctx->r[2] = 0x100u, ctx->r[3] = pk_name(ctx->r[6], mem_read32(ctx, ctx->r[13] + 0x334u));
            ctx->r[12] = 82u;
            SVC(0x00109328u, 0xF0u);
            for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
            if (!pk_call_arm_inner(ctx, 0x00109328u)) return;
            const uint32_t r0 = ctx->r[0];
            ctx->r[12] = 69u;
            SVC(0x00109328u, 0xF0u);
            ctx->r[0] = r0;
            RETURN_TO(lr);
            return;
        }
        const uint32_t to = ctx->r[0], from = ctx->r[1], header = ctx->r[2];
        uint32_t key = 0u;
        if (lr == 0x004B2048u) key = pk_name(ctx->r[5], 0u);      /* f_004B1DF4: a bone's matrix by the model's */
        else if (lr == 0x004B2154u) key = pk_name(ctx->r[4], 1u); /* the model's, no bone */
        const uint32_t bone = lr == 0x004B2048u ? ctx->r[5] - 0xD8u : lr == 0x004B2430u ? ctx->r[8] : 0u;
        uint32_t source[12], list[12], moved[3];
        for (uint32_t k = 0; k < 12u; ++k) source[k] = from + k * 4u, list[k] = to + (k < 3u ? 0x10u - k * 4u : k == 3u ? 0u : k < 8u ? 0x30u - k * 4u : 0x50u - k * 4u);
        for (uint32_t r = 0; bone && r < 3u; ++r) moved[r] = mem_read32(ctx, source[r * 4u + 3u]);
        if (bone) pk_joint(ctx, bone, source, 1.0f);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x00109328u, 0xF0u);
        for (uint32_t r = 0; bone && r < 3u; ++r) mem_write32(ctx, source[r * 4u + 3u], moved[r]);
        if (bone && g_pk_alpha >= 0.999f) ctx->r[12] = 0u; /* the step's own, as it is */
        else if (bone && ctx->r[12] && !g_pk_cut) pk_joint(ctx, bone, list, -1.0f);
        if (ctx->r[12] && !g_pk_cut) { RETURN_TO(lr); return; }
        ctx->r[0] = to, ctx->r[1] = from, ctx->r[2] = header; /* a cut: noted by the host, the step's own written over it */
    }
    CALL(RECOMP_ORIGINAL(0x00109328));
}

/* The combiner's constant colours in the commands of [at, end) put where they are at the image's time (an animation writes
 * them there), named by their owner; left so if `stay` is not 0, else put back by as many natives 69. How many. */
enum { PK_COLOURS = 32 };
static uint32_t pk_colours(Context *ctx, uint32_t at, uint32_t end, uint32_t owner, uint32_t stay) {
    uint32_t placed = 0u;
    while (at + 8u <= end && placed < PK_COLOURS) {
        const uint32_t header = mem_read32(ctx, at + 4u), reg = header & 0xFFFFu, extra = header >> 20 & 0xFFu;
        for (uint32_t k = 0; reg < 0x100u && k <= extra && placed < PK_COLOURS; ++k) {
            const uint32_t r = header >> 31 ? reg + k : reg, where = k ? at + 4u + k * 4u : at;
            if (r != 0xC3u && r != 0xCBu && r != 0xD3u && r != 0xDBu && r != 0xF3u && r != 0xFBu) continue;
            ctx->r[0] = where, ctx->r[1] = 1u, ctx->r[2] = 0x101u, ctx->r[3] = pk_name(owner, r);
            ctx->r[12] = 82u;
            ctx->host->svc(ctx, 0xF0u);
            if (stay) {
                const uint32_t colour = mem_read32(ctx, where);
                ctx->r[12] = 69u;
                ctx->host->svc(ctx, 0xF0u);
                mem_write32(ctx, where, colour);
            } else {
                ++placed;
            }
        }
        at += ((2u + extra + 1u) & ~1u) * 4u;
    }
    return placed;
}

/* A block of commands copied into the list (r2 where, r3 its size). Those written again when they change have two copies
 * serving in turn: named by what holds both. */
RECOMP_OVERRIDE(0x0035287C) {
    const uint32_t lr = ctx->r[14];
    if (!g_pk_draw || lr == PK_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x0035287C));
        return;
    }
    uint32_t keep[4], owner = ctx->r[2];
    if (lr == 0x004B2824u + 4u) owner = mem_read32(ctx, ctx->r[4] + 0x974u);
    else if (lr == 0x004B278Cu + 4u) owner = mem_read32(ctx, ctx->r[4] + 0x978u);
    else if (lr == 0x004B25C8u + 4u) owner = mem_read32(ctx, mem_read32(ctx, mem_read32(ctx, mem_read32(ctx, ctx->r[13] + 0x40u) + 0xCu) + 0x28u) + 0x2D4u);
    else if (lr == 0x004B266Cu + 4u) owner = mem_read32(ctx, mem_read32(ctx, mem_read32(ctx, mem_read32(ctx, ctx->r[13] + 0x40u) + 0xCu) + 0x28u) + 0x2D8u);
    for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
    uint32_t placed = keep[2] ? pk_colours(ctx, keep[2], keep[2] + keep[3], owner, 0u) : 0u;
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
    if (!pk_call_arm_inner(ctx, 0x0035287Cu)) return;
    for (; placed; --placed) {
        ctx->r[12] = 69u;
        SVC(0x0035287Cu, 0xF0u);
    }
    RETURN_TO(lr);
}

/* 0x00366044(effects r0, camera r1: projection, view at +0x40): the effects' camera, read in place; another one if the
 * effects have their own (vtable +0x14) */
RECOMP_OVERRIDE(0x00366044) {
    const uint32_t lr = ctx->r[14];
    if (!g_pk_draw || lr == PK_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x00366044));
        return;
    }
    const uint32_t self = ctx->r[0], view = ctx->r[1];
    if (!pk_call(ctx, mem_read32(ctx, mem_read32(ctx, self) + 0x14u), self)) return;
    const uint32_t camera = ctx->r[0] ? ctx->r[0] : view;
    for (uint32_t i = 0; i < 2u; ++i) {
        ctx->r[0] = 0x55u, ctx->r[1] = i ? 3u : 4u, ctx->r[2] = camera + i * 0x40u, ctx->r[3] = lr;
        ctx->r[12] = 68u;
        SVC(0x00366044u, 0xF0u);
    }
    for (uint32_t i = 0; i < 2u && g_pk_cut; ++i) ctx->r[12] = 69u, ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = self, ctx->r[1] = view;
    const int ok = pk_call_arm_inner(ctx, 0x00366044u);
    for (uint32_t i = 0; i < 2u && !g_pk_cut; ++i) {
        ctx->r[12] = 69u;
        SVC(0x00366044u, 0xF0u);
    }
    if (!ok) return;
    RETURN_TO(lr);
}

/* The effects (nw::eft) are advanced by their draw (f_0029C7C8: s0 the time passed, 0 in a second one; r3 not 0: drawn as
 * they are, the library's own pause): by the step's first image only */
RECOMP_OVERRIDE(0x0029C7C8) {
    if (g_pk_again) ctx->r[3] = 1u;
    CALL(RECOMP_ORIGINAL(0x0029C7C8));
}

/* An emitter's particles drawn (r1 = the list's cursor, the new one given back; r2 = the emitter): put on their way in what
 * was just written there. Native 83 knows a list by its vertices and its rank, and an effect over would give its own to the
 * next ones: the vertices' place is the emitter's name while it looks. */
/* The particles of a list (as sent: kept) that are pictures of a sheet (their effect's pattern, +0x188 bits 13 and 14 for its
 * two textures; a picture's size at +0x368 and +0x3E0): the picture changes at the step, only the rest of its way is placed. */
static void pk_sheets(Context *ctx, uint32_t from, const uint32_t *kept, uint32_t words, uint32_t emitter) {
    const uint32_t particle = mem_read32(ctx, emitter + 0xE0u), effect = particle ? mem_read32(ctx, particle + 0x144u) : 0u;
    const uint32_t sheets = effect ? mem_read32(ctx, effect + 0x188u) >> 13 & 3u : 0u;
    if (!sheets || g_pk_alpha >= 0.999f) return;
    for (uint32_t i = 0u; i + 42u <= words;) {
        const uint32_t head = kept[i + 1u];
        if (head == 0x000F02C0u && kept[i] >> 31 && kept[i + 3u] == 0x027F02C1u)
            for (uint32_t k = 0; k < 4u; ++k) { /* across then up, of each texture */
                const uint32_t at = i + (k & 2u ? 18u : 14u) - (k & 1u);
                uint32_t w[3] = {kept[at], mem_read32(ctx, from + at * 4u), mem_read32(ctx, effect + (k & 2u ? 0x3E0u : 0x368u) + (k & 1u) * 4u)};
                float v[3];
                memcpy(v, w, sizeof v);
                if (!(sheets >> (k >> 1) & 1u) || w[0] == w[1] || !(v[2] > 0.0f)) continue;
                const float by = (v[0] - v[1]) / (1.0f - g_pk_alpha);
                v[1] = v[0] - (by - rintf(by / v[2]) * v[2]) * (1.0f - g_pk_alpha);
                memcpy(&w[1], &v[1], 4);
                mem_write32(ctx, from + at * 4u, w[1]);
            }
        i += (2u + (head >> 20 & 0xFFu) + 1u) & ~1u;
    }
}

/* f_00341CA8: a pass drawn for as many frames as it counts (+4, one less each time; the light on a wild Pokemon that comes
 * out of the grass): the step's images are one of them, all with what was left at the first. */
RECOMP_OVERRIDE(0x00341CA8) {
    static struct { uint32_t self, left; } known[16];
    static uint32_t n, step;
    if (g_pk_draw) {
        const uint32_t self = ctx->r[0];
        if (step != g_pk_step) step = g_pk_step, n = 0u;
        uint32_t k = 0u;
        while (k < n && known[k].self != self) ++k;
        if (k < n) mem_write32(ctx, self + 4u, known[k].left);
        else if (!g_pk_again && n < 16u) known[n].self = self, known[n++].left = mem_read32(ctx, self + 4u);
    }
    CALL(RECOMP_ORIGINAL(0x00341CA8));
}

static uint32_t g_pk_emitter;
/* What the step's first image drew of each emitter, its particles where the step's advance draws them, kept for the images
 * after it: drawn again as they are, they stood one advance further than in the game's own image. Found again by the
 * emitter, its part drawn and how many times it was already in this image. shortcut: what does not fit is drawn as it is. */
static int pk_emitter(Context *ctx, uint32_t entry) {
    uint32_t at[16], was[16], n = 0u;
    const uint32_t from = ctx->r[1], emitter = ctx->r[2];
    const uint32_t name = (emitter ^ mem_read32(ctx, emitter + 0x24u) * 0x9E3779B1u ^ entry) | 1u; /* its place, its effect's number */
    const uint32_t *kept = 0;
    uint32_t to = 0u;
    if (g_pk_again) {
        for (uint32_t d = 0; d < g_pk_ndrawn; ++d) {
            if (g_pk_drawn[d].emitter != emitter || g_pk_drawn[d].entry != entry || g_pk_drawn[d].image == g_pk_image) continue;
            g_pk_drawn[d].image = g_pk_image;
            for (uint32_t w = 0; w < g_pk_drawn[d].words; ++w) mem_write32(ctx, from + w * 4u, g_pk_word[g_pk_drawn[d].at + w]);
            to = from + g_pk_drawn[d].words * 4u, kept = g_pk_word + g_pk_drawn[d].at;
            break;
        }
    }
    if (!to) {
        g_pk_emitter = 1u;
        const int ok = pk_call_arm_inner(ctx, entry);
        g_pk_emitter = 0u;
        if (!ok) return 0;
        to = ctx->r[0];
        const uint32_t words = (to - from) / 4u;
        if (!g_pk_again && g_pk_ndrawn < PK_DRAWS && words <= PK_WORDS - g_pk_nword) {
            g_pk_drawn[g_pk_ndrawn].emitter = emitter, g_pk_drawn[g_pk_ndrawn].entry = entry;
            g_pk_drawn[g_pk_ndrawn].at = g_pk_nword, g_pk_drawn[g_pk_ndrawn].words = words, g_pk_drawn[g_pk_ndrawn].image = g_pk_image;
            ++g_pk_ndrawn, kept = g_pk_word + g_pk_nword;
            for (uint32_t w = 0; w < words; ++w) g_pk_word[g_pk_nword++] = mem_read32(ctx, from + w * 4u);
        }
    }
    for (uint32_t i = from; i + 8u <= to && n < 16u;) {
        const uint32_t head = mem_read32(ctx, i + 4u);
        if ((head & 0x000FFFFFu) == 0x000F0200u) at[n] = i, was[n] = mem_read32(ctx, i), mem_write32(ctx, i, was[n] ^ name), ++n;
        i += 4u * ((2u + (head >> 20 & 0xFFu) + 1u) & ~1u);
    }
    ctx->r[0] = from, ctx->r[1] = to - from, ctx->r[12] = 83u;
    ctx->host->svc(ctx, 0xF0u);
    while (n--) mem_write32(ctx, at[n], was[n]);
    if (kept) pk_sheets(ctx, from, kept, (to - from) / 4u, emitter);
    pk_colours(ctx, from, to, name, 1u);
    ctx->r[0] = to;
    return 1;
}
#define PK_EMITTER(OVERRIDE, ORIGINAL, entry) \
    OVERRIDE { \
        const uint32_t lr = ctx->r[14]; \
        if (!g_pk_draw || g_pk_emitter) { \
            CALL(ORIGINAL); \
            return; \
        } \
        if (!pk_emitter(ctx, entry)) return; \
        RETURN_TO(lr); \
    }
PK_EMITTER(RECOMP_OVERRIDE(0x0029871C), RECOMP_ORIGINAL(0x0029871C), 0x0029871Cu)
PK_EMITTER(RECOMP_OVERRIDE(0x00299128), RECOMP_ORIGINAL(0x00299128), 0x00299128u)
PK_EMITTER(RECOMP_OVERRIDE(0x00299904), RECOMP_ORIGINAL(0x00299904), 0x00299904u)
PK_EMITTER(RECOMP_OVERRIDE(0x00299BCC), RECOMP_ORIGINAL(0x00299BCC), 0x00299BCCu)

/* Where a view (3x4) looks from compared with the step before's: a cut when the camera is another one, or when it goes or
 * turns in a step by far more than it did in the one before (60 units and 8 degrees from rest: the cuts of the cinematics
 * are 94 units at least, its moves 10 at most). Not a rigid view (a 2D projection's neighbour): not looked at. */
static void pk_look(Context *ctx, uint32_t view) {
    static uint32_t camera;
    static float m[12], eye[3], went, turned;
    float now[12], at[3], gone = 0.0f, trace = -1.0f;
    for (uint32_t k = 0; k < 12u; ++k) {
        const uint32_t w = mem_read32(ctx, view + k * 4u);
        memcpy(&now[k], &w, 4);
    }
    for (uint32_t r = 0; r < 12u; r += 4u)
        if (!(fabsf(now[r] * now[r] + now[r + 1u] * now[r + 1u] + now[r + 2u] * now[r + 2u] - 1.0f) < 0.01f)) return;
    g_pk_seen = 1u;
    for (uint32_t c = 0; c < 3u; ++c) {
        at[c] = -(now[c] * now[3] + now[4u + c] * now[7] + now[8u + c] * now[11]);
        gone += (at[c] - eye[c]) * (at[c] - eye[c]);
        trace += now[c] * m[c] + now[4u + c] * m[4u + c] + now[8u + c] * m[8u + c];
    }
    gone = sqrtf(gone);
    const float turn = acosf(fminf(fmaxf(trace * 0.5f, -1.0f), 1.0f)) * 57.29578f;
    g_pk_cut = camera != view || gone > 60.0f + 4.0f * went || turn > 8.0f + 4.0f * turned;
    went = g_pk_cut ? 0.0f : gone, turned = g_pk_cut ? 0.0f : turn;
    camera = view;
    memcpy(m, now, sizeof m), memcpy(eye, at, sizeof eye);
}

RECOMP_OVERRIDE(0x00109364) { /* 4x4, with its header: a projection, the view 0x40 after it in a camera, sent next */
    if (g_pk_draw) {
        const uint32_t to = ctx->r[0], from = ctx->r[1], header = ctx->r[2];
        if (!g_pk_again && !g_pk_seen) pk_look(ctx, from + 0x40u);
        ctx->r[12] = 22u;
        SVC(0x00109364u, 0xF0u);
        if (ctx->r[12] && !g_pk_cut) { RETURN_TO(ctx->r[14]); return; }
        ctx->r[0] = to, ctx->r[1] = from, ctx->r[2] = header;
    }
    CALL(RECOMP_ORIGINAL(0x00109364));
}

/* f_004B1510: a texture's generated places, then the six constant colours written in the list (r1 = where its cursor is) by
 * the material (the stack's third) */
RECOMP_OVERRIDE(0x004B1518) {
    const uint32_t lr = ctx->r[14], cursor = ctx->r[1], material = mem_read32(ctx, ctx->r[13] + 4u);
    if (!g_pk_draw || lr == PK_SENTINEL) {
        CALL(RECOMP_ORIGINAL(0x004B1518));
        return;
    }
    const uint32_t from = mem_read32(ctx, cursor);
    if (!pk_call_arm_inner(ctx, 0x004B1518u)) return;
    const uint32_t to = mem_read32(ctx, cursor), r0 = ctx->r[0];
    if (to >= from + 48u) pk_colours(ctx, to - 48u, to, material, 1u);
    ctx->r[0] = r0;
    RETURN_TO(lr);
}

/* f_004B0B14: the lights of what is drawn, turned as the camera sees them (r1 = what it is drawn with: the view at +4) */
static uint32_t g_pk_lights;
RECOMP_OVERRIDE(0x004B0B1C) {
    const uint32_t lr = ctx->r[14];
    if (!g_pk_draw || g_pk_lights) {
        CALL(RECOMP_ORIGINAL(0x004B0B1C));
        return;
    }
    uint32_t keep[4];
    for (uint32_t i = 0; i < 4u; ++i) keep[i] = ctx->r[i];
    ctx->r[0] = 0u, ctx->r[1] = 3u, ctx->r[2] = mem_read32(ctx, keep[1] + 4u), ctx->r[3] = 0u, ctx->r[12] = 68u;
    ctx->host->svc(ctx, 0xF0u);
    if (g_pk_cut) ctx->r[12] = 69u, ctx->host->svc(ctx, 0xF0u);
    for (uint32_t i = 0; i < 4u; ++i) ctx->r[i] = keep[i];
    g_pk_lights = 1u;
    const int ok = pk_call_arm_inner(ctx, 0x004B0B1Cu);
    g_pk_lights = 0u;
    if (!ok) return;
    const uint32_t r0 = ctx->r[0];
    if (!g_pk_cut) ctx->r[12] = 69u, ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0;
    RETURN_TO(lr);
}

/* values (kind 1: colours, 2: numbers) put on their way where they are, until native 69 */
static void pk_place(Context *ctx, uint32_t address, uint32_t words, uint32_t kind) {
    ctx->r[0] = address, ctx->r[1] = words, ctx->r[2] = kind, ctx->r[12] = 82u;
    ctx->host->svc(ctx, 0xF0u);
}

/* A 2D material (its two colours at +0x6C; at +0x78, after its textures (32 bytes each, +0x74 bits 0-1), the places of its
 * texture coordinates (x, y, turn, width, height, bits 2-3); +0x7C bit 3: they have been worked out, cleared by the game
 * when it changes one): placed, and worked out again. A place that goes by more than half its texture starts again from
 * the other side of it. */
static uint32_t pk_pane_material(Context *ctx, uint32_t m) {
    if (!m) return 0u;
    pk_place(ctx, m + 0x6Cu, 2u, 1u);
    const uint32_t bits = mem_read16(ctx, m + 0x74u), places = bits >> 2 & 3u, at = mem_read32(ctx, m + 0x78u) + (bits & 3u) * 32u;
    if (!places) return 1u;
    float now[15], on;
    for (uint32_t k = 0; k < places * 5u; ++k) {
        const uint32_t w = mem_read32(ctx, at + k * 4u);
        memcpy(&now[k], &w, 4);
    }
    pk_place(ctx, at, places * 5u, 2u);
    for (uint32_t k = 0; g_pk_alpha < 1.0f && k < places * 5u; ++k) {
        uint32_t w = mem_read32(ctx, at + k * 4u);
        memcpy(&on, &w, 4);
        const float by = (now[k] - on) / (1.0f - g_pk_alpha);
        if (k % 5u > 1u || !(fabsf(by) > 0.5f)) continue;
        on = now[k] - (by - rintf(by)) * (1.0f - g_pk_alpha);
        memcpy(&w, &on, 4);
        mem_write32(ctx, at + k * 4u, w);
    }
    mem_write8(ctx, m + 0x7Cu, mem_read8(ctx, m + 0x7Cu) & ~8u);
    return 2u;
}

/* The picture over the whole screen that a fade or a flash is made of (its four corners' colours): from nothing when it was
 * not there at the step before, however fast; but all of it at once when it comes to hide everything, as the game changes
 * the scene under it at that step. */
static void pk_fade(Context *ctx, uint32_t pane, uint32_t corners, uint32_t now[4]) {
    static struct { uint32_t pane, step, now[4], before[4]; } known[8];
    uint32_t e = 0u, hides = 1u;
    for (uint32_t k = 0; k < 8u; ++k) {
        if (known[k].pane == pane) { e = k; break; }
        if (known[k].step < known[e].step) e = k;
    }
    for (uint32_t k = 0; k < 4u; ++k) now[k] = mem_read32(ctx, corners + k * 4u), hides &= now[k] >> 24 == 0xFFu;
    if (known[e].pane != pane || known[e].step != g_pk_step) {
        const uint32_t there = known[e].pane == pane && known[e].step + 1u == g_pk_step;
        for (uint32_t k = 0; k < 4u; ++k) known[e].before[k] = there ? known[e].now[k] : now[k] & 0xFFFFFFu, known[e].now[k] = now[k];
        known[e].pane = pane, known[e].step = g_pk_step;
    }
    for (uint32_t k = 0; k < 4u && !hides && g_pk_alpha < 0.999f; ++k) {
        uint32_t c = 0u;
        for (uint32_t b = 0; b < 32u; b += 8u) {
            const float from = (float)(known[e].before[k] >> b & 0xFFu), to = (float)(now[k] >> b & 0xFFu);
            c |= (uint32_t)(from + (to - from) * g_pk_alpha + 0.5f) << b;
        }
        mem_write32(ctx, corners + k * 4u, c);
    }
}

/* A 2D pane drawn (nw::lyt's Drawer: r2 = the pane; its place at +0x48, its opacity at +0x46, its size at +0x3C, its
 * corners' colours, its materials): on its way while it is drawn */
static uint32_t g_pk_pane;
static int pk_pane(Context *ctx, uint32_t entry, uint32_t colours, uint32_t words, uint32_t material) {
    uint32_t r[4], m[9] = {0}, n = 1u, placed = 0u;
    for (uint32_t k = 0; k < 4u; ++k) r[k] = ctx->r[k];
    m[0] = mem_read32(ctx, r[2] + material);
    if (material == 0xD4u) /* a window: its frames' materials */
        for (uint32_t f = mem_read32(ctx, r[2] + 0xD0u), k = mem_read8(ctx, r[2] + 0xCDu); f && k && n < 9u; --k, f += 8u)
            m[n++] = mem_read32(ctx, f + 4u);
    ctx->r[0] = r[2], ctx->r[1] = 2u, ctx->r[2] = 0x48u, ctx->r[3] = 0x46u, ctx->r[12] = 64u;
    ctx->host->svc(ctx, 0xF0u);
    float size[2];
    const uint32_t wide = mem_read32(ctx, r[2] + 0x3Cu), high = mem_read32(ctx, r[2] + 0x40u);
    memcpy(&size[0], &wide, 4), memcpy(&size[1], &high, 4);
    const uint32_t fade = material == 0xA4u && size[0] >= 400.0f && size[1] >= 240.0f;
    uint32_t corners[4];
    if (fade) pk_fade(ctx, r[2], r[2] + colours, corners);
    else pk_place(ctx, r[2] + colours, words, 1u), ++placed;
    if (material != 0xF4u) pk_place(ctx, r[2] + 0x3Cu, 2u, 2u), ++placed; /* not a text: its lines are cut to its size */
    for (uint32_t k = 0; k < n; ++k) placed += pk_pane_material(ctx, m[k]);
    for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    g_pk_pane = 1u;
    const int ok = pk_call_arm_inner(ctx, entry);
    g_pk_pane = 0u;
    if (!ok) return 0;
    const uint32_t r0 = ctx->r[0]; /* where in the list */
    while (placed--) ctx->r[12] = 69u, ctx->host->svc(ctx, 0xF0u);
    for (uint32_t k = 0; k < 4u && fade; ++k) mem_write32(ctx, r[2] + colours + k * 4u, corners[k]);
    ctx->r[12] = 65u, ctx->host->svc(ctx, 0xF0u);
    for (uint32_t k = 0; k < n; ++k)
        if (m[k] && mem_read16(ctx, m[k] + 0x74u) & 0xCu) mem_write8(ctx, m[k] + 0x7Cu, mem_read8(ctx, m[k] + 0x7Cu) & ~8u);
    ctx->r[0] = r0;
    return 1;
}
#define PK_PANE(OVERRIDE, ORIGINAL, entry, colours, words, material) \
    OVERRIDE { \
        const uint32_t lr = ctx->r[14]; \
        if (!g_pk_draw || g_pk_pane) { \
            CALL(ORIGINAL); \
            return; \
        } \
        if (!pk_pane(ctx, entry, colours, words, material)) return; \
        RETURN_TO(lr); \
    }
PK_PANE(RECOMP_OVERRIDE(0x002A37CC), RECOMP_ORIGINAL(0x002A37CC), 0x002A37CCu, 0xA8u, 4u, 0xA4u) /* a picture */
PK_PANE(RECOMP_OVERRIDE(0x002A3998), RECOMP_ORIGINAL(0x002A3998), 0x002A3998u, 0xACu, 2u, 0xF4u) /* a text */
PK_PANE(RECOMP_OVERRIDE(0x002A344C), RECOMP_ORIGINAL(0x002A344C), 0x002A344Cu, 0xB4u, 4u, 0xD4u) /* a window */
