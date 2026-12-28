// Hot callers of the array methods written in script: each call site calls a copy of the method made for it, and the
// callback is built into the copy. Many sites and callbacks, a method replaced under a hot caller, callbacks that throw,
// that change the array, that are closures of one function made again and again, and that are not functions at all.
var out = [];
function mk(n) { var a = []; for (var i = 0; i < n; i++) a.push({ kind: i % 3 ? "door" : "wall", x: i, y: (i * 7) % 11 }); return a; }
var objs = mk(40);
function nearDoor(list, n) { return list.some(t => t.kind === "door" && t.x === n); }
function allSmall(list, n) { return list.every(t => t.x < n); }
function firstAt(list, n) { const f = list.find(t => t.y === n % 11 && t.x >= n); return f ? f.x : -1; }
function indexAt(list, n) { return list.findIndex(t => t.x === n); }
function walls(list, n) { return list.filter(t => t.kind === "wall" && t.x > n).length; }
function shifted(list, n) { return list.map(t => t.x + n)[n % list.length]; }
function total(list) { let s = 0; list.forEach(t => { s += t.y; }); return s; }
function twoSites(list, n) { return (list.some(t => t.x === n) ? 1 : 0) + (list.some(t => t.y === n % 11 && t.kind === "wall") ? 2 : 0); }
function passed(list, f) { return list.some(f); }                       // one site, many callbacks
function made(list, n) { const f = t => t.x % 7 === n % 7; return list.filter(f).length + (list.some(f) ? 100 : 0); }
function thrower(list, n) { try { return list.findIndex((t, i) => { if (i === n) throw new RangeError("at " + i); return false; }); } catch (e) { return e.message; } }
function shrinker(list) { const a = list.slice(); let seen = 0; a.forEach((t, i, o) => { seen++; if (i === 3) o.length = 6; }); return seen + ":" + a.length; }
function grower(list) { const a = list.slice(0, 4); return a.map((t, i, o) => { if (i === 0) o.push(t, t); return i; }).join(""); }
function holes(n) { const a = [1, , 3, , 5]; a.length = 7; let c = 0; a.forEach(() => { c++; }); return c + ":" + a.map(v => v * n).length + ":" + a.filter(() => true).length + ":" + a.findIndex(v => v === void 0); }
function bad(list, f) { try { return String(list.some(f)); } catch (e) { return e.constructor.name; } }
function likeArray(n) { return Array.prototype.map.call({ length: 3, 0: n, 2: n + 2 }, v => v * 2).join("/"); }
function nested(list, n) { return list.filter(t => list.some(u => u.x === t.x + n && u.kind !== t.kind)).length; }
function withThis(list) { let c = 0; list.forEach(function (t) { c += this.step * (t.x & 1); }, { step: 3 }); return c; }
function run(n) {
  let s = [];
  for (let k = 0; k < n; k++) {
    s = [nearDoor(objs, k % 50), allSmall(objs, k % 60), firstAt(objs, k % 45), indexAt(objs, k % 45), walls(objs, k % 40), shifted(objs, k % 13), total(objs),
      twoSites(objs, k % 44), passed(objs, k % 2 ? t => t.x > 38 : t => t.y > 9), passed(objs, function (t) { return t.kind === "tree"; }), made(objs, k),
      thrower(objs, k % 50), shrinker(objs), grower(objs), holes(k % 5), bad(objs, k % 3 ? null : 7), bad(objs, {}), likeArray(k), nested(objs, k % 4), withThis(objs)].join(",");
  }
  return s;
}
out.push(run(400));
// A method replaced while its callers are hot: the caller's check of the callee fails and the new one is called.
var realSome = Array.prototype.some, realMap = Array.prototype.map, calls = 0;
Array.prototype.some = function (f) { calls++; return "replaced"; };
Array.prototype.map = function (f) { calls++; return ["replaced"]; };
out.push(nearDoor(objs, 4), twoSites(objs, 1), shifted(objs, 2), passed(objs, t => true), calls);
Array.prototype.some = realSome; Array.prototype.map = realMap;
out.push(run(60));
// The same callers with another kind of receiver: an array-like, a subclass, a proxy, a typed array.
class Sub extends Array {}
var sub = Sub.from(objs), like = { length: 3, 0: objs[0], 1: objs[1], 2: objs[2] };
var asked = 0, proxied = new Proxy(objs.slice(0, 5), { get(t, k, r) { asked++; return Reflect.get(t, k, r); } });
for (var r = 0; r < 30; r++) out.push([nearDoor(sub, r), walls(sub, r), shifted(sub, r) , sub.filter(t => t.x < 3) instanceof Sub, Array.prototype.some.call(like, t => t.x === r), nearDoor(proxied, r % 6), total(proxied)].join(","));
out.push(asked > 0, run(30));
String(out.join("|"))
