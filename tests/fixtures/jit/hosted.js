// The array methods written in script: holes, changes during the walk, inherited indices, proxies, getters, `this`.
var log = [];
function note() { log.push(Array.prototype.slice.call(arguments).join(",")); }
function each(name, target, f, thisArg) { try { const r = thisArg === undefined ? Array.prototype[name].call(target, f) : Array.prototype[name].call(target, f, thisArg); note(name, Array.isArray(r) ? "[" + r.length + ":" + Object.keys(r).join("/") + ":" + r.join(";") + "]" : String(r)); } catch (e) { note(name, "threw", e && e.constructor ? e.constructor.name : String(e)); } }
var names = ["forEach", "some", "every", "find", "findIndex", "filter", "map"];
for (var round = 0; round < 12; round++) {
  log = [];
  for (const name of names) {
    // holes and undefined
    each(name, [1, , 3, undefined, 5], function (v, k) { note(" ", name, k, String(v)); return name === "every"; });
    // inherited index under a hole
    Array.prototype[1] = "proto"; each(name, [1, , 3], function (v, k) { note(" ", name, k, String(v)); return name === "every"; }); delete Array.prototype[1];
    // the array changed during the walk: shortened, lengthened, an element deleted, one replaced
    var a = [1, 2, 3, 4, 5]; each(name, a, function (v, k, o) { note(" ", k, String(v)); if (k === 1) o.length = 3; return name === "every"; });
    a = [1, 2, 3]; each(name, a, function (v, k, o) { note(" ", k, String(v)); if (k === 0) o.push(9, 9); return name === "every"; });
    a = [1, 2, 3, 4]; each(name, a, function (v, k, o) { note(" ", k, String(v)); if (k === 0) { delete o[2]; o[3] = "new"; } return name === "every"; });
    // early results
    each(name, [5, 6, 7, 8], function (v, k) { note(" ", k); return v === 7; });
    each(name, [5, 6, 7, 8], function (v, k) { note(" ", k); return v !== 7; });
    each(name, [], function () { note("never"); return true; });
    // an array-like, a string, a typed array, numbers as this
    each(name, { length: 3, 0: "a", 2: "c" }, function (v, k) { note(" ", k, String(v)); return name === "every"; });
    each(name, "xyz", function (v, k, o) { note(" ", k, v, typeof o); return name === "every"; });
    each(name, new Uint8Array([7, 8]), function (v, k) { note(" ", k, v); return name === "every"; });
    each(name, 5, function () { note("never"); return true; });
    each(name, { length: "2", 0: "a", 1: "b" }, function (v, k) { note(" ", k, v); return name === "every"; });
    each(name, { length: -3, 0: "a" }, function () { note("never"); return true; });
    each(name, { length: 2.9, 0: "a", 1: "b", 2: "c" }, function (v, k) { note(" ", k, v); return name === "every"; });
    // getters and the order of what a proxy is asked
    var g = [1, 2, 3]; Object.defineProperty(g, 1, { get() { note(" ", "getter"); return "got"; } });
    each(name, g, function (v, k) { note(" ", k, String(v)); return name === "every"; });
    var asked = []; var p = new Proxy([1, , 3], { has(t, key) { asked.push("has:" + String(key)); return key in t; }, get(t, key, r) { asked.push("get:" + String(key)); return Reflect.get(t, key, r); } });
    each(name, p, function (v, k) { return name === "every"; }); note(asked.join(" "));
    var lenAsked = []; each(name, { get length() { lenAsked.push("length"); return 2; }, get 0() { lenAsked.push("0"); return "a"; }, get 1() { lenAsked.push("1"); return "b"; } }, function () { lenAsked.push("call"); return name === "every"; }); note(lenAsked.join(" "));
    // this: given, missing (strict and sloppy callbacks), a primitive
    each(name, [1, 2], function (v) { "use strict"; note(" ", typeof this, String(this && this.tag)); return name === "every"; }, { tag: "T" });
    each(name, [1], function () { "use strict"; note(" ", String(this)); return name === "every"; });
    each(name, [1], function () { note(" ", this === globalThis); return name === "every"; });
    each(name, [1], function () { "use strict"; note(" ", typeof this, String(this)); return name === "every"; }, 7);
    each(name, [1], function () { note(" ", typeof this, String(this)); return name === "every"; }, 7);
    each(name, [1], () => { note(" ", "arrow"); return name === "every"; }, { tag: "ignored" });
    each(name, [1], function () { "use strict"; note(" ", String(this)); return name === "every"; }, null);
    // what is not callable, and when that is found out
    each(name, { get length() { note(" ", "length read"); return 0; } }, 5);
    each(name, [1], undefined); each(name, [1], {}); each(name, null, function () {}); each(name, undefined, function () {});
    // the callback throws
    each(name, [1, 2, 3], function (v, k) { if (k === 1) throw new RangeError("stop"); return name === "every"; });
    // the callback's result is only asked for its truth
    each(name, [0, 1], function (v) { return v ? "" : name === "every" ? {} : 0; });
    each(name, [1, 2], function (v) { return name === "every" ? 1 : NaN; });
  }
  // filter and map: what they make
  for (const name of ["filter", "map"]) {
    class Sub extends Array {}
    const sub = Sub.from([1, 2, 3, 4]); const made = sub[name](v => name === "map" ? v * 2 : v % 2); note(name, made instanceof Sub, made.length, made.join());
    class Odd extends Array { static get [Symbol.species]() { return function (n) { note(" ", "species called", n); this.length = 0; this.seen = []; return new Proxy(this, { defineProperty(t, key, d) { t.seen.push(String(key)); return Reflect.defineProperty(t, key, d); } }); }; } }
    const odd = Odd.from([5, 6, 7]); const viaProxy = odd[name](v => name === "map" ? v + 1 : v > 5); note(name, viaProxy.seen.join("/"), viaProxy[0], viaProxy[1]);
    const nulled = [1, 2, 3]; nulled.constructor = { [Symbol.species]: null }; note(name, Array.isArray(nulled[name](v => v)), nulled[name](v => v).length);
    const undef = [1, 2, 3]; undef.constructor = undefined; note(name, undef[name](v => v > 1).join());
    const bad = [1, 2, 3]; bad.constructor = 5; try { bad[name](v => v); note("no throw"); } catch (e) { note(name, e.constructor.name); }
    const frozen = [1, 2, 3]; frozen.constructor = { [Symbol.species]: function () { return Object.freeze({}); } }; try { frozen[name](v => v); note("no throw"); } catch (e) { note(name, e.constructor.name); }
    const holes = [1, , 3, , ,]; const out = holes[name](v => name === "map" ? v * 10 : true); note(name, out.length, Object.keys(out).join("/"), 1 in out);
    const grown = [1, 2, 3]; note(name, grown[name]((v, k, o) => { if (k === 0) o.push(4, 5); return name === "map" ? v : true; }).join());
    const cut = [1, 2, 3, 4]; const cutOut = cut[name]((v, k, o) => { if (k === 0) o.length = 2; return name === "map" ? v : true; }); note(name, cutOut.length, Object.keys(cutOut).join("/"));
    note(name, Array.prototype[name].call({ length: 3, 0: "a", 2: "c" }, v => name === "map" ? v + "!" : true).length);
    note(name, Array.prototype[name].call("ab", v => name === "map" ? v + v : v === "b").join());
    if (name === "map") { try { Array.prototype[name].call({ length: 2 ** 32 }, v => v); note("no throw"); } catch (e) { note(name, "long", e.constructor.name); } }
    try { [1, 2, 3][name](v => { throw new SyntaxError("x"); }); } catch (e) { note(name, e.constructor.name); }
    const big = []; for (let i = 0; i < 300; i++) big.push(i); note(name, big[name](v => name === "map" ? v + 1 : v % 7 === 0).length, big[name]((v) => v).length);
  }
  // the functions themselves
  for (const name of names) {
    const f = Array.prototype[name];
    note(name, f.length, f.name, typeof f, Object.getOwnPropertyNames(f).sort().join("+"), "prototype" in f, Object.getPrototypeOf(f) === Function.prototype);
    const d = Object.getOwnPropertyDescriptor(Array.prototype, name); note(d.writable, d.enumerable, d.configurable);
    const l = Object.getOwnPropertyDescriptor(f, "length"); note(l.value, l.writable, l.enumerable, l.configurable);
    try { new f(function () {}); note("constructed"); } catch (e) { note(e.constructor.name); }
    try { Reflect.construct(f, []); note("constructed"); } catch (e) { note(e.constructor.name); }
    note(/\[native code\]/.test(Function.prototype.toString.call(f)));
  }
  // a hot caller: the callback written where it is passed
  var objs = []; for (let i = 0; i < 50; i++) objs.push({ kind: i % 3 ? "door" : "wall", x: i });
  var total = 0;
  for (let n = 0; n < 60; n++) { if (objs.some(t => t.kind === "door" && t.x === n)) total++; if (objs.every(t => t.x >= 0)) total += 2; const f = objs.find(t => t.x === n); total += f ? f.x : 0; total += objs.findIndex(t => t.x === n * 2); objs.forEach(t => { total += t.x & 1; }); total += objs.filter(t => t.kind === "wall" && t.x > n).length; total += objs.map(t => t.x + n)[7]; }
  note(total);
}
String(log.join("\n"))
