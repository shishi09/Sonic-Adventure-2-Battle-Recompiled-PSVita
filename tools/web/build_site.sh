#!/bin/bash
# Puts the web page together in build/web/site: static files only, any web server will do (GitHub Pages included).
# Needs what the other scripts of this folder build (see README.md) and the kit (tools/installer).
#   build_site.sh [out folder]
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd); B=$R/build/web; K=$R/build/kit/common; OUT=${1:-$B/site}
mkdir -p "$OUT"/{bin,fonts,licenses}
cp "$R"/tools/web/site/* "$OUT"/
cp "$B/disc.wasm" "$OUT/"
cp "$R/res/installer/icon.png" "$OUT/"; cp "$R"/res/installer/*.ttf "$OUT/fonts/"
cp "$K"/licenses/* "$OUT/licenses/"; cp "$R/tools/web/licenses/README.txt" "$OUT/licenses/README.txt"; cp "$R"/tools/web/licenses/*.txt "$OUT/licenses/"
rm -f "$OUT/licenses/SDL3.txt" "$OUT"/licenses/nod-*.txt  # (not used here)
# (what the licences of the linker and the Vita tools ask for: how they were built, given along with them)
python3 -I - "$R/tools/web" "$OUT/licenses/build-scripts.zip" <<'PY'
import os, sys, zipfile
root, out = sys.argv[1:]
files = sorted(os.path.relpath(os.path.join(d, f), root) for d, _, fs in os.walk(root) for f in fs if not f.startswith("."))
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for f in files:
        if f.split("/")[0] in ("site", "test", "licenses"): continue
        i = zipfile.ZipInfo("build-scripts/" + f, (2026, 1, 1, 0, 0, 0)); i.compress_type = zipfile.ZIP_DEFLATED
        i.external_attr = (0o755 if os.access(os.path.join(root, f), os.X_OK) else 0o644) << 16
        z.writestr(i, open(os.path.join(root, f), "rb").read())
PY
python3 -I - "$K" "$OUT/bin/kit.raw" <<'PY'
import json, os, struct, sys
root, out = sys.argv[1:]
files = sorted(os.path.relpath(os.path.join(d, f), root) for d, _, fs in os.walk(root) for f in fs)
files = [f for f in files if not f.startswith("licenses")]
data = [open(os.path.join(root, f), "rb").read() for f in files]
head = json.dumps([[f, len(d)] for f, d in zip(files, data)]).encode()
with open(out, "wb") as o:
    o.write(struct.pack("<I", len(head)) + head + b"".join(data))
PY
pack() { gzip -9nc "$2" > "$OUT/bin/$1.bin.new"; mv "$OUT/bin/$1.bin.new" "$OUT/bin/$1.bin"; }
pack clang "$B/llvm-build/bin/clang-23" &
pack translate "$B/translate.wasm" & pack kit "$OUT/bin/kit.raw" &
pack arm-vita-eabi-ld "$B/binutils/ld/ld-new" & pack arm-vita-eabi-objcopy "$B/binutils/binutils/objcopy" & pack arm-vita-eabi-strip "$B/binutils/binutils/strip-new" &
for t in vita-elf-create vita-make-fself vita-pack-vpk; do pack $t "$B/vitatools/$t.wasm" & done
wait; rm "$OUT/bin/kit.raw"
python3 -I - "$OUT/bin" "$K/kit.txt" <<'PY'
import glob, hashlib, json, os, sys
files = {}
for p in sorted(glob.glob(sys.argv[1] + "/*.bin")):
    b = open(p, "rb").read()
    files[os.path.basename(p)[:-4]] = [len(b), hashlib.sha256(b).hexdigest()[:12]]
version = dict(l.strip().split("=", 1) for l in open(sys.argv[2]) if "=" in l)["version"]
# (a kept result is only used again by the very same tools)
version += "-" + hashlib.sha256(json.dumps(files, sort_keys=True).encode()).hexdigest()[:8]
json.dump({"version": version, "files": files}, open(sys.argv[1] + "/files.json", "w"))
print(version, sum(n for n, _ in files.values()) >> 20, "MB to download")
PY
# nothing of the computer it was built on may be published: a tool's own source paths, for instance
bad=0
for f in $(find "$OUT" -type f); do  # (not grep -q: it stops reading early, and pipefail takes that for a failure)
    if { case $f in *.bin) gunzip -c "$f" ;; *.zip) unzip -p "$f" ;; *) cat "$f" ;; esac; } | LC_ALL=C grep -aF "$HOME" > /dev/null; then echo "$f holds paths of this computer ($HOME)" >&2; bad=1; fi
done
[ $bad = 0 ]
du -sh "$OUT"
