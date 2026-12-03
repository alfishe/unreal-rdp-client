"""compare.py NAME [--boxes]: shots/web-NAME.png against shots/native-NAME.png.

Prints the share of pixels differing by more than 24 in a channel and writes
shots/sbs-NAME.png (web | native | difference x4). --boxes: the clusters of
differing pixels, biggest first (where to look).
"""
import sys

from PIL import Image, ImageChops

LIMIT = 24


def boxes(a, b):
    w, h = a.size
    pa, pb = a.load(), b.load()
    d = [[max(abs(pa[x, y][k] - pb[x, y][k]) for k in range(3)) > LIMIT for x in range(w)] for y in range(h)]
    seen, out = set(), []
    for y in range(h):
        for x in range(w):
            if not d[y][x] or (x, y) in seen:
                continue
            st = [(x, y)]
            seen.add((x, y))
            x0 = x1 = x
            y0 = y1 = y
            c = 0
            while st:
                cx, cy = st.pop()
                c += 1
                x0, x1, y0, y1 = min(x0, cx), max(x1, cx), min(y0, cy), max(y1, cy)
                for dx in range(-6, 7):
                    for dy in range(-6, 7):
                        nx, ny = cx + dx, cy + dy
                        if 0 <= nx < w and 0 <= ny < h and d[ny][nx] and (nx, ny) not in seen:
                            seen.add((nx, ny))
                            st.append((nx, ny))
            out.append((c, (x0, y0, x1, y1)))
    return sorted(out, reverse=True)


def main():
    n = sys.argv[1]
    a = Image.open(f'shots/web-{n}.png').convert('RGB')
    b = Image.open(f'shots/native-{n}.png').convert('RGB')
    if a.size != b.size:
        print('sizes differ', a.size, b.size)
        b = b.crop((0, 0) + a.size)
    d = ImageChops.difference(a, b)
    px = sum(1 for p in d.getdata() if max(p) > LIMIT)
    print(f'{n} {a.size}: {px} pixels differ ({100 * px / (a.width * a.height):.2f}%)')
    if '--boxes' in sys.argv:
        for c, bx in boxes(a, b)[:8]:
            print(' ', c, bx)
    d = d.point(lambda v: min(255, v * 4))
    o = Image.new('RGB', (a.width * 3 + 20, a.height), 'red')
    o.paste(a, (0, 0))
    o.paste(b, (a.width + 10, 0))
    o.paste(d, (2 * a.width + 20, 0))
    o.save(f'shots/sbs-{n}.png')


if __name__ == '__main__':
    main()
