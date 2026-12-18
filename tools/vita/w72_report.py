#!/usr/bin/env python3
# Waves 72-74: reads the [pmu], [ftz] / [ab] and [gpu] lines of a boot.log and averages them by view weight.
# Usage: python3 tools/vita/w72_report.py <boot.log> [heavy_draws=550]
# [pmu] lines cover ~4 s of drawn frames; each one is given the draw count of the [prof] windows nearest in time.
import re, sys, statistics as st
from collections import defaultdict

def t2s(t):
    m, s = t.split(':')
    return int(m) * 60 + float(s)

path = sys.argv[1]
heavy = int(sys.argv[2]) if len(sys.argv) > 2 else 550
prof, gpu, pmu, ftz = [], [], [], []
ab = 'flush-to-zero'  # what the A/B lines compare
keep = []
for l in open(path, errors='replace'):
    if not l[:1].isdigit() or ' ' not in l:
        continue
    ts, body = l.rstrip('\n').split(' ', 1)
    try:
        t = t2s(ts)
    except ValueError:
        continue
    if body.startswith('[prof]'):
        m = re.search(r'ren=([\d.]+) fps.*?\| ren=([\d.]+)ms \| draws=(\d+)', body)
        if m:
            prof.append([t, float(m[1]), float(m[2]), int(m[3]), 0])
    elif body.startswith('[speed]') and prof:
        m = re.search(r'core1=(\d+)% busy', body)
        if m:
            prof[-1][4] = int(m[1])  # (logged after the [gpu] line of the same window)
    elif body.startswith('[gpu] busy'):
        m = re.search(r'busy ([\d.]+) ms per drawn frame \(min ([\d.]+), median ([\d.]+), 95% under ([\d.]+), max ([\d.]+)\) \| vertices ([\d.]+) ms, pixels ([\d.]+)', body)
        if m:
            gpu.append((t, [float(x) for x in m.groups()]))
    elif body.startswith(('[ftz] display pass', '[ab] chunk_native display pass', '[ab] ginja_native display pass',
                          '[ab] light_loops display pass')):
        if body.startswith('[ab]'):
            ab = body.split()[1]
        m = re.search(r'off ([\d.]+) ms, on ([\d.]+) ms, on-off ([+-][\d.]+) ms \(\+/- ([\d.]+), (\d+) groups\)', body)
        if m:
            ftz.append((t, float(m[1]), float(m[2]), float(m[3]), float(m[4]), int(m[5])))
    elif re.match(r'\[pmu\] (logic|display|disp|main)', body):
        name, rest = body[6:].split(': ', 1)
        v = {}
        m = re.search(r'([\d.]+) Mcycles/f, ipc ([\d.]+)', rest)
        v['Mcyc/f'], v['ipc'] = float(m[1]), float(m[2])
        for k, x in re.findall(r' (\w+) ([\d.]+)(?:%|/k)', rest):
            v[k] = float(x)
        pmu.append((t, name, v))
    elif body.startswith(('[pmu]', '[ftz]', '[gpu]', '[replay]', '[ab]', '[clock]', '[cores]')) and len(keep) < 80 and 'drawn frames,' not in body:
        keep.append(f'{ts} {body}')

print('\n'.join(keep))
if not prof:
    sys.exit('no [prof] line: not a measure log')

def draws_at(t, span=4.5):
    near = [d for (pt, _, _, d, _) in prof if -span <= pt - t <= 2.0]
    return st.mean(near) if near else None

def group(d):
    if d is None:
        return None
    return 'heavy' if d >= heavy else 'medium' if d >= 300 else 'light'

print(f'\n== GPU (real) against Core 0 submission ({len(gpu)} windows)')
g = defaultdict(list)
for t, v in gpu:
    p = min(prof, key=lambda r: abs(r[0] - t))
    g[group(p[3])].append((v, p))
    # When Core 1 is not the limit, frames queue up and "busy" contains the wait for a free screen
    # buffer (up to 33 ms). Only the Core 1-bound windows give the GPU's own time.
    if p[4] >= 95 and p[1] > 20:
        g['C1>=95%'].append((v, p))
for k in ('C1>=95%', 'heavy', 'medium', 'light'):
    if g[k]:
        a = [st.mean(x[0][i] for x in g[k]) for i in range(7)]
        print(f'{k:7s} n={len(g[k]):3d} | GPU busy {a[0]:5.2f} ms (min {a[1]:.2f}, median {a[2]:.2f}, 95% {a[3]:.2f}) vertices {a[5]:.2f} pixels {a[6]:.2f} | Core 0 {st.mean(x[1][2] for x in g[k]):5.2f} ms | {st.mean(x[1][1] for x in g[k]):.1f} fps')

print(f'\n== A/B of {ab}, display pass ({len(ftz)} windows; negative = on is faster)')
g = defaultdict(list)
for r in ftz:
    g[group(draws_at(r[0]))].append(r)
for k in ('heavy', 'medium', 'light'):
    if g[k]:
        n = sum(r[5] for r in g[k])
        mean = sum(r[3] * r[5] for r in g[k]) / n
        err = (sum((r[4] * r[5]) ** 2 for r in g[k]) ** 0.5) / n
        off = sum(r[1] * r[5] for r in g[k]) / n
        print(f'{k:7s} {n:4d} groups | off {off:5.2f} ms | on-off {mean:+.3f} ms +/- {err:.3f} ({100 * mean / off:+.2f}%)')

print('\n== Cortex-A9 counters on Core 1 (stalls in % of cycles, events per 1000 instructions)')
g = defaultdict(list)
for t, name, v in pmu:
    g[(group(draws_at(t)), name)].append(v)
cols = ['Mcyc/f', 'ipc', 'icstall', 'dcstall', 'tlbstall', 'wrstall', 'nodispatch', 'empty', 'icmiss', 'dcmiss', 'dcaccess', 'mispred', 'branch', 'evict', 'fpu', 'neon', 'dmbstall']
for k in ('heavy', 'medium', 'light'):
    rows = [(n, r) for (gk, n), r in g.items() if gk == k]
    if not rows:
        continue
    print(f'-- {k} views ({heavy}+ draws)' if k == 'heavy' else f'-- {k} views')
    print(f"{'':15s} {'n':>3s} " + ' '.join(f'{c:>10s}' for c in cols))
    for name, r in rows:
        w = [x['Mcyc/f'] for x in r]
        print(f'{name:15s} {len(r):3d} ' + ' '.join(
            f"{(st.mean(w) if c == 'Mcyc/f' else sum(x.get(c, 0) * y for x, y in zip(r, w)) / sum(w)):10.2f}" for c in cols))
if not pmu:
    print('no [pmu] region line: VPK without the plugin, or the plugin did not load (see the lines at the top)')
