// Several files in one: the length of the list (4 bytes), the list ([[path, size], ...] in JSON), the files.
export function pack(files) {
    const list = new TextEncoder().encode(JSON.stringify([...files].map(([p, d]) => [p, d.length])));
    return [new Uint8Array(new Uint32Array([list.length]).buffer), list, ...files.values()];
}
export function unpack(bytes) {
    const n = new DataView(bytes.buffer, bytes.byteOffset, 4).getUint32(0, true), out = new Map();
    let at = 4 + n;
    for (const [p, size] of JSON.parse(new TextDecoder().decode(bytes.subarray(4, at)))) out.set(p, bytes.subarray(at, at += size));
    if (at !== bytes.length) throw new Error("incomplete file");
    return out;
}
