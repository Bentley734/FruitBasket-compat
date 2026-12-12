#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "proto.h"

struct pic { uint64_t mem, owned, tex; char painted[65]; uint8_t done, repaint, clash; };
struct app {
    uint8_t used, glyph, card, card_art, legacy_video, legacy_flags, live_picture;
    unsigned npics;
    int32_t iv[PH_INTS];
    struct pic pic[5];
};
static struct app A[PH_MAXAPPS];
#include "legacy_video.h"

static void texture(struct ph_reg *r, unsigned index, uint64_t key, unsigned side) {
    r->pic_key[index] = key;
    r->pic_w[index] = r->pic_h[index] = side;
    r->pic_size[index] = side * side;
    r->pic_fmt[index] = 0x62;
}

int main(void) {
    // Both shipped v3 apps send sizeof their registration, including the x64 tail padding.
    const size_t shipped_v3_size = 672;
    struct ph_reg r = {.h = {.slug = "digamma"}, .npages = 1, .npics = 1,
                       .glyph = FB_LEGACY_DIGAMMA_GLYPH,
                       .flags = PH_REG_SINGLE | FB_LEGACY_DIGAMMA_ICON | FB_LEGACY_DIGAMMA_SMOOTH | FB_LEGACY_DIGAMMA_DEADLINE};
    texture(&r, 0, UINT64_C(0x10a999ef905e45be), 256);
    assert(legacy_video_kind(&r, PH_REG_V3) == FB_LEGACY_DIGAMMA);
    assert(legacy_video_kind(&r, shipped_v3_size) == FB_LEGACY_DIGAMMA);
    assert(!legacy_video_kind(&r, shipped_v3_size - 1));
    assert(!legacy_video_kind(&r, shipped_v3_size + 1));
    assert(!legacy_video_kind(&r, sizeof r));
    r.npics = 5;
    assert(!legacy_video_kind(&r, PH_REG_V3));
    texture(&r, 1, UINT64_C(0x0eb2444b75ad2aaf), 128);
    texture(&r, 2, UINT64_C(0xc06674dea9cc7c2a), 128);
    texture(&r, 3, UINT64_C(0x309204106ebbe89c), 128);
    texture(&r, 4, UINT64_C(0xe78eb4df0991acaf), 128);
    assert(legacy_video_kind(&r, PH_REG_V3) == FB_LEGACY_DIGAMMA);
    assert(legacy_video_kind(&r, shipped_v3_size) == FB_LEGACY_DIGAMMA);

    A[0] = (struct app){.used = 1, .npics = 5, .legacy_video = FB_LEGACY_DIGAMMA, .legacy_flags = r.flags, .live_picture = 1};
    assert(legacy_video_caps(&A[0], 0) == 0xf0);
    A[0].pic[1] = A[0].pic[2] = (struct pic){.mem = 1, .owned = 2, .tex = 2, .done = 1, .painted = "last paint"};
    assert(legacy_video_caps(&A[0], 1) == 0xfa);
    A[0].pic[2].owned = 3;
    assert(legacy_video_caps(&A[0], 1) == 0xf8);

    r = (struct ph_reg){.h = {.slug = "plexvideo"}, .npages = 1, .npics = 1, .glyph = FB_LEGACY_PLEXVIDEO_GLYPH,
                        .flags = PH_REG_SINGLE | FB_LEGACY_PLEXVIDEO_30FPS};
    texture(&r, 0, UINT64_C(0xdbf19eaef93e96f9), 256);
    assert(legacy_video_kind(&r, PH_REG_V3) == FB_LEGACY_PLEXVIDEO_CUSTOM);
    assert(legacy_video_kind(&r, shipped_v3_size) == FB_LEGACY_PLEXVIDEO_CUSTOM);
    assert(!legacy_video_kind(&r, sizeof r));
    A[1] = (struct app){.used = 1, .glyph = FB_LEGACY_PLEXVIDEO_GLYPH, .legacy_video = FB_LEGACY_PLEXVIDEO_CUSTOM,
                       .legacy_flags = r.flags, .live_picture = 1, .npics = 1};
    assert(legacy_video_caps(&A[1], 1) == 0x8c && legacy_video_interval(&A[1]) == 1.0 / 30.0);
    assert(legacy_video_icon_slot(&A[1], 0) && !legacy_video_icon_slot(&A[1], 1));
    A[2] = (struct app){.used = 1, .glyph = FB_LEGACY_PLEXVIDEO_GLYPH};
    assert(!legacy_video_caps(&A[1], 1));
    texture(&r, 0, UINT64_C(0x99bc66381bd5d511), 128);
    assert(legacy_video_kind(&r, PH_REG_V3) == FB_LEGACY_PLEXVIDEO);
    assert(legacy_video_kind(&r, shipped_v3_size) == FB_LEGACY_PLEXVIDEO);

    struct ph_pad pad = {.h = {.type = PH_PAD, .token = 731, .slug = "digamma"},
                         .sequence = 19, .active = 1, .held = 0x5020}; // Triangle + Cross + Right
    struct legacy_pad old = legacy_pad_packet(&pad);
    assert(old.h.type == 19 && old.h.token == pad.h.token && old.sequence == pad.sequence && old.active);
    assert(old.held == 0x11 && old.held_hi == 1);
    pad.active = 0;
    old = legacy_pad_packet(&pad);
    assert(!old.active && !old.held && !old.held_hi);
    puts("legacy registrations, picture capabilities, conflict checks and controller ABI passed");
    return 0;
}
