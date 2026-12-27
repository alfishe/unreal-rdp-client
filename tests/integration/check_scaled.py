#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks urdpc's snapshots of the fake server's scaled=STREAM scene.

usage: check_scaled.py [--soft] SNAPSHOT.bmp...

The scene (tests/fake_rdp_server.cpp) is an 800x600 desktop, letterboxed in
the window. The marker's colour says which phase a snapshot shows; every
phase must be seen, and in each one every surface must cover just its target:
the four quarters (a canvas), the same picture of a video plain and scaled,
and two flat surfaces side by side without a line between them. The edge
between two quarters is hard (the nearest pixel, the default), with --soft
mixed over several pixels (--scale-filter linear).
"""
import struct
import sys

DESKTOP = (800, 600)
MARKS = {(255, 255, 0): 0, (0, 255, 255): 1, (255, 0, 255): 2}
QUARTERS = [(20, 20, 360, 180), (500, 30, 40, 30), (20, 20, 80, 60)]
VIDEO = (20, 300, 176, 144)
VIDEO_SCALED = [(220, 300, 352, 288), (220, 300, 528, 144), (220, 300, 88, 72)]
COLOURS = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 255)]
TOLERANCE = 12


class Bmp:
    def __init__(self, name):
        with open(name, "rb") as f:
            d = f.read()
        self.off, = struct.unpack_from("<I", d, 10)
        self.w, h = struct.unpack_from("<ii", d, 18)
        bpp, = struct.unpack_from("<H", d, 28)
        self.h, self.down = abs(h), h < 0
        self.n = bpp // 8
        self.stride = (self.w * self.n + 3) // 4 * 4
        self.d = d
        # as the client letterboxes the desktop
        self.scale = min(self.w / DESKTOP[0], self.h / DESKTOP[1])
        self.x0 = (self.w - DESKTOP[0] * self.scale) / 2
        self.y0 = (self.h - DESKTOP[1] * self.scale) / 2

    def pixel(self, x, y):
        x, y = min(max(x, 0), self.w - 1), min(max(y, 0), self.h - 1)
        o = self.off + (y if self.down else self.h - 1 - y) * self.stride + x * self.n
        b, g, r = self.d[o:o + 3]
        return r, g, b

    def at(self, x, y):
        """the pixel at a desktop point"""
        return self.pixel(int(self.x0 + x * self.scale), int(self.y0 + y * self.scale))

    def cells(self, rect, nx=8, ny=6):
        """mean colours of a grid of cells over a desktop rectangle"""
        x, y, w, h = rect
        out = []
        for j in range(ny):
            for i in range(nx):
                s = [0, 0, 0]
                k = 10
                for b in range(k):
                    for a in range(k):
                        p = self.at(x + w * (i + (a + 0.5) / k) / nx, y + h * (j + (b + 0.5) / k) / ny)
                        for c in range(3):
                            s[c] += p[c]
                out.append([v / (k * k) for v in s])
        return out


def near(a, b, tolerance=TOLERANCE):
    return all(abs(x - y) <= tolerance for x, y in zip(a, b))


def check(b, phase, soft):
    bad = []

    def want(what, x, y, colour):
        got = b.at(x, y)
        if not near(got, colour):
            bad.append(f"{what} at ({x:.0f}, {y:.0f}): {got}, not {colour}")

    # a target's edges: the colour 2 desktop pixels inside, black 3 outside
    def edges(what, rect, inside):
        x, y, w, h = rect
        for f in (0.1, 0.3, 0.7, 0.9):
            want(what, x + 2, y + h * f, inside(0, f))
            want(what, x + w - 2, y + h * f, inside(1, f))
            want(what, x + w * f, y + 2, inside(f, 0))
            want(what, x + w * f, y + h - 2, inside(f, 1))
            for px, py in ((x - 3, y + h * f), (x + w + 3, y + h * f), (x + w * f, y - 3), (x + w * f, y + h + 3)):
                want("beside " + what, px, py, (0, 0, 0))

    edges("quarters", QUARTERS[phase], lambda u, v: COLOURS[(u >= 0.5) + 2 * (v >= 0.5)])
    # where it was in the other phases: nothing left
    if phase == 1:
        want("left behind", 200, 110, (0, 0, 0))
    elif phase == 0:
        want("left behind", 520, 45, (0, 0, 0))
    else:
        want("left behind", 300, 150, (0, 0, 0))
        want("left behind", 520, 45, (0, 0, 0))
    # enlarged 4.5 times and more: red to green, pixel by pixel
    if phase == 0:
        y = int(b.y0 + 60 * b.scale)
        middle = int(b.x0 + 200 * b.scale)
        reach = int(6 * b.scale)
        mixed = sum(min(near(b.pixel(x, y), c) is False for c in COLOURS[:2]) for x in range(middle - reach, middle + reach))
        if soft and mixed < 2 or not soft and mixed:
            bad.append(f"the edge between two quarters: {mixed} mixed pixels")
    # side by side: one flat area
    y = int(b.y0 + 70 * b.scale)
    first, last = int(b.x0 + 603 * b.scale), int(b.x0 + 747 * b.scale)
    line = [b.pixel(x, y) for x in range(first, last)]
    odd = [i for i, p in enumerate(line) if not near(p, (128, 128, 128), 3)]
    if odd:
        bad.append(f"side by side: {len(odd)} of {len(line)} pixels are not the flat colour, first at {odd[0]}")
    want("beside side by side", 597, 60, (0, 0, 0))
    want("beside side by side", 753, 60, (0, 0, 0))
    want("beside side by side", 675, 124, (0, 0, 0))
    # the video: the scaled one the same picture as the plain one
    plain, scaled = b.cells(VIDEO), b.cells(VIDEO_SCALED[phase])
    spread = max(max(c[i] for c in plain) - min(c[i] for c in plain) for i in range(3))
    diffs = [abs(p[i] - s[i]) for p, s in zip(plain, scaled) for i in range(3)]
    mean, worst = sum(diffs) / len(diffs), max(diffs)
    if spread < 60:
        bad.append(f"video: no picture (spread {spread:.0f})")
    if mean > 6 or worst > 30:
        bad.append(f"video: the scaled picture differs, mean {mean:.1f} worst {worst:.1f}")
    x, y, w, h = VIDEO_SCALED[phase]
    for px, py in ((x + w + 3, y + h / 2), (x + w / 2, y + h + 3), (x + w / 2, y - 3), (x - 3, y + h / 2)):
        want("beside the video", px, py, (0, 0, 0))
    return bad, f"video mean {mean:.1f} worst {worst:.1f}"


def main():
    seen, failed, early = {}, 0, 0
    soft = "--soft" in sys.argv
    for name in [a for a in sys.argv[1:] if a != "--soft"]:
        b = Bmp(name)
        phase = next((p for m, p in MARKS.items() if near(b.at(780, 580), m, 30)), None)
        if phase is None:
            early += 1  # before the scene
            continue
        bad, note = check(b, phase, soft)
        seen[phase] = seen.get(phase, 0) + 1
        print(f"{'FAIL' if bad else 'ok'}: {name.rsplit('/', 1)[-1]} {b.w}x{b.h} phase {phase}, {note}")
        for line in bad[:8]:
            print("    " + line)
        failed += bool(bad)
    missing = [p for p in range(3) if p not in seen]
    if missing:
        print(f"FAIL: phases not seen: {missing} ({early} snapshots without the scene)")
    return 1 if failed or missing else 0


sys.exit(main())
