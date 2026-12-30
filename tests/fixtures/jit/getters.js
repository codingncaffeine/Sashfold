// A typed array's length and a Map's and a Set's size, read without a call of their getters, and every way such a read turns out otherwise.
var log = [];
function len(a) { return a.length; }
function total(a) { var t = 0; for (var i = 0; i < a.length; i++) t += a[i]; return t; }
function size(m) { return m.size; }
function mixed(a) { return a.length; }
function other(a) { return a.length; }
function track(a) { return a.length; }
function small(a) { return a.length; }
// One kind of array, warm; its length in a loop's condition.
var u = new Uint8Array(100); for (var i = 0; i < 100; i++) u[i] = i;
var t = 0; for (var r = 0; r < 500; r++) t += len(u) + total(u); log.push(t);
log.push(len(new Uint8Array(0)), len(new Uint8Array(7)), len(new Uint8Array(new ArrayBuffer(16), 5)), len(new Uint8Array(new ArrayBuffer(16), 5, 3)), len(new Uint8Array(3000000)));
// Every kind at one site.
var kinds = [Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array, Float16Array, Float32Array, Float64Array, BigInt64Array, BigUint64Array];
for (var r = 0; r < 60; r++) for (var k = 0; k < kinds.length; k++) { var n = mixed(new kinds[k](k * 3 + r % 2)); if (r > 57) log.push(n); }
// Each kind at a site of its own, whole and as a part of a buffer.
kinds.forEach(function (K) { var f = new Function("a", "return a.length;"), b = new ArrayBuffer(64), v = new K(b, 8, 4), s = 0; for (var r = 0; r < 300; r++) s += f(v) + f(new K(b)); log.push(s); });
// A view that follows its buffer's end, a buffer that shrinks under a view, and one given away.
var rb = new ArrayBuffer(32, { maxByteLength: 64 }), fixed = new Int32Array(rb, 8, 4), follows = new Int32Array(rb, 8), at = new Int32Array(rb, 32);
var warm = 0; for (var r = 0; r < 400; r++) warm += track(fixed); log.push(warm);
log.push(track(fixed), track(follows), track(at)); rb.resize(24); log.push(track(fixed), track(follows), track(at)); rb.resize(23); log.push(track(fixed), track(follows), track(at));
rb.resize(4); log.push(track(fixed), track(follows), track(at)); rb.resize(64); log.push(track(fixed), track(follows), track(at));
for (var r = 0; r < 400; r++) { rb.resize(r % 64); warm += track(fixed) * 3 + track(follows) + track(at); } log.push(warm);
var gone = new Float64Array(8); for (var r = 0; r < 300; r++) other(gone); log.push(other(gone)); gone.buffer.transfer(); log.push(other(gone), gone.byteLength);
var none = new Uint16Array(0); for (var r = 0; r < 300; r++) t += small(none); log.push(small(none), small(new Uint16Array(2)));
// The receivers that are none, and those with a length of their own.
function why(f, x) { try { return String(f(x)); } catch (e) { return e.constructor.name; } }
var own = new Uint8Array(5); Object.defineProperty(own, "length", { value: "own" });
var fake = Object.create(Uint8Array.prototype);
class Sub extends Uint8Array { } class Told extends Uint8Array { get length() { return "told " + super.length; } }
[own, fake, new Sub(6), new Told(6), [1, 2], "abc", { length: 9 }, {}, 5, null, undefined, function (a, b) { }, new Proxy(u, {}), Uint8Array.prototype, new DataView(new ArrayBuffer(4)), u].forEach(function (x) { log.push(why(len, x)); });
for (var r = 0; r < 300; r++) if (len(u) !== 100) log.push("wrong at " + r);
// Every other kind of object given a typed array's prototype, at a site that has only seen typed arrays: an array and a string keep a length of their own.
function given(x) { return Object.setPrototypeOf(x, Uint8Array.prototype); } function passed() { return arguments; }
[function () { return given([1, 2, 3]); }, function () { return given(new String("four")); }, function () { return given(passed(1, 2)); }, function () { return given({}); }, function () { return given(new Date(0)); },
  function () { return given(new Map()); }, function () { return given(new DataView(new ArrayBuffer(8))); }, function () { return given(new ArrayBuffer(8)); }, function () { return Object.create(Uint8Array.prototype); },
  function () { return Reflect.construct(Object, [], Uint8Array); }, function () { return Reflect.construct(Array, [1, 2, 3, 4, 5], Uint8Array); }, function () { return Reflect.construct(String, ["six666"], Uint8Array); }].forEach(function (make) {
  var f = new Function("a", "return a.length;"), g = new Function("a", "'use strict'; a.length = 1; return a.length;"); for (var r = 0; r < 400; r++) { f(u); if (r < 40) why(g, u); }
  log.push([why(f, make()), why(f, u), why(f, make()), why(g, make()), why(g, u)].join());
});
// A site that has seen typed arrays and objects that only look like them from the start: each of those throws every time.
function many(a) { return a.length; } var others = [Object.create(Uint8Array.prototype), given(new Map()), given(new DataView(new ArrayBuffer(8))), given(function () { })], right = 0;
others.forEach(function (x) { var f = new Function("a", "return a.length;"), n = 0; for (var r = 0; r < 400; r++) { if (why(f, u) === "100") n += 1000; if (why(f, x) === "TypeError") n++; } log.push(n); });
for (var r = 0; r < 800; r++) { if (why(many, u) === "100") right += 1000; if (why(many, others[r % 4]) === (r % 4 === 3 ? "0" : "TypeError")) right++; } log.push(right);
// The sizes.
var m = new Map(), s = new Set(), sum = 0; for (var r = 0; r < 500; r++) { m.set(r % 90, r); s.add(r % 70); if (r % 50 == 49) { m.delete(3); s.clear(); } sum += size(m) * 1000 + size(s); } log.push(sum);
[m, s, new WeakMap(), {}, new (class extends Map { })([[1, 2]]), Object.create(Map.prototype), Map.prototype, 1, null, m].forEach(function (x) { log.push(why(size, x)); });
// The getters called by hand, on the right receiver and on others.
var proto = Object.getPrototypeOf(Uint8Array.prototype), was = Object.getOwnPropertyDescriptor(proto, "length"), get = was.get;
function by(x) { return get.call(x); } for (var r = 0; r < 300; r++) by(u); log.push(by(u), why(by, []), why(by, m), get.name, get.length, typeof was.set, was.enumerable, was.configurable);
var got = Object.getOwnPropertyDescriptor(Map.prototype, "size").get; log.push(got.name, got.length, got.call(m), why(function (x) { return got.call(x); }, s));
// The getter replaced under warm code: by another getter, by none, by a value, by one further down the chain; then put back.
function hot(a) { return a.length; } function sums(a, n) { var t = 0; for (var i = 0; i < n; i++) { t += a.length; if (i === 40 && n === 77) swap(); } return t; }
function swap() { Object.defineProperty(proto, "length", { get: function () { return 1000; }, configurable: true }); }
for (var r = 0; r < 400; r++) hot(u) + sums(u, 50); log.push(hot(u), sums(u, 50));
log.push(sums(u, 77), hot(u), len(u)); Object.defineProperty(proto, "length", { get: undefined, configurable: true }); log.push(hot(u), len(u));
Object.defineProperty(proto, "length", was); log.push(hot(u), len(u), sums(u, 50));
Object.defineProperty(proto, "length", { value: "value", configurable: true }); log.push(hot(u)); Object.defineProperty(proto, "length", was); log.push(hot(u));
Object.defineProperty(proto, "length", { get: Object.getOwnPropertyDescriptor(proto, "byteLength").get, configurable: true }); log.push(hot(new Uint16Array(4)), hot(u)); Object.defineProperty(proto, "length", was);
Object.defineProperty(Uint8Array.prototype, "length", { get: function () { return "nearer"; }, configurable: true }); log.push(hot(u)); delete Uint8Array.prototype.length; log.push(hot(u));
delete proto.length; log.push(hot(u)); Object.defineProperty(proto, "length", was); for (var r = 0; r < 300; r++) hot(u); log.push(hot(u));
Object.setPrototypeOf(Uint8Array.prototype, { length: "elsewhere" }); log.push(hot(u)); Object.setPrototypeOf(Uint8Array.prototype, proto); log.push(hot(u));
var msize = Object.getOwnPropertyDescriptor(Map.prototype, "size"); Object.defineProperty(Map.prototype, "size", { get: function () { return "swapped"; }, configurable: true }); log.push(size(m), size(s)); Object.defineProperty(Map.prototype, "size", msize); log.push(size(m));
log.map(String).join("\n");
