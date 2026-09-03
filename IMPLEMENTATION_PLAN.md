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
tension is the actual hard part of stages 2 and 3, not the lighting
math itself.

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

## Stage 2: Gouraud Shading (dithered)
**Goal**: Per-vertex lighting interpolated across each face, so
shading varies smoothly within a face instead of being flat per-face.
**Approach**: Compute per-vertex intensity (same normal/light dot
product as Stage 1, but per vertex, averaging adjacent face normals
or using vertex normals directly). Extend `edge_scan()`/`fill_row()`
to interpolate intensity alongside x per scanline (same integer-DDA
idea already used for x). Since multicolor's 4 codes can't represent
a continuous gradient, approximate extra shades with an ordered dither
pattern between two adjacent fixed codes, keyed by screen x/y parity
-- a classic C64 demo-scene technique for faking gradients within a
fixed palette.
**Key risk**: Dithering between codes on a per-pixel basis reopens
exactly the color-clash question the fixed-global-code architecture
was built to close (see `mc_clear_mask`'s comment on FLAT_SCREEN_BYTE-
style history in `git log`) -- worth a short design pass before
writing code, not assumed away here. If dithering forces per-cell
color RAM again, that's a real architecture decision, not an
implementation detail.
**Success Criteria**: A visible gradient across at least one face
during rotation; documented decision on how dithering interacts with
the existing clash-free design; FPS comparison against Stage 1 shown
on the HUD.
**Tests**: A regression test asserting the dithered bitmap for one
face contains more than 2 distinct code values (proves interpolation
is actually happening, not a flat fill mislabeled as Gouraud).
**Status**: Not Started

## Stage 3: Phong Shading (comparison-only mode)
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
three are Complete.
