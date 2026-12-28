"use strict";
// Small functions written into their callers: every way such a call can turn out differently from what its site saw.
var out = [];
function half(x) { return x / 2; }
function hash(a, b) { var t = Math.imul(a, 374761393) ^ Math.imul(b, 668265263); return ((t ^ t >>> 13) >>> 0) / 4294967296; }
var sq = x => x * x, pick = (a, b, c) => b, none = () => undefined, argsUsed = function (a) { return a === undefined ? -1 : a + 1; };
function caller(i, f, g) { return half(i) + hash(i, i + 1) + sq(i) + pick(i, i * 2) + (none() === undefined ? 1 : 0) + argsUsed() + argsUsed(i) + f(i) + g(i, 3); }
var s = 0;
for (var i = 0; i < 3000; i++) s += caller(i, half, hash);
out.push(s.toFixed(6));
// the callee replaced: another function of the same shape, a native, a function of another body
for (var i = 0; i < 300; i++) s += caller(i, sq, pick);
out.push(s.toFixed(6));
for (var i = 0; i < 300; i++) s += caller(i, Math.sqrt, Math.max);
out.push(s.toFixed(6));
// arguments of kinds the callee's sites never saw: the exit happens inside the written-in call
var saved = half; half = function (x) { return x / 4; };
for (var i = 0; i < 300; i++) s += caller(i, saved, hash);
half = saved; out.push(s.toFixed(6));
function mix(v) { return sq(v) + half(v); }
var parts = [];
for (var i = 0; i < 400; i++) parts.push(mix(i % 7 == 0 ? i + 0.5 : i));
for (var v of ["5", null, undefined, true, { valueOf() { return 6; } }, 2147483647, -0, NaN, 1e300]) { parts.push(String(mix(v))); parts.push(String(hash(v, v))); }
out.push(parts.join(",").length + ":" + parts.slice(-18).join(","));
// a throw inside a written-in callee, caught by the caller; its stack names the callee
function thrower(o) { return o.x + 1; }
function catcher(o) { try { return thrower(o); } catch (e) { return e instanceof TypeError ? "TypeError" : "other"; } }
var c = []; for (var i = 0; i < 400; i++) c.push(catcher(i == 399 ? null : { x: i }));
out.push(c.slice(-2).join(","));
// deep recursion through a caller with a written-in callee; a getter on the way
function leaf(n) { return n + 1; }
function rec(n) { return n == 0 ? leaf(0) : leaf(n) + rec(n - 1); }
var r = 0; for (var i = 0; i < 300; i++) r += rec(40);
out.push(r);
var obj = { get v() { return leaf(2); } }; function viaGetter() { return obj.v + leaf(1); }
var g = 0; for (var i = 0; i < 400; i++) g += viaGetter();
out.push(g);
// closures of one body with different scopes
function make(k) { return x => x + k; }
function use(f, x) { return f(x) * 2; }
var u = 0; var fs = [make(1), make(10), make(100)];
for (var i = 0; i < 1500; i++) u += use(fs[i % 3], i);
for (var i = 0; i < 1500; i++) u += use(fs[0], i);
out.push(u);
out.join("\n");
