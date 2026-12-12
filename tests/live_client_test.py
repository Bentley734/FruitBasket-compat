"""Verify the stock SDK client's negotiated picture and controller transport."""

import argparse
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="clang")
    args = parser.parse_args()
    runtime = Path(__file__).resolve().parents[1] / "sdk/runtime"
    source = (runtime / "client.c").read_text(encoding="utf-8")

    def between(start, end):
        return source[source.index(start):source.index(end)]

    client = "\n".join((
        between("#define LIVE_TICK_US", "_Static_assert(sizeof APP_SLUG"),
        between("int phone_live(void)", "// ---- the host link ----"),
        between("static void send_reg(void)", "static void send_screen(void)"),
        between("// phone_picture():", "static void send_values(int all)"),
        between("static void rx(void)", "int main(void)"),
    ))
    harness = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include "proto.h"
#include "phone.h"
#include "pad_input.h"

#define APP_SLUG "demo"
#define APP_NAME "Demo"
#define APP_VERSION "1"
#define APP_GLYPH 0
#define APP_NEVENTS 0
#define APP_NPICS 2
#define APP_NPAGES 1
#define APP_TABS 0
#define APP_CARD 0
#define APP_CARD_ART 0
#define APP_TAGGED 0
#define APP_SINGLE 1
#define APP_REQ_HOST (-1)
#define MSG_DONTWAIT 0

static const uint32_t APP_EVENT_HASH[1], g_psz[] = {4}, g_scrsize = 4;
static const char *APP_EVENTS[1];
static const uint8_t original[65536] = {11}, art[4096] = {22};
static const struct {
    uint64_t key;
    unsigned size, w, h, fmt;
    const uint8_t *data;
} APP_PICS[] = {{1, sizeof original, 256, 256, 0x62, original},
                {2, sizeof art, 64, 64, 0x62, art}};
static int g_needs, g_reg, g_live, g_focused, g_screen_ok, g_capsknown, g_gameknown, g_game, g_sock, g_evs;
static unsigned g_unmet, g_tdirty[1];
static uint32_t g_token = 123, g_caps, g_picture_acks;
static double now = 3, g_acked, g_live_retry;
static struct fb_pad_input g_pad;
static struct ph_reg registration;
static unsigned chunks, legacy_sleeps, burst_sleeps, last_generation, last_first_byte;
static uint8_t received[512];
static size_t received_size;

double phone_now(void) { return now; }
static void L(const char *fmt, ...) { (void)fmt; }
static uint32_t build_id(void) { return 0; }
static void send_screen(void) { abort(); }
static void send_values(int all) { (void)all; }
void phone_require(int i, int met) { (void)i; (void)met; }
static void screen_tick(double t) { (void)t; }
static void note_repeat(int event) { (void)event; }
static void links(int event) { (void)event; }
void app_event(int event) { (void)event; }
static void hdr(struct ph_hdr *h, int type, size_t len) {
    *h = (struct ph_hdr){ .type = type, .len = (uint16_t)len, .token = g_token, .ver = PH_VER, .slug = APP_SLUG };
}
static void tx(const void *p, size_t n) {
    const struct ph_hdr *h = p;
    assert(h->len == n);
    if (h->type == PH_REG) {
        assert(n == sizeof registration);
        memcpy(&registration, p, n);
    } else {
        const struct ph_pic *pic = p;
        assert(h->type == PH_PIC && pic->idx < APP_NPICS && ph_pic_chunk_valid(pic, n, APP_PICS[pic->idx].size));
        if (!pic->off && !pic->idx) {
            last_generation = pic->gen;
            last_first_byte = pic->data[0];
        }
        chunks++;
    }
}
static void usleep(int us) {
    assert(us == 300 || us == 750);
    legacy_sleeps += us == 300;
    burst_sleeps += us == 750;
}
static ssize_t recv(int fd, void *p, size_t cap, int flags) {
    (void)fd; (void)flags;
    if (!received_size) return -1;
    assert(received_size <= cap);
    size_t size = received_size;
    memcpy(p, received, size);
    received_size = 0;
    return (ssize_t)size;
}
''' + client + r'''
static void deliver(const void *packet, size_t n) {
    assert(n <= sizeof received);
    memcpy(received, packet, n);
    received_size = n;
    rx();
}
static void ack(uint32_t caps, uint32_t pics) {
    struct ph_ack ack = {.caps = caps, .pics = pics, .live = 1, .have_screen = 1};
    hdr(&ack.h, PH_ACK, sizeof ack);
    deliver(&ack, sizeof ack);
}
static void pad(uint32_t sequence, uint16_t held, int active) {
    struct ph_pad p = {.sequence = sequence, .held = held, .active = active};
    hdr(&p.h, PH_PAD, sizeof p);
    deliver(&p, sizeof p);
}
static void test_legacy(void) {
    uint16_t held, pressed;
    ack(PH_CAP_LIVE_PAGE | PH_CAP_LIVE_VISIBLE | PH_CAP_PAD, 3);
    assert(!phone_live_picture_supported() && !phone_live_picture_visible());
    pad(1, 5, 1);
    assert(!phone_pad_state(&held, &pressed) && !held && !pressed);
    assert(!phone_picture(0, original, sizeof original));
    pics_tick(now);
    assert(chunks == 16 && legacy_sleeps == 16 && !burst_sleeps && last_generation == 1);
    pics_tick(now + .2);
    assert(chunks == 16);
    pics_tick(now + .5);
    assert(chunks == 32 && legacy_sleeps == 32 && !burst_sleeps && last_generation == 1);
    assert(!phone_picture(0, NULL, 0));
}
static void test_live(void) {
    const uint32_t caps = PH_CAP_LIVE_PAGE | PH_CAP_LIVE_VISIBLE | PH_CAP_PAD;
    uint16_t held, pressed;
    ack(0, 3);   // a stock host without the extension never advertises support
    assert(!phone_live_picture_supported());
    ack(caps, 0);
    assert(phone_live_picture_supported() && phone_live_picture_visible());
    assert(chunks == 17 && legacy_sleeps == 17 && !last_generation && last_first_byte == 11);
    static uint8_t frame[sizeof original];
    for (unsigned i = 0; i < 300; i++) {
        frame[0] = (uint8_t)i;
        assert(!phone_picture(0, frame, sizeof frame));
        pics_tick(now);
    }
    assert(chunks == 17 && !g_pgen[0]);   // queued replacements consume no generations
    ack(caps, 3);
    pics_tick(now);
    assert(chunks == 33 && burst_sleeps == 3 && last_generation == 1 && last_first_byte == frame[0]);
    now += .02; pics_tick(now);
    assert(chunks == 33);
    now += .03; pics_tick(now);
    assert(chunks == 49 && burst_sleeps == 6 && last_generation == 1);
    pad(10, 0x0101, 1);
    assert(phone_pad_state(&held, &pressed) && held == 0x0101 && pressed == held);
    pad(11, 0x0101, 1);
    pad(10, 0x0200, 1);
    assert(phone_pad_state(&held, &pressed) && held == 0x0101 && !pressed);
    pad(12, 0, 0);
    assert(!phone_pad_state(&held, &pressed) && !held && !pressed);
    pad(13, 1, 1);
    now += .20;
    assert(phone_live_picture_visible() && !phone_pad_state(&held, &pressed) && !held && !pressed);
    now += .20;
    assert(!phone_live_picture_visible());
    ack(PH_CAP_LIVE_PAGE | PH_CAP_PAD, 3);
    assert(!g_pdata[0] && !phone_live_picture_visible());
    assert(!phone_picture(0, frame, sizeof frame));
    pics_tick(now);
    assert(chunks == 49);
    struct ph_hdr reset;
    hdr(&reset, PH_RESET, sizeof reset);
    deliver(&reset, sizeof reset);
    assert(!phone_live_picture_supported() && !g_pdata[0] && !g_pgen[0]);
}
int main(void) {
    send_reg();
    assert((!!(registration.flags & PH_REG_LIVE_PAGE)) == (PHONE_LIVE_PAGE >= 0));
#if PHONE_LIVE_PAGE >= 0
    assert(registration.live_page == PHONE_LIVE_PAGE);
#endif
    g_needs = 1;
    send_reg();
    assert(!(registration.flags & PH_REG_LIVE_PAGE));
    g_needs = 0;
    if (PHONE_LIVE_PAGE < 0) test_legacy(); else test_live();
    assert(!g_evs);
    puts("FruitBasket client negotiation and picture transport passed");
    return 0;
}
'''
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        test_source = work / "live_client.c"
        test_source.write_text(harness, encoding="utf-8")
        for page in (-1, 1):
            executable = work / f"client-{page}.exe"
            subprocess.run([
                args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", f"-DPHONE_LIVE_PAGE={page}",
                "-I", str(runtime), str(test_source), "-o", str(executable),
            ], check=True)
            subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    main()
