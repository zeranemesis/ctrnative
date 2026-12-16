#include "overrides.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Mario Party: Star Rush (EUR, 000400000019BE00) - the game draws every image itself (Super Mario 3D Land's way; below)
 *
 * Nd Cube's loop (30 steps a second, the game waits for two refreshes a step): f_001BBF34 (called by f_001BBFA8's
 * loop through the frame object's vt+0x4C) updates (0x002BAD1C, 0x002BABD0, the task tree 0x002BA878, 0x00109B90,
 * 0x00105194), then ends in f_00108468(gfx): the previous list waited for (nngxWaitCmdlistDone 0x002B96E8), the
 * scene written by the callbacks at gfx+0x118 and +0x12C into the step's list (gfx+0xF0 + [gfx+0xFC]*4, its nngx list
 * at +4), the display buffers of the picture made the step before shown by f_001159E4(display, left, right, 240,
 * 0x8051) (0x400 top, 0x401 bottom; it fills the GSP framebuffer record at once), the buffer indexes turned
 * (gfx+0x8C -> +0x90 the buffer this list's transfers write into, +0xB8 -> +0xBC bottom, +0xE4 -> +0xE8 right eye),
 * then the list run (nngxRunCmdlist 0x00115898, called at 0x00108DF8) and not waited for.
 * At that run, a step that is not redrawn (a start, a loading: no scene drawn) runs its own list once, waited for, its picture given to
 * the host's queue (native 54, r0 7). nngx's
 * state: +0x11 running, +0x12, +0x18, +0xA0 the list run.
 */

enum {
    MPSR_G_NNGX = 0x00485980u, MPSR_RUN = 0x00115898u, MPSR_SENTINEL = 0x0011589Cu, MPSR_WAIT = 0x002B96E8u,
    MPSR_RET = 0x00108DFCu, MPSR_REQS = 64, MPSR_REQ_WORDS = 7
};

static uint32_t g_mpsr_reenter = 0u;

static inline int mpsr_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MPSR_SENTINEL;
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
        if (ctx->r[15] == MPSR_SENTINEL && !ctx->thumb) {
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
static inline int mpsr_call_arm(Context *ctx, uint32_t entry) { return mpsr_call_arm_inner(ctx, entry); }

/* ---- The redraw (Super Mario 3D Land's way): the game's own draw at every image ----
 * The step's scene is written by one call, gfx->vt[8](gfx, 0) (from 0x00104FE8, called at 0x00104214 after the step's updates;
 * Mario Party: The Top 100's way, the same engine): it fills the list the step writes into (gfx+0xF0 + [gfx+0xF8]*4, its nngx list at +4),
 * empty before it, whole after it (the scene, its transfers); nothing after it in the step adds to it. Here that call
 * is made once per image added, the list run, waited for, the picture its transfers made shown (native 54, 7), its
 * header put back empty; then the game's own draw, its list run and shown at once the same way, and the frame's end
 * does not run it again (0x00115898 at lr 0x00108DFC: run twice, the game would take two steps a step). The matrices
 * the draw sends through nw::gfx's 0x00208FC8 (3x4) and 0x00209004 (4x4) are placed by the host at the image's time,
 * the bones and the 2D panes where they are while they are drawn (68, 64, 82); only the vertices the game writes into
 * the list (the ropes) are blended by the host's list pass (native 51, 12). */
enum { MPSR_GFX_PTR = 0x00462468u, MPSR_DRAW_RET = 0x00104218u, MPSR_HEADER = 0x60u, MPSR_CALLS = 4096 };
static uint32_t g_mpsr_draw = 0u;  /* the scene is being written: the matrices sent are the host's to place */
static uint32_t g_mpsr_gen = 0u;   /* the draw's number: the passes below start again at each */
static uint32_t g_mpsr_fresh = 0u; /* the list the step's last draw wrote, already run and shown: the frame's end's run skipped */
static uint32_t g_mpsr_ok = 0u;
static uint32_t g_mpsr_step = 1u, g_mpsr_last = 0u; /* the step's number; its last image is being drawn */
static float g_mpsr_alpha = 1.0f; /* how far in the step the image drawn is */
static uint32_t g_mpsr_mesh = 0u, g_mpsr_pane = 0u, g_mpsr_effect = 0u, g_mpsr_material = 0u; /* a mesh, a pane, an effect, a material being drawn, placed */
static uint32_t g_mpsr_call_name[MPSR_CALLS], g_mpsr_call_gen[MPSR_CALLS], g_mpsr_call_n[MPSR_CALLS];
/* A model drawn (r0 = the model: its place at +0x17C; r1 = the context: the camera at +0x104, its view at +0x208). One that
 * the game puts elsewhere in a step (a barrel's model given to the next barrel) is not on its way there: shown at the
 * step's place. shortcut: told by its speed (over 4 times the step before's and a tenth of its distance to the camera) */
static uint32_t g_mpsr_model = 0u, g_mpsr_camera = 0u, g_mpsr_elsewhere = 0u;
RECOMP_OVERRIDE(0x00199844) {
    if (g_mpsr_draw) {
        static struct { uint32_t model, step, elsewhere; float at[3], by; } known[4096];
        const uint32_t model = ctx->r[0], camera = mem_read32(ctx, ctx->r[1] + 0x104u);
        g_mpsr_model = model, g_mpsr_camera = camera;
        float at[3], gone = 0.0f, far = 0.0f;
        for (uint32_t k = 0; k < 3u; ++k) {
            const uint32_t w = mem_read32(ctx, model + 0x188u + k * 16u);
            memcpy(&at[k], &w, 4);
        }
        uint32_t e = (model >> 2) * 2654435761u >> 20;
        for (uint32_t probe = 0; probe < 16u && known[e].model != model && known[e].step + 1u >= g_mpsr_step; ++probe) e = (e + 1u) & 4095u;
        if (known[e].model != model || known[e].step + 1u < g_mpsr_step) {
            known[e].elsewhere = 0u, known[e].by = 0.0f;
        } else if (known[e].step != g_mpsr_step) {
            for (uint32_t r = 0; r < 3u; ++r) {
                float v[4];
                for (uint32_t k = 0; k < 4u; ++k) {
                    const uint32_t w = mem_read32(ctx, camera + 0x208u + r * 16u + k * 4u);
                    memcpy(&v[k], &w, 4);
                }
                const float seen = v[0] * at[0] + v[1] * at[1] + v[2] * at[2] + v[3];
                far += seen * seen, gone += (at[r] - known[e].at[r]) * (at[r] - known[e].at[r]);
            }
            gone = sqrtf(gone);
            known[e].elsewhere = gone > 4.0f * known[e].by + 0.1f * sqrtf(far);
            known[e].by = gone;
        }
        known[e].model = model, known[e].step = g_mpsr_step;
        for (uint32_t k = 0; k < 3u; ++k) known[e].at[k] = at[k];
        g_mpsr_elsewhere = known[e].elsewhere && !g_mpsr_last; /* the step's last image: told to the host */
    }
    CALL(RECOMP_ORIGINAL(0x00199844));
}

/* A matrix copied on the stack (a model's place seen by the camera) has no address of its own: named by what it is of,
 * the call that sends it, the model, its instance and the camera; the same model sent again by the same camera in this
 * draw (the other eye) by its pass */
static uint32_t mpsr_stack_name(Context *ctx) {
    uint32_t name = ctx->r[14] * 0x9E3779B1u ^ g_mpsr_model;
    name = (name ^ name >> 15) * 0x85EBCA77u ^ (ctx->r[14] == 0x00199F8Cu ? ctx->r[9u] + 1u : 0u);
    name = (name ^ name >> 13) * 0xC2B2AE3Du ^ g_mpsr_camera;
    name = (name ^ name >> 16) * 0x9E3779B1u | 1u;
    uint32_t h = name >> 20;
    for (uint32_t probe = 0; probe < 64u; ++probe, h = (h + 1u) & (MPSR_CALLS - 1u)) {
        if (g_mpsr_call_gen[h] != g_mpsr_gen) g_mpsr_call_gen[h] = g_mpsr_gen, g_mpsr_call_name[h] = name, g_mpsr_call_n[h] = 0u;
        else if (g_mpsr_call_name[h] != name) continue;
        return name + g_mpsr_call_n[h]++ * 2u;
    }
    return 0u;
}

RECOMP_OVERRIDE(0x0027C67C) { /* 3x4: by its address, or its name on the stack; a mesh's bone is placed with its mesh */
    if (g_mpsr_draw && !g_mpsr_mesh && !g_mpsr_elsewhere) {
        const uint32_t from = ctx->r[1], r3 = ctx->r[3];
        const uint32_t key = from + 0x20000u >= ctx->r[13] && from <= ctx->r[13] + 0x20000u ? mpsr_stack_name(ctx) : 0u;
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x0027C67Cu, 0xF0u);
        ctx->r[3] = r3;
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0027C67C));
}

RECOMP_OVERRIDE(0x0027C6B8) { /* 4x4 */
    if (g_mpsr_draw) {
        ctx->r[12] = 22u;
        SVC(0x0027C6B8u, 0xF0u);
        if (ctx->r[12] != 0) RETURN_TO(ctx->r[14]);
    }
    CALL(RECOMP_ORIGINAL(0x0027C6B8));
}

/* values (type 1: colours) put on their way where they are, until native 69 */
static void mpsr_place(Context *ctx, uint32_t address, uint32_t words, uint32_t type) {
    ctx->r[0] = address, ctx->r[1] = words, ctx->r[2] = type, ctx->r[12] = 82u;
    ctx->host->svc(ctx, 0xF0u);
}

/* a texture's places (every `every` words, the first at `from`): the same, but for one that goes from a picture of its
 * texture to the next at each step (by sixteenths of it, the sun's crown of a mini-game): not across them */
static void mpsr_place_texture(Context *ctx, uint32_t address, uint32_t words, uint32_t type, uint32_t from, uint32_t every, uint32_t axes) {
    float now[64], on;
    for (uint32_t k = 0; k < words && k < 64u; ++k) {
        const uint32_t w = mem_read32(ctx, address + k * 4u);
        memcpy(&now[k], &w, 4);
    }
    mpsr_place(ctx, address, words, type);
    if (g_mpsr_alpha >= 1.0f) return;
    for (uint32_t k = from; k < words && k < 64u; ++k) {
        if ((k - from) % every >= axes) continue;
        const uint32_t w = mem_read32(ctx, address + k * 4u);
        memcpy(&on, &w, 4);
        const float by = (now[k] - on) / (1.0f - g_mpsr_alpha) * 16.0f;
        if (on == now[k] || fabsf(now[k] * 16.0f - rintf(now[k] * 16.0f)) > 0.02f || fabsf(by) < 0.5f || fabsf(by - rintf(by)) > 0.02f) continue;
        uint32_t back;
        memcpy(&back, &now[k], 4);
        mem_write32(ctx, address + k * 4u, back);
    }
}

/* A mesh with bones drawn (r0 = the mesh: its pieces at +0x10, +0x14 of them, 0x34 bytes each: how many bones at +2,
 * which ones from +4; r2 = the pose: its bones' places at +0x14): the bones it takes put on their way where they are
 * while it is drawn */
RECOMP_OVERRIDE(0x00279B40) {
    if (!g_mpsr_draw || g_mpsr_mesh || g_mpsr_elsewhere) {
        CALL(RECOMP_ORIGINAL(0x00279B40));
        return;
    }
    const uint32_t lr = ctx->r[14], pieces = mem_read32(ctx, ctx->r[0] + 0x10u), n = mem_read32(ctx, ctx->r[0] + 0x14u);
    const uint32_t places = mem_read32(ctx, ctx->r[2] + 0x14u);
    uint32_t r[4], placed = 0u;
    uint8_t taken[512] = {0};
    for (uint32_t k = 0; k < 4u; ++k) r[k] = ctx->r[k];
    for (uint32_t p = pieces; places && p < pieces + (n < 256u ? n : 256u) * 0x34u; p += 0x34u) {
        const uint32_t bones = mem_read8(ctx, p) & 3u ? mem_read16(ctx, p + 2u) : 1u; /* a rigid piece: its one bone */
        for (uint32_t k = 0; k < bones && k < 20u; ++k) {
            const uint32_t bone = mem_read16(ctx, p + 4u + k * 2u);
            if (bone >= sizeof taken || taken[bone]) continue;
            taken[bone] = 1u, ++placed;
            ctx->r[0] = 0u, ctx->r[1] = 3u, ctx->r[2] = places + bone * 0x30u, ctx->r[3] = 0u, ctx->r[12] = 68u;
            ctx->host->svc(ctx, 0xF0u);
        }
    }
    for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    if (!placed) {
        CALL(RECOMP_ORIGINAL(0x00279B40));
        return;
    }
    g_mpsr_mesh = 1u;
    const int ok = mpsr_call_arm(ctx, 0x00279B40u);
    g_mpsr_mesh = 0u;
    if (!ok) return;
    const uint32_t r0 = ctx->r[0];
    while (placed--) ctx->r[12] = 69u, ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0;
    RETURN_TO(lr);
}

/* A model's material sent (r2 = the material: its colours at +0x24, its texture matrices at +0x58, worked out in there,
 * then sent by 0x001CDDEC: r2 = where, r3 = how many vec4): on their way where they are while they are sent */
static int mpsr_placed(Context *ctx, uint32_t entry, uint32_t address, uint32_t words, uint32_t type) {
    uint32_t r[4];
    for (uint32_t k = 0; k < 4u; ++k) r[k] = ctx->r[k];
    if (type) mpsr_place(ctx, address, words, type);
    else mpsr_place_texture(ctx, address, words, 0u, 3u, 4u, 1u);
    for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    g_mpsr_material = entry;
    const int ok = mpsr_call_arm(ctx, entry);
    g_mpsr_material = 0u;
    if (!ok) return 0;
    const uint32_t r0 = ctx->r[0];
    ctx->r[12] = 69u, ctx->host->svc(ctx, 0xF0u);
    ctx->r[0] = r0;
    return 1;
}
RECOMP_OVERRIDE(0x003A0F0C) {
    const uint32_t lr = ctx->r[14];
    if (!g_mpsr_draw || g_mpsr_material == 0x003A0F0Cu) {
        CALL(RECOMP_ORIGINAL(0x003A0F0C));
        return;
    }
    if (mpsr_placed(ctx, 0x003A0F0Cu, ctx->r[2] + 0x24u, 13u, 1u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x001CDDEC) {
    const uint32_t lr = ctx->r[14];
    if (!g_mpsr_draw || g_mpsr_material == 0x001CDDECu) {
        CALL(RECOMP_ORIGINAL(0x001CDDEC));
        return;
    }
    const uint32_t outer = g_mpsr_material;
    const int ok = mpsr_placed(ctx, 0x001CDDECu, ctx->r[2], ctx->r[3] * 4u, 0u);
    g_mpsr_material = outer;
    if (ok) RETURN_TO(lr);
}

/* A 2D material (its two colours at +0x6C; at +0x78, after its textures (32 bytes each, +0x74 bits 0-1), the places of
 * its texture coordinates (5 floats each, bits 2-3); +0x7C bit 3: they have been worked out, cleared by the game when it
 * changes one): placed, and worked out again */
static uint32_t mpsr_pane_material(Context *ctx, uint32_t m) {
    if (!m) return 0u;
    mpsr_place(ctx, m + 0x6Cu, 2u, 1u);
    const uint32_t bits = mem_read16(ctx, m + 0x74u), places = bits >> 2 & 3u;
    if (!places) return 1u;
    mpsr_place_texture(ctx, mem_read32(ctx, m + 0x78u) + (bits & 3u) * 32u, places * 5u, 2u, 0u, 5u, 2u);
    mem_write8(ctx, m + 0x7Cu, mem_read8(ctx, m + 0x7Cu) & ~8u);
    return 2u;
}

/* A 2D pane drawn (nw::lyt's Drawer: r2 = the pane; its place at +0x48, its opacity at +0x46, its size at +0x3C, its
 * corners' colours, its materials): on its way while it is drawn */
static int mpsr_pane(Context *ctx, uint32_t entry, uint32_t colours, uint32_t words, uint32_t material) {
    uint32_t r[4], m[9] = {0}, n = 1u, placed = 1u;
    for (uint32_t k = 0; k < 4u; ++k) r[k] = ctx->r[k];
    m[0] = mem_read32(ctx, r[2] + material);
    if (material == 0xD4u) /* a window: its frames' materials */
        for (uint32_t f = mem_read32(ctx, r[2] + 0xD0u), k = mem_read8(ctx, r[2] + 0xCDu); f && k && n < 9u; --k, f += 8u)
            m[n++] = mem_read32(ctx, f + 4u);
    ctx->r[0] = r[2], ctx->r[1] = 2u, ctx->r[2] = 0x48u, ctx->r[3] = 0x46u, ctx->r[12] = 64u;
    ctx->host->svc(ctx, 0xF0u);
    mpsr_place(ctx, r[2] + colours, words, 1u);
    if (material != 0xF4u) mpsr_place(ctx, r[2] + 0x3Cu, 2u, 2u), ++placed; /* not a text: its lines are cut to its size */
    for (uint32_t k = 0; k < n; ++k) placed += mpsr_pane_material(ctx, m[k]);
    for (uint32_t k = 0; k < 4u; ++k) ctx->r[k] = r[k];
    g_mpsr_pane = 1u;
    const int ok = mpsr_call_arm(ctx, entry);
    g_mpsr_pane = 0u;
    if (!ok) return 0;
    const uint32_t r0 = ctx->r[0]; /* where in the list */
    while (placed--) ctx->r[12] = 69u, ctx->host->svc(ctx, 0xF0u);
    ctx->r[12] = 65u, ctx->host->svc(ctx, 0xF0u);
    for (uint32_t k = 0; k < n; ++k)
        if (m[k] && mem_read16(ctx, m[k] + 0x74u) & 0xCu) mem_write8(ctx, m[k] + 0x7Cu, mem_read8(ctx, m[k] + 0x7Cu) & ~8u);
    ctx->r[0] = r0;
    return 1;
}

/* An emitter's particles drawn (nw::eft: r1 = the list's cursor, the new one given back, r2 = the emitter): put on their
 * way in what was just written there. Native 83 knows a list by its vertices and its rank, and an effect over would give its
 * own to the next ones: the vertices' place is the emitter's name while it looks */
static int mpsr_emitter(Context *ctx, uint32_t entry) {
    uint32_t at[16], was[16], n = 0u;
    const uint32_t from = ctx->r[1], emitter = ctx->r[2];
    const uint32_t name = (emitter ^ mem_read32(ctx, emitter + 0x24u) * 0x9E3779B1u ^ entry) | 1u; /* its place, its effect's number */
    g_mpsr_effect = 1u;
    const int ok = mpsr_call_arm(ctx, entry);
    g_mpsr_effect = 0u;
    if (!ok) return 0;
    const uint32_t to = ctx->r[0];
    for (uint32_t i = from; i + 8u <= to && n < 16u;) {
        const uint32_t head = mem_read32(ctx, i + 4u);
        if ((head & 0x000FFFFFu) == 0x000F0200u) at[n] = i, was[n] = mem_read32(ctx, i), mem_write32(ctx, i, was[n] ^ name), ++n;
        i += 4u * ((2u + (head >> 20 & 0xFFu) + 1u) & ~1u);
    }
    ctx->r[0] = from, ctx->r[1] = to - from, ctx->r[12] = 83u;
    ctx->host->svc(ctx, 0xF0u);
    while (n--) mem_write32(ctx, at[n], was[n]);
    ctx->r[0] = to;
    return 1;
}
RECOMP_OVERRIDE(0x002DCD4C) { /* simple */
    const uint32_t lr = ctx->r[14];
    if (!g_mpsr_draw || g_mpsr_effect) {
        CALL(RECOMP_ORIGINAL(0x002DCD4C));
        return;
    }
    if (mpsr_emitter(ctx, 0x002DCD4Cu)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x002DD758) { /* compact */
    const uint32_t lr = ctx->r[14];
    if (!g_mpsr_draw || g_mpsr_effect) {
        CALL(RECOMP_ORIGINAL(0x002DD758));
        return;
    }
    if (mpsr_emitter(ctx, 0x002DD758u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x002DD938) { /* complex */
    const uint32_t lr = ctx->r[14];
    if (!g_mpsr_draw || g_mpsr_effect) {
        CALL(RECOMP_ORIGINAL(0x002DD938));
        return;
    }
    if (mpsr_emitter(ctx, 0x002DD938u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x002DDC00) { /* complex: its children */
    const uint32_t lr = ctx->r[14];
    if (!g_mpsr_draw || g_mpsr_effect) {
        CALL(RECOMP_ORIGINAL(0x002DDC00));
        return;
    }
    if (mpsr_emitter(ctx, 0x002DDC00u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x002E5C74) { /* a picture */
    const uint32_t lr = ctx->r[14];
    if (!g_mpsr_draw || g_mpsr_pane) {
        CALL(RECOMP_ORIGINAL(0x002E5C74));
        return;
    }
    if (mpsr_pane(ctx, 0x002E5C74u, 0xA8u, 4u, 0xA4u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x002E5E40) { /* a text */
    const uint32_t lr = ctx->r[14];
    if (!g_mpsr_draw || g_mpsr_pane) {
        CALL(RECOMP_ORIGINAL(0x002E5E40));
        return;
    }
    if (mpsr_pane(ctx, 0x002E5E40u, 0xACu, 2u, 0xF4u)) RETURN_TO(lr);
}
RECOMP_OVERRIDE(0x002E5958) { /* a window */
    const uint32_t lr = ctx->r[14];
    if (!g_mpsr_draw || g_mpsr_pane) {
        CALL(RECOMP_ORIGINAL(0x002E5958));
        return;
    }
    if (mpsr_pane(ctx, 0x002E5958u, 0xB4u, 4u, 0xD4u)) RETURN_TO(lr);
}

/* The right eye left out while the 3D slider is at 0: the game draws it at every step (the
 * requests after the top screen's first transfer up to its second, to another picture of the same size), never seen
 * then; in Mario Party: Star Rush it was 4 lists of 10 an image, its images given up when late. */
static void mpsr_one_eye(Context *ctx, uint32_t cl) {
    const uint32_t req_arr = mem_read32(ctx, cl + 0x18u), n = mem_read32(ctx, cl + 0x20u);
    if (mem_read32(ctx, 0x1FF81080u) || !req_arr || !n || n > MPSR_REQS || mem_read32(ctx, cl + 0x24u) ||
        mem_read32(ctx, cl + 0x28u))
        return;
    uint32_t top[2] = {0u, 0u}, tops = 0u, from = 0u, to = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t r = req_arr + i * MPSR_REQ_WORDS * 4u;
        if ((mem_read32(ctx, r) & 0xFFu) != 3u) continue;
        if (mem_read32(ctx, r + 16u) >> 16 == 0x0140u) { /* the bottom screen's */
            const uint32_t a = req_arr + top[0] * MPSR_REQ_WORDS * 4u, c = req_arr + top[1] * MPSR_REQ_WORDS * 4u;
            if (tops == 2u && mem_read32(ctx, a + 8u) != mem_read32(ctx, c + 8u) &&
                mem_read32(ctx, a + 16u) == mem_read32(ctx, c + 16u))
                from = top[0] + 1u, to = top[1] + 1u;
            break;
        }
        if (tops == 2u) break; /* not the layout known */
        top[tops++] = i;
    }
    if (!to) return;
    uint32_t kept = from;
    for (uint32_t i = to; i < n; ++i, ++kept)
        for (uint32_t w = 0; w < MPSR_REQ_WORDS; ++w)
            mem_write32(ctx, req_arr + (kept * MPSR_REQ_WORDS + w) * 4u, mem_read32(ctx, req_arr + (i * MPSR_REQ_WORDS + w) * 4u));
    mem_write32(ctx, cl + 0x20u, kept);
}

/* a list run as the game's nngxRunCmdlist does, waited for, the picture its transfers made given to the host's queue */
static void mpsr_image(Context *ctx, uint32_t cl) {
    g_mpsr_ok = 0u;
    mem_write8(ctx, MPSR_G_NNGX + 0x11u, 0u);
    mem_write8(ctx, MPSR_G_NNGX + 0x12u, 0u);
    g_mpsr_reenter = 1u;
    ctx->r[0] = cl;
    mpsr_one_eye(ctx, cl);
    int ok = mpsr_call_arm(ctx, MPSR_RUN);
    if (ok) ok = mpsr_call_arm(ctx, MPSR_WAIT);
    g_mpsr_reenter = 0u;
    ctx->r[12] = 53u; /* subframe_end */
    SVC(0x00104FE8u, 0xF0u);
    if (!ok) return;
    ctx->r[0] = 7u; /* the top screen's picture this list's transfer made */
    ctx->r[12] = 54u;
    SVC(0x00104FE8u, 0xF0u);
    g_mpsr_ok = 1u;
}

/* 0x00104FE8: the scene's draw, gfx->vt[8](gfx, 0) */
RECOMP_OVERRIDE(0x00104FE8) {
    const uint32_t saved_lr = ctx->r[14], gfx = mem_read32(ctx, MPSR_GFX_PTR);
    g_mpsr_fresh = 0u;
    const uint32_t cl = gfx ? mem_read32(ctx, gfx + 0xF0u + mem_read32(ctx, gfx + 0xF8u) * 4u) + 4u : 0u;
    const uint32_t draw = gfx ? mem_read32(ctx, mem_read32(ctx, gfx) + 8u) : 0u; /* gfx->vt[8], as the game calls it */
    if (saved_lr != MPSR_DRAW_RET || !draw || cl == 4u ||
        mem_read32(ctx, cl + 0xCu) || mem_read32(ctx, cl + 0x20u) || mem_read32(ctx, cl + 0x2Cu) != 0x300u ||
        mem_read8(ctx, MPSR_G_NNGX + 0x11u)) {
        CALL(RECOMP_ORIGINAL(0x00104FE8));
        return;
    }
    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00104FE8u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;
    ctx->r[14] = saved_lr;
    if (!enabled) {
        CALL(RECOMP_ORIGINAL(0x00104FE8));
        return;
    }
    ctx->r[0] = 12u; /* the game draws every image, its values placed where it reads them; vertices written by it blended by the host */
    ctx->r[12] = 51u;
    SVC(0x00104FE8u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    uint32_t keep_r[16], keep_vfp[32];
    const uint8_t keep_n = ctx->n, keep_z = ctx->z, keep_c = ctx->c, keep_v = ctx->v;
    for (uint32_t i = 0; i < 16u; ++i) keep_r[i] = ctx->r[i];
    for (uint32_t i = 0; i < 32u; ++i) keep_vfp[i] = ctx->vfp[i];
    uint32_t header[MPSR_HEADER / 4u];
    for (uint32_t w = 0; w < MPSR_HEADER / 4u; ++w) header[w] = mem_read32(ctx, cl + w * 4u);
    const uint8_t saved_18 = mem_read8(ctx, MPSR_G_NNGX + 0x18u);

    ++g_mpsr_step;
    for (uint32_t sub = 0;; ++sub) {
        const uint32_t last = sub + 1u >= sub_count;
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x00104FE8u, 0xF0u);
        memcpy(&g_mpsr_alpha, &ctx->r[0], 4);
        for (uint32_t i = 0; i < 16u; ++i) ctx->r[i] = keep_r[i];
        for (uint32_t i = 0; i < 32u; ++i) ctx->vfp[i] = keep_vfp[i];
        ctx->n = keep_n, ctx->z = keep_z, ctx->c = keep_c, ctx->v = keep_v;
        ctx->r[0] = gfx, ctx->r[1] = 0u;
        g_mpsr_draw = 1u, ++g_mpsr_gen, g_mpsr_last = last, g_mpsr_elsewhere = 0u;
        int ok = mpsr_call_arm(ctx, draw);
        g_mpsr_draw = 0u;
        if (ok) mpsr_image(ctx, cl), ok = (int)g_mpsr_ok;
        if (!ok) return;
        if (last) break;
        /* the list empty again for the next image, as it was before the draw */
        for (uint32_t w = 0; w < MPSR_HEADER / 4u; ++w) mem_write32(ctx, cl + w * 4u, header[w]);
        mem_write8(ctx, MPSR_G_NNGX + 0x18u, saved_18);
        mem_write8(ctx, MPSR_G_NNGX + 0x11u, 0u);
        mem_write8(ctx, MPSR_G_NNGX + 0x12u, 0u);
        ctx->r[12] = 63u; /* straight to the last image when late */
        SVC(0x00104FE8u, 0xF0u);
        if (ctx->r[2] && sub + 2u < sub_count) sub = sub_count - 2u;
    }
    g_mpsr_fresh = cl;
    for (uint32_t i = 4; i < 14u; ++i) ctx->r[i] = keep_r[i];
    RETURN_TO(saved_lr);
}

/* nngxRunCmdlist(r0 = list) */
RECOMP_OVERRIDE(0x00115898) {
    const uint32_t saved_lr = ctx->r[14], cur_cl = ctx->r[0];
    if (!g_mpsr_reenter && g_mpsr_fresh && saved_lr == MPSR_RET && cur_cl == g_mpsr_fresh) {
        g_mpsr_fresh = 0u; /* the step's last image: already run and shown after its draw */
        RETURN_TO(saved_lr);
    }
    if (g_mpsr_reenter || saved_lr != MPSR_RET) {
        CALL(RECOMP_ORIGINAL(0x00115898));
        return;
    }
    uint32_t keep[9]; /* r4-r11 and sp of the caller, as they came */
    for (uint32_t w = 0; w < 8u; ++w) keep[w] = ctx->r[4 + w];
    keep[8] = ctx->r[13];

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x00115898u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    if (!enabled || !cur_cl || mem_read8(ctx, MPSR_G_NNGX + 0x11u)) {
        ctx->r[0] = cur_cl;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x00115898));
        return;
    }
    mpsr_image(ctx, cur_cl); /* the game's own image, shown once */
    if (!g_mpsr_ok) return;
    for (uint32_t w = 0; w < 8u; ++w) ctx->r[4 + w] = keep[w];
    ctx->r[13] = keep[8];
    RETURN_TO(saved_lr);
}

/* TEST teleport: mp::GameSceneMainruleBase::callMinigame(this, game id) with the id forced by MPSR_GAME */
RECOMP_OVERRIDE(0x0016F6F8) {
    const char *e = getenv("MPSR_GAME");
    if (e) ctx->r[1] = (uint32_t)atoi(e);
    CALL(RECOMP_ORIGINAL(0x0016F6F8));
}

/* TEST teleport: GameWork's instance (setters called with it), the module id and the game's fields forced from the environment:
 * MPSR_DLL (hex module id for callDLL), MPSR_MAP (ASM map no, +0x5B8), MPSR_MODE (game mode, +0x10), MPSR_LOG (log the setters). */
static uint32_t g_mpsr_gw = 0u;
#include <stdio.h>
RECOMP_OVERRIDE(0x00180020) {
    g_mpsr_gw = ctx->r[0];
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] setASMMapNo(gw=%08x, %u)%c", ctx->r[0], ctx->r[1], 10);
    CALL(RECOMP_ORIGINAL(0x00180020));
}
RECOMP_OVERRIDE(0x00180028) {
    g_mpsr_gw = ctx->r[0];
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] setGameMode(gw=%08x, %u)%c", ctx->r[0], ctx->r[1], 10);
    CALL(RECOMP_ORIGINAL(0x00180028));
}
RECOMP_OVERRIDE(0x00180038) {
    g_mpsr_gw = ctx->r[0];
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] setPlayerNum(gw=%08x, %u)%c", ctx->r[0], ctx->r[1], 10);
    CALL(RECOMP_ORIGINAL(0x00180038));
}
RECOMP_OVERRIDE(0x00180040) {
    g_mpsr_gw = ctx->r[0];
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] setMinigameID(gw=%08x, %u)%c", ctx->r[0], ctx->r[1], 10);
    CALL(RECOMP_ORIGINAL(0x00180040));
}

RECOMP_OVERRIDE(0x00170BA8) {
    const char *e = getenv("MPSR_DLL"), *m = getenv("MPSR_MAP"), *g = getenv("MPSR_MODE");
    if (getenv("MPSR_LOG")) fprintf(stderr, "[mpsr] callDLL(%08x) gw=%08x%c", ctx->r[0], g_mpsr_gw, 10);
    if (e && g_mpsr_gw) ctx->r[0] = (uint32_t)strtoul(e, 0, 16); /* the menu's own call (boot -> menu2) left as it is */
    if (g_mpsr_gw && m) mem_write8(ctx, g_mpsr_gw + 0x5B8u, (uint8_t)atoi(m));
    if (g_mpsr_gw && g) mem_write8(ctx, g_mpsr_gw + 0x10u, (uint8_t)atoi(g));
    CALL(RECOMP_ORIGINAL(0x00170BA8));
}
