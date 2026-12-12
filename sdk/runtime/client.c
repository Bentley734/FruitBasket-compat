// client.c - the app side of FruitBasket: links with an app's app.c into the app's payload. Registers the app (name,
// icon, events, screen file) with the phone host (phoned) over UDP (proto.h), keeps it registered, sends its values and
// calls app_event() for its button events. See phone.h and docs/apps.md.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdarg.h>
#include <time.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "proto.h"
#include "phone.h"
#include "pad_input.h"
#include "fbcode.h"
#include "app_gen.h"
#ifndef APP_TAGGED
#define APP_TAGGED 0
#endif
#include "screen.h"
#include "pictures.h"

#define DIR FB_APPS "/" APP_SLUG
#ifndef APP_SINGLE
#define APP_SINGLE 0
#endif
#ifndef PHONE_TICK_S
#define PHONE_TICK_S 0.09   // app_tick period; an app may set it: CFLAGS += -DPHONE_TICK_S=0.04 (values go out once a tick)
#endif
#ifndef APP_REQ_HOST
#define APP_REQ_HOST -1
#endif
#ifndef PHONE_LIVE_PAGE
#if (defined(FB_DIGAMMA_DEADLINE) && FB_DIGAMMA_DEADLINE) || (defined(FB_PLEXVIDEO_30FPS) && FB_PLEXVIDEO_30FPS)
#define PHONE_LIVE_PAGE 1
#else
#define PHONE_LIVE_PAGE -1
#endif
#endif
#define LIVE_TICK_US 4000
#define LIVE_PING_S 0.1
#define LIVE_VISIBLE_S 0.35
#define LIVE_RETRY_S 0.04
_Static_assert(sizeof APP_SLUG < 24 && sizeof APP_NAME < 48 && APP_NEVENTS <= PH_MAXEV_ALL && APP_NPICS <= PH_MAXPICS && APP_NPAGES <= PH_MAXPAGES, "app_gen.h limits");
_Static_assert(PHONE_INTS == PH_INTS && PHONE_TEXTS == PH_TEXTS, "phone.h / proto.h");
_Static_assert(PHONE_LIVE_PAGE == -1 || (APP_SINGLE != 0 && APP_NPICS > 0 && PHONE_LIVE_PAGE >= 0 && PHONE_LIVE_PAGE < PH_VPAGES), "live pictures require a slot and a single-screen page");

static FILE *g_f;
#ifndef PHONE_REPEAT_S
#define PHONE_REPEAT_S 0.35
#endif
static int g_rep, g_rep_ev = -1; static double g_rep_t;
int phone_repeat(void) { return g_rep; }
static void note_repeat(int ev) { double t = phone_now(); g_rep = ev == g_rep_ev && t - g_rep_t < PHONE_REPEAT_S ? g_rep + 1 : 0; g_rep_ev = ev; g_rep_t = t; }
double phone_now(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec / 1e6; }
void phone_log(const char *fmt, ...) {
    if (!g_f) return; time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
    fprintf(g_f, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap; va_start(ap, fmt); vfprintf(g_f, fmt, ap); va_end(ap); fputc('\n', g_f); fflush(g_f);
}
#define L phone_log
const char *phone_dir(void) { return DIR; }
static int g_codest;
int phone_code_status(void) { return g_codest; }
uint64_t phone_code_alloc(const char *tag, uint32_t len, uint64_t near) {
    uint64_t at = fb_code_alloc(tag, len, near, &g_codest);
    if (at) phone_log("code space %s: %u bytes at %#lx", tag, len, (unsigned long)at); else phone_log("code space %s: none (%s)", tag, fb_code_err(g_codest));
    return at;
}
uint64_t phone_data_alloc(const char *tag, uint32_t len) {
    uint64_t at = fb_data_alloc(tag, len, &g_codest);
    if (at) phone_log("data space %s: %u bytes at %#lx", tag, len, (unsigned long)at); else phone_log("data space %s: none (%s)", tag, fb_code_err(g_codest));
    return at;
}
int phone_code_write(const char *tag, uint32_t off, const void *bytes, uint32_t n, const void *old) {
    g_codest = fb_code_write(tag, off, bytes, n, old);
    if (g_codest) phone_log("code space %s: writing %u bytes at +%#x: %s", tag, n, off, fb_code_err(g_codest));
    return g_codest;
}
int phone_rodata_write(const char *tag, uint64_t addr, const void *bytes, const void *old, uint32_t n) {
    g_codest = fb_rodata_write(tag, addr, bytes, old, n);
    if (g_codest) phone_log("rodata %s: %u bytes at %#lx: %s", tag, n, (unsigned long)addr, fb_code_err(g_codest));
    return g_codest;
}
static int g_game, g_gameknown;   // the game process (the host's ack): PHONE_EV_GAME when it changes
int phone_game_pid(void) { return g_game; }
int phone_trigger(const char *name) {
    char p[160]; snprintf(p, sizeof p, DIR "/%s", name); struct stat st;
    if (stat(p, &st)) return 0; unlink(p); return 1;
}

// ---- values: the latest of each, sent when changed (and all again after a (re)registration) ----
static int32_t g_iv[PHONE_INTS]; static uint8_t g_idirty[PHONE_INTS];
static char g_tv[PHONE_TEXTS][PH_TEXTLEN]; static uint8_t g_tdirty[PHONE_TEXTS];
static int32_t g_hotkey = -1; static uint8_t g_hdirty;
void phone_card_hotkey(int on) { if (g_hotkey == !!on) return; g_hotkey = !!on; g_hdirty = 1; }
static int32_t g_cshow = -1; static uint8_t g_cdirty;
static int32_t g_page = -1; static uint8_t g_pdirty;
void phone_page(int n) { if (n < 0 || n >= PH_VPAGES) return; g_page = n; g_pdirty = 1; }   // (sent once: the host moves on from there)
static uint32_t g_caps; static int g_capsknown;
uint32_t phone_host_caps(void) { return g_caps; }
void phone_card_show(int on) { if (g_cshow == !!on) return; g_cshow = !!on; g_cdirty = 1; }
void phone_int(int i, int32_t v) { if (i < 0 || i >= PHONE_INTS || g_iv[i] == v) return; g_iv[i] = v; g_idirty[i] = 1; }
void phone_text(int i, const char *s) {
    if (i < 0 || i >= PHONE_TEXTS) return;
    char b[PH_TEXTLEN]; memset(b, 0, sizeof b); size_t n = strlen(s);
    if (n > sizeof b - 1) { n = sizeof b - 1; while (n && ((uint8_t)s[n] & 0xc0) == 0x80) n--; }   // cut at a character
    memcpy(b, s, n);
    if (!memcmp(b, g_tv[i], sizeof b)) return; memcpy(g_tv[i], b, sizeof b); g_tdirty[i] = 1;
}
static int g_reg, g_live, g_focused, g_screen_ok; static uint32_t g_token;
static double g_acked, g_live_retry;
static uint32_t g_picture_acks;
static struct fb_pad_input g_pad;
static void reset_live_state(void);

// ---- requirements (App(requires=...)): while one is missing the app registers its "Needs" screen instead ----
static uint32_t g_unmet; static int g_needs, g_variant, g_vshown; static double g_tneeds;
static const uint8_t *g_scr = APP_SCREEN; static uint32_t g_scrsize = sizeof APP_SCREEN; static const uint32_t *g_psz = APP_PAGE_SIZE;
void phone_variant(int v) { if (APP_HAS_VARIANT) g_variant = !!v; }
static void reregister(const char *why) {
    L("%s", why);
    g_token = g_token * 1103515245u + 12345u;    // a new registration (the host drops the old one)
    g_reg = g_live = g_focused = g_screen_ok = 0;
    reset_live_state();
}
void phone_require(int i, int met) {
    if (i < 0 || i >= APP_NREQ) return;
    uint32_t u = met ? g_unmet & ~(1u << i) : g_unmet | 1u << i;
    if (u != g_unmet) { L("requirement %d %s", i, met ? "met" : "missing"); g_unmet = u; g_tdirty[0] = 1; }
}
int phone_needs(void) { return g_needs; }
static void needs_text(char *b, size_t n) {   // the Needs screen's TEXT(0): only the missing requirements (app.py needs_text)
    size_t o = 0; b[0] = 0;
#ifdef APP_HAS_REQS
    for (int i = 0; i < APP_NREQ && i < 32; i++) if (g_unmet & 1u << i) {
        int k = snprintf(b + o, n - o, "%s%s~n~~COLOR_GRAY_MID~%s~s~", o ? "~n~~n~" : "", APP_REQS[i][0], APP_REQS[i][1]);
        if (k < 0 || (size_t)k >= n - o) break; o += k;
    }
#endif
    (void)o; (void)n;
}
static void needs_tick(double t) {   // switch screens once the state has held for 3 s (a flaky check doesn't flap the app)
    if (!APP_NREQ || !g_unmet == !g_needs) { g_tneeds = t; return; }
    if (t - g_tneeds < 3) return;
    g_needs = !!g_unmet; g_vshown = -1; g_tdirty[0] = 1;
    reregister(g_needs ? "a requirement is missing: showing the Needs screen" : "requirements met: showing the app");
}
static void screen_tick(double t) {   // the screen to register: Needs, else the variant app.c chose, else the app's
    int v = g_needs ? -2 : g_variant;
    if (v == g_vshown) return;
    g_vshown = v;
    g_scr = v == -2 ? APP_NEEDS_SCREEN : v ? APP_SCREEN_V1 : APP_SCREEN;
    g_scrsize = v == -2 ? sizeof APP_NEEDS_SCREEN : v ? sizeof APP_SCREEN_V1 : sizeof APP_SCREEN;
    g_psz = v ? APP_PAGE_SIZE_V1 : APP_PAGE_SIZE;
    if (v != -2) reregister(v ? "showing the variant screens" : "showing the app's screens");
}
int phone_live(void) { return g_reg && g_live; }
int phone_focused(void) { return g_reg && g_focused; }
int phone_live_picture_supported(void) {
    return PHONE_LIVE_PAGE >= 0 && !g_needs && g_reg && (g_caps & PH_CAP_LIVE_PAGE);
}
int phone_live_picture_visible(void) {
    if (!phone_live_picture_supported() || !g_live || !(g_caps & PH_CAP_LIVE_VISIBLE)) return 0;
    double age = phone_now() - g_acked;
    return age >= 0 && age <= LIVE_VISIBLE_S;
}
int phone_pad_state(uint16_t *held, uint16_t *pressed) {
    if (!phone_live_picture_visible() || !(g_caps & PH_CAP_PAD)) {
        *held = *pressed = g_pad.pressed = 0;
        return 0;
    }
    return fb_pad_take(&g_pad, phone_now(), held, pressed);
}

#if (defined(FB_DIGAMMA_DEADLINE) && FB_DIGAMMA_DEADLINE) || (defined(FB_PLEXVIDEO_30FPS) && FB_PLEXVIDEO_30FPS)
int phone_video_supported(void) { return phone_live_picture_supported(); }
int phone_video_visible(void) { return phone_live_picture_visible(); }
double phone_video_interval(void) {
    if (!phone_video_supported()) return 0.48;
#if defined(FB_PLEXVIDEO_30FPS) && FB_PLEXVIDEO_30FPS
    return 1.0 / 30.0;
#else
    return 1.0 / 60.0;
#endif
}
#endif

#if defined(FB_DIGAMMA_DEADLINE) && FB_DIGAMMA_DEADLINE
#include "digamma_controls.h"

int phone_video_native(void) { return phone_live_picture_supported(); }
int phone_video_deadline(void) { return phone_live_picture_supported(); }
int phone_digamma_skin_ready(void) {
    const uint32_t skin_pictures = 0x1e;   // four static slots follow the display
    return phone_live_picture_visible() && (g_picture_acks & skin_pictures) == skin_pictures;
}
int phone_pad_extended(void) { return phone_live_picture_supported() && (g_caps & PH_CAP_PAD); }
static uint16_t digamma_pad_from_mask(uint16_t pad) {
    // Reuse the legacy conversion, which takes the two Sony button bytes swapped.
    return fb_digamma_buttons((uint16_t)((pad << 8) | (pad >> 8)));
}
int phone_pad_state_extended(uint16_t *held, uint16_t *pressed) {
    uint16_t mask, edges;
    int active = phone_pad_state(&mask, &edges);
    *held = digamma_pad_from_mask(mask);
    *pressed = digamma_pad_from_mask(edges);
    return active;
}
#endif

// ---- the host link ----
static int g_sock = -1; static struct sockaddr_in g_host;
static void hdr(struct ph_hdr *h, int type, size_t len) {
    memset(h, 0, sizeof *h); h->type = type; h->ver = PH_VER; h->len = (uint16_t)len; h->token = g_token;
    strncpy(h->slug, APP_SLUG, sizeof h->slug - 1);
}
static void tx(const void *m, size_t n) { sendto(g_sock, m, n, 0, (const struct sockaddr *)&g_host, sizeof g_host); }
static void ping_host(void) { struct ph_hdr p; hdr(&p, PH_PING, sizeof p); tx(&p, sizeof p); }
static uint32_t build_id(void) {   // FNV-1a of the default screen: the same for its variants
    static uint32_t h; if (h) return h; h = 2166136261u;
    for (size_t i = 0; i < sizeof APP_SCREEN; i++) h = (h ^ APP_SCREEN[i]) * 16777619u;
    return h ? h : 1;
}
static void send_reg(void) {
    struct ph_reg m; memset(&m, 0, sizeof m); hdr(&m.h, PH_REG, sizeof m);
    strncpy(m.name, APP_NAME, sizeof m.name - 1); strncpy(m.version, APP_VERSION, sizeof m.version - 1); m.glyph = APP_GLYPH; m.nev = APP_NEVENTS; m.card = APP_CARD; m.card_art = APP_CARD_ART; m.screen_size = g_scrsize;
    for (int i = 0; i < APP_NEVENTS; i++) { if (i < PH_MAXEV) m.ev[i] = APP_EVENT_HASH[i]; else m.ev_ext[i - PH_MAXEV] = APP_EVENT_HASH[i]; }
    m.nev = APP_NEVENTS < PH_MAXEV ? APP_NEVENTS : PH_MAXEV; m.nev_ext = APP_NEVENTS > PH_MAXEV ? APP_NEVENTS - PH_MAXEV : 0;
    m.npics = APP_NPICS; m.npages = g_needs ? 1 : APP_NPAGES; m.tabs = g_needs ? 0 : APP_TABS; m.flags = (g_needs ? 0 : APP_SINGLE ? PH_REG_SINGLE : 0) | (APP_TAGGED ? PH_REG_TAGGED : 0);
    if (PHONE_LIVE_PAGE >= 0 && !g_needs) { m.flags |= PH_REG_LIVE_PAGE; m.live_page = PHONE_LIVE_PAGE; }
    for (int i = 0; i < m.npages; i++) m.page_size[i] = g_needs ? g_scrsize : g_psz[i];
    for (int i = 0; i < APP_NPICS; i++) { m.pic_key[i] = APP_PICS[i].key; m.pic_size[i] = APP_PICS[i].size; m.pic_w[i] = APP_PICS[i].w; m.pic_h[i] = APP_PICS[i].h; m.pic_fmt[i] = APP_PICS[i].fmt; }
    m.build = g_needs ? 0 : build_id();
    tx(&m, sizeof m);
}
static void send_screen(void) {
    static struct ph_scr m;
    for (uint32_t off = 0; off < g_scrsize; off += PH_CHUNK) {
        uint32_t n = g_scrsize - off < PH_CHUNK ? g_scrsize - off : PH_CHUNK;
        hdr(&m.h, PH_SCR, offsetof(struct ph_scr, data) + n); m.off = off; m.n = n; memcpy(m.data, g_scr + off, n);
        tx(&m, offsetof(struct ph_scr, data) + n); usleep(1500);   // (paced: the host reads every 5-20 ms)
    }
}
// phone_picture(): a picture's current pixels (NULL: the built-in ones) and their generation (0 = as registered)
static uint8_t *g_pdata[APP_NPICS ? APP_NPICS : 1], g_pgen[APP_NPICS ? APP_NPICS : 1], g_presend[APP_NPICS ? APP_NPICS : 1];
static void clear_live_picture(void) {
    free(g_pdata[0]); g_pdata[0] = NULL; g_presend[0] = 0; g_live_retry = 0;
}
static void reset_live_state(void) {
    g_picture_acks = 0;
    g_pad = (struct fb_pad_input){0};
    if (PHONE_LIVE_PAGE >= 0) {
        clear_live_picture();
        g_pgen[0] = 0;
    }
}
static void send_pic(int i, uint8_t gen, const uint8_t *d, int live_frame) {
    static struct ph_pic m;
    for (uint32_t off = 0; off < APP_PICS[i].size; off += PH_CHUNK) {
        uint32_t n = APP_PICS[i].size - off < PH_CHUNK ? APP_PICS[i].size - off : PH_CHUNK;
        hdr(&m.h, PH_PIC, offsetof(struct ph_pic, data) + n); m.idx = (uint8_t)i; m.gen = gen; m.off = off; m.n = n; memcpy(m.data, d + off, n);
        tx(&m, offsetof(struct ph_pic, data) + n);
        if (!live_frame) usleep(300);
        else if (off + n < APP_PICS[i].size && (off + n) % (4u * PH_CHUNK) == 0) usleep(750);
    }
}
static void send_pics(uint32_t have) {     // the pictures the host doesn't have yet (a new registration: generation 0)
    for (int i = 0; i < APP_NPICS; i++) if (!(have >> i & 1)) {
        if (!i && phone_live_picture_supported()) {
            send_pic(i, 0, APP_PICS[i].data, 0);   // original icon or placeholder, even with a live frame queued
        } else {
            g_pgen[i] = 0; g_presend[i] = 0;
            send_pic(i, 0, g_pdata[i] ? g_pdata[i] : APP_PICS[i].data, 0);
        }
    }
}
int phone_picture(int i, const void *bc7, uint32_t size) {
    if (i < 0 || i >= APP_NPICS || (bc7 && size != APP_PICS[i].size)) return -1;
    const int live_frame = !i && phone_live_picture_supported();
    if (live_frame && !bc7) { clear_live_picture(); return 0; }   // the host restores the icon on page exit
    if (bc7 ? (g_pdata[i] && !memcmp(g_pdata[i], bc7, size)) : !g_pdata[i]) return 0;   // already showing it
    if (bc7) { if (!g_pdata[i] && !(g_pdata[i] = malloc(size))) return -1; memcpy(g_pdata[i], bc7, size); } else { free(g_pdata[i]); g_pdata[i] = NULL; }
    if (!live_frame) g_pgen[i] = g_pgen[i] == 255 ? 1 : g_pgen[i] + 1;
    g_presend[i] = live_frame ? 2 : 3;   // send the latest, with a retry if it remains current
    return 0;
}
static void pics_tick(double t) {
    if (!g_reg) return;
    const int live_frame = phone_live_picture_supported();
    if (live_frame && phone_live_picture_visible() && (g_picture_acks & 1u) && g_pdata[0] && g_presend[0] &&
        (g_presend[0] == 2 || t >= g_live_retry || t < g_live_retry - LIVE_RETRY_S)) {
        if (g_presend[0] == 2) g_pgen[0] = g_pgen[0] == 255 ? 1 : g_pgen[0] + 1;
        --g_presend[0];
        g_live_retry = t + LIVE_RETRY_S;
        send_pic(0, g_pgen[0], g_pdata[0], 1);
    }
    static double tl; if (t - tl < 0.4) return; tl = t;
    for (int i = live_frame ? 1 : 0; i < APP_NPICS; i++) if (g_presend[i]) {
        --g_presend[i];
        send_pic(i, g_pgen[i], g_pdata[i] ? g_pdata[i] : APP_PICS[i].data, 0);
    }
}
static void send_values(int all) {
    for (int i = 0; i < PHONE_INTS; i++) if (all || g_idirty[i]) {
        struct ph_int m; memset(&m, 0, sizeof m); hdr(&m.h, PH_INT, sizeof m); m.i = i; m.v = g_iv[i]; tx(&m, sizeof m); g_idirty[i] = 0; }
    if (g_hotkey >= 0 && (all || g_hdirty)) {
        struct ph_int m; memset(&m, 0, sizeof m); hdr(&m.h, PH_INT, sizeof m); m.i = PH_I_CARD_HOTKEY; m.v = g_hotkey; tx(&m, sizeof m); g_hdirty = 0; }
    if (g_page >= 0 && g_pdirty) {
        struct ph_int m; memset(&m, 0, sizeof m); hdr(&m.h, PH_INT, sizeof m); m.i = PH_I_PAGE; m.v = g_page; tx(&m, sizeof m); g_pdirty = 0; }
    if (g_cshow >= 0 && (all || g_cdirty)) {
        struct ph_int m; memset(&m, 0, sizeof m); hdr(&m.h, PH_INT, sizeof m); m.i = PH_I_CARD_SHOW; m.v = g_cshow; tx(&m, sizeof m); g_cdirty = 0; }
    for (int i = 0; i < PHONE_TEXTS; i++) if (all || g_tdirty[i]) {
        struct ph_text m; memset(&m, 0, sizeof m); hdr(&m.h, PH_TEXT, sizeof m); m.i = i;
        if (i == 0 && g_needs) needs_text(m.s, PH_TEXTLEN); else memcpy(m.s, g_tv[i], PH_TEXTLEN);   // (the Needs screen's list: its own text 0)
        tx(&m, sizeof m); g_tdirty[i] = 0; }
}
static int g_evs;   // events delivered since the last app_tick
int sceUserServiceInitialize(void *); int sceSystemServiceLaunchWebBrowser(const char *uri, void *);
int phone_open_url(const char *url) {
    static int init; if (!init) { init = 1; sceUserServiceInitialize(0); }
    int r = sceSystemServiceLaunchWebBrowser(url, 0); L("browser %s: %#x", url, r); return r;
}
static void links(int ev) { for (int i = 0; i < APP_NLINKS; i++) if (APP_LINKS[i].ev == ev && APP_LINKS[i].url) phone_open_url(APP_LINKS[i].url); }
static void rx(void) {
    union { struct ph_hdr h; struct ph_ack a; struct ph_event e; struct ph_pad p; uint8_t b[512]; } m;
    for (;;) {
        ssize_t n = recv(g_sock, &m, sizeof m, MSG_DONTWAIT);
        if (n < (ssize_t)sizeof(struct ph_hdr)) return;
        if (m.h.ver != PH_VER || m.h.token != g_token || strncmp(m.h.slug, APP_SLUG, sizeof m.h.slug)) continue;
        if (m.h.type == PH_ACK && n >= (ssize_t)PH_ACK_V3) {
            int had_live_picture = phone_live_picture_supported();
            uint32_t caps = n >= (ssize_t)PH_ACK_V4 ? m.a.caps : 0;   // (an older host: none)
            if (n >= (ssize_t)sizeof m.a) {   // the game's process (FruitBasket 0.2.0's hosts): a new one -> PHONE_EV_GAME
                int was = g_game; g_game = m.a.game;
                if (g_gameknown && g_game != was) { reset_live_state(); L("the game changed: process %d -> %d", was, g_game); app_event(PHONE_EV_GAME); g_evs++; }
                g_gameknown = 1;
            }
            if (!g_capsknown || caps != g_caps) { L("host caps %x", caps); g_caps = caps; g_capsknown = 1; }
            if (APP_REQ_HOST >= 0) {   // (the app starts on its Needs screen: its own needs PhoneExt, which an older host lacks)
                phone_require(APP_REQ_HOST, !!(caps & PH_CAP_EXT));
                if (!g_unmet && g_needs) { g_needs = 0; g_tdirty[0] = 1; L("the host has FruitBasket 0.2.0's limits"); screen_tick(phone_now()); continue; }   // (at once: re-registers with the app's screen)
            }
            if (!g_reg) { L("registered with the host: app id %x", m.a.app_id); send_values(1); }
            g_reg = 1; g_acked = phone_now();
            if (m.a.live != g_live) L("%s", m.a.live ? "live: on the phone" : "not live (no phone yet)");
            g_live = m.a.live; g_focused = m.a.focused;
            g_picture_acks = m.a.pics;
            if (phone_live_picture_supported()) {
                if (!had_live_picture && g_pdata[0]) g_presend[0] = 2;
                if (!phone_live_picture_visible()) {
                    clear_live_picture();
                    g_pad.active = 0;
                    g_pad.held = g_pad.pressed = 0;
                }
            }
            if (!m.a.have_screen) send_screen();
            else if (!g_screen_ok) { g_screen_ok = 1; L("screen delivered"); }
            if (m.a.have_screen && m.a.pics != (uint32_t)((1ull << APP_NPICS) - 1)) send_pics(m.a.pics);
        } else if (m.h.type == PH_PAD && n == (ssize_t)sizeof m.p && m.h.len == sizeof m.p && m.p.active <= 1 &&
                   phone_live_picture_visible() && (g_caps & PH_CAP_PAD)) {
            fb_pad_receive(&g_pad, m.p.sequence, m.p.active, m.p.held, phone_now());
        } else if (m.h.type == PH_EVENT && n >= (ssize_t)sizeof m.e) {
            if (m.e.ev < 0xE0) note_repeat(m.e.ev);
            if (m.e.ev < APP_NEVENTS) { L("event %s", APP_EVENTS[m.e.ev]); links(m.e.ev); app_event(m.e.ev); g_evs++; }
            else if (PHONE_EV_IS_LEFT(m.e.ev) && (m.e.ev & 0x7f) < APP_NEVENTS) { L("event %s (left)", APP_EVENTS[m.e.ev & 0x7f]); app_event(m.e.ev); g_evs++; }
            else if (m.e.ev >= 0xE0) { app_event(m.e.ev); g_evs++; }   // the host's: PHONE_EV_PAGE(n), PHONE_EV_CARD_*
        } else if (m.h.type == PH_RESET) {
            if (g_reg) L("host asked to register again");
            g_reg = g_live = g_focused = g_screen_ok = 0;
            reset_live_state();
        }
    }
}

int main(void) {
    mkdir(FB_ROOT, 0777); mkdir(FB_APPS, 0777); mkdir(DIR, 0777);
    g_f = fopen(DIR "/" APP_SLUG ".log", "a"); unlink(DIR "/stop");
    struct timeval tv; gettimeofday(&tv, NULL); g_token = (uint32_t)(tv.tv_sec * 1000003u ^ tv.tv_usec ^ (getpid() << 16));
    L("---- %s %s start (FruitBasket %s, screen %u bytes, %d events)", APP_NAME, APP_VERSION, FB_VERSION, (unsigned)sizeof APP_SCREEN, APP_NEVENTS);
    char tok[32]; snprintf(tok, sizeof tok, "%08x", g_token);
    { FILE *o = fopen(DIR "/owner", "w"); if (o) { fputs(tok, o); fclose(o); } }   // the newest run of this app wins
    { FILE *o = fopen("/data/gta6-fm/" APP_SLUG "/owner", "r+"); if (o) { fputs(tok, o); fclose(o); } }   // a pre-0.1 run: exits
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in me; memset(&me, 0, sizeof me); me.sin_family = AF_INET; me.sin_addr.s_addr = htonl(0x7f000001);
    if (g_sock < 0 || bind(g_sock, (struct sockaddr *)&me, sizeof me)) { L("no socket"); return 1; }
    memset(&g_host, 0, sizeof g_host); g_host.sin_family = AF_INET; g_host.sin_port = htons(PH_PORT); g_host.sin_addr.s_addr = htonl(0x7f000001);
    if (APP_REQ_HOST >= 0) { g_unmet = 1u << APP_REQ_HOST; g_needs = 1; }   // until an ACK says the host has PH_CAP_EXT: never
    screen_tick(phone_now());                                                // our screen on a host without PhoneExt / PAGE2
    app_init();
    double treg = 0, tping = 0, towner = 0, tvals = 0, ttick = 0, tlive = 0;
    for (;;) {
        // Leave the normal app cadence alone and wake more often on a live page.
        int wait = PHONE_TICK_S < 0.09 ? (int)(PHONE_TICK_S * 1e6) : 100000;
        if (phone_live_picture_visible() && wait > LIVE_TICK_US) wait = LIVE_TICK_US;
        { fd_set rs; FD_ZERO(&rs); FD_SET(g_sock, &rs); struct timeval w = {0, wait}; select(g_sock + 1, &rs, NULL, NULL, &w); }
        double t = phone_now();
        rx();
        if (phone_live_picture_supported() && t - tping >= LIVE_PING_S) { tping = t; ping_host(); }
        const int fast = phone_live_picture_visible();
        if (t - ttick < PHONE_TICK_S) {
            if (!g_evs && (!fast || (t >= tlive && t - tlive < LIVE_TICK_US / 1000000.0))) continue;
            g_evs = 0; tlive = t; app_tick(t);
            if (g_reg) send_values(0);
            if (fast) pics_tick(t);
            continue;
        }
        ttick = tlive = t; g_evs = 0;
        if (phone_trigger("stop")) break;
        if (t - towner > 1) { towner = t; FILE *o = fopen(DIR "/owner", "r"); char b[32] = {0}; if (o) { fread(b, 1, sizeof b - 1, o); fclose(o); }
            if (b[0] && strcmp(b, tok)) { L("---- superseded by a newer run (%s), exiting", b); if (g_f) fclose(g_f); return 0; } }
        if (g_reg && t - g_acked > PH_TIMEOUT) {
            L("host silent: registering again"); g_reg = g_live = g_focused = g_screen_ok = 0;
            reset_live_state();
        }
        if (!g_reg) { if (t - treg > 1) { treg = t; send_reg(); } }
        else {
            if (!phone_live_picture_supported() && t - tping > 1) { tping = t; ping_host(); }
            if (t - tvals > 5) { tvals = t; send_values(1); } else send_values(0);   // all again now and then (UDP)
        }
        app_tick(t); needs_tick(t); screen_tick(t); pics_tick(t);
    }
    struct ph_hdr b; hdr(&b, PH_BYE, sizeof b); tx(&b, sizeof b);
    L("---- %s stop", APP_NAME); if (g_f) fclose(g_f);
    return 0;
}
