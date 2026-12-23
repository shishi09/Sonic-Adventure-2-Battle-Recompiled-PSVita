// What src/installer/engine.cpp does from step 4 on, for the web page: compiles the translated program, links the
// 94 modules and the program, makes the .vpk. The programs are run by `pool` (see tool-worker.js), the files stay
// in memory. Nothing here knows about the page: tools/web/test/build.mjs runs it without a browser.

const dec = new TextDecoder(), enc = new TextEncoder();
export class BuildError extends Error { constructor(tool, log, crashed) { super(tool); this.tool = tool, this.log = log, this.crashed = crashed; } }

// An arguments file of the kit: one or more per line, # comments; "@NAME" alone is replaced by a list.
export function argumentsFile(text, lists = {}) {
    const out = [];
    for (const line of text.split("\n"))
        for (const w of line.replace(/#.*/, "").split(/\s+/))
            if (w) out.push(...(lists[w] ?? [w]));
    return out;
}

// Bytes between the end of the code segment and the start of the data segment, or -1.
export function segmentGap(elf) {
    if (elf.length < 52 || elf[0] !== 0x7f) return -1;
    const v = new DataView(elf.buffer, elf.byteOffset, elf.byteLength), ph = v.getUint32(28, true), size = v.getUint16(42, true), n = v.getUint16(44, true), loads = [];
    for (let i = 0; i < n; i++) {
        const p = ph + i * size;
        if (v.getUint32(p, true) === 1) loads.push([v.getUint32(p + 8, true), v.getUint32(p + 20, true)]);
    }
    return loads.length < 2 ? -1 : loads[1][0] - (loads[0][0] + loads[0][1]);
}

const hex = b => [...new Uint8Array(b)].map(x => x.toString(16).padStart(2, "0")).join("");
// SHA-1 of what the console loads from a .velf: its program headers and their segments (engine.cpp's velfSha1).
export async function velfSha1(f) {
    const v = new DataView(f.buffer, f.byteOffset, f.byteLength), ph = v.getUint32(28, true), n = v.getUint32(44, true) & 0xffff, parts = [];
    for (let i = 0; i < n && ph + 32 * (i + 1) <= f.length; i++) {
        const at = v.getUint32(ph + 32 * i + 4, true), size = v.getUint32(ph + 32 * i + 16, true);
        if (at > f.length || size > f.length - at) return "";
        parts.push(f.subarray(ph + 32 * i, ph + 32 * i + 32), f.subarray(at, at + size));
    }
    const all = new Uint8Array(parts.reduce((a, p) => a + p.length, 0));
    let o = 0;
    for (const p of parts) all.set(p, o), o += p.length;
    return hex(await crypto.subtle.digest("SHA-1", all));
}

// Runs fn over the list on every worker of the pool, in order; the first failure stops the rest. When a program
// crashes (the computer is short of memory: nothing else makes them crash), its file goes back in the list and one
// worker stops for good, as long as another one is left.
async function parallel(pool, list, fn, log) {
    const todo = [...list];
    let failed = false, busy = 0, wake = [];
    const settle = () => { for (const w of wake.splice(0)) w(); };
    await Promise.all([...pool.workers].map(async w => {
        for (;;) {
            if (failed) return;
            if (!todo.length) {
                if (!busy) return;
                await new Promise(ok => wake.push(ok));  // (one of the others may still give its file back)
                continue;
            }
            const item = todo.shift();
            busy++;
            try {
                await fn(w, item);
            } catch (e) {
                if (!e.crashed || pool.workers.length < 2) { failed = true; throw e; }
                todo.unshift(item);
                pool.workers.splice(pool.workers.indexOf(w), 1);
                w.end?.();
                log(`${e.tool} crashed, ${pool.workers.length} left: ${String(e.log).trim().split("\n").at(-1)}`);
                return;
            } finally {
                busy--, settle();
            }
        }
    }));
}

async function tool(worker, steps, files, take) {
    const r = await worker.run(steps, files, take);
    if (r.failed) throw new BuildError(r.failed, r.out, r.crashed);
    return r;
}

// gen: Map name -> Uint8Array (the translator's output, emptied as it is used); art: Map; kit: Map path -> Uint8Array.
// on(step, fraction, detail), log(line). Gives {vpk, modules: Map name -> Uint8Array, same, checked}.
export async function build({ pool, kit, gen, art, on, log }) {
    const text = p => dec.decode(kit.get(p));
    const dolArgs = argumentsFile(text("cfg/compile_dol.args")), relArgs = argumentsFile(text("cfg/compile_rel.args"));
    const objects = new Map(), expected = new Map();
    for (const l of text("expected.txt").split("\n")) { const [n, sha] = l.trim().split(/\s+/); if (sha) expected.set(n, sha); }
    const mods = dec.decode(gen.get("vita_rel_manifest.tsv")).split("\n").map(l => l.split("\t")[1]).filter(Boolean);

    // 4. every file, the largest first so that the last ones finish together
    const headers = new Map([...gen].filter(([n]) => n.endsWith(".h")));
    const sources = [...gen].filter(([n]) => n.endsWith(".cpp")).map(([n, d]) => ({ name: n.slice(0, -4), size: d.length }))
        .sort((a, b) => b.size - a.size || (a.name < b.name ? -1 : 1));
    const total = sources.reduce((a, s) => a + s.size, 0);
    let done = 0, count = 0, peak = 0;
    on("compile", 0, `0 / ${sources.length}`);
    await parallel(pool, sources, async (w, s) => {
        const src = gen.get(s.name + ".cpp"), files = new Map([[`gen/${s.name}.cpp`, src]]);
        for (const m of dec.decode(src.subarray(0, 4096)).matchAll(/#include "([^"/]+)"/g)) files.set("gen/" + m[1], headers.get(m[1]));
        const isDol = s.name.startsWith("dol_") || s.name === "rel_index", o = `obj/${s.name}.o`;
        const r = await tool(w, [["clang", ...(isDol ? dolArgs : relArgs), "-c", `gen/${s.name}.cpp`, "-o", o]], files, [o]);
        objects.set(s.name + ".o", r.files.get(o));
        gen.delete(s.name + ".cpp");  // (300 MB in all: given back as it goes)
        peak = Math.max(peak, r.memory), done += s.size, count++;
        on("compile", done / total, `${count} / ${sources.length}`);
    }, log);
    log(`compiled ${sources.length} files, up to ${peak >> 20} MB each`);

    // vita-elf-create puts the Vita's own tables after the code, and fails when the data starts too close behind
    // it: then a block of padding, linked in, pushes the data to the next page.
    const pad = async (w, elf, name, minGap, extra, symbol, obj) => {
        const gap = segmentGap(elf);
        if (gap < 0 || gap >= minGap) return null;
        const n = gap + extra, src = `extern "C" { extern const unsigned char ${symbol}[${n}]; __attribute__((used, aligned(4))) const unsigned char ${symbol}[${n}] = {1}; }\n`;
        log(`${name}: gap ${gap} bytes, padded`);
        const r = await tool(w, [["clang", ...relArgs, "-c", obj + ".cpp", "-o", obj]], new Map([[obj + ".cpp", enc.encode(src)]]), [obj]);
        return r.files.get(obj);
    };
    let same = 0, checked = 0;
    const check = async (name, velf) => {
        if (!expected.has(name)) return;
        checked++;
        if (await velfSha1(velf) === expected.get(name)) same++;
        else log(name + " differs from the tested build");
    };

    // 5. the modules
    await pool.libraries?.();
    const modules = new Map(), names = [...objects.keys()].sort();
    count = 0;
    on("modules", 0, `0 / ${mods.length}`);
    await parallel(pool, mods, async (w, m) => {
        const elf = `mod/${m}.elf`, bare = `mod/${m}.bare.elf`, velf = `mod/${m}.velf`, out = `suprx/${m}.suprx`, padObj = `mod/${m}.pad.o`;
        const mine = names.filter(o => o === m + "_table.o" || (o.startsWith(m + "_") && /^\d*\.o$/.test(o.slice(m.length + 1))));
        const files = new Map(mine.map(o => ["obj/" + o, objects.get(o)]));
        const link = extra => ["arm-vita-eabi-ld", ...argumentsFile(text("cfg/module.link"), { "@OUT": [elf], "@GAME": mine.map(o => "obj/" + o), "@PAD": extra })];
        // (objcopy and strip write another file: replacing their own input takes what a browser doesn't have)
        const finish = [["arm-vita-eabi-objcopy", "-R", ".note.GNU-stack", "-R", ".comment", elf, bare], ["vita-elf-create", "-n", "-e", "cfg/rel_exports.yml", bare, velf], ["vita-make-fself", "-c", velf, out]];
        const first = await tool(w, [link([])], files, [elf]);
        const p = await pad(w, first.files.get(elf), elf, 1024, 256, "sa2b_module_pad", padObj);
        const r = p ? await tool(w, [link([padObj, "--undefined=sa2b_module_pad"]), ...finish], new Map([...files, [padObj, p]]), [velf, out])
                    : await tool(w, finish, new Map([[elf, first.files.get(elf)]]), [velf, out]);
        await check(m, r.files.get(velf));
        modules.set(m + ".suprx", r.files.get(out));
        on("modules", ++count / mods.length, `${count} / ${mods.length}`);
    }, log);

    // 6. the program (our code + the game's), and the .vpk
    on("package", 0, "");
    // (vita-elf-create writes its input's name in the program: that one is the final name)
    const w = pool.workers[0], elf = "linked.elf", bare = "sa2b_vita.elf", velf = "sa2b_vita.velf", vpk = "sa2b_vita_play.vpk";
    const game = [...Array(24).keys()].map(i => `dol_${String(i).padStart(2, "0")}.o`).concat("dol_table.o", "rel_index.o");
    const files = new Map(game.map(o => ["obj/" + o, objects.get(o)]));
    const link = extra => ["arm-vita-eabi-ld", ...argumentsFile(text("cfg/eboot.link"), { "@OUT": [elf], "@GAME": game.map(o => "obj/" + o), "@PAD": extra })];
    let linked = (await tool(w, [link([])], files, [elf])).files.get(elf);
    const p = await pad(w, linked, elf, 4096, 4096, "sa2b_segment_pad", "segment_pad.o");
    if (p) linked = (await tool(w, [link(["segment_pad.o", "--undefined=sa2b_segment_pad"])], new Map([...files, ["segment_pad.o", p]]), [elf])).files.get(elf);
    on("package", 0.4, "");
    const pictures = [["art/icon0.png", "sce_sys/icon0.png"], ["art/bg.png", "sce_sys/livearea/contents/bg.png"], ["art/startup.png", "sce_sys/livearea/contents/startup.png"], ["cfg/template.xml", "sce_sys/livearea/contents/template.xml"]];
    const r = await tool(w, [
        ["arm-vita-eabi-strip", "-g", elf, "-o", bare],
        ["vita-elf-create", bare, velf],
        ["vita-make-fself", "-s", "-c", velf, "eboot.bin"],
        ["vita-pack-vpk", "-s", "cfg/param.sfo", "-b", "eboot.bin", ...pictures.flatMap(([a, b]) => ["-a", `${a}=${b}`]), vpk],
    ], new Map([[elf, linked], ...[...art].map(([n, d]) => ["art/" + n, d])]), [velf, vpk]);
    await check("eboot", r.files.get(velf));
    on("package", 1, "");
    log(`${same} of ${checked} files identical to the tested build`);
    return { vpk: r.files.get(vpk), modules, same, checked };
}
