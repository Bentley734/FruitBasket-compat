"""Check that the SDK client sends the latest complete Digamma frame."""

import argparse
from pathlib import Path
import subprocess


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="clang")
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
runtime = root / "sdk/runtime"
source = (runtime / "client.c").read_text(encoding="utf-8")
video = source[source.index("// phone_picture():"):source.index("static void send_values(")]

harness = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "proto.h"
#include "video_timing.h"

#define APP_NPICS 1
static uint8_t initial[2 * PH_CHUNK], frame[sizeof initial];
static struct { uint32_t size; const uint8_t *data; } APP_PICS[1] = { {sizeof initial, initial} };
static int g_reg = 1, g_fast_video = 1, g_smooth_video, g_deadline_video, packets, waits;
static uint32_t g_picture_acks;
static uint8_t submitted, generation;
static void hdr(struct ph_hdr *h, int type, size_t len) {
    *h = (struct ph_hdr){ .type = type, .len = (uint16_t)len };
}
static int tx(const void *bytes, size_t len) {
    const struct ph_pic *chunk = bytes;
    assert(chunk->h.type == PH_PIC && chunk->h.len == len);
    assert(chunk->n == PH_CHUNK && chunk->off < sizeof initial && chunk->idx == 0);
    assert(len == offsetof(struct ph_pic, data) + PH_CHUNK);
    submitted = chunk->data[0];
    generation = chunk->gen;
    packets++;
    return g_deadline_video && (packets & 1);
}
#define L(...) ((void)0)
static void usleep(int usec) { assert(usec == 300); waits++; }
''' + video + r'''

int main(void) {
    memset(frame, 0x11, sizeof frame);
    assert(phone_picture(0, frame, sizeof frame) == 0);
    send_pics(0);
    assert(packets == 2 && waits == 2 && !submitted && !generation && g_presend[0] == 2);
    pics_tick(1.00);
    assert(packets == 2);

    g_picture_acks = 1;
    pics_tick(1.01);
    assert(packets == 4 && waits == 2 && submitted == 0x11 && generation == 1);
    memset(frame, 0x22, sizeof frame);
    assert(phone_picture(0, frame, sizeof frame) == 0);
    pics_tick(1.02);
    assert(packets == 4);
    memset(frame, 0x33, sizeof frame);
    assert(phone_picture(0, frame, sizeof frame) == 0);
    pics_tick(1.05);
    assert(packets == 6 && waits == 2 && submitted == 0x33 && generation == 3);
    pics_tick(1.09);
    assert(packets == 8 && submitted == 0x33 && !g_presend[0]);
    pics_tick(1.13);
    assert(packets == 8);

    g_fast_video = 0;
    memset(frame, 0x44, sizeof frame);
    assert(phone_picture(0, frame, sizeof frame) == 0);
    pics_tick(1.20);
    assert(packets == 8);
    pics_tick(1.41);
    assert(packets == 10 && waits == 4 && submitted == 0x44);
    assert(phone_video_interval() == FB_DIGAMMA_FALLBACK_SECONDS);

    g_smooth_video = g_fast_video = 1;
    assert(phone_video_native() && phone_video_interval() == FB_DIGAMMA_SMOOTH_SECONDS);
    memset(frame, 0x55, sizeof frame);
    assert(phone_picture(0, frame, sizeof frame) == 0);
    pics_tick(1.42);
    assert(packets == 12 && waits == 4 && submitted == 0x55);
    memset(frame, 0x66, sizeof frame);
    assert(phone_picture(0, frame, sizeof frame) == 0);
    pics_tick(1.43);
    assert(packets == 14 && waits == 4 && submitted == 0x66);
    pics_tick(1.45);
    assert(packets == 14);
    pics_tick(1.47);
    assert(packets == 16 && submitted == 0x66);
    pics_tick(1.51);
    assert(packets == 16 && !g_presend[0]);
    g_deadline_video = 1;
    assert(phone_video_deadline());
    memset(frame, 0x77, sizeof frame);
    assert(phone_picture(0, frame, sizeof frame) == 0);
    pics_tick(1.53);
    assert(video_datagrams == 2 && video_send_errors == 1);
    memset(frame, 0x88, sizeof frame);
    assert(phone_picture(0, frame, sizeof frame) == 0);
    assert(phone_picture(0, NULL, 0) == 0);
    pics_tick(1.55);
    assert(packets == 18 && !g_presend[0]);
    free(g_pdata[0]);
    puts("Video client preserves registration, coalesces queued frames, retries, and falls back");
    return 0;
}
'''

build = root / "tests/build"
build.mkdir(parents=True, exist_ok=True)
c = build / "video_client_test.c"
exe = build / "video_client_test.exe"
c.write_text(harness, encoding="utf-8")
subprocess.run(
    [args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-static", "-I", str(runtime), str(c), "-o", str(exe)],
    check=True,
)
subprocess.run([str(exe)], check=True)
