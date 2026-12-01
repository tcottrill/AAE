> [!IMPORTANT]
> ⚠️ **On Windows 11, AAE must be run as Administrator** for the LED lights to work correctly.
>
> A July 2026 Windows security update changed the permissions needed to drive the keyboard LEDs,
> which is how AAE lights cabinet start and player lamps. Without elevation the lamps just stay
> dark — everything else runs normally.

<p align="center">
  <img src="images/aae-logo.png" alt="AAE — Another Arcade Emulator" width="840">
</p>

<h1 align="center">AAE — Another Arcade Emulator</h1>

<p align="center">
  A phosphor-accurate emulator for classic <b>vector</b> arcade games — started in 2008,
  dragged back from the grave, and rebuilt from the ground up.
</p>

<p align="center">
  <a href="COPYING"><img alt="License: GPL v3" src="https://img.shields.io/badge/License-GPLv3-blue.svg"></a>
  <img alt="Platform" src="https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20SteamOS%20%7C%20Pi%205-0078D6">
  <img alt="Renderer" src="https://img.shields.io/badge/renderer-Vulkan%201.3%20%2F%20OpenGL%203.3-A41E22">
  <img alt="Build" src="https://img.shields.io/badge/build-VS%202022%20%7C%20CMake-5C2D91">
  <img alt="C++17" src="https://img.shields.io/badge/C%2B%2B-17-00599C">
  <img alt="Games" src="https://img.shields.io/badge/games-162-44CC11">
</p>

<p align="center">
  <img src="images/wheel_frontend.png" alt="The WHEEL frontend" width="49%">
  <img src="images/deck_frontend.png" alt="The DECK frontend" width="49%">
</p>
<p align="center">
  <img src="images/classic_frontend.png" alt="The CLASSIC frontend" width="49%">
</p>

## What's new in release 2.5

The biggest update AAE has had. The full list is in
[New This Release.txt](x64/Release/New%20This%20Release.txt).

- **Experimental HDR.** Vector games can output HDR10 under Vulkan. On an HDR display the
  brightest beams are pushed to the screen's peak brightness, so shots and explosions stand out
  from the rest of the picture. Off by default; turn it on in the VIDEO tab.
- **Two new frontends.** Next to the CLASSIC list there are now WHEEL and DECK styles, with
  looping video or snapshot previews, favorites, recently played games, and year, maker and
  history from MAME's history.xml. Snapshots ship with every package; the preview videos are an
  optional download on the release page (about 145 MB), unpacked into `frontend/videos`.
- **A new settings menu.** Redesigned from scratch as six tabs: QUICK, VIDEO, VECTOR, SOUND,
  INPUT and GAME. It works from a stick and two buttons, and when you change a beam or glow
  setting the menu folds away so you tune against the live game. Cabinets without a keyboard
  can open it, pause and exit from Start 1.
- **Input, rebuilt.** Every controller in SDL's gamepad database is recognized and mapped.
  Gamepad sticks are properly analog, each device has its own dead zone, calibration and live
  readout, analog sticks act as 4-way sticks in 4-way games, and Tempest can run a spinner 1:1.
  **AAE does not use SDL or any other third-party framework for input, rendering or audio**:
  only SDL's controller mapping data is used.
- **Automatic joystick centering in Star Wars, The Empire Strikes Back and Red Baron**, a
  much-requested feature that MAME does not have: a centered stick stays centered from the
  first frame, with no drift and no need to swing the stick to its limits first.
- **Sega G-80 vector games overhauled.** The speech board (Space Fury, Zektor, Star Trek) and
  the Universal Sound Board (Tac/Scan, Star Trek) are now emulated instead of played from
  samples, and the CPU runs at the board's real speed. **These romsets now need the speech
  ROMs, as current MAME sets do.**
- **Driver cleanup.** Half of all drivers were reworked: CPU and sound clocks taken from the
  board crystals, controls and DIP switches checked against current MAME, and every game's
  volume rebalanced. The Atari vector boards get a new DISPLAY SYNC choice (locked to 60 Hz, or
  true board speed).
- **New games.** Galkon and Attack Vektor, two Sega G-80 homebrew games by Jeff Mathews (both
  also need `startrek.zip`), and Major Havoc: The Promised End 1.04 with its Tournament edition.

<p align="center">
  <img src="images/settings_menu.png" alt="The new settings menu, over a running game" width="70%">
</p>

> **Before you play:** the volume sliders follow a new curve, so set yours again. The log file
> is now `aae_log.txt`.

---

**10/3/2026 — Braze Multigame support.** Added support for the Braze Technologies Multigame ROM sets (Asteroids, Asteroids Deluxe and Lunar Lander in one package). Braze Technologies has stopped selling this hardware, but the ROM images remain the property of their respective owners. To respect those rights, the next release will **not** include any code to decode, decrypt or otherwise de-obfuscate the Multigame ROM images. Support is limited to running images that have already been prepared by their owner. No ROMs are distributed with AAE.

<p align="center">
  <img src="images/multigame_asteroids_selftest.png" alt="Asteroids Multigame — Asteroids selftest" width="49%">
  <img src="images/multigame_deluxe_selftest.png" alt="Asteroids Multigame — Asteroids Deluxe selftest" width="49%">
</p>
<p align="center">
  <img src="images/multigame_settings.png" alt="Multigame Settings main menu" width="49%">
  <img src="images/multigame_deluxe_setup.png" alt="Asteroids Deluxe setup screen on the Multigame" width="49%">
</p>

<p align="center">
  <img src="images/Aztarac.png" alt="Aztarac" width="49%">
  <img src="images/esb.png" alt="Star Wars: The Empire Strikes Back" width="49%">
</p>
<p align="center">
  <img src="images/mhavocpe.png" alt="Major Havoc — The Promised End" width="49%">
  <img src="images/astdelux.png" alt="Asteroids Deluxe" width="49%">
</p>

---

> [!WARNING]
> **ROMs are not included.** You must supply your own legally-obtained arcade ROMs.
> AAE uses current **M.A.M.E (TM)** ROM names.

## About

AAE began in **2008** as an unapologetic **M.A.M.E (TM) derivative** — a poorly written fork of
early MAME (0.29 through .90) mixed with code of my own, built solely for my own amusement and
learning, and offered here only as an archival experience. The whole point was to make **vector
arcade games look *right*** — glowing, phosphor-soft beams instead of flat lines. After sitting
untouched for the better part of 17 years, it's back, and it's been rebuilt to surpass my wildest
dreams.

The audio engine, input, frame timing, rendering pipeline, ROM loader, artwork handling, memory
handling, the back-end driver registry — and, one by one, **every CPU core** — have been rewritten
as custom, non-MAME code. *Except Aaron Giles Cinematronics CCPU*

Make no mistake: at its core this is still a MAME derivative, and it stands entirely on the
shoulders of the MAME team's work. **All MAME code used (and abused) in this emulator remains the
copyright of the dedicated people who spend countless hours creating it** — see
[Acknowledgements](#acknowledgements). But the climb from "early-MAME fork" to "a lot of what you see
here is mine now" has been the entire journey.
AAE has been built with a focus on running either in a dedicated arcade cabinet, or on the couch with
a large flatscreen and an Xbox or Playstation controller.

## Earlier in 2026

**AAE runs on Linux.** The emulation core was split out from the video, input and sound
engines, and complete new Linux back-ends were written for all three — **no SDL anywhere**. That gets
AAE onto SteamOS and the Raspberry Pi, with a longer-term target of driving a real vector monitor
from a Teensy or Pi. Linux sound is a native PipeWire engine with ALSA as the fallback, and video
has a native Wayland backend with X11 as the fallback.

**Vulkan is the default renderer.** The entire OpenGL pipeline was rewritten as Vulkan
equivalents, ported over from my own unreleased game engine. OpenGL 3.3 is still there and still
fully supported — Vulkan is simply what starts by default, and AAE falls back to OpenGL 3.3 on its
own if Vulkan won't initialize.

Everything else, in no particular order:

- **A new glow shader** — a dual-filter pyramid bloom that finally looks better than my original.
  That's subjective, but I like it, and it's the default now. The classic 8-pass blur is still
  selectable. *(I also burned a ton of time on a phosphor-persistence replacement and they were
  all disappointing, so that one is still on the shelf.)*
- **Lunar Lander in-game artwork** — using my own disassembly, a Braze-style ROM patch draws the
  mission and status on screen, so you can tell what you're flying without giving up screen real
  estate to a bezel. Gated behind a dipswitch, on by default. **Absolutely not tested on a real
  PCB** and I doubt it'd survive there without serious tuning.
- **Controllers** — PS5 DualSense and PS4 DualShock 4 are remapped to the standard Xbox layout,
  and the system button chords (menu, exit, pause) work from any gamepad while generic sticks
  can't trigger them by accident. The same combo engine runs on Linux, so Steam Input's virtual
  pads get working chords too.
- **A Controller Guide screen** — a drawn controller showing the button layout, coin/start
  mapping and the chords. It appears once the first time a gamepad is detected, and any time
  after from **Y** in the game list or the CONTROLLER HELP menu entry.


<p align="center">
  <img src="images/llander_1.png" alt="Lunar Lander with the ROM-patched in-game artwork" width="49%">
  <img src="images/no_error.png" alt="Atari vector self-test — no Pokey error" width="49%">
</p>
<p align="center">
  <img src="images/help.png" alt="The Controller Guide screen" width="70%">
</p>

See [CHANGELOG.txt](CHANGELOG.txt) — the complete revival diary — for everything else.

## Features

- 🟢 **Phosphor vector glow** — bloom, beam falloff and per-vector intensity, tuned to look like
  a real CRT on a modern panel. Dual-filter pyramid by default, classic 8-pass blur optional.
- 🎨 **CRT monitor simulation** — separate color and monochrome shader chains with shadow mask,
  convergence, halation and scanline controls, plus `.png` scanline overlays for the raster games.
- ☀️ **Experimental HDR** — HDR10 output under Vulkan, with the brightest beams expanded to the
  display's peak. Off by default.
- 🎛️ **Live graphics tuning** — glow, line width, intensity and every monitor knob adjustable
  from the in-game menus, per game. The menu folds down to a strip while you adjust, so you tune
  against the game itself.
- 🗃️ **Three frontends** — CLASSIC, WHEEL and DECK, with video and snapshot previews, favorites,
  recently played games and MAME history.xml details.
- 🕹️ **Vector-first accuracy** — vector hardware is the primary focus here and is the most
  carefully emulated.
- 🎮 **Gamepads done properly** — every controller in SDL's gamepad database (Xbox,
  DualSense/DualShock 4 and hundreds more), Steam Input virtual pads, true analog sticks,
  per-device dead zone and calibration with a live readout, menu and GUI navigation, rumble,
  system button chords, and an on-screen controller guide. No SDL library: only its mapping data.
- 🖱️ **Multi-HID input** — per-device mice *and* keyboards with friendly names and path-stable
  assignments, routed per player. Built for multi-spinner and multi-trackball cabinets.
- 💡 **Cabinet lamp output** — start-button and player lamps driven through the keyboard LEDs.
- 🔊 **Custom multithreaded audio** — XAudio2 on Windows, a native PipeWire engine on Linux with
  ALSA as the fallback. Stereo, 5.1 surround and soundbar output modes, selectable audio filters,
  high-quality resampling, no crackle, no leaks.
- 🗣️ **Emulated sound boards** — a cycle-accurate POKEY, and the Sega G-80 speech board and
  Universal Sound Board emulated rather than played from samples.
- 🖼️ **MAME-style `.lay` artwork** — bezels, overlays and scanlines for the raster games. Vector artwork
  is also rendered via a different system.
- 🗂️ **C++ driver registry** — add or remove a game by adding or removing a single driver, no
  `driver.c` editing required.
- 🧩 **Split core** — the emulation core builds as its own library with no window, sound or input
  dependencies, which is what made the Linux port possible and what a bare-metal vector driver
  will eventually hang off.

<p align="center">
  <img src="images/settings_menu.png" alt="Live graphics tuning from the QUICK tab of the settings menu" width="70%">
</p>

## Platforms and renderers

| Platform | Status | Renderer | How you build it |
|---|---|---|---|
| **Windows 10/11 x64** | Primary | Vulkan (default) or OpenGL | `aae.sln` in Visual Studio 2022 |
| **Windows 7 x64** | Tested | OpenGL | see [Windows 7 build.txt](Windows%207%20build.txt) |
| **SteamOS** (Steam Deck / Steam Machine) | Primary Linux target | Vulkan | Flatpak — `scripts/linux/build-flatpak.sh` |
| **Desktop Linux** (x86_64 / aarch64) | Supported | Vulkan or OpenGL | `scripts/linux/build-linux.sh` |
| **Raspberry Pi 5** (aarch64) | Supported | **Vulkan only** | `scripts/linux/build-pi5.sh` |
| **Raspberry Pi 4** | Untested | Vulkan only, if the driver offers 1.3 | `scripts/linux/build-pi5.sh` |

### Which renderer you get

**Vulkan is the default.** The chain requires **Vulkan 1.3** and rejects anything lower — it is
built on two 1.3 core features, `dynamicRendering` and `synchronization2`, and there is
deliberately no 1.2 fallback path. If Vulkan can't initialize at all, AAE falls back to OpenGL
by itself.

**The OpenGL chain requires OpenGL 3.3** (its shaders are `#version 330 core`). Pick it
explicitly with `renderer=opengl` in `aae.ini`, from the VIDEO SETUP menu, or for a single launch
with `-renderer opengl`.

> **On the Raspberry Pi, Vulkan is not optional.** Mesa's `v3d` driver tops out around GL/GLES
> 3.1, so the OpenGL chain is not a slower fallback there — it's a non-starter. That is the entire
> reason the Vulkan chain exists. `v3dv` reached Vulkan 1.3 on the Pi 5 in the Mesa 24.x era; an
> older image reports 1.2 and AAE will exit with *"no suitable physical device"*. The fix is to
> update Mesa, not to patch AAE.

Pi performance came at a cost, and it's worth being honest about it: the new pyramid glow doesn't
look good on the Pi, the classic shader looks right but is far too expensive to run there, and the
B/W raster shader has to be disabled outright. It runs full speed, and that took three days of
revisions and a lot of concessions.

## Emulated games

**Vector games are the whole reason AAE exists.** Atari, Cinematronics and Sega vector classics —
Asteroids & Asteroids Deluxe, Tempest, Major Havoc, Battlezone, Red Baron, Gravitar, Space Duel,
Black Widow, Lunar Lander, Star Wars & The Empire Strikes Back, Aztarac, Cosmic Chasm, Star Castle,
Rip Off, Armor Attack, Warrior, Omega Race, Solar Quest, War of the Worlds, Space Fury, Zektor,
Tac/Scan, Star Trek, Eliminator, and many more.

### …and a few non-vector games, just for fun

Somewhere along the way the renderer grew a raster path, so a handful of **raster (non-vector)
games came along for the ride** — purely for fun, not the mission. Things like **Warlords,
Galaxian, Galaga, Bosconian, Pac-Man / Ms. / Jr. / Super Pac-Man, Millipede, Centipede,
Missile Command, Mappy, Dig Dug, Rally-X, Gyruss, Phoenix / Pleiads, Xevious** and Space Invaders,
complete with current MAME `.lay` artwork.

<p align="center">
  <img src="images/warlords.png" alt="Warlords — a non-vector game, just for fun" width="70%">
</p>

**162 games** are supported. Browse them inside the app — the frontend lists everything AAE
runs — or see [AAE All Games List.txt](x64/Release/AAE%20All%20Games%20List.txt).

## Building

> ROMs and BIOS files are **not** included — supply your own.

Everything in AAE resolves relative to the executable, so on every platform the binary is placed
in **`x64/Release/`**, beside `aae.ini`, `video.ini`, `roms/` and `artwork/`. It has to live with
its data.

### Windows

**Requirements:** **Visual Studio 2022** with the *Desktop development with C++* workload (MSVC
v143 toolset) and the **XAudio2 redistributable** NuGet package
(`Microsoft.XAudio2.Redist`, version **1.2.13**).
[How to install the NuGet package.](https://learn.microsoft.com/en-us/windows/win32/xaudio2/xaudio2-redistributable)

Open **`aae.sln`**, choose **Release | x64**, and build. The executable is produced at
`x64\Release\aae.exe`.

### Linux

The build is CMake + a C++17 compiler, and the script checks your prerequisites before it starts
and prints package names for your distro (apt, dnf, pacman or zypper):

```bash
bash scripts/linux/build-linux.sh
```

Add `--check` to run the prerequisite check without building. You'll need a C++ compiler, CMake,
and the **GL, GLEW, X11 and ALSA** development packages — all four are needed to link even for a
Vulkan-only run, because the GL chain is compiled in regardless and simply never called. On
Debian/Ubuntu:

```bash
sudo apt install build-essential cmake libgl1-mesa-dev libglew-dev libx11-dev libasound2-dev libvulkan1 vulkan-tools
```

The Vulkan **loader** is `dlopen`'d at runtime and never linked, and the Vulkan headers are
vendored in the tree, so no Vulkan `-dev` package is needed to build — only `libvulkan.so.1` to
*run* the Vulkan renderer. `glslc` is optional too: SPIR-V is architecture-independent, so the
prebuilt `.spv` files in `x64/Release/shaders/vk` work as-is, and glslc is only needed if you
intend to edit shaders.

Then:

```bash
cd x64/Release && ./aae asteroid
```

If it won't start, the log says why — `x64/Release/aae_log.txt`.

### SteamOS (Steam Deck / Steam Machine)

SteamOS gets a **Flatpak**, and it has to: a binary built on a normal dev box links against that
machine's glibc, which is newer than SteamOS's, so a copied executable dies before `main()`.
Flatpak compiles inside its own SDK, so the result depends only on the runtime.

The manifest and launcher live in [`packaging/flatpak/`](packaging/flatpak). Build a
single-file bundle with:

```bash
bash scripts/linux/build-flatpak.sh
```

That produces `aae.flatpak` in the repo root. On the target:

```bash
flatpak install --user aae.flatpak
```

#### Where the ROMs go on SteamOS

**Launch AAE once.** It creates these two folders for you, in your home directory where you can
actually find them:

```
/home/deck/AAE/roms         <- put your .zip rom sets here
/home/deck/AAE/artwork      <- put your .zip artwork here
```

That's `~/AAE/roms` and `~/AAE/artwork`. In the Steam Deck's file manager (Dolphin, in Desktop
Mode) it's **Home → AAE → roms**. Drop the zips straight in — no renaming, no unzipping, no
rebuilding the Flatpak, and no path to set in `aae.ini`. Restart AAE and the new games appear in
the list.

You can add ROMs with a file manager, or over the network from another machine:

```bash
scp mygame.zip deck@steamdeck.local:~/AAE/roms/
```

A ROM you put there always wins over one shipped inside the bundle with the same name, so a better
dump can simply be dropped on top.

> **Keeping your collection somewhere else** — an SD card, say? Set `mame_rom_path` and
> `mame_artwork_path` in `aae.ini` to an absolute path. The sandbox is already allowed to read
> your home directory and `/run/media` (SD cards, USB). Anywhere else needs one command:
> `flatpak override --user --filesystem=/your/path:ro io.github.tcottrill.AAE`

Settings, high scores, NVRAM, per-game configs and screenshots live separately, in the app's own
data directory. That split is deliberate: `flatpak uninstall --delete-data` resets your settings
and **leaves `~/AAE` and your ROM collection completely alone.**

> The data module packages whatever is sitting in `x64/Release` — including `roms/`, `artwork/`
> and `samples/`. That makes the resulting bundle a private artifact for your own hardware, not
> something to hand out. It's a separate module precisely so it's obvious what comes out first.

### Raspberry Pi 5

Build **on the Pi** — natively, not cross-compiled and not copied from another machine:

```bash
bash scripts/linux/build-pi5.sh
```

`--check` runs the prerequisite check alone, and `--with-tools` also builds `aae_inputtest`. The
script treats **Vulkan 1.3 as a hard requirement** and tells you exactly which check failed,
because on this hardware a missing 1.3 means no working renderer at all — see
[the renderer note above](#which-renderer-you-get).

Raspberry Pi 4 is not something I've tested. The same script should work if your Mesa reports
Vulkan 1.3; if it reports 1.2, it won't run.

### Developer tools

Three extra CMake targets, none of them built by default:

| Target | What it's for |
|---|---|
| `aae_headless` | Runs the emulation core with no window, sound or input — used to verify emulation output matches across platforms. |
| `aae_inputtest` | Prints every input state change. `--leds` walks the lamp sequence so you can answer "do the LEDs work here" without launching a game. |
| `aae_audiotest` | Audio back-end exercise. Requires ALSA headers. |

## Running

| | |
|---|---|
| Launch a game directly | `aae asteroid` |
| Force a renderer for one launch | `aae asteroid -renderer opengl` |
| Release the mouse | **F9** (click to recapture) |
| Controller guide | **Y** in the game list, or the CONTROLLER HELP menu entry |
| Choose a frontend | FRONTEND STYLE in the menu: CLASSIC, WHEEL or DECK |
| Turn on HDR | VIDEO tab of the menu (Vulkan, HDR display) |
| Everything else | `aae.ini`, or the in-game menus |

Cabinet lamp output needs a little help from the OS: on **Windows 11**, since the July 2026
security updates, **AAE has to run as Administrator** for the keyboard LEDs to work — see the note
at the top of this page. On **Linux** your user may need to be in the `input` group.

## Documentation

- [AAE Command Line Options.txt](AAE%20Command%20Line%20Options.txt)
- [AAE Configuration Options.txt](AAE%20Configuration%20Options.txt)
- [AAE Controller Guide.txt](AAE%20Controller%20Guide.txt)
- [New This Release.txt](x64/Release/New%20This%20Release.txt) — everything in release 2.5
- [RENDERING_TUNING.md](RENDERING_TUNING.md) — the graphics knobs and what they do
- [CHANGELOG.txt](CHANGELOG.txt) — the complete revival diary
- [Build Notes.txt](Build%20Notes.txt) · [Windows 7 build.txt](Windows%207%20build.txt)

## Acknowledgements

- **The M.A.M.E (TM) Team** — AAE is based on early MAME (0.29–.90), and all MAME code used in this
  project **remains the copyright of the MAME team and the original authors**. I thank everyone who
  has worked on MAME and I am in awe of all that they have created.
- **Aaron Giles** — the Cinematronics `ccpu` core: the one MAME CPU core kept on purpose, because
  it is a work of art.
- **CPU & sound lineage** — John Butler's 6809 (since replaced by a clean-room core), the Musashi
  68000 (since replaced by a clean-room 68000), Mike Chambers' 8080 (base for the
  8085A core), and MAME sound references for the AY-3-8910, POKEY, and TMS36xx.
- **Clay Cowgill** — homebrew vector games (Tempest Tubes, Battlezone Plus, and more).
- Recent work was assisted by **Claude Code, ChatGPT, and Gemini**.

## Contributors

- **[Tim Cottrill](https://github.com/tcottrill)** ([@tcottrill](https://github.com/tcottrill)) — author & maintainer.
- **Claude Code** (Anthropic — Claude Opus 4.8) — branding & docs.

## License

AAE is licensed under the **GNU General Public License v3.0** — see [COPYING](COPYING).

The GPL covers **AAE's own source only**. It grants no rights to any arcade BIOS or game ROMs, and
it does not cover the **MAME-derived portions** of the code, which remain the copyright of the MAME
team and the original authors. You are responsible for the legality of any ROM images you use.

*This is an independent, non-commercial, archival project and is not affiliated with or endorsed by
any rights holder. MAME is a trademark of its respective owners.*
