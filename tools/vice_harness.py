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
        [str(LLVM_MOS_CLANG), "--target=mos-c64", "-Os", "-o", str(PRG), str(SRC)],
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
    body changes size."""
    llvm_objdump = Path.home() / ".local/share/llvm-mos-sdk/bin/llvm-objdump"
    out = subprocess.run(
        [
            str(llvm_objdump),
            "-d",
            "--triple=mos",
            f"--start-address=0x{irq_entry:x}",
            f"--stop-address=0x{irq_entry + 0x40:x}",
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


def generate_vmon(irq_entry, irq_exit, render_mode_addr):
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
    }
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
delete 1

; --- Capture a few consecutive VIC-bank flips (CIA2.pra writes) from
; the main loop, to check they actually alternate.
watch store dd00 dd00
goto
bsave "{dumps['flip1']}" 0 dd00 dd00
goto
bsave "{dumps['flip2']}" 0 dd00 dd00
goto
bsave "{dumps['flip3']}" 0 dd00 dd00
delete 2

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
delete 3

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
        timeout=60,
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
    dumps = generate_vmon(irq_entry, irq_exit, render_mode_addr)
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
        "transcript": transcript,
    }


if __name__ == "__main__":
    result = run_harness()
    print(f"frame1_bitmap: {len(result['frame1_bitmap'])} bytes, "
          f"{sum(1 for b in result['frame1_bitmap'] if b)} non-zero")
    print(f"flip bank bits: {[b & 0x03 for b in result['flip_bytes']]}")
    print(f"IRQ handler cycles: {result['irq_cycles']}")
    sys.exit(0)
