#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "phone.h"
#include "proto.h"

struct sockaddr { int unused; };
struct pic { uint64_t mem, tex, owned; char painted[65]; uint8_t done, repaint, clash; };
struct app {
    struct sockaddr addr; char slug[24]; uint32_t token; int used, visible;
    int glyph, card, card_art, legacy_video, legacy_flags, live_picture;
    unsigned npics; int32_t iv[PH_INTS]; struct pic pic[5];
};
static struct app A[PH_MAXAPPS];
#include "legacy_video.h"
static int g_active, g_held, g_pid = 1, g_sock;
static int packets, unreadable;
static double now = 1;
static uint16_t buttons;
static struct ph_pad latest;
static struct legacy_pad old;

static double phone_now_test(void) { return now; }
static int live_page_visible(const struct app *a) { return a->used && a->visible && g_pid > 0; }
static int dr(uint64_t addr, void *dst, size_t size) {
    (void)addr;
    assert(size == sizeof(uint32_t));
    if (unreadable) return -1;
    uint32_t game_word = ((buttons & 0xffu) << 8) | (buttons >> 8);
    memcpy(dst, &game_word, size);
    return 0;
}
static int sendto(int sock, const void *bytes, size_t len, int flags, const struct sockaddr *peer, size_t peer_len) {
    assert(sock == g_sock && !flags && peer_len == sizeof A[0].addr);
    assert(peer == &A[0].addr || peer == &A[1].addr);
    assert(len == sizeof latest);
    if (((const struct ph_hdr *)bytes)->type == FB_LEGACY_PAD_TYPE) {
        memcpy(&old, bytes, len);
        assert(old.h.ver == PH_VER && old.h.len == sizeof old && old.sequence == (uint32_t)(packets + 1));
        ++packets;
        return (int)len;
    }
    memcpy(&latest, bytes, len);
    assert(latest.h.type == PH_PAD && latest.h.ver == PH_VER && latest.h.len == sizeof latest);
    assert(latest.sequence == (uint32_t)(packets + 1));
    ++packets;
    return (int)len;
}

#define phone_now phone_now_test
#include "foreground_pad.h"

static void tick(void) {
    now += .005;
    foreground_pad_tick();
}

int main(void) {
    A[0] = (struct app){.slug = "player", .used = 1, .visible = 1, .token = 101};
    A[1] = (struct app){.slug = "other", .used = 1, .visible = 1, .token = 201};
    buttons = PHONE_PAD_CROSS;
    tick();
    assert(packets == 1 && latest.active && !latest.held);
    foreground_pad_tick();
    assert(packets == 1);
    buttons = 0;
    tick();
    assert(latest.active && !latest.held);
    buttons = PHONE_PAD_RIGHT | PHONE_PAD_L1 | PHONE_PAD_CROSS;
    tick();
    assert(latest.active && latest.held == buttons && latest.h.token == 101);
    g_active = 1;
    int before = packets;
    tick();
    assert(packets == before + 2 && latest.active && !latest.held && latest.h.token == 201);
    unreadable = 1;
    tick();
    assert(!latest.active && !latest.held);
    g_held = 1;
    tick();
    assert(!latest.active && !latest.held);
    before = packets;
    tick();
    assert(packets == before);
    A[1].legacy_video = FB_LEGACY_DIGAMMA;
    g_held = unreadable = buttons = 0;
    tick();
    assert(old.h.token == 201 && old.active && !old.held && !old.held_hi);
    buttons = PHONE_PAD_RIGHT | PHONE_PAD_CROSS | PHONE_PAD_TRIANGLE;
    tick();
    assert(old.active && old.held == 0x11 && old.held_hi == 1);
    puts("Foreground pad video-page gating, opening press, and handoff passed");
    return 0;
}
