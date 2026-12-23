// The prepared game, kept by the browser for this page alone, so that a closed tab doesn't cost the wait again.
import { pack, unpack } from "./pack.js";

const folder = async create => (await navigator.storage.getDirectory()).getDirectoryHandle("ready", { create });
const discOf = f => [f.name, f.size, f.lastModified].join("|");

export async function saveReady(file, version, r) {
    try {
        const d = await folder(true), files = new Map([["vpk", r.vpk], ...r.modules]);
        const put = async (name, parts) => { const w = await (await d.getFileHandle(name, { create: true })).createWritable(); for (const p of parts) await w.write(p); await w.close(); };
        await d.removeEntry("made.json").catch(() => {});
        await put("files.bin", pack(files));
        await put("made.json", [JSON.stringify({ version, disc: discOf(file), name: file.name })]);
        return true;
    } catch {
        return false;  // (a private window, no room: it stays in memory)
    }
}
const made = async d => JSON.parse(await (await (await d.getFileHandle("made.json")).getFile()).text());
// The name of the disc a game is kept for, or null.
export const keptFor = async () => { try { return (await made(await folder(false))).name; } catch { return null; } };
export async function loadReady(file, version) {
    try {
        const d = await folder(false), m = await made(d);
        if (m.version !== version || m.disc !== discOf(file)) return null;
        const files = unpack(new Uint8Array(await (await (await d.getFileHandle("files.bin")).getFile()).arrayBuffer())), vpk = files.get("vpk");
        files.delete("vpk");
        return { vpk, modules: files };
    } catch {
        return null;
    }
}
export async function dropAll() {
    const store = await navigator.storage.getDirectory();
    for (const n of ["ready", "sa2b_vita.zip"]) await store.removeEntry(n, { recursive: true }).catch(() => {});
}
export const dropZip = async () => (await navigator.storage.getDirectory()).removeEntry("sa2b_vita.zip").catch(() => {});
