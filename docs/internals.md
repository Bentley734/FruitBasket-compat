# Internals

```
 apps (client.c + app.c)            host (phoned, host.c)            game
 ───────────────────────            ─────────────────────            ──────────────────────────────────
 register + screen file      ──►    app table, screens,   ── caves ─► LOAD 0x209de30  UI file loaded
 ints / texts, ping 1 s             values, grid                     EV   0x33ae110  script event
 ◄── button events                                                   WK   0x25ca33c  binding walker
     UDP 127.0.0.1:9120 (proto.h)                                    NT   0x71604f0  script thread
```

The host writes small code caves into free space in the game's code and hooks five sites (the fifth since 0.2), each through a springboard
that lets it replace the cave while the game runs (see Updating while the game runs). It talks to the caves through
a control block (CTL) in free memory. Apps talk to the host over UDP.

## Console files

```
/data/fruitbasket/
  phoned/         phoned.log, owner (newest host wins), triggers: stop, killgame
  apps/<slug>/    app.elf, app.json, <slug>.log, install.log, owner (newest run wins), triggers: stop
                  disabled: phoned doesn't start it
```

phoned has the FruitBasket app built in (`sdk/build/store.h`): at start it writes it to `apps/fruitbasket/` when it is
missing, older than the built-in copy, or damaged (`app.elf` doesn't match the `sha256` in its `app.json`, or, at the
same version, the built-in copy). A newer version from a repo is kept.

Autostart: 3 s after start, then every 2 s, phoned sends each `apps/*/app.elf` that isn't registered to the ELF
loader on 127.0.0.1:9021. At most 3 launches per app, 20 s apart; the count resets after the app has run for 60 s. An
app that sent BYE (stopped itself) is not restarted.

Installer (`sdk/runtime/install.c`, `make release`, every app but FruitBasket): embeds `app.elf`, `app.json` and optional `icon.bc7`, writes each to a temporary file
in the app's folder and renames it into place, then sends `app.elf` to the loader and shows a system toast. The old
run of the app sees a new `owner` token and exits.

The installer is also the store's release asset (`mirrors.json`'s `install` entry). `embed.py --installer` emits one
read-only ELF section named `.fruitbasket`; `sdk/tools/repo.py` reads it using the ELF64 little-endian section
table. A named section avoids scanning for a magic that could occur in app data, needs no post-link address patching,
and stores each embedded file only once. Keep section headers and `.fruitbasket` when distributing the installer.
Older installers without this section still run on consoles, but cannot use the `install` mirror path.

Version 1 of the section (all integers little-endian, no padding):

| Bytes | Meaning |
|---|---|
| 8 | Magic: `46 42 41 50 50 00 0d 0a` (`FBAPP\0\r\n`) |
| 4 | Version: 1 |
| 4 | Entry count: 2, or 3 with an icon |
| 52 per entry | Part type (uint32: 1 app ELF, 2 app.json, 3 icon.bc7, 4 included payload ELF, 5 its app.json; 4 and 5 come together), offset (uint64, relative to section start), size (uint64), SHA-256 (32 raw bytes) |
| remaining | Part bytes, each followed by a NUL excluded from its size and checksum |

The reader rejects unsupported versions, duplicate/unknown/missing parts, out-of-bounds or overlapping ranges,
checksum mismatches and a non-ELF app. The mirror also checks `app.json`'s slug before writing repo files. Checksums
detect corruption, not publisher identity. Installed file names, metadata and host protocol are unchanged; no console
upgrade is needed for this packaging change. Icons use the existing `<app>/icon.bc7` path used by store installs.

Payload installers use the same version 1 parts: type 1 is the payload ELF, type 2 its `app.json` with `kind: "payload"`.
`sdk/payload.mk` builds them with `APP_PAYLOAD` defined. The shared installer writes the existing files, but leaves
launch and replacement to phoned's `payload_once` / `payload_update`, including its game guard and single-instance
checks. It preserves on/off and launch history files. The `install` mirror dispatches on `kind`: absent means a phone
app, `payload` publishes the payload metadata (`start`, `stop`, `running`, `update`, etc.); other kinds are rejected.
No TOC version, host protocol, dependency handling or console layout change is needed.

Requirements: the client registers the "Needs" screen (one page, built from `requires`) in place of the app's pages
when `phone_require()` reports one missing for 3 s, under a new token; the host drops the old registration.

## UI files

The phone's screens are game UI files. The host replaces four of them as the game loads them:

- `phone_launcher`: adds a flow state for the app screen
- `homescreen_main`: app name label, Cross / Triangle hotkeys, the card
- `app_tile`: the grid icon, chosen by app id
- `app_sandbox_main`: the game's unused dev-app screen, which becomes the app's screen

Each app's `app_sandbox_main` is built entirely by the SDK (`App.build`) and sent by the app when it registers.

For the first three, the host carries an edit program per file (`phonekit/edits.py`, built from `framework.py`):
steps like "find the element named `GRD_AppName`, copy it, rename the copy, add it to the grid". The LOAD cave finds
each file by a name only that file holds (`framework.NEEDLES`), hands the original to the host and waits. The host
runs the program on it (`runtime/edit.c`) and answers with the edited file. If a step doesn't find what it expects,
the host logs why and the game keeps its own file. If the host doesn't answer within about 2 s, the cave gives up the
same way.

App screens and pages are found the same way, by their screen's element name, and replaced whole.

The build asserts that no game-loaded node reaches an app screen. `make check` (with `GTA6_UI_DIR`) runs each program
on the real file, checks every needle is unique, and audits the programs' fragments for game bytes.

## Models

The NT cave allocates five objects of the home screen's hint-widget class and registers them as binding roots:
`PhoneApp` and `PhoneAppUI` (the active app's values), `PhoneCard` and `PhoneCardUI` (the card app's values) and
`PhoneNav` (int 8 the page, int 9 the focus page, texts 4 and 5), and since 0.2.0 `PhoneExt` (int 10 the page again,
app int 4, texts 6 and 7) and `PhoneExt2` (app ints 5 and 6, texts 8 and 9). The host writes values with the game's own RawText
builder, a GC write barrier and a field-changed notice, which makes the bindings refresh.

The notice goes through the game's dispatcher (`0x2603f00`, keyed `{joaat("cellphone"), id}`), which gathers a
value's listeners into a 32-entry array on the stack with no bound check: more than 32 bindings to one value crashed
the game ~5 s after it changed (core dump: capacity 32, count 37).

Page values (single-screen apps): `vpage_set` writes int 8 and its copy int 10 (one frame), then 50 ms later int 9 twice (127, then the page): see
[pages.md](pages.md). The page value is written again whenever an app's screen comes up: it is shared by all apps.

## Grid

For each app, the NT cave allocates a grid item `{_cellphoneAppId, enabled}`. The G cave appends it to the home
screen's app list every time the phone opens. App ids are `0x1000 + glyph * 0x40 + slot`; `app_tile` picks the
icon from that range. The game doesn't name or launch these entries itself, so `homescreen_main` adds a name label and a
second Cross hotkey, enabled only while one of ours has focus.

## Events

A button posts a CELLPHONE script event with its name's hash. The EV cave copies script events to a ring. The host
sends each one to the active app.

## Game build check

At install, the host reads the title's content version from its `param.json` and a CRC-32C of 64 code bytes after
each hook site (`SITES` in `host.c`). On a mismatch it logs one line and installs nothing.

## Updating while the game runs

Each hook site jumps to a fixed springboard entry (`sb.asm`, `spring.inc`, at `0x805ae000`, 4 × 0x40). The entry
counts the thread in (SBIN), runs the hook's code only while the host has it on (SBEN), and the code jumps back to the
entry's tail, which counts the thread out and runs the site's displaced instructions. Springboards and sites are
written once per game and never change after that. Everything behind them can be replaced while the game runs:

1. SBEN 0 for the hook. Threads arriving now run the game's own code.
2. Wait until SBIN is 0. A thread counts itself in with a locked add before it reads SBEN, so once the host has
   cleared SBEN and then reads 0, no thread is in the code and none can enter it. (The host waits up to 5 s: a load
   waiting on an edit spins ~2 s. It tries three times, then leaves the hook off until the game restarts.)
3. Rewrite the code in place.
4. Wait 20 ms (`SETTLE_US`), then SBEN 1. A CPU can fetch the old code ahead of the count-in; it still reads SBEN 0
   and takes the tail if SBEN stays 0 longer than it runs ahead. `tests/springboard_test.py` crashes without the wait.

A new phoned does this per hook whose code differs from its build (NT also replaces G, which only runs inside NT). If
the control block's layout differs (`CTL_LAYOUT`, a hash of every CTL name the caves and `host.c` define, written to
CTLVER), it turns every hook off, resets the control block (keeping the registered models and the session id) and
rewrites all of them.

A phoned with the same springboards (`FBSPRING:<SB_ID>` in its ELF) takes over at once when installed mid-game;
otherwise, or with `restart: required`, it waits for the game to close. The screens the game already showed this
session go to `phoned/seen` (keyed by SESSION in the control block), so the new phoned keeps showing those builds.
While it waits, the running phoned posts a PS5 notification ("close the game to finish the update"). 0.1 posts it only
for `restart: required`, so the 0.2.0 package is published as `required` (`repo/phoned.json`): an update from 0.1
always needs the game closed. Set it back to `recommended` for the next release, or 0.2 hosts wait instead of swapping.

Stopping phoned turns every hook off and leaves the springboards. A game whose sites hold anything else (hooks from a
FruitBasket before springboards) is refused until it restarts; `phoned/stale` lists `phoned` meanwhile.

Frozen (changing them needs a game restart, and the next phoned refuses the session until then): `sb.asm`,
`spring.inc` (springboard and code addresses), SBIN/SBEN/CTLVER/SESSION, and the kept model cells
(`0xf80–0x1080`, MENT `0x3d0–0x400`).

App updates: the game keeps what it resolved for a screen (by its file and root element name) for the whole session,
and another layout under the same root name made it fault in a binding's value copy (exit 0x8b). So each build's
screens are named `SCRN_App_<Slug>_<crc of the default layout>` (phonekit `root_tag`; variants share the name, the
Needs screen adds `n`), the app registers with `PH_REG_TAGGED`, and the host shows a new build at once. An app built
before that keeps the build the game showed first until the game restarts (`seen_check`). Each build placed takes new
room in the 4 MB app area (append-only); when it is full, a new build waits for the next game.

FruitBasket's own update: 3 s after you leave FruitBasket the host sends the new `app.elf` (`pending_live`); it takes
the owner token, the old run exits, and it re-registers in one step like any updated app. (Stopping the old run first
emptied the app list for ~2 s while FruitBasket's screen was still loaded, which crashed the game once.)

An app registering again while it is shown (a restart, its Needs screen, an update) keeps its tile and its screen: the
new registration is staged (`g_stage`) and replaces the old one in the same slot once its screen is complete
(`stage_swap`). Dropping it first emptied its tile and screen entry for a moment, and with the phone opening right
then the game crashed (FruityMusic's radio restarting). The old run is not timed out while its replacement is staged.

Still needs a game restart: the framework UI edits (the game loads those files once).

## Native calls

An app runs a game function on the script thread through the NC block: it writes the handler (NCFN), the argument
count and slots (NCARGC, NCARGS), then sets NCREQ. A cave claims it (NCREQ 2), calls `NCFN(ctx)`, puts the result in
NCRET, and sets NCREQ 3. One call at a time: an app waits for 3 (or 0) before its next request.

The block's address is in `/data/fruitbasket/phoned/ctl` (`ctl <address> <layout>`, written when phoned starts): read
it with `fb_ctl()` (`fbcode.h`) and add the `FB_NC_*` offsets (`proto.h`). Never hard-code it: 0.2.2 and older had the
control block at `0xE7C2000`, and FruityMusic's radio and PedSwitcher wrote it there. phoned 0.2.3 doesn't start their
older builds (`CTL_MIN` in `host.c`), and asks a running one to stop.

| NCREQ | served by | where it runs |
| --- | --- | --- |
| 1 | the NT cave | the phone's script, only while the phone is out |
| 4 | the PP cave (FruitBasket 0.2) | any running script, phone out or not: only the script NCSID when that is set |

The PP cave hooks PLAYER_PED_ID's handler (`0x707c1d0`), which running scripts call every frame. NCBEAT counts the
calls that reach it, so an app can tell it is live. NCSEEN holds the script ids it saw recently, in slot `id & 7`.
After a call, NCWHO holds the script id it ran on, and NCVIA is 2. An app clears NCVIA before it sets NCREQ.

Pin calls with side effects to one long-lived script. Spawning, hiding, freezing or claiming a ped is done for the
script the call runs on. A short-lived script cleans these up when it ends, and only the same script can undo them.
The script id is the game's own (`0x561a70`): `fs:[0] - 0x180 → +8 → +0x350`. `phoned/version` lists `nc` when the
running phoned has the PP cave. While the PP hook is on, phoned writes `phoned/nc` every 5 s with: calls/s, NCDONE,
NCWHO, NCVIA and the 8 NCSEEN ids.

The PP hook has its own springboard block, SPRING2, with its own SBIN2 and SBEN2. A 0.2 phoned that takes over a game
hooked by a pre-0.2.0 test build adds it while the game runs. It writes the code first, then the springboard, then the site, with
SBEN2 at 0 until the hook is settled.

## CTL map

The control block is at `0x8073e000`, 0x1080 bytes (`ctl.inc`), shared by the host, the caves and apps (`phoned/ctl`).
It's the free end of libSceNpCppWebApi.prx's data page: the module whose code end holds our code space (mapped at
`0x801a0000`). Its writable segment is `+0x59c000`–`+0x59d860` and its 16 KB page ends at `+0x5a0000`, so
`0x8073d860`–`0x80740000` is mapped and writable for the game (the same page as the module's own data) and outside
anything the module has. phoned checks it before its first write: readable, writable in the game's VM map, zero or ours.

It's above 2 GB, so the caves reach it RIP-relative: `ctl.inc` writes `CTL` from the file's start (`$$`) and the caves
use `DEFAULT REL`. An index register or an immediate can't be RIP-relative: nasm then quietly encodes a sign-extended
32-bit address. Load the address first (`lea rax, [GTAB]`, then `[rax+r9]`). `mkcaves.py` fails the build if a cave
holds a control-block address as an absolute.

Before 0.2.3 it was at `0xE7C2000` in the eboot's bss (issue #8). That looked free (zero, and nothing points into it),
but it's the middle of the game's table of 4-float values at `0xE3BF370`–`0xE3CF370` in the eboot file (+ `0x400000`
loaded: `0xE7BF370`–`0xE7CF370`). The game appends to it as it meets new values (`0x394d626` in the file, 0x1000
entries of 16 bytes): our block was entries 713–776, which loading a save reaches. Zero at game start is no proof.

| offset | what |
| --- | --- |
| `0x000–0x020` | load cave: READY, CALLS, BUF, ALLOC, CLAIM, NTAB, WAITS |
| `0x040–0x140` | file table, 4 × 0x40 (layout in `load.asm`): needle, file, edit state, the original |
| `0x140–0x340` | 4 × 0x80 text buffers |
| `0x340–0x3c8` | grid handles, count, arrays grown |
| `0x3d0–0x400` | card and page model handles (MENT, MSLOT, MENT4) |
| `0x400–0x420` | PhoneExt / PhoneExt2 handles (MENT4 + 8, + 0x10; MSLOT5) |
| `0x500–0x540` | text requests, walker hits, ring index |
| `0x540–0x650` | load log ring (diagnostics) |
| `0x700–0x764` | grid state, model owner |
| `0x7f0–0x7f8` | CTLVER (control-block layout), SESSION (game session id) |
| `0x800–0xc40` | event ring |
| `0xc40–0xe40` | walker ring |
| `0xe40–0xe98` | native call (NCREQ, NCARGC, NCFN, NCRET; NCSID, NCWHO, NCVIA, NCBEAT, NCSEEN; arguments at `0x650–0x6d0`) |
| `0xe98–0xea0` | always-on hook's springboard: SBIN2, SBEN2 |
| `0xea8–0xee0` | native call: NCCTX, NCDONE |
| `0xee0–0xf00` | springboards: SBIN, SBEN (4 × u32 each: nt, load, ev, wk) |
| `0xf00–0x1080` | notices, model requests |

A 0.2.0 host keeps 0x3d0–0x420 across a layout reset. An older host taking over in the same game session keeps only
0x3d0–0x400 and zeroes PhoneExt's and PhoneExt2's GC root slots: going back to an older phoned needs a game restart.

Caves: phoned's code is in the top 8 KB of the code space below (`spring.inc`): springboards `0x805ae000`, always-on
springboard `0x805ae100`, NT `0x805ae200`, G `0x805aea00`, LOAD `0x805af100`, EV `0x805af500`, WK `0x805af600`, PP
`0x805af700` (to `0x805af8c0`; the rest is room to grow). The host only writes a cave whose area is free or already
holds our code, and only when that module is the known build. Before 0.2.0 phoned's code was in the eboot's code
padding (`0x9369b00`–`0x936bbc0`; the eboot is mapped at `0x400000`, its padding is `0x93692dc`–`0x936c000`), which is
also where VI-Patch, GTAVI Unlock FPS and frame generation put theirs (their lists use eboot-relative addresses:
+ `0x400000`); every one of phoned's caves there overlapped a VI-Patch feature (Gyro aim, Freecam, Custom radio, the
Lucia swaps). A game hooked at the old addresses keeps its hooks until it restarts; a 0.2.0 phoned waits for that.

## Code space for apps

Payloads that hook the game themselves don't pick places in that padding: they ask phoned (`fbcode.h`:
`fb_code_alloc`, header-only, for any payload; `phone_code_alloc` in apps). Its pool is the free end of the game module
mapped at `0x801a0000`: its code ends at `0x805ac04e` (phoned checks its last 16 bytes), its code mapping at
`0x805b0000`, ~16 KB nobody uses. Apps get `0x805ac0c0`–`0x805ae000` (~8 KB); phoned's own code is above. It's in rel32 reach of eboot code above `0x5b0000` (`near`: phoned checks).

- `PH_CODE` (tag, len, near) → `PH_CODEACK` (address, status); no registration, any process.
- Blocks are 64-aligned with 64 bytes between them, and only where the game's bytes are 0 / CC. A new block holds ud2
  until its owner writes it.
- The same tag in the same game process gets the same block back. The ledger is `<phoned>/code` (`pid`, then
  `address length tag`), so a phoned taking over keeps it. Nothing is freed until the game closes.
- Code there is execute-only: data goes in writable game memory, not in the block.
- `PH_CODEW` (tag, offset, bytes, optional old bytes) → `PH_CODEACK`: phoned writes into the block of that tag in
  this game process, through its own page tables of the game (found again for each game: an app's kept page-table
  root goes stale when the game restarts), without changing the protection, and reads it back. A byte is replaced
  only if it is ud2 filler, what phoned last wrote there this game, the same byte, or the old byte sent; else
  `PH_CODE_BUSY` and nothing is written. `fb_code_write` sends long images in pieces.
- `PH_RODATAW` (tag, address, 1..64 new bytes, the old ones) → `PH_CODEACK`: phoned writes the game's read-only data
  for an app (vtables, tables), compare-and-write, through its page tables. Only the eboot's read-only ranges
  (01.002.001's program headers, +0x400000: `.rodata` `0x936c000`–`0xa2c8ec0`, read-only after load
  `0xa2cc000`–`0xa7f0000`), never code, and only with the game module of the known build. One tag per range for the
  game's run (`<phoned>/rodata`: `pid`, then `address length tag original-bytes`); the original bytes back end it.
- Acks carry the game's process id (`ph_ack.game`, `ph_codeack.game`); phoned acks every app at once when it changes,
  and the client turns a change into `PHONE_EV_GAME` (`phone_game_pid()`; payloads: `fb_game_pid()`).

Data (`fb_data_alloc`, `phone_data_alloc`, `PH_DATA`): no fixed "free" area of the game's writable memory is proven
unused (VI-Patch and frame generation keep their state at the end of the eboot's `.bss`), so phoned gets 64 KB of the
game's own heap once per game process: `operator new` (load.asm's `NEWF`) called on a script thread through the
always-on hook (`NCREQ 4`), via a 23-byte thunk in the code space (`fb.newthunk`). It needs that hook running. Blocks
are 16-aligned and zeroed when new, by tag like code; the ledger's `D` line is the heap block, `d` lines are the blocks.
- `tests/codepool_test.py` runs both allocators on a made-up game.

## After a game update

The host refuses to run on another version. The UI edits go by element names, so they often carry over. To port
it, recheck:

- the hook sites, cave areas, CTL and the game functions the caves call (`runtime/*.asm`, `host.c`)
- `GAME_VERSION` and the `SITES` CRCs in `host.c`
- `make check GTA6_UI_DIR=<folder>`: it names any element the edits no longer find. The folder is the phone UI
  archive extracted from your own copy with [vicerpf](https://github.com/0x000NULL/vicerpf):
  `vicerpf extract data.rpf -o ui -r` (without a vicerpf name list), then `ui/data.rpf/7586dd004de05e68.rpf`

## Rules learned the hard way

- Never write into a swapped UI file at runtime. Everything live goes through the models.
- Focusable elements need distinct names. The game finds focus targets by name.
- A page must replace the screen, not open beneath it, or the old screen keeps the input.
- A scene state needs a loader above it that lists its file, or the link stalls.
- Don't insert containers before the game's own in the home grid: its scripts index them.
- Game app ids are hashes compared as int32. Bound the tile's id compares on both sides.
- A selectable behavior on a grid tile takes Cross from the whole home screen.
- Don't add navigable containers next to the app grid. Focus gets trapped.
- Never reference borrowed 128 × 128 textures from the home-screen tile: the game crashes.
- A picture is painted once per texture memory. The host repaints it (at most every 5 s, at most 6 times at one
  address) only when its pixels change under the same texture: either the game re-uploaded it, or that memory now
  belongs to something else. A shared texture (`picture.SHARED`) is painted by one app, the lowest app slot holding it;
  two apps whose copies differed (an app built against an older SDK) repainted it in turn ~4 times a second for hours.
  Two apps whose builds picked the same `picture.POOL` texture (each app picks without knowing the others) share it:
  the app on screen paints it, else whichever painted it last. Neither app's pictures are refused.
  The texture's original pixels are kept once, never another app's copy.
- A horizontal stack of auto-width labels doesn't render.
- Model names are binding roots for the whole session. The host keeps and re-adopts them when it restarts.
- The game can free the models mid-session (a loading or session change). The host then rebuilds the models and grid objects.
- No more than 32 bindings to one value in a screen.
- The game keeps the first screen of a name it showed in a session: a different build of it later made the game exit (0x8b = 128 + SIGSEGV: the game's own fault handler, no dump; the fault is in a binding's value copy, `0x2368f50`). The host keeps showing that build (its latest variant) until the game restarts; the app reports a build id (hash of its default screen) on registration. Build id 0 (a Needs screen, or an app from before build ids) isn't tracked: hashing the bytes took FruityFish's Needs screen and its app for two builds.
- Hide with `Visible`, not alpha: an element at alpha 0 keeps the focus and the input.
- A disabled navigable keeps the focus.
- `setFocus` acts on a change of its index, and only takes the focus if its navigable has it or nothing has.
- After two game crashes in a row, reboot before sending payloads: one left over from the crashed game attached to the next.
  phoned enforces it: when a game it hooked leaves a dump (`/user/devlog/system/sce_coredumps.0/PPSA38500_<epoch>`,
  there from the crash until ~3 s after the process ends, so polled while the game runs), it counts a crash. A session
  that ends without one resets the count. At 2 in a row it hooks nothing and starts no game payloads until the console
  reboots (`phoned/crashed` holds the boot time and the count; create `phoned/unguard` to lift it).

## phoned updates

phoned is the repo package `phoned` (`Kind: host`, repo/phoned.json; its version FB_VERSION (a test build of the same version takes over by its build stamp), `make -C sdk`
writes build/phoned.version). FruitBasket installs it to `apps/phoned/` like any package; phoned's autostart skips it.
A phoned hands over to a newer installed one (sends it to the ELF loader, exits when it writes `phoned/owner`): at start,
so an old ELF sent at boot runs the newest; after an install, once the game isn't running. One that doesn't take over in
10 s goes to `phoned/bad` and isn't tried again. `Restart: required` also shows a PS5 notification when it's installed
mid-game. `phoned/apps` lists the apps registered right now (`slug<TAB>name<TAB>version`, the version from 0.2 apps). FruitBasket's
Installed lists those with no `app.elf` (sent straight to the ELF loader) like any other: Uninstall stops it and removes
its folder. `phoned/stale` lists what waits for a restart (apps kept on an old screen, `phoned`); FruitBasket shows
**Restart** on those rows and the reason on their page. `phoned/version`: the running phoned's version, then `hot` (a newer phoned takes over while the game runs) and `apps` (app updates show at once, FruitBasket's own once you leave it): FruitBasket's update texts.

FruitBasket's own Includes is FruitBasket system (phoned): no switch; an update shows on FruitBasket's row and its
Update installs both. It isn't listed apart (app.c `deps_for`).
