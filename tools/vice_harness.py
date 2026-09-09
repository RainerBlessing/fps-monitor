#!/usr/bin/env python3
"""
Headless VICE test harness for fps-monitor (wireframe-cube branch).

Builds src/main.c, autostarts it under x64sc with a generated VICE
monitor script (-moncommands), and drives execution entirely through
breakpoints/watchpoints -- no GUI, no screenshots (see README.md's
"VICE headless testing" note; this repo has been burned by unreliable
screen-capture under Hyprland before, so verification here is by
memory content only).

Rather than "run N frames then dump" blindly, this harness stops
execution at the exact moments that matter and dumps state right
there, using VICE monitor primitives:

  - `watch store <addr> <addr> [if <cond>]` + `goto`: stop the instant
    a specific hardware register is written (e.g. the VIC bitmap-mode
    enable, or the CIA2 bank-select register), instead of guessing
    which frame/cycle that happens on.
  - `bsave "<file>" 0 <addr1> <addr2>`: dumps raw memory straight to a
    real file on disk (device 0 = host filesystem) -- exact bytes, no
    text-parsing of a hex dump needed.
  - `until <addr>`: one-shot breakpoint that also resumes execution,
    used to bracket the raster-IRQ handler (entry/exit) and read the
    monitor's cycle-accurate STOPWATCH counter at each point.

See docs/development-notes.md for how the watch/until sequencing and
its output framing were worked out empirically against this exact
VICE build.
"""
import re
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SRC = REPO_ROOT / "src" / "main.c"
BUILD_DIR = REPO_ROOT / "build"
PRG = BUILD_DIR / "fps-monitor.prg"
ELF = BUILD_DIR / "fps-monitor.prg.elf"
VMON_SCRIPT = BUILD_DIR / "harness.vmon"

LLVM_MOS_CLANG = Path.home() / ".local/share/llvm-mos-sdk/bin/clang"

# Prefer the patched build (see run-vice.sh): it's a --enable-headlessui
# build, which is required for -console mode to print monitor command
# output to stdout at all. A stock GTK3 x64sc silently drops that
# output in -console mode (confirmed empirically -- see
# docs/development-notes.md), so a plain "pacman -S vice" x64sc cannot
# run this harness even though it runs the emulator itself just fine.
VICE_DIR = Path.home() / "projekte/c64u/vice/vice"
X64SC = VICE_DIR / "src" / "x64sc"
VICE_DATA_DIR = VICE_DIR / "data"

# Double buffer layout, mirrored from src/main.c -- see that file's
# comment above BUF_A_BANK_BITS for why these exact addresses. Bitmap
# memory is 8000 bytes either way (320x200 bits / 8), hires or
# multicolor -- only the per-cell pixel encoding changed when this demo
# moved to multicolor, not the buffer size.
BUF_A_SCREEN = (0x4000, 0x43E7)  # 1000 bytes
BUF_A_BITMAP = (0x6000, 0x7F3F)  # 8000 bytes
BUF_B_SCREEN = (0x8000, 0x83E7)  # 1000 bytes
BUF_B_BITMAP = (0xA000, 0xBF3F)  # 8000 bytes

# PAL: 312 raster lines * 63 cycles/line.
PAL_CYCLES_PER_FRAME = 312 * 63


class HarnessError(RuntimeError):
    pass


def build():
    BUILD_DIR.mkdir(exist_ok=True)
    subprocess.run(
        [
            str(LLVM_MOS_CLANG),
            "--target=mos-c64",
            "-Os",
            # Use this project's src/link.ld (via -L, not -T -- see that
            # file's comment for why) instead of the SDK's stock one: it
            # keeps BSS/data out of $4000+, which main.c manually
            # reserves for the VIC-II double buffers. Without it, a
            # future growth in static footprint can silently overlap
            # and corrupt those buffers instead of failing the link.
            "-Wl,-L,src",
            "-o",
            str(PRG),
            str(SRC),
        ],
        check=True,
        timeout=60,
    )


def find_symbol(name):
    out = subprocess.run(
        ["nm", "-n", str(ELF)], check=True, capture_output=True, text=True, timeout=60
    ).stdout
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == name:
            return int(parts[0], 16)
    raise HarnessError(f"symbol {name!r} not found in {ELF}")


def find_irq_exit_address(irq_entry):
    """Address of the mandatory 'jmp $ea81' at the end of irq_handler
    (the Kernal register-restore-and-RTI exit point -- see main.c's
    comment above irq_handler for why it can't be a plain RTI). Found
    by disassembly, not assumed, so this stays correct if the handler
    body changes size.

    Bug history: the search window here used to be a fixed +0x40 (64)
    bytes from irq_entry -- true when this was written (a handful of
    instructions), but the docstring's own "stays correct if the
    handler body changes size" claim silently stopped holding once
    MODE_GOURAUD's ALM raster-IRQ state machine grew irq_handler() past
    64 bytes (the disassembled body runs to about 0x77 bytes -- see
    'jmp $ea81's actual offset in a build), and this then failed with
    HarnessError instead of adapting. +0x200 (512 bytes) is generous
    headroom over that for further growth."""
    llvm_objdump = Path.home() / ".local/share/llvm-mos-sdk/bin/llvm-objdump"
    out = subprocess.run(
        [
            str(llvm_objdump),
            "-d",
            "--triple=mos",
            f"--start-address=0x{irq_entry:x}",
            f"--stop-address=0x{irq_entry + 0x200:x}",
            str(ELF),
        ],
        check=True,
        capture_output=True,
        text=True,
        timeout=60,
    ).stdout
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+\S+(?:\s+\S+)*\s+jmp\s+\$ea81\b", line)
        if m:
            return int(m.group(1), 16)
    raise HarnessError("could not find 'jmp $ea81' in irq_handler disassembly")


def generate_vmon(irq_entry, irq_exit, render_mode_addr, face_pixel_code_addr):
    dumps = {
        "frame1_screen": BUILD_DIR / "dump_frame1_screen.bin",
        "frame1_bitmap": BUILD_DIR / "dump_frame1_bitmap.bin",
        "flip1": BUILD_DIR / "dump_flip1_dd00.bin",
        "flip2": BUILD_DIR / "dump_flip2_dd00.bin",
        "flip3": BUILD_DIR / "dump_flip3_dd00.bin",
        "flat_a_screen": BUILD_DIR / "dump_flat_a_screen.bin",
        "flat_a_bitmap": BUILD_DIR / "dump_flat_a_bitmap.bin",
        "flat_b_screen": BUILD_DIR / "dump_flat_b_screen.bin",
        "flat_b_bitmap": BUILD_DIR / "dump_flat_b_bitmap.bin",
        "face_codes_early": BUILD_DIR / "dump_face_codes_early.bin",
        "face_codes_later": BUILD_DIR / "dump_face_codes_later.bin",
        "gouraud_a_screen": BUILD_DIR / "dump_gouraud_a_screen.bin",
        "gouraud_a_bitmap": BUILD_DIR / "dump_gouraud_a_bitmap.bin",
        "gouraud_b_screen": BUILD_DIR / "dump_gouraud_b_screen.bin",
        "gouraud_b_bitmap": BUILD_DIR / "dump_gouraud_b_bitmap.bin",
    }
    face_pixel_code_end = face_pixel_code_addr + 5  # 6-byte array
    # Number of extra dd00-triggered frames to let pass before
    # re-sampling face_pixel_code[] -- see the comment at that section
    # below for why this specific number and mechanism.
    extra_goto_frames = "\n".join(["goto"] * 45)
    script = f"""\
warp on

; --- Stop the instant bitmap mode is enabled (VIC.ctrl1 |= 0x20 in
; enable_bitmap_display()). Conditioned on bit 5 of the stored value
; (A holds it at STA-time) so an incidental $D011 write during the
; Kernal's own boot/autostart sequence -- confirmed to happen, an
; indexed STA that lands on $D011 by coincidence -- doesn't trip this.
watch store d011 d011 if A & 32 == 32
goto
bsave "{dumps['frame1_screen']}" 0 {BUF_A_SCREEN[0]:x} {BUF_A_SCREEN[1]:x}
bsave "{dumps['frame1_bitmap']}" 0 {BUF_A_BITMAP[0]:x} {BUF_A_BITMAP[1]:x}
; Bare `delete` (no checkpoint number): VICE reuses/renumbers
; checkpoint IDs as watches are created and deleted, so a hardcoded
; number here (e.g. "delete 1") silently targets the wrong checkpoint
; the moment an earlier watch in this script changes -- confirmed via
; a `break` checkpoint listing showing a supposedly-deleted watch
; still armed, which then intercepted a *later* section's `goto` and
; produced a wrong (but not obviously wrong-looking) result. `delete`
; with no argument removes every checkpoint unconditionally, so it's
; correct regardless of numbering.
delete

; --- Capture a few consecutive VIC-bank flips (CIA2.pra writes) from
; the main loop, to check they actually alternate.
watch store dd00 dd00
goto
bsave "{dumps['flip1']}" 0 dd00 dd00
goto
bsave "{dumps['flip2']}" 0 dd00 dd00
goto
bsave "{dumps['flip3']}" 0 dd00 dd00
delete

; --- Force flat-shading mode without simulating a real keypress.
; poll_mode_keys() only ever *reads* CIA1 and writes render_mode on a
; down-edge (see its comment in src/main.c) -- render_mode itself is
; just a plain global, so poking it here drives draw_faces_flat() the
; same way a real '2' press would, without having to fake CIA1 matrix
; timing to land two key edges in the same 50Hz poll window.
fill {render_mode_addr:x} {render_mode_addr:x} 1

; --- Let both buffers redraw several times in flat mode -- each
; buffer only re-memsets its screen RAM to FLAT_SCREEN_COLOR the first
; time it's drawn *after* the mode switch (buf_mode[], see main.c's
; loop), so this needs several flips (not just one) before both A and
; B have converged.
watch store dd00 dd00
goto
goto
goto
goto
goto
goto
bsave "{dumps['flat_a_screen']}" 0 {BUF_A_SCREEN[0]:x} {BUF_A_SCREEN[1]:x}
bsave "{dumps['flat_a_bitmap']}" 0 {BUF_A_BITMAP[0]:x} {BUF_A_BITMAP[1]:x}
bsave "{dumps['flat_b_screen']}" 0 {BUF_B_SCREEN[0]:x} {BUF_B_SCREEN[1]:x}
bsave "{dumps['flat_b_bitmap']}" 0 {BUF_B_BITMAP[0]:x} {BUF_B_BITMAP[1]:x}

bsave "{dumps['face_codes_early']}" 0 {face_pixel_code_addr:x} {face_pixel_code_end:x}

; --- Let 45 more dd00-triggered frames pass, then re-sample
; face_pixel_code[], to confirm a face's fill code actually responds
; to rotation instead of being fixed -- Stage 1 of
; IMPLEMENTATION_PLAN.md replaced a static alternating pattern with
; this, so a regression back to "static" would otherwise be silent.
; 45, not some smaller number: a from-scratch Python model of
; light_faces() (mirroring rotate_vec()'s exact fixed-point math and
; the sin_table) found this light_dir[]/face_normals[] combination has
; a worst-case run of 42 consecutive frames where no face's lit/unlit
; sign changes, regardless of starting angle -- so anything less than
; 43 risks a false failure here, not a real bug. (An earlier version
; of this wait used a `second_flag` tick -- main.c's ~1-per-second
; flag -- instead of 45 individual dd00 stops, since one round-trip
; should be far cheaper than 45. It was abandoned: face_pixel_code[]
; (and proj_x[], and dd00 itself) measurably stopped advancing for the
; ~50-frame span that watch was armed, for reasons that didn't resolve
; under investigation -- possibly a VICE monitor quirk with zero-page
; watchpoints under warp, not chased further. This dd00-based version
; is slower but has been directly verified frame-by-frame to track
; real rotation correctly.)
{extra_goto_frames}
bsave "{dumps['face_codes_later']}" 0 {face_pixel_code_addr:x} {face_pixel_code_end:x}
delete

; --- Force Gouraud dithering mode (Stage 2 of IMPLEMENTATION_PLAN.md),
; the same direct-poke technique as flat mode above (not a simulated
; keypress -- see that section's comment). This `fill` runs with the
; CPU halted exactly where the last `goto` above stopped it: right
; after a dd00 store (that's what the armed watch stops on), before
; main()'s loop has advanced to `display_buf = next_buf;` -- so the
; very next `goto` below draws a genuinely new frame under the new
; render_mode, and buffers strictly alternate every frame, so 2 flips
; is enough for both to converge to FLAT_SCREEN_COLOR (buf_mode[], see
; main.c's loop). This invariant (CPU halted at a dd00 boundary right
; before this `fill`) is what makes 2 sufficient -- it depends on every
; section above ending on a dd00-triggered stop, not some other
; breakpoint type, so if a future edit inserts a different kind of stop
; (e.g. an `until <addr>`) directly before this fill, re-derive whether
; 2 is still enough rather than assuming it. 3 here, not 2, for a
; one-frame margin against exactly that kind of drift, at a modest
; extra real-time cost (see below).
;
; Only 3 goto's here, not 6 like the flat section above: a Gouraud
; frame still costs noticeably more real wall-clock time than a flat
; one under this harness's monitor/checkpoint overhead (VICE evaluates
; the armed dd00 watch on every instruction -- see
; docs/development-notes.md on monitor overhead), a genuine reflection
; of the cost this stage exists to make visible, not a bug -- so
; keeping this section only as long as the margin above is worth is
; what keeps the whole harness inside run_vice()'s subprocess timeout.
; (Historical note: this was ~25-30s/frame before fill_row_gouraud()
; was reworked from a division per pixel to a fixed-point DDA plus
; byte-batched writes -- see that function's comment in src/main.c --
; dropping to roughly a third of that. Also: running this harness
; concurrently with a *visible* x64sc window -- e.g. one left open for
; manual inspection -- measurably slows both down via CPU contention;
; close any visible instance before trusting a timing-sensitive run.)
fill {render_mode_addr:x} {render_mode_addr:x} 2

watch store dd00 dd00
goto
goto
goto
bsave "{dumps['gouraud_a_screen']}" 0 {BUF_A_SCREEN[0]:x} {BUF_A_SCREEN[1]:x}
bsave "{dumps['gouraud_a_bitmap']}" 0 {BUF_A_BITMAP[0]:x} {BUF_A_BITMAP[1]:x}
bsave "{dumps['gouraud_b_screen']}" 0 {BUF_B_SCREEN[0]:x} {BUF_B_SCREEN[1]:x}
bsave "{dumps['gouraud_b_bitmap']}" 0 {BUF_B_BITMAP[0]:x} {BUF_B_BITMAP[1]:x}
delete

; --- Bracket one raster-IRQ handler invocation to measure its cost in
; real cycles via the monitor's STOPWATCH counter.
until {irq_entry:x}
until {irq_exit:x}
registers

quit
"""
    VMON_SCRIPT.write_text(script)
    return dumps


def run_vice():
    if not X64SC.exists():
        raise HarnessError(
            f"patched headless x64sc not found at {X64SC} -- see README.md"
        )
    result = subprocess.run(
        [
            str(X64SC),
            "-default",
            "-console",
            "-directory",
            str(VICE_DATA_DIR),
            "-autostart",
            str(PRG),
            "-moncommands",
            str(VMON_SCRIPT),
        ],
        capture_output=True,
        text=True,
        # 240s was plenty before MODE_GOURAUD existed; its cost per ALM/
        # Gouraud frame under this harness's monitor/checkpoint overhead
        # (see the Gouraud section's comment in generate_vmon()) needed
        # real headroom even with the goto count there kept minimal.
        # fill_row_gouraud() reworked from a per-pixel division to a
        # fixed-point DDA plus byte-batched writes (see its comment in
        # src/main.c) measurably helped -- a full run has been observed
        # as low as ~130s -- but 360s is kept rather than tightened:
        # this machine also runs an ordinary desktop session (browser,
        # games, etc.) whose *unrelated* CPU load varies a lot run to
        # run and directly competes with x64sc for the same cores, so a
        # single fast sample isn't a safe basis for a tighter budget.
        # Two things worth checking before trusting a timeout failure
        # here as a real regression: (1) another x64sc (e.g. a visible
        # instance left open for manual inspection) running
        # concurrently -- contention between two x64sc processes alone
        # measurably slows both down; (2) general system load (`uptime`)
        # at the time of the run.
        timeout=360,
    )
    return result.stdout


def split_command_segments(transcript):
    """Split the raw transcript into (command, output_text) pairs, one
    per 'Monitor playback command: X' marker -- the unit needed to
    correctly associate a checkpoint hit with the command that
    triggered/observed it (VICE's headless log interleaves a resumed
    command's hit report with the *following* script line's output --
    confirmed empirically, see docs/development-notes.md)."""
    lines = transcript.splitlines()
    segments = []
    current_cmd, current_lines = None, []
    for line in lines:
        m = re.match(r"Monitor playback command: (.*)", line)
        if m:
            if current_cmd is not None:
                segments.append((current_cmd, "\n".join(current_lines)))
            current_cmd, current_lines = m.group(1), []
        else:
            stripped = line[len("Monitor: ") :] if line.startswith("Monitor: ") else line
            current_lines.append(stripped)
    if current_cmd is not None:
        segments.append((current_cmd, "\n".join(current_lines)))
    return segments


STOPWATCH_RE = re.compile(
    r"-\s+A:([0-9A-Fa-f]{2})\s+X:[0-9A-Fa-f]{2}\s+Y:[0-9A-Fa-f]{2}\s+"
    r"SP:[0-9A-Fa-f]{2}\s+\S+\s+(\d+)"
)


def extract_hit(segment_text):
    """Returns (A_register_value, stopwatch_cycles) from a checkpoint
    hit's disassembly line inside a segment, or None if the segment has
    no register-dump line at all (e.g. the checkpoint wasn't hit).

    A register-dump line that's present but doesn't match
    STOPWATCH_RE's exact token layout (a VICE output-format change,
    say) is a *different* failure from "not hit", and worth telling
    apart -- so that case raises immediately with the offending line,
    instead of returning None and letting the caller report a generic
    "breakpoints were not hit" that would send someone looking in the
    wrong place."""
    m = STOPWATCH_RE.search(segment_text)
    if m:
        return int(m.group(1), 16), int(m.group(2))
    for line in segment_text.splitlines():
        if re.search(r"\bA:[0-9A-Fa-f]{2}\b", line):
            raise HarnessError(
                "found a register-dump line but STOPWATCH_RE didn't match "
                f"it -- VICE output format may have changed. Line:\n{line!r}"
            )
    return None


def run_harness():
    """Builds, runs, and parses one full harness pass. Returns a dict
    of raw results for the test file to assert on."""
    build()
    irq_entry = find_symbol("irq_handler")
    irq_exit = find_irq_exit_address(irq_entry)
    render_mode_addr = find_symbol("render_mode")
    face_pixel_code_addr = find_symbol("face_pixel_code")
    dumps = generate_vmon(irq_entry, irq_exit, render_mode_addr, face_pixel_code_addr)
    transcript = run_vice()
    segments = split_command_segments(transcript)

    by_cmd = {}
    for cmd, text in segments:
        by_cmd.setdefault(cmd, []).append(text)

    irq_entry_hit = None
    irq_exit_hit = None
    for cmd, text in segments:
        if cmd == f"until {irq_exit:x}":
            irq_entry_hit = extract_hit(text)
        if cmd == "registers":
            irq_exit_hit = extract_hit(text)

    if irq_entry_hit is None or irq_exit_hit is None:
        raise HarnessError(
            "IRQ entry/exit breakpoints were not both hit -- transcript:\n"
            + transcript
        )

    return {
        "frame1_screen": dumps["frame1_screen"].read_bytes(),
        "frame1_bitmap": dumps["frame1_bitmap"].read_bytes(),
        "flip_bytes": [dumps[k].read_bytes()[0] for k in ("flip1", "flip2", "flip3")],
        "irq_cycles": irq_exit_hit[1] - irq_entry_hit[1],
        "flat_a_screen": dumps["flat_a_screen"].read_bytes(),
        "flat_a_bitmap": dumps["flat_a_bitmap"].read_bytes(),
        "flat_b_screen": dumps["flat_b_screen"].read_bytes(),
        "flat_b_bitmap": dumps["flat_b_bitmap"].read_bytes(),
        "face_codes_early": dumps["face_codes_early"].read_bytes(),
        "face_codes_later": dumps["face_codes_later"].read_bytes(),
        "gouraud_a_screen": dumps["gouraud_a_screen"].read_bytes(),
        "gouraud_a_bitmap": dumps["gouraud_a_bitmap"].read_bytes(),
        "gouraud_b_screen": dumps["gouraud_b_screen"].read_bytes(),
        "gouraud_b_bitmap": dumps["gouraud_b_bitmap"].read_bytes(),
        "transcript": transcript,
    }


if __name__ == "__main__":
    result = run_harness()
    print(f"frame1_bitmap: {len(result['frame1_bitmap'])} bytes, "
          f"{sum(1 for b in result['frame1_bitmap'] if b)} non-zero")
    print(f"flip bank bits: {[b & 0x03 for b in result['flip_bytes']]}")
    print(f"IRQ handler cycles: {result['irq_cycles']}")
    sys.exit(0)
