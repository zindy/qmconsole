#!/usr/bin/env python3
"""Check a PPM written by `qmconsole --display null --dump` against what the
stub proxy should have produced: one Raw frame (a gradient) followed by one
CopyRect, shown 1:1 (--scale native) on a screen the size of the guest.

usage: check_screen.py FILE.ppm dx,dy,w,h,sx,sy     (second update is a CopyRect)
       check_screen.py FILE.ppm block:x,y,w,h       (second update is a solid red Raw block)
"""
import sys

W, H = 640, 480


def read_ppm(path):
    data = open(path, "rb").read()
    parts = data.split(b"\n", 3)
    assert parts[0] == b"P6", "not a P6 PPM"
    w, h = (int(v) for v in parts[1].split())
    assert parts[2] == b"255"
    px = parts[3]
    assert len(px) == w * h * 3, "short pixel data"
    return w, h, px


def gradient(x, y):
    # Same formula as the stub: B=255, G falls with y, R rises with x.
    return ((x * 255) // W, 255 - (y * 255) // H, 255)


def main():
    path, spec = sys.argv[1], sys.argv[2]
    sw, sh, px = read_ppm(path)
    if (sw, sh) != (W, H):
        print("screen is %dx%d, expected %dx%d" % (sw, sh, W, H))
        return 1

    # Expected image: gradient, then the CopyRect applied with snapshot
    # semantics (the source is read in full before anything is written).
    exp = [[gradient(x, y) for x in range(W)] for y in range(H)]
    if spec.startswith("block:"):
        bx, by, bw, bh = (int(v) for v in spec[6:].split(","))
        for j in range(bh):
            for i in range(bw):
                exp[by + j][bx + i] = (255, 0, 0)
    else:
        dx, dy, w, h, sx, sy = (int(v) for v in spec.split(","))
        snap = [[exp[sy + j][sx + i] for i in range(w)] for j in range(h)]
        for j in range(h):
            for i in range(w):
                exp[dy + j][dx + i] = snap[j][i]

    bad = 0
    for y in range(H):
        for x in range(W):
            o = (y * W + x) * 3
            if tuple(px[o:o + 3]) != exp[y][x]:
                if bad < 5:
                    print("pixel (%d,%d): got %s expected %s"
                          % (x, y, tuple(px[o:o + 3]), exp[y][x]))
                bad += 1
    if bad:
        print("%d pixels differ" % bad)
        return 1
    return 0


sys.exit(main())
