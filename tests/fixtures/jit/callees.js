"use strict";
// Callees built into their callers by the graph compiler: branches inside them, calls inside them
// (several levels), built-ins with a common case, and checks that fail inside at each level.
const out = [];
const clamp = (x, lo, hi) => x < lo ? lo : x > hi ? hi : x;
function inBounds(g, x, y) { const t = x - g.ox, r = y - g.oy; return t >= 0 && r >= 0 && t < g.w && r < g.h; }
const cell = n => Math.floor(n / 8);
const key = (a, b) => a * 256 + b;
function region(g, x, y) { return g.regions.get(key(cell(x), cell(y))); }
function flagAt(g, x, y) { const t = region(g, x, y); return t ? t[(y - cell(y) * 8) * 8 + (x - cell(x) * 8)] : 1; }
function setFlag(g, x, y, v) { const t = region(g, x, y); t && (t[(y - cell(y) * 8) * 8 + (x - cell(x) * 8)] = v); }
function hash(e, n, o) { let t = Math.imul(n, 374761393) ^ Math.imul(o, 668265263) ^ Math.imul(e, 1442695041); return t = Math.imul(t ^ t >>> 13, 1274126177), ((t ^ t >>> 16) >>> 0) / 4294967296; }
function noise(e, n, o) { const t = Math.floor(n), r = Math.floor(o), a = n - t, s = o - r; const c = hash(e, t, r), d = hash(e, t + 1, r); return c + (d - c) * a + s * 0; }
const g = { ox: 2, oy: 3, w: 40, h: 30, regions: new Map() };
for (let ry = 0; ry < 6; ry++) for (let rx = 0; rx < 6; rx++) g.regions.set(key(rx, ry), new Uint8Array(64));

function sweep(rounds) {
    let s = 0;
    for (let i = 0; i < rounds; i++) {
        const x = i % 47, y = (i * 7) % 37;
        s += clamp(x - 20, -5, 9);
        if (inBounds(g, x, y)) { setFlag(g, x, y, (i & 7) + 1); s += flagAt(g, x, y); } else s -= 1;
        s += flagAt(g, x + 60, y); // no region there: the callee's other way
        s = s % 1000003;
    }
    return s;
}
out.push(sweep(4000));
let acc = 0;
for (let i = 0; i < 3000; i++) acc += noise(7, i * 0.37, i * 0.11);
out.push(Math.round(acc * 1000));

// A check that fails inside a callee built in: an int32 sum that stops being one.
const add3 = (a, b, c) => a + b + c;
function sum(n, big) { let s = 0; for (let i = 0; i < n; i++) s = add3(s % 1000, i, big ? 2147483600 : 1); return s; }
out.push(sum(2000, false)); out.push(sum(50, true)); out.push(sum(2000, false));
// … two levels down, and with a value the callee has in hand when it leaves.
const inner = (o, k) => o.v + k;
const mid = (o, k) => { const t = inner(o, k) * 2; return t + inner(o, 1); };
function chain(n, objs) { let s = 0; for (let i = 0; i < n; i++) s = (s + mid(objs[i % objs.length], i)) % 100003; return s; }
const same = [{ v: 1 }, { v: 2 }, { v: 3 }];
out.push(chain(3000, same));
const mixed = [{ v: 1 }, { w: 0, v: 2.5 }, { v: "x" }, { v: 4 }];
let text = 0;
for (let i = 0; i < 40; i++) { const o = mixed[i % 4]; const r = mid(o, i); text += typeof r === "number" ? r : r.length; }
out.push(text);
out.push(chain(3000, same));
function chain2(n, objs) { let s = ""; for (let i = 0; i < n; i++) { const r = mid(objs[i % objs.length], i); s = (typeof r === "number" ? String(Math.round(r) % 7) : r.slice(0, 2)) + s.slice(0, 20); } return s; }
out.push(chain2(200, same)); out.push(chain2(60, mixed)); out.push(chain2(200, same));

// A built-in's common case, and its refusal (the receiver no Map).
const lookup = (m, k) => m.get(k);
function probe(n, m) { let s = 0; for (let i = 0; i < n; i++) { const v = lookup(m, i % 9); s += v === undefined ? 1 : v; } return s; }
const m1 = new Map(); for (let i = 0; i < 6; i++) m1.set(i, i * 3);
out.push(probe(3000, m1));
out.push(probe(30, { get: k => k + 100 }));
out.push(probe(3000, m1));
const seen = new Set();
function mark(n) { let c = 0; for (let i = 0; i < n; i++) { const k = (i * 31) % 211; if (!seen.has(k)) { seen.add(k); c++; } } return c; }
out.push(mark(3000));

// Bit operators and Math.imul given doubles, a double too far from zero among them.
function bits(n, scale) { let s = 0; for (let i = 0; i < n; i++) { const f = Math.floor(i * scale); s = (s ^ (f | 0)) + (f & 255) + (Math.imul(f, 3) >> 2) + (f << 1 >>> 28); s |= 0; } return s; }
out.push(bits(3000, 0.5)); out.push(bits(200, 3e7)); out.push(bits(3000, 0.5)); out.push(bits(50, -0.25));
// `this` in a method built in, strict.
class Grid { constructor() { this.w = 9; this.h = 7; this.hits = 0; } inside(x, y) { return x >= 0 && y >= 0 && x < this.w && y < this.h; } get(x, y) { if (!this.inside(x, y)) return -1; return x * this.h + y; } }
function walk(n, grid) { let s = 0; for (let i = 0; i < n; i++) s += grid.get(i % 13 - 2, i % 11 - 2); return s; }
out.push(walk(5000, new Grid()));
// A callee that returns from several places with values of different kinds.
const pick = (i) => { if (i % 3 === 0) return i; if (i % 3 === 1) return i + 0.5; return undefined; };
function kinds(n) { let s = 0; for (let i = 0; i < n; i++) { const v = pick(i); s += v === undefined ? 2 : v; } return s; }
out.push(kinds(4000));
// A callee whose own local is read after a way out inside it.
const twice = (o) => { const a = o.n; const b = a + o.n; return a + b; };
function locals(n, list) { let s = 0; for (let i = 0; i < n; i++) s += twice(list[i % list.length]); return s; }
out.push(locals(3000, [{ n: 1 }, { n: 2 }])); out.push(locals(20, [{ n: 1 }, { n: 1e10 }, { m: 0, n: 3 }])); out.push(locals(3000, [{ n: 1 }, { n: 2 }]));
// What a plain call does not enter stays a call: a class constructor called without new throws every time.
class Point { constructor(x) { this.x = x; } }
function made(k) { try { return Point(k); } catch (e) { return e instanceof TypeError ? 1 : 2; } }
let thrown = 0;
for (let i = 0; i < 400; i++) thrown += made(i);
out.push(thrown);
// A callee's branch that has never run when its caller is optimized, taken later.
const rare = (o, k) => k < 900 ? o.n + k : o.label + ":" + k;
function late(n, o) { let s = 0, t = ""; for (let i = 0; i < n; i++) { const v = rare(o, i); if (typeof v === "number") s += v; else t = v; } return s + t; }
out.push(late(800, { n: 2, label: "L" })); out.push(late(905, { n: 2, label: "L" })); out.push(late(1200, { n: 3, label: "M" }));
// Negatives and strings inside callees.
const sign = (x) => x < 0 ? -x : x === 0 ? -0 : -(-x);
const named = (o) => o.kind === "door" || o.kind === "gate" ? 1 : 0;
function kindsOf(n) { let s = 0; const list = [{ kind: "door" }, { kind: "wall" }, { kind: "gate" }, { kind: "floor", x: 1 }]; for (let i = 0; i < n; i++) s += named(list[i & 3]) + sign(i % 5 - 2) + (Object.is(sign(0), -0) ? 10 : 0); return s; }
out.push(kindsOf(3000));
out.join(",");
