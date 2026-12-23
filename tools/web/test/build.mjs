// node build.mjs <jobs>: engine.js outside a browser, from the work folder of a native run (sa2b_vita_installer_cli with
// SA2B_KEEP_WORK=1) in build/web/ref; compares every file it makes with that run's.
//   NOCOMPILE=1: the objects come from the native run (seconds instead of minutes); CRASH=n: the first n compiles crash
import { Worker, isMainThread, parentPort } from "node:worker_threads";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
const site = "../site/";
if (!isMainThread) {
    const { serve } = await import(site + "tool-worker.js"), handle = serve((m, t) => parentPort.postMessage(m, t));
    parentPort.on("message", handle);
} else {
    process.chdir(path.join(path.dirname(fileURLToPath(import.meta.url)), "../../../build/web"));
    const { build } = await import(site + "engine.js"), rd = p => new Uint8Array(fs.readFileSync(p)), K = "../kit/common", W = "ref/work", R = "ref/ready/";
    const kit = new Map(), all = (d, r = "") => { for (const e of fs.readdirSync(d + "/" + r, { withFileTypes: true })) e.isDirectory() ? e.name !== "licenses" && all(d, r + e.name + "/") : kit.set(r + e.name, rd(d + "/" + r + e.name)); };
    all(K);
    const where = { clang: "llvm-build/bin/clang-23", "arm-vita-eabi-ld": "binutils/ld/ld-new", "arm-vita-eabi-objcopy": "binutils/binutils/objcopy", "arm-vita-eabi-strip": "binutils/binutils/strip-new", "vita-elf-create": "vitatools/vita-elf-create.wasm", "vita-make-fself": "vitatools/vita-make-fself.wasm", "vita-pack-vpk": "vitatools/vita-pack-vpk.wasm" };
    const programs = {};
    for (const k in where) programs[k] = await WebAssembly.compile(rd(where[k]));
    let crash = +(process.env.CRASH ?? 0);
    const workers = Array.from({ length: +process.argv[2] || 4 }, () => {
        const w = new Worker(new URL(import.meta.url)), wait = new Map();
        let id = 0;
        w.on("message", m => { wait.get(m.id)(m); wait.delete(m.id); });
        const send = m => new Promise(ok => { m.id = ++id; wait.set(id, ok); w.postMessage(m); });
        send({ init: { programs, kit } });
        return {
            end: () => w.terminate(),
            run: async (steps, files, take) => {
                const o = steps[0].at(-1), compile = steps[0][0] === "clang" && o.startsWith("obj/");
                if (compile && crash > 0) return crash--, { failed: "clang (-1)", crashed: true, out: "as if memory ran out" };
                return compile && process.env.NOCOMPILE ? { files: new Map([[o, rd(W + "/" + o)]]), memory: 0 } : send({ steps, files, take });
            },
        };
    });
    const folder = n => new Map(fs.readdirSync(`${W}/${n}`).map(f => [f, rd(`${W}/${n}/${f}`)])), t0 = performance.now();
    const log = l => console.log(((performance.now() - t0) / 1000).toFixed(1).padStart(7), "s ", l);
    try {
        const r = await build({ pool: { workers }, kit, gen: folder("gen"), art: folder("art"), log, on() {} });
        const bad = [...r.modules].filter(([n, d]) => !Buffer.from(d).equals(fs.readFileSync(R + "modules_play/" + n))).map(([n]) => n);
        log(`${r.modules.size} modules, ${bad.length} different from the native run ${bad.slice(0, 5)}; ${r.same} of ${r.checked} fingerprints right`);
    } catch (e) {
        log("FAILED " + e.message + "\n" + (e.log ?? e.stack).slice(0, 1500));
        process.exitCode = 1;
    }
    for (const w of workers) w.end();
}
