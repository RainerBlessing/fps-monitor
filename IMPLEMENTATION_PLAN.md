# Shading Modes Roadmap (wireframe-cube)

Extends the existing wireframe/flat-shading comparison (keys '1'/'2')
with progressively more expensive per-pixel shading, to keep making
the FPS cost of each technique directly visible against the cheaper
ones -- the whole point of this demo. Each stage is a new render mode,
selectable independently, never replacing an earlier one.

Constraint that shapes every stage below: VIC-II multicolor bitmap
mode gives only 4 fixed pixel codes per 8x8 cell (see `mc_clear_mask`/
`MC_WRITE` in src/main.c), and the current architecture deliberately
gives those codes *global*, not per-cell, meaning to eliminate C64
color clash by construction (see `mc_clear_mask`'s comment). Any mode
that needs more than ~4 simultaneous shades on screen has to either
accept clash again, or fake extra shades via dithering -- that
tension is the actual hard part of stages 2-4, not the lighting math
itself. Stage 2 resolves it without touching per-cell color RAM: ALM
(Alternate Line Method) widens the *palette* by alternating a global
VIC-II register between two luminance-matched colors per raster line
(PAL chroma blending, real signal-level averaging, not an optical
illusion), and ordinary per-pixel ordered dithering then does the
within-scanline gradient across that wider palette -- global-register
writes per line, still no per-cell color RAM.

## Stage 1: Lit Flat Shading
**Goal**: Replace flat mode's fixed dark-blue fill with real per-face
lighting -- a face's brightness changes visibly as the cube rotates,
instead of being a static color.
**Approach**: Compute each face's 3D normal (cross product of two
edge vectors in `cube_verts` space, rotated the same way vertices are
in `rotate_and_project()`) and dot it against a fixed light direction.
Map the result to one of the existing 4 pixel codes' fixed colors
(e.g. 2-3 brightness buckets) via `face_pixel_code[]`, chosen fresh
per face per frame instead of the current static assignment. No new
pixel codes needed -- reuses MC_FG/MC_FACE_B's existing color slots,
so it's additive to the current architecture, not a rework of it.
**Success Criteria**: Visibly different face brightness during
rotation in the visible GTK3+turbo VICE window; no regression in
wireframe or existing flat mode; FPS cost of the extra per-face dot
product is measurable via the HUD but doesn't collapse the frame rate
at >=10MHz turbo.
**Tests**: Extend `FlatShadingTests` (tests/test_regressions.py) with
a case that forces two different rotation angles via the same
render_mode-poke technique and asserts the resulting fill codes
actually differ between them (proves lighting responds to rotation,
not just a compile-time constant).
**Status**: Complete. `light_faces()` rotates each face's object-space
normal (`face_normals[]`) via a `rotate_vec()` helper shared with
`rotate_and_project()`, dots it against a fixed `light_dir[]`, and
picks MC_FG (`FLAT_FACE_COLOR_A`, now `COLOR_LIGHTBLUE`) or MC_FACE_B
(`FLAT_FACE_COLOR_B`, `COLOR_BLUE`) by sign. `FlatShadingTests.
test_face_lighting_changes_with_rotation` verifies this via two
`face_pixel_code[]` samples 45 dd00-triggered frames apart (chosen to
exceed this light_dir's 42-frame worst-case no-change run, found via
a Python model of the fixed-point rotation math). All 9 regression
tests pass (`make test`); verified visually in the GTK3+turbo VICE
build.

## Stage 2: Gouraud Shading (ALM-extended ramp, dithered)
**Goal**: Per-vertex lighting interpolated across each face, so
shading varies smoothly within a face instead of being flat per-face
-- with a wider apparent shade ramp than the 4 raw multicolor codes
allow.
**Approach**: Compute per-vertex intensity (same normal/light dot
product as Stage 1, but per vertex, averaging adjacent face normals
or using vertex normals directly). Extend `edge_scan()`/`fill_row()`
to interpolate intensity alongside x per scanline (same integer-DDA
idea already used for x), mapping the interpolated value onto a shade
ramp and ordered-dithering between adjacent ramp entries, keyed by
screen x/y parity -- a classic C64 demo-scene technique for faking
gradients within a fixed palette.

To widen that ramp beyond the 4 fixed multicolor codes without
touching per-cell color RAM, extend it with ALM (Alternate Line
Method): a raster IRQ alternates one VIC-II color register (e.g.
$D021) between two luminance-matched hardware colors on successive
scanlines, restricted to the cube's screen region. PAL's chroma delay
line then blends the two colors' hue/saturation -- a real
signal-level average on PAL hardware, not just an optical illusion --
synthesizing extra ramp steps as long as the source pair shares
luminance. This is one global-register write per affected scanline,
not a per-cell color RAM rewrite, so it stays far cheaper than full
FLI and doesn't reintroduce per-cell clash; it only adds
vertically-uniform ramp steps, so the existing per-pixel horizontal
dither still supplies the within-scanline gradient on top of it.
Reference for which VIC-II color pairs blend cleanly: Michael Steil's
color-mixing reference (https://www.pagetable.com/c64ref/colors/)
documents alternating-line/column and checkerboard mixes -- its exact
resulting color-count figures come from an interactive tool and
weren't independently confirmed here, so spot-check any specific
count empirically (headless-VICE bitmap dump) before quoting it in
the blog post.

Implemented so far (2026-09-08): the software half only -- per-vertex
lighting (`light_gouraud_vertices()`), per-scanline intensity
interpolation (`edge_scan_i()`/`SCAN_IMIN[]`/`SCAN_IMAX[]`), and
per-pixel ordered dithering between the existing MC_FG/MC_FACE_B codes
(`gouraud_dither_code()`/`fill_row_gouraud()`), wired up as `MODE_GOURAUD`
('3' key). ALM is NOT implemented yet -- this stage currently only
dithers between the *same two* fixed colors flat mode already has, so
the extra shade *steps* ALM would add are still missing; what's here
is the interpolation/dithering machinery ALM will plug into. Verified
via `GouraudShadingTests` in tests/test_regressions.py (`make test`),
in particular `test_dithering_produces_more_mixed_cells_than_flat_mode`
proving genuine intra-face variation, not a flat fill relabeled.

Two infrastructure issues hit and fixed along the way, worth knowing
about before extending this further (ALM will add more of both kinds
of cost):

  - **Memory layout**: adding this stage's scanline accumulators as
    plain `static int16_t[200]` arrays let the linker's normal BSS
    placement grow past $4000 -- which src/main.c manually reserves
    for the VIC-II double buffers (BUF_A_SCREEN etc.) via hardcoded
    pointers, a reservation the linker has no idea about. That silently
    corrupted screen RAM (see SCAN_XMIN's comment in main.c for the
    full diagnosis). Fixed two ways: (a) all four scan accumulators
    (SCAN_XMIN/SCAN_XMAX/SCAN_IMIN/SCAN_IMAX) now live at hardcoded
    addresses in the unused gap between BUF_A_SCREEN and BUF_A_BITMAP,
    the same manual-addressing style as those buffers; (b) a new
    project-local `src/link.ld` (built via `-Wl,-L,src`, see its
    comment for why not `-T`) shrinks the linker's usable RAM region to
    end at $3FFF, so any *future* BSS growth past that point is a hard
    link error instead of silent corruption.
  - **Harness timeout**: a Gouraud frame's per-pixel 32-bit divide
    (`fill_row_gouraud()`) costs ~25-30s of *real* wall-clock time under
    tools/vice_harness.py's monitor/checkpoint overhead -- a genuine
    reflection of the cost this stage exists to make visible, not a
    bug. The harness's Gouraud dump section was kept to the minimum 2
    goto's needed (not 6, unlike the flat section -- see that section's
    comment in vice_harness.py), and run_vice()'s subprocess timeout was
    raised 240s -> 360s to give headroom.

Visual bug found and fixed after the above (2026-09-09): a bright
diagonal "streak" artifact cutting across faces, initially suspected
to be an interpolation overflow/wraparound bug. Ruled out empirically,
not by inspection alone -- a from-scratch Python model of the exact
fixed-point pipeline (including the 16-bit truncating multiply
`rotate_vec()` relies on) found zero non-monotonic scanline rows
across 21760 face-renders spanning the full rotation space, and the
raw unthresholded gradient (10 debug shade levels, no dithering) was
perfectly smooth for the specific face that looked wrong on screen.
The actual cause: `GOURAUD_DITHER_AMPLITUDE` was 3000, but a face's
on-screen `vertex_dot[]` range varies a lot by orientation (roughly
1000 to 14500+) -- for a wide-range face the +-3000 transition band
covered 40%+ of it, a big busy checkerboard swath instead of a thin
seam. In general, for a per-pixel bias of amplitude A added before a
threshold at gradient dI/dx, the transition band's on-screen width is
approximately `2*A / |dI/dx|` -- the smaller the gradient, the wider
the band, which is why this only showed up badly on some faces/angles
and not others. Fixed by lowering `GOURAUD_DITHER_AMPLITUDE` to 800
(confirmed via the same Python model: the band shrinks from dozens of
columns to a handful).

That fix is a stopgap, not the principled long-term answer: right now
there's exactly one quantization boundary (the zero crossing between
MC_FG/MC_FACE_B), so "amplitude relative to face span" was the only
reference point available. Once ALM (above) adds real shade *steps*,
`GOURAUD_DITHER_AMPLITUDE` should be re-derived from the width of one
quantization step (e.g. `shade_step / 3` to `shade_step / 4`) instead
of picked as an independent constant -- dithering exists to blur one
quantization boundary, not to stand in for a large fraction of the
underlying gradient.

Separately (do not try to fix this via the dithering amplitude --
it's a different mechanism): a visible quad/triangle seam on some
faces, e.g. the top face at some angles. Root cause: this fills each
face as one bilinear-ish quad via independent per-edge interpolation
(`edge_scan_i()`/`fill_row_gouraud()`), not a proper 2-triangle
barycentric split -- 4 arbitrary corner intensities generally can't
lie on one plane, so how the quad is implicitly "creased" shows up as
a seam, most visible when corner intensities differ a lot (seen in the
wild: -5400/5010/9150/-1260 on one face). The real fix is splitting
each face into 2 triangles (shared diagonal, matching corner values on
both sides by construction) with true barycentric interpolation --
not attempted yet, tracked here as a known Stage 2 limitation rather
than folded into a future stage number, since it's a correctness
improvement to the existing approach, not a new shading technique.

DCM (Dynamic Chequerboard Method -- an A/B checkerboard swapped every
frame) is a documented alternative that tolerates larger luminance
differences between the mixed pair, at the cost of visible 50Hz
flicker. Rejected for this stage (a continuously-viewed rotating
object, not a short flash-effect) but worth keeping for a future
short-effect variant.
**Key risk**: Dithering between codes on a per-pixel basis reopens
exactly the color-clash question the fixed-global-code architecture
was built to close (see `mc_clear_mask`'s comment on FLAT_SCREEN_BYTE-
style history in `git log`) -- worth a short design pass before
writing code, not assumed away here. If dithering forces per-cell
color RAM again, that's a real architecture decision, not an
implementation detail. ALM's raster IRQ also needs to stay stable
against the existing double-buffer/raster-sync logic -- a dropped or
late line-color IRQ shows up as a stripe of the wrong blended color,
not a crash, so it's easy to miss without a dedicated check.
**Success Criteria**: A visible gradient across at least one face
during rotation; documented decision on how dithering interacts with
the existing clash-free design; ALM stripe boundaries stay stable
during rotation (no visible tearing from IRQ timing drift); FPS
comparison against Stage 1 shown on the HUD.
**Tests**: A regression test asserting the dithered bitmap for one
face contains more than 2 distinct code values (proves interpolation
is actually happening, not a flat fill mislabeled as Gouraud).
**Status**: Complete (2026-09-09). ALM implemented as designed:
`RASTER_PHASE`/`ALM_ACTIVE`/`ALM_YMIN`/`ALM_YMAX`/`ALM_NEXT_COLOR`/
`ALM_LINE` (fixed addresses, see their comment) drive a single
raster-IRQ state machine in `irq_handler()` that, only while
MODE_GOURAUD is displayed, chains through every scanline the cube's
8-vertex bounding box covers and alternates `VIC.bgcolor0` between
`GOURAUD_ALM_COLOR_A`/`GOURAUD_ALM_COLOR_B` (COLOR_GRAY2/COLOR_LIGHTBLUE
-- the closest luminance pair of all 120 possible C64 color pairs,
computed from the real Colodore palette, not recalled from memory).
The pixel-code palette was reassigned for MODE_GOURAUD to make room:
code 00 (`VIC.bgcolor0`) is the ALM slot instead of background; code
01 (screen RAM high nibble) became background instead; code 10/11 are
two static shade tones (`GOURAUD_SHADE_LO`/`GOURAUD_SHADE_HI`,
COLOR_BLUE/COLOR_CYAN); MODE_GOURAUD draws no face outline (no pixel
code left for one -- see `draw_faces_core()`). `gouraud_dither_code()`
now quantizes into three zones (two dithered boundaries at
`+-GOURAUD_THRESHOLD`) across those four codes instead of one boundary
between two. '3' now also raises turbo to `MAX_TURBO_SPEED_INDEX` (the
board's actual maximum, not just >=10MHz like '2') -- the ALM chain's
per-scanline Kernal-vectored IRQ overhead needs real headroom to keep
up. Verified via the extended `GouraudShadingTests` (`make test`,
13/13) and visually in a `--enable-gtk3ui` build of the local
`-C64UTurbo`-patched VICE checkout (the harness's own
`--enable-headlessui` build has no window at all).

Two serious bugs hit and fixed while wiring this up, both diagnosed via
the same "dump memory between individual `goto`s" technique SCAN_XMIN's
bug used (see that macro's comment) -- worth knowing about before Stage
3/4 add more IRQ-adjacent state:

  - `ALM_YMIN` etc. were originally plain `static volatile uint8_t`
    globals; the compiler auto-placed one of them (only that one) into
    its own "extra zero page" allocation pool, the same pool it reuses
    for *unrelated* functions' locals under the assumption that two
    pieces of code never active at the same time can share a slot --
    an assumption an asynchronously-firing interrupt breaks. Fixed by
    giving all six fixed addresses instead (same technique as
    SCAN_XMIN), removing them from that pool entirely.
  - The much bigger one, and NOT fixed by the above: llvm-mos keeps a
    separate, *always-in-use* pool of "imaginary registers" in zero
    page ($02-$25) that the compiler uses as scratch for practically
    any expression needing a temp -- including inside the SDK's own
    `memset()`/`memcpy()`, which use $04/$05 as their live destination
    pointer while a copy loop runs. `irq_handler()`'s own compiled code
    (something as simple as an 8-bit `>=` comparison -- confirmed to
    reliably pick $04 in this compiler regardless of how the operands
    are declared) used that *same* register, so an ALM IRQ firing in
    the middle of an unrelated `memset()` call elsewhere in the program
    silently corrupted that call's destination pointer, making it
    scribble into essentially random memory (in practice: one buffer's
    screen RAM getting overwritten with a *different* buffer's
    bitmap-clear byte, with no code path that should ever connect the
    two). Fixed by saving/restoring the *entire* imaginary-register
    pool (36 bytes, $02-$25) around `irq_handler()` by hand, in inline
    asm, before/after the Kernal-stub-compatible body -- deliberately
    the whole pool rather than just the one register this build
    happens to use, since a future edit could get a different
    register. This is what `__attribute__((interrupt))` does
    automatically on this target, but that attribute also re-pushes
    A/X/Y and ends in a plain RTI, incompatible with the "entered via a
    Kernal-stub `jmp`, must exit via `jmp $ea81`" convention this
    handler already needs -- see `irq_handler()`'s comment for the
    full account, including the disassembly evidence.
  - Net effect on IRQ cost: RasterIrqTests.MAX_SAFE_IRQ_CYCLES rose
    1000 -> 1400 to cover the ~1100-cycle measured cost of that
    save/restore -- still nowhere near the 19656-cycle hard ceiling,
    and only payable at all because MODE_GOURAUD already requires
    turbo (now MAX_TURBO_SPEED_INDEX).

Visual verification and tuning (2026-09-09, after the imaginary-register
fix made the ALM effect visible at all): the first real render showed
visible horizontal A/B stripes rather than a blended tone, prompting a
dedicated diagnostic, `MODE_ALM_TEST` ('4' key -- see
`draw_alm_test_pattern()`'s comment) -- a controlled side-by-side of
solid-A / ALM-alternating / solid-B bands, isolating the ALM raster
chain from the rest of the renderer. That surfaced one real bug (fixed):
`MODE_ALM_TEST`'s bitmap clear used code 00 like wireframe/flat instead
of code 01 like MODE_GOURAUD, so margins outside its bands (ALM_ACTIVE
being unconditionally true in this mode means `irq_handler()`'s
background-restore branch never runs) showed a stale, un-alternated
leftover ALM color across the full screen width -- confirmed via a
headless bitmap dump showing the actual 3-band pixel-code layout was
correct all along; the visible defect was only in the undrawn margin.
With that fixed, ALM read as intended: a genuine blended intermediate
tone, not stripes -- confirmed on the real cube render too (GRAY2/
LIGHTBLUE reading as a smooth grey step between the static COLOR_BLUE/
COLOR_CYAN shade bands). `GOURAUD_DITHER_AMPLITUDE` tuned down again,
800 -> 550, once the transition zones were finally visible clearly
enough to judge (narrower, less texture-heavy dithered bands on both
sides of the ALM zone). `MODE_ALM_TEST` is left in the source as a
permanent diagnostic tool for retuning `GOURAUD_ALM_COLOR_A/B` --
edit those two `#define`s and rebuild, no code changes needed.

External code review (2026-09-09) of the above found one correctness
bug and one performance issue worth fixing before moving on, plus a
double-buffering bug found separately; addressed in priority order:

  - **ALM phase parity**: `ALM_NEXT_COLOR` at the start of each ALM
    chain was always set to `GOURAUD_ALM_COLOR_A`, regardless of
    `ALM_YMIN`'s own screen-line parity -- since `ALM_YMIN` shifts as
    the cube rotates, this let the A/B assignment on any given physical
    scanline flip from frame to frame, a source of shimmer independent
    of the dithering itself. Fixed by locking the phase to
    `ALM_YMIN`'s own parity (`(ALM_YMIN & 1) ? COLOR_B : COLOR_A`), the
    same screen-space anchoring `gouraud_bayer2x2[]` already uses for
    its x&1/y&1 dither pattern.
  - **Color RAM double-buffering bug**: `COLOR_RAM` ($D800) isn't
    bank-switched -- it's one physical array shared by both VIC banks
    -- so the `memset()` on a render-mode switch was previously applied
    immediately, while the *old* front buffer was still displayed,
    corrupting what was currently on screen for up to one frame. Fixed
    by splitting the decision (compute `pending_color_ram_change`
    where the mode switch is detected) from the effect (apply the
    `memset()` inside the existing SEI-protected vblank/flip block,
    atomically with the CIA2 bank flip and the ALM state publish).
  - **Gouraud fill performance**: `fill_row_gouraud()` did one 32-bit
    integer division per pixel to interpolate intensity, and wrote one
    pixel at a time via masked read-modify-write even in the interior
    of a span. Reworked to match `fill_row()`'s existing fast-path
    structure: an 8.8 fixed-point DDA (one division per *row*, then
    pure addition per pixel, via new `gouraud_step()`) replaces the
    per-pixel divide, and interior bytes fully covered by the span are
    packed 4-pixels-to-a-byte (`gouraud_pack_byte()`) and written with
    a single plain store instead of 4 masked RMW cycles -- only the (at
    most two) partial edge bytes of a span still need per-pixel masked
    writes. Measured (isolated STOPWATCH probes, not just theoretical):
    per-Gouraud-frame cost dropped roughly 3-4x (~20-25M cycles before,
    ~6-8M after); full `make test` wall-clock dropped from the
    ~280s-class baseline to a clean 127.8s run, all 13 tests still
    passing.
  - **Cleanup**: consolidated the four SCAN_X*/SCAN_I* and six ALM
    state addresses from independently-hand-maintained literal hex
    constants into offsets from one `SCRATCH_BASE`; verified via `nm`
    that `raster_ticks`/`second_flag` land in plain BSS, not zero page,
    with no overlap; moved the long forensic bug-history accounts (the
    two bullet points above this note, and the imaginary-register /
    memset collision) into `docs/development-notes.md`, leaving short
    pointers in `src/main.c`; fixed stale comments describing
    MODE_GOURAUD as sharing MODE_FLAT's two fixed colors (it has had
    its own four-code palette since ALM landed) and describing
    `MODE_ALM_TEST` as temporary (it's a permanent tuning tool, per the
    note above).

  Deliberately not done this round (per reviewer's own priority
  ordering): rewriting the ALM raster-IRQ fast path in hand-written
  assembly to avoid the imaginary-register save/restore cost on every
  ALM line -- worth doing once profiling says it's the next bottleneck,
  not before; and the known quad/triangle barycentric interpolation
  seam noted above -- a correctness improvement to defer until after
  the IRQ path is settled.

## Stage 3: C64U Custom-Palette Gouraud (hardware-specific variant)
**Goal**: A third comparison point beyond "Stage 2 on any C64" --
replace the 16 stock VIC-II hardware colors with a custom-authored
16-step material ramp (e.g. dark blue -> light blue -> white) via the
Ultimate 64's palette feature, giving the same Gouraud shading code a
genuinely continuous-looking ramp instead of a handful of dithered
VIC-II colors. Explicitly C64U-only ("Made for C64U") and not meant
to look the same on original hardware -- that contrast is the point
of the comparison.
**Approach**: Author a 16-color custom ramp and apply it once, before
the cube starts rendering -- not reprogrammed per-frame, and not
something the renderer itself knows about. Two mechanisms exist, both
verified against the current Ultimate documentation:

  (a) `.vpl` file: load one via the U64 file browser/config menu
      ("Apply Palette" / "Set as Default", needs U64 core >=1.41 /
      app firmware >=3.10), or push it via the U64 REST API. Static
      for the whole session once applied.
  (b) UCI runtime command: the 6502-side Ultimate Command Interface's
      Control Target (target byte $04, registers from $DF1C) has
      documented palette commands -- CTRL_CMD_GET_PALETTE ($51),
      CTRL_CMD_SET_PALETTE ($52, one 48-byte RGB-triple block for all
      16 C64 color numbers 0-15), CTRL_CMD_SET_PALETTE_COLOR ($53,
      6 bytes: `$04 $53 index R G B` for a single slot), and
      CTRL_CMD_RESET_PALETTE ($54) -- confirmed present with these
      exact codes in the current docs
      (https://1541u-documentation.readthedocs.io/en/latest/uci/control_target.html),
      including a worked 6502 assembly example. So a per-frame
      in-program palette effect *would* be technically possible after
      all -- correcting the earlier claim that the palette can't be
      touched from a running program.

  Despite (b) being available, Stage 3 deliberately doesn't use it
  from inside the renderer: the point of this stage is an A/B/C
  comparison where Stage 2's and Stage 3's *rendering* code is
  identical and only the color meaning differs, so the harness applies
  the palette once as a separate step ahead of time -- either (a), or
  a tiny separate UCI loader that issues one SET_PALETTE call before
  jumping to the unmodified `cube.prg` -- rather than folding a UCI
  call into the renderer itself. Ship `palettes/wireframe-cube-ramp.vpl`
  for (a); either path keeps the cube's render code identical to
  Stage 2 (or even Stage 1) -- only the meaning of each color index
  changes.
**Success Criteria**: Visually smoother-looking shading ramp than
Stage 2 on the same hardware, attributable purely to the custom
palette (same shading code/intensities, only the palette differs) --
an A/B/C screenshot comparison (stock palette, Stage 2 ALM+dither,
custom C64U palette) as the blog post's punchline.
**Tests**: A harness test that pushes the custom `.vpl` (skipped when
no real U64 REST endpoint is configured) and asserts the bitmap
dump's color-*index* bytes are unchanged from the Stage 2 baseline --
proves this stage is a pure palette swap, not a code fork.
**Status**: Not Started

## Stage 4: Phong Shading (comparison-only mode)
**Goal**: Per-pixel normal interpolation + lighting -- not meant to
run smoothly, meant to be the "this is what real per-pixel lighting
costs on a 6502 with no FPU" data point the FPS HUD makes visible.
**Approach**: Interpolate normals (not just intensity) across each
scanline the way Stage 2 interpolates intensity, then compute the
lighting dot product per pixel instead of per vertex. Expect this to
need fixed-point (no float on 6502) and to be the most expensive mode
by a wide margin.
**Success Criteria**: Runs (doesn't crash/hang) and produces
correctly-lit output on at least one static frame, verified via the
same headless-VICE memory-dump methodology as the other modes; FPS
HUD reading is expected to be low and that's the point -- no
performance target here, just correctness of the shading math itself.
**Tests**: A single-frame correctness check (poke render_mode + a
fixed rotation angle, dump the bitmap, verify pixel intensities follow
the expected per-pixel lighting gradient) rather than an FPS
assertion, since "correctly slow" is the expected outcome.
**Status**: Not Started

---
Update each stage's Status as work proceeds; remove this file once all
four are Complete.
