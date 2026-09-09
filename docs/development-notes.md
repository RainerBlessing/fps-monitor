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

## Manually-addressed VIC buffers vs. the linker's automatic BSS placement

**Setup**: the wireframe-cube demo's double buffers (`BUF_A_SCREEN`/
`BUF_A_BITMAP`/`BUF_B_SCREEN`/`BUF_B_BITMAP` in `src/main.c`) are
addressed via hardcoded pointer `#define`s at $4000-$7FFF/$8000-$BFFF,
not linker-placed symbols -- the linker has no idea that region is
reserved, since nothing in the object file ever references it by
symbol.

**What went wrong**: adding Stage 2 (Gouraud shading)'s per-scanline
scan-conversion accumulators as plain `static int16_t[200]` arrays
(`scan_xmin`/`scan_xmax`/`scan_imin`/`scan_imax`, now `SCAN_XMIN` etc.)
let the compiler's normal BSS placement grow past $4000. Two things
compounded this, one at a time as each got fixed:

1. Adding the two *new* arrays (imin/imax) alone was enough to push
   the *pre-existing*, unrelated `scan_xmax[]` itself past $4000,
   overlapping `BUF_A_SCREEN`'s $4000-$43E7 window by ~100 bytes.
2. Even after moving all four out to fixed addresses, Stage 2's ~6 new
   rendering functions grew the static local-variable footprint
   llvm-mos allocates for them enough that the *next* thing in line
   (in one intermediate build) landed in the same danger zone.

Neither showed up as a build error -- the linker doesn't know $4000+
is off-limits, so it just placed things there. The failure mode: a
buffer's screen RAM would get `memset()` to the correct value, then
have a few hundred bytes silently reverted to stale data moments
later, whenever a scan-conversion array happened to alias part of it.

**Diagnosis**: `nm -n build/fps-monitor.prg.elf | grep <symbol>` showed
the colliding array's linked address landing inside $4000-$43E7.
Confirmed and localized further with a minimal, targeted headless-VICE
probe (bypassing the full test harness): a hand-written `.vmon` script
that pokes `render_mode` directly, then does a `goto`/`bsave` pair
*per individual frame* instead of letting several frames elapse before
one dump -- e.g.

```
fill <render_mode addr> <render_mode addr> 2
watch store dd00 dd00
goto
bsave "scr_after_1.bin" 0 4000 43e7
goto
bsave "scr_after_2.bin" 0 4000 43e7
```

Comparing the dumps frame-by-frame showed buffer B's screen RAM
perfectly correct right after its *own* draw, then partially reverted
purely from buffer A's *next* frame executing -- a strong, specific
signal that pointed straight at "something buffer-A-related is writing
into buffer-B's address range," well before knowing it was a
linker-placement issue at all.

**Fix**: all four scan-conversion arrays now live at explicit fixed
addresses (`#define SCAN_XMIN ((int16_t *)(SCRATCH_BASE)` etc. in
`src/main.c`) in the unused gap between `BUF_A_SCREEN` ($4000-$43E7)
and `BUF_A_BITMAP` ($6000-$7FFF) -- outside both windows the VIC
actually reads, same manual-addressing style as the buffers
themselves. Addresses are computed from one `SCRATCH_BASE` plus
running offsets, not independently hand-typed literals, specifically
so a later addition can't silently drift into an earlier one's space.
On top of that, a project-local `src/link.ld` (see that file's own
comment, and the one above `-Wl,-L,src` in `Makefile`/
`tools/vice_harness.py`) shrinks the linker's usable RAM region to end
at $3FFF, so any *future* BSS growth past that point becomes a hard
link error ("region `ram' overflowed") instead of silent corruption.

## llvm-mos's "imaginary register" zero-page pool is not interrupt-safe

Two related bugs, both hit while adding Stage 2's ALM (Alternate Line
Method) raster-IRQ chain to `irq_handler()` in `src/main.c`, both
diagnosed with the same frame-by-frame dump technique described above.
Worth knowing about before writing *any* interrupt handler with
llvm-mos that shares state with the rest of the program.

### Bug 1: a plain global can get auto-placed into the wrong zero-page pool

`ALM_YMIN` and its siblings started as plain `static volatile uint8_t`
globals. `nm -n` showed the compiler had placed *one* of them (only
that one) at zero page $33 -- in the SDK's "extra zero page BSS" pool,
the same pool it reuses for *unrelated* functions' locals under the
assumption that two pieces of code never active "at the same time" can
safely share a slot. That assumption holds for normal synchronous
call/return control flow; it doesn't hold for a variable also written
from an asynchronously-firing interrupt. Fixed the same way as the
scan-conversion arrays above: explicit fixed addresses instead of
letting the compiler choose.

### Bug 2: the compiler's own codegen shares scratch with the SDK's memset()/memcpy()

The bigger one, and *not* fixed by Bug 1's remedy. llvm-mos keeps a
small pool of "imaginary registers" in zero page ($02-$25, 36 bytes --
see `mos-platform/*/lib/imag-regs.ld` in the SDK) that the compiler
uses as scratch for practically any expression needing a temp --
including inside the SDK's own `memset()`/`memcpy()`, which use $04/$05
as their *live destination pointer* while a copy loop is running
(confirmed by disassembling `__memset`: `sta ($4),y`).

`irq_handler()`'s own compiled body used that same $04 as scratch for
an 8-bit `>=` comparison between two memory values (`ALM_LINE >=
ALM_YMAX`) -- confirmed by disassembling several different ways of
writing that comparison; all of them picked $04 in this compiler,
regardless of how the operands were declared (plain globals, fixed
addresses, locals -- doesn't matter). Minimal repro that shows the
pattern in isolation:

```c
static volatile uint8_t a, b;
volatile uint8_t out;
__attribute__((noinline)) void cmp(void) {
  if (a >= b) { out = 1; } else { out = 2; }
}
```
compiles (at `-Os`, this SDK's clang) to `ldx a; ldy b; sty $4; cpx $4;
...` -- loading `b` into a zero-page temp before comparing, instead of
the seemingly-obvious `cpx b` (a valid 6502 addressing mode). Neither
usage (memset's or the comparison's) is a bug on its own; the collision
only exists because an interrupt can fire *while* the other one is
mid-flight.

**Effect**: an ALM IRQ firing in the middle of an unrelated `memset()`
call elsewhere in the program silently clobbered that call's
destination-pointer low byte, so it resumed writing to a near-random
address for the rest of its loop. Same symptom shape as Bug 1 above:
buffer B's screen RAM correct right after its own draw, then partially
reverted to buffer A's *bitmap-clear byte* purely from buffer A's next
frame running its own `memset()` -- with no code path that should ever
connect the two buffers.

**Considered and rejected**: `__attribute__((interrupt))`. It exists
on this target and does the right kind of thing -- inspecting its
generated prologue on a standalone test function showed it explicitly
saving `$04` (`lda $4; pha`) before use, exactly the protection needed.
But it also re-pushes A/X/Y and generates a function that ends in a
plain `RTI`, which conflicts with this handler's actual entry/exit
convention: it's reached via a `jmp` from the Kernal's IRQ stub, which
has *already* pushed A/X/Y itself, and must exit via `jmp $ea81` (the
Kernal's matching restore-and-RTI), not a second, redundant RTI.

**Fix**: save/restore the *entire* imaginary-register pool ($02-$25,
36 bytes) by hand, in inline asm, around `irq_handler()`'s whole body
-- deliberately the whole pool, not just the one register this
particular build happens to need, since a future edit to the function
could get a different expression allocated to a different register
with no compile-time signal that it needs the same protection. Cost:
~1100 extra cycles per firing (`RasterIrqTests.MAX_SAFE_IRQ_CYCLES` in
`tests/test_regressions.py` moved 1000 -> 1400 to match), only
affordable at all because `MODE_GOURAUD`'s ALM chain already requires
`MAX_TURBO_SPEED_INDEX`.

## Two different STOPWATCH cycle counts for "one Gouraud frame" -- and why they don't contradict each other

Two rounds of ad hoc profiling (ALM A/B cost isolation, then a
rotate/light/fill/HUD breakdown, both via `tools/vice_harness.py`'s
underlying technique -- a `watch store dd00 dd00` armed on the
buffer-flip register, with the monitor's cycle-accurate STOPWATCH
counter read at each stop) produced numbers that look contradictory at
a glance: one full `MODE_GOURAUD` frame costing "~6-8 million cycles"
in one measurement and "~137,000-177,000 cycles" in another. Both are
correct measurements of the same STOPWATCH counter on the same code --
they differ because they were taken under different emulator
configurations, and that configuration must always be stated alongside
any cycle number from this codebase or the two will look like
conflicting results instead of the same fact measured two ways:

- **No `-C64UTurbo`, plain `x64sc -default`** (1x speed, CPU and VIC-II
  share one clock 1:1, matching stock C64/plain-VICE hardware): a full
  `MODE_GOURAUD` frame costs on the order of 6-8 million STOPWATCH
  cycles. `MODE_GOURAUD` explicitly requires turbo to look and behave
  correctly on real hardware (see `MAX_TURBO_SPEED_INDEX`'s comment) --
  running it without turbo isn't just "slower", it changes the ALM
  raster IRQ's own behavior: `ALM_ACTIVE` stays published from one
  buffer flip to the next, and at 1x speed that span covers *hundreds*
  of real PAL frames (one flip-to-flip render takes several real
  seconds at 1MHz), so the chain keeps re-triggering, aliased and
  degraded, throughout the entire draw -- not the clean "fires once,
  ~150 lines, done" shape it has under turbo. A no-turbo cycle count is
  still useful as a rough, turbo-invariant *ordering* check (which
  version is faster than which), but isn't representative of deployed
  ALM behavior or real per-bucket costs.
- **`-C64UTurbo` + `$D031` poked to `MAX_TURBO_SPEED_INDEX` (15)**,
  matching how the program itself configures speed for `MODE_GOURAUD`
  (see `poll_mode_keys()`'s '3'-key handler): the same full frame costs
  ~137,000-177,000 STOPWATCH cycles -- roughly 45-50x fewer. This
  isn't a measurement error: the C64U turbo patch decouples the CPU's
  clock from the VIC-II's (matching real Ultimate 64/Elite-II turbo
  hardware), so pure CPU work that doesn't contend for the shared bus
  effectively executes "for free" in this shared cycle-accounting
  domain, while the VIC-II's own raster timing is unaffected. Cross-
  checked against the live FPS HUD: 137,592 cycles / 19,656 (one
  nominal PAL frame's cycles at 1x) ≈ 7.0 real PAL frames per logical
  frame, matching an observed "F07" (7 FPS) HUD reading almost exactly
  -- good evidence the counter is being read correctly, not just an
  unexplained discrepancy. This is the number that matters for
  understanding deployed performance and for comparing sub-stage
  costs against each other (e.g. the rotate/light/fill/HUD breakdown
  below), since it reflects the actual turbo-enabled operating regime.
  Frame-to-frame variation even within one steady rotation (observed:
  ~118K up to ~177K across consecutive frames) is real too, not noise
  -- it tracks the cube's currently-visible face area, confirming the
  cost is genuinely rasterizer-proportional (more/larger filled faces
  = more STOPWATCH cycles), not a fixed per-frame constant.

**Rule of thumb for future profiling**: always state whether a cycle
number was taken with or without `-C64UTurbo` (and, if with, at what
`$D031` index) right next to the number itself -- never write down a
bare cycle count without it.

**One frame's cost breakdown**, turbo-enabled, one sampled rotation
angle (176,904 cycles total; bracketed via `until <entry>` + `return`,
VICE's step-out command -- it correctly tracks call depth through
nested calls, unlike a naive "run until the next RTS"):

| stage | cycles | share |
|---|---:|---:|
| bitmap clear + frame setup | 4,892 | 2.8% |
| `rotate_and_project()` | 393 | 0.2% |
| `light_gouraud_vertices()` | 569 | 0.3% |
| culling (before 1st visible face) | 185 | 0.1% |
| `fill_face_core()`, one face (edge setup + Gouraud fill) | 71,309 | 40.3% |
| remaining visible faces (cull+fill) | 82,188 | 46.5% |
| HUD + housekeeping + vblank-sync epilogue | 17,368 | 9.8% |

`-Os` inlined `light_gouraud_vertices()`, `edge_scan_i()`, and
`fill_row_gouraud()` into their respective callers, so only
`rotate_and_project()`, `draw_faces_core()`, and `fill_face_core()`
survive as separately-bracketable symbols -- the edge-setup/pure-fill
split within `fill_face_core()` would need a forced `noinline` rebuild
to isolate further. **Takeaway for the blog post**: nearly 87% of the
frame is spent rasterizing shaded faces; the 3D transform and lighting
math combined are under 1%. On a 6502, getting pixels on screen is the
real problem, not the "interesting" 3D math.

**Follow-up**: disassembling `gouraud_pack_byte()` (the above numbers'
build) showed the per-pixel DDA step as a full 32-bit add plus two
multi-byte signed compares against `GOURAUD_THRESHOLD`, four times per
packed byte -- expensive on a register-starved 6502. Narrowed to a
16-bit, `GOURAUD_FRAC_BITS`-fractional-bit fixed point by right-
shifting `vertex_dot[]`-scale values by `GOURAUD_INTENSITY_SHIFT`
first (see that constant's comment in `src/main.c` for the provably-
safe bound, derived from `vertex_dot[]`'s own established ~+-10279
range -- not just empirically hoped). Re-disassembled after: the add
is now a clean 2-byte `adc`/`tax` pair, and each threshold compare a
2-byte `cpx`/`sbc` pair -- the minimum possible for a 16-bit signed
compare. Re-profiled at the *same* rotation angle (frame index is
deterministic -- `angle_x`/`angle_y` advance by a fixed +1/+2 per
frame regardless of wall-clock timing, so bracketing the Nth
post-mode-switch frame in two separate runs compares the same visible
geometry): `rotate_and_project()`/`light_gouraud_vertices()`/culling
were unchanged (393->394, 569->544, 185->110 -- all near-noise, as
expected for untouched code), confirming the two runs really did land
on the same frame. The combined fill cost (`fill_face_core()` across
all visible faces) dropped **153,497 -> 111,002 cycles, a 27.7%
reduction** -- solid, and entirely attributable to the narrower DDA
alone (no other change touched the fill path). The apparent
HUD+housekeeping-bucket change (17,368 -> 1,019) in the same run is
*not* a real effect worth reporting on its own: that bucket's tail end
is `wait_raster(250)`, a busy-poll for an absolute raster line, whose
cost is `(target_cycle - current_cycle) mod 19656` -- a sawtooth that
depends on exactly which cycle the fill phase happens to finish on,
not on how much real work happened. Don't compare that bucket
run-to-run without accounting for this.

**A second follow-up, and a real limitation of this whole
STOPWATCH-bracketing technique**: replacing `gouraud_dither_code()`'s
two signed compares with one `gouraud_code_lut[]` indexed load (see
that array's comment) was re-profiled the same way -- and came back
*worse* (fill cost 111,002 -> 121,173 cycles), which looked like a
real regression until `rotate_and_project()`'s own bracket, unchanged
source code between the two builds, also came back different (394 vs
544 cycles -- a genuine ~40% swing on code that wasn't touched). That
rules out a real regression and points at the actual cause: `-Os`'s
whole-program register allocation (which llvm-mos "imaginary
register", $02-$25, each temporary gets -- see the imaginary-register
section above) can shift for a function when *unrelated* code changes
elsewhere in the same translation unit, changing its cycle cost by a
similar margin to the effect being measured. STOPWATCH-bracketing two
different *builds* is reliable for large effects (the original 32-bit
DDA fix, ~27% and up) but isn't trustworthy at the 10-30% scale
without also sanity-checking an unrelated, unchanged bracket in the
same run -- if that one moved too, the comparison is confounded and a
different method is needed.

**What settled it instead**: direct disassembly, which is exact and
build-local (no cross-build confound possible). `gouraud_pack_byte()`
-- by this point handling all 4 pixels' `gouraud_step()` logic inlined,
not via calls -- shrank from 480 bytes (DDA-only) to 255 bytes
(DDA+LUT), and the signed-compare instruction pattern
(`cpx`/`sbc`/`bvc`/`eor #$80`) that appeared 4 times in the DDA-only
version doesn't appear anywhere in the DDA+LUT version at all -- fully
eliminated, replaced by one `lda gouraud_code_lut,x` per pixel. A
~47% code-size reduction with the known-expensive instruction pattern
completely gone is strong, build-independent evidence of a real win,
even without a trustworthy STOPWATCH number to quote alongside it.
