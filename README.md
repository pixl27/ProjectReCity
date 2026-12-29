<div align="center">

<img src="assets/logo.svg" alt="Project ReCity logo" width="160">

# Project ReCity

**GTA VI on your PC, from the copy you already own, built for frame generation that feels right on a mid-range PC.**

[![CI](https://github.com/pixl27/ProjectReCity/actions/workflows/ci.yml/badge.svg)](https://github.com/pixl27/ProjectReCity/actions/workflows/ci.yml)
[![No game data](https://github.com/pixl27/ProjectReCity/actions/workflows/no-game-data.yml/badge.svg)](https://github.com/pixl27/ProjectReCity/actions/workflows/no-game-data.yml)
![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue)
![Latest: 2026.12.29](https://img.shields.io/badge/latest-2026.12.29-brightgreen)

[Download](#download) · [Tested on](#tested-on) · [Install](#install) · [The launcher](#the-launcher) ·
[What's new](#whats-new-in-20261229) · [The recompilation](#the-recompilation-toolchain)

</div>

---

Project ReCity plays today through **[ReCity](https://github.com/pixl27/recity)**, our fork of
[LarpCity (`larp`)](https://github.com/larpcity/larp) that runs your own copy of the Xbox Series build of GTA VI on
Windows. Its focus is **frame generation that feels right on a mid-range PC**: even frame pacing, lower latency and
fewer artifacts, rather than a bigger number on the fps counter. It comes with a launcher that sets the game up,
keeps track of your sessions and screenshots, and updates itself.

**No game files are included or downloaded.** You need your own copy of the game (the folder that contains
`game_scarlett_master.exe`). This project is not affiliated with or endorsed by the game's developer or publisher.

## Built for frame generation

- **Two engines.** larp, which translates every graphics call of the console, or
  [Hustler](https://git.gtahub.st/pixl27/CoinTosser), CoinTosser's renderer written for the PC with ReCity's frame
  generator, Reflex and pacing inside: about 29.5 game fps driving against 22.5 for larp.
- **ReCity's own frame generator (MVFG)**, 2x to 4x on any DirectX 12 card: its pictures keep 75-99 % of the
  game's detail when driving (XeSS-FG 53-79 %), no flickering shadow under the car, and 1.5 ms of card per game
  picture at 3x (XeSS-FG 2.05 ms). Pictures are shown on the game's own clock.
- **DLSS and XeSS frame generation on RTX 20/30 cards**, 2x to 4x, and FSR frame generation on any card.
  *Auto* picks 4x when the game drops under ~20 fps and 3x above ~24.5; switching between them caused no hitch
  that could be measured.
- **Frame pacing fix.** With VSync off, generated frames used to arrive in bursts. larp now spaces them itself:
  84-87 % of frame gaps land within 3 ms of the ideal.
- **Lower frame-generation latency.** Frame generation could leave a whole frame queued on the GPU. ReCity reads
  the controller later, so the GPU keeps only ~12 ms of work ahead (*Reduced*, the default) or ~8 ms (*Minimal*).
- **Reflex 2 Frame Warp without edge artifacts.** The game renders a margin outside the screen, so turning shows
  real pixels at the edge instead of a smeared strip.
- **DLSS Ray Reconstruction** (`LARP_RR=1`, on in the release's `launcher.json`), with the camera of the right frame.
- **Rain fix.** Rain actually falls, and DLSS no longer erases the streaks (preset M).

## Tested on

Every figure here was measured on one PC. Your results depend on your hardware.

| | |
|---|---|
| CPU | AMD Ryzen 5 5500 |
| GPU | NVIDIA RTX 3060 Ti (8 GB) |
| RAM | 16 GB |
| Display | 1080p, 100 Hz, VSync off |
| Settings | DLSS Quality, XeSS frame generation (Auto), Reflex Boost, streaming memory 3000 MB; the rows of 25/12 with DLSS preset M, ReCity's generator and 3500 MB |

| Measure | Result |
|---|---|
| Game frame rate, walking around the city | roughly 20-25 fps |
| Frames shown with frame generation (3x / 4x) | about 60-85 per second |
| Controller to screen, median, XeSS 3x, walking | ~122 ms *Normal* → ~105 ms *Reduced* → ~97 ms *Minimal* (about 1 ms more per frame) |
| Generated frame gaps within 3 ms of ideal (VSync off) | 84-87 % |
| Camera lag when turning, with Frame Warp | about 47 % less, no measurable fps loss |
| Frames of 60 ms or more while travelling fast | 12 and 18 → none (two alternated pairs of runs); 99th percentile 17.9 → 15.8 ms |
| Freeze when the world appears | 0.85 s → 0.35 s on average, no white flash |
| Game frame rate driving, no frame generation | larp ~22.5 fps, Hustler ~29.5 fps |
| Hustler on foot in the street, ReCity's generator | 33-37 game fps, about 108 pictures shown per second |
| Profile-guided build (larp), standing and on foot | 24.8 → 26.0 game fps (+4.6 %), driving level |
| Generated pictures within 3 ms of the game's step (ReCity's generator) | 64-72 % → 89-93 %, for 4-6 ms more delay |

Frame generation makes the game smooth and responsive for its base frame rate, but that base is still the limit:
with larp the game does not reach a native 30 fps on this hardware; with Hustler it is close to it when driving
and above it on foot.

## Download

**[ReCity 2026.12.29](https://github.com/pixl27/ProjectReCity/releases/latest)**: get
`ReCity-2026.12.29-windows.zip` from this repository's Releases, or from
[pixl27/recity](https://github.com/pixl27/recity/releases) (mirror:
[git.gtahub.st/pixl27/recity](https://git.gtahub.st/pixl27/recity/releases), in three parts). Each release lists the
SHA-256 of its zip and of `larp\ReCityGame.exe`.

## What's new in 2026.12.29

The release is now the build played on 29/12, file for file:

- **Hustler** `hustler_game.dll` de973b82, built from [CoinTosser's `main`](https://git.gtahub.st/pixl27/CoinTosser)
  (c0ec2077): the fixes of 26-28/12 to ReCity's frame generator inside it (ghosting, blur, glass, the shadows round
  the character and of the driven car) and chosen ideas of the Darner and Tequila forks, each behind a `LARP_...`
  switch and credited in its commit.
- **Two new mods in `mods\`**: [Carnage](https://github.com/pixl27/Carnage) (finishers, dismemberment, blood,
  slow motion; launcher card *Violence*) and [PaxPayne](https://github.com/pixl27/PaxPayne) (shoot dodges, bullet
  time).
- **Ray Reconstruction on** in the release's `launcher.json`, as played.

Not checked on another PC; Carnage and PaxPayne not through whole story missions or long sessions yet.

## What's new in 2026.12.25.2

- **Hustler in the zip, and the default engine.** Its tools are in `hustler\bin` (built from
  [CoinTosser's `main`](https://git.gtahub.st/pixl27/CoinTosser)). At the first Play the launcher prepares it from
  your own copy of the game, once: the game's PC program, then its graphics programs (about 11 minutes on a
  Ryzen 5 5500, progress in the status line). No `PLAY.cmd`, nothing to download: the Microsoft and NVIDIA files
  come from the `larp\` folder. larp stays in *Settings › Engine*.

## What's new in 2026.12.25

- **Hustler as a second engine**, chosen in the launcher (Settings › Performance › *Engine*). ReCity's frame
  generator, Reflex and pacing are ported into it, and its stutter of every session is fixed (NVIDIA's shader
  cache was turned off: worst gap when driving 70-1,294 ms → 21-82 ms). Hustler is not in the zip: get the
  `recity` branch of [pixl27/CoinTosser](https://git.gtahub.st/pixl27/CoinTosser), put it in `hustler\` next to
  `ReCity.exe` and run its `PLAY.cmd` once (about 20 minutes: it makes its programs from your copy).
- **ReCity's own frame generator**, *larp* in the launcher: sharper when driving, the shadow under the car no
  longer flickers (ground blocks in the wrong light 4.9 % → 0.3 %).
- **Faster build** (profile-guided) of larp: +4.6 % standing and on foot.
- **DLSS model** in the launcher: *Sharp* (preset M, the default), *Fast* (K) or Ray Reconstruction. One standing
  scene: RR 26.2, M 27.8, K 29.3 game fps.
- **Motion blur switch**, **120 fps cap** and a **3500 MB streaming budget** in the launcher.

Not checked yet: a long session with these settings.

## What's new in 2026.12.24

- **Long frames while travelling fast are gone** in the flights measured, and the world appears with a shorter
  freeze (see [Tested on](#tested-on)).
- **DLSS Ray Reconstruction** (INT8, *Mixed*), `nvngx_dlssd.dll` included.
- **About 350 MB less video memory** for the title's small buffers.
- **Fixes and translator work from vodka 0.7.3 to 0.9.0 and larp-more-better 0.8.0**, adapted to this engine.
- **Frame rate cap** set by `LARP_FRAME_RATE` in `launcher.json` (120 by default).
- **Launcher**: a *Mods* card with the switches of [StreetLaw](https://github.com/pixl27/StreetLaw), an
  experimental police mod that now ships in `mods\`.

Not checked yet: dense city, driving and night with these changes, and reflections by eye. The shader translator
changed, so the first start after an update compiles the shaders again. Updating with the launcher keeps your
`launcher.json`: copy the new `LARP_RR`, `LARP_FRAME_RATE` and `LARP_SECONDARY_MIP_BIAS` lines from the zip's.

## Install

1. Install the [.NET 9 Desktop Runtime (x64)](https://dotnet.microsoft.com/download/dotnet/9.0) if you don't have it.
2. Extract the zip to a folder of your own, not inside the game folder, on a drive with free space: the shader
   cache is written to `cache\` next to the launcher.
3. Run `ReCity.exe`. The first time, it asks for your game folder and remembers it.
4. Press **Play**. The first start compiles shaders and takes a while; later starts reuse `cache\`.

## The launcher

| Page | What it does |
|---|---|
| **Play** | Start the game, see whether everything it needs is in place, your play time and latest screenshots. The banner shows the artwork that ships with your copy of the game and your own screenshots. |
| **Screenshots** | Press **F12** while playing to save a screenshot (the launcher must stay open). Browse, copy, open or delete them. Xbox Game Bar captures of the game show up too. |
| **Sessions** | Every session with its length and the settings it used, totals, and a chart of the last 14 days. |
| **Settings** | Frame rate, frame generation (FSR, DLSS, XeSS), upscaler, resolution, NVIDIA Reflex and Frame Warp, world density, controllers, the NVIDIA shader heap, mods, and your game folder. |
| **Updates** | Checks GitHub for a new release, downloads it, checks its SHA-256 and installs it. Your settings, saves, shader cache, screenshots and session history are kept. |

In game: **F12** screenshot · **F9** performance panel · **F10** larp's settings menu · **F7** first-person view ·
**Alt+Enter** full screen.

## What's in the release

| Path | Contents |
|---|---|
| `ReCity.exe`, `launcher.json` | The launcher and its settings (`Env` holds `LARP_*` switches passed to the game). |
| `larp\` | `ReCityGame.exe` (larp), DLSS and Ray Reconstruction, FSR, the D3D12 runtime, SDL3, replacement shaders. |
| `larp\dlssg_sm86\`, `winmm.dll`, `dlssg_sm86.ini` | DLSS and XeSS frame generation on RTX 20 and 30 cards (third-party). |
| `mods\` | VarIable Weather (third-party) and StreetLaw 0.1.0. Delete a mod's `.dll` to turn it off. |

Folders created next to the launcher: `data\` (saves, `settings.ini`), `cache\`, `logs\`, `screenshots\`.

## Caveats

- The first start compiles shaders and takes a while.
- Tuned and tested on NVIDIA; AMD is untested.
- Frame Warp's margin assumes a 16:9 screen.
- The frame-generation proxy (`dlssg_sm86`) and the weather mod are third-party; StreetLaw is experimental.
- Hustler needs Microsoft's [Visual C++ runtime](https://aka.ms/vs/17/release/vc_redist.x64.exe), and its keys are
  its own (`hustler\bin\bindings.ini`, F10 › Controls in the game).

Feedback and logs are welcome, especially from other graphics cards.

## Build ReCity from source

ReCity's source is in [pixl27/recity](https://github.com/pixl27/recity):

```powershell
cargo build --release -p larp                                   # larp.exe, shipped as larp\ReCityGame.exe
dotnet publish tools/launcher -c Release -r win-x64 --self-contained false -p:PublishSingleFile=true
```

---

## The recompilation toolchain

This repository also holds the long-term project: a static recompilation of the Xbox Series build (v1.0.2.1) into
a native Windows program with a Vulkan renderer, built on your PC from your copy. **It does not boot the game yet**;
ReCity above is how to play today.

The game's x86-64 code is loaded like a Windows program with the console's system libraries swapped for shims;
every RDNA2 GPU program is translated to SPIR-V (26,503 of 26,503, all passing `spirv-val`), and the console's
Direct3D 12 is being rebuilt on Vulkan. Models, textures and audio are exported from your own package.

```powershell
git clone --recursive https://github.com/pixl27/ProjectReCity
cd ProjectReCity
.\Build.bat
```

It needs your own copy of the package, about 400 GB of scratch space and the tools listed in
[docs/BUILDING.md](docs/BUILDING.md). The state of each part, with its evidence, is in [ROADMAP.md](ROADMAP.md);
the changes in [CHANGELOG.md](CHANGELOG.md).

> [!WARNING]
> **Project ReCity contains no game files, no keys and no executable, and it will not tell you how to obtain
> them.** It only reads a package whose files are already plain on disk; it does not decrypt anything or bypass any
> protection. What it generates comes from *your* copy: keep it to yourself.

To help: pick something from [ROADMAP.md](ROADMAP.md), claim it in
[issue #1](https://github.com/pixl27/ProjectReCity/issues/1) and read [CONTRIBUTING.md](CONTRIBUTING.md) (and
[AGENTS.md](AGENTS.md) if an AI helps you). Never attach game files, extracted assets or generated shaders to an
issue or pull request.

## Credits and license

Project ReCity and ReCity are maintained by [pixl27](https://github.com/pixl27). Free software under the
**GNU General Public License v3.0 or later**; see [LICENSE](LICENSE). Third-party code keeps its own license.

Built on:

- **ReCity**: a fork of [LarpCity](https://github.com/larpcity/larp), with code adapted from vodka
  (`skuza-oss/vodka`) and [larp-more-better](https://git.gtahub.st/larp-more-better/larp-more-better)
  (GPL-3.0-or-later). The Hustler engine it can start is CoinTosser's (GPL-3.0-or-later); ReCity's changes to it
  are in [pixl27/CoinTosser](https://git.gtahub.st/pixl27/CoinTosser).
- **The recompilation toolchain**: derived from Leonida (GPL-3.0-or-later), modified since 2026-11-22;
  [CHANGELOG.md](CHANGELOG.md) lists the changes. Leonida's history up to `2d53a80` is merged here (it is `8678255`
  here: a Microsoft SDK cache committed by mistake was removed from the history), taken from
  [GTA6-PC-Port-Archive](https://github.com/Guernica4u/GTA6-PC-Port-Archive).
- [xcl](https://github.com/ivall/xcl) ships in [`ports/xcl`](ports/README.md) as a **separate program** under
  **GPL-2.0-only**; the project's own files contain none of its code.
- [rpf9-explorer](https://github.com/breadbbbb/rpf9-explorer) (asset decoders), [Mesa](https://gitlab.freedesktop.org/mesa/mesa)
  (MIT, GFX10 descriptor layout and reference rules), [libHttpClient](https://github.com/microsoft/libHttpClient)
  (MIT, XTaskQueue/XAsync), [LLVM](https://llvm.org/) and [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools).

Grand Theft Auto and all related names are trademarks of their owners. This project is not affiliated with or
endorsed by them.
