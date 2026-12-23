// The player's disc image as a plain disc, whatever its format (src/installer/packed_disc.cpp does the work).
//   const d = openDisc(module, size, (at, dst) => count);  d.size;  d.read(at, dst) -> count
// Throws an Error whose message is "unknown", "wii", "damaged" or "truncated".
export function openDisc(module, size, readFile) {
    let x;
    const bytes = (p, n) => new Uint8Array(x.memory.buffer, p, n);
    const text = () => { const b = bytes(x.disc_error(), 32); return String.fromCharCode(...b.subarray(0, b.indexOf(0))); };
    x = new WebAssembly.Instance(module, {
        env: { file_read: (at, p, n) => readFile(at, bytes(p, n)) },
        wasi_snapshot_preview1: { fd_close: () => 8, fd_seek: () => 8, fd_write: () => 8 },  // (libc's, never used)
    }).exports;
    x._initialize();
    if (!x.disc_open(size)) throw new Error(text());
    const kMax = 1 << 22;
    return {
        size: x.disc_size(),
        read(at, dst) {
            let done = 0;
            while (done < dst.length) {
                const want = Math.min(kMax, dst.length - done), p = x.disc_buffer(want), n = x.disc_read(at + done, want);
                if (n < 0) throw new Error(text());
                if (!n) break;
                dst.set(bytes(p, n), done);
                done += n;
            }
            return done;
        },
    };
}
