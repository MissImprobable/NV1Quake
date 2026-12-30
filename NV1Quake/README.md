# nv1Quake

GLQuake ported to the NVIDIA NV1 / Diamond Edge 3D / SGS-Thomson STG2000,
against the NVIDIA SDK 1.50 in `../NV1`.

The NV1 has no depth buffer, no transform hardware, no multitexture and no
triangle primitive. It draws **quadratic patches**: nine integer screen-space
control points, with the CPU streaming a power-of-two grid of texels at it. A
primitive costs its texel count and nothing else — how large it lands on screen
is irrelevant. Everything in this renderer follows from those facts.

See `../CHANGELOG.md` for the full design record.

## Building

    build.bat        -> nv1quake.exe   software NV1, runs on a modern PC
    build-nv1.bat    -> nv1q95.exe     real NV1 hardware, Windows 95/98
    build-dos.bat    -> nv1qdos.exe    real NV1 hardware, DOS4GW

The first uses MSVC and links `nvsoft/`. The other two use **Open Watcom** and
link NVIDIA's shipped libraries — no emulator in them at all. Watcom because a
modern MSVC binary cannot run on Windows 95, and because the SDK ships Watcom
flavours of its import libraries.

All are 32-bit x86 ANSI C on plain command lines. `nv1q95.exe` is verified as
an i386 PE, Windows GUI subsystem, subsystem version 4.0, statically linked
runtime, importing `NVAPI.DLL` and `NVVIDMOD.DLL`.

Installers exist for all three builds (emulated, Windows 95, DOS) - see
`installers\README.md`.

## Running

Needs `id1/PAK0.PAK` (and `PAK1.PAK` for registered) under the base directory:

    nv1quake.exe -basedir X:\repos\Quake -window

## Layout

| Path | What it is |
|---|---|
| `src/` | the port: video, 2D, transform/submission, world, models, sky/water |
| `src/nv1quake.h` | the NV1 renderer interface |
| `src/GL/` | type-only shim so id's `glquake.h` still compiles (see below) |
| `nvsoft/` | **phase 1 only** — software NV1, emulates the chip |

The port compiles ~40 shared files straight out of `WinQuake/`. The only edits
there are the `NV1_DIAG` logging hooks in `common.c`, `host.c`, `sys_win.c` and
`zone.c`; nothing under `QW/`, `qw-qc/` or `NV1/` is modified.

### Why `src/GL/gl.h` exists

`quakedef.h` reaches the renderer interface with a quoted
`#include "glquake.h"`, and MSVC resolves quoted includes relative to the
*including* file — `WinQuake` — before any `-I` path. So id's `glquake.h`
cannot be shadowed. It is used as-is; the shim satisfies the `<GL/gl.h>` it
opens with (angle-bracket includes *do* honour `-I` order), and the NV1
interface lives separately in `src/nv1quake.h`.

## Phases

1. **Phase 1 (done)** — renderer against the real NVLIB API, plus a software
   NV1 so it runs and can be iterated on a modern machine.
2. **Phase 2 (runs on hardware)** — Win95/98 build linking the real `nvlib.lib`.
   Brought up on a Diamond Edge 3D by
   [Łukasz Zmysło (ZMASLO)](https://github.com/ZMASLO), who also did the
   optimisation work: see
   [pull request 1](https://github.com/MissImprobable/NV1Quake/pull/1).
3. **Phase 3 (builds, not working on hardware yet)** — DOS build against
   `nvlibdos.lib` + `nvrm.lib` + DOS4GW. v0.12 stopped inside
   `NvRequestVideoMode` on a real machine; not retested since.

## Known issues

- **The first-person weapon models still look wrong.** Everything else — world,
  monsters, items, sky, water — looks right. The view model is the hardest case
  here: it sits a few units from the eye, so it is heavily near-plane clipped
  and spans a large depth ratio, which a quadratic patch represents badly.
  Flagged for a future pass.
- Water is opaque; the patch path's transparency is one bit, not a blend.
- Screenshots and `envmap` need a framebuffer readback that is not wired up.
- Sound through the NV1's own engine (`src/nv1_snd.c`) is unproven: on the one
  machine tested, starting without `-nosound` hung at sound initialisation.
- On hardware, translucent rectangles (damage flash, underwater tint, menu
  dimming) are probably not drawn: see `../ISSUES.md`.

## Command-line flags

| flag | builds | effect |
|---|---|---|
| `-basedir <dir>` | all | folder holding `id1/` (defaults to the current directory) |
| `-vidmem 2` | hardware | 2 MB framebuffer (Edge 3D 2200 with expansion modules) |
| `-mem <MB>` | DOS | force the engine heap size. Default is automatic: the largest free block minus 5 MB kept for textures, clamped to 6-16 MB |
| `-nopcicheck` | DOS | carry on when no NV1 is found on the PCI bus. Without it the DOS build stops with "No NV1 detected" before touching the driver (use this for a card that is not on PCI) |
| `-diag` | all | write `NV1DIAG.LOG` in the current directory, one flushed line at a time |
| `-diagv` | all | `-diag` plus the verbose trace |

The DOS build prints a start-up report (NV1 detection, free RAM, heap) before the
game starts; with `-diag` the same lines go into the log.

## Tuning

On this chip performance *is* the texel budget. `r_speeds 1` reports patches
and texels per frame; `nv1_showtexels 1` reports just those.

| cvar | default | effect |
|---|---|---|
| `nv1_subdiv` | 1 | texels per screen pixel. 0.5 quarters the texel traffic |
| `nv1_maxsubdiv` | 6 | ceiling on subdivision power (6 = 64 texels a side) |
| `nv1_minsubdiv` | 2 | floor |
| `nv1_zslab` | 4 | max depth ratio one patch may span before chopping along z |
| `nv1_worldsubdiv` | 128 | world geometry chop, in units. 0 disables |
| `nv1_skylayers` | 2 | 1 drops the cloud layer, halving what sky costs |
| `nv1_lightmap` | 1 | per-vertex beta lighting |
| `nv1_maxtexture` | 256 | largest texture edge |
| `nv1_clear` | 1 | clear each frame. 2 clears magenta, to expose holes |
| `nv1_vidmem` | 1 | framebuffer megabytes; 2 for an expanded Edge 3D 2200 |

`-vidmem 2` sets the last one from the command line.

These came with the real-hardware work. The first five turn an optimisation off
when set to 0 (`nv1_fullsbar`: when set to 1):

| cvar | default | effect |
|---|---|---|
| `nv1_occlude` | 1 | skip surfaces and entities hidden behind nearer ones |
| `nv1_surfcache` | -1 | cache of lit wall texels, in KB. -1 picks 256-1024 from free memory (always 256 on DOS). Read at map load; 0 is off |
| `nv1_aliasquads` | 1 | draw pairs of model triangles as one patch |
| `nv1_viewrect` | 1 | keep the 3D view above the status bar |
| `nv1_fullsbar` | 0 | 1 repaints the status bar every frame |
| `nv1_cull` | 1 | skip model triangles facing away |
| `nv1_stream` | 1 | Win95: write texels straight to the chip instead of through NVLIB |
| `nv1_hwbeta` | 0 | 1 lights with the chip's beta blending (black on the tested card) |
| `nv1_wireframe` | 0 | 1 coloured quads, 2 edges only. F8 (`nv1_wire`) cycles it |

Diagnostics:

| cvar | builds | effect |
|---|---|---|
| `nv1_bench 1` | Win95, emulated | time one view under each setting, log it, then quit. Use with `-diag` |
| `nv1_prof <seconds>` | Win95 | sampling profiler; writes `NV1PROF.BIN`, to read against `nv1q95.map` |
| `nv1_test 1` | Win95 | test card with one numbered cell per drawing primitive |
| `nv1_nosubmit 1` | all | do the CPU work but draw no patches |

Measured baseline: `timedemo demo1` at 640x400 — 969 frames, 11.4 s, 84.8 fps in
the software emulator. The October build does 27.1 fps on the same PC.
