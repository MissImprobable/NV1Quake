# nv1Quake

**Quake on the NVIDIA NV1.**

This is a fork of [id Software's Quake GPL source release](https://github.com/id-Software/Quake)
that ports GLQuake to the NVIDIA NV1 (Diamond Edge 3D / SGS-Thomson STG2000) - the
1995 accelerator that drew *quadratic patches* instead of triangles, had no depth
buffer, and streamed every texel from the CPU.

**It runs on a real NV1.** The Windows 95/98 build has been played on a Diamond
Edge 3D, thanks to [Łukasz Zmysło (ZMASLO)](https://github.com/ZMASLO), who got it
working on the actual card and then made it about 2.5 times faster. See
[On real hardware](#on-real-hardware).

id's original source is still here (`WinQuake/`, `QW/`, `qw-qc/`). The port itself
lives in [`NV1Quake/`](NV1Quake/).

> **The NVIDIA NV1 SDK (1.50) is required to compile this.** It is NVIDIA's, it is
> not included in this repository, and none of the builds will compile without it.
> You also need Quake's game data to run the result. See [Building](#building).

## What we did

- **A renderer written against the real NVLIB 1.50 API.** No depth buffer, so the
  BSP is drawn back-to-front (painter's algorithm), after a near-to-far pass that
  drops whatever is hidden; lightmaps collapse to per-vertex light, folded into
  the texels by the CPU; world, models, sprites, particles, sky and water are all
  drawn as quadratic patches with the CPU resampling textures into the grid the
  chip expects.
- **`nvsoft`, a software NV1.** A software implementation of the same NVLIB
  entry points that emulates NV1 semantics, so the port can be built, run and
  iterated on a modern PC (about 85 fps on `demo1` at 640x400).
- **A Windows 95 build** (`build-nv1.bat`) linking NVIDIA's real `nvlib.lib` with
  Open Watcom, including the shims needed to mix NVIDIA's Microsoft-built library
  into a Watcom link.
- **A DOS build** (`build-dos.bat`) against `nvlibdos.lib` + `nvrm.lib` + DOS4GW.
- **Almost no changes to id's code.** The port compiles id's files from `WinQuake/`
  and adapts around them. The only edits are diagnostic logging hooks in four
  files (`common.c`, `host.c`, `sys_win.c`, `zone.c`), which do nothing in a stock
  Quake build. The only things removed from id's release are prebuilt binaries and
  IDE leftovers.
- All of it is period-correct ANSI C with no modern CRT or Win32, because the
  target is Windows 95 and DOS.

## Status

| Build | Output | State |
|---|---|---|
| Software NV1 (Windows 11) | `nv1quake.exe` | Works, playable |
| Real NV1, Windows 95/98 | `nv1q95.exe` | **Runs on a real NV1**, playable; tested on Windows 98 SE |
| Real NV1, DOS | `nv1qdos.exe` | Starts on a real machine, but v0.12 stopped while switching video mode; not retested since |

Known problems: the first-person weapon models still look wrong, textures swim
(partly authentic NV1 behaviour), water is opaque, and sound can hang the Windows
95/98 build at start-up (run it with `-nosound` if so).
[`ISSUES.md`](ISSUES.md) is the full list with next steps and
[`CHANGELOG.md`](CHANGELOG.md) is the design record: what the hardware is, what
was designed around it, and what went wrong along the way.

## On real hardware

All of this is [Łukasz Zmysło's work](https://github.com/MissImprobable/NV1Quake/pull/1),
tested on his own machine: Windows 98 SE, Pentium 200 MMX, and a Diamond Edge 3D
with 1 MB of video memory, at 640x400 in 16-bit colour, double buffered.

Frame rates on the map `start`, measured on the card with the built-in benchmark:

| Step | FPS |
|---|---|
| First working build | 5.3 |
| Clip only where needed, cheaper float-to-int conversion | 8.0 |
| 8-bit textures with a light and palette lookup table | 9.7 |
| Model vertices processed once, triangle pairs drawn as one patch, 3D view kept above the status bar | 11.6 |
| Hidden surfaces skipped | about 12.4 |
| Lit wall textures cached | 13.1 |

Press **F8** in the game to see what the chip is really drawing: textures, then
every patch as a coloured quad, then only the patch edges.

What the real card taught us, for anyone else writing NV1 code:

- `NVLIB_DrawImage` does not scale. It copies texels 1:1, and the destination size
  only crops.
- The "beta clamp" is a minimum brightness, not an opacity.
- Lighting through the chip's beta blending left the 3D view black, so light is
  folded into the texels before they are sent.
- Transparent images and rectangles must be set up as ARGB1555, or their
  transparent areas are drawn solid.
- Open Watcom needs `-ei` so that enums are int-sized, because Quake reads
  structures containing enums straight from `.mdl` and `.spr` files.

The benchmark, profiler, test card and tuning settings are described in
[`NV1Quake/README.md`](NV1Quake/README.md#tuning).

## Building

You supply two things this repo does not contain:

1. **The NVIDIA NV1 SDK 1.50 - required to compile, every build.** Unpack it as
   `NV1/` in the repo root (so that `NV1/NV/SDK/INC` and `NV1/NV/SDK/LIB` exist).
   Even the software-emulated build includes NVIDIA's headers, and the hardware
   builds link NVIDIA's `nvlib.lib`, `nvlibdos.lib` and `nvrm.lib`. It is
   NVIDIA's and is not redistributed here.
2. **Quake's game data**, `id1/PAK0.PAK` (and `PAK1.PAK` for the registered game).
   The shareware data is freely redistributable; the registered data is not.

Then, from `NV1Quake/`:

    build.bat        software NV1, MSVC
    build-nv1.bat    real NV1, Windows 95, Open Watcom 2.0
    build-dos.bat    real NV1, DOS4GW, Open Watcom 2.0

See [`NV1Quake/README.md`](NV1Quake/README.md) for layout and run options.

## Installers

Installers for all three builds (Inno for the emulated build, and Win95 and DOS installers for the
real-hardware builds) are generated by [`NV1Quake/installers/`](NV1Quake/installers/README.md). They
contain no Quake game data and carry the GPL text, a notice and the source offer.

## Licence

Quake's source is released under the GNU General Public License (see
[`gnu.txt`](gnu.txt)), and this port, being derived from it, is too. The NVIDIA SDK
and the game data are not part of this repository and carry their own terms.

## Thanks

Huge thanks to:

- [**Łukasz Zmysło (ZMASLO)**](https://github.com/ZMASLO), who got nv1Quake running
  on a real NV1 for the first time, made it about 2.5 times faster, added the F8
  view, and kindly sent all of it back to this project;
- **everyone at id Software**, for Quake, and for releasing the source so that
  things like this can exist;
- **NVIDIA**, for the NV1 and for shipping an SDK with enough source in it to work
  out how the chip really behaves;
- **the Quake community**, who have kept this game alive and understood for
  nearly thirty years;
- **the retro gaming community**, for preserving hardware, drivers and
  knowledge that would otherwise be lost;
- and [**Carcenomy**](https://www.twitch.tv/carcenomy), for buying an NV1 - which
  is what inspired these builds in the first place.
