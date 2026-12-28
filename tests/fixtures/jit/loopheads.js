// Loops taken up by optimized code at their heads: every kind of value a phi can hold on the way in,
// loops inside loops, a way out right after the way in, a loop left and entered again, handlers.
var out = [];
function kinds(n) {
    let i32 = 1, f64 = 0.5, str = "", obj = { v: 0 }, flag = false, nothing, hole = [1, , 3], big = 2147483000;
    for (let i = 0; i < n; i++) {
        i32 = (i32 * 3 + i) % 1000003; f64 = f64 * 1.0000001 + 0.25; if (i % 197 === 0) str += "a";
        obj.v += i & 3; flag = !flag; if (i === n - 2) nothing = i; big = big + 1 > 2147483600 ? 2147483000 : big + 1;
    }
    return [i32, f64.toFixed(3), str.length, obj.v, flag, nothing, hole.length, big].join(",");
}
out.push(kinds(2600));
function retype(x0, n) { let x = x0; let s = 0; for (let i = 0; i < n; i++) { s += x; } return s; }
out.push(retype(1, 1300), retype(0.5, 1300), retype("a", 40).length, retype(2, 1300), retype(null, 1200), retype(undefined, 20));
function inner(n) { let t = 0; for (let i = 0; i < n; i++) { let u = 0.5; for (let j = 0; j < 40; j++) { u = u + j * 0.5; if (j === 37 && i % 7 === 0) continue; t += j & 1; } t += u | 0; } return t; }
out.push(inner(300));
function twice(n) { let a = 0; for (let i = 0; i < n; i++) a += i; let b = 0.5; for (let i = 0; i < n; i++) b += a % 7; let c = ""; for (let i = 0; i < 30; i++) c += i % 2; return a + ":" + b + ":" + c; }
out.push(twice(1500));
function caught(n) { let s = 0; for (let i = 0; i < n; i++) { try { if (i % 501 === 500) throw new Error("x" + i); s += i; } catch (e) { s -= e.message.length; } } return s; }
out.push(caught(2200));
function thrower(i) { if (i % 1500 === 1499) throw i; return i & 7; }
function across(n) { let s = 0, k = 0; for (let i = 0; i < n; i++) { try { s += thrower(i); } catch (e) { k += e; } } return s + ":" + k; }
out.push(across(3200));
function whiles(n) { let i = 0, s = 0; while (true) { if (i >= n) break; s = (s + i) | 0; i++; } do { s++; i--; } while (i > n - 1500); return s + ":" + i; }
out.push(whiles(4000));
function forin(o, n) { let s = ""; for (let r = 0; r < n; r++) { for (const k in o) { if (r % 400 === 0) s += k; } } return s; }
out.push(forin({ a: 1, b: 2, c: 3 }, 900));
function forof(a, n) { let s = 0; for (let r = 0; r < n; r++) { for (const v of a) s += v; for (const [p, q] of [[r, 1], [2, r]]) s += p - q; } return s; }
out.push(forof([1, 2.5, 3], 700));
function args(n) { let s = 0; for (let i = 0; i < n; i++) s += arguments.length + i; return s; }
out.push(args(1500, 1, 2));
function closure(n) { let fs = []; let s = 0; for (let i = 0; i < n; i++) { if (i % 1000 === 0) fs.push(() => i + s); s += i & 1; } return fs.map(f => f()).join(","); }
out.push(closure(3200));
function early(a, n) { for (let i = 0; i < n; i++) { if (a[i % a.length] === i) return i; } return -1; }
out.push(early([0.5, 1.5, 1400], 3000), early([7, 7, 7], 1600));
function sw(n) { let s = 0; for (let i = 0; i < n; i++) { switch (i & 3) { case 0: s += 1; break; case 1: s += 0.5; break; default: s -= 1; } } return s; }
out.push(sw(2400));
function labeled(n) { let c = 0; outer: for (let i = 0; i < n; i++) { for (let j = 0; j < 30; j++) { c++; if (c % 911 === 0) continue outer; if (c > 30000) break outer; } } return c; }
out.push(labeled(4000));
function growing(n) { const a = []; for (let i = 0; i < n; i++) { a.push(i * 0.5); if (a.length > 64) a.length = 3; } return a.length + ":" + a[2]; }
out.push(growing(1800));
function Acc() { this.t = 0; } Acc.prototype.run = function (n) { for (let i = 0; i < n; i++) this.t += i % 5; return this.t; };
out.push(new Acc().run(1700));
function wide(o, n, f) {
    let a0 = 1, a1 = 2, a2 = 3, a3 = 4, a4 = 5, a5 = 6, a6 = 7, a7 = 8, a8 = 9, a9 = 10, b0 = 0.5, b1 = 1.5, s0 = "x", q = o, w = n, z = null, u;
    let total = 0;
    for (let f1 = o.y0; f1 <= o.y1; f1++) {
        for (let k = o.x0; k <= o.x1; k++) {
            total += a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8 + a9 + (k & 3) + f1;
            if (f !== undefined && (k & 7) === 0) { b0 += b1; u = f(k, f1); }
        }
    }
    return total + ":" + b0 + ":" + s0 + ":" + (q === o) + ":" + w + ":" + z + ":" + u;
}
const zl = new Map(); const py = new Set(["tree", "rock", "bush"]);
function Ce(k) { return k === "door" || k === "gate"; }
class World { planes = new Map; plane(i) { let p = this.planes.get(i); if (!p) { p = { index: i, objects: [] }; this.planes.set(i, p); } return p; } }
function wy(e) { let n = zl.get(e); if (!n) { n = { at: new Map, gone: new Set }; for (let o of e.plane(0).objects) !Ce(o.kind) && py.has(o.kind) && o.id < 2e8 && n.at.set(o.y * 8192 + o.x, o); zl.set(e, n); } return n; }
// More values live across a loop than there are registers, and a let assigned before a for-of that is read inside it.
for (let i = 0; i < 12; i++) { const v = wide({ x0: i % 3, x1: 40 + (i % 5), y0: 0, y1: 30 }, i, i % 2 ? (a, b) => a + b : undefined); if (i % 4 === 0) out.push(v); }
{
    const kinds = ["tree", "door", "rock", "wall", "bush", "gate"]; let total = 0;
    for (let w = 0; w < 5; w++) {
        const world = new World; const objects = world.plane(0).objects;
        for (let i = 0; i < 1100 + w * 40; i++) objects.push({ id: i % 7 === 0 ? 3e8 : i, kind: kinds[(i + w) % 6], x: i % 100, y: (i / 100) | 0 });
        total += wy(world).at.size + wy(world).gone.size;
    }
    out.push(total);
}
out.join(" | ");
