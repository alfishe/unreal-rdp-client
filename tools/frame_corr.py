#!/usr/bin/env python3
# Joins the server's and the client's per-frame logs by frame id and finds
# where each on-screen jerk came from.
#   server (URDP_FRAME_LOG, CLOCK_MONOTONIC ns):
#     F id aux drawn copied encoded sending sent bytes
#   client (URDPC_FRAME_LOG, steady ns):
#     F id ts start end decoded ui | P number frame hand refresh [hand_at] | S number screen | T title
# The two clocks differ: the offset is the smallest (client start - server sent).
import sys
from statistics import median

srv_path, cli_path = sys.argv[1], sys.argv[2]
AUX = 0x80000000
srv = {}
for l in open(srv_path):
    p = l.split()
    if p[0] != 'F' or p[2] == '1':
        continue
    i = int(p[1])
    srv[i] = dict(drawn=int(p[3]), copied=int(p[4]), encoded=int(p[5]), sending=int(p[6]), sent=int(p[7]),
                  bytes=int(p[8]))
cli, pres, shown = {}, {}, {}
for l in open(cli_path):
    p = l.split()
    if p[0] == 'F':
        i = int(p[1])
        if i & AUX:
            continue
        cli[i] = dict(start=int(p[3]), end=int(p[4]), decoded=int(p[5]), ui=int(p[6]))
    elif p[0] == 'P':
        pres[int(p[1])] = dict(frame=int(p[2]), hand=int(p[3]), refresh=int(p[4]),
                               hand_at=int(p[5]) if len(p) > 5 else 0)
    elif p[0] == 'S':
        shown[int(p[1])] = int(p[2])

ids = sorted(set(srv) & set(cli))
skip = len(ids) // 20  # the start: connecting, the app coming up
ids = ids[skip:]
off = min(cli[i]['start'] - srv[i]['sent'] for i in ids)
first_present = {}
for n in sorted(pres):
    first_present.setdefault(pres[n]['frame'], n)

STAGES = ['wait', 'encode', 'to send', 'send', 'network', 'receive', 'decode', 'to ui', 'to present', 'to screen']


def stages(i):
    s, c = srv[i], cli[i]
    d = {
        'wait': s['copied'] - s['drawn'],
        'encode': s['encoded'] - s['copied'],
        'to send': s['sending'] - s['encoded'],
        'send': s['sent'] - s['sending'],
        'network': c['start'] - s['sent'] - off,
        'receive': c['end'] - c['start'],
        'decode': c['decoded'] - c['end'],
        'to ui': c['ui'] - c['decoded'],
    }
    n = first_present.get(i)
    if n is not None:
        d['to present'] = pres[n]['hand'] - c['ui']
        if shown.get(n):
            d['to screen'] = shown[n] - pres[n]['hand']
    return d


per = {i: stages(i) for i in ids}
ms = lambda ns: ns / 1e6
print(f'{len(ids)} frames joined (first {skip} skipped), server->client offset {ms(off):.1f} ms')
print('stage        p50    p95    p99    max  (ms)')
med = {}
for st in STAGES:
    v = sorted(per[i][st] for i in ids if st in per[i])
    if not v:
        continue
    med[st] = v[len(v) // 2]
    q = lambda f: ms(v[min(len(v) - 1, int(len(v) * f))])
    print(f'{st:11s} {q(.5):6.1f} {q(.95):6.1f} {q(.99):6.1f} {ms(v[-1]):6.1f}')

# cadences: drawn (content), sent, arrived at the UI, screen
def steps(xs):
    xs = sorted(xs)
    return [b - a for a, b in zip(xs, xs[1:])]
P = 1e9 / 60
for name, xs in [('drawn', [srv[i]['drawn'] for i in ids]), ('sent', [srv[i]['sent'] for i in ids]),
                 ('client start', [cli[i]['start'] for i in ids]), ('client ui', [cli[i]['ui'] for i in ids])]:
    st = steps(xs)
    long = sum(1 for x in st if x > 1.5 * P)
    print(f'{name:12s} steps p50 {ms(median(st)):.1f} max {ms(max(st)):.1f} ms, {long} longer than 1.5 periods')
# the UI thread's wakes: hand-over against the one asked for (P lines with hand_at)
wl = sorted(p['hand'] - p['hand_at'] for p in pres.values() if p['hand_at'] and p['hand'] >= p['hand_at'])
if wl:
    q = lambda f: ms(wl[min(len(wl) - 1, int(len(wl) * f))])
    dropped_late = [p['hand'] - p['hand_at'] for n, p in pres.items() if shown.get(n) == 0 and p['hand_at']]
    print(f'hand-over late p50 {q(.5):.2f} p95 {q(.95):.2f} p99 {q(.99):.2f} max {ms(wl[-1]):.2f} ms; '
          f'dropped presents {len(dropped_late)}, late p50 '
          f'{ms(sorted(dropped_late)[len(dropped_late) // 2]) if dropped_late else 0:.2f} ms')
never = [i for i in ids if i not in first_present]
print(f'frames never presented (replaced before their hand-over): {len(never)}')

# the jerks: a refresh whose screen time comes > 1.5 periods after the last
# one shown; the frame shown after it: its stages against their medians
sc = sorted((t, n) for n, t in shown.items() if t and pres.get(n, {}).get('frame') in per)
jerks = []
for (t0, n0), (t1, n1) in zip(sc, sc[1:]):
    if t1 - t0 > 1.5 * P:
        f0, f1 = pres[n0]['frame'], pres[n1]['frame']
        jerks.append((t1 - t0, f0, f1))
print(f'\nscreen: {len(sc)} presents shown, {len(jerks)} refreshes left with the old picture (jerks)')
cause = {}
for gap, f0, f1 in jerks:
    d = per[f1]
    excess = {st: d[st] - med[st] for st in d if st in med}
    worst = max(excess, key=excess.get)
    # a frame between them that never got presented: replaced
    between = [i for i in ids if f0 < i < f1]
    drawn_step = srv[f1]['drawn'] - srv[f0]['drawn']
    if drawn_step > 1.5 * P and not between:
        why = 'server: no content (drawn step %.0f ms)' % ms(drawn_step)
    else:
        why = worst
    cause[why.split(' (')[0]] = cause.get(why.split(' (')[0], 0) + 1
    print(f'  gap {ms(gap):5.1f} ms  frames {f0}->{f1}  between {len(between)}  drawn step {ms(drawn_step):5.1f}  '
          f'most over usual: {worst} +{ms(excess[worst]):.1f} ms  | ' +
          ' '.join(f'{st}={ms(d[st]):.1f}' for st in STAGES if st in d))
print('\ncauses:', cause)
