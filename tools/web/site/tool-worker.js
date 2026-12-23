// One of the page's workers: runs the bundled programs, one after another, on files it is given. Each run
// starts from the kit's files (headers, libraries, settings) and leaves nothing behind.
import { run, FileSystem } from "./wasi.js";

let programs, kit;
const scope = globalThis;

export function serve(post) {
    return async ({ id, init, add, steps, files, take }) => {
        if (init) {
            programs = init.programs, kit = init.kit;
            return post({ id });
        }
        if (add) {
            for (const [p, d] of add) kit.set(p, d);
            return post({ id });
        }
        const fs = new FileSystem();
        for (const [p, d] of kit) fs.put(p, d);
        for (const d of ["gen", "obj", "mod", "suprx", "art"]) fs.mkdir(d);
        for (const [p, d] of files) fs.put(p, d);
        let memory = 0, out = "";
        for (const [name, ...args] of steps) {
            const r = run(programs[name], [name, ...args], fs);
            memory = Math.max(memory, r.memory), out = r.out;
            if (r.code !== 0) return post({ id, failed: `${name} (${r.code})`, crashed: r.code === -1, out: r.out, memory });
        }
        // (copies: exactly the bytes, ready to be handed over)
        const result = new Map(take.map(p => { const b = fs.get(p); return [p, b ? b.slice() : null]; }));
        for (const [p, b] of result) if (!b) return post({ id, failed: `${steps.at(-1)[0]}: ${p}`, out, memory });
        post({ id, files: result, out, memory }, [...result.values()].map(b => b.buffer));
    };
}

if (scope.postMessage && scope.WorkerGlobalScope) {
    const handle = serve((m, t) => scope.postMessage(m, t ?? []));
    scope.onmessage = e => handle(e.data);
}
