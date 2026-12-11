// proto.h - phone host (phoned) <-> app payload messages: UDP on 127.0.0.1, little endian, one message per datagram.
// An app registers (REG + its screen file in SCR chunks), then sends values (INT, TEXT) and a PING every second; the
// host answers every REG/PING with an ACK and sends EVENTs. An app the host has not heard from for PH_TIMEOUT seconds
// (or that sent BYE) is removed. A RESET asks the app to register again (e.g. the host restarted).
#pragma once
#include <stdint.h>

#define FB_VERSION  "0.1"
#ifndef FB_ROOT
#define FB_ROOT     "/data/fruitbasket"
#endif
// FB_ROOT on the console: phoned/ (the host's log + triggers), apps/<slug>/
#define FB_APPS     FB_ROOT "/apps"
#define PH_PORT     9120
#define PH_VER      3
#define PH_TIMEOUT  4.0
#define PH_MAXAPPS  8
#define PH_MAXEV    32
#define PH_CHUNK    4096
#define PH_INTS     4          // per app: 0..2 in its models (with the grid focus flag), 3 in PhoneNav (ui.NAV2)
#define PH_TEXTS    6          // per app: 0..2 in the app models (the host's has one more: the focused app's name),
                                // 3 in the card UI model's spare subheader (host slot 7; the card uses 4..6), 4..5 in PhoneNav (8, 9)
#define PH_TEXTLEN  0x200      // with the NUL; a text of 0x80 bytes or more goes to the game alone (host: TXT)
#define PH_MAXPICS  24         // pictures per app (picture.py): BC7 pixels the host paints into borrowed game textures
#define PH_PICMAX   (256 * 1024)
#define PH_I_CARD_HOTKEY 0x40  // INT message index: v = 1: Triangle on the home screen opens this (the card) app
#define PH_I_CARD_SHOW   0x41  // INT message index: v = 0: the app's home screen card (App(card=True)) is hidden
#define PH_EV_LEFT  0x80       // | i: app event i from Left (ui.adjustable rows; Right / Cross send i); app events < 0x60
#define PH_EV_PAGE  0xE0       // + n: page n of the app was put on screen (host -> app event)
#define PH_EV_CARD  0xF0       // the card's transport buttons: + 0 prev, 1 play/pause, 2 next (events of the card app)
#define PH_MAXPAGES 8          // screens per app (pages: tabs, About); the screen file is their concatenation

enum { PH_REG = 1, PH_SCR, PH_INT, PH_TEXT, PH_PING, PH_BYE, PH_PIC,   // app -> host
       PH_ACK = 16, PH_EVENT, PH_RESET, PH_PAD };                 // host -> app

struct ph_hdr { uint8_t type, ver; uint16_t len; uint32_t token; char slug[24]; };   // token: this run of the app
struct ph_reg { struct ph_hdr h; char name[48]; uint8_t glyph, nev, card, card_art; uint32_t screen_size; uint32_t ev[PH_MAXEV];
                uint8_t npics, pad[3]; uint32_t build; uint64_t pic_key[PH_MAXPICS]; uint32_t pic_size[PH_MAXPICS]; uint16_t pic_w[PH_MAXPICS], pic_h[PH_MAXPICS]; uint8_t pic_fmt[PH_MAXPICS];
                uint8_t npages, tabs, flags, pad2; uint32_t page_size[PH_MAXPAGES]; };   // tabs: L1 / R1 cycle pages 0..tabs-1 (App tab_hotkey; 0: none)
// build: a hash of the app's default screen (its variants share it; 0 = not tracked). The game keeps the first
// screen of a name it showed for the session: a different build of it later made the game exit (0x8b)
#define PH_REG_SINGLE 1        // flags: one screen; its pages are panels shown by the host's page value (int 8, PhoneNav)
#define PH_REG_DIGAMMA_ICON 2 // flags: Digamma's generation-zero image is also its home-screen icon
#define PH_REG_DIGAMMA_SMOOTH 4 // flags: Digamma drives updates from the emulator's frame clock
#define PH_REG_DIGAMMA_DEADLINE 8 // flags: Digamma uses its native-frame deadline on a matching host
// pictures: key = the texture's 64-bit key, w x h, fmt (0x62 BC7) and size of the encoded pixels; sent in PIC chunks
// card: 1 = the app wants the home-screen card (it shows its text 0, text 1, int 0 of int 1), | 2 = with transport buttons
// (play/pause shows bit 0 of int 2 as playing; they arrive as events PH_EV_CARD + 0 prev, 1 play/pause, 2 next);
// card_art: GLYPHS index + 1 (0 = glyph)
struct ph_scr { struct ph_hdr h; uint32_t off, n; uint8_t data[PH_CHUNK]; };
struct ph_int { struct ph_hdr h; uint8_t i, pad[3]; int32_t v; };
struct ph_text { struct ph_hdr h; uint8_t i, pad[3]; char s[PH_TEXTLEN]; };
struct ph_pic { struct ph_hdr h; uint8_t idx, gen, pad[2]; uint32_t off, n; uint8_t data[PH_CHUNK]; };   // gen: 0 = the registered image, 1.. = phone_picture()'s
#define PH_CAP_DIGAMMA_VIDEO 0x80   // optional bit in ph_ack.open for the admitted Digamma frame slot
#define PH_CAP_DIGAMMA_PAD 0x40     // held_hi is populated on the admitted Digamma slot
#define PH_CAP_DIGAMMA_SMOOTH 0x20  // the host services Digamma video between normal host ticks
#define PH_CAP_DIGAMMA_DEADLINE 0x10 // the host wakes for incoming frames and has a higher video ceiling
struct ph_ack { struct ph_hdr h; uint32_t app_id; uint8_t have_screen, live, focused, open; uint32_t pics; };   // pics: bit i = picture i arrived
struct ph_event { struct ph_hdr h; uint8_t ev, pad[3]; };
// Optional gameplay controls. Buttons use Digamma's Game Boy bit order.
struct ph_pad { struct ph_hdr h; uint32_t sequence; uint8_t active, held, held_hi, pad; };
