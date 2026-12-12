# Writing an app

An app is a folder with three files:

- `Makefile`: two lines
- `layout.py`: the screens, in Python, run at build time
- `app.c`: the logic, in C, running on the console

Start from `apps/hello`:

```sh
cp -r apps/hello apps/myapp
cd apps/myapp
# Makefile:  APP := myapp
# layout.py: App(name='My App', slug='myapp', glyph='audio_play')
make && make send PS5=192.168.1.x    # run it once
make release                         # build/install-myapp.elf: installs it, phoned starts it at every boot
```

The host (`phoned`) must already be running. Apps never need a game restart.

An installed app lives in `/data/fruitbasket/apps/<slug>/`: `app.elf`, `app.json` (name, slug, version, requires),
optional `icon.bc7`, its log and its own files. `phoned` starts every installed app when it starts and restarts an app that dies (up to
3 times). An app that stops itself (`stop` trigger) stays stopped. A file named `disabled` in the folder skips it.

## layout.py

```python
from phonekit import App
from phonekit.ui import *

app = App(name='Hello World', slug='hello', glyph='APP_ICON_AI_ASSISTANT_SMALL')

@app.screen
def screen():
    return stack('STACK_Hello', [
        label('TXT_Hello', 'Hello, world!', 'WIDGET_HEADER_TEXT', LP(ha='HALIGN_CENTER'), size=72),
        label('TXT_Uptime', ' ', binding=bind_text(TEXT(0))),
        meter('METER_Taps', 640, 16, binding=bind_meter(INT(0), INT(1))),
        stack('STACK_Buttons', [button('HELLO_TAP', 'Tap me', 320, 120), button('HELLO_RESET', 'Reset', 220, 120)],
              horizontal=True, behaviors=[row_nav()]),
    ])

if __name__ == '__main__':
    app.main()
```

### App(...)

| argument | meaning |
| --- | --- |
| `name` | Header text and grid label. Up to 47 bytes. |
| `slug` | Id, `[a-z0-9_]`, up to 23 chars. Also the app's folder on the console: `/data/fruitbasket/apps/<slug>/`. A second payload with the same slug replaces the first. |
| `glyph` | Icon: a name from `phonekit.framework.GLYPHS`. |
| `icon` | An image file to use as the icon instead. Falls back to `glyph` if the file is missing. |
| `card`, `card_art`, `card_controls` | Put the app on the home-screen card, with optional art and prev / play-pause / next buttons. |
| `header_color`, `background`, `header_bg`, `header_text_color` | Game color names. `background` and `header_bg` can be functions of the page number. |
| `title`, `header_style`, `header_items` | Header text, text style, and extra elements over the header. |
| `about` | A dict (`by`, `links`, `note`): adds an About page as page 7. |
| `version` | Version string, default `'0.1'`. In `app.json` and the log. |
| `credits` | lines shown small and centred at the end of every page, e.g. `['Created by @me on X']`; `credits_color` sets their color |
| `requires` | `[(what, where)]`: things the app needs, e.g. `[('MVFG', 'github.com/Swordpdf/ps5-mvfg')]`. While `app.c` reports one missing, the app shows a "Needs" screen listing them. |

### Elements

Sizes are layout units. The screen is about 864 × 1536.

| function | what |
| --- | --- |
| `label(name, raw, style, lp, color=, size=, binding=, halign=)` | text |
| `image(name, texture, lp, color=, flip=, binding=)` | a game texture, or one of your pictures |
| `rect(name, color=, radius=, lp=)` | a filled rectangle |
| `panel(name, children, lp)` | children stacked on top of each other |
| `stack(name, children, lp, horizontal=, padding=, behaviors=)` | children in a column or row |
| `meter(name, w, h, color=, track=)` | a progress bar |
| `button(EVENT, text, w, h, bg=, fg=, size=)` | Cross sends `EV_<EVENT>` to `app_event` |
| `switch(name, on)` | an on/off pill |
| `LP(w, h, ha=, va=, m=(l, t, r, b))`, `CENTER(w, h)`, `FILL()` | layout parameters |

Behaviors: `row_nav(restore=)` moves Left / Right through a row. `nav(None)` makes a column the D-pad steps through.
`adjustable(ev)` sends Left / Right as events. `marquee()` scrolls long text.

Each element needs a name, unique among its siblings. Focusable elements need names that are unique on the page; the
build stops otherwise.

Long text: `label(..., wrap=True)` word-wraps at the label's width, `ellipsis=True` ends a too-long line in "…", `fit=True` shrinks the text until it fits. A left-, right- or centre-aligned label with any of these is stretched to its parent's width and aligns its text instead.

### FruitBasket's look

`phonekit.look` gives any app FruitBasket's look: a nav bar with the page title (and About), grouped table cells, and
a tab bar with drawn icons. `apps/hello` (one page) and `apps/mvfg` (tabs) use it.

```python
from phonekit import App, look
app = App(..., **look.app_args(tabs=len(TABS)))
look.use(app, {0: 'Home', 1: 'Settings'}, [('Home', 'home'), ('Settings', 'sliders')])
look.group('Main', [look.cell('ROW_A', 'Name', value_binding=bind_text(TEXT(0)), ev='MY_EV'), ...])
```

Icons: `home`, `apps`, `sparkle`, `sliders`, `patch`, `expand`, `info`, `back`.

`look.made_with()` is an underlined "Made with FruitBasket SDK" link for the bottom of the main page. Cross opens
the SDK's GitHub page in the browser.

### Live values

Each app has 6 ints (0–2, 4–6) and 10 texts (0–9). Bind them in the layout with `INT(i)` and `TEXT(i)`. Set them from C.
Ints 4–6 and texts 6–9 need FruitBasket 0.2.0 (see Limits). Text 3 is
the card model's and the game cuts it short (a 90-byte text showed as "INCLUDE…"): put long texts in 0–2, 4 or 5; ints are shared by every binding on the screen (32 at most each).

| binding | effect |
| --- | --- |
| `bind_text(TEXT(i))` | a label shows text i |
| `bind('RawText', INT(i), time=True)` | a label shows int i (milliseconds) as m:ss |
| `bind_meter(INT(a), INT(b))` | a meter shows a of b |
| `bind_alpha(INT(i), {0: 0, 1: 100}, default=0)` | opacity by value: show/hide, or swap two icons |
| `bind_if('Visible', INT(i), 1, op='NOT_EQUAL')` | any bool property from a comparison |

Widgets for values (one app event each: D-pad Left posts it with `PHONE_EV_LEFT`, Right and Cross without):

| Widget | |
|---|---|
| `stepper('Name', 'EV', 'Title', binding=bind_text(TEXT(i)))` | title, then round − / + keys around the value; `minus='\u2039', plus='\u203a'` for a list of choices; no title: just the keys and the value |
| `slider('Name', 'EV', 'Title', INT(a), INT(b), binding=..., hint='...')` | title and value, then − key, a track (a of b), + key, then the hint |

The keys light up while the row has focus. In `app_event()`, `phone_repeat()` counts how many times the same event and
direction arrived just before, each within 0.35 s (`PHONE_REPEAT_S`). It is 0 on a fresh press and rises while the
button is held or tapped quickly. Use it for fine steps on a tap and coarse steps while held:
`step = r < 3 ? 1 : r < 10 ? 10 : 25` (FruityMusic's delay).

Rich labels (`rich=True`) take the game's codes: `~n~` new line, `~COLOR_PHONE_OS_BLUE~...~s~` a color.

A text holds up to 511 bytes, and `~n~` breaks the line, so a list is one multi-line label over a column of focusable
rows. A line of text is 51 units tall at 38 pt. Make each row a whole number of lines tall, or the text drifts off
the rows. See FruityMusic's `phone/layout.py` ([FruityMusic](https://github.com/hadobedo/FruityMusic)).

### Pages

Page 0 is `@app.screen`. Add up to 15 more with `@app.page(n)` (more than 7: FruitBasket 0.2.0). All pages are built into one screen and switched by a
value write (no load, no flash). `page_link(n)` opens page n, `parents={page: parent}` sets where Circle goes,
`tab_hotkey=<tabs>` makes L1 / R1 switch tabs. `phone_page(n)` in `app.c` shows page n (its index, as `PHONE_EV_PAGE`
counts) while the app is on screen, e.g. a details page for the row just pressed. A screen may bind any one value at
most 32 times; the build checks, and moves the page value's bindings past 32 to its copy (`ui.PAGE2()`).
See [Pages, tabs and selection](pages.md). `apps/fruitbasket` has a full example: a tab bar, grouped cells, paged
lists filled by `app.c`, a details page.

### Pictures

`tex = app.picture('file.png', 128)` returns a texture name for `image()`. The phone draws only game textures, so the
host paints your image over a borrowed one while the app runs (`phonekit.picture.POOL`). Up to 24 per app. Keep image
files out of the repo unless you own them.

Apps running together can't hold the same texture: the host refuses it to the app that registers second, which then
shows the other app's images. Every app picks from the same pool in the same order, so give an app with its own
pictures a reserved set (`picture.RESERVED`). Images every app draws the same (link logos, look's back chevron) use
`picture.SHARED`. Build every app against the same SDK: an older copy's logo pixels differ, and only one app paints a
shared texture.

### Foreground pictures and controller input

A single-screen app can set `APP_CFLAGS := -DPHONE_LIVE_PAGE=1` in its Makefile before including `sdk/app.mk`.
This reserves picture slot zero as a 256 × 256 BC7 mode-6 image for that page. Register the image normally
with `app.picture()` and use `phone_picture(0, pixels, size)` to submit the latest frame. The host updates the
image only on the selected foreground page and keeps the registered image for when the page is closed. Apps
that share ordinary static pictures keep the usual picture behavior.

Check `phone_live_picture_supported()` after registration and `phone_live_picture_visible()` before producing
frames. The opt-in is backward compatible on the wire. Older hosts still register the app and report the live
picture capability as unavailable.

While that page is visible, `phone_pad_state(&held, &pressed)` returns a fresh DualSense snapshot. `held` has
the current `PHONE_PAD_*` mask. `pressed` includes new presses since the last read. Both are zero when input
is unavailable. Only the foreground app receives controller samples. The first release after opening the page
clears its opening press, and the phone's navigation events remain available.

### Events

`button('HELLO_TAP', ...)` gives `EV_HELLO_TAP` in `build/app_gen.h`. Event names are global in the game, so prefix
them with your app's name. Up to 32 per app.

## app.c

```c
#include "phone.h"
#include "app_gen.h"

void app_init(void) { phone_text(1, "Tapped 0 times"); }
void app_tick(double now) { }
void app_event(int ev) { if (ev == EV_HELLO_TAP) { } }
```

`app_init` runs once at start, `app_tick` about 10 times a second, `app_event` on each button press. Values go out
once a tick; `CFLAGS += -DPHONE_TICK_S=0.04` in the Makefile (after the include) ticks faster.

| call | what |
| --- | --- |
| `phone_int(i, v)`, `phone_text(i, s)` | set a live value, any time |
| `phone_live()` | 1 while the app is on the phone |
| `phone_focused()` | 1 while its grid icon has focus |
| `phone_card_hotkey(on)` | Triangle on the home screen opens the card app |
| `phone_card_show(on)` | show (1, default) or hide (0) the card app's card on the home screen |
| `phone_code_alloc(tag, len, near)` | executable space in the game for the app's own hooks: an address, or 0 (`phone_code_status()`). Same tag, same block for the game's run. Rules: `fbcode.h`. 0.2 hosts |
| `phone_data_alloc(tag, len)` | writable game memory for those hooks' data (zeroed, 16-aligned), same tag same block: never fixed `.bss` places (other mods keep their state there). 0.2 hosts |
| `phone_code_write(tag, off, bytes, n, old)` | phoned writes your code into your block (never write game code yourself: a page-table root from an earlier game process writes nowhere). Each byte replaced must be ud2 filler, phoned's last write there or the same byte; `old` (or NULL): the bytes you wrote before, after phoned restarted. `PH_CODE_OK` or `PH_CODE_*`. 0.2 hosts |
| `phone_rodata_write(tag, addr, bytes, old, n)` | phoned changes 1..64 bytes of the game's read-only data (a vtable entry, a table) if they're `old` now: no page-table code in apps. Not code, not writable data. One tag owns a range for the game's run; writing the original back ends it. `PH_CODE_RANGE`: not read-only data. 0.2 hosts |
| `phone_game_pid()` | the game's process id (0: none). `PHONE_EV_GAME` comes when it changes: drop what you kept of the old game. 0.2 hosts |
| `phone_log(fmt, ...)` | write to `/data/fruitbasket/apps/<slug>/<slug>.log` |
| `phone_trigger(name)` | 1 once if the file `<dir>/<name>` exists, which is then deleted |
| `phone_require(i, met)` | requirement `i` of `requires` is there or not. Missing for 3 s: the Needs screen replaces the app's screens. Never reported: met |
| `phone_variant(v)` | with `@app.variant` in layout.py: 1 registers the variant screens (e.g. a light theme), 0 the defaults. Applied once the app has been left for 2 s |
| `phone_needs()` | 1 while the Needs screen is up |

Extra events: `PHONE_EV_PAGE(n)` when page n comes on screen, `PHONE_EV_CARD_PREV` / `_PLAYPAUSE` / `_NEXT` from the
card, `PHONE_EV_GAME` when the game process changes, and `ev | PHONE_EV_LEFT` for Left on an adjustable row.

The rest is plain C on the PS5 payload SDK: sockets, files and threads all work.

## Debugging

- Preview a screen on your PC: `python3 sdk/tools/render.py apps/<app>` (add `--debug` to outline every element;
  `--int PhoneNav._widgetHeaderText=0` shows page 0 only, `--int <path>=N` applies an int's Visible / Alpha bindings)
- Host log: `/data/fruitbasket/phoned/phoned.log`. App log: `/data/fruitbasket/apps/<slug>/<slug>.log`
- Stop an app: create the file `/data/fruitbasket/apps/<slug>/stop`. Stop the host: `/data/fruitbasket/phoned/stop`
- Name the UI files the game loaded: `python3 sdk/tools/loadid.py phoned.log`

## Limits

- 8 apps at a time
- 6 ints and 10 texts per app (text 3 belongs to the card app only)
- 96 events per app, 16 pages per single-screen app
- ints 4–6, texts 6–9, events past 32, pages past 8 and `ui.PAGE2()` need FruitBasket 0.2.0. The build lists what
  needs it and adds the requirement: on an older FruitBasket the app shows its Needs screen. `phone_page()` is
  ignored there. `phone_host_caps()` says what the host has (`PH_CAP_EXT`)
- 32 bindings per value in a screen (the game overflows past that)
- one home-screen card
- pictures replace borrowed game textures: 21 available
- no text input, notifications or sounds yet
- icons reach the home grid 20–30 frames after the game's own (the grid is patched from the script thread)

## Payloads in a repo

A payload (an ELF without a phone app) goes in `repo/*.json` (`make repo`; fields in `sdk/tools/repo.py`). An app lists
it in `depends`; FruitBasket shows it under the app's Includes, with an on/off switch.

For a phone app, run `make release` in its folder and attach only `build/install-<APP>.elf` to its GitHub release.
That one file works for offline installation and the store: it contains the app ELF, `app.json`, and `icon.bc7` if
the build has one. In `repo/mirrors.json`, use the installer's exact release asset name:

```json
{"slug": "myapp", "github": "you/myapp", "install": "install-myapp.elf"}
```

The mirror reads the installer's `.fruitbasket` section without running it, checks each part's SHA-256 and the
metadata's slug, and publishes the same app and icon files as a loose-file release. Rebuild older installers with
this SDK first; they have no package TOC. Existing `"app": "myapp.elf"` entries still work with loose app ELF,
`app.json` and optional `icon.bc7` assets. `"asset"` still names a payload's ELF without a phone app.
FruitBasket-repo adds each one's latest release by itself: hourly, or at once when the release sends it a
`repository_dispatch` of type `release`.

An app that needs a payload (FruityMusic and its radio) can carry it in its own installer, so one file installs
both. Set these in the app's Makefile, before `include .../sdk/app.mk`:

```make
INCLUDE_ELF := ../radio.elf      # the payload
INCLUDE_JSON := ../radio.json    # its app.json, "kind": "payload" (as for payload.mk below)
```

The installer writes the payload into its own folder first (phoned starts it by its usual rules), then the app.
In `repo/mirrors.json`, give both packages the same installer:

```json
{"slug": "myapp", "github": "you/myapp", "install": "install-myapp.elf"},
{"slug": "myapp_radio", "github": "you/myapp", "install": "install-myapp.elf"}
```

To test the installer mirror without GitHub, add `"file": "/path/to/build/install-myapp.elf"` to the install entry
in a scratch `mirrors.json`, then run `python3 sdk/tools/repo.py /path/to/scratch-repo --mirrors mirrors.json`.
This reads that local installer and writes normal repo files; it does not send anything to a console.

A non-phone payload can use the same `install` mirror entry. Put its `slug`, `name`, `version`, `kind: "payload"`
and the fields below in a JSON file (plus optional `description`, `changes`, `homepage`, `restart`, `depends`).
After the payload's own build rules, include:

```make
PAYLOAD_ELF := radio.elf
PAYLOAD_JSON := radio.json
include /path/to/FruitBasket/sdk/payload.mk
```

`make release` builds `build/install-radio.elf`, with the payload and that JSON in the same version 1 TOC.
Publish just the installer. The mirror takes launch metadata from its JSON, not from `mirrors.json` or the release
title. Keep the JSON version in step with the phone app and release tag.

The payload installer needs FruitBasket running to start it. It writes `app.elf` and `app.json` into the payload's
own folder, then leaves phoned to apply `start`, `stop`, `running` and `update`. It never sends the payload directly
to the loader or changes its on/off state. Allow about 10 seconds for phoned to notice an install. Existing
`disabled`, `stop`, `started` and `booted` files stay in place, so reinstalls keep the host's launch history.
Phone installers still start their app immediately; they don't fetch dependencies offline. Carry the payload the
app needs in its installer (`INCLUDE_ELF` / `INCLUDE_JSON` above), or send its own installer first.

| Field | |
|---|---|
| `start` | `boot`: before the game (from the next boot); `game`: with each game session; else at install |
| `stop` | `clean`: it watches `/data/fruitbasket/apps/<slug>/stop` and exits; `kill`: FruitBasket ends it by its `running` name (off, uninstall); else it runs until a restart |
| `update` | When a new build replaces a running copy. Default: once the game is closed (the user gets a PS5 notice to close it), phoned ends the old one per `stop` and sends the new one (no `stop`: it starts the next time it is sent). `takeover`: the same wait, but phoned just sends the new build and it replaces the old one itself (ps5-mvfg). `live`: at once, even mid-game - per `stop` if it has one, else the new build takes over itself. Only mark a payload `live` if it is fine being swapped while the game runs. FruitBasket shows which on the package page |
| `running` | How to tell it already runs, so it is never sent twice (sent by hand, or before FruitBasket): `name <process>` (a payload that names its thread), `udp <port>` / `tcp <port>` (its single-instance port on 127.0.0.1, tested by binding), `lock <file>` (`<pid> [<start µs>]`). `;` between; any one is enough |

Give a payload a single-instance check of its own and declare it in `running`.
