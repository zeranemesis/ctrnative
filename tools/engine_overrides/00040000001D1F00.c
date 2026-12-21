#include "overrides.h"

/* Kirby's Extra Epic Yarn (Good-Feel's engine, 30 steps a second, nngx). The step's draw tasks (0x005726C4 the top
 * screen's, 0x0057DA6C the right eye's, 0x0057DB7C the bottom screen's) are called once more for each added image, each
 * image with its own list, run, waited for and shown; the step's own image comes last, at its usual place. What moves is
 * put on its way from the step before by where the game reads it: the matrices by address (71, 22), the wool's vertices,
 * which the draws compute, by the curve and object they are of. A matrix copied on the stack: by its call. */

enum {
    KEEY_SENTINEL = 0x005726C8u, KEEY_GFX = 0x00AB0950u, KEEY_WOOL = 0x00AB0894u, KEEY_GC = 0x00AB0964u,
    KEEY_RING_VT = 0x00A5D448u, KEEY_NNGX = 0x00ADC120u
};

static uint32_t g_keey_in = 0u;     /* an image before the step's last is under way */
static uint32_t g_keey_last = 0u;   /* the step's last image: the game's own, until its frame's end */
static uint32_t g_keey_engine = 0u; /* the engine mode on at the last step */
static uint32_t g_keey_draw = 0u;   /* the game draws an image: what it sends is the host's to place */
static uint32_t g_keey_gen = 0u;    /* the image's number: the ranks below start again at each */
static uint32_t g_keey_sent = 0u;   /* what the last image sent to be placed: none, no image is added to the step */
static uint32_t g_keey_tr = 0u, g_keey_btm = 0u; /* the right eye's and the bottom screen's draw tasks */

static inline int keey_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    const uint32_t sentinel = KEEY_SENTINEL;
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

#define KEEY_ARM(entry) do { if (!keey_call_arm(ctx, (entry))) return 0; } while (0)

static void keey_host(Context *ctx, uint32_t native, uint32_t r0, uint32_t r1) {
    ctx->r[0] = r0, ctx->r[1] = r1, ctx->r[12] = native;
    ctx->host->svc(ctx, 0xF0u);
}

/* What a draw leaves advanced, as the step's update left it: the wool's vertices written so far (three counts), the
 * ring the draws take memory from (its cursor), how many frames running the right eye was drawn */
typedef struct { uint32_t wool[3], ring, ring_at, eye[2]; } KeeyState;
static void keey_state(Context *ctx, KeeyState *s, int put) {
    const uint32_t wool = mem_read32(ctx, KEEY_WOOL), gfx = mem_read32(ctx, KEEY_GFX);
    if (!put) {
        const uint32_t end = mem_read32(ctx, mem_read32(ctx, KEEY_GC) + 0x4Cu);
        s->ring = 0u;
        for (uint32_t n = mem_read32(ctx, end); n != end && !s->ring; n = mem_read32(ctx, n))
            if (mem_read32(ctx, mem_read32(ctx, n + 8u)) == KEEY_RING_VT) s->ring = mem_read32(ctx, n + 8u);
        for (uint32_t k = 0; k < 3u; ++k) s->wool[k] = wool ? mem_read32(ctx, wool + 4u + k * 4u) : 0u;
        s->ring_at = s->ring ? mem_read32(ctx, s->ring + 0x1Cu) : 0u;
        s->eye[0] = mem_read32(ctx, gfx + 0x108u), s->eye[1] = mem_read32(ctx, gfx + 0x10Cu);
        return;
    }
    for (uint32_t k = 0; wool && k < 3u; ++k) mem_write32(ctx, wool + 4u + k * 4u, s->wool[k]);
    if (s->ring) mem_write32(ctx, s->ring + 0x1Cu, s->ring_at);
    mem_write32(ctx, gfx + 0x108u, s->eye[0]), mem_write32(ctx, gfx + 0x10Cu, s->eye[1]);
}

/* the picture a screen's list was just transferred into made shown (as the frame's end does for the one before:
 * f_0094B570(screen, left, right, line, format)); nngx's count of its swaps left as it was */
static uint32_t keey_entry(Context *ctx, uint32_t obj) { return mem_read32(ctx, obj) + mem_read32(ctx, obj + 8u) * 8u; }
static int keey_swap(Context *ctx, uint32_t screen, uint32_t entry, uint32_t right, uint32_t stride) {
    const uint32_t at = KEEY_NNGX + (screen == 0x400u ? 0x14Cu : 0x150u), count = mem_read32(ctx, at);
    ctx->r[0] = (uint32_t)(int32_t)(int8_t)mem_read8(ctx, entry + 4u);
    KEEY_ARM(0x0057AC74u);
    ctx->r[13] -= 8u;
    mem_write32(ctx, ctx->r[13], ctx->r[0]);
    ctx->r[0] = screen, ctx->r[1] = mem_read32(ctx, entry);
    ctx->r[2] = right ? mem_read32(ctx, right) : 0u;
    ctx->r[3] = stride;
    const int ok = keey_call_arm(ctx, 0x0094B570u);
    ctx->r[13] += 8u;
    mem_write32(ctx, at, count);
    return ok;
}

/* the two screens' pictures being made (the frame's end goes on to the next ones) */
typedef struct { uint32_t top, right, top_line, bottom, bottom_line; } KeeyShow;
static void keey_show(Context *ctx, KeeyShow *s) {
    const uint32_t gfx = mem_read32(ctx, KEEY_GFX), top = mem_read32(ctx, gfx + 0x50u), bottom = mem_read32(ctx, gfx + 0x54u),
                   eye = mem_read32(ctx, gfx + 0x58u);
    const int both = mem_read8(ctx, gfx + 0x10Cu) && mem_read32(ctx, gfx + 0x108u) >= 2u && eye;
    s->top = keey_entry(ctx, top), s->right = both ? keey_entry(ctx, eye) : s->top, s->top_line = mem_read32(ctx, top + 0x10u);
    s->bottom = keey_entry(ctx, bottom), s->bottom_line = mem_read32(ctx, bottom + 0x10u);
}
static int keey_swaps(Context *ctx, const KeeyShow *s) {
    return keey_swap(ctx, 0x400u, s->top, s->right, s->top_line) && keey_swap(ctx, 0x401u, s->bottom, 0u, s->bottom_line);
}

/* an image before the step's last: the three screens' draws, their list run, waited for and emptied */
static int keey_image(Context *ctx, uint32_t task) {
    const uint32_t gfx = mem_read32(ctx, KEEY_GFX);
    const uint32_t list = gfx + 0x5Cu + mem_read32(ctx, gfx + 0xF4u) * 0x4Cu;
    ctx->r[0] = gfx;
    KEEY_ARM(0x0058717Cu); /* the step before's list waited for and emptied (nothing the second time) */
    ++g_keey_gen;
    g_keey_draw = 1u;
    ctx->r[0] = task;
    int ok = keey_call_arm(ctx, 0x005726C4u);
    if (ok && g_keey_tr) ctx->r[0] = g_keey_tr, ok = keey_call_arm(ctx, 0x0057DA6Cu);
    if (ok) ctx->r[0] = g_keey_btm, ok = keey_call_arm(ctx, 0x0057DB7Cu);
    g_keey_draw = 0u;
    if (!ok) return 0;
    /* as the frame's end (0x00587AA4) and its wait (f_0058717C) */
    ctx->r[0] = list;
    KEEY_ARM(0x00568550u);
    ctx->r[1] = ctx->r[0], ctx->r[0] = list;
    KEEY_ARM(0x005684E8u);
    ctx->r[0] = list;
    KEEY_ARM(0x005685C8u);
    KEEY_ARM(0x0094B6BCu);
    keey_host(ctx, 53u, 0u, 0u); /* after the run */
    KEEY_ARM(0x0056CB7Cu);
    KEEY_ARM(0x0094B6BCu);
    ctx->r[0] = list;
    KEEY_ARM(0x0056CBA0u);
    KeeyShow show;
    keey_show(ctx, &show);
    return keey_swaps(ctx, &show);
}

/* The wool: its outlines' vertices (5 floats: place, texture) are computed by the draws, from the springs the step's
 * update moved, into one buffer filled draw after draw (f_002A14C0(n) at the end of each piece). Each piece is noted at
 * the step's own image and put on its way in the others, followed by the object drawn (its matrix's address, or the
 * object itself) and its rank among that object's pieces: never by its place in the buffer, which moves with what is
 * drawn before it. */
enum { KEEY_PIECES = 4096, KEEY_FLOATS = 1 << 19 };
typedef struct { uint32_t name, n, at; } KeeyPiece;
static KeeyPiece g_keey_piece[2][KEEY_PIECES];
static float g_keey_float[2][KEEY_FLOATS];
static uint32_t g_keey_floats[2], g_keey_now = 0u; /* which of the two is this step's */
static float g_keey_alpha = 1.0f; /* the image's time in the step */
static uint32_t g_keey_drawn = 0u; /* the object whose wool f_0023DFA0 or f_0023E348 draws */
static KeeyPiece *keey_piece(uint32_t set, uint32_t name) {
    uint32_t h = name * 0x9E3779B1u >> 20;
    for (uint32_t k = 0; k < 64u; ++k, h = (h + 1u) & (KEEY_PIECES - 1u)) {
        KeeyPiece *p = &g_keey_piece[set][h];
        if (p->name == name || !p->name) return p;
    }
    return 0;
}
/* A character's pose is an object of its own (its matrix first), its curves too: Kirby's follow one another 0x4C bytes
 * apart. The character keeps one name from pose to pose: the same object's, or else the nearest one's of that row drawn
 * the step before and not taken yet. */
enum { KEEY_POSES = 256 };
typedef struct { uint32_t pose, id; } KeeyPose;
static KeeyPose g_keey_pose_now[KEEY_POSES], g_keey_pose_was[KEEY_POSES];
static uint32_t g_keey_poses = 0u, g_keey_poses_was = 0u;
static uint32_t g_keey_pose = 0u; /* the object f_0023DFA0 or f_0023E348 draws; 0: on the stack */
static uint32_t keey_character(uint32_t pose) {
    static uint32_t ids = 0u;
    uint32_t best = KEEY_POSES, far = 0x2000u;
    for (uint32_t i = 0; i < g_keey_poses; ++i) if (g_keey_pose_now[i].pose == pose) return g_keey_pose_now[i].id;
    if (!pose || g_keey_poses == KEEY_POSES) return 0u;
    for (uint32_t i = 0; i < g_keey_poses_was; ++i) {
        const uint32_t was = g_keey_pose_was[i].pose, gap = was > pose ? was - pose : pose - was;
        if (g_keey_pose_was[i].id && gap < far && gap % 0x4Cu == 0u) best = i, far = gap;
    }
    KeeyPose *p = &g_keey_pose_now[g_keey_poses++];
    p->pose = pose, p->id = best < KEEY_POSES ? g_keey_pose_was[best].id : ++ids;
    if (best < KEEY_POSES) g_keey_pose_was[best].id = 0u;
    return p->id;
}
static void keey_pieces_step(void) {
    for (uint32_t i = 0; i < g_keey_poses; ++i) g_keey_pose_was[i] = g_keey_pose_now[i];
    g_keey_poses_was = g_keey_poses, g_keey_poses = 0u;
    g_keey_now ^= 1u, g_keey_floats[g_keey_now] = 0u;
    for (uint32_t k = 0; k < KEEY_PIECES; ++k) g_keey_piece[g_keey_now][k].name = 0u;
}
static uint32_t keey_rank(uint32_t of) { /* of's n-th in this image */
    static uint32_t name[KEEY_PIECES], gen[KEEY_PIECES], n[KEEY_PIECES];
    uint32_t h = of * 0x9E3779B1u >> 20;
    for (uint32_t k = 0; k < 64u; ++k, h = (h + 1u) & (KEEY_PIECES - 1u)) {
        if (gen[h] != g_keey_gen) gen[h] = g_keey_gen, name[h] = of, n[h] = 0u;
        if (name[h] == of) return ++n[h];
    }
    return 0u;
}
/* strip a (na pairs of points, its two sides) cut where strip b (nb pairs) is: at the same parts of the length */
static float keey_gap(const float *s, uint32_t i) { /* from pair i to the next, along the first side */
    const float x = s[i * 10u + 10u] - s[i * 10u], y = s[i * 10u + 11u] - s[i * 10u + 1u], z = s[i * 10u + 12u] - s[i * 10u + 2u];
    return __builtin_sqrtf(x * x + y * y + z * z);
}
static void keey_strip(const float *a, uint32_t na, const float *b, uint32_t nb, float *out) {
    float la = 0.0f, lb = 0.0f, at = 0.0f, from = 0.0f;
    for (uint32_t i = 0; i + 1u < na; ++i) la += keey_gap(a, i);
    for (uint32_t i = 0; i + 1u < nb; ++i) lb += keey_gap(b, i);
    for (uint32_t i = 0, j = 0; i < nb; ++i) {
        const float want = lb > 0.0f ? at / lb * la : 0.0f;
        float gap = keey_gap(a, j);
        while (j + 2u < na && from + gap < want) from += gap, gap = keey_gap(a, ++j);
        float t = gap > 0.0f ? (want - from) / gap : 0.0f;
        t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
        for (uint32_t k = 0; k < 10u; ++k) out[i * 10u + k] = a[j * 10u + k] + (a[j * 10u + 10u + k] - a[j * 10u + k]) * t;
        if (i + 1u < nb) at += keey_gap(b, i);
    }
}
/* A piece not in the character's pose of the step before is taken from the one at the same depth there, cut as this one is, a closed outline turned
 * to where this one starts. 0: too far apart to be the same */
static int keey_pose(const float *a, uint32_t na, const float *b, uint32_t nb, float *out) {
    static float cut[20480];
    const uint32_t m = nb - 1u; /* a closed outline's last pair is its first */
    uint32_t turn = 0u;
    keey_strip(a, na, b, nb, cut);
#define KEEY_NEAR(p, i, j) (__builtin_fabsf((p)[(i) * 10u] - (p)[(j) * 10u]) + __builtin_fabsf((p)[(i) * 10u + 1u] - (p)[(j) * 10u + 1u]) < 0.02f)
    if (KEEY_NEAR(a, 0u, na - 1u) && KEEY_NEAR(b, 0u, m) && m > 2u) {
        float best = 1e30f;
        for (uint32_t t = 0; t < m; ++t) {
            float sum = 0.0f;
            for (uint32_t i = 0; i < m; ++i) {
                const float *c = cut + (i + t) % m * 10u, dx = c[0] - b[i * 10u], dy = c[1] - b[i * 10u + 1u];
                sum += dx * dx + dy * dy;
            }
            if (sum < best) best = sum, turn = t;
        }
    }
    for (uint32_t i = 0; i < nb; ++i) {
        const float *c = cut + (turn ? (i + turn) % m : i) * 10u;
        for (uint32_t k = 0; k < 10u; ++k) {
            out[i * 10u + k] = k % 5u < 3u ? c[k] : b[i * 10u + k]; /* the thread's texture: this pose's */
            if (k % 5u < 3u && !(__builtin_fabsf(c[k] - b[i * 10u + k]) < 1.0f)) return 0;
        }
    }
    return 1;
}
static void keey_wool(Context *ctx, uint32_t of, uint32_t n, uint32_t strip, uint32_t character) {
    const uint32_t wool = mem_read32(ctx, KEEY_WOOL), rank = keey_rank(of), floats = n * 5u;
    const uint32_t to = mem_read32(ctx, mem_read32(ctx, wool + 0x14u) + 0x79Cu) + mem_read32(ctx, wool + 4u) * 20u;
    const uint32_t name = ((of * 0x9E3779B1u) ^ (rank * 0x85EBCA77u)) | 1u;
    if (!rank || !n || floats > 20480u) return;
    uint32_t deep = 0u; /* the piece by its depth in its pose */
    if (character) {
        deep = mem_read32(ctx, to + 8u) * 0x9E3779B1u ^ character * 0xC2B2AE35u;
        deep = (deep ^ keey_rank(deep | 1u) * 0x85EBCA77u) | 1u;
    }
    if (g_keey_last) {
        KeeyPiece *p = keey_piece(g_keey_now, name);
        uint32_t *used = &g_keey_floats[g_keey_now];
        if (!p || p->name || *used + floats > KEEY_FLOATS) return;
        p->name = name, p->n = n, p->at = *used, *used += floats;
        for (uint32_t k = 0; k < floats; ++k) ((uint32_t *)g_keey_float[g_keey_now])[p->at + k] = mem_read32(ctx, to + k * 4u);
        KeeyPiece *d = deep ? keey_piece(g_keey_now, deep) : 0;
        if (d && !d->name) *d = *p, d->name = deep;
        return;
    }
    const KeeyPiece *p = keey_piece(g_keey_now ^ 1u, name);
    const int posed = !p || p->name != name;
    if (posed) {
        p = deep ? keey_piece(g_keey_now ^ 1u, deep) : 0;
        if (!p || p->name != deep || n < 4u || p->n < 4u) return;
    }
    const float *a = g_keey_float[g_keey_now ^ 1u] + p->at;
    static float b[20480], as[20480];
    for (uint32_t k = 0; k < floats; ++k) ((uint32_t *)b)[k] = mem_read32(ctx, to + k * 4u);
    if (posed) {
        if (!keey_pose(a, p->n / 2u, b, n / 2u, as)) return;
        a = as;
    } else if (p->n != n) { /* a strip cut otherwise, by how it bends: the step before's at the same parts of its length */
        if (!strip || n < 4u || p->n < 4u) return;
        keey_strip(a, p->n / 2u, b, n / 2u, as);
        a = as;
    }
    for (uint32_t k = 0; k < floats; ++k) {
        const float d = b[k] - a[k], most = k % 5u < 3u ? 8.0f : 0.5f;
        if (!(d <= most && d >= -most)) { if (k % 5u < 3u) return; continue; } /* elsewhere at once; a texture gone round */
        b[k] = a[k] + d * g_keey_alpha;
    }
    for (uint32_t k = 0; k < floats; ++k) mem_write32(ctx, to + k * 4u, ((uint32_t *)b)[k]);
}
/* who a piece is drawn for (the pieces of one character are drawn sorted by depth): the curve its points were taken
 * from (f_005BA19C, f_005BCA04), the object's matrix (r0) and the drawing's settings (r1) when they are the object's */
static uint32_t g_keey_curve = 0u;
static void keey_drawn(Context *ctx) {
    const uint32_t stack = ctx->r[13] - 0x20000u;
    g_keey_pose = ctx->r[0] - stack < 0x40000u ? 0u : ctx->r[0];
    g_keey_drawn = (ctx->r[0] - stack < 0x40000u ? 0u : ctx->r[0]) ^ (ctx->r[1] - stack < 0x40000u ? 0u : ctx->r[1] * 0x85EBCA77u) ^
                   g_keey_curve * 0x9E3779B1u;
}
RECOMP_OVERRIDE(0x005BA19C) {
    if (!g_keey_curve) g_keey_curve = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x005BA19C));
}
RECOMP_OVERRIDE(0x005BCA04) {
    if (!g_keey_curve) g_keey_curve = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x005BCA04));
}
RECOMP_OVERRIDE(0x0023DFA0) {
    keey_drawn(ctx);
    CALL(RECOMP_ORIGINAL(0x0023DFA0));
}
RECOMP_OVERRIDE(0x0023E348) {
    keey_drawn(ctx);
    CALL(RECOMP_ORIGINAL(0x0023E348));
}
RECOMP_OVERRIDE(0x002A14C0) { /* n vertices of one more piece written */
    if (g_keey_draw && ctx->r[14] != 0x00748354u) { /* those: the squares of a pattern, still, the camera goes over them */
        const uint32_t lr = ctx->r[14];
        uint32_t of = ctx->r[4];
        if (lr == 0x0023E8D4u) of = g_keey_drawn, g_keey_curve = 0u;
        else if (lr == 0x003157E0u || lr == 0x00347498u) of = ctx->r[7];
        else if (lr == 0x0038E760u) of = ctx->r[6];
        else if (lr == 0x003CB1C8u || lr == 0x003E94B0u) of = ctx->r[5];
        if (of - (ctx->r[13] - 0x20000u) < 0x40000u) of = 0u; /* on the stack: by the call alone */
        keey_wool(ctx, of ^ lr << 8, ctx->r[0], lr == 0x0023E8D4u || lr == 0x0023A66Cu, lr == 0x0023E8D4u ? keey_character(g_keey_pose) : 0u);
    }
    CALL(RECOMP_ORIGINAL(0x002A14C0));
}

/* DRAW_ROOT: the top screen's draw task, the first of the four */
RECOMP_OVERRIDE(0x005726C4) {
    const uint32_t task = ctx->r[0], lr = ctx->r[14];
    if (g_keey_in) {
        CALL(RECOMP_ORIGINAL(0x005726C4));
        return;
    }
    keey_host(ctx, 50u, 0u, 0u); /* engine mode on? */
    g_keey_engine = ctx->r[12] ? ctx->r[0] : 0u;
    if (!g_keey_engine || !g_keey_btm) {
        ctx->r[0] = task, ctx->r[14] = lr;
        CALL(RECOMP_ORIGINAL(0x005726C4));
        return;
    }
    keey_host(ctx, 81u, 2u, 0u); /* a step two refreshes long */
    keey_host(ctx, 51u, 2u, 0u); /* the game draws each image */
    const uint32_t count = ctx->r[0] && g_keey_sent ? ctx->r[0] : 1u;
    keey_pieces_step();
    KeeyState state;
    keey_state(ctx, &state, 0);
    for (uint32_t sub = 0; sub < count; ++sub) {
        keey_host(ctx, 52u, sub, count);
        const uint32_t alpha = ctx->r[0];
        __builtin_memcpy(&g_keey_alpha, &alpha, 4);
        if (ctx->r[1]) { /* the last: the game's own, handed to the host at its frame's end */
            g_keey_last = 1u, g_keey_draw = 1u, g_keey_sent = 0u, ++g_keey_gen;
            ctx->r[0] = task, ctx->r[14] = lr;
            CALL(RECOMP_ORIGINAL(0x005726C4));
            return;
        }
        g_keey_in = 1u;
        const int ok = keey_image(ctx, task);
        g_keey_in = 0u;
        if (!ok) return;
        keey_state(ctx, &state, 1);
        keey_host(ctx, 54u, 5u, 0u); /* into the host's queue */
        keey_host(ctx, 63u, 0u, 0u); /* straight to the last when late */
        if (ctx->r[2] && sub + 1u < count - 1u) sub = count - 2u;
    }
}
RECOMP_OVERRIDE(0x0057DA6C) { /* DRAW_EXT_ROOT: the right eye's */
    g_keey_tr = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x0057DA6C));
}
RECOMP_OVERRIDE(0x0057DB7C) { /* DRAW_LOW_ROOT: the bottom screen's */
    g_keey_btm = ctx->r[0];
    CALL(RECOMP_ORIGINAL(0x0057DB7C));
}

/* Gpu::WaitDrawDone, the frame's end: the step's last image handed to the host after it */
RECOMP_OVERRIDE(0x005878C4) {
    const uint32_t lr = ctx->r[14], self = ctx->r[0];
    KeeyShow show;
    g_keey_draw = 0u;
    if (!g_keey_last) {
        CALL(RECOMP_ORIGINAL(0x005878C4));
        return;
    }
    g_keey_last = 0u;
    keey_show(ctx, &show);
    ctx->r[0] = self;
    const int ok = keey_call_arm(ctx, 0x005878C4u);
    if (!ok) return;
    const uint32_t r0 = ctx->r[0];
    if (!keey_call_arm(ctx, 0x0094B6BCu)) return; /* its list to the end */
    if (!keey_swaps(ctx, &show)) return; /* the game's own end shows the step before's picture */
    keey_host(ctx, 54u, 5u, 0u);
    keey_host(ctx, 53u, 0u, 0u);
    ctx->r[0] = r0;
    RETURN_TO(lr);
}

/* The lock left at 0x00587A18 in the frame's end, before it compares the refreshes counted (gfx+0x100, +0x104) with
 * those it read before showing the pictures (r7, r8): in engine mode they are made to differ, so the game runs its list
 * at once, here, rather than from the VSync callback in another thread at the next refresh */
RECOMP_OVERRIDE(0x005A07C4) {
    if (g_keey_engine && ctx->r[14] == 0x00587A1Cu) {
        ctx->r[7] = ~mem_read32(ctx, ctx->r[4] + 0x100u);
        ctx->r[8] = ~mem_read32(ctx, ctx->r[4] + 0x104u);
    }
    CALL(RECOMP_ORIGINAL(0x005A07C4));
}

/* ScreenCapture: counts its wait down, then copies the picture drawn so far: once a step, from its own image */
RECOMP_OVERRIDE(0x00276438) {
    if (g_keey_in) RETURN_TO(ctx->r[14]);
    CALL(RECOMP_ORIGINAL(0x00276438));
}

/* A matrix sent from a copy on the stack has no address of its own: named by the call that sends it (its return
 * address) and its rank among that call's in this image */
enum { KEEY_CALLS = 64 };
static uint32_t keey_stack_name(uint32_t lr) {
    static uint32_t at[KEEY_CALLS], gen[KEEY_CALLS], n[KEEY_CALLS];
    for (uint32_t h = 0; h < KEEY_CALLS; ++h) {
        if (at[h] && at[h] != lr) continue;
        if (gen[h] != g_keey_gen) at[h] = lr, gen[h] = g_keey_gen, n[h] = 0u;
        return ((lr * 0x9E3779B1u) ^ (++n[h] * 0x85EBCA77u)) | 1u;
    }
    return 0u;
}
/* the matrices sent: (r0 = where in the list, r1 = the matrix, r2 = the header) */
RECOMP_OVERRIDE(0x00105944) { /* 3x4 */
    if (g_keey_draw) {
        ++g_keey_sent;
        const uint32_t from = ctx->r[1], r3 = ctx->r[3];
        const uint32_t stack = from - (ctx->r[13] - 0x20000u) < 0x40000u;
        uint32_t key = 0u;
        if (ctx->r[14] == 0x00356568u && g_keey_pose) { /* a character's wool: its own matrix, its shadows' on the stack */
            const uint32_t of = keey_character(g_keey_pose) * 0xC2B2AE35u ^ 0x00356568u;
            key = (!stack ? of : of ^ (keey_rank(of | 1u) + 1u) * 0x85EBCA77u) | 1u;
        } else if (stack && ctx->r[14] == 0x00844B94u) { /* a bead's shadow, by its caller's r4 (the bead, pushed): by the
            * call's rank, a bead taken gave the others' shadows its place for a step */
            const uint32_t of = mem_read32(ctx, ctx->r[13]) * 0xC2B2AE35u ^ 0x00844B94u;
            key = (of ^ (keey_rank(of | 1u) + 1u) * 0x85EBCA77u) | 1u;
        } else if (stack) key = keey_stack_name(ctx->r[14]);
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x00105944u, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00105944));
}
RECOMP_OVERRIDE(0x00105980) { /* 4x4 */
    if (g_keey_draw) {
        ++g_keey_sent;
        ctx->r[12] = 22u;
        SVC(0x00105980u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x00105980));
}
