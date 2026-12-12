# Changelog

## 0.2.3

- **Fixed saves failing to load with FruitBasket running!** ([#8](https://github.com/hadobedo/FruitBasket/issues/8), thanks [tepaseointenso](https://github.com/tepaseointenso) for tracking it down)
- This update needs the game closed once
- FruityMusic and PedSwitcher need their next update to work with this FruitBasket. Until then they won't start, and you should get a PS5 notification about it

## 0.2.2

- Installers now show a popup when they're done
- App installers can now include the payload the app needs, so apps like FruityMusic install from one file

## 0.2.1

- **FruitBasket updates no longer need a game restart!**
- Payloads that don't require a game restart can now update while you play, and should pick up where they left off. If one needs the game closed, you get a PS5 notification
- Fixed closing an app sometimes leaving the wrong pictures in the game ([#4](https://github.com/hadobedo/FruitBasket/pull/4), thanks [Bentley734](https://github.com/Bentley734))
- Fixed app pictures sometimes staying half-drawn
- App pages now show when an app loads and when it updates
- When an app is missing something it needs (like its payload), its "Needs" screen now only lists what's actually missing instead of everything
- New app releases on GitHub should now reach the store by themselves
- App makers can now release just one file, `install-<app>.elf`, for both the store and offline installs

## 0.2.0

### Added
- Live updates: phoned and apps update mid-game, payloads once the game closes. No reboot
- PS5 popup when an update needs the game closed
- "Needs FruitBasket 0.2.0" screen for apps on an older phoned
- Installed lists apps sent straight to the console (`make send`, test builds)
- Crash guard after 2 crashes in a row (`phoned/unguard` lifts it)
- SDK: `phone_page`, `phone_repeat`, stepper/slider rows
- SDK: `phone_code_alloc`, `phone_data_alloc`, `phone_code_write`, `phone_rodata_write` (+ `fb_*` versions)
- SDK: `PHONE_EV_GAME` / `phone_game_pid()` for game restarts
- SDK: native calls with the phone closed (NCREQ 4)
- SDK: credits logos

### Changed
- Limits raised: 96 events, 16 pages, 7 ints, 10 texts
- phoned's hooks moved out of the code padding VI-Patch uses
- Home screen card: full-width title, smaller buttons
- FruityFish radio renamed FruityMusic radio
- App icons cached, only re-fetched when they change
- Updating from 0.1 needs one game restart

### Fixed
- 0x8b crash on an updated app's screen
- Apps sharing a texture losing their pictures
- Crash when an app restarted as the phone opened
- "App area full" after many updates in one session
- Uninstalled app's tile opening another app
- Safer host memory copies, picture upload checks ([#1](https://github.com/hadobedo/FruitBasket/pull/1), [#2](https://github.com/hadobedo/FruitBasket/pull/2), thanks [Bentley734](https://github.com/Bentley734))

## 0.1

- First release
