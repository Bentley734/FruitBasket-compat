# FruitBasket Compat

This fork of [hadobedo’s FruitBasket](https://github.com/hadobedo/FruitBasket) hosts [Plexify](https://github.com/Bentley734/Plexify) and [Digamma](https://github.com/Bentley734/Digamma) on the GTA VI iFruit phone. Compat10 adds live picture updates and gameplay controller input for Digamma, preserves custom phone icons, and includes fixes for phone app grid refreshes. It runs independently of Leonida.

<p align="center">
  <img src="docs/readme/banner.jpg" alt="FruitBasket + FruitBasket SDK: the Home and Apps pages on the iFruit phone in GTA VI" width="100%">
</p>

[![Ko-fi](https://img.shields.io/badge/Ko--fi-support%20me-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/nicksworks)

## Using Compat10

Use an existing PS5 homebrew setup with GTA VI 01.002.001. Start `FruitBasket-compat10.elf` once per boot before launching the game. Open the in-game phone to access FruitBasket and your installed apps. See each app’s repository for its installation steps.

Get apps from Get Apps. Updates show up in Installed, even updates for FruitBasket itself.

## Building Compat10

On Windows, the builder uses the [PS5 Payload SDK v0.50](https://github.com/ps5-payload-dev/sdk/releases/tag/v0.50), LLVM-MinGW, NASM, and Python with NumPy and Pillow. Point `--llvm` at LLVM-MinGW’s `bin` directory and `--nasm` at the NASM executable.

```powershell
python -m pip install numpy pillow
python sdk/tools/build_compat_windows.py --sdk C:/path/to/ps5-payload-sdk --llvm C:/path/to/llvm/bin --nasm C:/path/to/nasm.exe
```

The builder writes `sdk/build/FruitBasket-compat10.elf`. The upstream Makefiles also build the SDK and example apps for development.

## Testing

Run the C tests from the repository root with Clang. Each test has its own `main`.

```sh
mkdir -p tests/build
for test in tests/*_test.c; do
  output="tests/build/$(basename "$test" .c)"
  clang -std=c11 -Wall -Wextra -Werror -I sdk/runtime "$test" -o "$output" && "$output" || exit 1
done
python tests/compat_icons_test.py --cc clang
python tests/grid_publish_test.py --cc clang
python tests/video_client_test.py --cc clang
```

## Upstream apps

- **ps5-mvfg (fork)**: Sword_PDF's [ps5-mvfg](https://github.com/mastersword64/ps5-mvfg) frame generation
  ([hadobedo’s fork](https://github.com/hadobedo/ps5-mvfg)), with its menu on the phone. Made to run alongside FruitBasket and
  other mods like ViceTuner, VI-Patch and GTA6-FM. Should be merged into
  [Sword's main](https://github.com/mastersword64/ps5-mvfg) soon; this app will switch to that then.
- **[FruityFish](https://github.com/hadobedo/FruityFish)**: your Jellyfin music on the car radio.
- **Hello World**: SDK example, starting point for your own apps.

<p align="center">
  <img src="docs/readme/apps/mvfg.jpg" alt="ps5-mvfg (fork): the Frame Gen page" width="32%">
  <img src="docs/readme/apps/fruityfish.jpg" alt="FruityFish: now playing" width="32%">
  <img src="docs/readme/apps/hello.jpg" alt="Hello World" width="32%">
</p>

The upstream app listing is hosted in [FruitBasket-repo](https://github.com/hadobedo/FruitBasket-repo). To add other repositories, put their URLs in `/data/fruitbasket/sources.txt`, one per line.

## How to make apps with the FruitBasket SDK

Needs the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk), `python3` (numpy, Pillow) and `nasm`.

```sh
make                                  # everything
make send APP=hello PS5=192.168.1.x   # try an app without installing it
make repo REPO=../my-repo             # your own repo (push it to GitHub, add it as a source)
make release                          # FruitBasket.elf
```

Start with [docs/apps.md](docs/apps.md) and `apps/hello`. More: [pages and tabs](docs/pages.md),
[payload menus](docs/menus.md), [internals](docs/internals.md).

## Credits

- saurik's [Cydia](https://github.com/autopear/Cydia), the inspiration
- Sword_PDF for [ps5-mvfg](https://github.com/mastersword64/ps5-mvfg)
- [Simple Icons](https://simpleicons.org) (CC0), [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk)
- FruitBasket by [Nick’s Works](https://x.com/Nicks_Works) ([hadobedo](https://github.com/hadobedo))
- Compatibility changes by [Bentley734](https://github.com/Bentley734)

GPL-3.0 ([LICENSE](LICENSE)).
