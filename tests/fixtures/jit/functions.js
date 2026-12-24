// Calls between script functions at hot sites, in every shape a call takes: plain and method calls, `this` of
// each kind in sloppy and strict functions and in arrows, arguments missing and extra, recursion to the limit
// and back, throws caught in the callee, in the caller and several frames up, callbacks run by built-ins in
// the middle of a chain of calls, getters, generators, and functions that are first called when already deep.
var out = [];
function show(v) { return v === globalThis ? 'global' : typeof v === 'object' && v !== null ? 'obj:' + Object.prototype.toString.call(v) : typeof v === 'symbol' ? 'sym' : String(v); }
function sloppy() { return show(this) + '/' + typeof this; }
function strict() { 'use strict'; return show(this) + '/' + typeof this; }
var arrow = () => show(this) + '/' + typeof this;
var holder = { sloppy: sloppy, strict: strict, arrow: arrow, inner() { var a = () => show(this === holder); return a(); } };
var thises = [undefined, null, 5, 'str', true, 10n, Symbol.iterator, holder, [1], sloppy];
function thisSweep() { var r = [];
  for (var i = 0; i < thises.length; i++) { var t = thises[i]; r.push(sloppy.call(t), strict.call(t), arrow.call(t)); }
  r.push(sloppy(), strict(), arrow(), holder.sloppy() === 'obj:[object Object]/object', holder.strict() === holder.sloppy(), holder.arrow(), holder.inner());
  return r.join(','); }
var ts = ''; for (var n = 0; n < 30; n++) ts = thisSweep(); out.push(ts);
// arguments: missing, extra, rest, defaults, the arguments object
function three(a, b, c) { return [a, b, c, arguments.length].join(':'); }
function rest(a, ...more) { return a + '|' + more.join('+'); }
function defaults(a, b = a + 1, c = b * 2) { return a + ',' + b + ',' + c; }
function argsSweep(i) { return [three(), three(i), three(i, i + 1, i + 2, i + 3), rest(), rest(i, 1, 2), defaults(i), defaults(i, undefined, 7), defaults()].join(' '); }
var as = ''; for (var m = 0; m < 30; m++) as = argsSweep(m); out.push(as);
// chains of calls with work between them, results of every kind
function leaf(x) { return x & 1 ? x * 1.5 : x & 2 ? 'even' + x : x & 4 ? null : undefined; }
function mid(x) { var r = leaf(x); return typeof r === 'number' ? r + leaf(x + 1) : r; }
function top(n) { var acc = []; for (var i = 0; i < n; i++) acc.push(String(mid(i))); return acc.join(','); }
var tp = ''; for (var k = 0; k < 30; k++) tp = top(12); out.push(tp);
// recursion: deep and back, to the limit and recovered from, mutual
function depth(n) { return n === 0 ? 0 : 1 + depth(n - 1); }
function even(n) { return n === 0 ? true : odd(n - 1); } function odd(n) { return n === 0 ? false : even(n - 1); }
out.push(depth(2000) + ',' + even(3001) + ',' + odd(3001));
function forever(n) { return forever(n + 1) + 1; }
var limits = []; for (var q = 0; q < 1; q++) { try { forever(0); limits.push('no'); } catch (e) { limits.push(e instanceof RangeError ? 'RangeError' : 'other'); } limits.push(depth(100)); }
out.push(limits.join(','));
// throws: caught in the callee, in the caller, and four frames up; finally blocks on the way; then calls go on
function thrower(kind, x) { if (kind === 1) throw new TypeError('t' + x); if (kind === 2) { try { throw new Error('inner'); } catch (e) { return 'caught-in-callee'; } } return 'ok' + x; }
function pass1(kind, x, log) { try { return thrower(kind, x); } finally { log.push('f1'); } }
function pass2(kind, x, log) { return pass1(kind, x, log) + '!'; }
function pass3(kind, x, log) { try { return pass2(kind, x, log); } finally { log.push('f3'); } }
function catcher(kind, x) { var log = []; var r; try { r = pass3(kind, x, log); } catch (e) { r = e.constructor.name + ':' + e.message; } return r + '[' + log.join('') + ']'; }
var th = []; for (var w = 0; w < 60; w++) th[w % 6] = catcher(w % 3, w); out.push(th.join(' '));
function returnsInFinally(x) { try { return leaf(x); } finally { if (x === 7) return 'overridden'; } }
var rf = []; for (var v = 0; v < 45; v++) rf[v % 9] = String(returnsInFinally(v % 9)); out.push(rf.join(','));
// callbacks run by built-ins in the middle of a chain, and calls made from inside them
function sumWith(list, f) { var s = 0; list.forEach(function (v) { s += f(v); }); return s; }
function outer(n) { var list = [1, 2, 3, 4]; var s = 0; for (var i = 0; i < n; i++) s += sumWith(list, function (v) { return mid(v + i) === undefined ? 1 : depth(v); }); return s; }
out.push(outer(40));
var sorted = []; for (var z = 0; z < 10; z++) sorted = [5, 3, 9, 1, 7].sort(function (a, b) { return depth(a) - depth(b); }); out.push(sorted.join(''));
var o = { get g() { return depth(3) + this.k; }, set s(v) { this.k = depth(v); }, k: 1, valueOf() { return depth(4); }, toString() { return 'S' + depth(2); } };
function accessors(i) { o.s = i % 5; return o.g + (o + 1) + `${o}` + [o].join(); }
var ac = ''; for (var y = 0; y < 40; y++) ac = accessors(y); out.push(ac);
// generators and async bodies calling plain functions and being called from them
function* gen(n) { for (var i = 0; i < n; i++) yield mid(i); return depth(n); }
function drain(n) { var r = []; for (var x of gen(n)) r.push(String(x)); return r.join('.'); }
var dr = ''; for (var u = 0; u < 12; u++) dr = drain(6); out.push(dr);
// a function first called when the callers are already hot, and one whose body changes what it calls
function late(x) { return 'late' + x; } var slots = [leaf, mid, depth, late, function (x) { return -x; }, Math.abs, String];
function caller(f, x) { return f(x); }
var mixed = []; for (var s = 0; s < 140; s++) mixed[s % 7] = String(caller(slots[s % 7], s % 7)); out.push(mixed.join(','));
function notCallable(f) { try { return f(1); } catch (e) { return e instanceof TypeError ? 'TypeError' : 'other'; } }
var nc = []; var bad = [leaf, undefined, null, 5, {}, 'str', leaf]; for (var b = 0; b < 70; b++) nc[b % 7] = String(notCallable(bad[b % 7])); out.push(nc.join(','));
class Base { constructor(x) { this.x = x; } get() { return this.x; } static make(x) { return new this(x); } }
class Derived extends Base { get() { return super.get() * 2; } }
function classes(i) { var d = Derived.make(i); return d.get() + new Base(i).get(); }
var cl = 0; for (var c = 0; c < 40; c++) cl += classes(c); out.push(cl);
try { Base(); out.push('called a class'); } catch (e) { out.push(e instanceof TypeError ? 'TypeError' : 'other'); }
var text = out.join('\n'); var hash = 0; for (var hh = 0; hh < text.length; hh++) hash = (Math.imul(hash, 31) + text.charCodeAt(hh)) | 0;
hash + '\n' + text;
