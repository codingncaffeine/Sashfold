// Bindings of a module, read by its functions: their values are named in
// optimized code, and every way such a value changes afterwards has to be seen.
const out = [];
// Constants, functions and classes that never change.
const K = 7, NAME = "tile", BIG = 2 ** 40, HALF = 0.5, FLAG = true, SYM = Symbol("s"), TABLE = [3, 1, 4, 1, 5, 9, 2, 6];
function half(x) { return x * HALF; }
function pick(i) { return TABLE[i & 7] + K; }
class Grid { constructor(w) { this.w = w; this.cells = new Array(w).fill(1); } at(x) { return this.cells[x % this.w] + half(x); } static make(w) { return new Grid(w); } }
function sum(n) { let s = 0; const g = Grid.make(8); for (let i = 0; i < n; i++) s += pick(i) + g.at(i) + (FLAG ? 1 : 0) + NAME.length + (typeof SYM === "symbol" ? 1 : 0) + BIG / BIG; return s; }
out.push(sum(3000));

// A let that keeps changing, read by a hot function and written by another.
let state = 0, label = "a";
function read() { return state; }
function bump() { state += 1; if (state % 500 === 0) label += "b"; }
function tag() { return label; }
let seen = 0; for (let i = 0; i < 4000; i++) { bump(); seen += read() + tag().length; }
out.push(seen, state, label.length);

// A function binding given another function after its callers were optimized: of another body, then another closure of the same body.
let op = function (x) { return x + 1; };
function apply(x) { return op(x); }
let total = 0; for (let i = 0; i < 3000; i++) total += apply(i);
op = function (x) { return x * 2; };
for (let i = 0; i < 3000; i++) total += apply(i);
const make = k => function (x) { return x + k; };
op = make(10); for (let i = 0; i < 2000; i++) total += apply(i);
op = make(20); for (let i = 0; i < 2000; i++) total += apply(i);
out.push(total);

// A variable undefined when its readers are first optimized, given its value later, then set to null and back.
let late;
function useLate(x) { return late === undefined ? -1 : late === null ? -2 : late.v + x; }
let lates = 0; for (let i = 0; i < 2500; i++) lates += useLate(i);
late = { v: 5 }; for (let i = 0; i < 2500; i++) lates += useLate(i);
late = null; for (let i = 0; i < 100; i++) lates += useLate(i);
late = { v: 9 }; for (let i = 0; i < 2500; i++) lates += useLate(i);
out.push(lates);

// A number that changes its kind: an int32, a double, a string.
let unit = 2;
function scaled(x) { return x * unit; }
let kinds = ""; for (const u of [2, 2, 2.5, 2.5, "3", 4]) { unit = u; let s = 0; for (let i = 0; i < 1500; i++) s += scaled(i); kinds += s + ";"; }
out.push(kinds);

// A dead zone that a hot reader meets after it has been optimized for an initialized binding of another scope.
function zone(early) { if (early) return typeof inner === "undefined" ? "u" : "d"; let v = "ok"; try { v = cold; } catch (e) { v = e.constructor.name; } return v; }
let zones = ""; for (let i = 0; i < 3; i++) zones += zone(false);
let cold = "warm";
for (let i = 0; i < 2000; i++) zone(false);
out.push(zones + zone(false));

// Closures of one body whose scopes differ: made per turn of a loop in a function that has no environment of its own.
function makers(seed) { const made = []; for (let r = 0; r < 3; r++) { let base = seed + r; made.push(() => base * 2 + K); } return made; }
let closed = 0; for (let round = 0; round < 800; round++) { for (const f of makers(round)) closed += f(); }
out.push(closed);

// A method known as one function object, and the same site given a function of the same body from another class object.
class A { val(x) { return x + K; } } class B extends A {}
const a = new A, b = new B;
function callVal(o, x) { return o.val(x); }
let vals = 0; for (let i = 0; i < 3000; i++) vals += callVal(i & 1 ? a : b, i);
const C = class { val(x) { return x - 1; } }; const c = new C;
for (let i = 0; i < 2000; i++) vals += callVal(i % 3 ? a : c, i);
A.prototype.val = function (x) { return x * 3; };
for (let i = 0; i < 2000; i++) vals += callVal(i & 1 ? a : b, i);
out.push(vals);

// Callbacks: one made once and kept, one made anew at each call.
const keep = x => x % 3 === 0;
function countKept(arr) { let n = 0; for (let i = 0; i < arr.length; i++) if (keep(arr[i])) n++; return n; }
function countFresh(arr, m) { return arr.filter(x => x % m === 0).length; }
const nums = []; for (let i = 0; i < 60; i++) nums.push(i);
let counts = 0; for (let i = 0; i < 400; i++) counts += countKept(nums) + countFresh(nums, 2 + (i & 3));
out.push(counts);

// A function that reads its own name's binding and calls itself.
function fact(n) { return n < 2 ? 1 : n * fact(n - 1); }
let facts = 0; for (let i = 0; i < 2000; i++) facts += fact(8 + (i & 3)) % 1000;
out.push(facts);
// A class made inside a function, with the module's names read before, inside and after its scope.
function withClass(n) { let s = half(n) + K; class Local { static twice(x) { return x * 2 + K; } get v() { return TABLE[2]; } } s += Local.twice(n) + new Local().v; { let inner = n + K; s += inner; } return s + pick(n); }
let classes = 0; for (let i = 0; i < 1500; i++) classes += withClass(i);
out.push(classes);

globalThis.answer = out.join(" | ");
