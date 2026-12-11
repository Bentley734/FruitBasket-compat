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
#include "video_timing.h"
#include "app_gen.h"
#include "screen.h"
#include "pictures.h"

#define DIR FB_APPS "/" APP_SLUG
#ifndef APP_SINGLE
#define APP_SINGLE 0
#endif
_Static_assert(sizeof APP_SLUG < 24 && sizeof APP_NAME < 48 && APP_NEVENTS <= PH_MAXEV && APP_NPICS <= PH_MAXPICS && APP_NPAGES <= PH_MAXPAGES, "app_gen.h limits");

static FILE *g_f;
double phone_now(void) {
#if defined(FB_DIGAMMA_DEADLINE) && FB_DIGAMMA_DEADLINE
    struct timespec ts;
    if (!clock_gettime(CLOCK_MONOTONIC, &ts)) return ts.tv_sec + ts.tv_nsec / 1e9;
#endif
    struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec / 1e6;
}
void phone_log(const char *fmt, ...) {
    if (!g_f) return; time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
    fprintf(g_f, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap; va_start(ap, fmt); vfprintf(g_f, fmt, ap); va_end(ap); fputc('\n', g_f); fflush(g_f);
}
#define L phone_log
const char *phone_dir(void) { return DIR; }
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
static struct fb_pad_input g_pad;
static uint32_t g_picture_acks;
static int g_fast_video, g_extended_pad, g_smooth_video, g_deadline_video;

// ---- requirements (App(requires=...)): while one is missing the app registers its "Needs" screen instead ----
static uint32_t g_unmet; static int g_needs, g_variant, g_vshown; static double g_tneeds;
static const uint8_t *g_scr = APP_SCREEN; static uint32_t g_scrsize = sizeof APP_SCREEN; static const uint32_t *g_psz = APP_PAGE_SIZE;
void phone_variant(int v) { if (APP_HAS_VARIANT) g_variant = !!v; }
static void reregister(const char *why) {
    L("%s", why);
    g_token = g_token * 1103515245u + 12345u;    // a new registration (the host drops the old one)
    g_reg = g_live = g_focused = g_screen_ok = 0;
    g_pad = (struct fb_pad_input){0};
    g_fast_video = g_extended_pad = g_smooth_video = g_deadline_video = 0; g_picture_acks = 0;
}
void phone_require(int i, int met) {
    if (i < 0 || i >= APP_NREQ) return;
    uint32_t u = met ? g_unmet & ~(1u << i) : g_unmet | 1u << i;
    if (u != g_unmet) { L("requirement %d %s", i, met ? "met" : "missing"); g_unmet = u; }
}
int phone_needs(void) { return g_needs; }
static void needs_tick(double t) {   // switch screens once the state has held for 3 s (a flaky check doesn't flap the app)
    if (!APP_NREQ || !g_unmet == !g_needs) { g_tneeds = t; return; }
    if (t - g_tneeds < 3) return;
    g_needs = !!g_unmet; g_vshown = -1;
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
int phone_pad_extended(void) { return phone_live() && g_extended_pad; }
int phone_pad_state_extended(uint16_t *held, uint16_t *pressed) {
    if (!phone_live()) {
        *held = *pressed = 0;
        g_pad.pressed = 0;
        return 0;
    }
    return fb_pad_take(&g_pad, phone_now(), held, pressed);
}
int phone_pad_state(uint8_t *held, uint8_t *pressed) {
    uint16_t all_held, all_pressed;
    int active = phone_pad_state_extended(&all_held, &all_pressed);
    *held = (uint8_t)all_held;
    *pressed = (uint8_t)all_pressed;
    return active;
}

// ---- the host link ----
static int g_sock = -1; static struct sockaddr_in g_host;
static void hdr(struct ph_hdr *h, int type, size_t len) {
    memset(h, 0, sizeof *h); h->type = type; h->ver = PH_VER; h->len = (uint16_t)len; h->token = g_token;
    strncpy(h->slug, APP_SLUG, sizeof h->slug - 1);
}
static int tx(const void *m, size_t n) {
    return sendto(g_sock, m, n, 0, (const struct sockaddr *)&g_host, sizeof g_host) != (ssize_t)n;
}
static uint32_t build_id(void) {   // FNV-1a of the default screen: the same for its variants
    static uint32_t h; if (h) return h; h = 2166136261u;
    for (size_t i = 0; i < sizeof APP_SCREEN; i++) h = (h ^ APP_SCREEN[i]) * 16777619u;
    return h ? h : 1;
}
static void send_reg(void) {
    struct ph_reg m; memset(&m, 0, sizeof m); hdr(&m.h, PH_REG, sizeof m);
    strncpy(m.name, APP_NAME, sizeof m.name - 1); m.glyph = APP_GLYPH; m.nev = APP_NEVENTS; m.card = APP_CARD; m.card_art = APP_CARD_ART; m.screen_size = g_scrsize;
    for (int i = 0; i < APP_NEVENTS; i++) m.ev[i] = APP_EVENT_HASH[i];
    m.npics = APP_NPICS; m.npages = g_needs ? 1 : APP_NPAGES; m.tabs = g_needs ? 0 : APP_TABS; m.flags = g_needs ? 0 : APP_SINGLE ? PH_REG_SINGLE : 0;
#if defined(FB_DIGAMMA_FRAME_ICON) && FB_DIGAMMA_FRAME_ICON
    if (!g_needs) m.flags |= PH_REG_DIGAMMA_ICON;
#endif
#if defined(FB_DIGAMMA_SMOOTH) && FB_DIGAMMA_SMOOTH
    if (!g_needs) m.flags |= PH_REG_DIGAMMA_SMOOTH;
#endif
#if defined(FB_DIGAMMA_DEADLINE) && FB_DIGAMMA_DEADLINE
    if (!g_needs) m.flags |= PH_REG_DIGAMMA_DEADLINE;
#endif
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
static unsigned video_datagrams, video_send_errors;
static void send_pic(int i, uint8_t gen, const uint8_t *d) {
    static struct ph_pic m;
    int burst = g_fast_video && i == 0 && gen != 0;
    for (uint32_t off = 0; off < APP_PICS[i].size; off += PH_CHUNK) {
        uint32_t n = APP_PICS[i].size - off < PH_CHUNK ? APP_PICS[i].size - off : PH_CHUNK;
        hdr(&m.h, PH_PIC, offsetof(struct ph_pic, data) + n); m.idx = (uint8_t)i; m.gen = gen; m.off = off; m.n = n; memcpy(m.data, d + off, n);
        int failed = tx(&m, offsetof(struct ph_pic, data) + n);
        if (burst && g_deadline_video) {
            video_datagrams++;
            video_send_errors += failed != 0;
        }
        if (!burst) usleep(300);
    }
}
static void send_pics(uint32_t have) {     // the pictures the host doesn't have yet (a new registration: generation 0)
    for (int i = 0; i < APP_NPICS; i++) if (!(have >> i & 1)) {
        if (g_fast_video && i == 0) {
            // The registration still needs its placeholder; keep any queued gameplay frame.
            send_pic(i, 0, APP_PICS[i].data);
            if (g_pgen[i] && (!g_smooth_video || g_pdata[i])) g_presend[i] = 2;
            continue;
        }
        g_pgen[i] = 0; g_presend[i] = 0;
        send_pic(i, 0, g_pdata[i] ? g_pdata[i] : APP_PICS[i].data);
    }
}
double phone_video_interval(void) {
    if (g_smooth_video) return FB_DIGAMMA_SMOOTH_SECONDS;
    return g_fast_video ? FB_DIGAMMA_FRAME_SECONDS : FB_DIGAMMA_FALLBACK_SECONDS;
}
int phone_video_native(void) { return g_smooth_video; }
int phone_video_deadline(void) { return g_deadline_video; }
int phone_picture(int i, const void *bc7, uint32_t size) {
    if (i < 0 || i >= APP_NPICS || (bc7 && size != APP_PICS[i].size)) return -1;
    if (!bc7 && g_smooth_video && i == 0) {
        // The host restores the home icon on page exit. Drop any unsent gameplay.
        free(g_pdata[i]); g_pdata[i] = NULL; g_presend[i] = 0;
        return 0;
    }
    if (bc7 ? (g_pdata[i] && !memcmp(g_pdata[i], bc7, size)) : !g_pdata[i]) return 0;   // already showing it
    if (bc7) { if (!g_pdata[i] && !(g_pdata[i] = malloc(size))) return -1; memcpy(g_pdata[i], bc7, size); } else { free(g_pdata[i]); g_pdata[i] = NULL; }
    g_pgen[i] = g_pgen[i] == 255 ? 1 : g_pgen[i] + 1;
    g_presend[i] = g_fast_video && i == 0 ? 2 : 3;
    return 0;
}
static void pics_tick(double t) {
    static double slow_last, fast_next, retry_at, report_at;
    if (!g_reg) return;
    if (g_deadline_video && video_datagrams && t >= report_at) {
        if (report_at) {
            L("Frame transport: %u datagrams attempted, %u send failures", video_datagrams, video_send_errors);
            video_datagrams = video_send_errors = 0;
        }
        report_at = t + 5;
    }
    if (g_fast_video && (g_picture_acks & 1u) && g_presend[0]) {
        int due = g_smooth_video ? (g_presend[0] == 2 || t >= retry_at || t < retry_at - FB_DIGAMMA_RETRY_SECONDS)
                                 : fb_frame_due(t, &fast_next, FB_DIGAMMA_FRAME_SECONDS);
        if (due) {
            g_presend[0]--;
            if (g_smooth_video) retry_at = t + FB_DIGAMMA_RETRY_SECONDS;
            send_pic(0, g_pgen[0], g_pdata[0] ? g_pdata[0] : APP_PICS[0].data);
        }
    }
    if (t - slow_last < 0.4) return;
    slow_last = t;
    for (int i = g_fast_video ? 1 : 0; i < APP_NPICS; i++) if (g_presend[i]) {
        g_presend[i]--;
        send_pic(i, g_pgen[i], g_pdata[i] ? g_pdata[i] : APP_PICS[i].data);
    }
}
static void send_values(int all) {
    for (int i = 0; i < PHONE_INTS; i++) if (all || g_idirty[i]) {
        struct ph_int m; memset(&m, 0, sizeof m); hdr(&m.h, PH_INT, sizeof m); m.i = i; m.v = g_iv[i]; tx(&m, sizeof m); g_idirty[i] = 0; }
    if (g_hotkey >= 0 && (all || g_hdirty)) {
        struct ph_int m; memset(&m, 0, sizeof m); hdr(&m.h, PH_INT, sizeof m); m.i = PH_I_CARD_HOTKEY; m.v = g_hotkey; tx(&m, sizeof m); g_hdirty = 0; }
    if (g_cshow >= 0 && (all || g_cdirty)) {
        struct ph_int m; memset(&m, 0, sizeof m); hdr(&m.h, PH_INT, sizeof m); m.i = PH_I_CARD_SHOW; m.v = g_cshow; tx(&m, sizeof m); g_cdirty = 0; }
    for (int i = 0; i < PHONE_TEXTS; i++) if (all || g_tdirty[i]) {
        struct ph_text m; memset(&m, 0, sizeof m); hdr(&m.h, PH_TEXT, sizeof m); m.i = i; memcpy(m.s, g_tv[i], PH_TEXTLEN); tx(&m, sizeof m); g_tdirty[i] = 0; }
}
static double g_acked;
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
        if (m.h.type == PH_ACK && n >= (ssize_t)sizeof m.a) {
            if (!g_reg) { L("registered with the host: app id %x", m.a.app_id); send_values(1); }
            g_reg = 1; g_acked = phone_now();
            if (m.a.live != g_live) L("%s", m.a.live ? "live: on the phone" : "not live (no phone yet)");
            g_live = m.a.live; g_focused = m.a.focused;
            g_fast_video = !!(m.a.open & PH_CAP_DIGAMMA_VIDEO) && !strcmp(APP_SLUG, "digamma");
            g_extended_pad = !!(m.a.open & PH_CAP_DIGAMMA_PAD) && !strcmp(APP_SLUG, "digamma");
            int smooth = g_fast_video && !!(m.a.open & PH_CAP_DIGAMMA_SMOOTH);
            if (smooth && !g_smooth_video) L("FruitBasket negotiated native frame timing for Digamma");
            g_smooth_video = smooth;
            int deadline = smooth && !!(m.a.open & PH_CAP_DIGAMMA_DEADLINE);
            if (deadline && !g_deadline_video) L("FruitBasket negotiated frame deadlines and socket wakeups");
            g_deadline_video = deadline;
            g_picture_acks = m.a.pics;
            if (!m.a.have_screen) send_screen();
            else if (!g_screen_ok) { g_screen_ok = 1; L("screen delivered"); }
            if (m.a.have_screen && m.a.pics != (uint32_t)((1ull << APP_NPICS) - 1)) send_pics(m.a.pics);
        } else if (m.h.type == PH_PAD && n == (ssize_t)sizeof m.p && m.p.active <= 1) {
            uint16_t held = m.p.held;
            if (g_extended_pad) held |= (uint16_t)m.p.held_hi << 8;
            fb_pad_receive(&g_pad, m.p.sequence, m.p.active, held, phone_now());
        } else if (m.h.type == PH_EVENT && n >= (ssize_t)sizeof m.e) {
            if (m.e.ev < APP_NEVENTS) { L("event %s", APP_EVENTS[m.e.ev]); links(m.e.ev); app_event(m.e.ev); g_evs++; }
            else if (PHONE_EV_IS_LEFT(m.e.ev) && (m.e.ev & 0x7f) < APP_NEVENTS) { L("event %s (left)", APP_EVENTS[m.e.ev & 0x7f]); app_event(m.e.ev); g_evs++; }
            else if (m.e.ev >= 0xE0) {
                if (m.e.ev < PH_EV_PAGE + PH_MAXPAGES)
                    g_pad.active = g_pad.held = g_pad.pressed = 0;
                app_event(m.e.ev);
                g_evs++;
            }   // the host's: PHONE_EV_PAGE(n), PHONE_EV_CARD_*
        } else if (m.h.type == PH_RESET) {
            if (g_reg) L("host asked to register again");
            g_reg = g_live = g_focused = g_screen_ok = 0;
            g_pad = (struct fb_pad_input){0};
            g_fast_video = g_extended_pad = g_smooth_video = g_deadline_video = 0; g_picture_acks = 0;
        }
    }
}

#if defined(FB_CLIENT_FAST_TICK) && FB_CLIENT_FAST_TICK
#define APP_TICK_US 16000
#define APP_TICK_SECONDS 0.014
#else
#define APP_TICK_US 100000
#define APP_TICK_SECONDS 0.09
#endif

static double client_frame_deadline(void) {
#if defined(FB_DIGAMMA_DEADLINE) && FB_DIGAMMA_DEADLINE
    extern double app_native_deadline(void);
    if (g_deadline_video && phone_live()) return app_native_deadline();
#endif
    return 0;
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
    app_init();
    double treg = 0, tping = 0, towner = 0, tvals = 0, ttick = 0, tvideo = 0;
    for (;;) {
        // Wake for inputs or the next scheduled app tick.
        double now = phone_now(), deadline = client_frame_deadline();
        int wait = g_smooth_video && phone_live() && fb_pad_fresh(&g_pad, now) ? FB_DIGAMMA_POLL_US : APP_TICK_US;
        if (g_deadline_video) {
            wait = fb_wait_us(ttick + APP_TICK_SECONDS - now, APP_TICK_US);
            if (deadline && fb_pad_fresh(&g_pad, now)) wait = fb_wait_us(deadline - now, wait);
        }
        { fd_set rs; FD_ZERO(&rs); FD_SET(g_sock, &rs); struct timeval w = {0, wait}; select(g_sock + 1, &rs, NULL, NULL, &w); }
        rx();
        double t = phone_now();
        if (t >= ttick && t - ttick < APP_TICK_SECONDS) {
            int video_due = g_smooth_video && phone_live() && fb_pad_fresh(&g_pad, phone_now()) &&
                            (g_deadline_video ? (deadline && t + .000001 >= deadline) :
                                                t - tvideo >= FB_DIGAMMA_POLL_US / 1000000.0 - .0005);
            if (g_evs || video_due) {
                tvideo = t; g_evs = 0; app_tick(t);
                if (video_due) pics_tick(t);
                if (g_reg) send_values(0);
            }
            continue;
        }
        ttick = tvideo = t; g_evs = 0;
        if (phone_trigger("stop")) break;
        if (t - towner > 1) { towner = t; FILE *o = fopen(DIR "/owner", "r"); char b[32] = {0}; if (o) { fread(b, 1, sizeof b - 1, o); fclose(o); }
            if (b[0] && strcmp(b, tok)) { L("---- superseded by a newer run (%s), exiting", b); if (g_f) fclose(g_f); return 0; } }
        if (g_reg && t - g_acked > PH_TIMEOUT) {
            L("host silent: registering again"); g_reg = g_live = g_focused = g_screen_ok = 0;
            g_pad = (struct fb_pad_input){0};
            g_fast_video = g_extended_pad = g_smooth_video = g_deadline_video = 0; g_picture_acks = 0;
        }
        if (!g_reg) { if (t - treg > 1) { treg = t; send_reg(); } }
        else {
            if (t - tping > 1) { tping = t; struct ph_hdr p; hdr(&p, PH_PING, sizeof p); tx(&p, sizeof p); }
            if (t - tvals > 5) { tvals = t; send_values(1); } else send_values(0);   // all again now and then (UDP)
        }
        app_tick(t); needs_tick(t); screen_tick(t); pics_tick(t);
    }
    struct ph_hdr b; hdr(&b, PH_BYE, sizeof b); tx(&b, sizeof b);
    L("---- %s stop", APP_NAME); if (g_f) fclose(g_f);
    return 0;
}
