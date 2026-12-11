#ifndef DIGAMMA_CONTROLS_H
#define DIGAMMA_CONTROLS_H

#include <stdint.h>

enum {
    FB_DIGAMMA_TRIANGLE = 1u << 8,
    FB_DIGAMMA_L2 = 1u << 9,
    FB_DIGAMMA_R2 = 1u << 10,
    FB_DIGAMMA_L3 = 1u << 11,
};

static inline uint16_t fb_digamma_buttons(uint32_t encoded)
{
    // The held word stores the Sony button bits rotated by eight in its low
    // half. FruityFish NOTES.md also documents the extra L3 and extended bits.
    const uint16_t pad = (uint16_t)(((encoded >> 8) & 0xffu) | ((encoded & 0xffu) << 8));

    // binjgb joypad order is Right, Left, Up, Down, A, B, Select, Start.
    return (uint16_t)(((!!(pad & 0x0020u)) << 0) |  // Right
                     ((!!(pad & 0x0080u)) << 1) |  // Left
                     ((!!(pad & 0x0010u)) << 2) |  // Up
                     ((!!(pad & 0x0040u)) << 3) |  // Down
                     ((!!(pad & 0x4000u)) << 4) |  // Cross
                     ((!!(pad & 0x8000u)) << 5) |  // Square
                     ((!!(pad & 0x0400u)) << 6) |  // L1
                     ((!!(pad & 0x0800u)) << 7) |  // R1
                     (pad & 0x1000u ? FB_DIGAMMA_TRIANGLE : 0) |
                     (pad & 0x0100u ? FB_DIGAMMA_L2 : 0) |
                     (pad & 0x0200u ? FB_DIGAMMA_R2 : 0) |
                     (pad & 0x0002u ? FB_DIGAMMA_L3 : 0));
}

#endif
