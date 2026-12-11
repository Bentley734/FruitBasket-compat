// Test the Digamma mapping against the documented held-word encoding.
#include <assert.h>
#include <stdio.h>
#include "../sdk/runtime/digamma_controls.h"

static uint32_t encode_held(uint32_t buttons)
{
    uint32_t low = buttons & 0xfffcu;
    uint32_t rotated = ((low << 8) | (low >> 8)) & 0xffffu;
    return rotated | ((buttons >> 12) & 0x100u) | ((buttons & 2u) << 8) | (buttons & 0xffff0000u);
}

int main(void)
{
    static const uint32_t sony_buttons[] = {
        0x0020u, 0x0080u, 0x0010u, 0x0040u, 0x4000u, 0x8000u, 0x0400u, 0x0800u,
        0x1000u, 0x0100u, 0x0200u, 0x0002u,
    };
    const uint32_t ignored = 0xffff200du; // Circle and unrelated buttons

    for (unsigned mask = 0; mask < (1u << (sizeof sony_buttons / sizeof sony_buttons[0])); mask++) {
        uint32_t chord = 0;
        for (unsigned bit = 0; bit < sizeof sony_buttons / sizeof sony_buttons[0]; bit++)
            if (mask & (1u << bit)) chord |= sony_buttons[bit];
        assert(fb_digamma_buttons(encode_held(chord)) == mask);
        assert(fb_digamma_buttons(encode_held(chord | ignored)) == mask);
    }

    puts("Digamma controller buttons, combinations and ignored inputs passed");
    return 0;
}
