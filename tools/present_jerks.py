#!/usr/bin/env python3
# What the screen showed, from the client's frame log alone (URDPC_FRAME_LOG):
# stalls, presents macOS dropped, pictures repeated or
# skipped on the screen, and where the dropped presents lost their time.
#   present_jerks.py CLIENT_FRAME_LOG [SKIP_PRESENTS (300)] [LAST_PRESENTS]
import sys
from collections import Counter

P, S, F = [], {}, []
for l in open(sys.argv[1]):
    p = l.split()
    if not p:
        continue
    if p[0] == 'P' and len(p) >= 11:
        P.append([int(x) for x in p[1:11]])
    elif p[0] == 'S':
        S[int(p[1])] = int(p[2])
    elif p[0] == 'F' and len(p) >= 7:
        F.append(int(p[6]))
skip = int(sys.argv[2]) if len(sys.argv) > 2 else 300
P = P[skip:]
if len(sys.argv) > 3:
    P = P[-int(sys.argv[3]):]
if len(P) < 2:
    sys.exit('too few presents')
# P: number frame hand refresh hand_at start wake drawable scheduled committed
NUM, FRAME, HAND, REFRESH, HAND_AT, START, WAKE, DRAWABLE, SCHED, COMMIT = range(10)
period = 1e9 / 60
t0, t1 = P[0][HAND_AT], P[-1][HAND_AT]
dur = (t1 - t0) / 1e9


def at(t):
    return round((t - t0) / 1e9, 1)


print(f'span {dur:.0f} s, {len(P)} presents')
stalls = [(at(a[HAND_AT]), round((b[HAND_AT] - a[HAND_AT]) / 1e6)) for a, b in zip(P, P[1:])
          if b[HAND_AT] - a[HAND_AT] > 100e6]
arrivals = [(at(a), round((b - a) / 1e6)) for a, b in zip(F, F[1:]) if b - a > 90e6 and t0 <= a <= t1]
print(f'present gaps > 100 ms: {stalls}')
print(f'frame arrival gaps > 90 ms (the server or the network): {arrivals}')
dropped = [p for p in P if S.get(p[NUM]) == 0]
shown = [p for p in P if S.get(p[NUM])]
print(f'dropped by macOS: {len(dropped)} ({len(dropped) / dur * 60:.1f}/min)')
# the picture each refresh showed: the newest present shown at it
screen = {}
for p in shown:
    screen[round(S[p[NUM]] / period)] = p[FRAME]
ks = sorted(screen)
repeats = sum(1 for a, b in zip(ks, ks[1:]) if b - a > 1 or screen[a] == screen[b])
skips = sum(1 for a, b in zip(ks, ks[1:]) if b - a == 1 and screen[b] - screen[a] > 1)
print(f'on the screen: {repeats} repeats, {skips} skips: {(repeats + skips) / dur * 60:.1f} jerks/min')


def q(v):
    v = sorted(v)
    n = len(v)
    return f'p50 {v[n // 2]:.2f} p90 {v[int(n * .9)]:.2f} max {v[-1]:.2f}' if n else '-'


for name, g in (('dropped', dropped), ('shown', shown)):
    print(f'{name} presents, ms:')
    for label, i, j in (('hand-over asked -> wake', HAND_AT, WAKE), ('wake -> drawable', WAKE, DRAWABLE),
                        ('drawable -> scheduled', DRAWABLE, SCHED), ('scheduled -> committed', SCHED, COMMIT)):
        print(f'  {label:24s} {q([(p[j] - p[i]) / 1e6 for p in g if p[j] and p[i]])}')
