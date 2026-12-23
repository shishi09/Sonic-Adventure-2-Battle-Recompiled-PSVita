// The page's worker for the disc: looks at the file the player chose, then does steps 1 to 3 (check the disc,
// read the program, translate it) with the installer's own code, src/installer/web.cpp.
//   {look: file, disc}                          -> {id, size} or {error: "unknown" | "wii" | "damaged" | "truncated"}
//   {file, disc, translate, kit, french}        -> {step, frac, detail}..., then {gen, art, sha1, note} or {error, log}
import { run, FileSystem, SourceFile } from "./wasi.js";
import { openDisc } from "./disc.js";
import { fileReader } from "./file-reader.js";

const dec = new TextDecoder();
onmessage = ({ data: m }) => {
    let image;
    try {
        const file = m.look ?? m.file;
        image = openDisc(m.disc, file.size, fileReader(file));
        if (m.look) {
            const head = new Uint8Array(6);
            image.read(0, head);
            return postMessage({ id: String.fromCharCode(...head), size: image.size });
        }
    } catch (e) {
        return postMessage({ error: e.message, log: String(e.stack ?? e) });
    }
    const fs = new FileSystem();
    for (const [p, d] of m.kit) fs.put(p, d);
    fs.put("disc.iso", new SourceFile(image.size, image.read));
    let last = 0;
    const r = run(m.translate, ["web", m.french ? "fr" : "en"], fs, memory => ({
        progress(step, frac, p, n) {
            const now = performance.now();
            if (now - last < 100 && frac > 0) return;
            last = now;
            postMessage({ step, frac, detail: dec.decode(memory().slice(p, p + n)) });
        },
    }));
    const text = p => dec.decode(fs.get(p) ?? new Uint8Array(0));
    const result = Object.fromEntries(text("result.txt").split("\n").filter(Boolean).map(l => [l.slice(0, l.indexOf("=")), l.slice(l.indexOf("=") + 1)]));
    const log = text("installer.log") + r.out;
    if (r.code !== 0) return postMessage({ error: result.error || "crash", log });
    const take = d => new Map(fs.list(d).map(n => { const b = fs.get(d + "/" + n).slice(); fs.remove(d + "/" + n); return [n, b]; }));
    const gen = take("work/gen"), art = take("work/art");
    postMessage({ gen, art, sha1: result.sha1, note: result.note, log, memory: r.memory }, [...gen.values(), ...art.values()].map(b => b.buffer));
};
