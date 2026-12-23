#!/usr/bin/env python3
"""Records what a tested build looks like, so that the installer can tell a player's build is the same:

    SA2B_KEEP_WORK=1 installer_cli <kit> <disc> <folder>      (then test that build on a console)
    make_expected.py <folder>/work > tools/installer/kit/expected.txt
"""
import hashlib, os, struct, sys


def velf_sha1(path):  # as velfSha1 in src/installer/engine.cpp: only what the console loads
    b = open(path, "rb").read()
    ph, n = struct.unpack_from("<I", b, 28)[0], struct.unpack_from("<H", b, 44)[0]
    h = hashlib.sha1()
    for i in range(n):
        at, size = struct.unpack_from("<I", b, ph + 32 * i + 4)[0], struct.unpack_from("<I", b, ph + 32 * i + 16)[0]
        h.update(b[ph + 32 * i:ph + 32 * i + 32] + b[at:at + size])
    return h.hexdigest()


work = sys.argv[1]
print("eboot", velf_sha1(os.path.join(work, "sa2b_vita.velf")))
for f in sorted(os.listdir(os.path.join(work, "mod"))):
    if f.endswith(".velf"):
        print(f[:-5], velf_sha1(os.path.join(work, "mod", f)))
