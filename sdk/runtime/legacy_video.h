// Compat fork only. Included by host.c to translate the shipped protocol v3 apps.
#pragma once

#include "digamma_controls.h"

enum {
    FB_LEGACY_REG_PADDED_SIZE = 672,
    FB_LEGACY_DIGAMMA = 1,
    FB_LEGACY_PLEXVIDEO,
    FB_LEGACY_PLEXVIDEO_CUSTOM,
    FB_LEGACY_DIGAMMA_ICON = 0x02,
    FB_LEGACY_DIGAMMA_SMOOTH = 0x04,
    FB_LEGACY_DIGAMMA_DEADLINE = 0x08,
    FB_LEGACY_PLEXVIDEO_30FPS = 0x10,
    FB_LEGACY_PLEXVIDEO_GLYPH = 14,
    FB_LEGACY_DIGAMMA_GLYPH = 15,
    FB_LEGACY_PAD_TYPE = 19,
    FB_LEGACY_CAP_VIDEO = 0x80,
    FB_LEGACY_CAP_PAD = 0x40,
    FB_LEGACY_CAP_SMOOTH = 0x20,
    FB_LEGACY_CAP_DEADLINE = 0x10,
    FB_LEGACY_CAP_VISIBLE = 0x08,
    FB_LEGACY_CAP_30FPS = 0x04,
    FB_LEGACY_CAP_SKIN = 0x02,
};

_Static_assert(PH_REG_V3 == 668, "legacy registration field layout");

static inline int legacy_slot(const struct ph_reg *r, unsigned i, uint64_t key, unsigned side) {
    return r->pic_key[i] == key && r->pic_w[i] == side && r->pic_h[i] == side &&
           r->pic_fmt[i] == 0x62 && r->pic_size[i] == side * side;
}

static inline unsigned legacy_video_kind(const struct ph_reg *r, size_t len) {
    // The shipped x64 clients send sizeof their v3 struct, including four trailing padding bytes.
    if (len != PH_REG_V3 && len != FB_LEGACY_REG_PADDED_SIZE) return 0;
    if (r->npages != 1 || !(r->flags & PH_REG_SINGLE)) return 0;

    if (!strcmp(r->h.slug, "digamma")) {
        static const uint64_t skins[] = {
            UINT64_C(0x0eb2444b75ad2aaf), UINT64_C(0xc06674dea9cc7c2a),
            UINT64_C(0x309204106ebbe89c), UINT64_C(0xe78eb4df0991acaf),
        };
        if (!(r->flags & (FB_LEGACY_DIGAMMA_ICON | FB_LEGACY_DIGAMMA_SMOOTH)) ||
            r->glyph != FB_LEGACY_DIGAMMA_GLYPH || (r->npics != 1 && r->npics != 5) ||
            !legacy_slot(r, 0, UINT64_C(0x10a999ef905e45be), 256)) return 0;
        for (unsigned i = 1; i < r->npics; ++i)
            if (!legacy_slot(r, i, skins[i - 1], 128)) return 0;
        return FB_LEGACY_DIGAMMA;
    }

    if (strcmp(r->h.slug, "plexvideo")) return 0;
    const uint64_t icon = UINT64_C(0xdbf19eaef93e96f9);
    if (r->glyph == FB_LEGACY_PLEXVIDEO_GLYPH && r->npics == 1 && legacy_slot(r, 0, icon, 256))
        return FB_LEGACY_PLEXVIDEO_CUSTOM;
    if (r->npics != 1 && r->npics != 2) return 0;
    if (!legacy_slot(r, 0, UINT64_C(0x99bc66381bd5d511), 128)) return 0;
    if (r->npics == 1) return FB_LEGACY_PLEXVIDEO;
    return r->glyph == FB_LEGACY_PLEXVIDEO_GLYPH && legacy_slot(r, 1, icon, 256) ? FB_LEGACY_PLEXVIDEO_CUSTOM : 0;
}

static inline int legacy_video_blocked(const struct app *a) {
    if (a->legacy_video != FB_LEGACY_PLEXVIDEO_CUSTOM) return 0;
    for (int k = 0; k < PH_MAXAPPS; ++k) {
        const struct app *other = &A[k];
        if (other != a && other->used && (other->glyph == FB_LEGACY_PLEXVIDEO_GLYPH ||
            (other->card && other->card_art == FB_LEGACY_PLEXVIDEO_GLYPH + 1))) return 1;
    }
    return 0;
}

static inline int legacy_video_icon_slot(const struct app *a, unsigned i) {
    return a->legacy_video == FB_LEGACY_PLEXVIDEO_CUSTOM && i == (a->npics == 1 ? 0u : 1u);
}

static inline int legacy_skin_painted(const struct pic *p) {
    return p->done && p->mem && p->owned && p->owned == p->tex && p->painted[0] && !p->repaint && !p->clash;
}

static inline uint8_t legacy_video_caps(const struct app *a, int visible) {
    if (!a->legacy_video || !a->live_picture || legacy_video_blocked(a)) return 0;
    uint8_t caps = FB_LEGACY_CAP_VIDEO | (visible ? FB_LEGACY_CAP_VISIBLE : 0);
    if (a->legacy_video != FB_LEGACY_DIGAMMA)
        return caps | (a->legacy_flags & FB_LEGACY_PLEXVIDEO_30FPS ? FB_LEGACY_CAP_30FPS : 0);

    caps |= FB_LEGACY_CAP_PAD;
    if (a->legacy_flags & FB_LEGACY_DIGAMMA_SMOOTH) {
        caps |= FB_LEGACY_CAP_SMOOTH;
        if (a->legacy_flags & FB_LEGACY_DIGAMMA_DEADLINE) caps |= FB_LEGACY_CAP_DEADLINE;
    }
    if (visible && a->npics == 5 && a->iv[2] >= 0) {
        unsigned theme = (unsigned)a->iv[2] % 6 / 2;
        if (theme < 2) {
            const struct pic *top = &a->pic[1 + 2 * theme], *bottom = top + 1;
            if (legacy_skin_painted(top) && legacy_skin_painted(bottom)) caps |= FB_LEGACY_CAP_SKIN;
        }
    }
    return caps;
}

static inline double legacy_video_interval(const struct app *a) {
    if (!a->legacy_video) return 1.0 / 72.0;
    if (a->legacy_video != FB_LEGACY_DIGAMMA)
        return a->legacy_flags & FB_LEGACY_PLEXVIDEO_30FPS ? 1.0 / 30.0 : 1.0 / 15.0;
    if (!(a->legacy_flags & FB_LEGACY_DIGAMMA_SMOOTH)) return 1.0 / 25.0;
    return a->legacy_flags & FB_LEGACY_DIGAMMA_DEADLINE ? 1.0 / 72.0 : 1.0 / 60.0;
}

struct legacy_pad {
    struct ph_hdr h;
    uint32_t sequence;
    uint8_t active, held, held_hi, pad;
};

_Static_assert(sizeof(struct legacy_pad) == sizeof(struct ph_pad), "legacy controller datagram size");

static inline struct legacy_pad legacy_pad_packet(const struct ph_pad *sample) {
    // The new packet is in standard button order; the old helper accepts
    // the original byte-swapped word and emits the shipped Digamma bits.
    const uint16_t pad = sample->held;
    const uint16_t buttons = sample->active ? fb_digamma_buttons((pad << 8) | (pad >> 8)) : 0;
    struct legacy_pad packet = {
        .h = sample->h, .sequence = sample->sequence, .active = sample->active,
        .held = (uint8_t)buttons, .held_hi = (uint8_t)(buttons >> 8),
    };
    packet.h.type = FB_LEGACY_PAD_TYPE;
    return packet;
}
