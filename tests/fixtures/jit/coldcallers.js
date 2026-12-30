// Functions called a few times that spend their time in an array method: the
// steps the method's loop takes count toward optimized code for its caller,
// and a callback that reads objects of many shapes is built into the loop.
var out = [];
function shaped(i) {
  const o = {};
  if (i % 2) o["a" + (i % 11)] = i;
  if (i % 3 === 0) o.side = "n";
  o.kind = i % 7 === 0 ? "door" : i % 5 === 0 ? "gate" : "wall";
  if (i % 13 === 0) o["b" + (i % 17)] = 1;
  o.x = i % 100; o.y = (i / 100) | 0;
  return o;
}
var objects = [];
for (var i = 0; i < 6000; i++) objects.push(shaped(i));
function near(list, n, m) { return list.some(t => (t.kind === "door" || t.kind === "gate") && Math.abs(t.x - n) <= 1 && Math.abs(t.y - m) <= 1); }
function count(list, k) { let c = 0; list.forEach(t => { if (t.kind === k) c++; }); return c; }
function place(list, n) { return list.findIndex(t => t.x === n && t.y === 41); }
function sides(list) { return list.filter(t => t.side !== undefined).length; }
function inherited(list) { return list.every(t => t.common === 5); }
function round(n) { return [near(objects, 200, n), near(objects, n, n), count(objects, "door"), place(objects, n), sides(objects), inherited(objects)].join(","); }
Object.prototype.common = 5;
for (var r = 0; r < 14; r++) out.push(round(r));
// What the callbacks read changes under the code: a shape no read has seen,
// a getter, one that throws, a proxy, a value that is no object, and the
// inherited property itself.
objects.push(Object.assign(Object.create({ kind: "door" }), { unseen: 1, x: 200, y: 3 }));
out.push(round(3), round(4));
var asked = 0;
objects.push({ get kind() { asked++; return "gate"; }, x: 200, y: 9 });
out.push(round(9), asked);
objects.push(new Proxy({ x: 200, y: 12 }, { get(t, k) { asked++; return k === "kind" ? "door" : t[k]; } }));
out.push(round(12), asked);
objects.push({ get kind() { throw new RangeError("read"); } });
function guarded(f) { try { return f(); } catch (e) { return e.name + " " + (e.message === "read"); } }
for (r = 0; r < 4; r++) out.push(guarded(() => near(objects, 300, 300)), guarded(() => count(objects, "wall")));
objects.pop();
objects.push(null);
for (r = 0; r < 4; r++) out.push(guarded(() => near(objects, 300, 300)).split(" ")[0], guarded(() => sides(objects)).split(" ")[0]);
objects.pop();
objects.push(7, "door");
out.push(round(5));
objects.length = 6000;
Object.prototype.common = 6;
out.push(round(6));
delete Object.prototype.common;
out.push(round(7));
// The callback changes the list it walks, and leaves the loop early.
function shrinking(list) { let seen = 0; list.forEach((t, i, all) => { seen += t.x & 1; if (all.length > 4000 && i % 2) all.pop(); }); return seen; }
for (r = 0; r < 12; r++) out.push(shrinking(objects.slice()));
String(out.join("|"))
