"""gpu_compare.py: two CARNEVIL_SNAP_DIR folders compared frame by frame (standard library only,
safe under python3 -I).

    python3 -I tools/gpu_compare.py REFERENCE CANDIDATE [--psnr DB] [--over8 PERCENT]

REFERENCE and CANDIDATE hold NNNNN.ppm snapshots (binary P6, 8 bits a channel, as carnevil.c's
snap_frame writes them), typically the CPU ENHANCED renderer's (CARNEVIL_RENDER=2x) and the GPU
backend's (CARNEVIL_RENDER=gpu2x) from two runs on the same seed files. Every frame number both
hold is compared, and one line is printed for each:

    NNNNN  psnr 52.16  over8 0.012%  max 37

psnr: 10 log10(255^2 / MSE) over every channel of every pixel, "inf" when identical; over8: the
pixels with any channel differing by more than 8, as a percentage of the frame's pixels; max: the
largest channel difference. A final line gives the frame count and the worst of each measure.

Exit status: 0 when every compared frame meets both thresholds (PSNR >= --psnr, default 40;
over8 < --over8, default 0.5); 1 when one misses (each such frame is marked FAIL); 2 when the
folders cannot be compared (unreadable PPM, frames of different sizes, no frame in common).
"""
import argparse
import math
import os
import re
import sys

FRAME = re.compile(r"^(\d+)\.ppm$")


def read_ppm(path):
    """(width, height, pixel bytes) of a binary P6 PPM with maxval 255."""
    with open(path, "rb") as f:
        data = f.read()
    fields, pos = [], 0
    while len(fields) < 4:
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while pos < len(data) and data[pos:pos + 1] != b"\n":
                pos += 1
            continue
        start = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        if start == pos:
            raise ValueError(f"{path}: truncated header")
        fields.append(data[start:pos])
    pos += 1  # the single whitespace byte after maxval
    if fields[0] != b"P6" or fields[3] != b"255":
        raise ValueError(f"{path}: not a P6 PPM with maxval 255")
    w, h = int(fields[1]), int(fields[2])
    px = data[pos:pos + w * h * 3]
    if len(px) != w * h * 3:
        raise ValueError(f"{path}: {len(px)} pixel bytes, want {w * h * 3}")
    return w, h, px


def frames(folder):
    """The frame numbers in folder, as {number: path}."""
    out = {}
    for name in os.listdir(folder):
        m = FRAME.match(name)
        if m:
            out[int(m.group(1))] = os.path.join(folder, name)
    return out


def compare(a, b):
    """(psnr, over8 percent, max difference) of two equal-length RGB byte strings."""
    sq, over, worst = 0, 0, 0
    n = len(a) // 3
    for i in range(0, len(a), 3):
        d0, d1, d2 = abs(a[i] - b[i]), abs(a[i + 1] - b[i + 1]), abs(a[i + 2] - b[i + 2])
        if d0 or d1 or d2:
            m = max(d0, d1, d2)
            sq += d0 * d0 + d1 * d1 + d2 * d2
            if m > 8:
                over += 1
            if m > worst:
                worst = m
    mse = sq / (3 * n) if n else 0.0
    psnr = math.inf if mse == 0 else 10.0 * math.log10(255.0 * 255.0 / mse)
    return psnr, 100.0 * over / n if n else 0.0, worst


def main(argv=None):
    ap = argparse.ArgumentParser(description="compare two CARNEVIL_SNAP_DIR folders")
    ap.add_argument("reference")
    ap.add_argument("candidate")
    ap.add_argument("--psnr", type=float, default=40.0, help="least PSNR a frame may score (dB)")
    ap.add_argument("--over8", type=float, default=0.5,
                    help="percent of pixels differing by more than 8 a frame must stay under")
    args = ap.parse_args(argv)
    try:
        ref, cand = frames(args.reference), frames(args.candidate)
    except OSError as e:
        print(f"gpu_compare: {e}", file=sys.stderr)
        return 2
    common = sorted(set(ref) & set(cand))
    if not common:
        print("gpu_compare: no frame number in both folders", file=sys.stderr)
        return 2
    failed, worst = 0, [math.inf, 0.0, 0]
    for k in common:
        try:
            wa, ha, pa = read_ppm(ref[k])
            wb, hb, pb = read_ppm(cand[k])
        except (OSError, ValueError) as e:
            print(f"gpu_compare: {e}", file=sys.stderr)
            return 2
        if (wa, ha) != (wb, hb):
            print(f"gpu_compare: frame {k:05d} is {wa}x{ha} in the reference, {wb}x{hb} in the "
                  "candidate", file=sys.stderr)
            return 2
        psnr, over8, mx = compare(pa, pb)
        bad = psnr < args.psnr or over8 >= args.over8
        failed += bad
        worst = [min(worst[0], psnr), max(worst[1], over8), max(worst[2], mx)]
        print(f"{k:05d}  psnr {psnr:.2f}  over8 {over8:.3f}%  max {mx}" + ("  FAIL" if bad else ""))
    print(f"frames {len(common)}  worst psnr {worst[0]:.2f}  over8 {worst[1]:.3f}%  "
          f"max {worst[2]}  failed {failed}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
