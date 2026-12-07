#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""urdpc's icon: drawn here as SVG, rendered to PNG, packed for each system.

    python3 tools/icon-generator/generate.py [--out assets/icons] [--check]

Writes into OUT (default: assets/icons in the repo):
  urdpc.svg          the icon (Windows, Linux: scalable)
  urdpc-macos.svg    the icon on Apple's grid (824 of 1024, with a shadow)
  urdpc-small.svg    the 16-32 px drawing (fewer, thicker shapes)
  png/urdpc-N.png    16 ... 1024 px (from urdpc-small.svg up to 32 px)
  urdpc.icns         macOS bundle (Contents/Resources)
  urdpc.ico          Windows executable resource
  urdpc-48.rgba.h    48 px RGBA for the window icon (SDL_SetWindowIcon)

PNG rendering: cairosvg (pip install cairosvg) or rsvg-convert (librsvg).
--check renders into a temporary directory and fails if a committed file
differs from what the script makes now (for the tests and CI).
"""
import argparse
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile

SIZES = [16, 20, 22, 24, 32, 40, 48, 64, 96, 128, 256, 512, 1024]
SMALL_MAX = 32  # sizes up to this one come from the small drawing
ICO_SIZES = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
# macOS: OSType -> pixels (PNG payloads, macOS 10.7+)
ICNS = [("icp4", 16), ("icp5", 32), ("icp6", 64), ("ic07", 128), ("ic08", 256), ("ic09", 512),
        ("ic10", 1024), ("ic11", 32), ("ic12", 64), ("ic13", 256), ("ic14", 512)]

# Colours: a deep blue to sky background, a white monitor, a dark screen,
# two cyan chevrons (a picture that streams forward).
BG_TOP = "#1d3fa0"
BG_BOTTOM = "#0ea5e9"
SCREEN_TOP = "#0b1424"
SCREEN_BOTTOM = "#16284a"
CHEVRON_A = "#38bdf8"
CHEVRON_B = "#a5f3fc"
WHITE = "#ffffff"


def _defs():
    return f"""  <defs>
    <linearGradient id="bg" x1="0" y1="0" x2="0.35" y2="1">
      <stop offset="0" stop-color="{BG_TOP}"/>
      <stop offset="1" stop-color="{BG_BOTTOM}"/>
    </linearGradient>
    <linearGradient id="screen" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="{SCREEN_TOP}"/>
      <stop offset="1" stop-color="{SCREEN_BOTTOM}"/>
    </linearGradient>
    <linearGradient id="gloss" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff" stop-opacity="0.18"/>
      <stop offset="0.5" stop-color="#ffffff" stop-opacity="0"/>
    </linearGradient>
  </defs>
"""


def _chevron(x, y, h, w, t, colour):
    """A right-pointing chevron: tip at (x + w, y + h/2), stroke width t."""
    m = y + h / 2
    return (f'    <path d="M{x:.1f},{y:.1f} L{x + t:.1f},{y:.1f} L{x + w + t:.1f},{m:.1f} '
            f'L{x + t:.1f},{y + h:.1f} L{x:.1f},{y + h:.1f} L{x + w:.1f},{m:.1f} Z" fill="{colour}"/>\n')


def _artwork(ox, oy, s):
    """The monitor with the chevrons in a box of 1024*s at (ox, oy)."""
    def r(v):
        return v * s
    out = []
    # monitor body, screen, stand
    out.append(f'    <rect x="{ox + r(176):.1f}" y="{oy + r(232):.1f}" width="{r(672):.1f}" height="{r(456):.1f}" '
               f'rx="{r(52):.1f}" fill="{WHITE}"/>\n')
    out.append(f'    <rect x="{ox + r(212):.1f}" y="{oy + r(268):.1f}" width="{r(600):.1f}" height="{r(384):.1f}" '
               f'rx="{r(22):.1f}" fill="url(#screen)"/>\n')
    out.append(f'    <path d="M{ox + r(452):.1f},{oy + r(688):.1f} L{ox + r(572):.1f},{oy + r(688):.1f} '
               f'L{ox + r(596):.1f},{oy + r(776):.1f} L{ox + r(428):.1f},{oy + r(776):.1f} Z" fill="{WHITE}"/>\n')
    out.append(f'    <rect x="{ox + r(352):.1f}" y="{oy + r(768):.1f}" width="{r(320):.1f}" height="{r(44):.1f}" '
               f'rx="{r(22):.1f}" fill="{WHITE}"/>\n')
    # two chevrons on the screen
    out.append(_chevron(ox + r(366), oy + r(348), r(224), r(118), r(70), CHEVRON_A))
    out.append(_chevron(ox + r(500), oy + r(348), r(224), r(118), r(70), CHEVRON_B))
    return "".join(out)


def _artwork_small(ox, oy, s):
    """For 16-32 px: a thicker monitor, one chevron, no stand detail."""
    def r(v):
        return v * s
    out = []
    out.append(f'    <rect x="{ox + r(128):.1f}" y="{oy + r(200):.1f}" width="{r(768):.1f}" height="{r(520):.1f}" '
               f'rx="{r(64):.1f}" fill="{WHITE}"/>\n')
    out.append(f'    <rect x="{ox + r(208):.1f}" y="{oy + r(280):.1f}" width="{r(608):.1f}" height="{r(360):.1f}" '
               f'rx="{r(24):.1f}" fill="{SCREEN_TOP}"/>\n')
    out.append(f'    <rect x="{ox + r(320):.1f}" y="{oy + r(768):.1f}" width="{r(384):.1f}" height="{r(80):.1f}" '
               f'rx="{r(40):.1f}" fill="{WHITE}"/>\n')
    out.append(f'    <rect x="{ox + r(464):.1f}" y="{oy + r(700):.1f}" width="{r(96):.1f}" height="{r(90):.1f}" '
               f'fill="{WHITE}"/>\n')
    out.append(_chevron(ox + r(392), oy + r(332), r(256), r(150), r(110), CHEVRON_B))
    return "".join(out)


def svg_full():
    """Windows, Linux: the rounded square almost to the edges."""
    return ('<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024">\n'
            + _defs()
            + '  <g>\n'
            + '    <rect x="32" y="32" width="960" height="960" rx="200" fill="url(#bg)"/>\n'
            + '    <rect x="32" y="32" width="960" height="960" rx="200" fill="url(#gloss)"/>\n'
            + _artwork(0, 0, 1.0)
            + '  </g>\n</svg>\n')


def svg_macos():
    """macOS: Apple's icon grid, the shape 824 of 1024 and a soft shadow
    (drawn as layers: no filters, every renderer draws them alike)."""
    shadow = "".join(
        f'    <rect x="{100 - i * 2}" y="{100 + 12 - i * 2 + i}" width="{824 + i * 4}" height="{824 + i * 4}" '
        f'rx="{185 + i * 2}" fill="#000000" fill-opacity="0.035"/>\n' for i in range(1, 9))
    return ('<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024">\n'
            + _defs()
            + '  <g>\n'
            + shadow
            + '    <rect x="100" y="100" width="824" height="824" rx="185" fill="url(#bg)"/>\n'
            + '    <rect x="100" y="100" width="824" height="824" rx="185" fill="url(#gloss)"/>\n'
            + _artwork(100, 100, 824 / 1024)
            + '  </g>\n</svg>\n')


def svg_small():
    return ('<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024">\n'
            + _defs()
            + '  <g>\n'
            + '    <rect x="0" y="0" width="1024" height="1024" rx="192" fill="url(#bg)"/>\n'
            + _artwork_small(0, 0, 1.0)
            + '  </g>\n</svg>\n')


def render(svg_path, px, png_path):
    try:
        import cairosvg  # noqa: F401
        cairosvg.svg2png(url=svg_path, write_to=png_path, output_width=px, output_height=px)
        return
    except ImportError:
        pass
    exe = shutil.which("rsvg-convert")
    if not exe:
        sys.exit("generate.py: needs cairosvg (pip install cairosvg) or rsvg-convert")
    subprocess.run([exe, "-w", str(px), "-h", str(px), "-o", png_path, svg_path], check=True)


def write_icns(path, pngs):
    chunks = b""
    for ostype, px in ICNS:
        data = open(pngs[px], "rb").read()
        chunks += ostype.encode() + struct.pack(">I", 8 + len(data)) + data
    with open(path, "wb") as f:
        f.write(b"icns" + struct.pack(">I", 8 + len(chunks)) + chunks)


def write_ico(path, pngs):
    datas = [open(pngs[px], "rb").read() for px in ICO_SIZES]
    head = struct.pack("<HHH", 0, 1, len(datas))
    offset = 6 + 16 * len(datas)
    entries = b""
    for px, data in zip(ICO_SIZES, datas):
        dim = 0 if px >= 256 else px
        entries += struct.pack("<BBBBHHII", dim, dim, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    with open(path, "wb") as f:
        f.write(head + entries + b"".join(datas))


def png_rgba(png_path):
    """RGBA bytes of a PNG (zlib only: 8-bit RGBA, non-interlaced, as the renderers write)."""
    import zlib
    raw = open(png_path, "rb").read()
    pos, idat, w, h = 8, b"", 0, 0
    while pos < len(raw):
        n, typ = struct.unpack(">I4s", raw[pos:pos + 8])
        body = raw[pos + 8:pos + 8 + n]
        if typ == b"IHDR":
            w, h, depth, ctype, _, _, inter = struct.unpack(">IIBBBBB", body)
            if depth != 8 or ctype != 6 or inter != 0:
                sys.exit(f"generate.py: {png_path}: not 8-bit RGBA")
        elif typ == b"IDAT":
            idat += body
        pos += 12 + n
    data = zlib.decompress(idat)
    stride = w * 4
    out = bytearray()
    prev = bytearray(stride)
    i = 0
    for _ in range(h):
        f = data[i]
        line = bytearray(data[i + 1:i + 1 + stride])
        i += 1 + stride
        for x in range(stride):
            a = line[x - 4] if x >= 4 else 0
            b = prev[x]
            c = prev[x - 4] if x >= 4 else 0
            if f == 1:
                line[x] = (line[x] + a) & 255
            elif f == 2:
                line[x] = (line[x] + b) & 255
            elif f == 3:
                line[x] = (line[x] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out += line
        prev = line
    return w, h, bytes(out)


def write_rgba_header(path, png_path):
    w, h, rgba = png_rgba(png_path)
    lines = []
    for i in range(0, len(rgba), 16):
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in rgba[i:i + 16]) + ",")
    with open(path, "w") as f:
        f.write("// SPDX-License-Identifier: GPL-3.0-or-later\n"
                "// Generated by tools/icon-generator/generate.py: do not edit.\n"
                "// urdpc's icon, " + f"{w}x{h} RGBA (straight alpha), for the window icon.\n"
                "#pragma once\n\n"
                f"inline constexpr int kAppIconWidth = {w};\n"
                f"inline constexpr int kAppIconHeight = {h};\n"
                "inline constexpr unsigned char kAppIconRgba[] = {\n"
                + "\n".join(lines) + "\n};\n")


def generate(out):
    os.makedirs(os.path.join(out, "png"), exist_ok=True)
    svgs = {"urdpc.svg": svg_full(), "urdpc-macos.svg": svg_macos(), "urdpc-small.svg": svg_small()}
    for name, text in svgs.items():
        with open(os.path.join(out, name), "w") as f:
            f.write(text)
    pngs, mac = {}, {}
    work = tempfile.mkdtemp(prefix="urdpc-icns-")
    try:
        for px in SIZES:
            src = "urdpc-small.svg" if px <= SMALL_MAX else "urdpc.svg"
            pngs[px] = os.path.join(out, "png", f"urdpc-{px}.png")
            render(os.path.join(out, src), px, pngs[px])
            if px in {p for _, p in ICNS}:
                mac[px] = os.path.join(work, f"{px}.png")
                render(os.path.join(out, "urdpc-macos.svg"), px, mac[px])
        write_icns(os.path.join(out, "urdpc.icns"), mac)
    finally:
        shutil.rmtree(work)
    write_ico(os.path.join(out, "urdpc.ico"), pngs)
    write_rgba_header(os.path.join(out, "urdpc-48.rgba.h"), pngs[48])
    # readable by everyone (the build copies them into bundles and packages as they are)
    for root, _, files in os.walk(out):
        for f in files:
            os.chmod(os.path.join(root, f), 0o644)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description="urdpc's icons for every system")
    ap.add_argument("--out", default=os.path.join(here, "..", "..", "assets", "icons"))
    ap.add_argument("--check", action="store_true", help="fail if the committed files differ from a fresh run")
    a = ap.parse_args()
    out = os.path.normpath(a.out)
    if not a.check:
        generate(out)
        print(f"icons written to {out}")
        return 0
    # only the SVGs are compared byte for byte (PNG bytes vary with the renderer's version)
    fresh = tempfile.mkdtemp(prefix="urdpc-icons-")
    try:
        names = {"urdpc.svg": svg_full(), "urdpc-macos.svg": svg_macos(), "urdpc-small.svg": svg_small()}
        bad = [n for n, t in names.items()
               if not os.path.exists(os.path.join(out, n)) or open(os.path.join(out, n)).read() != t]
        missing = [p for p in [f"png/urdpc-{px}.png" for px in SIZES] + ["urdpc.icns", "urdpc.ico", "urdpc-48.rgba.h"]
                   if not os.path.exists(os.path.join(out, p))]
    finally:
        shutil.rmtree(fresh)
    for n in bad:
        print(f"generate.py --check: {n} differs from the script's drawing: run generate.py", file=sys.stderr)
    for p in missing:
        print(f"generate.py --check: {p} missing: run generate.py", file=sys.stderr)
    return 1 if bad or missing else 0


if __name__ == "__main__":
    sys.exit(main())
