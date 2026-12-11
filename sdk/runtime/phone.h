// phone.h - FruitBasket (GTA VI phone apps): the API for an app's C code (app.c).
//
// An app is its own payload: app.c + the client (client.c), which registers the app with the phone host (phoned, the
// resident payload that hooks the game) over UDP on 127.0.0.1 (proto.h). The host puts the app on the phone's home grid
// at the next phone open, shows its screen while its entry is opened and forwards its button events here. Start and stop
// apps at any time (several at once); a stopped app leaves the grid at the next phone open.
//
// Values the screen can show (bind them in layout.py with ui.INT(i) / ui.TEXT(i)):
//   ints  0..2  (int32)                       e.g. a progress value, a 0/1 flag for an icon's alpha or visibility
//   texts 0..3  (UTF-8, up to 511 bytes)       e.g. labels, or a list ("~n~" between lines); longer text is cut at a
//                                             character boundary
// Set them any time (also before the host is running): the client keeps the latest values and sends them.
// (The models are shared by all apps: the host shows the values of the app whose grid entry has focus.)
#pragma once
#include <stdint.h>

// ---- implemented by the app ----
void app_init(void);             // once, when the payload starts (the host or the game may not be running yet)
void app_tick(double now);       // ~10 times a second
void app_event(int ev);          // a button posted one of the app's events (EV_* in app_gen.h, from layout.py), or with
                                 // App(card_controls=True) one of the card's buttons: PHONE_EV_CARD_PREV / _PLAYPAUSE / _NEXT
enum { PHONE_EV_CARD_PREV = 0xF0, PHONE_EV_CARD_PLAYPAUSE, PHONE_EV_CARD_NEXT };   // (= PH_EV_CARD + 0..2)
#define PHONE_EV_PAGE(n) (0xE0 + (n))
#define PHONE_EV_LEFT 0x80             // ev = PHONE_EV_LEFT | i: Left on an adjustable row (ui.adjustable) of event i;
#define PHONE_EV_IS_LEFT(ev) ((ev) >= 0x80 && (ev) < 0xE0)   // Right / Cross give plain i   // event: page n (0 = the first screen) was put on screen (e.g. fill its list)

// ---- provided by the client ----
#define PHONE_INTS  4
#define PHONE_TEXTS 6
void phone_int(int i, int32_t v);          // set int i (0..3; 3 = ui.NAV2)
void phone_text(int i, const char *utf8);  // set text i (0..5), up to 511 bytes ("~n~" = line break)
int phone_open_url(const char *url);      // the PS5's web browser on url (the game keeps running behind it); 0: ok
int phone_picture(int i, const void *bc7, uint32_t size);   // replace picture i (a layout.py slot: PIC_<NAME>) with these
                                           // pixels (BC7, its exact size); NULL = back to the built-in image. -1: bad size
double phone_video_interval(void);        // Digamma's paced frame interval for the current host
int phone_video_native(void);            // submit each newly emulated frame with a smooth-video host
int phone_video_deadline(void);          // the host accepts deadline-driven Digamma video
void phone_card_hotkey(int on);            // card app: 1 = Triangle on the home screen opens it (prompt: its name)
void phone_card_show(int on);              // card app: 0 = its card is hidden from the home screen (default 1)
int phone_live(void);                      // 1 while the host has the app and the game's phone is ready for it
int phone_focused(void);                   // 1 while the app's grid entry has focus on the home screen
int phone_pad_state(uint8_t *held, uint8_t *pressed);  // Digamma controls while playing. 1 if fresh; pressed is consumed.
int phone_pad_state_extended(uint16_t *held, uint16_t *pressed);
int phone_pad_extended(void);  // the registered host sends the additional Digamma buttons
double phone_now(void);                    // seconds (wall clock, sub-second resolution)
void phone_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // -> <dir>/<slug>.log
const char *phone_dir(void);               // /data/fruitbasket/apps/<slug>: the app's files, log + triggers
void phone_require(int i, int met);        // requirement i of App(requires=...) is there (1) or missing (0): while one
                                           // is missing (for 3 s) the app shows its "Needs" screen; unreported = met
int phone_needs(void);                     // 1 while the Needs screen is up
void phone_variant(int v);                 // with @app.variant: 1 = register the variant screens (e.g. a dark theme),
                                           // 0 = the app's own; applied once the app has been left (2 s without focus)
int phone_trigger(const char *name);       // <dir>/<name> exists: delete it and return 1 (handy for tests)
// triggers the client handles: <dir>/stop (leave the phone and exit)
