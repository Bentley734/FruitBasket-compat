#include <assert.h>
#include <stdio.h>
#include "video_timing.h"

static unsigned smooth_updates(double core_interval, double paint_cost) {
    double host_deadline = 0, host_at = 0, app_at = 0, core_at = 0;
    const double poll = FB_DIGAMMA_POLL_US / 1000000.0;
    unsigned painted = 0, offered = 0, latest = 0;
    while (host_at < 10.0) {
        for (; app_at <= host_at; app_at += poll) {
            if (core_at > app_at) continue;
            core_at += core_interval;
            offered++;
        }
        if (latest != offered && fb_frame_due(host_at, &host_deadline, FB_DIGAMMA_SMOOTH_SECONDS)) {
            latest = offered;
            painted++;
            host_at += paint_cost;
        }
        host_at += poll;
    }
    return painted;
}

int main(void)
{
    double next = 0;
    unsigned frames = 0;
    for (int tick = 0; tick < 625; ++tick)
        frames += (unsigned)fb_frame_due(tick * 0.016, &next, FB_DIGAMMA_FRAME_SECONDS);
    assert(frames == 250);

    // A long stall presents one frame and resumes from the new time.
    assert(fb_frame_due(30, &next, FB_DIGAMMA_FRAME_SECONDS));
    assert(!fb_frame_due(30.01, &next, FB_DIGAMMA_FRAME_SECONDS));
    assert(fb_frame_due(30.04, &next, FB_DIGAMMA_FRAME_SECONDS));
    assert(fb_frame_due(1, &next, FB_DIGAMMA_FRAME_SECONDS));

    assert(fb_frame_newer(255, 254));
    assert(fb_frame_newer(1, 255));
    assert(fb_frame_newer(37, 0));
    assert(!fb_frame_newer(0, 255));
    assert(!fb_frame_newer(253, 3));
    assert(!fb_frame_newer(7, 7));

    unsigned gb_frames = smooth_updates(70224.0 / 4194304.0, 0.005);
    unsigned pal_frames = smooth_updates(1.0 / 50.0, 0.005);
    assert(gb_frames >= 585 && gb_frames <= 599);
    assert(pal_frames >= 490 && pal_frames <= 501);
    printf("10-second simulation: %u legacy updates, %u Game Boy native updates, %u PAL updates\n",
           frames, gb_frames, pal_frames);
    unsigned resynced = 0, native_frames = 0, presented = 0;
    const double interval = 1.0 / 60.099;
    double core_deadline = 1, paint_deadline = 0;
    for (unsigned i = 0; i < 601; ++i) {
        double now = core_deadline + (i % 3) * .0003;
        native_frames += fb_native_steps(now, &core_deadline, interval, &resynced);
        presented += fb_frame_due(now + .003, &paint_deadline, FB_DIGAMMA_NATIVE_MIN_SECONDS);
    }
    assert(native_frames == 601 && presented == 601 && !resynced);
    assert(fb_native_steps(30, &core_deadline, interval, &resynced) == FB_DIGAMMA_MAX_CATCHUP);
    assert(resynced == 1 && core_deadline > 30);
    assert(fb_wait_us(-.005, 4000) == 0 && fb_wait_us(.005, 4000) == 4000);
    assert(fb_wait_us(.0010005, 4000) == 1001);
    printf("Deadline simulation presented all %u frames at 60.099 Hz; large stalls resync once\n", presented);
    return 0;
}
