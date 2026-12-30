// Map.get, Map.has and Set.has by int32 keys, looked up by the code itself, and everything that is not that; Math.hypot of two numbers.
var log = [];
function get(m, k) { return m.get(k); }
function has(m, k) { return m.has(k); }
function holds(s, k) { return s.has(k); }
function sum(m, n) { var t = 0; for (var i = 0; i < n; i++) { var v = m.get(i); if (v !== undefined) t += v; if (m.has(i)) t += 1; } return t; }
function count(s, n) { var t = 0; for (var i = -n; i < n; i++) if (s.has(i)) t++; return t; }
function halves(m, n) { var t = 0; for (var i = 0; i < n; i++) { var v = m.get(i * 0.5); if (v !== undefined) t += v; } return t; }
function far(m, x, z) { return m.get((x + 40) * 128 + z); }
// Warm, over tables of every size from none up.
var m = new Map(), s = new Set(), empty = new Map(), none = new Set();
var a = 0;
for (var r = 0; r < 600; r++) {
  m.set(r * 3, r); s.add(r * 5 - 1500);
  a += sum(m, 40) + count(s, 40) + (get(empty, r) === undefined ? 1 : 1000) + (has(empty, r) ? 1000 : 1) + (holds(none, r) ? 1000 : 1);
  a += halves(m, 20) + (get(m, r) === undefined ? 1 : 0) + (has(m, r) ? 1 : 0) + (holds(s, -r) ? 1 : 0);
}
log.push(a);
// Taken out, put back, emptied and filled again: the entries and the index move each time.
for (var r = 0; r < 12; r++) {
  for (var i = r % 3; i < 1800; i += 2) { m.delete(i); s.delete(i - 1500); }
  log.push(sum(m, 1800), count(s, 1500));
  for (var i = 0; i < 300; i++) { m.set(i * (r + 1), i); s.add(-i * r); }
  log.push(sum(m, 1800), count(s, 1500), m.size, s.size);
  if (r % 4 == 3) { m.clear(); s.clear(); log.push(sum(m, 50), count(s, 50), get(m, 0), has(m, 0), holds(s, 0)); }
}
// The ends of an int32, both zeros, and numbers that are none.
var ends = [0, -0, 1, -1, 2147483647, -2147483648, 2147483648, -2147483649, 4294967295, 0.5, -0.5, NaN, Infinity, -Infinity, 1e300];
m.clear(); s.clear();
for (var i = 0; i < ends.length; i++) { m.set(ends[i], "v" + i); s.add(ends[i]); }
for (var r = 0; r < 40; r++) for (var i = 0; i < ends.length; i++) { var got = get(m, ends[i]) + has(m, ends[i]) + holds(s, ends[i]); if (r == 39) log.push(got); }
log.push(m.size, s.size, has(m, 2), holds(s, 3), get(m, 1.5));
// A key made in doubles, and one that stops being an int32.
var grid = new Map(); for (var i = 0; i < 128 * 80; i += 7) grid.set(i, i % 97);
var g = 0; for (var r = 0; r < 30; r++) for (var x = -40; x < 40; x += 3) for (var z = 0; z < 128; z += 5) { var v = far(grid, x, z); if (v !== undefined) g += v; }
log.push(g, far(grid, -40, 0), far(grid, 0.25, 0), far(grid, 1e9, 1e9), far(grid, "1", 0));
// Keys of the other kinds at sites that only ever saw int32s, then int32s again.
var o = {}, y = Symbol("y"); m.set("7", "string").set(o, "object").set(y, "symbol").set(7n, "bigint").set(null, "null").set(undefined, "undefined").set(true, "true").set(7, "seven");
[7, "7", o, y, 7n, null, undefined, true, false, {}, "8", 8n, 7].forEach(function (k) { log.push(get(m, k), has(m, k), holds(s, k)); });
for (var r = 0; r < 300; r++) if (get(m, 7) !== "seven" || !has(m, 7) || holds(s, 7)) log.push("wrong at " + r);
// What the methods are called on: the other collection, no collection, a subclass, a proxy, a replaced method.
function thrown(f, x) { try { return String(f(x, 1)); } catch (e) { return e.constructor.name; } }
var get1 = Map.prototype.get, has1 = Map.prototype.has, has2 = Set.prototype.has;
function g1(x, k) { return get1.call(x, k); } function h1(x, k) { return has1.call(x, k); } function h2(x, k) { return has2.call(x, k); }
for (var r = 0; r < 300; r++) { g1(m, r); h1(m, r); h2(s, r); }
[m, s, {}, [], 1, null, undefined, "x", new WeakMap(), new Proxy(m, {}), function () {}].forEach(function (x) { log.push(thrown(g1, x), thrown(h1, x), thrown(h2, x), thrown(get, x), thrown(holds, x)); });
class Sub extends Map { } var sub = new Sub([[1, "one"], [2, undefined]]); log.push(get(sub, 1), get(sub, 2), has(sub, 2), get(sub, 3), has(sub, 3));
class Own extends Map { get(k) { return "own " + super.get(k); } } var own = new Own([[1, "one"]]); for (var r = 0; r < 200; r++) get(own, r); log.push(get(own, 1), get(own, 2), get(sub, 1));
// The right method on the wrong receiver, at sites that have seen Maps (and Sets) of several shapes: the method is the one known, what it is called on is not.
function gs(x, k) { return x.get(k); } function hs(x, k) { return x.has(k); } function ss(x, k) { return x.has(k); }
function dressed(x, n) { x["extra" + n] = n; return x; }
var maps = [0, 1, 2, 3, 4, 5].map(function (n) { return dressed(new Map([[1, n], [2, -n]]), n); }), sets = [0, 1, 2, 3, 4, 5].map(function (n) { return dressed(new Set([1, n]), n); });
for (var r = 0; r < 600; r++) { gs(maps[r % 6], r % 4); hs(maps[r % 6], r % 4); ss(sets[r % 6], r % 4); }
[new Set([1]), new WeakMap(), {}, [1, 2, 3], function () { }, new Uint8Array(4), new Date(0), new Map([[1, "right"]])].forEach(function (x) { x.get = get1; x.has = has1; var line = [thrown(gs, x), thrown(hs, x)]; x.has = has2; line.push(thrown(ss, x)); log.push(line.join()); });
log.push(gs(maps[3], 1), hs(maps[3], 3), ss(sets[3], 3));
// Looked up while a walk is open and the table changes under it.
var w = new Map(); for (var i = 0; i < 100; i++) w.set(i, i);
var seen = 0; w.forEach(function (v, k) { if (k < 100) { w.delete(k); w.set(k + 1000, v); } if (has(w, k)) seen += 1; if (get(w, k + 1000) === v) seen += 1000; if (k == 50) w.clear(); }); log.push(seen, w.size);
var u = 0; for (var e of w) { u += has(w, e[0]) ? 1 : 0; w.delete(e[0]); u += has(w, e[0]) ? 1000 : 0; } log.push(u, w.size);
// What a lookup finds is kept while the heap is collected.
var kept = new Map(); for (var i = 0; i < 200; i++) kept.set(i, { n: i, t: "t" + i });
var c = 0; for (var r = 0; r < 60; r++) for (var i = 0; i < 200; i += 9) { var f = get(kept, i); var junk = [r, i, "j" + r + i]; kept.set(i, { n: f.n, t: f.t + "" }); c += f.n + f.t.length + junk.length; } log.push(c);
// Conditions made straight from a lookup.
function pick(m, k) { return m.has(k) ? "y" : "n"; } function not(s, k) { return !s.has(k); } function both(m, s, k) { return m.has(k) && s.has(k); }
var p = ""; for (var r = 0; r < 300; r++) { var q = pick(sub, r & 3) + not(none, r) + both(sub, none, r & 3); if (r > 295) p += q; } log.push(p);
// Math.hypot.
function hyp(a, b) { return Math.hypot(a, b); }
function lengths(n) { var t = 0; for (var i = 0; i < n; i++) t += Math.hypot(i - 50, i * 0.5); return t; }
var h = 0; for (var r = 0; r < 100; r++) h += lengths(100); log.push(Math.round(h));
var parts = [0, -0, 1, -1, 3, 4, 0.1, 1e200, 1e-200, 5e-324, 1.7976931348623157e308, -7, NaN, Infinity, -Infinity];
for (var r = 0; r < 30; r++) { var line = ""; for (var i = 0; i < parts.length; i++) for (var j = 0; j < parts.length; j++) { var v = hyp(parts[i], parts[j]); line += (1 / v === -Infinity ? "-0" : v > 0 && v < Infinity && v !== Math.floor(v) ? v.toPrecision(12) : v) + " "; } if (r % 29 == 0) log.push(line); }
log.push(hyp("3", "4"), hyp(null, 5), hyp(undefined, 5), hyp({ valueOf: function () { return 6; } }, 8), hyp(), Math.hypot(1, 2, 2));
log.map(String).join("\n");
