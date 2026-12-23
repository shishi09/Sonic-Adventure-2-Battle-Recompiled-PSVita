// (workers only) Reads a File the player chose, at any place, at once: (at, dst) -> count.
export function fileReader(file) {
    const sync = new FileReaderSync(), kWindow = 1 << 20;
    const get = (at, n) => new Uint8Array(sync.readAsArrayBuffer(file.slice(at, at + n)));
    let start = 0, held = new Uint8Array(0);
    return (at, dst) => {
        if (dst.length >= kWindow) {
            const b = get(at, dst.length);
            dst.set(b);
            return b.length;
        }
        if (at < start || at + dst.length > start + held.length) held = get(at, kWindow), start = at;
        const b = held.subarray(at - start, at - start + dst.length);
        dst.set(b);
        return b.length;
    };
}
