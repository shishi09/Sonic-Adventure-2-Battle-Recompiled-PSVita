# Wave 64: compare two input_replay runs (measure boot.log vs play boot_play.log) window by window,
# aligned by game step (the [replay] step anchors), not by wall time.
# Usage: python3 tools/vita/replay_ab.py <boot_a.log> <boot_b.log>   (edit the skip list for suspends)
import re, sys, statistics as st
def t2s(t):
    m, s = t.split(':'); return int(m) * 60 + float(s)
def load(p, skip=()):
    L = open(p, errors='replace').read().splitlines()
    anchors = []; rows = []; on = False
    for l in L:
        t = l.split()[0] if l[:1].isdigit() else None
        if '[replay] replay starts' in l: anchors.append((t2s(t), 0)); on = True
        m = re.search(r'\[replay\] step (\d+)/', l)
        if m: anchors.append((t2s(t), int(m[1])))
        m = re.search(r'replay ends .* after (\d+) of', l)
        if m: anchors.append((t2s(t), int(m[1]))); on = False
        if not on: continue
        if '[prof]' in l:
            m = re.search(r'(\d+)f: wall=([\d.]+)ms/f \(ren=([\d.]+) fps.*?prep=([\d.]+)ms \| ren=([\d.]+)ms \| draws=(\d+)', l)
            if m: rows.append(dict(ts=t2s(t), n=int(m[1]), fps=float(m[3]), prep=float(m[4]), gpu=float(m[5]), draws=int(m[6])))
        if '[speed]' in l and rows:
            m = re.search(r'logic=(\d+)%.*?core1=(\d+)% busy \| per gx: logic~([\d.]+) disp=([\d.]+) \(([\d.]+) per drawn\) irq=([\d.]+)', l)
            if m: rows[-1].update(c1=int(m[2]), lg=float(m[3]), dd=float(m[5]), irq=float(m[6]))
    def step(ts):
        for (t0, s0), (t1, s1) in zip(anchors, anchors[1:]):
            if t0 <= ts <= t1: return s0 + (s1 - s0) * (ts - t0) / (t1 - t0)
        return None
    out = []
    for r in rows:
        r['step'] = step(r['ts'])
        if r['step'] is None or 'dd' not in r: continue
        if any(a <= r['ts'] <= b for a, b in skip): continue
        out.append(r)
    return out
A = load(sys.argv[1], skip=[(t2s('03:27'), t2s('03:45'))])  # measure: suspend at 03:31
B = load(sys.argv[2])
pairs = []
for a in A:
    b = min(B, key=lambda r: abs(r['step'] - a['step']))
    if abs(b['step'] - a['step']) <= 60 and abs(a['draws'] - b['draws']) <= 40: pairs.append((a, b))
print('pairs', len(pairs), 'of', len(A), len(B))
def summ(sel, name):
    if not sel: return
    f = lambda k, i: st.mean(p[i][k] for p in sel)
    print(f"{name:22s} n={len(sel):2d} | fps {f('fps',0):5.2f} -> {f('fps',1):5.2f} ({(f('fps',1)/f('fps',0)-1)*100:+.1f}%) | disp/drawn {f('dd',0):5.2f} -> {f('dd',1):5.2f} ({(f('dd',1)/f('dd',0)-1)*100:+.1f}%) | logic {f('lg',0):4.2f} -> {f('lg',1):4.2f} ({(f('lg',1)/f('lg',0)-1)*100:+.1f}%) | Core2 prep {f('prep',0):5.2f} -> {f('prep',1):5.2f} | gpu {f('gpu',0):5.2f} -> {f('gpu',1):5.2f}")
summ(pairs, 'all')
summ([p for p in pairs if p[0]['draws'] >= 550], 'heavy >=550 draws')
summ([p for p in pairs if p[0]['c1'] >= 95], 'Core 1 >=95% busy')
summ([p for p in pairs if p[0]['draws'] < 400], 'light <400 draws')
for nm, R in (('measure', A), ('play', B)):
    fps = [r['fps'] for r in R]; h = [r['fps'] for r in R if r['draws'] >= 550]
    print(f"{nm:8s} windows {len(fps)}: avg {st.mean(fps):.2f}, >=29.5: {sum(x>=29.5 for x in fps)} | heavy n={len(h)} avg {st.mean(h):.2f} min {min(h)}")
print('\nCore1-bound windows (meas c1>=95):')
for a, b in pairs:
    if a['c1'] >= 95:
        print(f"step {a['step']:6.0f} draws {a['draws']}/{b['draws']} fps {a['fps']:4.1f}/{b['fps']:4.1f} disp {a['dd']:5.2f}/{b['dd']:5.2f} logic {a['lg']:4.2f}/{b['lg']:4.2f}")
