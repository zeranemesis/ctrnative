#include "overrides.h"

/*
 * Mario & Luigi: Paper Jam Bros. (EUR, 0004000000132800) - the game draws every image itself (Super Mario 3D Land's way)
 *
 * AlphaDream's newer loop, 30 steps a second: one function for every scene (f_001B6C54, virtual slot 0 of the scenes'
 * base class, 14 classes). Decompiled, with two command lists (this+0x4C, 0x8C bytes each; the free ones piled at
 * this+0x16C..0x170, those made and not yet run at this+0x17C..0x180, the one running at this+0x184):
 *   vt+0x14; the list made the step before run (f_001014B4(list, 1), at 0x001B6F00) while this step goes on;
 *   vt+0x18 (the scene's update: the game's step); a free list taken and reset (0x0011A694); vt+0x1C, vt+0x20;
 *   the top screen (0x002281DC(0x400..), the camera sent by 0x0061C23C, vt+0x24, 0x00227ED4(0x400..)), vt+0x28,
 *   the right eye (0x410, vt+0x2C) when 3D is on, vt+0x30, the bottom screen (0x401, vt+0x34), vt+0x38, vt+0x3C;
 *   the list queued; the one running waited for (0x0010DB60), shown (f_00105248(display 0x007C406C, 3D), the
 *   display's index turned by 0x00105318); the wait for the display (0x0018AD80(this+0x41C)).
 * The function has that same course without the queue (this+0x44 not 1 and this+0x45 0 or 1): the list just made is
 * run, waited for and shown in the same step. That course is the one taken here, once per image shown: the update
 * runs once, then for each image the game's own draw, run, wait and show, the host placing each matrix the game
 * sends (by the address the game reads it from, f_001431E8 and f_00143224 below) where it is at the image's time.
 * Before (bench-ref/0004000000132800.c.avant-redessin): the finished list replayed with its matrices paired by rank.
 */

enum { MLPJ_SENTINEL = 0x0010DB04u, MLPJ_DISPLAY = 0x007C406Cu };

static uint32_t g_mlpj_draw = 0u; /* the override's own draw is under way (2: the right eye's): the matrices sent are the host's to place */
static uint32_t g_mlpj_image = 0u; /* the images drawn, counted */

static inline int mlpj_call_arm_inner(Context *ctx, uint32_t entry) {
    uint32_t gone = 0; /* a slice ended in this call: the frames below it are the run loop's */
    ctx->r[14] = MLPJ_SENTINEL;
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
        if (ctx->r[15] == MLPJ_SENTINEL && !ctx->thumb) {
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
static inline int mlpj_call_arm(Context *ctx, uint32_t entry) { return mlpj_call_arm_inner(ctx, entry); }

static inline int mlpj_call(Context *ctx, uint32_t entry, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    ctx->r[0] = a0, ctx->r[1] = a1, ctx->r[2] = a2, ctx->r[3] = a3;
    return mlpj_call_arm(ctx, entry);
}

static inline int mlpj_virtual(Context *ctx, uint32_t self, uint32_t slot, uint32_t a1, uint32_t a2) {
    return mlpj_call(ctx, mem_read32(ctx, mem_read32(ctx, self) + slot), self, a1, a2, 0u);
}

/* a list back on the free ones' pile, as the game does it (two places) */
static inline void mlpj_free(Context *ctx, uint32_t self, uint32_t list) {
    const uint32_t end = mem_read32(ctx, self + 0x170u);
    if (((end - mem_read32(ctx, self + 0x16Cu)) >> 2) + 1u > 2u) return;
    if (end) mem_write32(ctx, end, list);
    mem_write32(ctx, self + 0x170u, end + 4u);
}

/* the two events of this+0x368 cleared, and the display wait's (this+0x41C) */
static inline int mlpj_clear_events(Context *ctx, uint32_t self) {
    if (!mlpj_call(ctx, 0x0012715Cu, self + 0x368u, 0u, 0u, 0u)) return 0;
    if (!mlpj_call(ctx, 0x0012715Cu, self + 0x370u, 0u, 0u, 0u)) return 0;
    mem_write8(ctx, self + 0x378u, 0u);
    return mlpj_call(ctx, 0x0018ABC4u, self + 0x41Cu, 0u, 0u, 0u);
}

/* one screen begun (0x002281DC) or ended (0x00227ED4: its transfer to the display's picture `index`) */
static inline int mlpj_screen_begin(Context *ctx, uint32_t self, uint32_t list, uint32_t screen, uint32_t flag) {
    if (!mlpj_virtual(ctx, self, 0x4Cu, 0u, 0u)) return 0;
    mem_write32(ctx, ctx->r[13], ctx->r[0]);
    return mlpj_call(ctx, 0x002281DCu, screen, list, flag ? 7u : 0u, 0x500u);
}

static inline int mlpj_screen_end(Context *ctx, uint32_t self, uint32_t list, uint32_t screen, uint32_t index) {
    if (!mlpj_virtual(ctx, self, 0x4Cu, 0u, 0u)) return 0;
    mem_write32(ctx, ctx->r[13], 0u);
    mem_write32(ctx, ctx->r[13] + 4u, ctx->r[0]);
    mem_write32(ctx, ctx->r[13] + 8u, MLPJ_DISPLAY);
    return mlpj_call(ctx, 0x00227ED4u, screen, list, index, 0x500u);
}

/* the camera's projection and view written at the list's place (0x0061C23C, from this+0x20C) */
static inline int mlpj_camera(Context *ctx, uint32_t self, uint32_t list, uint32_t screen) {
    if (!mlpj_call(ctx, 0x00187710u, list, 0u, 0u, 0u)) return 0;
    if (!mlpj_call(ctx, 0x0061C23Cu, self + 0x20Cu, ctx->r[0], screen, 0u)) return 0;
    return mlpj_call(ctx, 0x001876FCu, list, ctx->r[0], 0u, 0u);
}

/* One image, as 0x001B6FFC..0x001B7730 with no queue: a free list taken, the three pictures drawn into it by the
 * scene, the list run, waited for and shown. The guest's stack: 0x50 bytes under the caller's, the three words at its
 * top for the arguments passed there, the scene's 12 bytes of 0x00594AF4 at +0x30.
 * The two events of this+0x368 are the display's refreshes (cleared at the step's start, waited for at its end:
 * the game's 30 steps a second); with this+0x45 at 1 the game waits for them once more before it shows. Both are
 * left to the step's last image: an image between two steps neither waits for them nor clears them. */
static int mlpj_image(Context *ctx, uint32_t self, uint32_t stereo, uint32_t is_last, uint32_t mode) {
    const uint32_t obj = ctx->r[13] + 0x30u;
    const uint32_t index = 1u & ~(uint32_t)mem_read8(ctx, MLPJ_DISPLAY + 0xB8u); /* 0x0061B96C */
    uint32_t end = mem_read32(ctx, self + 0x170u);
    if (end == mem_read32(ctx, self + 0x16Cu)) return 0; /* no free list: never, the queue is not used here */
    end -= 4u;
    const uint32_t list = mem_read32(ctx, end);
    mem_write32(ctx, self + 0x170u, end);

    if (!mlpj_call(ctx, 0x0011A694u, list, 0u, 0u, 0u)) return 0;
    mem_write32(ctx, list + 0x78u, mem_read32(ctx, 0x00728358u + 0xB8u));
    mem_write8(ctx, list + 0x7Cu, 0u);
    mem_write8(ctx, list + 0x7Du, 0u);
    if (!mlpj_call(ctx, 0x0012715Cu, list + 0x80u, 0u, 0u, 0u)) return 0;
    mem_write8(ctx, list + 0x88u, 0u);
    mem_write8(ctx, list + 0x89u, 0xFFu);
    mem_write32(ctx, self + 0x188u, (list - (self + 0x4Cu)) / 0x8Cu);
    if (!mlpj_virtual(ctx, self, 0x1Cu, list, 0u)) return 0;
    if (!mlpj_virtual(ctx, self, 0x20u, list, 0u)) return 0;

    if (!mlpj_screen_begin(ctx, self, list, 0x400u, mem_read8(ctx, self + 0x3Fu))) return 0;
    if (!mlpj_camera(ctx, self, list, 0x400u)) return 0;
    if (!mlpj_call(ctx, 0x00594AF4u, obj, 0u, 0u, 0u)) return 0;
    if (!mlpj_call(ctx, 0x00594AB8u, obj, list, 0u, 0u)) return 0;
    if (!mlpj_virtual(ctx, self, 0x24u, list, 0u)) return 0; /* the scene draws the top screen */
    if (!mlpj_call(ctx, 0x00594A68u, obj, list, 0u, 0u)) return 0;
    if (!mlpj_screen_end(ctx, self, list, 0x400u, index)) return 0;
    if (!mlpj_virtual(ctx, self, 0x28u, list, 0u)) return 0;
    if (stereo) {
        if (!mlpj_screen_begin(ctx, self, list, 0x410u, mem_read8(ctx, self + 0x3Fu))) return 0;
        if (!mlpj_camera(ctx, self, list, 0x410u)) return 0;
        if (!mlpj_call(ctx, 0x00104D70u, list, 0u, 0u, 0u)) return 0;
        g_mlpj_draw = 2u;
        if (!mlpj_virtual(ctx, self, 0x2Cu, list, obj)) return 0; /* the right eye */
        g_mlpj_draw = 1u;
        if (!mlpj_screen_end(ctx, self, list, 0x410u, index)) return 0;
    }
    if (!mlpj_virtual(ctx, self, 0x30u, list, 0u)) return 0;
    /* the bottom screen, at the step's last image only: its picture changes with the game's step, 30 times a second,
     * and the host shows the last one made whatever buffer the display is given (native 75) */
    if (is_last) {
        if (!mlpj_screen_begin(ctx, self, list, 0x401u, mem_read8(ctx, self + 0x40u))) return 0;
        if (!mlpj_virtual(ctx, self, 0x34u, list, 0u)) return 0;
        if (!mlpj_screen_end(ctx, self, list, 0x401u, index)) return 0;
    }
    if (!mlpj_virtual(ctx, self, 0x38u, list, 0u)) return 0;
    if (!mlpj_virtual(ctx, self, 0x3Cu, list, 0u)) return 0;

    const uint32_t id = mem_read32(ctx, self + 0x190u);
    mem_write32(ctx, list + 0x78u, id);
    mem_write8(ctx, list + 0x7Cu, (uint8_t)stereo);
    if (!mlpj_call(ctx, 0x00187644u, list, 0u, 0u, 0u)) return 0;
    mem_write8(ctx, list + 0x88u, (uint8_t)ctx->r[0]);
    mem_write8(ctx, list + 0x7Du, 0u);
    mem_write8(ctx, list + 0x89u, (uint8_t)index);
    mem_write32(ctx, self + 0x190u, id == 0xFFFFFFFFu ? 1u : id + 1u);

    /* run, waited for, shown (0x001B7410.., 0x001B76C8..) */
    mem_write32(ctx, self + 0x184u, list);
    if (!mlpj_call(ctx, 0x001014B4u, list, 1u, 0u, 0u)) return 0;
    if (!mlpj_call_arm(ctx, 0x0010DB60u)) return 0;
    mem_write32(ctx, self + 0x198u, mem_read32(ctx, list + 0x78u));
    mlpj_free(ctx, self, list);
    mem_write32(ctx, self + 0x184u, 0u);
    if (is_last && mode == 1u) {
        if (!mlpj_call(ctx, 0x0012EE48u, self + 0x368u, 0u, 0u, 0u)) return 0;
        if (!mlpj_call(ctx, 0x0012EE48u, self + 0x370u, 0u, 0u, 0u)) return 0;
    }
    if (is_last && !mlpj_clear_events(ctx, self)) return 0;
    if (!mlpj_call(ctx, 0x00105248u, MLPJ_DISPLAY, stereo, 0u, 0u)) return 0;
    if (!mlpj_call(ctx, 0x00105318u, MLPJ_DISPLAY, 0u, 0u, 0u)) return 0;
    if (!mlpj_call(ctx, 0x00124110u, 0x400u, 0u, 0u, 0u)) return 0;
    mem_write32(ctx, self + 0x18Cu, ctx->r[0]);
    const uint32_t heap = mem_read32(ctx, self + 0x574u);
    if (heap && !mlpj_call(ctx, 0x001C22ECu, mem_read32(ctx, heap + 0x24u), 0u, 0u, 0u)) return 0;
    return mlpj_virtual(ctx, self, 0x40u, 0u, 0u);
}

/* the scene's step (r0 = this) */
RECOMP_OVERRIDE(0x001B6C54) {
    const uint32_t self = ctx->r[0];
    const uint32_t saved_lr = ctx->r[14], saved_sp = ctx->r[13];
    const uint32_t mode = mem_read8(ctx, self + 0x45u);

    ctx->r[12] = 50u; /* engine mode on? (marks it used by the game) */
    SVC(0x001B6C54u, 0xF0u);
    const uint32_t enabled = ctx->r[12] ? ctx->r[0] : 0u;

    /* the mode off, or one of the loop's two other courses (this+0x45: 2 may skip a draw, 3 shows at a set time;
     * seen: 1 everywhere): the game's own function */
    if (!enabled || mode > 1u) {
        ctx->r[0] = self;
        ctx->r[14] = saved_lr;
        CALL(RECOMP_ORIGINAL(0x001B6C54));
        return;
    }
    ctx->r[13] = saved_sp - 0x50u;

    /* the step's start (0x001B6C6C..0x001B6F90), the course without the queue */
    mem_write32(ctx, self + 0x19Cu, mem_read32(ctx, self + 0x190u));
    mem_write32(ctx, self + 0x1A0u, mem_read32(ctx, self + 0x194u));
    mem_write32(ctx, self + 0x1A4u, mem_read32(ctx, self + 0x198u));
    if (!mlpj_virtual(ctx, self, 0x14u, 0u, 0u)) return;
    if (!mlpj_clear_events(ctx, self)) return;
    const uint32_t running = mem_read32(ctx, self + 0x184u);
    if (running) { /* left by the game's own course: waited for, and what it had queued dropped, as it does itself */
        if (!mlpj_call_arm(ctx, 0x0010DB60u)) return;
        mem_write32(ctx, self + 0x198u, mem_read32(ctx, running + 0x78u));
        mlpj_free(ctx, self, running);
        mem_write32(ctx, self + 0x184u, 0u);
    }
    for (uint32_t q = mem_read32(ctx, self + 0x17Cu); q != mem_read32(ctx, self + 0x180u); q += 4u)
        mlpj_free(ctx, self, mem_read32(ctx, q));
    mem_write32(ctx, self + 0x180u, mem_read32(ctx, self + 0x17Cu));
    const uint32_t heap = mem_read32(ctx, self + 0x574u);
    if (heap && mem_read8(ctx, heap + 0x44u)) {
        const uint32_t jobs = mem_read32(ctx, mem_read32(ctx, heap + 0x38u) + 0xA8u);
        if (!mlpj_call(ctx, 0x001EF9E8u, jobs, 0u, 0u, 0u)) return;
        if (!mlpj_call(ctx, 0x001C45E0u, jobs, 0u, 0u, 0u)) return;
        mem_write8(ctx, heap + 0x45u, 1u);
    }

    ctx->r[0] = 1u;
    ctx->r[12] = 72u; /* the game's step, from here */
    SVC(0x001B6C54u, 0xF0u);
    if (!mlpj_virtual(ctx, self, 0x18u, 0u, 0u)) return; /* the scene's update: one step of the game */
    ctx->r[0] = 0u, ctx->r[1] = 0u, ctx->r[2] = 0u;
    ctx->r[12] = 72u; /* to here (nothing of it goes into a list) */
    SVC(0x001B6C54u, 0xF0u);

    ctx->r[0] = 2u; /* 2: one image per refresh of the display, each matrix placed as it is sent */
    ctx->r[12] = 51u; /* the step is done: how many images for it */
    SVC(0x001B6C54u, 0xF0u);
    const uint32_t sub_count = ctx->r[0] ? ctx->r[0] : 1u;
    const uint32_t stereo = mem_read8(ctx, self + 0x47u) && !mem_read8(ctx, self + 0x49u);
    ctx->r[12] = 75u; /* the bottom screen shown is the last one made */
    SVC(0x001B6C54u, 0xF0u);

    for (uint32_t sub = 0; sub < sub_count; ++sub) {
        ctx->r[0] = sub;
        ctx->r[1] = sub_count;
        ctx->r[12] = 52u;
        SVC(0x001B6C54u, 0xF0u);
        const uint32_t is_last = ctx->r[1];

        g_mlpj_draw = 1u, ++g_mlpj_image;
        const int ok = mlpj_image(ctx, self, stereo, is_last, mode);
        g_mlpj_draw = 0u;
        ctx->r[12] = 53u;
        SVC(0x001B6C54u, 0xF0u);
        if (!ok) return;

        ctx->r[0] = 5u; /* 5: the image just shown, into the host's queue, shown from there at the display's own pace */
        ctx->r[12] = 54u;
        SVC(0x001B6C54u, 0xF0u);

        if (!is_last) { /* no wait between images (the queue paces them): only, when late, straight to the last */
            ctx->r[12] = 63u;
            SVC(0x001B6C54u, 0xF0u);
            if (ctx->r[2] && sub + 1u < sub_count - 1u) sub = sub_count - 2u;
        }
    }

    /* the step's end (0x001B7740..0x001B77C8): the screens' light, the game's own wait for the display */
    const uint32_t light = mem_read8(ctx, self + 0x4Au);
    if (light == 1u || light == 3u) {
        if (!mlpj_call(ctx, 0x00659C2Cu, light == 1u ? 0x702u : 0x700u, 0u, 0u, 0u)) return;
        mem_write8(ctx, self + 0x4Au, (uint8_t)(light + 1u));
    }
    if (!mlpj_call(ctx, 0x0018AD80u, self + 0x41Cu, 0u, 0u, 0u)) return;
    if (!mlpj_call(ctx, 0x0012EE48u, self + 0x368u, 0u, 0u, 0u)) return;
    if (!mlpj_call(ctx, 0x0012EE48u, self + 0x370u, 0u, 0u, 0u)) return;
    mem_write8(ctx, self + 0x46u, 0u);
    mem_write32(ctx, self + 0x578u, mem_read32(ctx, self + 0x578u) + 1u);

    ctx->r[13] = saved_sp;
    RETURN_TO(saved_lr);
}

/* a 3x4 matrix written into a list after its index (r0 = the place, r1 = the matrix, r2 = the header word): while
 * the override draws, the host writes it where the matrix read from that address is at the image's time.
 * Five places send one from a copy on the stack, whose address tells nothing: they are given a name to be followed by
 * (native 77), the object the copy is made for:
 *   0x004E6C38 (f_004E6BA0): a scene's camera view, copied from its camera (this+0x140) and adjusted, r4 = this;
 *   0x00189A60 (f_00189A2C, called by the same): that same view sent again, known by its content;
 *   0x0018F484 (f_0018F1F4): an object's place, worked out from [this+0x18], r4 = this;
 *   0x00557070 (f_00556FAC): the view of the camera at this+0x4D358, r7 = that camera;
 *   0x00597130 (f_00596E14): a flat object's place (this+0x20) set on a whole pixel across, r5 = this.
 * (0x0018F52C, a texture's matrix, is left as it is.) Within an image and an eye a name stands for one matrix: sent
 * again with the same content it is followed the same, with another it goes as it is (taken for the first one's
 * past, it would jump). */
RECOMP_OVERRIDE(0x001431E8) {
    if (g_mlpj_draw) {
        enum { NAMES = 256 };
        static uint32_t used[NAMES][2], used_n, used_image, cam_key, cam_sum;
        const uint32_t lr = ctx->r[14], src = ctx->r[1];
        uint32_t key = lr == 0x004E6C3Cu || lr == 0x0018F488u ? ctx->r[4]
                     : lr == 0x00597134u ? ctx->r[5] : lr == 0x00557074u ? ctx->r[7] : 0u;
        if (key || lr == 0x00189A64u) {
            uint32_t sum = 0u, i = 0u;
            for (uint32_t w = 0; w < 12u; ++w) sum = sum * 31u + mem_read32(ctx, src + w * 4u);
            if (used_image != g_mlpj_image) used_image = g_mlpj_image, used_n = 0u, cam_key = 0u;
            if (lr == 0x00189A64u) {
                key = sum == cam_sum ? cam_key : 0u;
            } else {
                key |= g_mlpj_draw >> 1; /* the right eye's view is another */
                while (i < used_n && used[i][0] != key) ++i;
                if (i < used_n) key = used[i][1] == sum ? key : 0u;
                else if (used_n < NAMES) used[used_n][0] = key, used[used_n++][1] = sum;
                else key = 0u;
                if (lr == 0x004E6C3Cu) cam_key = key, cam_sum = sum;
            }
        }
        ctx->r[3] = key;
        ctx->r[12] = key ? 77u : 71u;
        SVC(0x001431E8u, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x001431E8));
}

/* the same for a 4x4 matrix (the projection) */
RECOMP_OVERRIDE(0x00143224) {
    if (g_mlpj_draw) {
        ctx->r[12] = 22u;
        SVC(0x00143224u, 0xF0u);
        if (ctx->r[12]) {
            RETURN_TO(ctx->r[14]);
            return;
        }
    }
    CALL(RECOMP_ORIGINAL(0x00143224));
}
