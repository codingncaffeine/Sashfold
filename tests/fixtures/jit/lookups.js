// Named and global reads at hot sites while what they found changes underneath: a prototype's property
// changed, shadowed, deleted and made an accessor, dictionaries changed in place, sites of several shapes,
// an array's length, globals replaced and removed, and bases that are not objects.
var out = [];
function show(v) { return typeof v === 'function' ? 'fn' : typeof v === 'object' && v !== null ? 'obj' : String(v); }
// --- a prototype's method and data, then changed, shadowed, deleted, the prototype swapped
function P() { this.own = 1; } P.prototype.m = function () { return 'm1'; }; P.prototype.d = 10;
function readM(o) { return o.m(); } function readD(o) { return o.d; } function readX(o) { return o.absent; } function readOwn(o) { return o.own; }
var p = new P(), q = new P(), log = [];
function spin(n) { var s = ''; for (var i = 0; i < n; i++) { s = readM(p) + readD(p) + readX(p) + readOwn(p) + readD(q); } return s; }
log.push(spin(40));
P.prototype.d = 11; log.push(spin(40));
P.prototype.m = function () { return 'm2'; }; log.push(spin(40));
p.d = 12; log.push(spin(40));
delete p.d; log.push(spin(40));
P.prototype.absent = 'now'; log.push(spin(40));
delete P.prototype.absent; log.push(spin(40));
Object.prototype.absent = 'far'; log.push(spin(40)); delete Object.prototype.absent; log.push(spin(40));
Object.defineProperty(P.prototype, 'd', { get() { return 'got'; }, configurable: true }); log.push(spin(40));
Object.defineProperty(P.prototype, 'd', { value: 13, writable: true, configurable: true }); log.push(spin(40));
Object.setPrototypeOf(p, { m() { return 'm3'; }, d: 14 }); log.push(spin(40));
Object.setPrototypeOf(P.prototype, { absent: 'grand' }); log.push(spin(40));
out.push(log.join(' '));
// --- a dictionary (many properties), read at hot sites while it changes in place
var big = {}; for (var i = 0; i < 200; i++) big['k' + i] = i;
function readK(o) { return o.k7 + ',' + o.k150 + ',' + o.zz; }
log = [];
function spin2(n) { var s = ''; for (var i = 0; i < n; i++) s = readK(big); return s; }
log.push(spin2(40));
big.k7 = 'seven'; log.push(spin2(40));
delete big.k150; log.push(spin2(40));
big.k150 = 'back'; log.push(spin2(40));
for (var j = 0; j < 100; j++) delete big['k' + j]; log.push(spin2(40));
for (var j2 = 0; j2 < 100; j2++) big['n' + j2] = j2; big.k7 = 'again'; log.push(spin2(40));
big.zz = 'own now'; log.push(spin2(40));
Object.defineProperty(big, 'k7', { get() { return 'getter'; }, configurable: true }); log.push(spin2(40));
Object.defineProperty(big, 'k7', { value: 'data', configurable: true }); log.push(spin2(40));
var big2 = {}; for (var i2 = 0; i2 < 200; i2++) big2['k' + (199 - i2)] = -i2;
function spin3(n) { var s = ''; for (var i = 0; i < n; i++) s = readK(i & 1 ? big : big2); return s + '/' + readK(big2); }
log.push(spin3(41));
out.push(log.join(' '));
// --- a dictionary as a prototype
var proto = {}; for (var i3 = 0; i3 < 100; i3++) proto['p' + i3] = i3; proto.hello = function () { return 'hi'; };
var child = Object.create(proto); child.x = 1;
function readP(o) { return o.p50 + ':' + o.hello() + ':' + o.nope; }
log = [];
function spin4(n) { var s = ''; for (var i = 0; i < n; i++) s = readP(child); return s; }
log.push(spin4(40)); proto.p50 = 'changed'; log.push(spin4(40)); delete proto.p50; log.push(spin4(40));
proto.nope = 'yes'; log.push(spin4(40)); child.p50 = 'own'; log.push(spin4(40));
out.push(log.join(' '));
// --- several shapes at one site (then many)
function Sh(n) { for (var i = 0; i < n; i++) this['f' + i] = i; this.v = 'v' + n; }
Sh.prototype.tag = 'T';
var shapes = []; for (var n = 0; n < 9; n++) shapes.push(new Sh(n));
function readV(o) { return o.v + o.tag + o.length; }
log = [];
for (var width = 1; width <= 9; width++) { var s4 = ''; for (var r = 0; r < 45; r++) s4 = readV(shapes[r % width]); log.push(s4); }
out.push(log.join(' '));
// --- an array's length, and things that are not arrays at the same site
function len(a) { return a.length; }
var arr = [1, 2, 3], total = 0;
for (var t = 0; t < 300; t++) { if (t % 100 === 0) arr.push(t); total += len(arr); }
arr.length = 2; total += len(arr); arr.length = 4294967295; out.push(total + ',' + len(arr) + ',' + len('four') + ',' + len({ length: 'x' }) + ',' + len(function (a, b) {}) + ',' + len(new Uint8Array(7)));
// --- Math and other globals at hot sites while they change
globalThis.gv = 1; function readG() { return gv + ',' + typeof Math.floor + ',' + Math.PI.toFixed(2) + ',' + show(globalThis.undefinedThing); }
log = [];
function spin5(n) { var s = ''; for (var i = 0; i < n; i++) s = readG(); return s; }
log.push(spin5(40)); gv = 2; log.push(spin5(40));
var keptMath = Math; Math = { floor: 5, PI: 3 }; log.push(spin5(40)); Math = keptMath; log.push(spin5(40));
var keptFloor = Math.floor; delete Math.floor; log.push(spin5(40)); Math.floor = keptFloor; log.push(spin5(40));
globalThis.undefinedThing = function () {}; log.push(spin5(40)); delete globalThis.undefinedThing; log.push(spin5(40));
Object.defineProperty(globalThis, 'gv', { get() { return 'G'; }, configurable: true }); log.push(spin5(40));
Object.defineProperty(globalThis, 'gv', { value: 9, writable: true, configurable: true }); log.push(spin5(40));
function missing() { try { return notDeclaredAnywhere; } catch (e) { return e instanceof ReferenceError ? 'RefErr' : 'other'; } }
var mm = ''; for (var u = 0; u < 40; u++) mm = missing(); log.push(mm);
globalThis.notDeclaredAnywhere = 'declared'; for (var u2 = 0; u2 < 40; u2++) mm = missing(); log.push(mm); delete globalThis.notDeclaredAnywhere; log.push(missing());
out.push(log.join(' '));
// --- bases that are not objects, at sites that saw objects
function nm(x) { try { return String(x.toString === undefined) + typeof x.valueOf; } catch (e) { return e instanceof TypeError ? 'TypeError' : 'other'; } }
var kinds = [{}, [], 5, 'str', true, Symbol.iterator, 10n, null, undefined, function () {}, new Proxy({}, {}), Object.create(null)];
var k = []; for (var w = 0; w < 60; w++) k[w % kinds.length] = nm(kinds[w % kinds.length]); out.push(k.join(','));
var text = out.join('\n'); var hash = 0; for (var z = 0; z < text.length; z++) hash = (Math.imul(hash, 31) + text.charCodeAt(z)) | 0;
hash + ' ' + text.length + '\n' + text;
