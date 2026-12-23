// The page's worker that puts the game on the Vita's card, or in one .zip for browsers that cannot write to a
// folder. The disc goes there as a plain .iso, unpacked on the way when it was a .rvz.
//   {root: folder or null, file, disc: module, modules: Map, vpk}  -> {frac, what, name}..., then {done, copied, already, zip} or {error}
//   "cancel"
// Every file is read back and compared; one that is already there, identical, is left alone.
import { openDisc } from "./disc.js";
import { fileReader } from "./file-reader.js";

const kChunk = 4 << 20;
let cancelled = false, done = 0, total = 1, last = 0;
class Stop extends Error {}
const say = (what, name) => {
    if (cancelled) throw new Stop();
    const now = performance.now();
    if (now - last < 80) return;
    last = now;
    postMessage({ frac: done / total, what, name });
};

const equal = (a, b) => {
    if (a.length !== b.length) return false;
    const n = a.length >> 2;
    if (a.byteOffset & 3 || b.byteOffset & 3) return a.every((x, i) => x === b[i]);
    const x = new Uint32Array(a.buffer, a.byteOffset, n), y = new Uint32Array(b.buffer, b.byteOffset, n);
    for (let i = 0; i < n; i++) if (x[i] !== y[i]) return false;
    for (let i = n * 4; i < a.length; i++) if (a[i] !== b[i]) return false;
    return true;
};

const inMemory = data => ({ size: data.length, read: (at, dst) => { const b = data.subarray(at, at + dst.length); dst.set(b); return b.length; } });
const jobsOf = m => [
    ...[...m.modules].sort(([a], [b]) => a < b ? -1 : 1).map(([n, d]) => ({ dir: ["data", "sa2b", "modules_play"], name: n, src: inMemory(d) })),
    { dir: ["downloads"], name: "sa2b_vita_play.vpk", src: inMemory(m.vpk) },
    { dir: ["data", "sa2b"], name: "sa2b_usa.iso", src: openDisc(m.disc, m.file.size, fileReader(m.file)) },
];
const piece = new Uint8Array(kChunk);
const take = (src, at) => {
    const want = Math.min(kChunk, src.size - at), b = piece.subarray(0, want);
    if (src.read(at, b) !== want) throw new Error("source");
    return b;
};

async function sameAs(handle, src, what, name) {
    const f = await handle.getFile();
    if (f.size !== src.size) return false;
    for (let at = 0; at < src.size; at += kChunk) {
        const there = new Uint8Array(await f.slice(at, at + kChunk).arrayBuffer());
        if (!equal(there, take(src, at))) return false;
        done += there.length, say(what, name);
    }
    return true;
}

async function toFolder(m) {
    const jobs = jobsOf(m);
    total = jobs.reduce((a, j) => a + 2 * j.src.size, 0);
    const folder = async path => { let d = m.root; for (const p of path) d = await d.getDirectoryHandle(p, { create: true }); return d; };
    await folder(["data", "sa2b", "saves"]);
    let copied = 0, already = 0;
    for (const j of jobs) {
        const dir = await folder(j.dir), start = done;
        const there = await dir.getFileHandle(j.name).catch(() => null);
        if (there) {
            if (await sameAs(there, j.src, "already", j.name)) { done = start + 2 * j.src.size, already++; continue; }
            await dir.removeEntry(j.name);  // (the browser writes beside it first: there may be no room for both)
        }
        for (let attempt = 0; ; attempt++) {
            done = start;
            const h = await dir.getFileHandle(j.name, { create: true }), w = await h.createWritable();
            try {
                for (let at = 0; at < j.src.size; at += kChunk) {
                    const b = take(j.src, at);
                    await w.write(b);
                    done += b.length, say("copy", j.name);
                }
                await w.close();
            } catch (e) {
                await w.abort().catch(() => {});
                await dir.removeEntry(j.name).catch(() => {});
                throw e;
            }
            await dir.removeEntry("._" + j.name).catch(() => {});  // (what macOS adds on such cards)
            if (await sameAs(h, j.src, "check", j.name)) break;
            if (attempt) throw Object.assign(new Error("different"), { file: j.name });
        }
        copied++;
    }
    return { copied, already };
}

const kCrc = Array.from({ length: 8 }, () => new Uint32Array(256));
for (let i = 0; i < 256; i++) { let c = i; for (let k = 0; k < 8; k++) c = c & 1 ? c >>> 1 ^ 0xEDB88320 : c >>> 1; kCrc[0][i] = c; }
for (let i = 0; i < 256; i++) for (let k = 1; k < 8; k++) kCrc[k][i] = kCrc[k - 1][i] >>> 8 ^ kCrc[0][kCrc[k - 1][i] & 255];
function crc32(c, b) {
    const [t0, t1, t2, t3, t4, t5, t6, t7] = kCrc;
    let i = 0;
    c = ~c;
    for (; i + 8 <= b.length; i += 8) {
        c ^= b[i] | b[i + 1] << 8 | b[i + 2] << 16 | b[i + 3] << 24;
        c = t7[c & 255] ^ t6[c >>> 8 & 255] ^ t5[c >>> 16 & 255] ^ t4[c >>> 24] ^ t3[b[i + 4]] ^ t2[b[i + 5]] ^ t1[b[i + 6]] ^ t0[b[i + 7]];
    }
    for (; i < b.length; i++) c = c >>> 8 ^ t0[(c ^ b[i]) & 255];
    return ~c >>> 0;
}

// The same files in the same folders, stored as they are, in a file of the browser's own that the page then offers.
async function toZip(m) {
    const jobs = jobsOf(m), enc = new TextEncoder();
    total = jobs.reduce((a, j) => a + j.src.size, 0);
    const store = await navigator.storage.getDirectory(), h = await store.getFileHandle("sa2b_vita.zip", { create: true });
    const out = await h.createSyncAccessHandle();
    let at = 0;
    const central = [];
    const header = (sig, extra, name, crc, size) => {
        const v = new DataView(new ArrayBuffer((extra ? 46 : 30) + name.length)), o = extra ? 2 : 0;
        v.setUint32(0, sig, true);
        if (extra) v.setUint16(4, 20, true);
        v.setUint16(4 + o, 20, true), v.setUint16(6 + o, 0x800, true), v.setUint16(12 + o, 0x5C21, true);  // (UTF-8; 2026-01-01)
        v.setUint32(14 + o, crc, true), v.setUint32(18 + o, size, true), v.setUint32(22 + o, size, true), v.setUint16(26 + o, name.length, true);
        if (extra) v.setUint32(42, extra.at, true);
        const b = new Uint8Array(v.buffer);
        b.set(name, extra ? 46 : 30);
        return b;
    };
    try {
        out.truncate(0);
        for (const j of jobs) {
            const name = enc.encode([...j.dir, j.name].join("/")), start = at;
            let crc = 0;
            at += 30 + name.length;
            for (let p = 0; p < j.src.size; p += kChunk) {
                const b = take(j.src, p);
                crc = crc32(crc, b), out.write(b, { at }), at += b.length;
                done += b.length, say("zip", j.name);
                await new Promise(ok => setTimeout(ok));  // (lets "cancel" in)
            }
            out.write(header(0x04034B50, null, name, crc, j.src.size), { at: start });
            central.push(header(0x02014B50, { at: start }, name, crc, j.src.size));
        }
        const first = at;
        for (const c of central) out.write(c, { at }), at += c.length;
        const end = new DataView(new ArrayBuffer(22));
        end.setUint32(0, 0x06054B50, true), end.setUint16(8, central.length, true), end.setUint16(10, central.length, true), end.setUint32(12, at - first, true), end.setUint32(16, first, true);
        out.write(new Uint8Array(end.buffer), { at });
        out.flush();
    } finally {
        out.close();
    }
    return { zip: true, copied: jobs.length, already: 0 };
}

onmessage = async ({ data: m }) => {
    if (m === "cancel") return void (cancelled = true);
    try {
        postMessage({ done: true, ...await (m.root ? toFolder(m) : toZip(m)) });
    } catch (e) {
        postMessage(e instanceof Stop ? { cancelled: true } : { error: e.name, message: e.message, file: e.file, log: String(e.stack ?? e) });
    }
};
