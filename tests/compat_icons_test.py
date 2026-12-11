"""Exercise the production static picture policy, upload ACKs and guarded paint."""

import ast
import argparse
from pathlib import Path
import subprocess
import struct


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="clang")
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
source = (root / "sdk/runtime/host.c").read_text(encoding="utf-8")
helpers = source[source.index("#define DIGAMMA_FRAME_KEY"):source.index("static void pics_tick(")]
acks = source[source.index("static uint32_t compat_picture_acks("):source.index("static void reply(")]
receive = source[source.index("        case PH_PIC:"):source.index("        case PH_PING:")]
# Invoke the exact SDK key function without importing its unrelated image modules.
tree = ast.parse((root / "sdk/layout/phonekit/picture.py").read_text(encoding="utf-8"))
key_code = ast.Module(body=[n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == "key"], type_ignores=[])
key_scope = {"struct": struct, "M64": (1 << 64) - 1}
exec(compile(key_code, "phonekit.picture.key", "exec"), key_scope)
assert key_scope["key"]("vehicle_underglow_off") == 0x256f03666f21b940
assert key_scope["key"]("audio_mix_haitian") == 0x10a999ef905e45be

harness = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include "proto.h"
#include "copy_bounds.h"
#include "video_timing.h"
#define FB_COMPAT_PHONE_ICONS 1
struct pic {
    uint64_t key; uint32_t size, ngot, frames_received, frames_replaced, frames_incomplete; uint16_t w, h;
    uint8_t fmt, done, gen, clash, frame_pending, showing_frame;
    uint8_t *data, *got, *orig, *stage, *painted, *icon; uint64_t tex, mem;
};
struct app { int used, nwant, npics, smooth_video, deadline_video; char slug[24]; struct pic pic[PH_MAXPICS]; };
static struct app A[PH_MAXAPPS];
static int g_vpage, g_inapp, g_active = -1, g_pid = 100;
static int live(void) { return 1; }
static double video_now(void) { return 1.0; }
static uint8_t pixels[65536], image[65536];
static uint64_t address = 1000;
static int read_failure, write_failure, writes, reloaded;
static int dr(uint64_t mem, void *dst, size_t n) {
    if (read_failure || mem < address || mem - address > sizeof pixels || n > sizeof pixels - (mem - address)) return -1;
    memcpy(dst, pixels + (mem - address), n);
    return 0;
}
static int dw(uint64_t mem, const void *src, size_t n) {
    assert(mem >= address && mem - address < sizeof pixels && n <= sizeof pixels - (mem - address));
    writes++;
    if (write_failure) return -1;
    memcpy(pixels + (mem - address), src, n);
    return 0;
}
static int tex_check(uint64_t tex, const struct pic *p, uint64_t *mem) {
    assert(tex == 2 && (!p->tex || p->tex == tex));
    *mem = address + (uint64_t)reloaded;
    return 1;
}
static uint64_t tex_find(const struct pic *p) { (void)p; return 2; }
static int tex_taken(uint64_t tex, const struct pic *p) { (void)tex; (void)p; return 0; }
static void test_log(const char *fmt, ...) { (void)fmt; }
#define L(...) test_log(__VA_ARGS__)
''' + acks + helpers + r'''
static void receive_pic(struct app *a, struct ph_pic packet, ssize_t n) {
    union { struct ph_pic p; } m;
    m.p = packet;
    switch (PH_PIC) {
''' + receive + r'''
    }
}

static void transfer_and_reset(void) {
    struct app a = { .nwant = 4, .npics = 2, .slug = "fruityfish" };
    for (int i = 0; i < a.npics; i++) {
        struct pic *p = &a.pic[i]; p->size = i ? 16384 : 65536;
        p->data = calloc(p->size, 1); p->got = calloc(p->size / PH_CHUNK, 1);
        assert(p->data && p->got);
    }
    assert(compat_picture_acks(&a) == 12); // both admitted slots wait, others suppressed
    struct ph_pic packet = {0}; memset(packet.data, 0x6a, sizeof packet.data);
    packet.n = PH_CHUNK; packet.idx = 1;
    packet.gen = 1; // no runtime replacement of either static picture
    receive_pic(&a, packet, sizeof packet); assert(!a.pic[1].ngot);
    packet.gen = 0;
    for (uint32_t off = 0; off < 16384; off += PH_CHUNK) {
        packet.off = off; receive_pic(&a, packet, sizeof packet);
        if (off < 12288) assert(!a.pic[1].done && compat_picture_acks(&a) == 12);
    }
    assert(a.pic[1].done && a.pic[1].ngot == 4 && compat_picture_acks(&a) == 14);
    receive_pic(&a, packet, sizeof packet); assert(a.pic[1].ngot == 4); // duplicate chunk
    packet.idx = 0;
    for (uint32_t off = 0; off < 65536; off += PH_CHUNK) {
        packet.off = off; receive_pic(&a, packet, sizeof packet);
    }
    assert(a.pic[0].done && compat_picture_acks(&a) == 15);
    for (int i = 0; i < a.npics; i++) {
        a.pic[i].orig = malloc(a.pic[i].size); a.pic[i].stage = malloc(a.pic[i].size);
        assert(a.pic[i].orig && a.pic[i].stage);
        a.pic[i].tex = a.pic[i].mem = 1234; a.pic[i].gen = a.pic[i].clash = 1;
    }
    compat_pics_reset(&a);
    assert(compat_picture_acks(&a) == 12);
    for (int i = 0; i < a.npics; i++) {
        struct pic *p = &a.pic[i];
        assert(!p->orig && !p->stage && !p->tex && !p->mem && !p->gen && !p->done && !p->ngot && !p->clash);
        for (uint32_t j = 0; j < p->size; j++) assert(!p->data[j]);
        for (uint32_t j = 0; j < p->size / PH_CHUNK; j++) assert(!p->got[j]);
    }
    compat_pics_reset(&a);
    for (int i = 0; i < a.npics; i++) { free(a.pic[i].data); free(a.pic[i].got); }
    // Existing icon-only clients still upload and ACK just slot zero.
    a.nwant = a.npics = 1; a.pic[0].done = 0;
    assert(!compat_picture_acks(&a)); a.pic[0].done = 1; assert(compat_picture_acks(&a) == 1);
}

static void frame_chunks(struct app *a, uint8_t gen, uint8_t color, int limit) {
    struct ph_pic packet = { .n = PH_CHUNK, .gen = gen };
    memset(packet.data, color, sizeof packet.data);
    for (int i = 0; i < PH_CHUNK; i += 16) packet.data[i] = 0x40;
    for (int i = 0; i < limit; i++) {
        packet.off = (uint32_t)i * PH_CHUNK;
        receive_pic(a, packet, sizeof packet);
    }
}

static void digamma_frames(void) {
    struct app *a = &A[0];
    strcpy(a->slug, "digamma");
    a->used = 1;
    a->nwant = a->npics = 1;
    struct pic *p = &a->pic[0];
    p->key = DIGAMMA_FRAME_KEY;
    p->size = 65536;
    p->data = calloc(1, p->size);
    p->got = calloc(1, 16);
    assert(p->data && p->got);
    memset(pixels, 0x11, sizeof pixels);
    frame_chunks(a, 0, 0x12, 16);
    assert(p->done && !p->frame_pending);
    g_inapp = 1; g_vpage = 1; g_active = 1;
    frame_chunks(a, 1, 0x23, 16);
    assert(p->gen == 0 && !p->frame_pending);
    g_active = 0;
    frame_chunks(a, 1, 0x23, 15);
    assert(!p->frame_pending && p->ngot == 15);
    frame_chunks(a, 1, 0x23, 16);
    assert(p->frame_pending && p->ngot == 16);
    digamma_video_tick(1.00);
    assert(p->orig && p->painted && !p->frame_pending && pixels[1] == 0x23);
    frame_chunks(a, 2, 0x34, 16);
    digamma_video_tick(1.02);
    assert(pixels[1] == 0x23 && p->frame_pending);
    frame_chunks(a, 3, 0x35, 16);
    frame_chunks(a, 2, 0x34, 16);
    frame_chunks(a, 0, 0x66, 16);
    assert(p->frames_received == 3 && p->frames_replaced == 1);
    digamma_video_tick(1.04);
    assert(pixels[1] == 0x35 && p->orig[1] == 0x11 && p->gen == 3);
    g_vpage = 0;
    digamma_video_tick(1.05);
    assert(!p->orig && !p->painted && !p->mem && pixels[1] == 0x11);

    g_vpage = 1;
    frame_chunks(a, 4, 0x45, 16);
    compat_frame_tick(a, p);
    pixels[17] = 0x99;
    int before = writes;
    frame_chunks(a, 5, 0x56, 16);
    compat_frame_tick(a, p);
    assert(p->clash && writes == before && pixels[17] == 0x99);
    compat_frame_release(p);
    assert(writes == before);
    compat_pics_reset(a);
    free(p->data);
    free(p->got);
    memset(a, 0, sizeof *a);
}
static void digamma_icon(void) {
    struct app *a = &A[0];
    *a = (struct app){ .used = 1, .nwant = 1, .npics = 1, .smooth_video = 1, .slug = "digamma" };
    struct pic *p = &a->pic[0];
    p->key = DIGAMMA_FRAME_KEY;
    p->size = sizeof pixels;
    p->data = calloc(1, p->size);
    p->got = calloc(1, p->size / PH_CHUNK);
    p->icon = malloc(p->size);
    assert(p->data && p->got && p->icon);
    memset(pixels, 0x10, sizeof pixels);
    g_inapp = 1; g_vpage = 1; g_active = 0;
    frame_chunks(a, 1, 0x23, 16);
    assert(!p->done && !p->gen);
    g_vpage = 0;
    frame_chunks(a, 0, 0x45, 16);
    assert(p->done && p->icon[1] == 0x45);
    compat_frame_tick(a, p);
    assert(p->mem == address && p->orig[1] == 0x10 && pixels[1] == 0x45 && !p->showing_frame);
    g_vpage = 1;
    frame_chunks(a, 1, 0x22, 16);
    digamma_video_tick(1.1);
    assert(p->showing_frame && pixels[1] == 0x22);
    frame_chunks(a, 2, 0x32, 16);
    digamma_video_tick(1.112);
    assert(p->frame_pending && pixels[1] == 0x22);
    digamma_video_tick(1.12);
    assert(!p->frame_pending && pixels[1] == 0x32);
    a->deadline_video = 1;
    frame_chunks(a, 3, 0x42, 15);
    frame_chunks(a, 4, 0x43, 16);
    assert(p->frames_incomplete == 1);
    digamma_video_tick(1.14);
    assert(!p->frame_pending && pixels[1] == 0x43);
    frame_chunks(a, 5, 0x44, 16);
    digamma_video_tick(1.155);
    assert(!p->frame_pending && pixels[1] == 0x44);
    g_vpage = 0;
    digamma_video_tick(2.00);
    assert(!p->showing_frame && !p->frame_pending && pixels[1] == 0x45 && p->orig[1] == 0x10);
    compat_frame_release(p);
    assert(!p->mem && pixels[1] == 0x10);
    compat_pics_reset(a);
    free(p->icon);
    free(p->data);
    free(p->got);
    memset(a, 0, sizeof *a);
}
int main(void) {
    struct ph_reg reg = {0};
    reg.npics = 3;
    reg.pic_w[0] = reg.pic_h[0] = 256;
    reg.pic_size[0] = sizeof image;
    reg.pic_fmt[0] = 0x62;
    reg.pic_key[0] = UINT64_C(0xec7a0bb0715e66c6);
    assert(compat_icon("fruityfish", &reg) == 1);
    reg.pic_key[1] = UINT64_C(0x256f03666f21b940);
    reg.pic_w[1] = reg.pic_h[1] = 128; reg.pic_fmt[1] = 0x62; reg.pic_size[1] = 16384;
    assert(compat_icon("fruityfish", &reg) == 2);
    reg.pic_key[1]++; assert(compat_icon("fruityfish", &reg) == 1); reg.pic_key[1]--;
    reg.pic_w[1]--; assert(compat_icon("fruityfish", &reg) == 1); reg.pic_w[1]++;
    reg.pic_h[1]--; assert(compat_icon("fruityfish", &reg) == 1); reg.pic_h[1]++;
    reg.pic_fmt[1]--; assert(compat_icon("fruityfish", &reg) == 1); reg.pic_fmt[1]++;
    reg.pic_size[1]--; assert(compat_icon("fruityfish", &reg) == 1); reg.pic_size[1]++;
    reg.npics = 1; assert(compat_icon("fruityfish", &reg) == 1); reg.npics = 3;
    assert(!compat_icon("fruitbasket", &reg));
    assert(!compat_icon("other", &reg));
    reg.pic_key[0] = UINT64_C(0x4565e7460cd71e92);
    assert(compat_icon("fruitbasket", &reg) == 1); // matching slot1 cannot widen FruitBasket
    reg.pic_size[0]--;
    assert(!compat_icon("fruitbasket", &reg));
    reg.pic_size[0]++;
    reg.npics = 1;
    reg.pic_key[0] = DIGAMMA_FRAME_KEY;
    assert(compat_icon("digamma", &reg) == 1);
    assert(!compat_icon("fruityfish", &reg));
    reg.pic_key[0]++;
    assert(!compat_icon("digamma", &reg));
    struct pic p = { .tex = 2, .size = sizeof image, .data = image };
    memset(image, 0x6a, sizeof image);
    memset(pixels, 0x11, sizeof pixels);
    read_failure = 1;
    compat_icon_paint(&p, address, "fruitbasket");
    assert(!writes && !p.orig);
    read_failure = 0;
    reloaded = 1;
    compat_icon_paint(&p, address, "fruitbasket");
    assert(!writes && !p.orig);
    reloaded = 0;
    compat_icon_paint(&p, address, "fruitbasket");
    int initial_writes = writes;
    assert(initial_writes >= 16 && pixels[0] == 0x6a && p.orig[0] == 0x11);
    pixels[300] = 0x5c;
    compat_icon_paint(&p, address, "fruitbasket");
    compat_icon_release(&p, address);
    assert(writes == initial_writes && pixels[300] == 0x5c);
    pixels[300] = 0x6a;
    compat_icon_release(&p, address);
    assert(writes > initial_writes && pixels[0] == 0x11);
    int restored_writes = writes;
    address += 4096;
    compat_icon_paint(&p, address, "fruitbasket");
    assert(writes == restored_writes);
    free(p.orig);
    p.orig = NULL;
    p.mem = 0;
    write_failure = 1;
    compat_icon_paint(&p, address, "fruitbasket");
    compat_icon_paint(&p, address, "fruitbasket");
    assert(writes == restored_writes + 1 && !p.orig);
    // The new 128px theme uses the same guarded writer without touching its tail.
    p.mem = 0; p.size = 16384; write_failure = 0;
    memset(pixels, 0x11, sizeof pixels);
    compat_icon_paint(&p, address, "fruityfish");
    assert(p.orig && pixels[16383] == 0x6a && pixels[16384] == 0x11 && pixels[65535] == 0x11);
    compat_icon_release(&p, address);
    assert(pixels[16383] == 0x11); free(p.orig);
    transfer_and_reset();
    digamma_frames();
    digamma_icon();
    puts("Compatibility icons, scoped video uploads, home icon transitions and guarded restoration passed");
    return 0;
}
'''

out = root / "tests/build"
out.mkdir(parents=True, exist_ok=True)
c = out / "compat_icons_host.c"
c.write_text(harness, encoding="utf-8")
exe = out / "compat_icons_host.exe"
subprocess.run([args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-static",
                "-I", str(root / "sdk/runtime"), str(c), "-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)
