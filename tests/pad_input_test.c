#include <assert.h>
#include <stdio.h>
#include "pad_input.h"

int main(void)
{
    struct fb_pad_input state = {0};
    uint16_t held, pressed;
    assert(!fb_pad_take(&state, 1.0, &held, &pressed) && !held && !pressed);

    fb_pad_receive(&state, UINT32_MAX, 1, 0x11, 1.01);
    assert(fb_pad_take(&state, 1.02, &held, &pressed) && held == 0x11 && pressed == 0x11);
    assert(fb_pad_take(&state, 1.03, &held, &pressed) && held == 0x11 && !pressed);
    fb_pad_receive(&state, 0, 1, 0x431, 1.04);
    fb_pad_receive(&state, 1, 1, 0x11, 1.05);
    fb_pad_receive(&state, 0, 1, 0xff, 1.06); // an earlier sample arrives late
    assert(fb_pad_take(&state, 1.07, &held, &pressed) && held == 0x11 && pressed == 0x420);

    fb_pad_receive(&state, 2, 0, 0xff, 1.08);
    assert(!fb_pad_take(&state, 1.09, &held, &pressed) && !held && !pressed);
    fb_pad_receive(&state, 3, 1, 0x80, 2.0);
    assert(!fb_pad_take(&state, 2.2, &held, &pressed) && !held && !pressed);
    fb_pad_receive(&state, 4, 1, 0x80, 2.21);
    assert(fb_pad_take(&state, 2.22, &held, &pressed) && held == 0x80 && pressed == 0x80);
    puts("Controller hold, tap, release, packet ordering, and timeout verified");
    return 0;
}
