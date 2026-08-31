#!/usr/bin/env python3
"""grab_c64u.py - Capture a single video frame from a real C64 Ultimate.

Requires:
  1. This host on the same network as the C64U, with a real (non-loopback)
     IP that the C64U can reach.
  2. The C64U's video stream destination pointed at this host's IP on
     UDP port 11000: on the device (or via its web UI's REST API,
     PUT /v1/configs/Data%20Streams), set
       "Stream VIC to" = "<this host's IP>:11000"
  3. The stream itself started via the on-device action menu (F5) --
     there is no known way to start/stop it remotely (checked this
     firmware's web UI: no such control found, only config of the
     destination address).

Frame format, reverse-engineered from the official example script
(https://github.com/GideonZ/1541ultimate/blob/master/python/grab.py):
each UDP packet has an 8-byte header (seq, frame, line, width as
little-endian uint16), then 4 bytes of padding/reserved, then packed
4-bit-per-pixel scanline data (2 pixels/byte, low nibble first). The
line field's high bit (0x8000) marks the last packet of a frame.

Usage:
  python3 grab_c64u.py [output.png] [--no-crop]

Output is 384x272 (the full raw PAL frame including border/overscan)
by default cropped to the clean 320x200 visible area -- the crop box
(32, 35, 352, 235) was found empirically (scanning for color
transitions along the horizontal/vertical center lines) and matches
exactly what VICE's own headless `screenshot` monitor command produces
for the same machine, so screenshots from both sources are directly
comparable.
"""
import socket
import struct
import sys

from PIL import Image

PORT = 11000
CROP_BOX = (32, 35, 352, 235)  # (left, top, right, bottom) -> 320x200

# Standard C64 16-color palette (VIC-II index -> RGB), as used by the
# official grab.py example.
COLORS = [
    (0x00, 0x00, 0x00), (0xEF, 0xEF, 0xEF), (0x8D, 0x2F, 0x34), (0x6A, 0xD4, 0xCD),
    (0x98, 0x35, 0xA4), (0x4C, 0xB4, 0x42), (0x2C, 0x29, 0xB1), (0xEF, 0xEF, 0x5D),
    (0x98, 0x4E, 0x20), (0x5B, 0x38, 0x00), (0xD1, 0x67, 0x6D), (0x4A, 0x4A, 0x4A),
    (0x7B, 0x7B, 0x7B), (0x9F, 0xEF, 0x93), (0x6D, 0x6A, 0xEF), (0xB2, 0xB2, 0xB2),
]


def grab_frame(sock):
    """Receive one full frame, synced to a frame boundary first."""
    while True:
        data, _ = sock.recvfrom(2048)
        _, _, line, _ = struct.unpack("<HHHH", data[0:8])
        if line & 0x8000:
            break

    raw = b""
    while True:
        data, _ = sock.recvfrom(2048)
        _, _, line, _ = struct.unpack("<HHHH", data[0:8])
        raw += data[12:]
        if line & 0x8000:
            break
    return raw


def decode(raw):
    lines = len(raw) // 192  # 384 pixels/line, 4 bits/pixel = 192 bytes/line
    img = Image.new('RGB', (384, lines))
    i = 0
    for y in range(lines):
        for x in range(192):
            b = raw[i]
            img.putpixel((2 * x, y), COLORS[b & 0xF])
            img.putpixel((2 * x + 1, y), COLORS[b >> 4])
            i += 1
    return img


def main():
    args = sys.argv[1:]
    no_crop = "--no-crop" in args
    args = [a for a in args if a != "--no-crop"]
    out_path = args[0] if args else "c64u-grab.png"

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(10)
    sock.bind(("", PORT))

    print(f"Listening on UDP :{PORT} -- waiting for the C64U video stream "
          f"(start it on-device with F5 if nothing arrives)...")
    raw = grab_frame(sock)
    img = decode(raw)
    if not no_crop:
        img = img.crop(CROP_BOX)
    img.save(out_path)
    print(f"Saved {img.size[0]}x{img.size[1]} to {out_path}")


if __name__ == "__main__":
    main()
