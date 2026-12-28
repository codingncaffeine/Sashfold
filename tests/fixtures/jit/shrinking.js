// A typed array on a buffer that shrinks while a callback method walks it.
var out = [];
const ctors = [Int8Array, Uint8Array, Int16Array, Uint16Array, Int32Array, Uint32Array, Float32Array, Float64Array, Uint8ClampedArray, BigInt64Array, BigUint64Array];
function fill(rab, ctor) { const w = new ctor(rab); for (let i = 0; i < w.length; i++) w[i] = ctor === BigInt64Array || ctor === BigUint64Array ? BigInt(2 * i) : 2 * i; }
for (const method of ["findIndex", "find", "some", "every", "forEach", "map", "filter", "findLast"]) {
    if (typeof Array.prototype[method] !== "function") continue;
    const seen = [];
    for (const ctor of ctors) {
        for (const [offset, length, after, to] of [[0, 4, 2, 3], [2, 2, 1, 3], [0, undefined, 2, 3], [2, undefined, 1, 3], [0, 4, 1, 0]]) {
            const rab = new ArrayBuffer(4 * ctor.BYTES_PER_ELEMENT, { maxByteLength: 8 * ctor.BYTES_PER_ELEMENT });
            fill(rab, ctor);
            const ta = length === undefined ? new ctor(rab, offset * ctor.BYTES_PER_ELEMENT) : new ctor(rab, offset * ctor.BYTES_PER_ELEMENT, length);
            const values = []; let calls = 0;
            const r = Array.prototype[method].call(ta, v => { values.push(typeof v === "bigint" ? Number(v) : v); if (++calls === after) rab.resize(to * ctor.BYTES_PER_ELEMENT); return method === "every"; });
            seen.push(values.join(",") + "=" + (typeof r === "object" ? r.length : String(r)));
        }
    }
    out.push(method + ": " + seen.join(" "));
}
out.join(" | ");
