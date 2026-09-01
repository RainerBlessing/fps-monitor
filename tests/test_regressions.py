#!/usr/bin/env python3
"""
Regression tests for the wireframe-cube demo (src/main.c), covering
four bugs that were actually hit during development:

  (a) frame 1 is not blank -- screen RAM must contain drawn geometry
  (b) no garbage on startup -- the display is initialized before the
      first raster IRQ enables it
  (c) the double-buffer flip actually alternates the VIC bank between
      frames
  (d) no cycle overrun -- the raster IRQ completes before the next one
      fires

All four are checked from one headless VICE run (see
tools/vice_harness.py) -- no GUI, no screenshots. Run via `make test`.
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
    # Generous relative to the ~25-cycle observed cost, but far tighter
    # than one PAL frame (19656 cycles) -- catches real regressions
    # (e.g. accidentally doing frame-drawing work inside the IRQ)
    # without being sensitive to compiler/optimization-level noise.
    MAX_SAFE_IRQ_CYCLES = 1000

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


if __name__ == "__main__":
    unittest.main()
