# Digimon World port layer

A non-matching build of the decompiled game for new platforms:
**PC (Windows/Linux) first**, then Sega Dreamcast. The plan, estimates,
and risks are in
[`docs/dreamcast_port_audit.md`](../docs/dreamcast_port_audit.md).

The matching PS1 build (top-level `Makefile`) is not affected. Game
sources only change behind `#ifdef DW_PORT`, or through macros that
expand to the original tokens when `DW_PORT` is not defined.

## Status

| Area | State |
|---|---|
| Game code | All 124 game C files and all 15 decompiled overlays compile and link into one executable for i686 Windows (and SH-4 for the link-check build). |
| Boots on Windows | Yes. `build/port-pc/dw.exe` runs the whole init sequence, plays the intro movie path, runs the landing ("press start") and main-menu loops for thousands of frames, and reads every file it asks for from the extracted disc tree. |
| Disc | All reads served from `disks/us` via the game's own `FILE_TABLE` (sector + size per file); 817 files resolve. Synchronous and polled-async (`CdReadSync(1)`) reads both work. |
| Graphics | Software rasterizer into a 1024x512 shadow VRAM (CLUT 4/8bpp + 16bpp textures, four blend rates, STP transparency, modulation). Ordering-table walker decodes every primitive type the game emits. **Output is still black** — the present path/textures have not been visually verified yet (next step). |
| GTE | Software GTE: every COP2 command, register-accurate FLAG and saturation, UNR division. Unit-tested on the host and on SH-4. |
| 3D (libgs) | Graph/double-buffer system, sort layer (sprites, box fills, clears), TMD pipeline on the software GTE, the `GsTMDfast*` builders the game registers in `GS_TMD_MAP`. Subdivision (`GsTMDdiv*`) is stubbed. |
| Audio | Stubs. `libsnd`/`libspu` log and return 0. |
| Movies | Placeholder: `StGetNext` delivers synthetic frames so playback loops terminate; no MDEC decoding yet. |
| Memory card | Emulated as absent (the game takes its "no card" path). |
| SHOP overlay | Not decompiled upstream; loading it logs and does nothing. |
| Dreamcast | `make PLATFORM=dc` is written (KallistiOS link line) but has never been run. The PC backend now validates the shared PsyQ layer it will reuse. |

Known issues right now (in order):

1. **Black screen**: the frame loops run and OTs are walked, but the
   presented image is empty. Suspects: display-rectangle tracking
   (`GsSwapDispBuff`/`PutDispEnv`), TIM upload placement, or the
   rasterizer's clip area. A full-VRAM dump mode is the fastest triage.
2. **`ETCTIM.BIN` walk desync**: `loadStackedTIMFile`'s pointer walk
   (driven by `GsGetTimInfo`'s `pw/ph/cw/ch`) mis-parses the first TIM in
   `\ETCDAT\ETCTIM.BIN` and runs off the buffer when Start is held
   (menu background load). Needs a byte-level TIM-layout check against
   the real PsyQ behaviour.
3. After (2) corrupts state, the OT walker sees garbage links
   (`code 0x09`) — a symptom, not a cause.

## Building

### Windows (MinGW/LLVM, 32-bit)

The game assumes 32-bit pointers throughout (primitive links hold
24-bit addresses), so the PC build is 32-bit.

Requirements: an i686-capable MinGW toolchain (`clang` or `gcc` with
`-m32`, e.g. llvm-mingw), GNU make, Python 3 with PyYAML, and the SDL2
development package for i686.

```sh
# one-time: fetch SDL2 for i686 mingw into build/dl
mkdir -p build/dl && cd build/dl
curl -sL -o sdl2.tar.gz \
  https://github.com/libsdl-org/SDL/releases/download/release-2.30.11/SDL2-devel-2.30.11-mingw.tar.gz
tar xzf sdl2.tar.gz
cd ../../

git submodule update --init external/psyq_headers

mingw32-make -C port PLATFORM=pc PYTHON=python
# → build/port-pc/dw.exe (+ SDL2.dll copied next to it)
```

Run from the repository root (the disc tree is found at `disks/us`):

```sh
./build/port-pc/dw.exe                # window, 2x scale
./build/port-pc/dw.exe --disc=disks/us
```

Options: `--disc=DIR` (extracted dump root), `-`/`+` (window scale),
F11 (fullscreen), ESC (quit).

### Linux

Same, with a 32-bit SDL2 available (`libsdl2-dev:i386` or equivalent;
the Makefile shells out to `sdl2-config`):

```sh
make -C port PLATFORM=pc
./build/port-pc/dw
```

### Headless smoke test (no window, CI-friendly)

```sh
./build/port-pc/dw.exe --headless --frames=5000 --screenshot=f.bmp
# optional: --input=0x800 holds a button (e.g. Start to skip the movie)
```

Exits cleanly at the frame limit; the screenshot shows the presented
frame (currently black — see known issues).

### Other targets

```sh
make -C port            # SH-4 compile + link check (sh4-linux-gnu toolchain)
make -C port run-sh4    # run that build under qemu-sh4 (stubbed SDK, no disc)
make -C port test       # GTE unit tests (host; also SH-4 through qemu)
make -C port PLATFORM=dc  # Dreamcast ELF (needs a KallistiOS environment)
```

## Controls (PC)

| PS1 | Keyboard |
|---|---|
| D-pad | Arrow keys |
| Cross | Z / Space |
| Circle | X |
| Square | S |
| Triangle | A |
| Start | Enter |
| Select | Q |
| L1 / R1 | 1 / 2 |
| L2 / R2 | Tab / Backspace |

## Layout

```
port/
  Makefile             build rules: PLATFORM=pc (default for playing),
                       check (SH-4 link check), dc (KallistiOS, untested)
  include/
    dw_backend.h         PsyQ-layer <-> platform hook interface
    mwinline_n.h         DMPSX inline GTE macros → software GTE
    libetc.h             getScratchAddr() → dw_scratchpad
    setjmp.h             jmp_buf that fits the game's 48-byte buffer
    __rts_info_t__.h     Metrowerks linker symbols used by initializeHeap()
  psyq/                 reimplemented PsyQ SDK (shared by all platforms)
    gte.c/gte.h          GTE (COP2) emulation
    gte_tables.c         rsin/ratan tables
    libgte.c             libgte API on the software GTE
    libgpu.c             shadow VRAM, drawing envs, TIM parsing,
                         ordering-table walker
    raster.c/h           software rasterizer (PS1 primitive semantics)
    libgs.c              libgs: graph system, sort layer, TMD pipeline
    libcd.c              libcd/libds: file reads, BCD positions,
                         placeholder STR streaming
    libetc.c             VSync / PadRead via the backend
    heap.c               InitHeap3/malloc3/free3 arena
    libmcrd.c            memory card (absent)
    libpress.c           MDEC stubs
    libc.c               PsyQ-compatible rand()
  backend/pc/            SDL2 backend: window, input, 60 Hz timing,
                         disc from the extracted ISO tree, headless mode
  platform/port_core.c   scratchpad, overlay area + snapshots, setjmp
                         support, stub logging, main(), backend install
  tools/
    fix_obj.py           ELF objects: data alignment + overlay grouping
    fix_obj_coff.py      the same for COFF (i686 mingw) objects
    gen_glue.py          BSS layout + stubs for still-unresolved symbols
  tests/                 GTE + libgte unit tests
include/dw/psx_addr.h    PSX_ADDR(): fixed PS1 addresses → port arena
```

## How the game code is adapted

- **Compiler flags.** `port/Makefile` builds the game with flags that
  keep the original semantics where the compiler would otherwise exploit
  undefined behaviour: `-fno-strict-aliasing`, `-fwrapv`,
  `-fno-delete-null-pointer-checks`, `-fno-common`,
  `-fno-zero-initialized-in-bss` (plus GCC-only
  `-fno-aggressive-loop-optimizations`/`-fno-toplevel-reorder` when
  building with GCC; clang has neither optimization).
- **Header overrides.** `port/include` comes first on the include path,
  ahead of the PsyQ headers. Wrappers such as `libetc.h` use
  `#include_next` and then patch individual macros.
- **Fixed addresses.** `dw_psx_arena` is a copy of the PS1 overlay load
  area (`0x80010000`–`0x80090000`). The loader's `*_START` symbols and
  the fixed buffer/asset addresses (audit Appendix B) map into it
  through `PSX_ADDR()`.
- **Data alignment.** The original build puts every top-level variable
  on a 4-byte boundary. Game code is compiled with `-fdata-sections`,
  and `fix_obj.py`/`fix_obj_coff.py` raise every data section to 4-byte
  alignment afterwards.
- **Overlays.** Their code and data are linked statically;
  `fix_obj*.py` renames each overlay object's data sections to
  `dw_ovl_<name>_data/_bss` so the linker groups them.
  `loadDynamicLibrary()` calls `dw_overlay_reset()` to restore that
  overlay's startup data, as reloading from disc would on the PS1.
- **BSS globals.** 712 game globals only exist in
  `config/symbols.txt`. `gen_glue.py` lays them out in one block at
  their original relative addresses, so out-of-bounds accesses land on
  the same neighbours as on the PS1.
- **Entry point.** The game's `main()` is compiled as `dw_game_main()`.
  `port/platform/port_core.c` owns `main()`: installs the backend,
  registers pointer ranges, snapshots the overlays, then calls it.
- **Primitive links.** `P_TAG.addr` holds 24 bits of an address. The
  walker (`dw_prim_ptr()`) maps a 24-bit link back to a host pointer
  through the registered ranges (BSS block, overlay arena, heap).
- **Four prototype hacks.** Block-scope prototypes whose parameter
  types conflict with the real definitions are hidden from the port
  build (`tamer.c`, `overworld_status_boxes.c`, `efe.c`, `map.c`).

## Testing caveat

The headless build runs the game logic faithfully, but qemu (SH-4
check build) accepts misaligned memory accesses that real hardware
rejects, and the PC build has no PS1 timing. Test on target hardware
early.

## Accuracy notes

Code marked `VERIFY` follows documented behaviour but has not been
compared with the original PsyQ code (needs `make regenerate` output
from a game disc):

- The `libgte` matrix and vector helpers; `InitGeom()` defaults; the
  trig tables; the initial `rand()` seed.
- `GsSetRefView2`'s view matrix construction (pitch/yaw convention).
- The TMD primitive word layouts in `libgs.c`'s `tmd_prepare` (verified
  against `ETCNA/MEDAL.TMD`, not against libgs disassembly).

## Next steps

1. **Fix the black screen**: add a full-VRAM dump view, verify the
   display rectangle tracking and TIM upload placement, then compare a
   frame against an emulator screenshot.
2. **Fix the ETCTIM stacked-TIM walk** (see known issues) so the main
   menu background loads without desyncing.
3. Get the first visual: landing screen and menu rendered correctly.
4. Audio: libsnd sequencer + software SPU (audit D8/D9).
5. Movies: real MDEC + STR/XA demux (replaces the placeholder in
   `libcd.c`).
6. Dreamcast: first KallistiOS link reusing this PsyQ layer behind a
   PowerVR backend (audit M0/M1).
7. SHOP overlay functional decomp (audit §3.1).
