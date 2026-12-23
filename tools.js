// The bundled programs (the compiler, the linker, the Vita tools) and the kit, downloaded and unpacked; the
// workers that run them.
import { unpack } from "./pack.js";

export class LoadError extends Error {}

// bin/files.json: {version, files: {name: [packed size, short hash]}}, made by tools/web/build_site.sh
export async function loadTools(on) {
    const get = async (path) => {
        const r = await fetch(path).catch(e => { throw new LoadError(String(e)); });
        if (!r.ok) throw new LoadError(`${path}: ${r.status}`);
        return r;
    };
    const { version, files } = await (await get("bin/files.json")).json();
    const total = Object.values(files).reduce((a, [n]) => a + n, 0);
    let got = 0;
    const stream = async name => {
        const r = await get(`bin/${name}.bin?${files[name][1]}`);
        const count = new TransformStream({ transform(c, out) { on((got += c.length) / total, got, total); out.enqueue(c); } });
        return r.body.pipeThrough(count).pipeThrough(new DecompressionStream("gzip"));
    };
    const programs = {};
    let kit;
    await Promise.all(Object.keys(files).map(async name => {
        if (name === "kit") kit = unpack(new Uint8Array(await new Response(await stream(name)).arrayBuffer()));
        else programs[name] = await WebAssembly.compileStreaming(new Response(await stream(name), { headers: { "Content-Type": "application/wasm" } }));
    }));
    return { version, programs, kit };
}
export const discModule = () => WebAssembly.compileStreaming(fetch("disc.wasm"));

// How many compilers at once: each takes up to 530 MB.
export function poolSize() {
    const cores = navigator.hardwareConcurrency || 4, gb = navigator.deviceMemory || 8;
    return Math.max(1, Math.min(8, cores - 1, Math.floor(gb * 0.75)));
}

export class Pool {
    constructor(programs, kit, n) {
        // (the libraries are only needed once everything is compiled: until then, each worker's copy would be a waste)
        this.later = new Map([...kit].filter(([p]) => /^(lib|ours)\//.test(p)));
        const first = new Map([...kit].filter(([p]) => !this.later.has(p)));
        this.workers = Array.from({ length: n }, () => this.#start({ programs, kit: first }));
    }
    #start(init) {
        const w = new Worker(new URL("./tool-worker.js", import.meta.url), { type: "module" }), wait = new Map();
        let id = 0;
        const send = m => new Promise((ok, no) => { m.id = ++id; wait.set(id, [ok, no]); w.postMessage(m); });
        w.onmessage = ({ data }) => { wait.get(data.id)[0](data); wait.delete(data.id); };
        w.onerror = e => {
            e.preventDefault?.();
            for (const [ok] of wait.values()) ok({ failed: "worker", crashed: true, out: e.message ?? "" });
            wait.clear();
        };
        send({ init });
        return { run: (steps, files, take) => send({ steps, files, take }), add: kit => send({ add: kit }), end: () => w.terminate() };
    }
    async libraries() {
        await Promise.all(this.workers.map(w => w.add(this.later)));
    }
    end() { for (const w of this.workers) w.end(); }
}
