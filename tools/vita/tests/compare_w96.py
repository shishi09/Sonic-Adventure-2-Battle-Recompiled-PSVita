"""Wave 96: same triangles, same place, same colours with merge_lit = 0 and 1 (files from test_w91.cpp)."""
import struct, sys
REC = struct.Struct('<3I27f')
a, b = (open(p, 'rb').read() for p in sys.argv[1:3])
def frames(d):
    o = 0
    while o < len(d):
        n, = struct.unpack_from('<I', d, o); o += 4
        yield [REC.unpack_from(d, o + i * REC.size) for i in range(n)]
        o += n * REC.size
key = lambda r: (r[0], r[1], r[2]) + tuple(r[3 + 9 * v + k] for v in range(3) for k in (3, 4))
fr = tris = 0; posmax = colmax = 0.0
for fa, fb in zip(frames(a), frames(b), strict=True):
    assert len(fa) == len(fb), ('triangle count', fr, len(fa), len(fb))
    ga, gb = {}, {}
    for r in fa: ga.setdefault(key(r), []).append(r)
    for r in fb: gb.setdefault(key(r), []).append(r)
    assert ga.keys() == gb.keys(), ('different triangles', fr)
    for k, xs in ga.items():
        ys = gb[k]
        assert len(xs) == len(ys), ('drawn a different number of times', fr, k[:3])
        for x in xs:  # the same list drawn twice: pair by place, then colour
            y = min(ys, key=lambda r: sum(abs(r[i] - x[i]) for i in (3, 4, 5, 12, 13, 14))
                    + 0.01 * sum(abs(r[i] - x[i]) for i in (8, 9, 10, 17, 18, 19, 26, 27, 28)))
            ys.remove(y)
            for v in range(3):
                p, q = x[3 + 9 * v:12 + 9 * v], y[3 + 9 * v:12 + 9 * v]
                posmax = max(posmax, *(abs(i - j) for i, j in zip(p[:3], q[:3])))
                colmax = max(colmax, *(abs(i - j) for i, j in zip(p[5:], q[5:])))
    fr += 1; tris += len(fa)
print(f'{fr} frames, {tris} triangles: largest difference position {posmax:.2g}, colour {colmax * 255:.2f}/255')
assert fr and posmax < 1e-3 and colmax * 255 < 3  # 8-bit colours, and 8-bit normals where a small list used float ones
