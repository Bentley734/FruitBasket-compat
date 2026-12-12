// phone.h - FruitBasket (GTA VI phone apps): the API for an app's C code (app.c).
//
// An app is its own payload: app.c + the client (client.c), which registers the app with the phone host (phoned, the
// resident payload that hooks the game) over UDP on 127.0.0.1 (proto.h). The host puts the app on the phone's home grid
// at the next phone open, shows its screen while its entry is opened and forwards its button events here. Start and stop
// apps at any time (several at once); a stopped app leaves the grid at the next phone open.
//
// Values the screen can show (bind them in layout.py with ui.INT(i) / ui.TEXT(i)):
//   ints  0..2, 4..6  (int32)                 e.g. a progress value, a 0/1 flag for an icon's alpha or visibility
//   texts 0..9  (UTF-8, up to 511 bytes)       e.g. labels, or a list ("~n~" between lines); longer text is cut at a
//                                             character boundary (text 3: the card's, short)
//   ints 4..6 and texts 6..9 need FruitBasket 0.2 (the build adds that requirement when the layout binds them)
// Set them any time (also before the host is running): the client keeps the latest values and sends them.
// (The models are shared by all apps: the host shows the values of the app whose grid entry has focus.)
#pragma once
#include <stdint.h>

// ---- implemented by the app ----
void app_init(void);             // once, when the payload starts (the host or the game may not be running yet)
void app_tick(double now);       // ~10 times a second (PHONE_TICK_S, client.c)
void app_event(int ev);          // a button posted one of the app's events (EV_* in app_gen.h, from layout.py), or with
                                 // App(card_controls=True) one of the card's buttons: PHONE_EV_CARD_PREV / _PLAYPAUSE / _NEXT
enum { PHONE_EV_CARD_PREV = 0xF0, PHONE_EV_CARD_PLAYPAUSE, PHONE_EV_CARD_NEXT };   // (= PH_EV_CARD + 0..2)
#define PHONE_EV_GAME 0xF8             // event: the game's process changed (closed, or a new one: phone_game_pid()) - drop
                                       // whatever you kept of the old one (addresses, page tables, your hooks' state)
#define PHONE_EV_PAGE(n) (0xE0 + (n))
#define PHONE_EV_LEFT 0x80             // ev = PHONE_EV_LEFT | i: Left on an adjustable row (ui.adjustable) of event i;
#define PHONE_EV_IS_LEFT(ev) ((ev) >= 0x80 && (ev) < 0xE0)   // Right / Cross give plain i   // event: page n (0 = the first screen) was put on screen (e.g. fill its list)

// ---- provided by the client ----
#define PHONE_INTS  7
#define PHONE_TEXTS 10
void phone_int(int i, int32_t v);          // set int i (0..6; 3 = ui.NAV2)
void phone_text(int i, const char *utf8);  // set text i (0..9), up to 511 bytes ("~n~" = line break)
void phone_page(int n);                    // single-screen apps: show page n (its index: page 0, then the others in
                                           // number order, as PHONE_EV_PAGE counts) while the app is on screen; the
                                           // app gets PHONE_EV_PAGE(n) as for any page change. FruitBasket 0.2 (older: ignored)
uint32_t phone_host_caps(void);            // the host's PH_CAP_* (proto.h): PH_CAP_EXT = FruitBasket 0.2's limits; 0 = older
int phone_open_url(const char *url);      // the PS5's web browser on url (the game keeps running behind it); 0: ok
int phone_picture(int i, const void *bc7, uint32_t size);   // replace picture i (a layout.py slot: PIC_<NAME>) with these
                                           // pixels (BC7, its exact size); NULL = back to the built-in image. -1: bad size
int phone_live_picture_supported(void);    // host accepted this app's PHONE_LIVE_PAGE registration
int phone_live_picture_visible(void);      // its live picture page is in the foreground
int phone_pad_state(uint16_t *held, uint16_t *pressed); // fresh foreground DualSense sample, 0 when unavailable
enum phone_pad_button {
    PHONE_PAD_L3 = 0x0002, PHONE_PAD_R3 = 0x0004, PHONE_PAD_OPTIONS = 0x0008,
    PHONE_PAD_UP = 0x0010, PHONE_PAD_RIGHT = 0x0020, PHONE_PAD_DOWN = 0x0040, PHONE_PAD_LEFT = 0x0080,
    PHONE_PAD_L2 = 0x0100, PHONE_PAD_R2 = 0x0200, PHONE_PAD_L1 = 0x0400, PHONE_PAD_R1 = 0x0800,
    PHONE_PAD_TRIANGLE = 0x1000, PHONE_PAD_CIRCLE = 0x2000, PHONE_PAD_CROSS = 0x4000, PHONE_PAD_SQUARE = 0x8000,
};
// Source compatibility for apps built against the earlier FruitBasket Compat SDK.
#if (defined(FB_DIGAMMA_DEADLINE) && FB_DIGAMMA_DEADLINE) || (defined(FB_PLEXVIDEO_30FPS) && FB_PLEXVIDEO_30FPS)
int phone_video_supported(void);
int phone_video_visible(void);
double phone_video_interval(void);
#endif
#if defined(FB_DIGAMMA_DEADLINE) && FB_DIGAMMA_DEADLINE
int phone_video_native(void);
int phone_video_deadline(void);
int phone_digamma_skin_ready(void);
int phone_pad_extended(void);
int phone_pad_state_extended(uint16_t *held, uint16_t *pressed); // legacy Digamma button order
#endif
void phone_card_hotkey(int on);            // card app: 1 = Triangle on the home screen opens it (prompt: its name)
void phone_card_show(int on);              // card app: 0 = its card is hidden from the home screen (default 1)
int phone_live(void);                      // 1 while the host has the app and the game's phone is ready for it
int phone_focused(void);                   // 1 while the app's grid entry has focus on the home screen
double phone_now(void);                    // seconds (wall clock, sub-second resolution)
int phone_repeat(void);                    // in app_event(): how many times the same event (and direction) came just
                                           // before this one, each within PHONE_REPEAT_S (0.35 s): 0 = a fresh press,
                                           // rising while the button is held or tapped fast. Fine steps at 0, coarse later
void phone_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // -> <dir>/<slug>.log
const char *phone_dir(void);               // /data/fruitbasket/apps/<slug>: the app's files, log + triggers
void phone_require(int i, int met);        // requirement i of App(requires=...) is there (1) or missing (0): while one
                                           // is missing (for 3 s) the app shows its "Needs" screen; unreported = met
int phone_needs(void);                     // 1 while the Needs screen is up
void phone_variant(int v);                 // with @app.variant: 1 = register the variant screens (e.g. a dark theme),
                                           // 0 = the app's own; applied once the app has been left (2 s without focus)
uint64_t phone_code_alloc(const char *tag, uint32_t len, uint64_t near);   // executable space in the game for the app's
                                           // own hooks (fbcode.h: rules, PH_CODE_* in phone_code_status()); 0: none. FruitBasket 0.2
uint64_t phone_data_alloc(const char *tag, uint32_t len);   // writable game memory for the app's caves' data (fbcode.h); 0: none
int phone_code_write(const char *tag, uint32_t off, const void *bytes, uint32_t n, const void *old);   // your code into
                                           // your block (phoned writes it: fbcode.h fb_code_write); PH_CODE_OK or PH_CODE_*
int phone_rodata_write(const char *tag, uint64_t addr, const void *bytes, const void *old, uint32_t n);   // 1..64 bytes
                                           // of the game's read-only data (a vtable entry), by phoned, if they're old now
                                           // (fbcode.h fb_rodata_write); PH_CODE_OK or PH_CODE_*
int phone_code_status(void);               // the last phone_code_alloc's / _write's / phone_data_alloc's PH_CODE_* (proto.h)
int phone_game_pid(void);                  // the game's process id (0: none; from the host, ~1 s), PHONE_EV_GAME when it changes
int phone_trigger(const char *name);       // <dir>/<name> exists: delete it and return 1 (handy for tests)
// triggers the client handles: <dir>/stop (leave the phone and exit)
