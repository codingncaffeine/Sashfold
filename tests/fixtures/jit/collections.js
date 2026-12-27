// Map and Set through every kind of key, growth, removal, iteration order; literals, destructuring, templates.
var out = [];
function run(round) {
  var m = new Map(), s = new Set();
  for (var i = 0; i < 300; i++) { m.set(i * 7 - 500, i); s.add(i % 37); m.set("k" + i, i * 2); m.set(i + 0.5, -i); }
  m.set(-0, "zero"); m.set(NaN, "nan"); m.set(null, "null"); m.set(undefined, "undef"); m.set(true, "t"); m.set(false, "f");
  var o1 = {}, o2 = {}; m.set(o1, 1); m.set(o2, 2); m.set(10n, "big"); m.set(Symbol.iterator, "sym");
  var acc = 0;
  for (var i = 0; i < 300; i++) { acc += m.get(i * 7 - 500) + m.get("k" + i) + m.get(i + 0.5) + (m.has(i) ? 1 : 0) + (s.has(i) ? 3 : 0); }
  acc += m.get(0) === "zero" ? 1 : 100; acc += m.get(+0) === "zero" ? 1 : 100; acc += m.get(0/0) === "nan" ? 1 : 100;
  acc += m.get(null).length + m.get(undefined).length + m.get(true).length + m.get(o1) + m.get(o2) + m.get(10n).length + m.get(Symbol.iterator).length;
  acc += m.get({}) === undefined ? 1 : 100; acc += m.get("k" + 5) === 10 ? 1 : 100; acc += m.get(`k${7}`) === 14 ? 1 : 100;
  for (var i = 0; i < 300; i += 2) { m.delete(i * 7 - 500); s.delete(i % 37); }
  for (var i = 0; i < 300; i++) acc += (m.has(i * 7 - 500) ? 1 : 0) + (s.has(i % 37) ? 2 : 0);
  for (var i = 0; i < 50; i++) m.set(i * 7 - 500, "again" + i);
  var order = []; var n = 0; for (var [k, v] of m) { if (n++ % 97 == 0) order.push(String(k) + "=" + String(v)); }
  var so = []; for (var v of s) so.push(v);
  // not a Map: the methods called on other things
  var threw = 0;
  try { Map.prototype.get.call({}, 1); } catch (e) { threw += e instanceof TypeError ? 1 : 100; }
  try { Set.prototype.has.call(m, 1); } catch (e) { threw += e instanceof TypeError ? 1 : 100; }
  try { Map.prototype.set.call(s, 1, 2); } catch (e) { threw += e instanceof TypeError ? 1 : 100; }
  class M2 extends Map { get(k) { return super.get(k) + "!"; } }
  var m2 = new M2([[1, "a"]]); 
  var chain = new Set().add(1).add(2).add(1), cm = new Map().set(1, 2).set(3, 4);
  m.clear(); m.set(1, 1);
  return [acc, m.size, s.size, order.join("|"), so.join(","), threw, m2.get(1), Map.prototype.get.call(m2, 1), chain.size, cm.size, m.get(1), m.has(2)].join(";");
}
function lit(a, b) {
  var p = [a, b, a + b]; var q = { x: a, y: b, sum: a + b, name: "n" + a }; var [u, v, w, z] = p; var [h] = p; var [, second] = p; var [f, ...rest] = p;
  var { x, y } = q; var key = `${a},${b}`; var key2 = `<${a}|${b}|${a / 2}|${q.name}|${null}|${undefined}|${true}>`;
  var nested = [[a, b], [b, a]]; var t = 0; for (var [i, j] of nested) t += i * 10 + j;
  var e = []; var [e1] = e; var str = "xy"; var [c1, c2, c3] = str;
  var holes = [1, , 3]; var [h1, h2, h3] = holes;
  var obj2 = { a, b, ["c" + a]: 1, a: 5, get g() { return 7; }, m() { return 8; }, __proto__: { inherited: 9 } };
  return [u, v, w, z, h, second, f, rest.length, x, y, key, key2, t, e1, c1, c2, c3, h1, h2, h3, obj2.a, obj2.b, obj2["c" + a], obj2.g, obj2.m(), obj2.inherited, Object.keys(obj2).join(""), JSON.stringify(q)].join(";");
}
for (var r = 0; r < 400; r++) { var x1 = run(r); if (r % 133 == 0) out.push(x1); var x2 = lit(r, r * 3 - 7); if (r % 57 == 0) out.push(x2); }
// array iteration changed under a walk, and a patched iterator
var saved = Array.prototype[Symbol.iterator];
function destr(p) { var [a, b] = p; return a + b; }
var d = 0; for (var r = 0; r < 300; r++) d += destr([r, 1]);
Array.prototype[Symbol.iterator] = function* () { yield 100; yield 200; };
d += destr([1, 2]); Array.prototype[Symbol.iterator] = saved; d += destr([1, 2]);
Object.defineProperty(Object.prototype, "zz", { set(v) { out.push("setter ran"); }, configurable: true });
function mk(v) { return { zz: v, w: 1 }; }
for (var r = 0; r < 300; r++) { var o = mk(r); if (r == 299) out.push(Object.keys(o).join("") + o.zz); }
var plain = {}; plain.zz = 5; out.push(Object.keys(plain).length);
delete Object.prototype.zz;
out.push(d);
out.join("\n");
