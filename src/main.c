//
// C64 / C64U (Ultimate 64) rotating wireframe cube
//
// Hires bitmap-mode demo: a wireframe cube rotates continuously, one
// rotation step per main-loop pass. Since the loop is NOT vsync-locked,
// the spin speed directly reflects real CPU throughput -- on a plain
// C64 it turns at the fixed ~1 MHz rate, on a real Ultimate 64 with
// turbo active it visibly spins faster. +/- change the turbo speed
// live (real Ultimate 64 hardware only; see detect_u64_turbo()).
//
// A small FPS/MHz HUD is drawn directly into the bitmap (top-left
// corner, using glyphs copied from the character ROM -- bitmap mode
// has no text-screen output, so plain printf()/Kernal CHROUT isn't an
// option here). FPS is loop passes per second; since the main loop is
// raster-synced (see wait_raster()), it's capped at 50 and reads
// below that only when a frame takes longer than one PAL frame to
// draw -- i.e. it shows whether the demo is keeping up, not raw
// throughput like the text-mode version's unsynced counter did.
//
// See README.md for the general C64U toolchain writeup.
//

#include <6502.h> // SEI()/CLI(), used only as a brief guard in poll_turbo_keys()
#include <c64.h>
#include <stdint.h>
#include <string.h>

// Ultimate 64 turbo control register (bits 0-3: speed index 0-15).
#define U64_SPEED (*(volatile uint8_t *)0xD031)

// Speed index -> MHz, for the original Ultimate 64. The Elite-II uses
// a different table from index 4 onwards (see U64 documentation).
static const uint8_t u64_mhz_table[16] = {1,  2,  3,  4,  5,  6,  8,  10,
                                           12, 14, 16, 20, 24, 32, 40, 48};

// Bitmap mode lives in VIC bank 1 ($4000-$7FFF), well clear of this
// program (loaded at $0801, comfortably under $4000) and of the
// character ROM shadow (which only affects the $1000-$1FFF /
// $9000-$9FFF windows).
#define VIC_BANK1_SCREEN ((volatile uint8_t *)0x4000) // 1000 bytes, per-cell colors
#define VIC_BANK1_BITMAP ((volatile uint8_t *)0x6000) // 8000 bytes, 320x200x1bpp

static const int8_t sin_table[256] = {
    0,   3,   6,   9,   12,  16,  19,  22,  25,  28,  31,  34,  37,  40,  43,
    46,  49,  51,  54,  57,  60,  63,  65,  68,  71,  73,  76,  78,  81,  83,
    85,  88,  90,  92,  94,  96,  98,  100, 102, 104, 106, 107, 109, 111, 112,
    113, 115, 116, 117, 118, 120, 121, 122, 122, 123, 124, 125, 125, 126, 126,
    126, 127, 127, 127, 127, 127, 127, 127, 126, 126, 126, 125, 125, 124, 123,
    122, 122, 121, 120, 118, 117, 116, 115, 113, 112, 111, 109, 107, 106, 104,
    102, 100, 98,  96,  94,  92,  90,  88,  85,  83,  81,  78,  76,  73,  71,
    68,  65,  63,  60,  57,  54,  51,  49,  46,  43,  40,  37,  34,  31,  28,
    25,  22,  19,  16,  12,  9,   6,   3,   0,   -3,  -6,  -9,  -12, -16, -19,
    -22, -25, -28, -31, -34, -37, -40, -43, -46, -49, -51, -54, -57, -60, -63,
    -65, -68, -71, -73, -76, -78, -81, -83, -85, -88, -90, -92, -94, -96, -98,
    -100, -102, -104, -106, -107, -109, -111, -112, -113, -115, -116, -117,
    -118, -120, -121, -122, -122, -123, -124, -125, -125, -126, -126, -126,
    -127, -127, -127, -127, -127, -127, -127, -126, -126, -126, -125, -125,
    -124, -123, -122, -122, -121, -120, -118, -117, -116, -115, -113, -112,
    -111, -109, -107, -106, -104, -102, -100, -98, -96, -94, -92, -90, -88,
    -85, -83, -81, -78, -76, -73, -71, -68, -65, -63, -60, -57, -54, -51, -49,
    -46, -43, -40, -37, -34, -31, -28, -25, -22, -19, -16, -12, -9, -6, -3};

#define COS(a) sin_table[(uint8_t)((a) + 64)]
#define SIN(a) sin_table[(uint8_t)(a)]

// Bitmap-addressing helper tables (classic 6502 trick: the chip has no
// hardware multiply, so trade a little RAM for skipping one at
// runtime). row_offset[cell_row] replaces "(y>>3)*320"; bit_mask[x&7]
// replaces "0x80>>(x&7)".
static const uint16_t row_offset[25] = {
    0,    320,  640,  960,  1280, 1600, 1920, 2240, 2560, 2880, 3200, 3520,
    3840, 4160, 4480, 4800, 5120, 5440, 5760, 6080, 6400, 6720, 7040, 7360,
    7680};
static const uint8_t bit_mask[8] = {0x80, 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x01};

// Cube vertices, centered on the origin.
#define CUBE_SIZE 55
static const int16_t cube_verts[8][3] = {
    {-CUBE_SIZE, -CUBE_SIZE, -CUBE_SIZE}, {CUBE_SIZE, -CUBE_SIZE, -CUBE_SIZE},
    {CUBE_SIZE, CUBE_SIZE, -CUBE_SIZE},   {-CUBE_SIZE, CUBE_SIZE, -CUBE_SIZE},
    {-CUBE_SIZE, -CUBE_SIZE, CUBE_SIZE},  {CUBE_SIZE, -CUBE_SIZE, CUBE_SIZE},
    {CUBE_SIZE, CUBE_SIZE, CUBE_SIZE},    {-CUBE_SIZE, CUBE_SIZE, CUBE_SIZE},
};

// The 12 edges, as pairs of vertex indices.
static const uint8_t cube_edges[12][2] = {
    {0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6},
    {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7},
};

static int16_t proj_x[8], proj_y[8];
static int16_t prev_x[8], prev_y[8];

// FPS/MHz HUD, drawn in the top-left corner of the bitmap. Every cube
// vertex stays within ~95px of screen center (see plot_xor's comment),
// so columns 0-7 (x 0-63) are never touched by the cube -- a safe,
// permanent home for the HUD text.
//
// Glyphs 0-9 are digits, 10 is 'F', 11 is 'M'. Rather than hand-drawing
// a pixel font (easy to get subtly wrong), these are copied once at
// startup from the real character ROM: with CHAREN (CPU port bit 2)
// cleared, $D000-$DFFF briefly shows the character generator instead
// of I/O registers. In the default (uppercase/graphics) character
// set, screen code == PETSCII for digits, and 'A'-'Z' map to screen
// codes 1-26, so 'F' is 6 and 'M' is 13; each glyph is 8 bytes.
static uint8_t font_glyphs[12][8];

static void copy_font(void) {
  volatile uint8_t *cpu_port = (volatile uint8_t *)0x0001;
  const uint8_t *char_rom = (const uint8_t *)0xd000;
  uint8_t saved = *cpu_port;

  SEI();
  *cpu_port = saved & (uint8_t)~0x04; // CHAREN=0: character ROM visible
  for (uint8_t d = 0; d < 10; d++) {
    memcpy(font_glyphs[d], char_rom + ((0x30 + d) * 8), 8);
  }
  memcpy(font_glyphs[10], char_rom + (6 * 8), 8);  // 'F'
  memcpy(font_glyphs[11], char_rom + (13 * 8), 8); // 'M'
  *cpu_port = saved;
  CLI();
}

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

// Busy-waits until the VIC-II reaches a given raster line. Used to
// start each frame's redraw at a fixed point (bottom of the visible
// screen), instead of at a random moment while the previous frame is
// still being scanned out -- without this, the erase/redraw is
// visible tearing across the picture as it happens.
static void wait_raster(uint8_t line) {
  while (VIC.rasterline != line) {
  }
}

// Pure 1-second timebase for the FPS readout: counts raster IRQs
// (fixed 50/sec on PAL, independent of CPU turbo speed) and raises
// second_flag once 50 have passed. Deliberately does nothing else
// (earlier versions also pulsed the border color here, which just
// looked like unwanted flicker once bitmap mode was added).
static volatile uint8_t raster_ticks = 0;
static volatile uint8_t second_flag = 0;

// Installed at the soft IRQ vector ($0314/$0315). By the time this
// runs, the Kernal's IRQ entry stub ($FF48) has already pushed A/X/Y
// onto the stack, so it must NOT use a plain RTI/RTS: it has to finish
// with "jmp $ea81", the Kernal's matching register-restore-and-RTI
// exit point. The whole body up to that jump is ordinary C, operating
// on plain globals -- this only stays safe because the function has
// no locals/calls that would need a stack frame, so the compiler
// never emits a prologue to unwind.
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

// Direct keyboard matrix scan for '+' and '-'. Both live in column
// PA5; '+' is row PB0, '-' is row PB3 (C64-Wiki keyboard matrix
// table). Needed because install_irq() disabled CIA1's own interrupt,
// which normally drives the Kernal's keyboard buffer -- so
// cbm_k_getin() would never see a key. No locking needed around the
// read: with CIA1 interrupts off, nothing else ever touches CIA1.pra.
static void poll_turbo_keys(uint8_t *speed) {
  CIA1.pra = 0xdf; // select column PA5 only
  uint8_t rows = CIA1.prb;
  CIA1.pra = 0xff; // deselect

  if (!(rows & 0x01) && *speed < 15) { // '+' (PB0)
    (*speed)++;
    U64_SPEED = *speed;
  } else if (!(rows & 0x08) && *speed > 0) { // '-' (PB3)
    (*speed)--;
    U64_SPEED = *speed;
  }
}

static void init_bitmap(void) {
  // Select VIC bank 1 ($4000-$7FFF) via CIA2 port A bits 0-1 (%10,
  // inverted encoding: %11=bank0 %10=bank1 %01=bank2 %00=bank3).
  CIA2.pra = (CIA2.pra & 0xfc) | 0x02;

  // Screen/color RAM at bank+$0000 ($4000), bitmap at bank+$2000
  // ($6000): high nibble = screen offset in 1K steps (0), bit 3 =
  // bitmap offset in 8K steps (1).
  VIC.addr = 0x08;

  // Enable bitmap mode (BMM); keep display enable/25-row/scroll defaults.
  VIC.ctrl1 |= 0x20;

  memset((void *)VIC_BANK1_BITMAP, 0x00, 8000);   // all pixels off
  memset((void *)VIC_BANK1_SCREEN, 0x01, 1000);   // per cell: bg=black(0), fg=white(1)
}

// XOR-plots one pixel into the hires bitmap. Used for both drawing
// and erasing: plotting the same pixel twice restores it, so redrawing
// the previous frame's lines before drawing the new ones erases them
// without a full screen clear.
//
// No bounds check: every cube vertex is at distance CUBE_SIZE*sqrt(3)
// (~95px) from the screen center, and rotation preserves that
// distance, so projected coordinates can never leave the 320x200
// bitmap -- checking per pixel would just be wasted cycles.
static void plot_xor(int16_t x, int16_t y) {
  uint16_t offset = row_offset[y >> 3] + (uint16_t)(x & ~7) + (uint8_t)(y & 7);
  VIC_BANK1_BITMAP[offset] ^= bit_mask[x & 7];
}

// Draws one HUD glyph at a given character-cell position (not pixel
// position). A cell's 8 rows are contiguous in the bitmap, so this is
// a plain 8-byte overwrite -- no erase step needed, unlike the cube's
// XOR lines, since every glyph is redrawn as a fully opaque 8x8 block.
static void draw_char(uint8_t cell_col, uint8_t cell_row, uint8_t glyph_index) {
  uint16_t offset = row_offset[cell_row] + (uint16_t)cell_col * 8;
  memcpy((void *)&VIC_BANK1_BITMAP[offset], font_glyphs[glyph_index], 8);
}

static void draw_hud(uint8_t fps, uint8_t mhz) {
  draw_char(0, 0, 10); // 'F'
  draw_char(1, 0, fps / 10);
  draw_char(2, 0, fps % 10);

  draw_char(0, 1, 11); // 'M'
  draw_char(1, 1, mhz / 10);
  draw_char(2, 1, mhz % 10);
}

// Standard integer Bresenham line, XOR-plotting every pixel.
static void draw_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
  int16_t dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
  int16_t dy = (y1 > y0) ? (y0 - y1) : (y1 - y0); // negative abs(dy)
  int16_t sx = (x0 < x1) ? 1 : -1;
  int16_t sy = (y0 < y1) ? 1 : -1;
  int16_t err = dx + dy;

  for (;;) {
    plot_xor(x0, y0);
    if (x0 == x1 && y0 == y1) {
      break;
    }
    int16_t e2 = err * 2;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

static void draw_cube(const int16_t *xs, const int16_t *ys) {
  for (uint8_t i = 0; i < 12; i++) {
    uint8_t a = cube_edges[i][0];
    uint8_t b = cube_edges[i][1];
    draw_line(xs[a], ys[a], xs[b], ys[b]);
  }
}

// Rotates the cube by (angle_y, angle_x) and projects it orthographically
// (no perspective divide -- cheap on a 6502, and still reads as a
// convincingly rotating cube) onto the 320x200 bitmap, centered.
static void rotate_and_project(uint8_t angle_x, uint8_t angle_y) {
  int16_t sx = SIN(angle_x), cx = COS(angle_x);
  int16_t sy = SIN(angle_y), cy = COS(angle_y);

  for (uint8_t i = 0; i < 8; i++) {
    int16_t x = cube_verts[i][0];
    int16_t y = cube_verts[i][1];
    int16_t z = cube_verts[i][2];

    // Rotate around Y, then around X. sin/cos are scaled by ~127, so
    // every product needs rescaling back down afterwards -- done with
    // a >>7 (divide by 128) instead of an exact /127: a 6502 has no
    // hardware division, so a shift is far cheaper than a division
    // routine, and the resulting ~0.8% scale error is invisible on a
    // wireframe cube.
    int16_t x1 = (int16_t)(x * cy - z * sy) >> 7;
    int16_t z1 = (int16_t)(x * sy + z * cy) >> 7;
    int16_t y2 = (int16_t)(y * cx - z1 * sx) >> 7;

    proj_x[i] = 160 + x1;
    proj_y[i] = 100 - y2; // screen Y grows downward
  }
}

int main(void) {
  uint8_t speed = 0;
  uint8_t angle_x = 0, angle_y = 0;
  uint8_t have_prev = 0;
  uint16_t loop_count = 0;
  uint8_t fps = 0;

  copy_font();
  install_irq();
  init_bitmap();

  uint8_t has_turbo = detect_u64_turbo();
  if (has_turbo) {
    speed = U64_SPEED & 0x0f;
  }

  draw_hud(0, has_turbo ? u64_mhz_table[speed] : 1);

  for (;;) {
    wait_raster(250); // start each frame's redraw at a fixed point
    loop_count++;     // main-loop passes per second == the FPS readout

    if (have_prev) {
      draw_cube(prev_x, prev_y); // XOR-erase the previous frame
    }

    rotate_and_project(angle_x, angle_y);
    draw_cube(proj_x, proj_y);

    memcpy(prev_x, proj_x, sizeof(prev_x));
    memcpy(prev_y, proj_y, sizeof(prev_y));
    have_prev = 1;

    angle_x += 1;
    angle_y += 2;

    if (has_turbo) {
      poll_turbo_keys(&speed);
    }

    if (second_flag) {
      SEI();
      second_flag = 0;
      CLI();

      fps = (uint8_t)loop_count;
      loop_count = 0;

      uint8_t mhz = has_turbo ? u64_mhz_table[U64_SPEED & 0x0f] : 1;
      draw_hud(fps, mhz);
    }
  }

  return 0;
}
