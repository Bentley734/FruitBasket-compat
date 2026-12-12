#!/usr/bin/env python3
"""Exercise the real host's foreground frame assembler and guarded painter."""

import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "sdk/runtime"
HOST = (RUNTIME / "host.c").read_text(encoding="utf-8")


def host_part(start, stop):
    first = HOST.index(start)
    return HOST[first:HOST.index(stop, first)]


STUBS = r'''
static struct app A[PH_MAXAPPS];
#include "legacy_video.h"
static int g_active, g_inapp, g_vpage, g_pid = 1, g_picnow;
static int writes, acks;
static const uint64_t address = 0x10000;
_Alignas(4096) static uint8_t pixels[65536];
static int live(void) { return 1; }
static void tex_probe(void) {}
static double phone_now(void) { return 10; }
static int pic_shared(uint64_t key) { (void)key; return 0; }
static struct pic *pic_other(uint64_t key, const struct app *app) { (void)key; (void)app; return NULL; }
static int pic_painted_by_other(const struct pic *p, const uint8_t *image) { (void)p; (void)image; return 0; }
static uint64_t tex_find(const struct pic *p) { (void)p; return 1; }
static int tex_taken(uint64_t tex, const struct pic *p) { (void)tex; (void)p; return 0; }
static int tex_check(uint64_t tex, const struct pic *p, uint64_t *mem) { (void)p; *mem = address; return tex == 1; }
static int dr(uint64_t mem, void *out, size_t size) {
    assert(mem >= address && mem - address + size <= sizeof pixels);
    memcpy(out, pixels + mem - address, size);
    return 0;
}
static int dw(uint64_t mem, const void *in, size_t size) {
    assert(mem >= address && mem - address + size <= sizeof pixels);
    ++writes;
    memcpy(pixels + mem - address, in, size);
    return 0;
}
static void reply(struct app *a, const struct sockaddr_in *to, int type, const char *slug, uint32_t token) {
    (void)a; (void)to; (void)slug; (void)token;
    assert(type == PH_ACK);
    ++acks;
}
#define L(...) ((void)printf(__VA_ARGS__), (void)putchar('\n'))
'''


CASES = r'''
static void picture(struct app *a, uint8_t generation, uint8_t color, unsigned chunks, int valid) {
    struct ph_pic packet = {.idx = 0, .gen = generation, .n = PH_CHUNK};
    memset(packet.data, color, sizeof packet.data);
    for (unsigned i = 0; i < PH_CHUNK; i += 16) packet.data[i] = valid ? 0x40 : 0;
    for (unsigned i = 0; i < chunks; ++i) {
        packet.off = i * PH_CHUNK;
        pic_chunk(a, &packet, sizeof packet);
    }
}

int main(void) {
    struct app *a = &A[0];
    *a = (struct app){.used = 1, .ready = 1, .npics = 1, .live_picture = 1, .live_page = 2};
    struct pic *p = &a->pic[0];
    *p = (struct pic){.key = 1, .w = 256, .h = 256, .size = sizeof pixels,
                     .data = malloc(sizeof pixels), .got = calloc(16, 1)};
    assert(p->data && p->got);
    memset(pixels, 0x23, sizeof pixels);
    picture(a, 0, 0x31, 16, 1);
    assert(p->done);
    pic_tick(0, 0);
    assert(writes == 1 && pixels[1] == 0x31 && pixels[sizeof pixels - 1] == 0x31);

    picture(a, 1, 0x32, 16, 1);   // Background picture is discarded.
    live_picture_tick(1.0);
    assert(!p->live_pending && writes == 1 && !acks);
    g_inapp = 1;
    g_vpage = 2;
    picture(a, 1, 0x32, 15, 1);   // A partial foreground generation is not displayable.
    live_picture_tick(1.0);
    assert(!p->live_pending && writes == 1 && acks == 1);
    picture(a, 1, 0x32, 16, 1);
    picture(a, 2, 0x33, 16, 0);   // A malformed generation cannot replace the complete frame.
    live_picture_tick(1.0);
    assert(writes > 1 && pixels[1] == 0x32 && pixels[sizeof pixels - 1] == 0x32);
    int before = writes;

    picture(a, 3, 0x34, 16, 1);
    picture(a, 4, 0x35, 16, 1);   // Coalesce two complete pending frames and ignore an old retry.
    picture(a, 3, 0x34, 16, 1);
    live_picture_tick(1.005);
    assert(writes == before && p->live_pending);
    live_picture_tick(1.02);
    assert(!p->live_pending && pixels[1] == 0x35 && pixels[sizeof pixels - 1] == 0x35);

    g_vpage = 0;
    live_picture_tick(1.04);
    assert(!p->live_pixels && pixels[1] == 0x31 && acks == 2); // Restore the registered icon.
    pics_release(a);
    assert(pixels[1] == 0x23 && pixels[sizeof pixels - 1] == 0x23); // Restore the game's image on exit.
    puts("live picture: foreground, complete frames, pacing and restoration passed");
    return 0;
}
'''


source = '''
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include "copy_bounds.h"
#include "proto.h"
#include "sha256.h"
struct sockaddr_in { unsigned unused; };
''' + host_part("struct app {", "static struct app A") + STUBS + host_part(
    "static int live_page_visible(", "static void reply(") + host_part(
    "static int pic_paint(", "static void launch_note(") + host_part(
    "static int live_write_piece(", "// the app on screen restarted") + host_part(
    "static int picture_generation_newer(", "// ---- code space for payloads") + CASES

with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    src = directory / "live_picture_test.c"
    src.write_text(source, encoding="utf-8")
    executable = directory / ("live_picture_test.exe" if os.name == "nt" else "live_picture_test")
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                    "-I", str(RUNTIME), "-o", str(executable), str(src)], check=True)
    subprocess.run([str(executable)], check=True)
