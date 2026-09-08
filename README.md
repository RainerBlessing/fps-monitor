# C64U Dev Demos

Small demo programs for learning/developing on the **Commodore 64
Ultimate (C64U / Ultimate 64)**, targeting real hardware but testable
in [VICE](https://vice-emu.sourceforge.io/) for everything that isn't
Ultimate-64-specific.

Branches / demos so far:

- `master` — **FPS / turbo-speed monitor** (text mode). Raster-IRQ
  driven 1-second timebase, a main-loop counter that scales with real
  CPU speed, and Ultimate 64 turbo-register (`$D031`) probing with a
  graceful "1 MHZ, no turbo hardware" fallback on plain C64/VICE.
- `wireframe-cube` — **Rotating cube** in VIC-II multicolor bitmap
  mode, wireframe or flat-shaded. Fixed-point 3D rotation, double-buffered raster-synced
  redraw, direct keyboard-matrix polling for live +/- turbo control and
  '1'/'2' render-mode switching (flat shading needs >=10MHz turbo) --
  meant to make the FPS cost of per-pixel shading directly visible
  against the wireframe baseline.

See the comment header of `src/main.c` on each branch for how that
particular demo works.

## Screenshots

Both at 1 MHz (no turbo) and 48 MHz, running under
[the patched VICE](#2-emulator-vice) with `-C64UTurbo`:

| | 1 MHz | 48 MHz |
|---|---|---|
| **Rotating wireframe cube** (this branch) | ![Wireframe cube at 1 MHz](docs/screenshots/wireframe-cube-1mhz.png) | ![Wireframe cube at 48 MHz](docs/screenshots/wireframe-cube-48mhz.png) |
| **FPS / turbo-speed monitor** (`master` branch) | ![Text-mode monitor at 1 MHz](docs/screenshots/text-mode-1mhz.png) | ![Text-mode monitor at 48 MHz](docs/screenshots/text-mode-48mhz.png) |

`F`/`FPS` scales visibly with the configured turbo speed; the cube's
`U` (vs. `C`) confirms turbo hardware/emulation was actually detected.

### From real Ultimate 64 hardware

Also captured directly from a real C64 Ultimate over the network (not
an emulator), confirming the on-device turbo configuration menu:

| | |
|---|---|
| **Turbo Control menu** — mode `C64U Turbo Registers`, `Badline Timing: Enabled` (the default this VICE patch also assumes) | ![Real hardware turbo menu](docs/screenshots/real-hardware-turbo-menu.png) |
| **CPU Speed dropdown** — `1, 2, 3, 4, 6, 8, 10, 12, 14, 16, 20, 24, 32, 40, 48, 64 MHz`: this unit's **Elite-II** table (index 4 = 6MHz, max 64MHz) — different from the original-U64 table (index 4 = 5MHz, max 48MHz) this VICE patch currently implements | ![Real hardware CPU speed dropdown](docs/screenshots/real-hardware-speed-dropdown.png) |
| **Turbo Control mode dropdown** — the four modes: `Off`, `Manual`, `C64U Turbo Registers` (used here and by this VICE patch), `TurboEnable Bit` (a separate, simpler on/off mode via `$D030`, not `$D031`) | ![Real hardware turbo mode dropdown](docs/screenshots/real-hardware-turbo-mode-dropdown.png) |

Captured with [`tools/grab_c64u.py`](tools/grab_c64u.py) — see that
script's docstring for the exact setup (network reachability, pointing
the C64U's video stream at this host, starting it via the on-device
action menu). Same crop box as the emulator screenshots above; both
are directly comparable.

## Toolchain setup (Arch Linux)

This documents what's actually installed on this machine and why,
including the dead ends, so it doubles as a "how to set this up again"
note.

### 1. Compiler: llvm-mos-sdk

**Don't use the `llvm-mos-bin` AUR package** — it only packages the
LLVM/Clang binaries, not the `mos-platform` runtime (crt0 startup
code, linker scripts, target headers like `c64.h`). Programs compile
but there's no way to actually target the C64 with it.

Also avoid the AUR `llvm-mos-git` package on a normal Arch install: it
tries to cross-compile `compiler-rt` for the `mos-unknown-unknown`
target, and Arch's hardened default `CFLAGS` (`-march=x86-64` etc.,
from `/etc/makepkg.conf`) leak into that cross build. `mos-clang`
doesn't understand `-march=x86-64` (wrong architecture entirely) and
the build aborts.

Instead, install the official prebuilt **complete SDK** release
(compiler + platform in one tarball) directly from GitHub:

```sh
mkdir -p ~/.local/share/llvm-mos-sdk
curl -sL -o /tmp/llvm-mos-linux.tar.xz \
  https://github.com/llvm-mos/llvm-mos-sdk/releases/latest/download/llvm-mos-linux.tar.gz \
  || curl -sL -o /tmp/llvm-mos-linux.tar.xz \
  "$(curl -s https://api.github.com/repos/llvm-mos/llvm-mos-sdk/releases/latest \
     | grep -o 'https://[^"]*llvm-mos-linux\.tar\.xz')"
tar -xf /tmp/llvm-mos-linux.tar.xz -C ~/.local/share/llvm-mos-sdk --strip-components=1
```

(Check `https://github.com/llvm-mos/llvm-mos-sdk/releases` if the
one-liner above doesn't resolve — asset naming has changed before.)

Verify the C64 platform is actually there:

```sh
ls ~/.local/share/llvm-mos-sdk/mos-platform/c64/include
# _6526.h  _sid.h  _vic2.h  c64.h  charset.h
```

Compile directly with clang (no build system needed for a single
file). `-Wl,-L,src` makes the linker prefer this project's own
`src/link.ld` over the SDK's stock one -- it keeps BSS/data out of
$4000+, which main.c manually reserves for the VIC-II double buffers,
turning a future static-memory overflow into a link error instead of
silent screen-RAM corruption (see src/link.ld's comment):

```sh
~/.local/share/llvm-mos-sdk/bin/clang --target=mos-c64 -Os -Wl,-L,src -o out.prg src/main.c
```

### 2. Emulator: VICE

```sh
sudo pacman -S vice
```

`x64sc` is the cycle-exact C64 emulator.

- **Stock VICE does not emulate the Ultimate 64's turbo registers**
  (`$D030`/`$D031`). Reading `$D031` on stock VICE always returns
  `$FF` (open-bus behavior), same as on a real plain C64. This is why
  both demos here probe for real Ultimate hardware at startup instead
  of trusting that register blindly (see `detect_u64_turbo()` in the
  source) — otherwise VICE would show a bogus "48 MHz" instead of the
  correct "no turbo hardware, 1 MHz" fallback.
- A patched VICE that *does* emulate `$D031` (CPU/VIC-II clock
  decoupling, opt-in `C64UTurbo` resource so default behavior for
  everyone else is unchanged, cycle-accurate to real hardware for
  most workloads — see the design doc linked below for what's still
  known-imprecise) is available as a branch:
  [`RainerBlessing/svn-mirror@c64u-turbo-mode`](https://github.com/RainerBlessing/svn-mirror/tree/c64u-turbo-mode)
  ([diff against upstream](https://github.com/VICE-Team/svn-mirror/compare/main...RainerBlessing:svn-mirror:c64u-turbo-mode),
  [design doc with full history, test methodology, and real-hardware
  validation](https://github.com/RainerBlessing/svn-mirror/blob/c64u-turbo-mode/vice/docs/plans/2026-08-29-c64u-turbo-mode-design.md)).
  Not yet submitted upstream. Build it like stock VICE (see below),
  then run `x64sc -C64UTurbo ...` to enable turbo emulation.

For headless testing/debugging without touching the emulator window,
`x64sc -remotemonitor` opens the classic text monitor on
`127.0.0.1:6510` (plain TCP, one command per line, e.g. `registers`,
`m <start> <end>`, `d <start> <end>` to disassemble,
`autostart "<path>.prg"` to load and run a new build without
restarting the emulator).

### 3. Build tooling: ninja

Comes preinstalled with `vs64` (see below); a system copy also works:

```sh
sudo pacman -S ninja
```

### 4. Editor: VS Code + vs64

Install the `vs64` extension (rosc.vs64) in VS Code, then point it at
the toolchain via **user** settings
(`~/.config/Code/User/settings.json`):

```json
{
  "vs64.llvmInstallDir": "/home/<user>/.local/share/llvm-mos-sdk",
  "vs64.viceExecutable": "/usr/bin/x64sc",
  "vs64.emulatorExecutable": "/usr/bin/x64sc"
}
```

vs64 has no project manifest — it infers everything from folder
conventions: `.vscode/tasks.json` with a `vs64`/`build` task, source
files under `src/`. Opening this folder, trusting it (vs64 needs full
workspace trust to activate), and using the vs64 sidebar's Build/Run
is then enough; it drives `ninja` + `clang` + `x64sc` itself.

## Testing (wireframe-cube branch)

`make test` runs a headless regression suite (`tests/test_regressions.py`,
driven by `tools/vice_harness.py`) against four bugs actually hit while
developing this demo: a blank first frame, startup garbage before the
display is enabled, the double-buffer flip not alternating the VIC
bank, and a raster-IRQ cycle overrun. No GUI, no screenshots -- it
builds the `.prg`, autostarts it under the patched headless `x64sc`
(see below; a stock GTK3 build won't do -- its `-console` mode drops
monitor output silently), and drives execution with breakpoints/
watchpoints, dumping the exact memory it needs to real files via the
monitor's `bsave` command. Runs in ~4 seconds, deterministic.

The generic parts of that harness (build/run x64sc headless, parse its
monitor transcript, a small vmon-script builder) are pulled out into
`tools/vice_harness_template.py` -- a copy-and-adapt starting point for
driving a *different* C64/C64U project's headless tests the same way,
not something this project imports.

## Real hardware (Ultimate 64 / Ultimate 64 Elite-II)

For the turbo-speed features to do anything real:

1. In the Ultimate 64's config menu (U64 web interface or on-device
   menu), set **Turbo Mode** to **"U64 Turbo Registers"**.
2. `$D031` bits 0-3 then hold the live speed index (0-15); see the
   `u64_mhz_table` in `src/main.c` for the index-to-MHz mapping
   (Elite-II uses a different table from index 4 up — see the
   [Ultimate documentation](https://1541u-documentation.readthedocs.io/en/latest/config/turbo_mode.html)).
3. Without that menu setting (or on a plain C64), `$D031` behaves like
   an unimplemented register — both demos here detect that and fall
   back to a fixed "1 MHz" instead of showing a meaningless reading.
