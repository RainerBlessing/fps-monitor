#!/usr/bin/env python3
"""
Generic headless-VICE (x64sc) test-harness template.

This is NOT wired into fps-monitor's own build or `make test` -- it is
a starting point to copy into a *different* C64/C64U project's
tools/vice_harness.py and adapt. fps-monitor's actual harness
(vice_harness.py, next to this file) is the project-specific one this
was extracted from; see its docstring and docs/development-notes.md
for the empirical reasoning behind the watch/until/goto techniques
used here (in particular: why -console needs a --enable-headlessui
build, and why VICE's headless log interleaves a resumed command's hit
report with the *following* script line's output).

Usage: copy this file to <project>/tools/vice_harness.py, then:

  1. Fill in the CONFIG section below (paths, build command). Tool
     paths (compiler, objdump, VICE checkout, x64sc) can also be
     overridden per-machine via environment variables (VICE_HARNESS_*,
     see env_path() calls in CONFIG) instead of editing the file.
  2. Write your own generate_vmon() using the VmonBuilder helper --
     it just accumulates monitor-command lines, nothing clever.
  3. Write your own run_harness() that builds, generates the vmon
     script, runs it, and pulls the numbers/bytes you need out of the
     transcript via split_command_segments()/extract_hit() or your own
     parsing.

Everything above the "PROJECT-SPECIFIC" banner is generic and should
work unchanged for any llvm-mos/cc65 C64 project driven through a
patched headless x64sc. Everything below it is illustrative -- replace
it.
"""
import os
import re
import subprocess
import sys
from pathlib import Path


class HarnessError(RuntimeError):
    pass


# ---------------------------------------------------------------------------
# GENERIC -- copy as-is
# ---------------------------------------------------------------------------

def env_path(var_name, default):
    """Path for a tool/dir, overridable via environment variable
    var_name without editing this file -- e.g. a different machine's
    llvm-mos-sdk or VICE checkout is a different install path, not a
    project difference, so it shouldn't require touching the script."""
    override = os.environ.get(var_name)
    return Path(override) if override else Path(default)

def build(compiler, compiler_args, src, out_prg, timeout=60):
    """Runs `compiler compiler_args... -o out_prg src`. compiler_args is
    a list, e.g. ["--target=mos-c64", "-Os"] for llvm-mos, or adapt for
    cc65 (cl65 -t c64 -O ...). Raises CalledProcessError on failure."""
    out_prg.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [str(compiler), *compiler_args, "-o", str(out_prg), str(src)],
        check=True,
        timeout=timeout,
    )


def find_symbol(elf_path, name):
    """Looks up a symbol's address via `nm -n` on the linked ELF
    (llvm-mos produces one alongside the .prg; for cc65 use the .map
    file and a different parser instead)."""
    out = subprocess.run(
        ["nm", "-n", str(elf_path)], check=True, capture_output=True, text=True, timeout=60
    ).stdout
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == name:
            return int(parts[0], 16)
    raise HarnessError(f"symbol {name!r} not found in {elf_path}")


def find_disassembly_address(objdump, elf_path, start, length, pattern, arch_args=()):
    """Disassembles [start, start+length) and returns the address of the
    first line matching `pattern` (a compiled regex whose group 1 is
    the hex address, e.g. re.compile(r"\\s*([0-9a-f]+):.*\\brts\\b")).

    Useful for finding a fixed point inside a function by what it does
    rather than by a hardcoded offset -- an IRQ handler's exit jump, a
    specific opcode, etc. -- so the harness keeps working if the
    function's body changes size. arch_args are extra objdump flags
    (llvm-objdump needs ["--triple=mos"]; adjust/drop for other
    toolchains)."""
    out = subprocess.run(
        [
            str(objdump),
            "-d",
            *arch_args,
            f"--start-address=0x{start:x}",
            f"--stop-address=0x{start + length:x}",
            str(elf_path),
        ],
        check=True,
        capture_output=True,
        text=True,
        timeout=60,
    ).stdout
    for line in out.splitlines():
        m = pattern.match(line)
        if m:
            return int(m.group(1), 16)
    raise HarnessError(f"pattern {pattern.pattern!r} not found in disassembly of {elf_path}")


class VmonBuilder:
    """Accumulates VICE monitor-command lines for -moncommands. Just a
    thin wrapper over string formatting -- there's no magic here, feel
    free to bypass it and append raw lines with .raw() when a method
    doesn't fit (e.g. a `watch load` or a conditional `until`)."""

    def __init__(self):
        self.lines = []

    def raw(self, line):
        self.lines.append(line)
        return self

    def comment(self, text):
        for l in text.splitlines():
            self.lines.append(f"; {l}")
        return self

    def warp_on(self):
        return self.raw("warp on")

    def watch_store(self, addr_lo, addr_hi=None, cond=None):
        addr_hi = addr_lo if addr_hi is None else addr_hi
        line = f"watch store {addr_lo:x} {addr_hi:x}"
        if cond:
            line += f" if {cond}"
        return self.raw(line)

    def goto(self, times=1):
        for _ in range(times):
            self.raw("goto")
        return self

    def until(self, addr):
        return self.raw(f"until {addr:x}")

    def bsave(self, path, start, end, device=0):
        return self.raw(f'bsave "{path}" {device} {start:x} {end:x}')

    def fill(self, start, end, value):
        return self.raw(f"fill {start:x} {end:x} {value}")

    def delete(self, checkpoint=None):
        """Bare `delete` (no argument) removes every checkpoint, and is
        usually what you want between script sections: VICE
        renumbers/reuses checkpoint IDs as watches come and go, so a
        hardcoded number here silently targets the wrong checkpoint the
        moment an earlier section's watch count changes."""
        return self.raw(f"delete {checkpoint}" if checkpoint is not None else "delete")

    def registers(self):
        return self.raw("registers")

    def quit(self):
        return self.raw("quit")

    def build(self):
        return "\n".join(self.lines) + "\n"


def run_vice(x64sc, vice_data_dir, prg, vmon_script, timeout=240):
    """Runs the patched headless x64sc with -console + -moncommands and
    returns its stdout transcript. Requires a --enable-headlessui build
    -- a stock GTK3 x64sc silently drops monitor output in -console
    mode (confirmed empirically against this VICE build; see
    fps-monitor's docs/development-notes.md)."""
    if not Path(x64sc).exists():
        raise HarnessError(f"headless x64sc not found at {x64sc}")
    result = subprocess.run(
        [
            str(x64sc),
            "-default",
            "-console",
            "-directory",
            str(vice_data_dir),
            "-autostart",
            str(prg),
            "-moncommands",
            str(vmon_script),
        ],
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    return result.stdout


def split_command_segments(transcript):
    """Splits the raw transcript into (command, output_text) pairs, one
    per 'Monitor playback command: X' marker. This is the unit needed
    to correctly associate a checkpoint hit with the command that
    triggered it -- VICE's headless log interleaves a resumed command's
    hit report with the *following* script line's output."""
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


# Matches a checkpoint-hit report's labeled register+cycle-count line,
# e.g. "- A:2f X:00 Y:00 SP:f4 ... 1234567". This is what `goto`/`until`
# print when a watch/breakpoint fires. It does NOT match the standalone
# `registers` command's output, which uses a different, unlabeled
# format (confirmed empirically) -- always read cycle counts off a
# goto/until hit, not a following `registers` line.
STOPWATCH_RE = re.compile(
    r"-\s+A:([0-9A-Fa-f]{2})\s+X:[0-9A-Fa-f]{2}\s+Y:[0-9A-Fa-f]{2}\s+"
    r"SP:[0-9A-Fa-f]{2}\s+\S+\s+(\d+)"
)


def extract_hit(segment_text):
    """Returns (A_register_value, stopwatch_cycles) from a segment's hit
    report, or None if the checkpoint wasn't hit in this segment.

    Raises if a register-dump-looking line is present but doesn't
    match STOPWATCH_RE -- that's a VICE output-format change, a
    different failure from "not hit", and worth distinguishing so a
    caller doesn't chase a "breakpoint never fired" theory when the
    real issue is a changed print format."""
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


# ---------------------------------------------------------------------------
# PROJECT-SPECIFIC -- replace everything below with your own project
# ---------------------------------------------------------------------------

# --- CONFIG: fill in for your project/environment ---
REPO_ROOT = Path(__file__).resolve().parent.parent
SRC = REPO_ROOT / "src" / "main.c"
BUILD_DIR = REPO_ROOT / "build"
PRG = BUILD_DIR / "out.prg"
ELF = BUILD_DIR / "out.prg.elf"
VMON_SCRIPT = BUILD_DIR / "harness.vmon"

# All paths below are overridable via environment variable (see
# env_path() above) so a different machine/checkout layout doesn't
# require editing this file -- only the *defaults* are project/
# environment-specific guesses.
COMPILER = env_path("VICE_HARNESS_COMPILER", Path.home() / ".local/share/llvm-mos-sdk/bin/clang")
OBJDUMP = env_path("VICE_HARNESS_OBJDUMP", Path.home() / ".local/share/llvm-mos-sdk/bin/llvm-objdump")
COMPILER_ARGS = ["--target=mos-c64", "-Os"]

# A patched --enable-headlessui x64sc is required for -console output;
# see fps-monitor's README.md ("VICE headless testing") for how to
# build one, or point this at your own.
VICE_DIR = env_path("VICE_HARNESS_VICE_DIR", Path.home() / "projekte/c64u/vice/vice")
X64SC = env_path("VICE_HARNESS_X64SC", VICE_DIR / "src" / "x64sc")
VICE_DATA_DIR = env_path("VICE_HARNESS_VICE_DATA_DIR", VICE_DIR / "data")

PAL_CYCLES_PER_FRAME = 312 * 63  # 312 raster lines * 63 cycles/line


def generate_vmon(some_watch_addr):
    """Example: stop at a hardware-register write, dump a memory range,
    then bracket a routine to measure its cycle cost. Replace with
    whatever your project actually needs to watch/dump/measure."""
    dump_path = BUILD_DIR / "dump_example.bin"
    vb = VmonBuilder()
    vb.warp_on()
    vb.comment("Example: stop the instant some hardware register is written.")
    vb.watch_store(some_watch_addr)
    vb.goto()
    vb.bsave(dump_path, 0x0400, 0x07E7)  # e.g. default screen RAM
    vb.delete()
    vb.quit()
    VMON_SCRIPT.write_text(vb.build())
    return {"dump": dump_path}


def run_harness():
    build(COMPILER, COMPILER_ARGS, SRC, PRG)
    watch_addr = find_symbol(ELF, "some_global")
    dumps = generate_vmon(watch_addr)
    transcript = run_vice(X64SC, VICE_DATA_DIR, PRG, VMON_SCRIPT)
    segments = split_command_segments(transcript)
    return {
        "dump_bytes": dumps["dump"].read_bytes(),
        "segments": segments,
        "transcript": transcript,
    }


if __name__ == "__main__":
    result = run_harness()
    print(f"dump: {len(result['dump_bytes'])} bytes")
    sys.exit(0)
