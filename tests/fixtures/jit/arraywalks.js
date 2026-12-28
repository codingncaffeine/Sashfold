// A plain array walked in place by for-of and by array patterns, and everything that is not one.
var out = [];
function sum(a) { let s = 0; for (const v of a) s += v; return s; }
function first2(p) { const [x, y] = p; return x + ":" + y; }
function pairs(a) { let s = 0; for (const [p, q] of a) s += p * q; return s; }
function rest(a) { const [h, ...t] = a; return h + "/" + t.length; }
function skip(a) { const [, b, , d] = a; return b + "," + d; }
function dflt(a) { const [x = 7, y = 8] = a; return x + y; }
function early(a, k) { for (const v of a) { if (v === k) return "hit" + v; } return "none"; }
function brk(a) { let n = 0; for (const v of a) { n++; if (v > 2) break; } return n; }
function nest(a) { let s = ""; for (const r of a) { for (const c of r) s += c; s += ";"; } return s; }
function grow(a) { let n = 0; for (const v of a) { if (n < 5) a.push(v + 10); n++; } return n + ":" + a.length; }
function shrink(a) { let n = 0; for (const v of a) { a.length = 2; n += v; } return n; }
function swap(a, b) { [a[0], b[0]] = [b[0], a[0]]; return a[0] + b[0] * 2; }
const ints = [1, 2, 3, 4], dbl = [0.5, 1.5], mixed = [1, "a", null, undefined, 2.5, true], holes = [1, , 3], empty = [];
const sparse = []; sparse[5] = 1;
const withProp = [1, 2]; withProp.extra = 5;
const sub = new (class extends Array {})(); sub.push(4, 5);
const frozen = Object.freeze([6, 7]);
const proto = [8, 9]; Object.setPrototypeOf(proto, { __proto__: Array.prototype });
const like = { 0: "x", 1: "y", length: 2, [Symbol.iterator]: Array.prototype[Symbol.iterator] };
const own = [1, 2]; own[Symbol.iterator] = function* () { yield 40; yield 2; };
function* gen() { yield 3; yield 4; yield 5; }
for (let round = 0; round < 14; round++) {
    const r = [];
    r.push(sum(ints), sum(dbl), sum(empty), sum(holes), sum(sub), sum(frozen), sum(proto), sum(own), sum(new Set([1, 2, 2])), sum(gen()), sum(new Map([[1, 2]]).keys()), sum("12"));
    r.push(first2(ints), first2(dbl), first2(mixed), first2(empty), first2([9]), first2(holes), first2("pq"), first2(gen()), first2(like), first2(sparse), first2(withProp));
    r.push(pairs([[1, 2], [3, 4]]), pairs([]), pairs([[2, 0.5]]), pairs(new Map([[3, 4]])), rest(ints), rest(empty), rest("xyz"), skip(ints), skip([1]), dflt([]), dflt([1]), dflt([, 2]));
    r.push(early(ints, 3), early(ints, 9), early(holes, undefined), brk(ints), brk(gen()), nest([[1, 2], [], [3]]), nest(["ab", [1]]), grow([1, 2]), shrink([1, 2, 3, 4]), swap([1], [2]));
    if (round === 0 || round === 13) out.push(r.join(" "));
    if (round > 0 && round < 13 && r.join(" ") !== out[0]) out.push("round " + round + " differs: " + r.join(" "));
}
// A throw in the body, a throw in a getter the walk reads, a return method that must not run for a plain array.
function thrower(a) { let s = 0; try { for (const v of a) { if (v === 3) throw new Error("three"); s += v; } } catch (e) { s = e.message + s; } return s; }
const getter = [1, 2, 3]; Object.defineProperty(getter, 1, { get() { return 20; } });
for (let i = 0; i < 14; i++) { if (i === 0 || i === 13) out.push(thrower(ints), thrower(dbl), sum(getter), first2(getter)); else { thrower(ints); sum(getter); first2(getter); } }
// The realm's array iteration changed while compiled walks exist: every walk goes the long way from then on.
let closes = 0;
function partial(a) { for (const v of a) { if (v === 2) break; } const [x] = a; return x; }
for (let i = 0; i < 14; i++) partial(ints);
const ArrayIteratorPrototype = Object.getPrototypeOf([][Symbol.iterator]());
ArrayIteratorPrototype.return = function () { closes++; return {}; };
for (let i = 0; i < 14; i++) partial(ints);
out.push("closes " + closes);
delete ArrayIteratorPrototype.return;
const realNext = ArrayIteratorPrototype.next; let nexts = 0;
ArrayIteratorPrototype.next = function () { nexts++; return realNext.call(this); };
for (let i = 0; i < 14; i++) { sum(ints); first2(ints); }
out.push("nexts " + nexts);
ArrayIteratorPrototype.next = realNext;
const realValues = Array.prototype[Symbol.iterator]; let made = 0;
Array.prototype[Symbol.iterator] = function () { made++; return realValues.call(this); };
for (let i = 0; i < 14; i++) { sum(ints); first2(ints); pairs([[1, 2]]); }
out.push("made " + made);
Array.prototype[Symbol.iterator] = realValues;
for (let i = 0; i < 14; i++) { sum(ints); first2(ints); }
out.push(sum(ints), first2(ints), pairs([[5, 6]]));
out.join(" | ");
