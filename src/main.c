//
// C64 / C64U (Ultimate 64) FPS + CPU-Speed HUD
//
// Displays an unsynced "frames per second" counter (main-loop passes
// completed per real second) next to the current CPU turbo speed.
// Since the main loop is NOT vsync-locked, its FPS value scales with
// the CPU clock -- so the number visibly grows when turbo speed is
// increased. The 1-second timebase itself comes from the VIC-II
// raster interrupt, which always fires at the fixed PAL rate (50 Hz)
// regardless of CPU turbo speed, so it stays an accurate real-time
// clock.
//
// At startup the program probes for a real Ultimate 64 turbo register
// (present only on real Ultimate 64 / Elite-II hardware with the U64
// config menu's "Turbo Mode" set to "U64 Turbo Registers"). If found,
// CPU SPEED reflects the live turbo setting and +/- changes it. If
// not found -- plain C64 hardware, VICE, or an Ultimate 64 with a
// different Turbo Mode setting -- CPU SPEED is shown as the fixed
// ~1 MHz base clock instead of a meaningless register read.
//

#include <6502.h>
#include <c64.h>
#include <cbm.h>
#include <stdint.h>
#include <stdio.h>

// Ultimate 64 turbo control register (bits 0-3: speed index 0-15).
#define U64_SPEED (*(volatile uint8_t *)0xD031)

// Speed index -> MHz, for the original Ultimate 64. The Elite-II uses
// a different table from index 4 onwards (see U64 documentation).
static const uint8_t u64_mhz_table[16] = {1,  2,  3,  4,  5,  6,  8,  10,
                                           12, 14, 16, 20, 24, 32, 40, 48};

// On a plain C64 (and in VICE) $D031 is unimplemented and always reads
// back $FF, write or no write. It only reflects a real speed index on
// an Ultimate 64/Elite-II with the menu's Turbo Mode set to "U64 Turbo
// Registers". Probe it once at startup: write a value nothing would
// pick "by accident", and see whether it comes back unchanged.
static uint8_t detect_u64_turbo(void) {
  uint8_t original = U64_SPEED;
  uint8_t probe = (original == 0x05) ? 0x0a : 0x05;
  U64_SPEED = probe;
  uint8_t present = (U64_SPEED == probe);
  U64_SPEED = original; // leave whatever turbo setting was already active untouched
  return present;
}

// Pure 1-second timebase: counts raster IRQs (fixed 50/sec on PAL,
// independent of CPU turbo speed) and raises second_flag once 50 have
// passed. Deliberately holds no loop-speed data itself -- that comes
// from loop_count in main(), incremented by the *main* loop, not the
// interrupt, so it actually scales with CPU speed instead of always
// reading back the interrupt's own fixed rate.
static volatile uint8_t raster_ticks = 0;
static volatile uint8_t second_flag = 0;

// Raster IRQ, fires once per PAL frame (raster line 0).
//
// Installed at the soft IRQ vector ($0314/$0315). By the time this
// runs, the Kernal's IRQ entry stub ($FF48) has already pushed
// A/X/Y onto the stack, so this routine must NOT use a plain RTI/RTS:
// it has to finish with "jmp $ea81", the Kernal's matching
// register-restore-and-RTI exit point. The whole body up to that
// jump is ordinary C, operating on plain globals -- this only stays
// safe because the function has no locals/calls that would need a
// stack frame, so the compiler never emits a prologue to unwind.
void irq_handler(void) {
  VIC.irr = 0xff; // ack VIC-II interrupt latch
  raster_ticks++;
  if (raster_ticks >= 50) { // 50 raster IRQs = 1 second (PAL)
    raster_ticks = 0;
    second_flag = 1;
  }
  asm volatile("jmp $ea81\n\t" ::: "memory");
}

static void install_irq(void) {
  uint8_t lo = (uint8_t)((uint16_t)irq_handler & 0x00ff);
  uint8_t hi = (uint8_t)(((uint16_t)irq_handler >> 8) & 0x00ff);

  SEI();

  VIC.ctrl1 &= ~0x80; // raster compare bit 8 = 0
  VIC.rasterline = 0; // compare at line 0
  VIC.imr = 0x01;     // enable raster interrupt only

  CIA1.icr = 0x7f; // disable all CIA1 interrupt sources
  (void)CIA1.icr;  // ...and clear any pending flag

  asm volatile("sta $0314\n\t"
               "stx $0315\n\t"
               :
               : "a"(lo), "x"(hi)
               : "memory");

  CLI();
}

int main(void) {
  uint8_t speed = 0;
  uint16_t fps;
  uint16_t loop_count = 0;
  uint8_t key;
  uint8_t mhz;

  install_irq();

  uint8_t has_turbo = detect_u64_turbo();
  if (has_turbo) {
    speed = U64_SPEED & 0x0f;
  }

  setvbuf(stdout, NULL, _IONBF, 0); // write straight to the screen, no buffering
  putchar(0x93);                    // clear screen + home

  for (;;) {
    // loop_count is the actual "frames per second" measurement: how
    // many times this loop body completes per real second. It is
    // touched only by this loop, never by the interrupt, so it truly
    // scales with CPU turbo speed instead of mirroring the fixed
    // 50 Hz interrupt rate.
    loop_count++;
    VIC.bordercolor = (uint8_t)(loop_count & 0x0f);

    if (second_flag) {
      SEI();
      second_flag = 0;
      CLI();

      fps = loop_count;
      loop_count = 0;

      if (has_turbo) {
        speed = U64_SPEED & 0x0f;
        mhz = u64_mhz_table[speed];
      } else {
        mhz = 1; // plain C64: fixed ~1 MHz system clock, no turbo register
      }

      putchar(0x13); // cursor home (no clear, avoids flicker)
      printf("C64U FPS / SPEED MONITOR\n\n");
      printf("FPS (LOOPS/S) : %5u\n", fps);
      printf("CPU SPEED     : %2u MHZ\n\n", mhz);
      if (has_turbo) {
        printf("+/- CHANGES TURBO SPEED\n");
      } else {
        printf("NO ULTIMATE 64 TURBO\n");
        printf("REGISTERS DETECTED\n");
      }
    }

    if (has_turbo) {
      key = cbm_k_getin();
      if (key == '+') {
        if (speed < 15) {
          speed++;
          U64_SPEED = speed;
        }
      } else if (key == '-') {
        if (speed > 0) {
          speed--;
          U64_SPEED = speed;
        }
      }
    }
  }

  return 0;
}
