/* c64 PRG linker script for this project -- copy of llvm-mos-sdk's own
 * mos-platform/c64/lib/link.ld, with one change: `ram`'s LENGTH is cut
 * off at $3FFF instead of running up to just below $D000.
 *
 * Why: this program manually addresses $4000-$BFFF as two VIC-II
 * double-buffer banks (BUF_A_SCREEN/BUF_A_BITMAP/BUF_B_SCREEN/
 * BUF_B_BITMAP, see main.c) via hardcoded pointers -- the linker has
 * no idea that region is reserved, since nothing ever places a symbol
 * there on purpose. Bug history: adding MODE_GOURAUD's scan_imin[]/
 * scan_imax[] as plain static arrays let the linker's normal BSS
 * placement grow right past $4000 and land a live array on top of
 * BUF_A_SCREEN, so writing to it silently corrupted screen RAM
 * (see SCAN_IMIN/SCAN_IMAX's comment in main.c) -- diagnosed only by
 * noticing the memset()'d value didn't stick. With this shrunk `ram`
 * region, the same mistake becomes a hard "region `ram' overflowed"
 * link error instead, for this and any future stage (ALM, Phong) that
 * adds more static/BSS footprint.
 */

__basic_zp_start = 0x0002;
__basic_zp_end = 0x0090;

MEMORY {
    ram (rw) : ORIGIN = 0x0801, LENGTH = 0x37FF
}

INCLUDE commodore.ld

INPUT(unmap-basic.o)

/* Same as the stock link.ld -- the soft/call stack lives above this
 * project's `ram` region (it's a runtime SP value, not a linker-placed
 * section, so shrinking `ram` above doesn't move it), growing down
 * from just below the I/O area. */
__stack = 0xD000;

OUTPUT_FORMAT {
    SHORT(ORIGIN(ram))
    TRIM(ram)
}
