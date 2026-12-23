// node zip.mjs <disc.wasm> <disc image> <folder of .suprx> <vpk> <out.zip>: copy-worker.js's .zip, outside a browser
import fs from "node:fs";
import path from "node:path";
const [wasm, disc, mods, vpk, out] = process.argv.slice(2), rd = p => new Uint8Array(fs.readFileSync(p));
const fd = fs.openSync(disc), zip = fs.openSync(out, "w+");
globalThis.FileReaderSync = class { readAsArrayBuffer({ at, end }) { const b = new Uint8Array(Math.max(0, Math.min(end, file.size) - at)); fs.readSync(fd, b, 0, b.length, at); return b.buffer; } };
const file = { size: fs.fstatSync(fd).size, slice: (at, end) => ({ at, end }) };
const handle = { truncate: n => fs.ftruncateSync(zip, n), write: (b, { at }) => fs.writeSync(zip, b, 0, b.length, at), flush() {}, close: () => fs.closeSync(zip) };
Object.defineProperty(globalThis, "navigator", { value: { storage: { getDirectory: async () => ({ getFileHandle: async () => ({ createSyncAccessHandle: async () => handle }) }) } } });
globalThis.postMessage = m => { if (m.done || m.error || m.cancelled) console.log(JSON.stringify(m)), process.exit(m.done ? 0 : 1); };
globalThis.onmessage = null;  // (a worker has it already)
await import("../site/copy-worker.js");
globalThis.onmessage({ data: { root: null, file, disc: new WebAssembly.Module(rd(wasm)), modules: new Map(fs.readdirSync(mods).map(n => [n, rd(path.join(mods, n))])), vpk: rd(vpk) } });
