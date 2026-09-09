//
// C64 / C64U (Ultimate 64) rotating cube, wireframe or flat-shaded
//
// Multicolor bitmap-mode demo (see mc_clear_mask's comment: 160
// distinguishable columns, up to 4 pixel codes per 8x8 cell): a cube
// rotates continuously, one rotation step per main-loop pass. Since
// the loop is NOT vsync-locked, the spin speed directly reflects real
// CPU throughput -- on a plain C64 it turns at the fixed ~1 MHz rate,
// on a real Ultimate 64 with turbo active it visibly spins faster. A
// detected Ultimate 64/Elite-II is bumped to >=10MHz right at startup
// (see main()/MIN_TURBO_SPEED_INDEX) rather than staying at whatever
// speed it happened to power on with, so the difference is visible
// immediately, not only after switching render modes. +/- change the
// turbo speed live from there (real Ultimate 64 hardware only; see
// detect_u64_turbo()).
//
// Three cube render modes, switched live with the '1'/'2'/'3' keys
// (see poll_mode_keys()), plus one diagnostic mode ('4'):
//   '1' -- wireframe (the original mode: 12 edges, Bresenham lines)
//   '2' -- flat shading: each visible face solid-filled, lit or unlit
//          (FLAT_FACE_COLOR_A/B) by real per-face lighting against a
//          fixed light source (see light_faces()), with a black
//          outline (see draw_faces_flat()); needs real turbo
//          hardware, and raises the turbo speed to >=10MHz first if
//          it isn't already (see poll_mode_keys())
//   '3' -- Gouraud (Stage 2 of IMPLEMENTATION_PLAN.md): per-pixel
//          shading instead of per-face, interpolating each face's
//          per-vertex lighting (light_gouraud_vertices()) across its
//          interior and quantizing into MODE_GOURAUD's own four-code
//          palette (two static shade tones plus an ALM-alternated
//          slot, see this file's palette comment near MC_BG), ordered-
//          dithered at each quantization boundary (see
//          gouraud_dither_code()); no face outline (no pixel code left
//          for one); needs maximum turbo (see MAX_TURBO_SPEED_INDEX)
//   '4' -- MODE_ALM_TEST, a permanent diagnostic mode for tuning
//          GOURAUD_ALM_COLOR_A/B, not part of the cube demo itself --
//          see draw_alm_test_pattern()'s comment
// The point of '1'/'2'/'3' is to make the FPS cost of each
// progressively more expensive, per-pixel technique directly visible
// against the cheaper ones at the same turbo speed.
//
// A small FPS/MHz HUD is drawn directly into the bitmap (top-left
// corner, using glyphs copied from the character ROM -- bitmap mode
// has no text-screen output, so plain printf()/Kernal CHROUT isn't an
// option here). FPS is loop passes per second; since the buffer flip
// is raster-synced (see wait_raster()), it's capped at 50 and reads
// below that only when a frame takes longer than one PAL frame to
// draw -- i.e. it shows whether the demo is keeping up, not raw
// throughput like the text-mode version's unsynced counter did.
//
// Double buffered: each frame is drawn completely into the VIC bank
// that is currently NOT being displayed, then a single CIA2 bank-select
// write flips the display to it. This makes the in-progress drawing
// (the visible "line by line" tearing a single-buffer XOR-draw/erase
// approach has) impossible to see -- the screen only ever shows a
// complete, previously-finished frame, regardless of how long a frame
// takes to build.
//
// See README.md for the general C64U toolchain writeup.
//

#include <6502.h> // SEI()/CLI(), used only as a brief guard in poll_turbo_keys()
#include <c64.h>
#include <stdint.h>
#include <string.h>

// Ultimate 64 turbo control register (bits 0-3: speed index 0-15).
#define U64_SPEED (*(volatile uint8_t *)0xD031)

// Speed index -> MHz, for the original Ultimate 64. Per the official
// docs (https://1541u-documentation.readthedocs.io/en/latest/config/
// turbo_mode.html, checked 2026-08-31), the Elite-II uses a genuinely
// different table from index 4 up (not just a higher max):
//   index:     0  1  2  3  4  5  6   7   8   9  10  11  12  13  14  15
//   U64:       1  2  3  4  5  6  8  10  12  14  16  20  24  32  40  48
//   Elite-II:  1  2  3  4  6  8 10  12  14  16  20  24  32  40  48  64
// There is no documented register to tell the two apart in software --
// $D031's 4-bit index means different MHz depending on which physical
// board is running it, and nothing else exposes which one that is. So
// this table (matched in VICE's c64turbo_multiplier_table -- keep both
// in sync) stays the U64-only one rather than guessing at a variant;
// on an Elite-II, the MHz reading here will be wrong at index >= 4
// (understated) until/unless a real detection mechanism turns up.
// A newer, even faster variant ("Commodore 77", ~77MHz, AMD Artix 7
// XC7A100T FPGA) was announced 2026-08 but has no public technical
// documentation yet -- not represented here at all.
static const uint8_t u64_mhz_table[16] = {1,  2,  3,  4,  5,  6,  8,  10,
                                           12, 14, 16, 20, 24, 32, 40, 48};

// Double-buffered bitmap mode: buffer A lives in VIC bank 1
// ($4000-$7FFF), buffer B in VIC bank 2 ($8000-$BFFF). Both are well
// clear of this program (loaded at $0801, comfortably under $4000)
// and of the character ROM shadow (which only affects the
// $1000-$1FFF / $9000-$9FFF windows). CIA2 port A bits 0-1 select the
// displayed bank (inverted encoding: %11=bank0 %10=bank1 %01=bank2
// %00=bank3); $D018's screen/bitmap offsets are bank-relative, so the
// same VIC.addr value (0x08) works for either buffer -- only the bank
// select needs to change to flip between them.
#define BUF_A_BANK_BITS 0x02 // bank 1
#define BUF_B_BANK_BITS 0x01 // bank 2
#define BUF_A_SCREEN ((volatile uint8_t *)0x4000) // 1000 bytes, per-cell colors
#define BUF_A_BITMAP ((volatile uint8_t *)0x6000) // 8000 bytes, 160x200x2bpp
#define BUF_B_SCREEN ((volatile uint8_t *)0x8000)
#define BUF_B_BITMAP ((volatile uint8_t *)0xa000)

// Indexed by a single "which buffer is on screen" flag (0=A, 1=B) so
// the draw target and the bank-select write can never desync the way
// two independent A/B ternaries could.
static volatile uint8_t *const bitmap_bufs[2] = {BUF_A_BITMAP, BUF_B_BITMAP};
static volatile uint8_t *const screen_bufs[2] = {BUF_A_SCREEN, BUF_B_SCREEN};
static const uint8_t bank_bits[2] = {BUF_A_BANK_BITS, BUF_B_BANK_BITS};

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

// Bitmap-addressing helper table (classic 6502 trick: the chip has no
// hardware multiply, so trade a little RAM for skipping one at
// runtime). row_offset[cell_row] replaces "(y>>3)*320". This grid is
// identical for hires and multicolor bitmap mode -- a cell is still 8
// bitmap bytes (one per scanline), each still 320 bytes per row of 8
// scanlines -- only the *meaning* of the bits inside each byte differs
// (see mc_clear_mask/mc_shift below), so this table needed no change
// when this file moved from hires to multicolor bitmap mode.
static const uint16_t row_offset[25] = {
    0,    320,  640,  960,  1280, 1600, 1920, 2240, 2560, 2880, 3200, 3520,
    3840, 4160, 4480, 4800, 5120, 5440, 5760, 6080, 6400, 6720, 7040, 7360,
    7680};

// Multicolor bitmap mode (VIC.ctrl1 BMM=1 *and* VIC.ctrl2 MCM=1 -- see
// enable_bitmap_display()) packs 2 bits per pixel instead of hires'
// 1, so each byte holds 4 pixel-pairs instead of 8 single bits, and
// each pixel is 2 screen-pixels wide -- 160 distinguishable columns
// across the 320-pixel-wide screen instead of hires' 320, in exchange
// for a 2-bit color *code* per pixel instead of 1. All 4 codes are
// used, and -- this is the key design choice -- all 4 are given a
// single FIXED meaning for the program's entire lifetime (or for as
// long as the current render mode is active), never a per-cell one.
// For MODE_WIREFRAME/MODE_FLAT:
//   code 00 -> VIC.bgcolor0 ($D021): the screen background, always
//              SCREEN_BG_COLOR. Global register, not bank-switched,
//              but that's fine: it's a true constant, never needs to
//              differ between frames/buffers.
//   code 01 -> this cell's screen-RAM high nibble. Bank-switched (so
//              correctly double-buffered), but set to the SAME value
//              for every one of the 1000 cells in a buffer, not
//              per-cell -- WIREFRAME_LINE_COLOR in wireframe mode,
//              FLAT_FACE_COLOR_A in flat-shading mode (see
//              FLAT_SCREEN_COLOR/DEFAULT_SCREEN_COLOR).
//   code 10 -> this cell's screen-RAM low nibble, same idea: uniformly
//              FLAT_FACE_COLOR_B in flat mode (unused/inert in
//              wireframe mode, since nothing there ever draws a
//              code-10 pixel).
//   code 11 -> color RAM ($D800), NOT bank-switched -- one physical 1K
//              nibble array shared by both buffers, so anything that
//              needs to *differ* between buffers can't safely live
//              here without a shadow-copy-at-flip scheme this demo
//              doesn't have. But the outline color (WIREFRAME_LINE_COLOR)
//              never needs to differ between buffers or frames within
//              wireframe/flat -- it's a true constant there, exactly
//              like VIC.bgcolor0 -- so main()'s loop only ever rewrites
//              it on an actual render_mode change (color_ram_mode, see
//              that global's comment), not every frame; the initial
//              WIREFRAME_LINE_COLOR fill in enable_bitmap_display() is
//              just that same logic's starting point.
//
// MODE_GOURAUD reassigns all four -- see GOURAUD_SHADE_LO's comment for
// why: code 00 (VIC.bgcolor0) becomes the ALM-alternated slot instead
// of background (a raster IRQ flips it between GOURAUD_ALM_COLOR_A/B
// while scanning the cube's rows, see IMPLEMENTATION_PLAN.md's ALM
// section), so background moves to code 01 (GOURAUD_SCREEN_COLOR's high
// nibble) to get out of its way; code 10 is the darkest static shade
// (GOURAUD_SHADE_LO); code 11 (color RAM) is the brightest static shade
// (GOURAUD_SHADE_HI) instead of an outline color -- MODE_GOURAUD draws
// no face outlines (see draw_faces_core()). gouraud_dither_code() picks
// among these three (two static + one ALM-dynamic) per pixel.
//
// Because codes 01/10 mean the same *fixed* color everywhere rather
// than something fill_row() decides per cell, two adjacent faces with
// different colors sharing a cell is no longer a conflict at all: each
// pixel in that cell just gets whichever of the two fixed codes its
// own face uses, independently of its neighbors. An earlier version
// gave fill_row() a full per-cell color byte to write, the classic
// C64 hires "color clash" (whichever face's fill_row() ran last for a
// shared cell wins, arbitrarily) -- usually a thin, tolerable seam,
// but a face that happens to be a thin, nearly edge-on sliver (right
// after rotating into visibility) could have almost its *entire* area
// overwritten by a neighboring fill, making it look like it never had
// its own color at all. Fixed codes make that failure mode impossible
// by construction, not just less likely.
//
// mc_clear_mask[pos]/mc_shift[pos] (pos = pixel index 0-3 within a
// byte, MSB-first) turn "byte" into "byte with pixel `pos` set to code
// c": byte = (byte & mc_clear_mask[pos]) | (c << mc_shift[pos]) -- see
// the MC_WRITE macro below, which is that expression itself.
#define MC_BG 0      // background in wireframe/flat; MODE_GOURAUD's
                     // ALM-alternated slot instead (see this block's
                     // MODE_GOURAUD paragraph above)
#define MC_FG 1      // wireframe line color; flat mode's FLAT_FACE_COLOR_A;
                     // MODE_GOURAUD's background (GOURAUD_SCREEN_COLOR)
#define MC_FACE_B 2  // flat mode's FLAT_FACE_COLOR_B; unused in wireframe;
                     // MODE_GOURAUD's darkest static shade (GOURAUD_SHADE_LO)
#define MC_OUTLINE 3 // flat mode's face-boundary line; unused in wireframe;
                     // MODE_GOURAUD's brightest static shade (GOURAUD_SHADE_HI),
                     // not an outline there
static const uint8_t mc_clear_mask[4] = {0x3f, 0xcf, 0xf3, 0xfc};
static const uint8_t mc_shift[4] = {6, 4, 2, 0};

// The masked read-modify-write shared by plot_set(), fill_row() and
// outline_edge() -- the only three places that write a raw pixel code
// into the bitmap. `off`/`pos` are whatever offset/pixel-index each
// caller already computed (their addressing differs enough -- a
// hoisted per-row offset in fill_row(), a fresh one per point
// elsewhere -- that it wasn't worth forcing through one addressing
// function too). A macro, not a function: this sits in the per-pixel
// hot loop behind every line and fill in the program, and a JSR/RTS
// per pixel would cost real, visible FPS on exactly the comparison
// (wireframe vs. flat-shaded) this demo exists to show.
#define MC_WRITE(off, pos, code) \
  (back_bitmap[off] = (back_bitmap[off] & mc_clear_mask[pos]) | ((code) << mc_shift[pos]))

// A byte with pixel code `code` repeated in all 4 positions -- what a
// masked MC_WRITE() converges to after doing all 4 of a byte's pixels
// one at a time. fill_row() uses this to skip straight to a single
// plain store for any byte a fill span covers *entirely*, instead of
// 4 read-mask-or-store cycles for identical pixels. Indexed the same
// way mc_clear_mask[]/mc_shift[] are (by pixel code 0-3); values are
// just code*0x55 (0x55 = 0b01010101), but a table avoids a multiply
// for what's otherwise this file's single hottest loop.
static const uint8_t mc_fill_byte[4] = {0x00, 0x55, 0xAA, 0xFF};

// Same idea as mc_fill_byte[], one step further: outline_edge() always
// writes the one fixed code MC_OUTLINE (3, i.e. bit pair 11), never
// anything else. Setting a bit pair to 11 with an OR alone gives the
// same result as MC_WRITE's full read-AND-mask-then-OR for that one
// code, because forcing bits to 1 doesn't care what they were before
// -- so outline_edge() can skip the AND/mc_clear_mask[] step entirely
// and just OR this pixel's two bits in. Values are mc_clear_mask[]'s
// bitwise complement (equivalently MC_OUTLINE << mc_shift[pos]), by
// pixel index 0-3.
static const uint8_t mc_outline_or_mask[4] = {0xc0, 0x30, 0x0c, 0x03};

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

// The 6 faces, as 4 vertex indices each. Each face is wound so that,
// in the cube's un-rotated rest pose, (v[1]-v[0]) x (v[3]-v[0]) points
// outward (away from the origin) -- see face_visible()'s comment for
// why that winding is what makes backface culling work after
// rotation, not just at rest.
static const uint8_t cube_faces[6][4] = {
    {0, 3, 2, 1}, // z = -CUBE_SIZE
    {4, 5, 6, 7}, // z = +CUBE_SIZE
    {0, 1, 5, 4}, // y = -CUBE_SIZE
    {3, 7, 6, 2}, // y = +CUBE_SIZE
    {0, 4, 7, 3}, // x = -CUBE_SIZE
    {1, 2, 6, 5}, // x = +CUBE_SIZE
};

// All colors this demo uses, named by role rather than left as bare
// palette-index literals, so changing the look is a one-line edit
// here instead of a hunt through memset()/array calls below. Values
// are standard C64 palette indices from c64.h (COLOR_BLACK=0 ..
// COLOR_GRAY3=15).
#define SCREEN_BG_COLOR COLOR_WHITE          // wireframe/flat's code 00
                                              // (VIC.bgcolor0); MODE_GOURAUD
                                              // moves background to code 01
                                              // instead -- see GOURAUD_*
                                              // below and MC_BG's comment.
#define WIREFRAME_LINE_COLOR COLOR_BLACK     // wireframe's code 01; flat mode's
                                              // outline, code 11 (color RAM)
#define FLAT_FACE_COLOR_A COLOR_LIGHTBLUE    // flat mode's code 01: lit faces
                                              // (see light_faces())
#define FLAT_FACE_COLOR_B COLOR_BLUE         // flat mode's code 10: unlit faces

// MODE_GOURAUD's own palette -- deliberately NOT FLAT_FACE_COLOR_A/B, and
// deliberately reassigns what each pixel code means (see MC_BG's comment
// for the full reasoning): code 00 (VIC.bgcolor0) is freed up from
// "background" to become the ALM-alternated slot (Stage 2's ALM step,
// IMPLEMENTATION_PLAN.md), so background moves to code 01 instead, and
// code 11 (color RAM, MODE_FLAT's outline) becomes a third static shade
// instead of an outline -- MODE_GOURAUD draws no face outlines.
//
// GOURAUD_ALM_COLOR_A/B: real signal-level PAL luminance blend (see
// IMPLEMENTATION_PLAN.md Stage 2's ALM section), not just a visually
// similar pair -- picked from the actual Colodore palette RGB values
// (vice's data/C64/colodore.vpl, a hardware-calibrated palette), not
// recalled from memory: computing 0.299R+0.587G+0.114B for all 16 C64
// colors and ranking every pair by luma delta found COLOR_GRAY2/
// COLOR_LIGHTBLUE the closest of all 120 possible pairs (delta 1.13,
// lumas 120.0/118.9) -- confirmed by measurement, not assumed.
#define GOURAUD_SHADE_LO COLOR_BLUE       // code 10: darkest static shade
#define GOURAUD_ALM_COLOR_A COLOR_GRAY2   // code 00: ALM pair, side A
#define GOURAUD_ALM_COLOR_B COLOR_LIGHTBLUE // code 00: ALM pair, side B
#define GOURAUD_SHADE_HI COLOR_CYAN       // code 11: brightest static shade

// The uniform screen-RAM byte a buffer's 1000 cells all get set to,
// picked by render_mode and applied only once per mode transition (see
// buf_mode/main()'s loop) since -- now that codes 01/10 mean the same
// fixed color everywhere rather than something fill_row() decides per
// cell (see mc_clear_mask's comment) -- nothing ever needs to change a
// single cell's byte individually again while a buffer stays in the
// same mode:
//   DEFAULT_SCREEN_COLOR (wireframe): WIREFRAME_LINE_COLOR in the high
//     nibble (code 01, what draw_line()'s MC_FG pixels show); low
//     nibble inert, nothing there ever draws a code-10 pixel.
//   FLAT_SCREEN_COLOR (flat shading): FLAT_FACE_COLOR_A in the high
//     nibble (code 01), FLAT_FACE_COLOR_B in the low nibble (code 10)
//     -- see fill_face()'s `code` parameter for which of the two a
//     given face's fill actually draws with.
//   GOURAUD_SCREEN_COLOR (Gouraud dithering): SCREEN_BG_COLOR in the
//     high nibble (code 01 -- background moved here, see GOURAUD_SHADE_LO's
//     comment), GOURAUD_SHADE_LO in the low nibble (code 10, the
//     darkest of the three shading tones -- see gouraud_dither_code()).
#define DEFAULT_SCREEN_COLOR ((WIREFRAME_LINE_COLOR << 4) | SCREEN_BG_COLOR)
#define FLAT_SCREEN_COLOR ((FLAT_FACE_COLOR_A << 4) | FLAT_FACE_COLOR_B)
#define GOURAUD_SCREEN_COLOR ((SCREEN_BG_COLOR << 4) | GOURAUD_SHADE_LO)

// Which of the two flat-shading pixel codes (MC_FG or MC_FACE_B) each
// physical face fills with -- so which of the two fixed colors
// (FLAT_SCREEN_COLOR) it shows. Recomputed every frame by
// light_faces() from real per-face lighting, not a fixed pattern: a
// face's code can change as the cube rotates and its orientation
// relative to light_dir[] changes. Declared here (not local to
// light_faces()) because fill_face() (called from draw_faces_flat())
// needs to read it per face too.
static uint8_t face_pixel_code[6];

// Per-vertex Lambertian dot product for MODE_GOURAUD, recomputed every
// frame by light_gouraud_vertices() -- the Stage 2 (IMPLEMENTATION_PLAN.md)
// analogue of face_pixel_code[], but a continuous per-vertex value
// instead of a discrete per-face code, meant to be interpolated across
// a face's interior (see edge_scan_i()/fill_row_gouraud()) rather than
// looked up once per face.
static int16_t vertex_dot[8];

// Scale every cube face's normal is expressed at (see light_faces()):
// not a true unit vector, same reasoning as sin_table's fixed-point
// scale -- no hardware divide on a 6502, so normalizing to a
// fractional length isn't worth doing at all when only the *sign* of
// a dot product against light_dir[] is ever used.
//
// No face_normals[] table: every cube face's un-rotated normal is
// already exactly +X, -X, +Y, -Y, +Z or -Z (axis-aligned, see
// cube_faces[]'s comment), so rotating all 6 individually would
// rotate the same 3 directions twice each, just negated. light_faces()
// instead rotates the 3 object-space axes once ("right"/"up"/
// "forward") and gets each face's normal -- and each opposite face's,
// for free via a sign flip -- from those, half the rotate_vec() calls
// and their software multiplications a naive 6-normal version needs.
#define NORMAL_SCALE 127

// Fixed light direction (points *toward* the light source, standard
// Lambertian convention: a face is lit when its normal has a positive
// component along this vector -- see light_faces()). Never rotated,
// unlike face_normals[] -- effectively a lamp fixed in the room while
// the cube spins in front of it, which is what makes a face's
// lit/unlit state actually change as it turns instead of being a
// static per-face pattern. No Z component: face_visible() already
// guarantees every *visible* face's rotated normal has a positive Z
// (faces the viewer, see its comment), so a nonzero light_dir Z would
// bias every visible face toward "lit" regardless of which way it's
// turned and wash out the left/right, up/down variation this is
// meant to show.
static const int16_t light_dir[3] = {-90, 60, 0};

static int16_t proj_x[8], proj_y[8];

// Per-scanline x-extent accumulator for fill_face()/fill_face_gouraud(),
// one entry per bitmap row (only the rows a given face's ymin..ymax
// spans are ever touched); SCAN_IMIN/SCAN_IMAX are fill_face_gouraud()'s
// parallel per-row interpolated vertex-intensity (see vertex_dot[]) at
// whichever edge crossing produced SCAN_XMIN[y]/SCAN_XMAX[y] -- written
// by edge_scan_i() in lockstep with the x it's paired with, so
// fill_row_gouraud() can linearly interpolate intensity across x
// between (SCAN_XMIN[y], SCAN_IMIN[y]) and (SCAN_XMAX[y], SCAN_IMAX[y]),
// the same DDA idea as x, just carried alongside it.
//
// NOT plain `static int16_t[200]`: the linker has no idea $4000+ is
// reserved for BUF_A_SCREEN/BUF_A_BITMAP below, so ordinary BSS
// placement can (and once did) silently grow into it -- see "Manually-
// addressed VIC buffers vs. the linker's automatic BSS placement" in
// docs/development-notes.md for the full incident. Fixed addresses in
// the unused gap between BUF_A_SCREEN ($4000-$43E7) and BUF_A_BITMAP
// ($6000-$7FFF) instead, computed from one SCRATCH_BASE + running
// offsets (not four independently hand-typed literals, so a later
// addition can't silently drift into an earlier one's space) --
// src/link.ld turns any future BSS overflow into a hard link error as
// a second line of defense.
#define SCRATCH_BASE 0x4400
#define SCAN_XMIN ((int16_t *)(SCRATCH_BASE)) // 200 entries, 400 bytes
#define SCAN_XMAX ((int16_t *)(SCRATCH_BASE + 400))  // 200 entries, 400 bytes
#define SCAN_IMIN ((int16_t *)(SCRATCH_BASE + 800))  // 200 entries, 400 bytes
#define SCAN_IMAX ((int16_t *)(SCRATCH_BASE + 1200)) // 200 entries, 400 bytes

// Points at whichever buffer is currently being drawn into (the one
// NOT on screen). Sub-frame draw progress is only ever visible in
// this back buffer -- the display only ever shows a complete,
// previously-finished frame, so there's no tearing regardless of how
// long a frame takes to build.
static volatile uint8_t *back_bitmap;

// Points at the back buffer's screen RAM. Set once to
// DEFAULT_SCREEN_COLOR or FLAT_SCREEN_COLOR whenever a buffer's mode
// changes (see buf_mode/main()'s loop) -- never touched per-cell or
// per-frame, since codes 01/10's colors are fixed for a buffer's
// entire time in a given mode (see mc_clear_mask's comment).
static volatile uint8_t *back_screen;

// Render mode, switched live via the '1'/'2'/'3' keys (see
// poll_mode_keys()). MODE_GOURAUD is Stage 2 of IMPLEMENTATION_PLAN.md:
// its own four-code palette (see this file's palette comment near
// MC_BG), not MODE_FLAT's FLAT_SCREEN_COLOR -- face_pixel_code[]'s
// one-code-per-face choice is replaced by a per-pixel dithered choice
// across those four codes (see fill_row_gouraud()).
// MODE_ALM_TEST ('4' key): a permanent diagnostic mode, not part of
// the cube demo itself -- see draw_alm_test_pattern()'s comment. Kept as a
// real mode (not a separate debug build) so it's reachable live in a
// running VICE window without a rebuild-per-look-around cycle.
enum { MODE_WIREFRAME = 0, MODE_FLAT = 1, MODE_GOURAUD = 2, MODE_ALM_TEST = 3 };
static uint8_t render_mode = MODE_WIREFRAME;

// Tracks which mode each buffer's screen RAM is currently set up for,
// so main()'s loop only pays for a DEFAULT_SCREEN_COLOR/FLAT_SCREEN_COLOR
// memset() on the first frame drawn into a buffer *after* render_mode
// actually changed -- not on every frame, since nothing during normal
// same-mode operation ever needs to touch a buffer's screen RAM again
// once it's set (see back_screen's comment). Starts at MODE_WIREFRAME,
// matching init_buffers()'s DEFAULT_SCREEN_COLOR fill for both buffers.
static uint8_t buf_mode[2] = {MODE_WIREFRAME, MODE_WIREFRAME};

// Tracks what color RAM ($D800, code 11) is currently set up for.
// Unlike buf_mode[], this is a single flag, not one per buffer: color
// RAM isn't bank-switched (see mc_clear_mask's comment on code 11), so
// there's only one physical copy to track regardless of which buffer
// is being drawn. Starts at MODE_WIREFRAME, matching
// enable_bitmap_display()'s initial WIREFRAME_LINE_COLOR fill.
static uint8_t color_ram_mode = MODE_WIREFRAME;

// FPS/MHz HUD, drawn in the top-left corner of the bitmap. Every cube
// vertex stays within ~95px of screen center (see plot_set's comment),
// so cell columns 0-7 (logical x 0-63) are never touched by the cube
// -- a safe, permanent home for the HUD text; each glyph is 2 cells
// wide (see font_glyphs' comment), so its widest row ("F99"-style, 3
// glyphs) only reaches columns 0-5, comfortably inside that margin.
//
// Glyphs 0-9 are digits, 10 is 'F', 11 is 'M'. Rather than hand-drawing
// a pixel font (easy to get subtly wrong), these are copied once at
// startup from the real character ROM: with CHAREN (CPU port bit 2)
// cleared, $D000-$DFFF briefly shows the character generator instead
// of I/O registers. In the default (uppercase/graphics) character
// set, screen code == PETSCII for digits, and 'A'-'Z' map to screen
// codes 1-26, so 'F' is 6, 'M' is 13, 'C' is 3, and 'U' is 21.
//
// Each glyph is stored as 2 adjacent cells' worth of multicolor bitmap
// bytes ([glyph][0] = left cell, [glyph][1] = right cell, 8 bytes/row
// each) rather than squeezed into 1: the character ROM's glyphs are
// hires-native (8 pixels wide, 1 bit each), and multicolor cells only
// hold 4 independent pixels, so cramming one glyph into one cell needs
// downsampling every row 8:4 -- tried first, and it lost exactly the
// detail that tells some letters apart at this resolution: both a
// simple "pick every other column" and an "OR pairs of columns"
// downsampling made 'M' read as 'H' (or as illegibly solid) on real
// hardware. Spending 2 cells per glyph instead avoids downsampling
// altogether -- see convert_glyph_to_multicolor() -- at the cost of
// the HUD text simply being twice as wide on screen, which the huge
// margin above easily absorbs.
static uint8_t font_glyphs[14][2][8];

// Converts one 8-row hires glyph (src: 1 bit/pixel, 8 pixels wide) to
// this program's multicolor format, spread losslessly across 2 cells
// (dst[0]/dst[1]: 2 bits/pixel, 4 pixels wide each) -- source bit i
// (0=leftmost) maps to multicolor pixel i one-to-one, in dst[0] for
// i<4 and dst[1] for i>=4, so every source pixel survives; see
// font_glyphs' comment for why this replaced downsampling into 1 cell.
static void convert_glyph_to_multicolor(const uint8_t *src, uint8_t dst[2][8]) {
  for (uint8_t r = 0; r < 8; r++) {
    uint8_t s = src[r];
    uint8_t left = 0, right = 0;
    for (uint8_t p = 0; p < 4; p++) {
      if (s & (0x80 >> p)) {
        left |= (MC_FG << mc_shift[p]);
      }
      if (s & (0x80 >> (p + 4))) {
        right |= (MC_FG << mc_shift[p]);
      }
    }
    dst[0][r] = left;
    dst[1][r] = right;
  }
}

static void copy_font(void) {
  volatile uint8_t *cpu_port = (volatile uint8_t *)0x0001;
  const uint8_t *char_rom = (const uint8_t *)0xd000;
  uint8_t saved = *cpu_port;
  uint8_t raw[8];

  SEI();
  *cpu_port = saved & (uint8_t)~0x04; // CHAREN=0: character ROM visible
  for (uint8_t d = 0; d < 10; d++) {
    memcpy(raw, char_rom + ((0x30 + d) * 8), 8);
    convert_glyph_to_multicolor(raw, font_glyphs[d]);
  }
  memcpy(raw, char_rom + (6 * 8), 8);
  convert_glyph_to_multicolor(raw, font_glyphs[10]); // 'F'
  memcpy(raw, char_rom + (13 * 8), 8);
  convert_glyph_to_multicolor(raw, font_glyphs[11]); // 'M'
  memcpy(raw, char_rom + (3 * 8), 8);
  convert_glyph_to_multicolor(raw, font_glyphs[12]); // 'C'
  memcpy(raw, char_rom + (21 * 8), 8);
  convert_glyph_to_multicolor(raw, font_glyphs[13]); // 'U'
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

// ALM raster-IRQ state machine (Stage 2's ALM step, IMPLEMENTATION_PLAN.md)
// -- ONE raster IRQ chain services both the once-per-frame timer tick
// above and, only while MODE_GOURAUD is being displayed, a chained
// per-scanline sequence that alternates VIC.bgcolor0 between
// GOURAUD_ALM_COLOR_A/B across the currently-displayed frame's cube
// rows. Not two independent IRQ systems -- one state machine with the
// frame-start tick as its entry point (see irq_handler()): every
// firing starts at RASTER_FRAME_START (raster line 0), and only
// chains into RASTER_ALM_LINE when ALM_ACTIVE says this frame needs
// it, returning to RASTER_FRAME_START once the chain reaches
// ALM_YMAX.
enum { RASTER_FRAME_START = 0, RASTER_ALM_LINE = 1 };

// Fixed addresses (SCRATCH_BASE-relative, see SCAN_XMIN's comment),
// not plain `static volatile uint8_t` -- these are shared between
// irq_handler() and main(), and the compiler's automatic zero-page
// placement doesn't know an asynchronous interrupt can be "active" at
// the same time as normal code; see "llvm-mos's imaginary register
// zero-page pool is not interrupt-safe" in docs/development-notes.md
// for the incident this avoids (both the first, smaller version of it
// -- one of these six landing in the compiler's own zero-page pool --
// and the bigger one inside irq_handler() itself, below).
//
// RASTER_PHASE/ALM_NEXT_COLOR/ALM_LINE are irq_handler()-internal
// state -- see that function's comment on why it can have no locals
// at all, not just none needing a stack frame. ALM_ACTIVE/ALM_YMIN/
// ALM_YMAX are set by main() right after the buffer flip (CIA2.pra
// write), inside a SEI()/CLI() pair (see that call site) so
// irq_handler() never sees a torn combination -- these describe the
// frame that is *about to be scanned out*, matching what the IRQ will
// actually service next, not whatever's still mid-draw in the back
// buffer. ALM_YMIN/ALM_YMAX come from the full 8-vertex screen-space
// bounding box (see main()'s loop), not per-visible-face -- a safe
// over-approximation: a few extra armed-but-empty ALM lines above/
// below the true silhouette just alternate bgcolor0 where no code-00
// pixel exists, harmless (see this file's MODE_GOURAUD palette comment
// near MC_BG for why background is never code 00 there).
// ALM_NEXT_COLOR: which of GOURAUD_ALM_COLOR_A/B the *next* ALM line
// firing writes -- toggled every firing, so consecutive raster lines
// alternate (the actual ALM effect). ALM_LINE: this firing's current
// raster line, read once via VIC.rasterline.
#define ALM_STATE_BASE (SCRATCH_BASE + 1600) // past SCAN_IMAX (1200+400)
#define RASTER_PHASE (*(volatile uint8_t *)(ALM_STATE_BASE + 0))
#define ALM_ACTIVE (*(volatile uint8_t *)(ALM_STATE_BASE + 1))
#define ALM_YMIN (*(volatile uint8_t *)(ALM_STATE_BASE + 2))
#define ALM_YMAX (*(volatile uint8_t *)(ALM_STATE_BASE + 3))
#define ALM_NEXT_COLOR (*(volatile uint8_t *)(ALM_STATE_BASE + 4))
#define ALM_LINE (*(volatile uint8_t *)(ALM_STATE_BASE + 5))

// Installed at the soft IRQ vector ($0314/$0315). By the time this
// runs, the Kernal's IRQ entry stub ($FF48) has already pushed A/X/Y
// onto the stack, so it must NOT use a plain RTI/RTS: it has to finish
// with "jmp $ea81", the Kernal's matching register-restore-and-RTI
// exit point. The whole body up to that jump is ordinary C, operating
// on plain globals -- this only stays safe because the function has
// no locals/calls that would need a stack frame, so the compiler
// never emits a prologue to unwind.
//
// RASTER_ALM_LINE's bgcolor0 write always happens first thing, before
// anything else in that branch, and nothing later in the *same* call
// ever writes it again -- an earlier draft restored SCREEN_BG_COLOR
// immediately once ALM_LINE reached ALM_YMAX, in the same call that
// had just written that final line's ALM_NEXT_COLOR, which clobbered
// it before the beam had advanced -- the last ALM line would never
// actually show its intended color. Fixed by only ever restoring
// SCREEN_BG_COLOR from the *next* RASTER_FRAME_START firing (a whole
// frame later, once the chain has genuinely finished, not the instant
// it decides to stop) -- see the ALM_ACTIVE-false branch below. Costs
// one extra, otherwise-harmless bgcolor0 write per frame in
// wireframe/flat mode (idempotent: it's already SCREEN_BG_COLOR
// there), traded for correctness of MODE_GOURAUD's actual last line.
//
// Bug history: this function's own compiled body once corrupted an
// in-progress memset() call running elsewhere in the program at the
// moment this IRQ fired -- llvm-mos's small zero-page "imaginary
// register" scratch pool ($02-$25) is shared, unprotected, between
// the SDK's own memset()/memcpy() and whatever the compiler picks for
// an ordinary comparison's temp here, and the two collided. Full
// account (disassembly evidence, why __attribute__((interrupt)) isn't
// usable here, the diagnosis technique) in "llvm-mos's imaginary
// register zero-page pool is not interrupt-safe",
// docs/development-notes.md. Fix, below: save/restore the whole pool
// ($02-$25, 36 bytes: __rc0 through __rc31, see imag-regs.ld -- a
// literal range, matching this file's existing inline-asm style of
// hardcoded addresses over named operands) around this entire
// function, not just the one register today's build happens to need.
void irq_handler(void) {
  asm volatile("ldx #0\n\t"
               "1:\n\t"
               "lda $02,x\n\t"
               "pha\n\t"
               "inx\n\t"
               "cpx #36\n\t"
               "bne 1b\n\t"
               ::: "memory");

  VIC.irr = 0xff; // ack VIC-II interrupt latch
  if (RASTER_PHASE == RASTER_FRAME_START) {
    raster_ticks++;
    if (raster_ticks >= 50) { // 50 raster IRQs = 1 second (PAL)
      raster_ticks = 0;
      second_flag = 1;
    }
    if (ALM_ACTIVE) {
      // Phase locked to ALM_YMIN's own parity (even=A, odd=B), not
      // always "A first" -- ALM_YMIN moves by a line or more between
      // frames as the cube rotates, and "always start on A" would let
      // the A/B assignment for a given *screen* raster line flip from
      // one frame to the next depending on which parity ALM_YMIN
      // happened to land on, a subtle frame-to-frame shimmer. Locking
      // to screen-space parity keeps "even raster -> A, odd -> B" a
      // true constant, same as gouraud_bayer2x2[]'s x&1/y&1 anchoring.
      ALM_NEXT_COLOR =
          (ALM_YMIN & 1) ? GOURAUD_ALM_COLOR_B : GOURAUD_ALM_COLOR_A;
      VIC.rasterline = ALM_YMIN;
      RASTER_PHASE = RASTER_ALM_LINE;
    } else {
      VIC.bgcolor0 = SCREEN_BG_COLOR;
    }
  } else { // RASTER_ALM_LINE
    VIC.bgcolor0 = ALM_NEXT_COLOR;
    ALM_LINE = VIC.rasterline;
    if (ALM_LINE >= ALM_YMAX) {
      VIC.rasterline = 0;
      RASTER_PHASE = RASTER_FRAME_START;
    } else {
      ALM_NEXT_COLOR = (ALM_NEXT_COLOR == GOURAUD_ALM_COLOR_A)
                            ? GOURAUD_ALM_COLOR_B
                            : GOURAUD_ALM_COLOR_A;
      VIC.rasterline = ALM_LINE + 1;
    }
  }
  // Restore in reverse order (LIFO): the push loop above wrote $02
  // first and $25 last, so $25 is on top of the stack and must come
  // off first.
  asm volatile("ldx #36\n\t"
               "2:\n\t"
               "dex\n\t"
               "pla\n\t"
               "sta $02,x\n\t"
               "cpx #0\n\t"
               "bne 2b\n\t"
               ::: "memory");
  asm volatile("jmp $ea81\n\t" ::: "memory");
}

static void install_irq(void) {
  uint8_t lo = (uint8_t)((uint16_t)irq_handler & 0x00ff);
  uint8_t hi = (uint8_t)(((uint16_t)irq_handler >> 8) & 0x00ff);

  SEI();

  // RASTER_PHASE/ALM_ACTIVE live at fixed addresses outside linker-
  // managed BSS (see that macro's comment), so unlike a normal static
  // they are NOT zero-initialized by the C runtime -- without this,
  // irq_handler()'s very first firing could read leftover boot-time
  // RAM content (BASIC/KERNAL workspace from before this program had
  // control) as a bogus phase/active value. Done before VIC.imr enables
  // the raster IRQ below, so it's always set before the handler can
  // possibly run.
  RASTER_PHASE = RASTER_FRAME_START;
  ALM_ACTIVE = 0;
  ALM_YMIN = 0;
  ALM_YMAX = 0;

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
// PA5; '+' is row PB0, '-' is row PB3.
//
// Cross-checking this got genuinely confusing, worth recording: VICE
// ships *two* keymap files per host-keyboard type, positional
// (gtk3_pos.vkm) and symbolic (gtk3_sym.vkm/gtk3_sym_de.vkm), and they
// disagree with each other here --
//   positional: minus row5/col0, plus row5/col3
//   symbolic:   plus row5/col0, minus row5/col3
// GTK3 VICE defaults to symbolic (see switch_keymap_file() in the
// local patched checkout's src/keymap.c: positional is only tried
// first on an explicit switch, symbolic is the fallback and "last
// resort" default), which is what a plain `x64sc -default` run (no
// keymap resource set) actually loads -- so symbolic is the one that
// matters here, and it agrees with this file's original mapping.
// (A previous revision "fixed" this to match the positional file
// instead, on the mistaken assumption that was the active one --
// undone once actually testing it showed +/- reversed.) Confirmed
// against the CIA1 read_ciapb() logic in the local patched VICE
// checkout (src/c64/c64cia1.c) too, the same way poll_mode_keys()'s
// '1'/'2' mapping was verified -- that part was never in question,
// only which keymap file's row/column pairing actually applies.
//
// Needed because install_irq() disabled CIA1's own interrupt, which
// normally drives the Kernal's keyboard buffer -- so cbm_k_getin()
// would never see a key. No locking needed around the read: with
// CIA1 interrupts off, nothing else ever touches CIA1.pra.
//
// Edge-triggered, not level-triggered: the main loop calls this once
// per raster-synced frame (50Hz, regardless of turbo speed -- see the
// wait_raster() call in main()), and a physical keypress routinely
// spans several frames (even a "quick tap" is typically 50-150ms, i.e.
// 2-7 frames at 50Hz). Reacting on raw pin state (as an earlier
// version of this function did) fired once per frame for as long as
// the key stayed down, so a single tap could bump the speed by several
// steps at once, and the exact amount depended on press duration, not
// intent. Tracking the previous frame's pin state and only acting on
// the down-transition makes one tap == exactly one step, however long
// the key happens to stay physically pressed.
static void poll_turbo_keys(uint8_t *speed) {
  static uint8_t plus_was_down = 0;
  static uint8_t minus_was_down = 0;

  CIA1.pra = 0xdf; // select column PA5 only
  uint8_t rows = CIA1.prb;
  CIA1.pra = 0xff; // deselect

  uint8_t plus_down = !(rows & 0x01);  // '+' (PB0)
  uint8_t minus_down = !(rows & 0x08); // '-' (PB3)

  if (plus_down && !plus_was_down && *speed < 15) {
    (*speed)++;
    U64_SPEED = *speed;
  } else if (minus_down && !minus_was_down && *speed > 0) {
    (*speed)--;
    U64_SPEED = *speed;
  }

  plus_was_down = plus_down;
  minus_was_down = minus_down;
}

// Speed index whose MHz (see u64_mhz_table) is the lowest one >=10 --
// the turbo speed flat/Gouraud shading require, and what a detected
// Ultimate 64 is bumped up to at startup (see main()). Index 7 ->
// 10MHz on the U64 table this program reads its MHz labels from (see
// u64_mhz_table's comment on why that stays true, if understated, on
// an Elite-II too: index 7 there is actually 12MHz, still comfortably
// over the threshold).
#define MIN_TURBO_SPEED_INDEX 7

// U64_SPEED's top index -- deliberately "the maximum index", not a
// hardcoded MHz target: $D031 takes a plain 4-bit index on either
// board, and index 15 is already whichever board's own real maximum
// (48MHz on a U64, 64MHz on an Elite-II per u64_mhz_table's comment)
// without the program needing to tell them apart, which it can't (see
// detect_u64_turbo()'s comment). MODE_GOURAUD's ALM raster IRQ chain
// (IMPLEMENTATION_PLAN.md's ALM step) needs this, not just
// MIN_TURBO_SPEED_INDEX: it re-arms a chained raster compare and
// writes VIC.bgcolor0 on every scanline the cube covers, going through
// the same Kernal-vectored IRQ entry/exit as the once-per-frame timer
// IRQ -- fine at 1x (only fires once/frame there), but that per-line
// overhead needs real headroom once it fires ~150-200 times/frame, and
// only maximum turbo reliably provides it.
#define MAX_TURBO_SPEED_INDEX 15

// Direct keyboard matrix scan for '1' (wireframe), '2' (flat shading)
// and '3' (Gouraud dithering, MODE_GOURAUD), same edge-triggered
// approach as poll_turbo_keys() and for the same reason (one physical
// tap must select exactly one mode, not one per frame the key stays
// held). '1'/'2' live in column PA7 (row PB0/PB3); '3' lives in a
// *different* column, PA1, row PB0 -- cross-checked against this
// machine's VICE positional keymap (/usr/share/vice/C64/gtk3_pos.vkm:
// "1 7 0 8" / "2 7 3 8") and the local checkout's symbolic keymap
// (data/C64/gtk3_sym.vkm: "1 7 0 0" / "2 7 3 0" / "3 1 0 0", the format
// being "key col row flags") and the CIA1 read_ciapb() logic in the
// local patched VICE checkout (src/c64/c64cia1.c), not just recalled
// from memory -- see the c64-ultimate-development skill's warning
// about a web summary once getting a row number wrong. Needs its own
// CIA1.pra column-select/read pair, same as poll_turbo_keys() using a
// different column from poll_mode_keys()'s original PA7 -- only one
// column can be selected at a time.
//
// Flat/Gouraud shading both need real turbo hardware (has_turbo) to
// mean anything -- without it there's no faster speed to switch to at
// all, so '2'/'3' are simply ignored, same as if they hadn't been
// pressed. With has_turbo, pressing '2' or '3' below
// MIN_TURBO_SPEED_INDEX actively raises *speed (and the live
// U64_SPEED register) up to it instead of just refusing the key --
// this demo is about comparing render costs at a given speed, not
// making the user manually hunt for the right speed first. '1' (back
// to wireframe) always works, at any speed, with or without turbo.
static void poll_mode_keys(uint8_t *mode, uint8_t has_turbo, uint8_t *speed) {
  static uint8_t one_was_down = 0;
  static uint8_t two_was_down = 0;
  static uint8_t three_was_down = 0;
  static uint8_t four_was_down = 0;

  CIA1.pra = 0x7f; // select column PA7 only
  uint8_t rows7 = CIA1.prb;
  CIA1.pra = 0xfd; // select column PA1 only ('3'/'4')
  uint8_t rows1 = CIA1.prb;
  CIA1.pra = 0xff; // deselect

  uint8_t one_down = !(rows7 & 0x01);   // '1' (PB0, column PA7)
  uint8_t two_down = !(rows7 & 0x08);   // '2' (PB3, column PA7)
  uint8_t three_down = !(rows1 & 0x01); // '3' (PB0, column PA1)
  // '4' shares column PA1 with '3' (data/C64/gtk3_sym.vkm: "4 1 3 0"),
  // so it's read from the same rows1 select above -- no extra CIA1
  // column-select cycle needed.
  uint8_t four_down = !(rows1 & 0x08); // '4' (PB3, column PA1)

  // Independent ifs, not if/else-if: with else-if, two of these edging
  // down in the very same polled frame (a real possibility, not just a
  // rolled keypress -- all live in the same 50Hz poll window) would let
  // an earlier one win that frame and leave a later one's *_was_down
  // set to 1 regardless, since the was_down update below is
  // unconditional -- that key would then never see a fresh down-edge
  // again until fully released and re-pressed on its own, its mode
  // silently stuck unreachable. Independent ifs still can't act on more
  // than one in one frame (only one mode can be active), but no key's
  // edge goes unconsumed: if several fire, the last one in source order
  // simply wins that frame.
  if (one_down && !one_was_down) {
    *mode = MODE_WIREFRAME;
  }
  if (two_down && !two_was_down && has_turbo) {
    if (*speed < MIN_TURBO_SPEED_INDEX) {
      *speed = MIN_TURBO_SPEED_INDEX;
      U64_SPEED = *speed;
    }
    *mode = MODE_FLAT;
  }
  if (three_down && !three_was_down && has_turbo) {
    // MAX_TURBO_SPEED_INDEX, not MIN_TURBO_SPEED_INDEX like '2' -- see
    // that #define's comment: MODE_GOURAUD's ALM raster IRQ chain
    // needs the extra headroom.
    if (*speed < MAX_TURBO_SPEED_INDEX) {
      *speed = MAX_TURBO_SPEED_INDEX;
      U64_SPEED = *speed;
    }
    *mode = MODE_GOURAUD;
  }
  if (four_down && !four_was_down && has_turbo) {
    // MODE_ALM_TEST -- permanent diagnostic mode, see
    // draw_alm_test_pattern()'s comment. Same speed requirement as
    // MODE_GOURAUD: it's the identical ALM raster-IRQ chain.
    if (*speed < MAX_TURBO_SPEED_INDEX) {
      *speed = MAX_TURBO_SPEED_INDEX;
      U64_SPEED = *speed;
    }
    *mode = MODE_ALM_TEST;
  }

  one_was_down = one_down;
  two_was_down = two_down;
  three_was_down = three_down;
  four_was_down = four_down;
}

// Clears both buffers while the VIC is still showing the normal text
// screen (neither buffer overlaps $0400, so none of this is visible
// yet). Deliberately does NOT touch the VIC bank or bitmap mode --
// see enable_bitmap_display()'s comment for why that has to wait.
static void init_buffers(void) {
  // Both buffers start out showing wireframe's screen-RAM colors.
  // main()'s render loop re-memsets a buffer's screen RAM only when
  // that buffer's mode actually changes (see buf_mode[]) -- this just
  // establishes the starting state so the first frame need not.
  memset((void *)BUF_A_BITMAP, 0x00, 8000);
  memset((void *)BUF_A_SCREEN, DEFAULT_SCREEN_COLOR, 1000);
  memset((void *)BUF_B_BITMAP, 0x00, 8000);
  memset((void *)BUF_B_SCREEN, DEFAULT_SCREEN_COLOR, 1000);
}

// Switches the VIC to bitmap mode, showing buffer A. Must only be
// called once buffer A already holds a complete first frame -- doing
// this before that (e.g. right after init_buffers()'s memsets, or
// worse, before them) would have the VIC display whatever raw RAM
// bytes happen to be there for as long as they remain unwritten, i.e.
// a brief flash of visible garbage.
static void enable_bitmap_display(void) {
  CIA2.pra = (CIA2.pra & 0xfc) | bank_bits[0];

  // Screen/color RAM at bank+$0000, bitmap at bank+$2000: high nibble
  // = screen offset in 1K steps (0), bit 3 = bitmap offset in 8K steps
  // (1). Bank-relative, so this one value serves both buffers.
  VIC.addr = 0x08;

  // Multicolor pixel-pair codes 00 and 11's colors -- see
  // mc_clear_mask's comment. Neither is bank-switched/double-buffered,
  // but that's fine: both are constants for the program's whole
  // lifetime (or, for color RAM, for as long as flat shading ever
  // runs at all -- outline_edge() is the only thing that ever emits
  // code 11, and always means the same color).
  VIC.bgcolor0 = SCREEN_BG_COLOR;
  memset((void *)COLOR_RAM, WIREFRAME_LINE_COLOR, 1000);

  VIC.ctrl1 |= 0x20; // BMM=1 (bitmap mode)
  VIC.ctrl2 |= 0x10; // MCM=1 (multicolor bitmap mode)
}

// Sets one pixel in the back buffer's bitmap to MC_FG. Each multicolor
// cell packs 4 pixels into one byte (2 bits each), so this is a masked
// read-modify-write: clear the target pixel's 2 bits via mc_clear_mask,
// then OR in MC_FG's code. A bare OR would corrupt the pixel whenever
// it wasn't already 00 (e.g. MC_FG=01 ORed onto an existing
// MC_FACE_B=10 pixel would silently produce MC_OUTLINE=11).
//
// No bounds check: every cube vertex is at distance CUBE_SIZE*sqrt(3)
// (~95px) from the screen center, and rotation preserves that
// distance, so projected coordinates can never leave the 320x200
// logical coordinate space -- checking per pixel would just be wasted
// cycles.
//
// x stays in the same 0-319 logical space the rest of this file (cube
// geometry, projection, cell addressing) always used -- only here,
// right before the actual bitmap write, does it get halved to a
// multicolor pixel column (0-159; see mc_clear_mask's comment). That
// keeps this the *one* place that needed to change for the
// hires->multicolor conversion, instead of touching CUBE_SIZE or
// rotate_and_project()'s centering.
static void plot_set(int16_t x, int16_t y) {
  uint8_t mc_x = (uint8_t)(x >> 1);
  uint8_t pos = mc_x & 3;
  uint16_t offset = row_offset[y >> 3] + (uint16_t)(mc_x >> 2) * 8 + (uint8_t)(y & 7);
  MC_WRITE(offset, pos, MC_FG);
}

// Draws one HUD glyph at a given character-cell position (not pixel
// position) into the back buffer. A cell's 8 rows are contiguous in
// the bitmap, so each of the glyph's 2 cells (see font_glyphs'
// comment) is a plain 8-byte overwrite; cell_col and cell_col+1 are
// adjacent 8-byte blocks in bitmap memory (both within the same
// row-of-8-scanlines), so this is just two back-to-back memcpy()s.
static void draw_char(uint8_t cell_col, uint8_t cell_row, uint8_t glyph_index) {
  uint16_t offset = row_offset[cell_row] + (uint16_t)cell_col * 8;
  memcpy((void *)&back_bitmap[offset], font_glyphs[glyph_index][0], 8);
  memcpy((void *)&back_bitmap[offset + 8], font_glyphs[glyph_index][1], 8);
}

// has_turbo distinguishes a real Ultimate 64/Elite-II (detect_u64_turbo()
// found a stateful $D031) from a plain C64 or an emulator with no U64
// turbo support -- see the comment above detect_u64_turbo(). Shown as
// a single glyph so it costs one HUD row, same as the FPS/MHz ones.
//
// Cell columns step by 2 (0, 2, 4), not 1: each glyph is 2 cells wide
// now (see font_glyphs' comment) -- passing consecutive columns would
// overlap adjacent glyphs.
static void draw_hud(uint8_t fps, uint8_t mhz, uint8_t has_turbo) {
  draw_char(0, 0, 10); // 'F'
  draw_char(2, 0, fps / 10);
  draw_char(4, 0, fps % 10);

  draw_char(0, 1, 11); // 'M'
  draw_char(2, 1, mhz / 10);
  draw_char(4, 1, mhz % 10);

  draw_char(0, 2, has_turbo ? 13 : 12); // 'U' (Ultimate) / 'C' (plain C64)
}

// Standard integer Bresenham line.
static void draw_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
  int16_t dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
  int16_t dy = (y1 > y0) ? (y0 - y1) : (y1 - y0); // negative abs(dy)
  int16_t sx = (x0 < x1) ? 1 : -1;
  int16_t sy = (y0 < y1) ? 1 : -1;
  int16_t err = dx + dy;

  for (;;) {
    plot_set(x0, y0);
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

// Orthographic backface cull for one face, using its already-projected
// 2D screen coordinates (proj_x/proj_y) -- no separate 3D normal
// needed. For a parallel (orthographic) projection, the Z-component of
// a face's 3D normal has the same sign as the 2D cross product of two
// of its edges *in the projection plane*; the only wrinkle is that
// proj_y is screen-space (grows downward: proj_y = 100 - y2, see
// rotate_and_project()), which negates that cross product relative to
// the math-convention (Y-up) coordinates the sign rule assumes. This
// formula bakes that negation in, so a positive result directly means
// "this face's winding (see cube_faces[]) puts its outward normal
// toward the viewer" -- verified by hand for two faces at the identity
// rotation (angle 0): the z=+CUBE_SIZE face (visible, should face the
// viewer) gives +4, the z=-CUBE_SIZE face (hidden behind it) gives -4.
static uint8_t face_visible(const uint8_t *idx) {
  int16_t ax = proj_x[idx[0]], ay = proj_y[idx[0]];
  int16_t bx = proj_x[idx[1]], by = proj_y[idx[1]];
  int16_t dx = proj_x[idx[3]], dy = proj_y[idx[3]];

  int32_t cross =
      (int32_t)(by - ay) * (dx - ax) - (int32_t)(bx - ax) * (dy - ay);
  return cross > 0;
}

// Fills one scanline segment solid in the back buffer's bitmap with
// pixel code `code` (MC_FG or MC_FACE_B -- see face_pixel_code[]).
// Only touches the bitmap: since both codes' colors are fixed for the
// whole buffer (see FLAT_SCREEN_COLOR), there's no per-cell screen-RAM
// bookkeeping left to do here at all -- a cell showing pixels from two
// different-colored faces just shows each at its own correct code,
// with no clash possible (see mc_clear_mask's comment for why this
// replaced an earlier per-cell-color-byte design that did clash).
//
// x0/x1 stay in the same logical 0-319 space as everywhere else in
// this file; only this loop converts to multicolor's halved
// pixel-column space right before writing, same as plot_set().
//
// Byte-batched, not a plain per-pixel MC_WRITE() loop: measured as
// this file's single largest cost (see docs/development-notes.md and
// IMPLEMENTATION_PLAN.md) -- a face several cells wide did 4 masked
// read-mask-or-store cycles per byte even though 3 of those pixels
// usually end up needing the exact same code as their neighbors. Any
// byte a span covers *entirely* gets one plain store of a
// precomputed 4-pixel byte (mc_fill_byte[]) instead; only the (at
// most two) partial bytes at the span's own left/right edges still
// need the masked per-pixel write, same as before.
static void fill_row(int16_t y, int16_t x0, int16_t x1, uint8_t code) {
  uint8_t mc_x0 = (uint8_t)(x0 >> 1);
  uint8_t mc_x1 = (uint8_t)(x1 >> 1);
  uint16_t row_off = row_offset[(uint8_t)(y >> 3)];
  uint8_t bit_row = (uint8_t)(y & 7);
  uint8_t fill_byte = mc_fill_byte[code];

  uint8_t byte0 = mc_x0 >> 2;
  uint8_t byte1 = mc_x1 >> 2;
  uint8_t pos0 = mc_x0 & 3;
  uint8_t pos1 = mc_x1 & 3;

  if (byte0 == byte1) {
    // Whole span fits in one byte -- still just the two edges, but
    // they're the same byte, so handle it as its own case rather than
    // let the general path below try to treat one byte as both a
    // "leading" and a "trailing" partial write.
    uint16_t off = row_off + (uint16_t)byte0 * 8 + bit_row;
    if (pos0 == 0 && pos1 == 3) {
      back_bitmap[off] = fill_byte;
    } else {
      for (uint8_t p = pos0; p <= pos1; p++) {
        MC_WRITE(off, p, code);
      }
    }
    return;
  }

  // Leading byte: a plain store if the span starts exactly on a byte
  // boundary (all 4 pixels are this span's), otherwise a masked write
  // per pixel from pos0 through the byte's last pixel.
  uint16_t off0 = row_off + (uint16_t)byte0 * 8 + bit_row;
  if (pos0 == 0) {
    back_bitmap[off0] = fill_byte;
  } else {
    for (uint8_t p = pos0; p <= 3; p++) {
      MC_WRITE(off0, p, code);
    }
  }

  // Every byte strictly between the two edges is entirely this span's.
  for (uint8_t b = byte0 + 1; b < byte1; b++) {
    back_bitmap[row_off + (uint16_t)b * 8 + bit_row] = fill_byte;
  }

  // Trailing byte: same idea as the leading one, mirrored.
  uint16_t off1 = row_off + (uint16_t)byte1 * 8 + bit_row;
  if (pos1 == 3) {
    back_bitmap[off1] = fill_byte;
  } else {
    for (uint8_t p = 0; p <= pos1; p++) {
      MC_WRITE(off1, p, code);
    }
  }
}

// Draws a genuine, pixel-precise outline along one face edge: each
// edge pixel is coded MC_OUTLINE (color RAM, fixed to
// WIREFRAME_LINE_COLOR once in enable_bitmap_display() -- see
// mc_clear_mask's comment) in the bitmap, so it draws *over* whichever
// fill color (MC_FG or MC_FACE_B) shares that cell without touching
// those pixels, instead of recoloring the whole cell the way an
// earlier (hires-only, pre-multicolor) version had to -- back then, a
// cell only had one assignable color total, so "outlining" a fill
// meant sacrificing the entire cell to solid black rather than drawing
// a thin line through it.
//
// Only the bitmap needs writing, every step, same Bresenham walk as
// draw_line()/plot_set(): MC_OUTLINE's color is a fixed constant (see
// mc_clear_mask's comment), so unlike an earlier version, there's no
// per-cell screen-RAM bookkeeping to do here either.
//
// Writes via mc_outline_or_mask[] (a plain OR), not the general
// MC_WRITE macro -- see that table's comment for why an AND/mask step
// isn't needed when the code being written is always MC_OUTLINE.
// Measured: outline_edge() is ~34% of one full frame's dd00-to-dd00
// cost at this point (see docs/development-notes.md), the largest
// remaining single-function share after fill_row()'s byte-batching.
static void outline_edge(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
  int16_t dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
  int16_t dy = (y1 > y0) ? (y0 - y1) : (y1 - y0); // negative abs(dy)
  int16_t sx = (x0 < x1) ? 1 : -1;
  int16_t sy = (y0 < y1) ? 1 : -1;
  int16_t err = dx + dy;

  for (;;) {
    uint8_t mc_x = (uint8_t)(x0 >> 1);
    uint8_t pos = mc_x & 3;
    uint16_t off = row_offset[y0 >> 3] + (uint16_t)(mc_x >> 2) * 8 + (uint8_t)(y0 & 7);
    back_bitmap[off] |= mc_outline_or_mask[pos];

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

// Rotates one 3D vector around Y, then around X, by the angles whose
// sin/cos the caller already looked up. Shared by rotate_and_project()
// (cube vertices) and light_faces() (face normals) so both rotate by
// exactly the same math -- a second hand-copied version could too
// easily drift out of sync with this one after an edit to either.
//
// sin/cos are scaled by ~127, so every product needs rescaling back
// down afterwards -- done with a >>7 (divide by 128) instead of an
// exact /127: a 6502 has no hardware division, so a shift is far
// cheaper than a division routine, and the resulting ~0.8% scale
// error is invisible on a wireframe cube (or a lit one).
static void rotate_vec(int16_t x, int16_t y, int16_t z, int16_t sx,
                        int16_t cx, int16_t sy, int16_t cy, int16_t *out_x,
                        int16_t *out_y, int16_t *out_z) {
  int16_t x1 = (int16_t)(x * cy - z * sy) >> 7;
  int16_t z1 = (int16_t)(x * sy + z * cy) >> 7;
  int16_t y2 = (int16_t)(y * cx - z1 * sx) >> 7;
  *out_x = x1;
  *out_y = y2;
  *out_z = z1;
}

// Rotates the cube by (angle_y, angle_x) and projects it orthographically
// (no perspective divide -- cheap on a 6502, and still reads as a
// convincingly rotating cube) onto the 320x200 bitmap, centered.
static void rotate_and_project(uint8_t angle_x, uint8_t angle_y) {
  int16_t sx = SIN(angle_x), cx = COS(angle_x);
  int16_t sy = SIN(angle_y), cy = COS(angle_y);

  for (uint8_t i = 0; i < 8; i++) {
    int16_t x1, y2, z1;
    rotate_vec(cube_verts[i][0], cube_verts[i][1], cube_verts[i][2], sx, cx,
               sy, cy, &x1, &y2, &z1);
    proj_x[i] = 160 + x1;
    proj_y[i] = 100 - y2; // screen Y grows downward
  }
}

// Fills in face_pixel_code[] for this frame. Picks MC_FG (lit,
// FLAT_FACE_COLOR_A) over MC_FACE_B (unlit, FLAT_FACE_COLOR_B) by the
// sign of a face's rotated normal dotted with the fixed light_dir[]
// -- see light_dir[]'s comment for why that sign alone, with no
// magnitude/normalization, is enough here.
//
// Only 3 calls to rotate_vec(), not 6: every cube face's un-rotated
// normal is exactly one of the object-space axes +X/-X/+Y/-Y/+Z/-Z
// (see cube_faces[]'s comment), so rotating the 3 positive axes once
// each ("right"/"up"/"forward") already gives every face's rotated
// normal -- a negative-axis face's is just the negated vector, and
// since dot(-n, light) == -dot(n, light), its dot product is just the
// sign-flipped version of the positive axis's, needing no separate
// rotation or multiplication at all. Halves the *source-level* call
// count (6 rotate_vec() calls -> 3, 6 dot products -> 3) -- but
// measured against the previous per-face version, the effect on
// actual frame cost was within measurement noise, not the expected
// ~2x: -Os had already constant-folded most of the old loop's
// zero-component multiplies away, and light_faces() is a small enough
// slice of total flat-mode cost (draw_faces_flat() dominates, see
// IMPLEMENTATION_PLAN.md) that the remaining real saving rarely
// crosses a raster-frame rounding boundary. See
// docs/development-notes.md ("A 'correct' algorithmic optimization
// that measured as a wash") for the full measurement -- kept anyway
// for being simpler and doing less real work, not for a speed claim
// this comment can't back up.
static void light_faces(uint8_t angle_x, uint8_t angle_y) {
  int16_t sx = SIN(angle_x), cx = COS(angle_x);
  int16_t sy = SIN(angle_y), cy = COS(angle_y);

  int16_t rx, ry, rz; // rotated +X axis ("right")
  int16_t ux, uy, uz; // rotated +Y axis ("up")
  int16_t fx, fy, fz; // rotated +Z axis ("forward")
  rotate_vec(NORMAL_SCALE, 0, 0, sx, cx, sy, cy, &rx, &ry, &rz);
  rotate_vec(0, NORMAL_SCALE, 0, sx, cx, sy, cy, &ux, &uy, &uz);
  rotate_vec(0, 0, NORMAL_SCALE, sx, cx, sy, cy, &fx, &fy, &fz);

  int32_t dot_right =
      (int32_t)rx * light_dir[0] + (int32_t)ry * light_dir[1] + (int32_t)rz * light_dir[2];
  int32_t dot_up =
      (int32_t)ux * light_dir[0] + (int32_t)uy * light_dir[1] + (int32_t)uz * light_dir[2];
  int32_t dot_fwd =
      (int32_t)fx * light_dir[0] + (int32_t)fy * light_dir[1] + (int32_t)fz * light_dir[2];

  // cube_faces[] order: 0/1 = z-/z+, 2/3 = y-/y+, 4/5 = x-/x+ (see its
  // comment) -- each pair's dot products are the same value, sign
  // flipped, per the comment above.
  face_pixel_code[0] = (dot_fwd < 0) ? MC_FG : MC_FACE_B;
  face_pixel_code[1] = (dot_fwd > 0) ? MC_FG : MC_FACE_B;
  face_pixel_code[2] = (dot_up < 0) ? MC_FG : MC_FACE_B;
  face_pixel_code[3] = (dot_up > 0) ? MC_FG : MC_FACE_B;
  face_pixel_code[4] = (dot_right < 0) ? MC_FG : MC_FACE_B;
  face_pixel_code[5] = (dot_right > 0) ? MC_FG : MC_FACE_B;
}

// Fills in vertex_dot[] for this frame -- Stage 2 (IMPLEMENTATION_PLAN.md)'s
// per-vertex analogue of light_faces(). Unlike face normals, a cube's
// vertex normal isn't a separately tabulated thing: at any corner, the
// average of that corner's 3 adjacent face normals (each a unit axis
// vector, see cube_faces[]'s comment) points in exactly the same
// direction as the vector from the cube's center to that corner --
// true specifically because a cube's corners are equidistant from
// center along all 3 axes, not a general-polyhedron trick. So
// cube_verts[i] itself, rotated the same way rotate_and_project()
// rotates it, already *is* (a scalar multiple of) vertex i's normal --
// no separate vertex-normal table needed.
static void light_gouraud_vertices(uint8_t angle_x, uint8_t angle_y) {
  int16_t sx = SIN(angle_x), cx = COS(angle_x);
  int16_t sy = SIN(angle_y), cy = COS(angle_y);

  for (uint8_t i = 0; i < 8; i++) {
    int16_t rx, ry, rz;
    rotate_vec(cube_verts[i][0], cube_verts[i][1], cube_verts[i][2], sx, cx,
               sy, cy, &rx, &ry, &rz);
    // rx/ry/rz are bounded by cube_verts[]'s own magnitude
    // (CUBE_SIZE*sqrt(3), ~95 -- rotation preserves length), so this
    // dot product against light_dir[] stays well within int16_t after
    // the cast; no rescaling needed the way NORMAL_SCALE's comment
    // discusses for light_faces()'s axis vectors.
    int32_t dot = (int32_t)rx * light_dir[0] + (int32_t)ry * light_dir[1] +
                  (int32_t)rz * light_dir[2];
    vertex_dot[i] = (int16_t)dot;
  }
}

// 2x2 ordered-dither bias, Bayer-ordered (0,2,3,1 quadrants -> evenly
// spaced bias steps), added to an interpolated vertex_dot[] value
// before thresholding in gouraud_dither_code(). Turns each hard cutoff
// into a dithered transition band instead of one flat boundary -- the
// "fake extra shades via dithering" approach IMPLEMENTATION_PLAN.md's
// Stage 2 describes.
//
// Bug history: this was 3000 initially (back when there was only one
// threshold, at zero, between two codes), which looked like a bright
// diagonal "streak" artifact cutting across faces -- not an
// interpolation bug (a from-scratch Python model of this exact
// fixed-point pipeline found zero non-monotonic rows across 21760
// face-renders spanning the full rotation space, and the raw
// unthresholded gradient is perfectly smooth), but a tuning problem: a
// single face's on-screen vertex_dot[] range varies widely by
// orientation (a few thousand up to ~14500+, see vertex_dot[]'s
// comment for the per-vertex range), and at amplitude 3000 the
// transition band could cover 40%+ of a wide-range face -- a big,
// visually busy checkerboard swath instead of a thin seam. 800 keeps
// the band a small fraction of even a narrow-range face while staying
// visible (confirmed against the same Python model: the transition
// band shrinks from dozens of columns wide down to a handful).
//
// Lowered again, 800 -> 550, after ALM's imaginary-register bug was
// fixed and the transition zones became visually judgeable for the
// first time (see IMPLEMENTATION_PLAN.md's Stage 2 note): with ALM
// actually blending the middle zone, the dithered bands on either side
// of it read as legitimate Bayer dithering between shade steps, not an
// error -- but wider than needed for a less texture-heavy look,
// particularly on the boundary next to GOURAUD_SHADE_HI.
#define GOURAUD_DITHER_AMPLITUDE 550

// GOURAUD_INTENSITY_SHIFT/GOURAUD_FRAC_BITS: narrows fill_row_gouraud()'s
// per-pixel DDA from 32-bit to 16-bit fixed point -- disassembly of the
// 32-bit version showed a 4-byte add plus two multi-byte signed
// compares per pixel (see docs/development-notes.md's cycle-counter
// section), expensive on a register-starved 6502. Shifting the
// vertex_dot[]-scale intensity right by GOURAUD_INTENSITY_SHIFT before
// the DDA makes that possible; both bounds below are provably safe
// from vertex_dot[]'s own established ~+-10279 range (see that
// array's comment), not just empirically hoped: worst-case shifted
// magnitude 10320>>7 ~= 80, so a GOURAUD_FRAC_BITS=7 fixed-point
// endpoint (80<<7=10240) and even a worst-case span=1 per-pixel step
// (numerator (2*80)<<7=20480) both fit int16_t (max 32767) with
// margin, with no assumption needed about span/delta correlation.
// Trade-off: discards up to +-64 raw-scale units
// (2^GOURAUD_INTENSITY_SHIFT / 2) before any threshold comparison --
// about +-1.9% of GOURAUD_THRESHOLD, small next to the existing
// +-GOURAUD_DITHER_AMPLITUDE dithered transition band.
#define GOURAUD_INTENSITY_SHIFT 7
#define GOURAUD_FRAC_BITS 7
// What gouraud_bayer2x2[]/gouraud_dither_code() actually compare
// against -- GOURAUD_DITHER_AMPLITUDE/GOURAUD_THRESHOLD above keep
// their own tuning-history comments in the original, unshifted scale.
#define GOURAUD_DITHER_AMPLITUDE_S \
  (GOURAUD_DITHER_AMPLITUDE >> GOURAUD_INTENSITY_SHIFT)
static const int16_t gouraud_bayer2x2[2][2] = {
    {-GOURAUD_DITHER_AMPLITUDE_S, GOURAUD_DITHER_AMPLITUDE_S / 3},
    {GOURAUD_DITHER_AMPLITUDE_S, -GOURAUD_DITHER_AMPLITUDE_S / 3},
};

// Two quantization boundaries split vertex_dot[]'s ~+-10279 range (see
// that array's comment) into three zones, roughly thirds so no single
// zone dominates: MC_FACE_B (GOURAUD_SHADE_LO) below -GOURAUD_THRESHOLD,
// MC_OUTLINE (GOURAUD_SHADE_HI) above +GOURAUD_THRESHOLD, MC_BG (the
// ALM pair, see this file's MODE_GOURAUD palette comment near MC_BG)
// in between. Both boundaries reuse the same per-pixel dither bias --
// they're independent thresholds on one continuous value, not two
// unrelated comparisons that could disagree over a pixel's color.
#define GOURAUD_THRESHOLD 3400
#define GOURAUD_THRESHOLD_S (GOURAUD_THRESHOLD >> GOURAUD_INTENSITY_SHIFT)

// biased is intensity_s (already shifted by GOURAUD_INTENSITY_SHIFT,
// see that constant's comment) plus a gouraud_bayer2x2[] dither bias.
// Only called from init_gouraud_lut() below, once per table entry at
// startup -- gouraud_step()'s actual per-pixel hot path looks this
// result up instead of recomputing it, see gouraud_code_lut's comment.
static uint8_t gouraud_threshold_code(int16_t biased) {
  if (biased < -GOURAUD_THRESHOLD_S) {
    return MC_FACE_B;
  }
  if (biased > GOURAUD_THRESHOLD_S) {
    return MC_OUTLINE;
  }
  return MC_BG;
}

// gouraud_code_lut[]: gouraud_threshold_code(), precomputed once at
// startup (init_gouraud_lut(), called from main() alongside
// copy_font()/install_irq()/init_buffers()) instead of every pixel --
// the two signed multi-byte compares it did disassembled expensively
// (see docs/development-notes.md's cycle-counter section), and after
// GOURAUD_INTENSITY_SHIFT's narrowing the input domain is small enough
// to just tabulate outright.
//
// Indexed by (intensity_s + bias) + GOURAUD_LUT_RANGE, the same
// "biased" value gouraud_threshold_code() thresholds -- one shared
// table for all 4 Bayer phases, not one table per phase, since the
// bias is folded into the index instead of selecting a different
// table (bias is already just one small array lookup, cheap; the
// compares were the expensive part). GOURAUD_LUT_RANGE must cover
// every value (intensity_s + bias) can actually take:
// GOURAUD_INTENSITY_S_MAX (see GOURAUD_INTENSITY_SHIFT's comment;
// 81, not 80, since a negative intensity_s's arithmetic right shift
// rounds toward -infinity) plus GOURAUD_DITHER_AMPLITUDE_S's own
// magnitude (4) -- 85, so 96 leaves working margin. Table is
// 2*96+1 = 193 bytes; this file's RAM budget is checked by the
// linker at link time (see src/link.ld's comment), not assumed safe.
#define GOURAUD_INTENSITY_S_MAX 81
#define GOURAUD_LUT_RANGE 96
#define GOURAUD_LUT_SIZE (2 * GOURAUD_LUT_RANGE + 1)
static uint8_t gouraud_code_lut[GOURAUD_LUT_SIZE];

static void init_gouraud_lut(void) {
  for (int16_t biased = -GOURAUD_LUT_RANGE; biased <= GOURAUD_LUT_RANGE;
       biased++) {
    gouraud_code_lut[biased + GOURAUD_LUT_RANGE] =
        gouraud_threshold_code(biased);
  }
}

// gouraud_step()/gouraud_pack_byte(): fill_row_gouraud()'s per-pixel
// helpers -- see that function's comment for the overall approach.
// *intensity_fp is GOURAUD_FRAC_BITS-fractional-bit fixed point in the
// GOURAUD_INTENSITY_SHIFT-narrowed domain (see that constant's
// comment) -- a 16-bit DDA, not the original 32-bit one. Advanced by
// step_fp each call; mc_x/yy identify the pixel for
// gouraud_bayer2x2[]'s per-pixel Bayer bias, same as before.
static uint8_t gouraud_step(int16_t *intensity_fp, int16_t step_fp,
                             uint8_t mc_x, uint8_t yy) {
  int16_t intensity_s = (int16_t)(*intensity_fp >> GOURAUD_FRAC_BITS);
  int16_t bias = gouraud_bayer2x2[yy & 1][mc_x & 1];
  uint8_t code =
      gouraud_code_lut[(uint8_t)(intensity_s + bias + GOURAUD_LUT_RANGE)];
  *intensity_fp += step_fp;
  return code;
}

// Packs 4 consecutive pixels' codes (mc_x, mc_x+1, mc_x+2, mc_x+3 --
// always a byte-aligned group, i.e. mc_x is a multiple of 4, matching
// mc_shift[]'s MSB-first packing) into one bitmap byte, advancing the
// DDA through all 4.
static uint8_t gouraud_pack_byte(int16_t *intensity_fp, int16_t step_fp,
                                  uint8_t mc_x, uint8_t yy) {
  uint8_t c0 = gouraud_step(intensity_fp, step_fp, mc_x, yy);
  uint8_t c1 = gouraud_step(intensity_fp, step_fp, mc_x + 1, yy);
  uint8_t c2 = gouraud_step(intensity_fp, step_fp, mc_x + 2, yy);
  uint8_t c3 = gouraud_step(intensity_fp, step_fp, mc_x + 3, yy);
  return (uint8_t)((c0 << 6) | (c1 << 4) | (c2 << 2) | c3);
}

// Dithered fill for MODE_GOURAUD -- reworked from an earlier version
// that did a fresh integer division *and* a masked MC_WRITE() for
// every single pixel (~100 divisions, ~100 read-mask-or-store cycles
// for a typical span), on the reasoning that Stage 2 exists to make a
// per-pixel shading cost visible, so a naive per-pixel implementation
// was the honest thing to measure. On review, that conflated "this
// mode is inherently more expensive than flat fill" (true, and still
// the point) with "implemented as expensively as possible" (not a
// meaningful data point -- the interesting number for a C64U renderer
// is what a *competent* Gouraud implementation costs, not a
// deliberately naive one). Reworked into the two techniques
// fill_row()/fill_face() already use elsewhere in this file, just
// combined for the first time here:
//   - Fixed-point DDA (see intensity_fp below) instead of a division
//     per pixel: one division to find the per-pixel step, then pure
//     addition per pixel -- gouraud_step()'s job.
//   - Byte-batching (gouraud_pack_byte()) for any bitmap byte a span
//     covers entirely: pack all 4 pixels' codes and do one plain
//     store, the same "skip the masked read-modify-write when nothing
//     needs preserving" idea fill_row()'s mc_fill_byte[] does for flat
//     fill -- it just weighs against the previous byte's fixed
//     single code there, and against gouraud_dither_code()'s
//     potentially-different code per pixel here (mc_x0/pos0/byte0/
//     etc. below are otherwise identical to fill_row()'s). Only the
//     (at most two) partial bytes at a span's own left/right edges
//     still need the masked per-pixel MC_WRITE().
// This is still algorithmically the same per-pixel Gouraud dithering
// -- same gouraud_dither_code() call, same result -- just without
// paying for it twice per pixel.
//
// Follow-up (profiling, see docs/development-notes.md's cycle-counter
// section): disassembly of the above showed the per-pixel DDA itself
// -- a 32-bit add plus gouraud_dither_code()'s multi-byte signed
// compares, four times per packed byte -- as the dominant cost. Now a
// GOURAUD_FRAC_BITS-fractional-bit *16-bit* fixed point (intensity_fp
// below), in the GOURAUD_INTENSITY_SHIFT-narrowed domain -- see that
// constant's comment for the provably-safe bound and the small
// precision trade-off it accepts.
//
// i0/i1 are the interpolated vertex_dot[] value at x0/x1 respectively
// (see edge_scan_i()).
static void fill_row_gouraud(int16_t y, int16_t x0, int16_t x1, int16_t i0,
                              int16_t i1) {
  uint8_t mc_x0 = (uint8_t)(x0 >> 1);
  uint8_t mc_x1 = (uint8_t)(x1 >> 1);
  uint16_t row_off = row_offset[(uint8_t)(y >> 3)];
  uint8_t bit_row = (uint8_t)(y & 7);
  uint8_t yy = (uint8_t)y;
  int16_t span = mc_x1 - mc_x0;

  // Narrow i0/i1 into the GOURAUD_INTENSITY_SHIFT domain (see that
  // constant's comment for why this is safe) before the DDA, so it can
  // run in 16-bit fixed point instead of 32-bit.
  int16_t i0_s = (int16_t)(i0 >> GOURAUD_INTENSITY_SHIFT);
  int16_t i1_s = (int16_t)(i1 >> GOURAUD_INTENSITY_SHIFT);

  // GOURAUD_FRAC_BITS-fractional-bit fixed point: intensity_fp shifted
  // right by GOURAUD_FRAC_BITS is the current pixel's (shifted)
  // intensity; step_fp is added once per pixel (gouraud_step()) to
  // move to the next. One division here, total, for the whole row --
  // its numerator is computed in int32_t (cheap, once per row, unlike
  // the per-pixel add below) then narrowed; GOURAUD_INTENSITY_SHIFT's
  // comment proves that narrowing can't overflow.
  int16_t intensity_fp = (int16_t)(i0_s << GOURAUD_FRAC_BITS);
  int16_t step_fp =
      (span == 0) ? 0
                  : (int16_t)((((int32_t)(i1_s - i0_s)) << GOURAUD_FRAC_BITS) /
                               span);

  uint8_t byte0 = mc_x0 >> 2;
  uint8_t byte1 = mc_x1 >> 2;
  uint8_t pos0 = mc_x0 & 3;
  uint8_t pos1 = mc_x1 & 3;

  if (byte0 == byte1) {
    uint16_t off = row_off + (uint16_t)byte0 * 8 + bit_row;
    if (pos0 == 0 && pos1 == 3) {
      back_bitmap[off] = gouraud_pack_byte(&intensity_fp, step_fp, mc_x0, yy);
    } else {
      for (uint8_t p = pos0; p <= pos1; p++) {
        uint8_t code =
            gouraud_step(&intensity_fp, step_fp, (uint8_t)(byte0 * 4 + p), yy);
        MC_WRITE(off, p, code);
      }
    }
    return;
  }

  uint16_t off0 = row_off + (uint16_t)byte0 * 8 + bit_row;
  if (pos0 == 0) {
    back_bitmap[off0] = gouraud_pack_byte(&intensity_fp, step_fp, mc_x0, yy);
  } else {
    for (uint8_t p = pos0; p <= 3; p++) {
      uint8_t code =
          gouraud_step(&intensity_fp, step_fp, (uint8_t)(byte0 * 4 + p), yy);
      MC_WRITE(off0, p, code);
    }
  }

  for (uint8_t b = byte0 + 1; b < byte1; b++) {
    uint16_t off = row_off + (uint16_t)b * 8 + bit_row;
    back_bitmap[off] =
        gouraud_pack_byte(&intensity_fp, step_fp, (uint8_t)(b * 4), yy);
  }

  uint16_t off1 = row_off + (uint16_t)byte1 * 8 + bit_row;
  if (pos1 == 3) {
    back_bitmap[off1] =
        gouraud_pack_byte(&intensity_fp, step_fp, (uint8_t)(byte1 * 4), yy);
  } else {
    for (uint8_t p = 0; p <= pos1; p++) {
      uint8_t code =
          gouraud_step(&intensity_fp, step_fp, (uint8_t)(byte1 * 4 + p), yy);
      MC_WRITE(off1, p, code);
    }
  }
}

// Shared DDA walk behind edge_scan()/edge_scan_i() -- records this
// edge's x position at every scanline it crosses into SCAN_XMIN[]/
// SCAN_XMAX[] (fill_face_core() takes the min/max across all 4 edges
// of a face per row). Walks y monotonically by 1 and accumulates x via
// error terms, the same integer-DDA idea as draw_line()'s Bresenham
// but specialized for "exactly one x per y step, y always increasing"
// -- what a scanline polygon edge table needs, regardless of how steep
// or shallow the edge is.
//
// track_intensity selects edge_scan_i()'s behavior (MODE_GOURAUD): i0
// (at (x0,y0))/i1 (at (x1,y1)) are interpolated alongside x and
// recorded into SCAN_IMIN[]/SCAN_IMAX[] in lockstep with whichever of
// SCAN_XMIN[]/SCAN_XMAX[] this edge's x actually updates at each row,
// preserving the pairing between a row's leftmost/rightmost x and its
// intensity there, the same way fill_face_core() needs it for
// fill_row_gouraud()'s per-pixel interpolation. Unlike x's
// Bresenham-style DDA (bounded step count: x's total span is at most
// the screen width), i's total span can be many thousands of units
// (see vertex_dot[]'s comment) over as few as 1 row of dy, so
// accumulating it the same incremental way could spin thousands of
// loop iterations for one row -- a plain division per row avoids that
// (one division per scanline this edge crosses, not per pixel, nowhere
// near fill_row_gouraud()'s per-pixel cost), guarded by
// track_intensity so edge_scan() (MODE_FLAT, i0/i1 meaningless) skips
// it -- ternary short-circuits, so the unused branch's division never
// runs.
//
// Inclusive of both y0 and y1: a face's absolute bottommost vertex is
// always the excluded y1 endpoint of *both* its incident edges under a
// half-open [y0, y1) convention, so SCAN_XMIN[]/SCAN_XMAX[] for that
// exact row would never get written at all and fill_face_core()'s
// min<=max guard would skip it -- a real background-colored notch
// along a face's bottom edge, only not visible currently because
// outline_edge() happens to redraw every edge pixel afterward
// regardless. Recording a shared vertex's row from both of its
// incident edges (which inclusive y1 does, since the next edge's y0
// covers the same row again) is harmless, not a double-count: both
// edges report the same x there, and SCAN_XMIN/SCAN_XMAX take a
// min/max, so the redundant second write changes nothing.
static void edge_scan_core(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                            int16_t i0, int16_t i1, uint8_t track_intensity) {
  if (y0 == y1) {
    return; // horizontal edge: no scanline crossings to record
  }
  if (y0 > y1) {
    int16_t t = x0;
    x0 = x1;
    x1 = t;
    t = y0;
    y0 = y1;
    y1 = t;
    t = i0;
    i0 = i1;
    i1 = t;
  }

  int16_t dy = y1 - y0;
  int16_t dx = x1 - x0;
  int8_t step = (dx >= 0) ? 1 : -1;
  int16_t adx = (dx >= 0) ? dx : -dx;
  int16_t x = x0;
  int16_t err = dy >> 1; // symmetric rounding, same idea as draw_line()
  int32_t di = (int32_t)i1 - i0;

  for (int16_t y = y0; y <= y1; y++) {
    int16_t i = track_intensity ? (int16_t)(i0 + di * (y - y0) / dy) : 0;
    if (x < SCAN_XMIN[y]) {
      SCAN_XMIN[y] = x;
      if (track_intensity) {
        SCAN_IMIN[y] = i;
      }
    }
    if (x > SCAN_XMAX[y]) {
      SCAN_XMAX[y] = x;
      if (track_intensity) {
        SCAN_IMAX[y] = i;
      }
    }
    err -= adx;
    while (err < 0) {
      x += step;
      err += dy;
    }
  }
}

static void edge_scan(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
  edge_scan_core(x0, y0, x1, y1, 0, 0, 0);
}

static void edge_scan_i(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                         int16_t i0, int16_t i1) {
  edge_scan_core(x0, y0, x1, y1, i0, i1, 1);
}

// Shared scan-conversion behind fill_face()/fill_face_gouraud():
// finds the face's ymin/ymax, resets SCAN_XMIN[]/SCAN_XMAX[] across
// that range, walks all 4 edges via edge_scan()/edge_scan_i(), then
// fills each row via fill_row()/fill_row_gouraud() -- gouraud selects
// the per-pixel dithered MODE_GOURAUD path (SCAN_IMIN[]/SCAN_IMAX[],
// vertex_dot[]-driven) over the flat MODE_FLAT path (a single fixed
// `code`, ignored when gouraud is set).
static void fill_face_core(const uint8_t *idx, uint8_t gouraud,
                            uint8_t code) {
  int16_t ymin = proj_y[idx[0]];
  int16_t ymax = ymin;
  for (uint8_t j = 1; j < 4; j++) {
    int16_t y = proj_y[idx[j]];
    if (y < ymin) {
      ymin = y;
    }
    if (y > ymax) {
      ymax = y;
    }
  }

  for (int16_t y = ymin; y <= ymax; y++) {
    SCAN_XMIN[y] = 32767;
    SCAN_XMAX[y] = -32768;
  }

  for (uint8_t j = 0; j < 4; j++) {
    uint8_t a = idx[j];
    uint8_t b = idx[(j + 1) & 3];
    if (gouraud) {
      edge_scan_i(proj_x[a], proj_y[a], proj_x[b], proj_y[b], vertex_dot[a],
                  vertex_dot[b]);
    } else {
      edge_scan(proj_x[a], proj_y[a], proj_x[b], proj_y[b]);
    }
  }

  for (int16_t y = ymin; y <= ymax; y++) {
    if (SCAN_XMIN[y] <= SCAN_XMAX[y]) {
      if (gouraud) {
        fill_row_gouraud(y, SCAN_XMIN[y], SCAN_XMAX[y], SCAN_IMIN[y],
                          SCAN_IMAX[y]);
      } else {
        fill_row(y, SCAN_XMIN[y], SCAN_XMAX[y], code);
      }
    }
  }
}

// Scan-converts and fills one convex quad face, solid, in pixel code
// `code` (see face_pixel_code[]/fill_row()).
static void fill_face(const uint8_t *idx, uint8_t code) {
  fill_face_core(idx, 0, code);
}

// Scan-converts and dither-fills one convex quad face for MODE_GOURAUD
// (see fill_row_gouraud()).
static void fill_face_gouraud(const uint8_t *idx) {
  fill_face_core(idx, 1, 0);
}

// Shared frame logic behind draw_faces_flat()/draw_faces_gouraud():
// cull, fill each front-facing face (fill_face()+face_pixel_code[] for
// flat, fill_face_gouraud() for gouraud), then outline all of them --
// flat only: MODE_GOURAUD has no spare pixel code left for an outline
// (color RAM/code 11 is GOURAUD_SHADE_HI there, see this file's
// MODE_GOURAUD palette comment near MC_BG), so it draws none. For a
// convex shape under orthographic projection with correct culling, the
// visible faces (up to 3 of the cube's 6) tile the silhouette without
// overlapping each other's interior -- no depth/painter's-algorithm
// sort needed. The outline pass (flat mode) runs only after every fill
// above is done (not interleaved per-face), so a later face's fill can
// never paint back over an earlier face's already-stamped outline.
static void draw_faces_core(uint8_t gouraud) {
  uint8_t visible[6];

  for (uint8_t f = 0; f < 6; f++) {
    visible[f] = face_visible(cube_faces[f]);
    if (visible[f]) {
      if (gouraud) {
        fill_face_gouraud(cube_faces[f]);
      } else {
        fill_face(cube_faces[f], face_pixel_code[f]);
      }
    }
  }

  if (gouraud) {
    return;
  }

  for (uint8_t f = 0; f < 6; f++) {
    if (visible[f]) {
      const uint8_t *idx = cube_faces[f];
      for (uint8_t j = 0; j < 4; j++) {
        uint8_t a = idx[j];
        uint8_t b = idx[(j + 1) & 3];
        outline_edge(proj_x[a], proj_y[a], proj_x[b], proj_y[b]);
      }
    }
  }
}

static void draw_faces_flat(void) {
  draw_faces_core(0);
}

static void draw_faces_gouraud(void) {
  draw_faces_core(1);
}

// MODE_ALM_TEST's y-range for the ALM chain -- clear of the HUD glyphs
// (top-left corner, cell rows 0-2, i.e. y 0-23, see font_glyphs'
// comment) with margin.
#define ALM_TEST_YMIN 30
#define ALM_TEST_YMAX 169

// Diagnostic pattern (Stage 2 ALM tuning, IMPLEMENTATION_PLAN.md) --
// added after the first real ALM render looked like visible
// horizontal A/B stripes rather than a blended intermediate tone, to
// separate two possible causes (the GOURAUD_ALM_COLOR_A/B pair itself
// being too far apart in luminance, vs. digital/HDMI output simply
// not doing the PAL chroma-delay-line blending the effect depends on)
// from "something's wrong with fill_row_gouraud()'s actual shading" --
// a controlled side-by-side comparison isolates the ALM mechanism from
// the rest of the renderer entirely.
//
// Three vertical bands, roughly a third of the 320-wide logical screen
// each: left is GOURAUD_ALM_COLOR_A held *solid* (code 01, a normal
// fixed screen-RAM color, immune to $D021), middle is code 00 -- the
// exact same pixel code MODE_GOURAUD's own middle shading zone uses,
// so its color comes from irq_handler()'s ALM chain exactly as it
// would in a real frame, unmodified -- right is GOURAUD_ALM_COLOR_B
// held solid (code 10). The visual question this answers: does the
// middle band read as a smooth, blended step between the left and
// right bands, or as two visibly separate colors striped together? To
// try a different pair, edit GOURAUD_ALM_COLOR_A/B above and rebuild
// -- this always reflects whatever they're currently set to (the same
// pair MODE_GOURAUD itself uses), not a separate test-only pair, so
// tuning here directly tunes the real thing.
//
// fill_row() (not a new pixel loop) does the actual writing -- it
// already does exactly "solid code across an x-span, one row" and is
// long since proven correct; no reason to duplicate or risk that logic
// for a temporary diagnostic.
static void draw_alm_test_pattern(void) {
  for (int16_t y = ALM_TEST_YMIN; y <= ALM_TEST_YMAX; y++) {
    fill_row(y, 0, 105, MC_FG);     // solid GOURAUD_ALM_COLOR_A
    fill_row(y, 106, 213, MC_BG);   // ALM-alternating (irq_handler())
    fill_row(y, 214, 319, MC_FACE_B); // solid GOURAUD_ALM_COLOR_B
  }
}

int main(void) {
  uint8_t speed = 0;
  uint8_t angle_x = 0, angle_y = 0;
  uint16_t loop_count = 0;
  uint8_t fps = 0;
  uint8_t display_buf = 0; // buffer A (index 0) is on screen first

  copy_font();
  install_irq();
  init_buffers();
  init_gouraud_lut();

  uint8_t has_turbo = detect_u64_turbo();
  if (has_turbo) {
    speed = U64_SPEED & 0x0f;
    // Start at >=10MHz on a detected Ultimate 64/Elite-II, same
    // "raise, don't lower" rule poll_mode_keys() uses for '2'/'3': if
    // the U64 was already configured faster than MIN_TURBO_SPEED_INDEX
    // (e.g. left over from a previous run, or set in the U64 menu),
    // that's kept rather than reset down to exactly 10MHz.
    if (speed < MIN_TURBO_SPEED_INDEX) {
      speed = MIN_TURBO_SPEED_INDEX;
      U64_SPEED = speed;
    }
  }
  uint8_t mhz = has_turbo ? u64_mhz_table[speed] : 1;

  // Draw a real first frame into buffer A while it's still off-screen
  // (the VIC is still showing the text screen), then switch to bitmap
  // mode only once that's done -- so the demo appears fully formed
  // instantly, with neither a blank flash nor a garbage-RAM flash.
  back_bitmap = bitmap_bufs[display_buf];
  rotate_and_project(angle_x, angle_y);
  draw_cube(proj_x, proj_y);
  draw_hud(fps, mhz, has_turbo);
  enable_bitmap_display();

  for (;;) {
    loop_count++; // main-loop passes per second == the FPS readout

    // Draw the next frame entirely into the buffer that is currently
    // NOT on screen. It starts fully cleared every time, so the cube
    // and HUD both need a full redraw every frame -- there's no
    // previous content to erase or preserve. MODE_GOURAUD clears to
    // all-code-01 (mc_fill_byte[MC_FG]) instead of all-code-00: code 00
    // is its ALM slot, not background there (see this file's
    // MODE_GOURAUD palette comment near MC_BG), so the "untouched"
    // state has to be the code that actually means background in that
    // mode, or every background pixel would show raw, un-alternated
    // ALM color.
    uint8_t next_buf = 1 - display_buf;
    back_bitmap = bitmap_bufs[next_buf];
    back_screen = screen_bufs[next_buf];
    // MODE_ALM_TEST needs the same all-code-01 clear as MODE_GOURAUD,
    // for the same reason: its bands don't cover the full 200 lines
    // (see ALM_TEST_YMIN/YMAX), so the untouched margins above/below
    // them must default to a code that's immune to $D021, not
    // code 00 -- ALM_ACTIVE is unconditionally true for this whole
    // mode (see draw_alm_test_pattern()), so irq_handler() never runs
    // its "restore SCREEN_BG_COLOR" branch while it's active, leaving
    // any code-00 margin pixel showing whatever stale color the ALM
    // chain's tail happened to leave in $D021 -- confirmed via a
    // headless bitmap dump: the bug matched a suspiciously full-width
    // stripe above the intended top band edge in an early screenshot.
    uint8_t clear_byte = (render_mode == MODE_GOURAUD || render_mode == MODE_ALM_TEST)
                              ? mc_fill_byte[MC_FG]
                              : 0x00;
    memset((void *)back_bitmap, clear_byte, 8000);

    rotate_and_project(angle_x, angle_y);
    // This frame's ALM state (Stage 2's ALM step): whether it needs
    // ALM at all, and if so its y-range -- the full 8-vertex
    // screen-space bounding box, not per-visible-face, see ALM_YMIN's
    // comment for why that's a safe, cheap over-approximation.
    // Captured into locals *here*, from render_mode as it is for this
    // frame's own draw below, not re-read at the flip further down:
    // poll_mode_keys() runs in between and can change render_mode for
    // the *next* frame, which must not retroactively change what this
    // already-drawn frame publishes as its own ALM state. Published to
    // the volatile alm_* globals irq_handler() reads at the buffer
    // flip below, not here, since this frame isn't on screen yet.
    uint8_t pending_alm_active =
        (render_mode == MODE_GOURAUD || render_mode == MODE_ALM_TEST);
    uint8_t pending_alm_ymin = 0, pending_alm_ymax = 0;
    if (render_mode == MODE_GOURAUD) {
      pending_alm_ymin = pending_alm_ymax = (uint8_t)proj_y[0];
      for (uint8_t v = 1; v < 8; v++) {
        uint8_t y = (uint8_t)proj_y[v];
        if (y < pending_alm_ymin) {
          pending_alm_ymin = y;
        }
        if (y > pending_alm_ymax) {
          pending_alm_ymax = y;
        }
      }
    } else if (render_mode == MODE_ALM_TEST) {
      // Fixed range, not vertex-derived -- draw_alm_test_pattern()'s
      // bands are static, not tied to the (still-rotating, but
      // irrelevant here) cube geometry.
      pending_alm_ymin = ALM_TEST_YMIN;
      pending_alm_ymax = ALM_TEST_YMAX;
    }
    // Only (re-)fill this buffer's screen RAM the first time it's used
    // after render_mode actually changed -- see buf_mode's comment for
    // why nothing needs it touched again while the mode stays the same.
    if (buf_mode[next_buf] != render_mode) {
      uint8_t screen_byte;
      if (render_mode == MODE_FLAT) {
        screen_byte = FLAT_SCREEN_COLOR;
      } else if (render_mode == MODE_GOURAUD) {
        screen_byte = GOURAUD_SCREEN_COLOR;
      } else if (render_mode == MODE_ALM_TEST) {
        // code 01 = GOURAUD_ALM_COLOR_A (left band), code 10 =
        // GOURAUD_ALM_COLOR_B (right band) -- see
        // draw_alm_test_pattern()'s comment.
        screen_byte = (GOURAUD_ALM_COLOR_A << 4) | GOURAUD_ALM_COLOR_B;
      } else {
        screen_byte = DEFAULT_SCREEN_COLOR;
      }
      memset((void *)back_screen, screen_byte, 1000);
      buf_mode[next_buf] = render_mode;
    }
    // Color RAM (code 11) isn't bank-switched -- one physical copy, so
    // this is keyed on color_ram_mode (a single flag), not buf_mode[]
    // (one per buffer). Same "only touch it on an actual change" idea,
    // just not tied to which buffer is being drawn.
    //
    // The actual memset() is deferred to the buffer-flip's vertical-
    // blank SEI() section below, not done here -- bug history: doing
    // it here changes COLOR_RAM while the *old* front buffer is still
    // the one on screen (color RAM isn't bank-switched, so both
    // buffers share it), so a mode switch could briefly show the
    // still-visible previous frame's face outlines/shading in the
    // *new* mode's color for whatever's left of that frame's draw
    // time -- e.g. switching MODE_FLAT -> MODE_GOURAUD would recolor
    // the still-displayed flat frame's black outlines to
    // GOURAUD_SHADE_HI before the flip. Computed here (once, from
    // render_mode as it is for this frame) and applied atomically with
    // the flip instead, so bitmap bank, color RAM, and ALM state all
    // change together.
    uint8_t pending_color_ram_change = (color_ram_mode != render_mode);
    uint8_t pending_color_ram_byte =
        (render_mode == MODE_GOURAUD) ? GOURAUD_SHADE_HI : WIREFRAME_LINE_COLOR;
    if (render_mode == MODE_FLAT) {
      light_faces(angle_x, angle_y);
      draw_faces_flat();
    } else if (render_mode == MODE_GOURAUD) {
      light_gouraud_vertices(angle_x, angle_y);
      draw_faces_gouraud();
    } else if (render_mode == MODE_ALM_TEST) {
      draw_alm_test_pattern();
    } else {
      draw_cube(proj_x, proj_y);
    }
    draw_hud(fps, mhz, has_turbo);

    angle_x += 1;
    angle_y += 2;

    if (has_turbo) {
      poll_turbo_keys(&speed);
    }
    // Passes `speed` directly (not the once-a-second `mhz` HUD value
    // below) so poll_mode_keys() can both gate on and, if needed,
    // raise the *current* speed -- a +/- press and a '2' press in the
    // same frame then interact correctly.
    poll_mode_keys(&render_mode, has_turbo, &speed);

    if (second_flag) {
      SEI();
      second_flag = 0;
      CLI();

      fps = (uint8_t)loop_count;
      loop_count = 0;
      mhz = has_turbo ? u64_mhz_table[U64_SPEED & 0x0f] : 1;
    }

    // Flip to the just-finished buffer at a fixed raster line (vertical
    // blank), so the switch itself never happens mid-scan -- the
    // display only ever shows a complete, previously-finished frame.
    // Color RAM, the bank flip, and the ALM state all change together
    // here, inside one SEI()/CLI() section, so nothing observable (the
    // still-briefly-visible old buffer, or irq_handler()) ever sees
    // one updated without the others -- see pending_color_ram_change's
    // comment for the color-RAM half of why, and ALM_ACTIVE's comment
    // (assigned below) for the ALM half. We're deep in vertical blank
    // here (line 250), well past where any of this frame's own ALM
    // firings could occur, so this can't race the chain it's about to
    // arm, and there's ample margin before the next visible line for
    // COLOR_RAM's up-to-1000-byte memset() to finish.
    wait_raster(250);
    SEI();
    if (pending_color_ram_change) {
      memset((void *)COLOR_RAM, pending_color_ram_byte, 1000);
      color_ram_mode = render_mode;
    }
    CIA2.pra = (CIA2.pra & 0xfc) | bank_bits[next_buf];
    display_buf = next_buf;
    // Publish this now-displayed frame's ALM range right after the
    // flip, not before -- irq_handler() must never see ALM_YMIN/YMAX
    // update ahead of the buffer they actually describe.
    ALM_ACTIVE = pending_alm_active;
    ALM_YMIN = pending_alm_ymin;
    ALM_YMAX = pending_alm_ymax;
    CLI();
  }

  return 0;
}
