// Runs one command-line program compiled to WebAssembly (WASI preview 1) on files kept in memory: the
// compiler, the linker and the Vita tools think they are on an ordinary computer. Nothing leaves the page.

const enc = new TextEncoder(), dec = new TextDecoder();
const E = { SUCCESS: 0, BADF: 8, EXIST: 20, INVAL: 28, ISDIR: 31, NOENT: 44, NOSYS: 52, NOTDIR: 54, NOTEMPTY: 55 };
let nextIno = 1;

// A file in memory; it grows as it is written.
export class MemFile {
    constructor(data = new Uint8Array(0)) { this.data = data; this.size = data.length; this.ino = nextIno++; this.owned = false; }
    read(at, dst) {
        const n = Math.max(0, Math.min(dst.length, this.size - at));
        if (n) dst.set(this.data.subarray(at, at + n));
        return n;
    }
    write(at, src) {
        const end = at + src.length;
        if (end > this.data.length || !this.owned) {  // (a file given from outside is copied before its first change)
            const bigger = new Uint8Array(Math.max(end, this.owned ? this.data.length * 2 : this.size, 4096));
            bigger.set(this.data.subarray(0, this.size));
            this.data = bigger, this.owned = true;
        }
        this.data.set(src, at);
        if (end > this.size) this.size = end;
    }
    resize(n) {
        if (n > this.size) this.write(n - 1, new Uint8Array(1));
        this.size = n;
    }
    bytes() { return this.data.subarray(0, this.size); }
}

// A read-only file whose bytes come from elsewhere: read(at, dst) -> count (the disc image).
export class SourceFile {
    constructor(size, read) { this.size = size; this.read = read; this.ino = nextIno++; }
    write() { throw new Error("read-only file"); }
    resize() { throw new Error("read-only file"); }
}

class Dir {
    constructor() { this.entries = new Map(); this.ino = nextIno++; }
}

export class FileSystem {
    constructor() { this.root = new Dir(); }
    static split(path) {
        const out = [];
        for (const p of path.split("/")) {
            if (p === "" || p === ".") continue;
            if (p === "..") out.pop();
            else out.push(p);
        }
        return out;
    }
    find(path) {
        let n = this.root;
        for (const p of FileSystem.split(path)) {
            if (!(n instanceof Dir)) return null;
            n = n.entries.get(p);
            if (!n) return null;
        }
        return n;
    }
    // [the folder, the last name], the folders on the way made when `make`
    parent(path, make = false) {
        const parts = FileSystem.split(path), name = parts.pop();
        let n = this.root;
        for (const p of parts) {
            let next = n.entries.get(p);
            if (!next && make) n.entries.set(p, next = new Dir());
            if (!(next instanceof Dir)) return [null, name];
            n = next;
        }
        return [n, name];
    }
    put(path, file) {
        const [d, name] = this.parent(path, true);
        d.entries.set(name, file instanceof Uint8Array ? new MemFile(file) : file);
    }
    mkdir(path) { this.parent(path + "/x", true); }
    remove(path) {
        const [d, name] = this.parent(path);
        return d ? d.entries.delete(name) : false;
    }
    get(path) {
        const f = this.find(path);
        return f instanceof MemFile ? f.bytes() : null;
    }
    list(path) {
        const d = this.find(path);
        return d instanceof Dir ? [...d.entries.keys()] : [];
    }
}

class Exit { constructor(code) { this.code = code; } }

// Runs `module` (a compiled WebAssembly.Module) with `args` (args[0]: its name). Gives {code, out, memory}:
// code is the program's own, or -1 with the reason in `out` when it crashed. `extra`: more imports, as a
// function of a getter for the program's memory.
export function run(module, args, fs, extra) {
    let memory, dv, u8;
    const mem = () => {
        if (!dv || dv.buffer !== memory.buffer) dv = new DataView(memory.buffer), u8 = new Uint8Array(memory.buffer);
        return dv;
    };
    const text = [];
    let textSize = 0;
    const console_ = { console: true, ino: 0 };
    const fds = [{ node: console_, at: 0 }, { node: console_, at: 0 }, { node: console_, at: 0 }, { node: fs.root, at: 0, path: "" }];
    const open = f => { let i = 4; while (fds[i]) i++; fds[i] = f; return i; };
    const str = (p, n) => { mem(); return dec.decode(u8.slice(p, p + n)); };
    const at = (fd, p, n) => { const d = fds[fd]; return d.path + "/" + str(p, n); };
    const type = n => n.console ? 2 : n instanceof Dir ? 3 : 4;
    const stat = (n, p) => {
        const v = mem();
        u8.fill(0, p, p + 64);
        v.setBigUint64(p, 1n, true);
        v.setBigUint64(p + 8, BigInt(n.ino), true);
        v.setUint8(p + 16, type(n));
        v.setBigUint64(p + 24, 1n, true);
        v.setBigUint64(p + 32, BigInt(n.size ?? 0), true);
        return E.SUCCESS;
    };
    const vecs = function* (p, n) {
        for (let i = 0; i < n; i++) {
            const v = mem(), b = v.getUint32(p + 8 * i, true), l = v.getUint32(p + 8 * i + 4, true);
            if (l) yield u8.subarray(b, b + l);
        }
    };
    const readv = (f, pos, iov, n, out) => {
        let total = 0;
        for (const b of vecs(iov, n)) {
            const got = f.node.read(pos + total, b);
            total += got;
            if (got < b.length) break;
        }
        mem().setUint32(out, total, true);
        return total;
    };
    const strings = list => list.map(s => enc.encode(s + "\0"));
    const argv = strings(args), env = strings(["PWD=/"]);
    const sizes = list => (n, size) => { const v = mem(); v.setUint32(n, list.length, true); v.setUint32(size, list.reduce((a, s) => a + s.length, 0), true); return 0; };
    const fill = list => (ptrs, buf) => { for (const s of list) { mem().setUint32(ptrs, buf, true); u8.set(s, buf); ptrs += 4, buf += s.length; } return 0; };
    const time = (id, precision, out) => { mem().setBigUint64(out, BigInt(Math.round((id === 0 ? Date.now() : performance.now()) * 1e6)), true); return 0; };
    const wasi = {
        args_sizes_get: sizes(argv), args_get: fill(argv), environ_sizes_get: sizes(env), environ_get: fill(env),
        clock_time_get: time, clock_res_get: (id, out) => { mem().setBigUint64(out, 1000n, true); return 0; },
        proc_exit: code => { throw new Exit(code); },
        sched_yield: () => 0,
        random_get: (p, n) => { mem(); for (let i = 0; i < n; i += 65536) { const b = new Uint8Array(Math.min(65536, n - i)); crypto.getRandomValues(b); u8.set(b, p + i); } return 0; },
        poll_oneoff: () => E.NOSYS,
        fd_close: fd => { if (!fds[fd]) return E.BADF; fds[fd] = undefined; return 0; },
        fd_fdstat_get: (fd, p) => {
            const f = fds[fd];
            if (!f) return E.BADF;
            const v = mem();
            u8.fill(0, p, p + 24);
            v.setUint8(p, type(f.node));
            v.setUint16(p + 2, f.append ? 1 : 0, true);
            v.setBigUint64(p + 8, 0x1fffffffn, true);
            v.setBigUint64(p + 16, 0x1fffffffn, true);
            return 0;
        },
        fd_fdstat_set_flags: () => 0,
        fd_filestat_get: (fd, p) => fds[fd] ? stat(fds[fd].node, p) : E.BADF,
        fd_filestat_set_size: (fd, n) => { if (!fds[fd]) return E.BADF; fds[fd].node.resize(Number(n)); return 0; },
        fd_filestat_set_times: () => 0,
        fd_sync: () => 0, fd_datasync: () => 0, fd_advise: () => 0, fd_allocate: () => 0,
        fd_prestat_get: (fd, p) => { if (fd !== 3) return E.BADF; const v = mem(); v.setUint32(p, 0, true); v.setUint32(p + 4, 1, true); return 0; },
        fd_prestat_dir_name: (fd, p) => { if (fd !== 3) return E.BADF; mem().setUint8(p, 47); return 0; },
        fd_read: (fd, iov, n, out) => {
            const f = fds[fd];
            if (!f) return E.BADF;
            if (f.node.console) { mem().setUint32(out, 0, true); return 0; }
            if (f.node instanceof Dir) return E.ISDIR;
            f.at += readv(f, f.at, iov, n, out);
            return 0;
        },
        fd_pread: (fd, iov, n, pos, out) => {
            const f = fds[fd];
            if (!f) return E.BADF;
            readv(f, Number(pos), iov, n, out);
            return 0;
        },
        fd_write: (fd, iov, n, out) => {
            const f = fds[fd];
            if (!f) return E.BADF;
            let total = 0;
            for (const b of vecs(iov, n)) {
                if (f.node.console) {
                    if (textSize < 65536) text.push(dec.decode(b.slice())), textSize += b.length;
                } else {
                    if (f.append) f.at = f.node.size;
                    f.node.write(f.at, b), f.at += b.length;
                }
                total += b.length;
            }
            mem().setUint32(out, total, true);
            return 0;
        },
        fd_pwrite: (fd, iov, n, pos, out) => {
            const f = fds[fd];
            if (!f) return E.BADF;
            let total = 0;
            for (const b of vecs(iov, n)) f.node.write(Number(pos) + total, b), total += b.length;
            mem().setUint32(out, total, true);
            return 0;
        },
        fd_seek: (fd, off, whence, out) => {
            const f = fds[fd];
            if (!f) return E.BADF;
            if (f.node.console) return 70;  // ESPIPE: a console, not a file
            const to = Number(off) + (whence === 0 ? 0 : whence === 1 ? f.at : f.node.size);
            if (to < 0) return E.INVAL;
            f.at = to;
            mem().setBigUint64(out, BigInt(to), true);
            return 0;
        },
        fd_tell: (fd, out) => { if (!fds[fd]) return E.BADF; mem().setBigUint64(out, BigInt(fds[fd].at), true); return 0; },
        fd_renumber: (from, to) => { fds[to] = fds[from], fds[from] = undefined; return 0; },
        fd_readdir: (fd, buf, len, cookie, out) => {
            const f = fds[fd];
            if (!f || !(f.node instanceof Dir)) return E.NOTDIR;
            const list = [...f.node.entries];
            let p = buf;
            const end = buf + len;
            for (let i = Number(cookie); i < list.length && p < end; i++) {
                const name = enc.encode(list[i][0]), rec = new Uint8Array(24 + name.length), v = new DataView(rec.buffer);
                v.setBigUint64(0, BigInt(i + 1), true), v.setBigUint64(8, BigInt(list[i][1].ino), true);
                v.setUint32(16, name.length, true), v.setUint8(20, type(list[i][1]));
                rec.set(name, 24);
                mem(), u8.set(rec.subarray(0, end - p), p);
                p += Math.min(rec.length, end - p);
            }
            mem().setUint32(out, p - buf, true);
            return 0;
        },
        path_open: (fd, dirflags, p, n, oflags, rights, inheriting, fdflags, out) => {
            const path = at(fd, p, n);
            let node = fs.find(path);
            if (node && (oflags & 5) === 5) return E.EXIST;
            if (oflags & 2 && node && !(node instanceof Dir)) return E.NOTDIR;
            if (!node) {
                if (!(oflags & 1)) return E.NOENT;
                const [d, name] = fs.parent(path);
                if (!d) return E.NOENT;
                d.entries.set(name, node = new MemFile());
            } else if (oflags & 8 && node instanceof MemFile) node.data = new Uint8Array(0), node.size = 0, node.owned = true;
            mem().setUint32(out, open({ node, at: 0, append: !!(fdflags & 1), path }), true);
            return 0;
        },
        path_filestat_get: (fd, flags, p, n, out) => { const f = fs.find(at(fd, p, n)); return f ? stat(f, out) : E.NOENT; },
        path_filestat_set_times: () => 0,
        path_create_directory: (fd, p, n) => {
            const path = at(fd, p, n);
            if (fs.find(path)) return E.EXIST;
            const [d, name] = fs.parent(path);
            if (!d) return E.NOENT;
            d.entries.set(name, new Dir());
            return 0;
        },
        path_unlink_file: (fd, p, n) => fs.remove(at(fd, p, n)) ? 0 : E.NOENT,
        path_remove_directory: (fd, p, n) => {
            const path = at(fd, p, n), d = fs.find(path);
            if (!d) return E.NOENT;
            if (!(d instanceof Dir)) return E.NOTDIR;
            if (d.entries.size) return E.NOTEMPTY;
            fs.remove(path);
            return 0;
        },
        path_rename: (fd, p, n, fd2, p2, n2) => {
            const from = at(fd, p, n), to = at(fd2, p2, n2), f = fs.find(from), [d, name] = fs.parent(to);
            if (!f || !d) return E.NOENT;
            fs.remove(from);
            d.entries.set(name, f);
            return 0;
        },
        path_readlink: () => E.INVAL, path_link: () => E.NOSYS, path_symlink: () => E.NOSYS,
    };
    const imports = { wasi_snapshot_preview1: wasi };
    if (extra) imports.env = extra(() => { mem(); return u8; });
    let code = 0;
    try {
        const instance = new WebAssembly.Instance(module, imports);
        memory = instance.exports.memory;
        instance.exports._start();
    } catch (e) {
        if (e instanceof Exit) code = e.code;
        else code = -1, text.push(`\n${args[0]} crashed: ${e}\n${String(e?.stack ?? "").split("\n").slice(0, 12).join("\n")}\n`);
    }
    return { code, out: text.join(""), memory: memory ? memory.buffer.byteLength : 0 };
}
