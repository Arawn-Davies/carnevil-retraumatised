"""Reads the frames voodoostream.lua pipes to it and writes frames.txt and the pixel files.

Run by MAME's Lua (io.popen) as: python3 frames_helper.py OUT FRAMES_DIR. Its standard input
is a sequence of frames, each a text line "F number time_ps width height nbytes" followed by
nbytes of pixels: MAME's screen_device::pixels(), the visible area row by row, one 32-bit
0xAARRGGBB word per pixel, little-endian. Each frame is converted to 24-bit RGB rows (R, G, B
bytes per pixel, rows top to bottom, no padding); frames.txt in OUT gets one line per frame,
and FRAMES_DIR gets the pixels of every distinct frame once, as <sha256>.rgb (the selection of
frames/NNNNN.rgb is made afterwards by m3_derive.py). docs/analysis/frame-capture.md gives the
formats. Standard library only.
"""
import hashlib
import os
import sys


def main():
    out, frames_dir = sys.argv[1], sys.argv[2]
    os.makedirs(frames_dir, exist_ok=True)
    seen = set(name[:-4] for name in os.listdir(frames_dir) if name.endswith(".rgb"))
    stdin = sys.stdin.buffer
    with open(os.path.join(out, "frames.txt"), "w", encoding="ascii") as txt:
        txt.write("# frame time_ns width height sha256: every frame of MAME's screen from "
                  "GAME.EXE's entry, at the primary screen's VBLANK start (MAME's frame "
                  "notifier); frame = MAME's screen frame number; time_ns since power-on; "
                  "sha256 of the visible area as 24-bit RGB rows. From tools/mame/"
                  "voodoostream.lua (docs/analysis/frame-capture.md)\n")
        while True:
            line = stdin.readline()
            if not line:
                break
            tag, num, ps, w, h, n = line.split()
            assert tag == b"F", line
            num, ps, w, h, n = int(num), int(ps), int(w), int(h), int(n)
            argb = stdin.read(n)
            assert len(argb) == n == w * h * 4, (num, len(argb), w, h)
            rgb = bytearray(w * h * 3)
            rgb[0::3] = argb[2::4]
            rgb[1::3] = argb[1::4]
            rgb[2::3] = argb[0::4]
            digest = hashlib.sha256(rgb).hexdigest()
            txt.write(f"{num} {ps // 1000} {w} {h} {digest}\n")
            if digest not in seen:
                path = os.path.join(frames_dir, digest + ".rgb")
                with open(path + ".part", "wb") as px:
                    px.write(rgb)
                os.replace(path + ".part", path)
                seen.add(digest)
            txt.flush()


if __name__ == "__main__":
    main()
