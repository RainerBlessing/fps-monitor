#!/usr/bin/env python3
"""
Regression tests for the wireframe-cube demo (src/main.c), covering
bugs that were actually hit during development:

  (a) frame 1 is not blank -- screen RAM must contain drawn geometry
  (b) no garbage on startup -- the display is initialized before the
      first raster IRQ enables it
  (c) the double-buffer flip actually alternates the VIC bank between
      frames
  (d) no cycle overrun -- the raster IRQ completes before the next one
      fires
  (e) flat-shading mode (render_mode == MODE_FLAT) actually fills and
      outlines faces, in the fixed global pixel codes -- not the
      per-cell color-clash design an earlier version had, whose
      failure mode (thin faces losing almost all their color) was
      only ever visible by eye, never caught by (a)-(d)

All are checked from one headless VICE run (see tools/vice_harness.py)
-- no GUI, no screenshots. Run via `make test`.
"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import vice_harness  # noqa: E402

RESULT = None


def setUpModule():
    global RESULT
    RESULT = vice_harness.run_harness()


class FirstFrameTests(unittest.TestCase):
    def test_frame1_bitmap_not_blank(self):
        """(a) Screen RAM must contain drawn geometry on frame 1, not a
        blank buffer. Bug history: the cube used to appear one frame
        late because the buffer flip was enabled before the first
        draw completed."""
        nonzero = sum(1 for b in RESULT["frame1_bitmap"] if b)
        self.assertGreater(
            nonzero, 0, "frame 1 bitmap buffer is entirely blank at the "
            "moment bitmap mode was enabled"
        )

    def test_no_startup_garbage(self):
        """(b) Display must be initialized (buffers memset + drawn)
        before the first raster IRQ enables it -- not showing whatever
        raw RAM happened to contain. Checked by snapshotting memory at
        the exact instant BMM is enabled (via a $D011 watchpoint, not
        after N frames -- a garbage-then-overwritten first frame would
        be invisible to a later check) and confirming the per-cell
        color RAM is the uniform fill init_buffers() sets, not random
        bytes."""
        screen = RESULT["frame1_screen"]
        self.assertTrue(
            all(b == 0x01 for b in screen),
            "screen/color RAM is not the uniform init_buffers() fill "
            "at the moment the display was enabled -- looks like "
            "uninitialized RAM, not a drawn frame",
        )


class DoubleBufferTests(unittest.TestCase):
    def test_vic_bank_alternates_between_frames(self):
        """(c) Each frame's buffer flip must alternate the displayed
        VIC bank (CIA2.pra bits 0-1), not repeat or drift."""
        bank_bits = [b & 0x03 for b in RESULT["flip_bytes"]]
        self.assertEqual(
            len(set(bank_bits)), 2,
            f"expected exactly 2 distinct bank values across flips, got {bank_bits}",
        )
        for i in range(len(bank_bits) - 1):
            self.assertNotEqual(
                bank_bits[i], bank_bits[i + 1],
                f"bank did not change between consecutive flips: {bank_bits}",
            )


class RasterIrqTests(unittest.TestCase):
    # Was 1000, generous relative to the original ~25-cycle handler.
    # Bumped for MODE_GOURAUD's ALM raster-IRQ chain (IMPLEMENTATION_PLAN.md's
    # ALM step): irq_handler() now saves/restores the full llvm-mos
    # imaginary-register zero-page pool (72 bytes of PHA/PLA, see that
    # function's comment for why -- a real, measured ~1100-cycle cost,
    # not a regression) around every firing, not just the ones that
    # need it, for durability against future edits picking a different
    # scratch register. Still far tighter than one PAL frame (19656
    # cycles) -- this catches real regressions (e.g. accidentally doing
    # frame-drawing work inside the IRQ) without being sensitive to
    # compiler/optimization-level noise. This bracket can catch either
    # the once-per-frame RASTER_FRAME_START tick or a RASTER_ALM_LINE
    # firing (whichever the harness's watch happens to land on, since
    # render_mode is left at MODE_GOURAUD by the time it runs) -- both
    # pay the same fixed save/restore cost, so either is a valid sample
    # for this budget check.
    MAX_SAFE_IRQ_CYCLES = 1400

    def test_irq_handler_completes_within_budget(self):
        """(d) The raster IRQ handler must finish well before the next
        one can fire (one PAL frame = 19656 cycles) -- verified by
        bracketing entry/exit with breakpoints and reading the
        monitor's cycle-accurate STOPWATCH counter, not by assuming."""
        self.assertLess(
            RESULT["irq_cycles"], self.MAX_SAFE_IRQ_CYCLES,
            f"IRQ handler took {RESULT['irq_cycles']} cycles, "
            f"budget is {self.MAX_SAFE_IRQ_CYCLES} "
            f"(hard ceiling: {vice_harness.PAL_CYCLES_PER_FRAME} cycles/frame)",
        )


def multicolor_codes(bitmap_bytes):
    """Every 2-bit multicolor pixel code (0-3, MSB-first) present
    across a raw bitmap dump -- mirrors src/main.c's mc_shift[] packing
    (4 pixels/byte) without needing the actual cube geometry."""
    codes = set()
    for byte in bitmap_bytes:
        for shift in (6, 4, 2, 0):
            codes.add((byte >> shift) & 3)
    return codes


class FlatShadingTests(unittest.TestCase):
    # (FLAT_FACE_COLOR_A << 4) | FLAT_FACE_COLOR_B in src/main.c --
    # COLOR_LIGHTBLUE (0xE, lit faces) / COLOR_BLUE (0x6, unlit faces)
    # since light_faces() started choosing a face's fill code from
    # real per-face lighting (Stage 1 of IMPLEMENTATION_PLAN.md).
    # Update this alongside those #defines if that changes.
    FLAT_SCREEN_BYTE = 0xE6

    # render_mode is forced to MODE_FLAT via a direct memory poke (see
    # vice_harness.generate_vmon), not a simulated '1'/'2' keypress --
    # poll_mode_keys() only ever reads CIA1 and writes this same plain
    # global on a down-edge, so poking it exercises the identical
    # draw_faces_flat() path without faking CIA1 matrix timing. That
    # means these tests cover the rendering pipeline (fill_face(),
    # edge_scan(), outline_edge()), not poll_mode_keys()'s turbo-speed
    # gate or its simultaneous-keypress edge handling -- those are
    # plain integer/edge-detection logic best covered by reading the
    # code, not worth the CIA1-timing complexity to simulate here.
    def test_screen_ram_is_uniform_flat_color(self):
        """Both buffers' screen RAM must be entirely FLAT_SCREEN_BYTE
        once each has been redrawn in flat mode -- not a per-cell mix,
        and not left over from wireframe's DEFAULT_SCREEN_COLOR. Bug
        history: faces were reported not staying "abwechselnd hell-
        und dunkelblau" (alternating light/dark blue) after the
        multicolor conversion; the fix moved color RAM to a single
        global constant so this must now be perfectly uniform."""
        for buf in ("flat_a_screen", "flat_b_screen"):
            with self.subTest(buf=buf):
                screen = RESULT[buf]
                self.assertTrue(
                    all(b == self.FLAT_SCREEN_BYTE for b in screen),
                    f"{buf} is not uniformly 0x{self.FLAT_SCREEN_BYTE:02x} "
                    "-- flat mode's screen RAM should never vary per cell",
                )

    def test_bitmap_not_blank(self):
        """draw_faces_flat() must actually draw something -- not a
        blank frame (e.g. every face wrongly culled as backfacing)."""
        for buf in ("flat_a_bitmap", "flat_b_bitmap"):
            with self.subTest(buf=buf):
                nonzero = sum(1 for b in RESULT[buf] if b)
                self.assertGreater(
                    nonzero, 0, f"{buf} is entirely blank in flat mode"
                )

    def test_bitmap_uses_both_fill_codes(self):
        """Both MC_FG and MC_FACE_B pixel codes must appear -- confirms
        light_faces() is actually picking both the lit and unlit code
        across the visible faces, not collapsing every face to one
        code (e.g. a light_dir[]/sign bug that reads as "lit" for
        everything)."""
        for buf in ("flat_a_bitmap", "flat_b_bitmap"):
            with self.subTest(buf=buf):
                codes = multicolor_codes(RESULT[buf])
                self.assertIn(1, codes, f"{buf} has no MC_FG (01) pixels")
                self.assertIn(2, codes, f"{buf} has no MC_FACE_B (10) pixels")

    def test_bitmap_has_outline_pixels(self):
        """MC_OUTLINE (code 11) must appear -- confirms outline_edge()
        actually draws the pixel-precise face-boundary outline (see
        mc_clear_mask's comment in src/main.c for why this replaced an
        earlier, coarser cell-recoloring design)."""
        for buf in ("flat_a_bitmap", "flat_b_bitmap"):
            with self.subTest(buf=buf):
                codes = multicolor_codes(RESULT[buf])
                self.assertIn(3, codes, f"{buf} has no MC_OUTLINE (11) pixels")

    def test_face_lighting_changes_with_rotation(self):
        """face_pixel_code[] must differ once the cube has rotated
        meaningfully further (see vice_harness.generate_vmon's
        face_codes_early/face_codes_later sampling, 45 frames apart --
        comfortably past the 42-frame worst-case run this exact
        light_dir[]/face_normals[] combination can have with no sign
        change at all) -- the whole point of Stage 1 of
        IMPLEMENTATION_PLAN.md was to replace a static per-face pattern
        with real per-face lighting that responds to orientation, not
        just a one-time computation that happens to look plausible in
        a single frame."""
        self.assertNotEqual(
            RESULT["face_codes_early"],
            RESULT["face_codes_later"],
            "face_pixel_code[] is identical 45 frames apart -- lighting "
            "does not appear to respond to rotation",
        )


def mixed_fill_byte_count(bitmap_bytes, material_codes):
    """Counts bitmap bytes (one multicolor-pixel row of one 8x8 cell,
    see multicolor_codes()'s comment on the 4-pixels/byte packing)
    containing at least two distinct codes from `material_codes` --
    i.e. cells whose pixels are a genuine multi-tone mix from shading
    alone, not just two different faces meeting at a shared cell
    boundary. Flat shading (src/main.c's light_faces()/fill_face(),
    material_codes={MC_FG, MC_FACE_B} = {1, 2}) only ever produces this
    at the rare cell where two differently-lit *faces* share a
    boundary; MODE_GOURAUD's per-pixel dithering
    (light_gouraud_vertices()/gouraud_dither_code(),
    material_codes={MC_BG, MC_FACE_B, MC_OUTLINE} = {0, 2, 3} -- see
    that function's comment in src/main.c for why those three, not
    MC_FG=1, are Gouraud's shading codes) should produce many more,
    including well inside a single face's interior -- see
    GouraudShadingTests.test_dithering_produces_more_mixed_cells_than_
    flat_mode for why that comparison is the actual proof this is
    dithering, not a flat fill relabeled."""
    count = 0
    for byte in bitmap_bytes:
        codes = {(byte >> shift) & 3 for shift in (6, 4, 2, 0)}
        if len(codes & material_codes) >= 2:
            count += 1
    return count


class GouraudShadingTests(unittest.TestCase):
    # MODE_GOURAUD's own screen-RAM byte (GOURAUD_SCREEN_COLOR in
    # src/main.c) -- SCREEN_BG_COLOR (COLOR_WHITE=1) in the high nibble
    # (code 01, background: moved off code 00 to free that slot for
    # ALM, see that #define's comment), GOURAUD_SHADE_LO (COLOR_BLUE=6)
    # in the low nibble (code 10, darkest shade). NOT the same byte as
    # FlatShadingTests.FLAT_SCREEN_BYTE -- MODE_GOURAUD reassigns what
    # every pixel code means (see MC_BG's comment in src/main.c), it no
    # longer reuses flat mode's palette. Update this alongside those
    # #defines if they change.
    GOURAUD_SCREEN_BYTE = 0x16

    # No test_bitmap_has_outline_pixels here (unlike FlatShadingTests):
    # MODE_GOURAUD draws no face outlines at all -- color RAM/code 11
    # is GOURAUD_SHADE_HI, a third shading tone, not an outline color,
    # since the palette reassignment above leaves no spare code for one
    # (see draw_faces_core()'s comment in src/main.c).

    # render_mode is forced to MODE_GOURAUD (2) via a direct memory
    # poke, same technique and same reasoning as FlatShadingTests (see
    # its comment) -- exercises draw_faces_gouraud()'s pipeline
    # (fill_face_gouraud(), edge_scan_i(), fill_row_gouraud()), not
    # poll_mode_keys()'s '3' handling or its turbo-speed gate.
    def test_screen_ram_is_uniform_gouraud_color(self):
        """Both buffers' screen RAM must be entirely GOURAUD_SCREEN_BYTE."""
        for buf in ("gouraud_a_screen", "gouraud_b_screen"):
            with self.subTest(buf=buf):
                screen = RESULT[buf]
                self.assertTrue(
                    all(b == self.GOURAUD_SCREEN_BYTE for b in screen),
                    f"{buf} is not uniformly 0x{self.GOURAUD_SCREEN_BYTE:02x}",
                )

    def test_bitmap_not_blank(self):
        """draw_faces_gouraud() must actually draw something."""
        for buf in ("gouraud_a_bitmap", "gouraud_b_bitmap"):
            with self.subTest(buf=buf):
                nonzero = sum(1 for b in RESULT[buf] if b)
                self.assertGreater(
                    nonzero, 0, f"{buf} is entirely blank in Gouraud mode"
                )

    def test_bitmap_uses_all_three_shading_codes(self):
        """gouraud_dither_code() quantizes into three zones -- MC_FACE_B
        (GOURAUD_SHADE_LO, darkest), MC_BG (the ALM pair -- not yet
        alternating, IMPLEMENTATION_PLAN.md's ALM step is still to
        come, but already a distinct static color for now), MC_OUTLINE
        (GOURAUD_SHADE_HI, brightest). All three must appear, confirming
        the quantization spans its whole range instead of collapsing to
        one or two zones (e.g. a threshold sign bug)."""
        for buf in ("gouraud_a_bitmap", "gouraud_b_bitmap"):
            with self.subTest(buf=buf):
                codes = multicolor_codes(RESULT[buf])
                self.assertIn(0, codes, f"{buf} has no MC_BG (00, ALM slot) pixels")
                self.assertIn(2, codes, f"{buf} has no MC_FACE_B (10, shade lo) pixels")
                self.assertIn(3, codes, f"{buf} has no MC_OUTLINE (11, shade hi) pixels")

    def test_dithering_produces_more_mixed_cells_than_flat_mode(self):
        """The actual point of Stage 2 (IMPLEMENTATION_PLAN.md): shading
        must vary *within* a face, not just be a flat per-face fill
        mislabeled as Gouraud. See mixed_fill_byte_count()'s comment for
        why a higher count of mixed cells (among Gouraud's own {0,2,3}
        vs. flat's own {1,2} material codes) than flat mode's is the
        discriminating signal -- flat mode can only get a mixed cell at
        a face-to-face boundary, Gouraud's per-pixel dithering produces
        them inside faces too."""
        for buf_gouraud, buf_flat in (
            ("gouraud_a_bitmap", "flat_a_bitmap"),
            ("gouraud_b_bitmap", "flat_b_bitmap"),
        ):
            with self.subTest(buf=buf_gouraud):
                gouraud_mixed = mixed_fill_byte_count(RESULT[buf_gouraud], {0, 2, 3})
                flat_mixed = mixed_fill_byte_count(RESULT[buf_flat], {1, 2})
                self.assertGreater(
                    gouraud_mixed,
                    flat_mixed,
                    f"{buf_gouraud} has {gouraud_mixed} mixed shading "
                    f"cells, not more than {buf_flat}'s {flat_mixed} -- "
                    "looks like a flat fill, not per-pixel dithering",
                )


if __name__ == "__main__":
    unittest.main()
