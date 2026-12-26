# AntBox

A shared toolkit for statically recompiling original Xbox games into native programs. The
game's x86 code becomes C and runs natively, and the Xbox kernel is replaced by native code.
The graphics and sound chips and USB pads the game's libraries talk to are still simulated
in software.

**AntBox is a fork of the `takedawn` branch of
[xenophobentx/xboxrecomp](https://github.com/xenophobentx/xboxrecomp/tree/takedawn), the
toolkit of [Takedawn](https://github.com/xenophobentx/takedawn).** GitHub doesn't show that
link because this repository started fresh, so it's stated here; see
[Credits and license](#credits-and-license) for the full line of projects.

## Development stage

**Alpha.** AntBox is under heavy development and changes every day. No game built on it has been
played through to the end. Use it to experiment, not to play.

How it's tested:
- **Before each release,** every port that uses AntBox is built against it and its scripted smoke
  route is run automatically: Linux, Vulkan, NVIDIA and AMD GPUs.
- **Renderers:** about 1,800 checks compare the renderers against frames captured on a real Xbox
  (`tests/hw_goldens`), plus unit tests for the kernel, audio, USB, the translator and the tools.
- **Windows:** a small test program with no game code, built with `tools/ci/win.sh`, runs on
  Windows 11 with an NVIDIA card: software drawing gives the same pictures as on Linux, Vulkan
  draws, and its window opens. Sound, controllers and the settings menu haven't been tried there,
  and no game has been built or run on Windows.
- **Not tested:** macOS and Android builds. The xboxrecomp code for them is still here, but
  nobody builds or tests it.

## Games

AntBox contains no game. Each port lives in its own repository and needs your own copy of the game.

| Game | How far it gets | How it's been tested | Not yet tested or known broken |
|---|---|---|---|
| [Wreckless: The Yakuza Missions](https://github.com/AntAir267/wreckless-recomp) | Playable through the first missions | Missions A-1, A-2 and B-1 played by hand (NVIDIA and AMD); scripted title, demo and mission drive on every AntBox update | Not played to the end; one cutscene ends at once; rarely, sound stops |
| [Double-S.T.E.A.L 2: Second Clash](https://github.com/AntAir267/double-steal-2-recompiled) | Menus, demo and mission 1 play | Mission 1 by hand on an AMD handheld PC and a Steam Deck; scripted mission 1 drive | Most missions untested; never finished |
| MechAssault 2: Lone Wolf | Mission 1 plays | Scripted 4-minute run into Mission 1, NVIDIA and AMD; nine loads in one session (AMD) | Later missions unseen; split screen not tried with two real controllers |
| [Test Drive: Eve of Destruction](https://github.com/AntAir267/eve-of-destruction-recomp) | Menus into a race; a career event, saved and loaded | Scripted drive into a race on NVIDIA and AMD; a career event driven by the game's own AI, then save, restart and load (NVIDIA) | Later events unseen; not played by hand |
| Test Drive (2002) | Menus into a Quick Race, to the results screen | Scripted races, four in a row; front-end soak test | Underground mode mostly unseen; not played by hand |
| Mercenaries: Playground of Destruction | Menus into the first level; the player walks | Scripted run on NVIDIA, AMD and a Steam Deck | Later levels unseen; not played by hand |
| BLACK | Mission 1 loads and draws | Scripted 8-minute run | Moving and shooting not tried |
| Maximum Chase | Reaches stage 1 gameplay | Scripted logos and title; gameplay by hand on one PC | Later stages unseen; sound unchecked |
| [Midtown Madness 3](https://github.com/AntAir267/mm3-antbox) | Title screen | Early test runs only | Nearly everything |

Each port's own README has the details. A game without a link has no public repository yet.

There are no game files, executables or generated code from a game here.

## What's different from xboxrecomp

- **A native Vulkan renderer** (`src/nvr`). It's new and off by default. Choose it with
  `RECOMP_PB_BACKEND=native` or the `graphics.renderer` setting. It keeps render targets
  on the GPU where the existing Vulkan backend copies them back to guest memory. HDR,
  texture upscaling and registered decal depth offsets aren't ported yet.
- **Frame capture and replay** (`src/nvr/nvr_capture.c`, `tools/nvr_replay`). Record a run,
  then replay it through either renderer without the game and compare frames pixel by pixel.
- **Lifter and runtime fixes** found on these games, such as `fld` and `fstp` of 80-bit
  reals, which C library trigonometry depends on.

## Platforms

| Platform | Status here |
|---|---|
| Linux, Vulkan | What these ports run on: current NVIDIA and AMD (RADV) GPUs |
| Windows | A test program runs, with Vulkan; no game built yet |
| macOS, Android, other backends | Code from xboxrecomp, which we don't build or test |

## Building

AntBox is a library: the executable lives in your game's own project, which starts from
`templates/new-game`. The pipeline (XBE parsing, disassembly, lifting to C) needs Python
3.10+ and `capstone`. The build needs CMake, Clang or GCC, SDL2, the Vulkan headers and
glslang; without the last two, CMake quietly leaves the Vulkan backends out.

```bash
git clone https://github.com/AntAir267/antbox.git
```

A project builds with `-DXBOXRECOMP_DIR=<path to antbox>` once its game has been lifted to C,
so there's nothing to run until you've done that. [Getting Started](docs/GETTING_STARTED.md)
walks through a whole game. Set `RECOMP_PB_BACKEND=vulkan` to draw with Vulkan, since a
new project doesn't choose a backend by itself.

## Documentation

- [Getting Started](docs/GETTING_STARTED.md)
- [Pipeline](docs/pipeline), [runtime](docs/runtime), [formats](docs/formats) and
  [technical notes](docs/technical)
- [Input](src/input/README.md)
- [xboxrecomp's README](docs/UPSTREAM-README.md), with its architecture, pipeline and
  full changelog

## How changes get here

This repository's history starts at its first public commit. Work happens in a private
repository, and each release is copied here after it passes the checks of the games above.

## Credits and license

AntBox is built on [sp00nznet/xboxrecomp](https://github.com/sp00nznet/xboxrecomp), through
[apexJCL/xboxrecomp](https://github.com/apexJCL/xboxrecomp) and the `takedawn` branch of
[xenophobentx/xboxrecomp](https://github.com/xenophobentx/xboxrecomp), the toolkit of
[Takedawn](https://github.com/xenophobentx/takedawn). [CONTRIBUTORS.md](CONTRIBUTORS.md)
records who did what upstream.

The toolkit is [MIT licensed](LICENSE). A few third-party parts carry their own licences (the
BSD-3-Clause ADPCM decoder, the XbSymbolDatabase data under the ODbL, AMD's MIT FSR 1 in the
upscalers): see [NOTICE](NOTICE) and [LICENSES](LICENSES). Nothing is under the LGPL: the code
once taken from xemu has been rewritten in AntBox's own code, and the LGPL upscaler shaders were
replaced by FSR 1.
