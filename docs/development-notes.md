# C64 / C64U (Ultimate 64) Development Notes

This is a documentation copy of the Claude Code skill
`c64-ultimate-development` (lives at `~/.claude/skills/` on the
machine this project was developed on, and applies automatically
there to any C64/C64U work). It's included here for anyone reading
this repo without that skill installed. If you update one copy,
update the other — they aren't automatically kept in sync.

Distilled from building the text-mode FPS/turbo monitor (`master`) and
the rotating wireframe cube demo (`wireframe-cube`) in this repo. Read
the relevant section before repeating this kind of work.

## Toolchain setup

**Never use the `llvm-mos-bin` AUR package.** It only ships the
LLVM/Clang binaries, not the `mos-platform` runtime (crt0, linker
scripts, `c64.h`/`_vic2.h`/`_6526.h` headers). Programs compile with
no diagnostics and just don't work — there's no way to actually target
the C64 with it, and the failure mode isn't an error, it's silence.

**Also avoid the `llvm-mos-git` AUR package** on an Arch system with
default hardened `CFLAGS`. It cross-compiles `compiler-rt` for the
`mos-unknown-unknown` target, and Arch's `-march=x86-64` (from
`/etc/makepkg.conf`) leaks into that cross build; `mos-clang` doesn't
understand it (wrong architecture) and the build aborts.

**Do this instead** — download the official complete SDK release
(compiler + platform in one tarball) directly:

```sh
mkdir -p ~/.local/share/llvm-mos-sdk
curl -sL -o /tmp/llvm-mos-linux.tar.xz \
  "$(curl -s https://api.github.com/repos/llvm-mos/llvm-mos-sdk/releases/latest \
     | grep -o 'https://[^"]*llvm-mos-linux\.tar\.xz')"
tar -xf /tmp/llvm-mos-linux.tar.xz -C ~/.local/share/llvm-mos-sdk --strip-components=1
```

Verify: `ls ~/.local/share/llvm-mos-sdk/mos-platform/c64/include` should
show `c64.h`, `_vic2.h`, `_6526.h`, `_sid.h`, `charset.h`.

Compile directly, no build system needed for a single file:

```sh
~/.local/share/llvm-mos-sdk/bin/clang --target=mos-c64 -Os -o out.prg src/main.c
```

`clang -S` on this target dumps LLVM IR (LTO bitcode text), not real
6502 assembly — the actual instruction selection happens at link time.
To see real disassembly, always go through the full link and
disassemble the `.prg`/`.elf`, or use the VICE monitor's `d` command
on the loaded binary (see "Debugging via VICE remote monitor" below).

**VICE** (`sudo pacman -S vice`): a leftover `~/.config/vice/vicerc`
from an older version blocks autostart with a "Configuration file
version mismatch" popup on every launch. Fix once:
`mv ~/.config/vice/vicerc ~/.config/vice/vicerc.bak-old` and let VICE
regenerate it.

**vs64 VS Code extension**: no project manifest — it infers everything
from folder conventions (`.vscode/tasks.json` with a `vs64`/`build`
task, sources under `src/`). Point it at the toolchain via user
settings (`~/.config/Code/User/settings.json`):

```json
{
  "vs64.llvmInstallDir": "/home/<user>/.local/share/llvm-mos-sdk",
  "vs64.viceExecutable": "/usr/bin/x64sc",
  "vs64.emulatorExecutable": "/usr/bin/x64sc"
}
```

It needs full workspace trust to activate (Restricted Mode disables
it silently).

## Ultimate 64 turbo register: VICE can't emulate it, don't trust it blindly

`$D031` (bits 0-3 = speed index 0-15, see the
[Ultimate docs](https://1541u-documentation.readthedocs.io/en/latest/config/turbo_mode.html)
for the index→MHz table, which differs between Ultimate 64 and
Elite-II from index 4 up) only does anything on real Ultimate 64/
Elite-II hardware with the config menu's **Turbo Mode** set to **"U64
Turbo Registers"**. On plain C64 hardware, in VICE, or with a
different Turbo Mode setting, it's just an unimplemented register that
always reads back `$FF` on write-or-no-write.

**Detect it, don't assume it**: write a probe value nothing would pick
by accident, read it back, restore the original value:

```c
static uint8_t detect_u64_turbo(void) {
  uint8_t original = U64_SPEED;
  uint8_t probe = (original == 0x05) ? 0x0a : 0x05;
  U64_SPEED = probe;
  uint8_t present = (U64_SPEED == probe);
  U64_SPEED = original;
  return present;
}
```

Fall back to a fixed "1 MHz, no turbo" reading when absent — showing a
raw `$FF`-derived value ("48 MHz" on a machine doing nothing special)
is worse than admitting you don't know.

## Raster IRQ pattern (soft vector, not the hardware vector)

Standard, repeatedly-verified pattern for a C64 raster interrupt when
you want the Kernal/BASIC ROMs to stay mapped in (so you can still
call into the Kernal for things like character-ROM access):

```c
void irq_handler(void) {
  VIC.irr = 0xff; // ack VIC-II interrupt latch
  // ... plain C statements on globals only, no local arrays, no calls
  // to other C functions that need a stack frame ...
  asm volatile("jmp $ea81\n\t" ::: "memory");
}

static void install_irq(void) {
  uint8_t lo = (uint8_t)((uint16_t)irq_handler & 0x00ff);
  uint8_t hi = (uint8_t)(((uint16_t)irq_handler >> 8) & 0x00ff);
  SEI();
  VIC.ctrl1 &= ~0x80;   // raster compare bit 8 = 0
  VIC.rasterline = 0;   // compare line (pick any; 0 is simplest)
  VIC.imr = 0x01;       // enable raster interrupt only
  CIA1.icr = 0x7f;      // disable all CIA1 interrupt sources
  (void)CIA1.icr;       // ...and clear any pending flag
  asm volatile("sta $0314\n\t" "stx $0315\n\t" : : "a"(lo), "x"(hi) : "memory");
  CLI();
}
```

**Why `jmp $ea81` and not `rti`**: the Kernal's hardware IRQ entry
stub (`$FF48`) already pushed A/X/Y before jumping through `$0314`.
`$ea81` is the Kernal's matching register-restore-and-RTI exit point.
A plain `rti` would leave A/X/Y garbage on the stack.

**Why the handler body can be plain C** (not hand-written asm): this
is safe *only* because the function has no local arrays and calls no
other C functions that would need their own stack frame — llvm-mos
then emits no prologue to unwind, so jumping away mid-function via the
trailing inline asm doesn't leak anything. Verify this empirically via
the VICE monitor's disassembler if in doubt (see below) — don't just
assume it from reading the C.

**Disabling CIA1 breaks `cbm_k_getin()`/keyboard buffer.** The Kernal's
jiffy interrupt (driven by CIA1) is what populates the keyboard
buffer. If you disable CIA1 IRQs to install your own raster IRQ, you
must poll the keyboard matrix directly instead (see below) — the
Kernal call will just always return 0.

## llvm-mos inline-asm gotcha: `"+m"`/`"=*m"` constraints do NOT give you a plain absolute address

This cost a full debugging cycle. Writing something like:

```c
static volatile uint16_t counter;
asm volatile("inc %0\n\t" : "+m"(counter));
```

does **not** lower to `inc <absolute address of counter>` on this
backend, unlike what you'd expect from x86/ARM inline asm intuition.
Instead it materializes the operand as an *indirect pointer through a
zero-page scratch location*, loaded via a multi-instruction preamble
before your asm text runs. If your asm text assumes `%0` is a plain
absolute address (e.g. `inc %0` meaning "increment this memory cell
directly"), the actual generated code increments the *pointer* in
zero page, not the target — silently wrong, no compiler warning.

**Fix**: don't touch shared C globals via memory-operand inline asm at
all. Do the actual logic in plain C statements (ordinary reads/writes
of the global), and use inline asm only for instructions with no C
equivalent (hardware-fixed jumps/addresses like `jmp $ea81`, vector
pokes to `$0314`/`$0315`). This is also simpler to read and to verify.

**When you must hand-verify generated code**: use the VICE remote
monitor's `d <start> <end>` disassembler on the *actual loaded
binary*, not `clang -S` (which on this target only dumps LTO IR, see
above). Confirm addressing modes are what you expect (absolute/zero-page
direct, not indirect-via-pointer) before trusting a hot path.

## VIC-II hires bitmap mode

Standard setup, avoiding the character-ROM shadow (`$1000-$1FFF` /
`$9000-$9FFF`) and any collision with the loaded program (`$0801`
upward):

```c
#define VIC_BANK1_SCREEN ((volatile uint8_t *)0x4000) // 1000 bytes, per-cell colors
#define VIC_BANK1_BITMAP ((volatile uint8_t *)0x6000) // 8000 bytes, 320x200x1bpp

static void init_bitmap(void) {
  CIA2.pra = (CIA2.pra & 0xfc) | 0x02; // VIC bank 1 ($4000-$7FFF); inverted encoding: %11=bank0 %10=bank1 %01=bank2 %00=bank3
  VIC.addr = 0x08;                     // screen at bank+$0000, bitmap at bank+$2000
  VIC.ctrl1 |= 0x20;                   // BMM=1 (bitmap mode)
}
```

CPU addressing is unaffected by the VIC bank register — that register
only changes what the *video chip* reads for display; the CPU can
still read/write `$4000-$7FFF` normally regardless.

**Pixel addressing** (classic 6502-has-no-multiply trade-off — always
precompute this as a table, don't multiply by 320 per pixel):

```c
static const uint16_t row_offset[25] = { 0, 320, 640, ... }; // cell_row * 320
static const uint8_t bit_mask[8] = {0x80, 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x01};

static void plot_xor(int16_t x, int16_t y) {
  uint16_t offset = row_offset[y >> 3] + (uint16_t)(x & ~7) + (uint8_t)(y & 7);
  VIC_BANK1_BITMAP[offset] ^= bit_mask[x & 7];
}
```

XOR-plotting means the same `plot`/line-draw call both draws and
erases (draw twice = restored) — the standard way to animate without
a full-screen clear or double buffering.

**Text/HUD in bitmap mode**: Kernal `printf`/`CHROUT` don't work (the
screen-RAM byte means per-cell colors here, not character codes). If
VIC bank 1 or 3 is selected, the VIC chip *cannot* see the character
ROM shadow at all (only banks 0 and 2 can) — a raster-split back to
text mode would need a second bank switch. Simpler alternative used
here: copy needed glyphs from the character ROM into RAM once at
startup (briefly clear CHAREN, CPU port `$01` bit 2, to expose
`$D000-$DFFF`; screen code == PETSCII for digits, and `'A'-'Z'` are
screen codes 1-26 in the default charset), then blit each 8-byte glyph
as a direct memcpy into one bitmap character cell (a cell's 8 rows are
contiguous, so this is one `memcpy(dst, glyph, 8)`, no per-pixel
plotting needed).

**Avoid visible tearing**: a free-running redraw loop starts erasing/
redrawing at a random point in the video scan, visible as tearing.
Fix with a cheap raster-position wait before each frame's redraw:

```c
static void wait_raster(uint8_t line) {
  while (VIC.rasterline != line) {}
}
```

This also caps your loop rate at the video refresh rate (50 Hz PAL) —
useful as an implicit vsync, and it makes "loop passes per second" a
meaningful "are we keeping up with 50Hz" metric instead of an
unbounded number.

## Keyboard matrix polling (needed once CIA1 IRQs are disabled)

CIA1 `$DC00`=Port A (column select, write 0 to select), `$DC01`=Port B
(row read, 0 = pressed). From the
[C64-Wiki keyboard matrix table](https://www.c64-wiki.com/wiki/Keyboard) —
**verify against the raw table yourself if you need other keys**, not
a prose summary of it (a web-fetch summarization tool got the row
number wrong once mid-task; the raw PA/PB grid was correct). `'+'` is
PA5/PB0, `'-'` is PA5/PB3:

```c
CIA1.pra = 0xdf; // select column PA5 only (clear that bit)
uint8_t rows = CIA1.prb;
CIA1.pra = 0xff; // deselect
if (!(rows & 0x01)) { /* '+' pressed */ }
if (!(rows & 0x08)) { /* '-' pressed */ }
```

If the Kernal's default jiffy IRQ is still running (you didn't install
your own raster IRQ), wrap the read in `SEI()`/`CLI()` — the jiffy
interrupt's own keyboard scan also touches `CIA1.pra` and could
interleave. If you disabled CIA1 IRQs entirely (see raster IRQ
section), no guard is needed — nothing else touches those registers.

## Debugging via VICE remote monitor

`x64sc -remotemonitor -autostart out.prg` opens the classic text
monitor on `127.0.0.1:6510` (plain TCP, newline-terminated commands).
Useful commands: `registers`, `m <start> <end>` (memory dump),
`d <start> <end>` (disassemble), `autostart "<path>.prg"` (load a new
build without restarting the emulator).

**Critical gotcha**: *holding a monitor connection open pauses the
emulated CPU for the entire time it's open.* Two `registers` queries
sent 1 second apart *on the same open socket* will show identical
register state and an unmoved cycle counter — this looks exactly like
a hung/crashed program but isn't. To check whether the target is
actually progressing over real time: **open a fresh connection, query,
and close it** for each check, with real wall-clock time elapsing
*between* separate connections (not within one held-open session).

For a bitmap-mode program with no usable screen text, this also means
you can verify a HUD update by reading the raw bitmap bytes at the
known glyph address across two separate connections and diffing them
byte-for-byte, rather than needing a working screenshot.

**Screenshots vs. this technique**: a screenshot needs the emulator
window to actually be visible and not obscured by something else
(other windows, a screensaver/lock overlay) — when in doubt after an
odd-looking screenshot, verify the emulator process is still what you
think it is (`pgrep -af x64sc`) before concluding anything about
program state.

## A "correct" algorithmic optimization that measured as a wash

`light_faces()` (wireframe-cube) originally rotated all 6 cube face
normals independently: `for (f = 0; f < 6; f++) rotate_vec(face_normals[f], ...)`,
6 calls to a 6-multiply helper, then a 3-multiply dot product per
face — 54 multiplies/frame on paper. Since every cube face's normal
is exactly one object-space axis (see `cube_faces[]`'s comment) and
opposite faces are exact negations, only 3 axes actually need
rotating; the other 3 faces' dot products are just sign flips of
those. Rewriting it that way (3 `rotate_vec()` calls instead of 6, 3
dot products instead of 6) is real, straightforward algebra — and
looked like it should roughly halve the multiply count.

**Measured effect on frame cost: statistically indistinguishable.**
Differential cycle profiling (see the STOPWATCH-bracketing technique
above) before/after, at three identical rotation angles: deltas of
-19,658 / +2 / -19,649 cycles against a baseline around 1.0-1.1M
cycles — noise-level, and the two nonzero ones are suspiciously close
to exactly one PAL frame (19,656 cycles). Two things going on:

1. **The compiler had already found most of it.** `light_faces()` is
   small enough to get fully inlined into `main()` at `-Os`; disassembly
   showed the *old* per-face loop compiled down to only 9 static
   multiply call sites, not 6x6=36 — `-Os` was already constant-folding
   away several `0 * x` terms from `face_normals[]`'s zero components
   (and from `light_dir[]`'s own zero Z component) despite `f` being a
   runtime loop variable. The rewrite got that count to 6 sites — a
   real ~33% reduction in *instructions*, just starting from a much
   smaller base than a naive "36 vs 18" estimate assumes.
2. **The measurement itself is frame-quantized.** `main()`'s loop can
   only flip buffers once per raster-synced PAL frame (`wait_raster()`),
   so a dd00-to-dd00 gap measures compute cost *rounded up to the next
   19,656-cycle boundary*, not the raw number. A small, real saving
   only shows up in this measurement when it happens to push the total
   below a frame-boundary it would otherwise have crossed — otherwise
   it's invisible no matter how real it is.

Net lesson: a change can be simultaneously *correct*, *measurably
smaller* (fewer instructions, verified in the disassembly), and *have
no visible effect on the number that actually matters* (frame rate),
because it wasn't optimizing the dominant cost (`draw_faces_flat()`'s
per-pixel fill, ~3x larger than `light_faces()` here) — reasoning about
instruction counts on paper predicts direction, not magnitude, and
never end-to-end effect; only measuring the actual bottleneck does.

## ...and the same technique aimed at the actual bottleneck

Directly follows from the section above: `draw_faces_flat()`
(specifically `fill_row()`, the scanline span-fill) *was* the
identified dominant cost (~2.8-3.1M cycles/frame, ~90% of flat mode's
total). It did a masked read-mask-or-store (`MC_WRITE()`) per
multicolor pixel, 4 of which share a byte -- so a wide fill touched
the same byte up to 4 times when 1 plain store would do. Rewrote
`fill_row()` to detect, per scanline, which of the (up to 3) bytes a
span touches are covered *entirely*, and `STA` a precomputed 4-pixel
byte (`mc_fill_byte[code]`, just `code * 0x55`) into those directly;
only the at-most-two partial bytes at the span's own edges still need
the masked per-pixel path. Verified equivalent to the old byte-for-byte
output across 840 (start, end, code) combinations in a from-scratch
Python model before ever touching real hardware timing.

**Measured effect: `draw_faces_flat()` cost dropped ~50-53%** across
the same three rotation angles (2,810,806 → 1,316,947; 3,105,646 →
1,493,851; 2,909,091 → 1,434,893 cycles) -- consistent, not
boundary-luck like the `light_faces()` case. Flat mode's *total*
frame cost dropped ~45-48% with it (roughly halved), which at 48 MHz
turbo (943,488 cycles/PAL-frame-duration) drops the frame budget from
needing 3-4 PAL-frame-durations per drawn frame to needing 2 --
predicting a jump from ~12.5-16.7 FPS to ~25 FPS, matching what
`fill_row()`'s dominance in the original profile (§ STOPWATCH) said
to expect.

The `light_faces()` isolated-cost figure moved too in this same
measurement round (~1.0-1.1M before, ~180-235K after) despite that
function not being touched -- a reminder that the differential
(remove-a-call, recompile, remeasure) technique's own caveat from the
section above (recompiling shifts addresses, which can shift
unrelated code across 6502 page boundaries) is not just a theoretical
footnote; it moved a supposedly-isolated number by nearly 5x here.
The *combined* `flat_full` figure and the *direct*
`flat_full - flat_no_draw` delta are the numbers actually trusted
above, precisely because both are corroborated by 3 independent
rotation-angle samples pointing the same way -- an individual
variant's absolute value, in isolation, is not.

## Finding the next bottleneck by isolating a single call, again

Same open question the two sections above leave hanging: with
`fill_row()` roughly halved, what dominates a frame *now*? Built a
`no_outline` variant (the `outline_edge()` call in
`draw_faces_flat()`'s second pass commented out, loop shell left
in place) and compared its dd00-to-dd00 gap against the unmodified
`full` build, at the same three rotation angles as before:

| warmup (angle) | full      | no_outline | outline cost | outline % of frame |
|-----------------|-----------|------------|---------------|---------------------|
| 8               | 1,592,133 | 1,022,115  | 570,018       | 35.8%               |
| 20              | 1,769,039 | 1,179,365  | 589,674       | 33.3%               |
| 35              | 1,749,380 | 1,140,043  | 609,337       | 34.8%               |

Tight across all three (33-36%), unlike `light_faces()`'s ~5x swing in
the previous section -- a real, corroborated share, not
recompile-address noise. `outline_edge()` is now the largest single
remaining cost in the frame.

**Why it's expensive**: every edge pixel goes through the general
`MC_WRITE()` macro -- `(byte & mc_clear_mask[pos]) | (code <<
mc_shift[pos])`, an AND, a table lookup, an OR, a shift and a store --
even though `outline_edge()` only ever writes one fixed code,
`MC_OUTLINE` (3, both bits of its pixel pair set). Setting a bit pair
to `11` with a plain OR gives the identical result to the full
AND-then-OR: forcing bits to 1 doesn't depend on what they were
before. So the AND/`mc_clear_mask[]` step is provably redundant for
this one caller and can be dropped -- `back_bitmap[off] |=
mc_outline_or_mask[pos]`, where `mc_outline_or_mask[]` is just
`mc_clear_mask[]`'s bitwise complement (equivalently `MC_OUTLINE <<
mc_shift[pos]`) precomputed per pixel index.

**Measured effect** (before = git HEAD prior to this change, after =
working tree, same three angles):

| warmup (angle) | before    | after     | delta   | delta % |
|-----------------|-----------|-----------|---------|---------|
| 8               | 1,592,133 | 1,356,270 | 235,863 | 14.8%   |
| 20              | 1,769,032 | 1,513,513 | 255,519 | 14.4%   |
| 35              | 1,749,381 | 1,474,193 | 275,188 | 15.7%   |

A consistent ~14-16% cut in one full frame's total cost, from
removing one instruction class (the AND + its table read) out of the
per-pixel hot loop -- tight across angles again, so trusted the same
way `fill_row()`'s figure was.

**No FPS change at 48 MHz turbo, and that's expected, not a
contradiction**: 48x turbo fits 943,488 cycles per real PAL-frame
duration. Before this change the frame cost (~1.59-1.77M cycles)
already needed exactly 2 of those durations (→ 25 FPS); after
(~1.36-1.51M cycles) it still needs 2 -- the saving is real but
doesn't cross the 2→1 boundary at 943,488 cycles, the same
frame-quantization effect the `light_faces()` section above
describes, just landing on the *measured* side (a real, corroborated
cycle reduction) rather than the *wash* side. It should still lower
the FPS floor at slower turbo multipliers where the pre-change cost
was already straddling a frame boundary, and it stacks with whatever
closes the remaining ~1.4-1.6x gap to the next boundary at 48 MHz.
