#include "JsTest.h"

#include "js/Heap.h"

#include <cstdint>

// Reads and writes by a computed key, base[key]: an index of an array or a
// typed array straight to its storage, and every other key through the
// stub cache by the receiver's shape and the key. Each check below runs one
// site (rd, wr, up) over the same keys more than once, so that the second
// run takes what the first one left in the cache, and then changes what
// that answer was made from: the answer must be the one the specification
// gives. Each block runs twice: as it is, where the answers stay in the
// cache between two reads, and under stress, where a collection at every
// allocation empties the cache and drops whatever was not held.

using namespace sashfold;

namespace {

char const* const prelude = "function rd(o, k) { return o[k]; } function wr(o, k, v) { o[k] = v; } function up(o, k) { return o[k] += 1; } function swr(o, k, v) { 'use"
    " strict'; o[k] = v; } function twice(f) { var a = f(); var b = f(); var c = f(); return a === b && b === c ? a : 'differs: ' + a + ' ' + b +"
    " ' ' + c; } true";

}

int main()
{
    // --- Canonical numeric strings on a plain object: an index, or a name like any other.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var o = {}; var ks = ['1', '01', '-0', '1.5', '4294967295', '1e3', '4294967294']; for (var r = 0; r < 3; r++) for (var i = 0; i < ks.length;"
            " i++) wr(o, ks[i], i); true");
        CHECK_JS_TRUE(in, "twice(function () { return rd(o, '1') === 0 && rd(o, 1) === 0 && rd(o, 1.0) === 0 && rd(o, '01') === 1 && rd(o, '-0') === 2 && rd(o, -0) ==="
            " undefined && rd(o, 1.5) === 3 && rd(o, 4294967295) === 4 && rd(o, '1e3') === 5 && rd(o, 1e3) === undefined && rd(o, 4294967294) === 6; })");
        CHECK_JS_TRUE(in, "Object.keys(o).join() === '1,4294967294,01,-0,1.5,4294967295,1e3'");
        CHECK_JS_TRUE(in, "wr(o, 0, 'zero'); twice(function () { return rd(o, '0') === 'zero' && rd(o, -0) === 'zero' && rd(o, 0) === 'zero' && rd(o, '-0') === 2; })");
        CHECK_JS_TRUE(in, "twice(function () { return up(o, '01') - 1; }) !== 'differs' && o['01'] === 4");
    }

    // --- Canonical numeric strings on an array.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var a = [10, 20, 30]; twice(function () { return rd(a, '1') === 20 && rd(a, 1) === 20 && rd(a, '01') === undefined && rd(a, '-0') ==="
            " undefined && rd(a, -0) === 10 && rd(a, '1.5') === undefined; })");
        CHECK_JS_TRUE(in, "for (var r = 0; r < 3; r++) { wr(a, '01', 'x'); wr(a, '-0', 'm'); wr(a, '1.5', 'h'); wr(a, '4294967295', 'big'); } a.length === 3 && a[0]"
            " === 10 && a['01'] === 'x' && a['-0'] === 'm' && a['1.5'] === 'h' && a[4294967295] === 'big'");
        CHECK_JS_TRUE(in, "twice(function () { return rd(a, 'length'); }) === 3 && twice(function () { return rd(a, '01') + rd(a, '-0') + rd(a, 1.5); }) === 'xmh'");
        CHECK_JS_TRUE(in, "var b = [1, 2]; wr(b, '4294967294', 'last'); b.length === 4294967295 && rd(b, 4294967294) === 'last'");
        CHECK_JS_TRUE(in, "var c = [1, 2, 3]; for (var r = 0; r < 3; r++) wr(c, 'length', 1); c.length === 1 && rd(c, 1) === undefined && Object.keys(c).join() === '0'");
    }

    // --- Canonical numeric strings on a typed array: never on its storage, never up its chain.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var t = new Int8Array(4); for (var r = 0; r < 3; r++) { wr(t, '1', 5); wr(t, '-0', 9); wr(t, '1.5', 9); wr(t, '01', 3); wr(t, '1e3', 4);"
            " wr(t, '4294967295', 6); wr(t, 7, 8); wr(t, -1, 2); } true");
        CHECK_JS_TRUE(in, "Object.keys(t).join() === '0,1,2,3,01,1e3' && t.join() === '0,5,0,0'");
        CHECK_JS_TRUE(in, "Object.prototype['-0'] = 'p'; Object.prototype['1.5'] = 'p'; Object.prototype[9] = 'p'; Object.prototype['-1'] = 'p';"
            " Object.prototype.inherited = 'p'; true");
        CHECK_JS_TRUE(in, "twice(function () { return rd(t, '1') === 5 && rd(t, 1) === 5 && rd(t, '-0') === undefined && rd(t, -0) === 0 && rd(t, '1.5') === undefined"
            " && rd(t, 1.5) === undefined && rd(t, '01') === 3 && rd(t, '1e3') === 4 && rd(t, 1e3) === undefined && rd(t, 9) === undefined && rd(t, -1)"
            " === undefined && rd(t, 'inherited') === 'p'; })");
        CHECK_JS_TRUE(in, "delete Object.prototype['-0']; delete Object.prototype['1.5']; delete Object.prototype[9]; delete Object.prototype['-1']; delete"
            " Object.prototype.inherited; true");
        CHECK_JS_TRUE(in, "var c = new Uint8ClampedArray(2); var f = new Float32Array(1); for (var r = 0; r < 3; r++) { wr(c, 0, 300); wr(c, 1, 2.5); wr(f, 0, 0.1); }"
            " c.join() === '255,2' && rd(f, 0) === Math.fround(0.1)");
        CHECK_JS_TRUE(in, "var u = new Uint16Array(2); var conv = { valueOf: function () { return 70000; } }; for (var r = 0; r < 3; r++) wr(u, 1, conv);"
            " twice(function () { return rd(u, 1); }) === 4464");
        CHECK_JS_TRUE(in, "var big = new BigInt64Array(2); for (var r = 0; r < 3; r++) wr(big, 0, 5n); var threw = 0; for (var r = 0; r < 3; r++) { try { wr(big, 1,"
            " 5); } catch (e) { if (e instanceof TypeError) threw++; } } threw === 3 && twice(function () { return rd(big, 0); }) === 5n && rd(big, 1)"
            " === 0n");
        CHECK_JS_TRUE(in, "var threw2 = 0; for (var r = 0; r < 3; r++) { try { wr(big, 9, 5); } catch (e) { if (e instanceof TypeError) threw2++; } } threw2 === 3");
    }

    // --- A typed array whose buffer is detached or resized.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var buf = new ArrayBuffer(8); var v = new Uint8Array(buf); for (var r = 0; r < 3; r++) wr(v, 1, 5); twice(function () { return rd(v, 1); })"
            " === 5");
        CHECK_JS_TRUE(in, "buf.transfer(); twice(function () { return rd(v, 1); }) === undefined && v.length === 0");
        CHECK_JS_TRUE(in, "for (var r = 0; r < 3; r++) wr(v, 1, 7); twice(function () { return rd(v, 1) === undefined && !Object.prototype.hasOwnProperty.call(v, 1);"
            " })");
        CHECK_JS_TRUE(in, "var rb = new ArrayBuffer(8, { maxByteLength: 16 }); var w = new Uint8Array(rb); var fixed = new Uint8Array(rb, 0, 8); for (var r = 0; r < 3;"
            " r++) wr(w, 7, 1); twice(function () { return rd(w, 7) + rd(fixed, 7); }) === 2");
        CHECK_JS_TRUE(in, "rb.resize(4); twice(function () { return rd(w, 7) === undefined && rd(fixed, 0) === undefined && w.length === 4; })");
        CHECK_JS_TRUE(in, "for (var r = 0; r < 3; r++) { wr(w, 7, 2); wr(fixed, 1, 3); } rb.resize(16); twice(function () { return rd(w, 7) === 0 && rd(w, 15) === 0 &&"
            " rd(fixed, 1) === 0 && w.length === 16 && fixed.length === 8; })");
    }

    // --- Canonical numeric strings on strings, String objects and arguments objects.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "twice(function () { return rd('abc', '1') === 'b' && rd('abc', 1) === 'b' && rd('abc', '01') === undefined && rd('abc', '-0') === undefined"
            " && rd('abc', -0) === 'a' && rd('abc', 'length') === 3 && rd('abc', 5) === undefined; })");
        CHECK_JS_TRUE(in, "String.prototype['01'] = 'sp'; String.prototype[5] = 'five'; var r1 = twice(function () { return rd('abc', '01') + rd('abc', 5) + rd('abc',"
            " 2); }); delete String.prototype['01']; delete String.prototype[5]; r1 === 'spfivec' && rd('abc', '01') === undefined");
        CHECK_JS_TRUE(in, "var so = new String('abc'); for (var r = 0; r < 3; r++) { wr(so, '1', 'z'); wr(so, '01', 4); wr(so, 'length', 9); } twice(function () {"
            " return rd(so, 1) + rd(so, '01') + rd(so, 'length'); }) === 'b43'");
        CHECK_JS_TRUE(in, "var threw = 0; for (var r = 0; r < 3; r++) { try { swr(so, 1, 'z'); } catch (e) { if (e instanceof TypeError) threw++; } } threw === 3");
        CHECK_JS_TRUE(in, "function args() { return arguments; } var g = args(1, 2, 3); for (var r = 0; r < 3; r++) { wr(g, '1', 9); wr(g, '01', 'n'); wr(g, '-0',"
            " 'm'); } twice(function () { return rd(g, 1) + ':' + rd(g, '01') + ':' + rd(g, '-0') + ':' + rd(g, 'length'); }) === '9:n:m:3'");
        CHECK_JS_TRUE(in, "function mapped(a, b) { var x = arguments; for (var r = 0; r < 3; r++) wr(x, '0', 'changed' + r); return a + ':' + rd(x, 0); }"
            " twice(function () { return mapped(1, 2); }) === 'changed2:changed2'");
        CHECK_JS_TRUE(in, "function unmapped(a) { 'use strict'; var x = arguments; for (var r = 0; r < 3; r++) wr(x, '0', 'changed'); return a + ':' + rd(x, 0); }"
            " twice(function () { return unmapped(1); }) === '1:changed'");
        CHECK_JS_TRUE(in, "var g2 = args(4, 5); for (var r = 0; r < 3; r++) wr(g2, 'length', 1); delete g2[1]; twice(function () { return rd(g2, 'length') + ':' +"
            " rd(g2, 1); }) === '1:undefined'");
    }

    // --- Computed keys on a proxy reach its traps as the spec converts them.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var log = []; var p = new Proxy({}, { get: function (t, k) { log.push(typeof k + ' ' + String(k)); return 1; }, set: function (t, k, v) {"
            " log.push('set ' + String(k) + '=' + v); return true; } }); var sy = Symbol('s'); true");
        CHECK_JS_TRUE(in, "for (var r = 0; r < 2; r++) { rd(p, 1); rd(p, '01'); rd(p, -0); rd(p, 1.5); rd(p, sy); wr(p, 4294967295, 'v'); up(p, 'n'); } log.length ==="
            " 16");
        CHECK_JS_TRUE(in, "log.slice(0, 8).join('|') === 'string 1|string 01|string 0|string 1.5|symbol Symbol(s)|set 4294967295=v|string n|set n=2'");
        CHECK_JS_TRUE(in, "var target = { a: 1 }; var transparent = new Proxy(target, {}); for (var r = 0; r < 3; r++) wr(transparent, 'b', r); twice(function () {"
            " return rd(transparent, 'a') + rd(transparent, 'b') + rd(target, 'b'); }) === 5");
    }

    // --- Symbols as keys.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var s1 = Symbol('a'), s2 = Symbol('a'); var o = {}; for (var r = 0; r < 3; r++) { wr(o, s1, 1); wr(o, s2, 2); } twice(function () { return"
            " rd(o, s1) === 1 && rd(o, s2) === 2 && rd(o, 'Symbol(a)') === undefined && rd(o, String(s1)) === undefined; })");
        CHECK_JS_TRUE(in, "twice(function () { return rd([], Symbol.iterator) === Array.prototype[Symbol.iterator] && rd(o, Symbol.iterator) === undefined; })");
        CHECK_JS_TRUE(in, "var hidden = Symbol('h'); Object.prototype[hidden] = 'proto'; var r1 = twice(function () { return rd({}, hidden); }); delete"
            " Object.prototype[hidden]; r1 === 'proto' && rd({}, hidden) === undefined");
        CHECK_JS_TRUE(in, "var ok = true; for (var i = 0; i < 40; i++) { var s = Symbol(); var x = {}; wr(x, s, i); ok = ok && rd(x, s) === i && rd(x, Symbol()) ==="
            " undefined && rd({ q: 1 }, s) === undefined; } ok");
        CHECK_JS_TRUE(in, "var reg = Symbol.for('shared'); var y = {}; wr(y, Symbol.for('shared'), 'once'); twice(function () { return rd(y, reg); }) === 'once'");
    }

    // --- The same text reached through different strings.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var o = { name12: 'v' }; o[12] = 'twelve'; var long = 'a_rather_long_property_name_' + 'that_is_made_of_two_halves'; o[long] = 'rope'; true");
        CHECK_JS_TRUE(in, "var keys = ['name12', 'name' + 12, 'xname12y'.slice(1, 7), ['name', '12'].join(''), 'name' + String(12), 'NAME12'.toLowerCase(),"
            " String.fromCharCode(110, 97, 109, 101, 49, 50), JSON.parse('\"name12\"')]; var ok = true; for (var r = 0; r < 3; r++) for (var i = 0; i <"
            " keys.length; i++) ok = ok && rd(o, keys[i]) === 'v'; ok");
        CHECK_JS_TRUE(in, "var nums = [12, '12', String(12), 12 + '', (12).toString(), '1' + '2', 12.0, 24 / 2]; var ok2 = true; for (var r = 0; r < 3; r++) for (var i"
            " = 0; i < nums.length; i++) ok2 = ok2 && rd(o, nums[i]) === 'twelve'; ok2");
        CHECK_JS_TRUE(in, "twice(function () { return rd(o, 'a_rather_long_property_name_that_is_made_of_two_halves') + rd(o, long) + rd(o, 'a_rather_long_' +"
            " 'property_name_that_is_made_of_two_halves'); }) === 'roperoperope'");
        CHECK_JS_TRUE(in, "for (var r = 0; r < 3; r++) wr(o, 'na' + 'me12', 'w' + r); twice(function () { return o.name12 + rd(o, keys[3]); }) === 'w2w2'");
        CHECK_JS_TRUE(in, "twice(function () { return rd(o, 'name1') === undefined && rd(o, 'name120') === undefined && rd(o, 'Name12') === undefined && rd(o,"
            " 'name12\\u0000') === undefined; })");
    }

    // --- Getters, setters and properties up the prototype chain.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "function P() {} P.prototype.v = 'proto'; var p = new P(); twice(function () { return rd(p, 'v'); }) === 'proto'");
        CHECK_JS_TRUE(in, "Object.defineProperty(P.prototype, 'v', { get: function () { return 'getter:' + (this === p); }, configurable: true }); twice(function () {"
            " return rd(p, 'v'); }) === 'getter:true'");
        CHECK_JS_TRUE(in, "var seen = []; Object.defineProperty(P.prototype, 'w', { set: function (x) { seen.push(x + ':' + (this === p)); }, configurable: true });"
            " for (var r = 0; r < 3; r++) wr(p, 'w', r); seen.join() === '0:true,1:true,2:true' && !p.hasOwnProperty('w')");
        CHECK_JS_TRUE(in, "var q = { get g() { return 'own' + (this._g || ''); }, set g(x) { this._g = x; } }; for (var r = 0; r < 3; r++) wr(q, 'g', r);"
            " twice(function () { return rd(q, 'g'); }) === 'own2'");
        CHECK_JS_TRUE(in, "twice(function () { return rd(p, 'late'); }) === undefined && (Object.prototype.late = 'L', twice(function () { return rd(p, 'late'); }) ==="
            " 'L') && (P.prototype.late = 'mid', rd(p, 'late') === 'mid')");
        CHECK_JS_TRUE(in, "delete P.prototype.late; delete Object.prototype.late; twice(function () { return rd(p, 'late'); }) === undefined");
        CHECK_JS_TRUE(in, "Object.defineProperty(P.prototype, 'ro', { value: 'fixed', writable: false, configurable: true }); for (var r = 0; r < 3; r++) wr(p, 'ro',"
            " 'mine'); var threw = 0; for (var r = 0; r < 3; r++) { try { swr(p, 'ro', 'mine'); } catch (e) { if (e instanceof TypeError) threw++; } }"
            " threw === 3 && rd(p, 'ro') === 'fixed' && !p.hasOwnProperty('ro')");
        CHECK_JS_TRUE(in, "function A() {} var made = []; for (var r = 0; r < 3; r++) { var a = new A(); wr(a, 'k', r); made.push(a); } var log = [];"
            " Object.defineProperty(A.prototype, 'k', { set: function (x) { log.push(x); }, configurable: true }); var late = new A(); wr(late, 'k', 'via"
            " setter'); log.join() === 'via setter' && !late.hasOwnProperty('k') && made[2].k === 2");
    }

    // --- A shape that changes between two hits at one site.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var o = { a: 1, b: 2 }; twice(function () { return rd(o, 'b'); }) === 2 && (delete o.b, twice(function () { return rd(o, 'b'); }) ==="
            " undefined) && (wr(o, 'b', 3), twice(function () { return rd(o, 'b'); }) === 3)");
        CHECK_JS_TRUE(in, "var d = { x: 1 }; for (var r = 0; r < 3; r++) wr(d, 'x', r); Object.defineProperty(d, 'x', { writable: false }); for (var r = 0; r < 3; r++)"
            " wr(d, 'x', 'no'); twice(function () { return rd(d, 'x'); }) === 2");
        CHECK_JS_TRUE(in, "var e = { x: 1 }; twice(function () { return rd(e, 'x'); }); Object.defineProperty(e, 'x', { get: function () { return 'now a getter'; },"
            " configurable: true }); twice(function () { return rd(e, 'x'); }) === 'now a getter'");
        CHECK_JS_TRUE(in, "var s = {}; Object.setPrototypeOf(s, { z: 1 }); var r1 = twice(function () { return rd(s, 'z'); }); Object.setPrototypeOf(s, { z: 2 }); r1"
            " === 1 && twice(function () { return rd(s, 'z'); }) === 2");
        CHECK_JS_TRUE(in, "var f = { a: 1 }; for (var r = 0; r < 3; r++) wr(f, 'a', r); Object.freeze(f); for (var r = 0; r < 3; r++) wr(f, 'a', 'no'); var threw = 0;"
            " for (var r = 0; r < 3; r++) { try { swr(f, 'a', 'no'); } catch (e) { if (e instanceof TypeError) threw++; } } threw === 3 && f.a === 2");
        CHECK_JS_TRUE(in, "function grow(o) { wr(o, 'fresh', 1); return o; } grow({ base: 1 }); grow({ base: 1 }); var n = Object.preventExtensions({ base: 1 });"
            " grow(n); var sealed = Object.seal({ base: 1 }); grow(sealed); !('fresh' in n) && !('fresh' in sealed) && grow({ base: 1 }).fresh === 1");
        CHECK_JS_TRUE(in, "var fa = [1, 2, 3]; for (var r = 0; r < 3; r++) wr(fa, 0, 9 + r); Object.freeze(fa); for (var r = 0; r < 3; r++) wr(fa, 0, 'no'); var threw"
            " = 0; for (var r = 0; r < 3; r++) { try { swr(fa, 1, 'no'); } catch (e) { if (e instanceof TypeError) threw++; } } threw === 3 && fa.join()"
            " === '11,2,3'");
        CHECK_JS_TRUE(in, "var na = [1, 2, 3]; for (var r = 0; r < 3; r++) wr(na, 1, 5); Object.defineProperty(na, 1, { writable: false }); for (var r = 0; r < 3; r++)"
            " wr(na, 1, 'no'); var acc = [0, 1, 2]; var got = []; Object.defineProperty(acc, 2, { get: function () { return 'g'; }, set: function (v) {"
            " got.push(v); } }); for (var r = 0; r < 3; r++) wr(acc, 2, r); na[1] === 5 && twice(function () { return rd(acc, 2); }) === 'g' &&"
            " got.join() === '0,1,2'");
        CHECK_JS_TRUE(in, "var many = {}; for (var i = 0; i < 200; i++) wr(many, 'k' + i, i); for (var i = 0; i < 200; i += 2) delete many['k' + i]; var ok = true; for"
            " (var r = 0; r < 2; r++) for (var i = 0; i < 200; i++) ok = ok && rd(many, 'k' + i) === (i % 2 ? i : undefined); for (var i = 0; i < 200; i"
            " += 2) wr(many, 'k' + i, -i); for (var i = 0; i < 200; i++) ok = ok && rd(many, 'k' + i) === (i % 2 ? i : -i); ok");
    }

    // --- Indices on plain objects, and holes in arrays.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var tbl = { 0: 'a', 1: 'b', 3: 'd' }; twice(function () { return rd(tbl, 0) + rd(tbl, 1) + rd(tbl, '3') + rd(tbl, 2); }) === 'abdundefined'");
        CHECK_JS_TRUE(in, "Object.prototype[2] = 'op'; var r1 = twice(function () { return rd(tbl, 2); }); delete Object.prototype[2]; r1 === 'op' && twice(function ()"
            " { return rd(tbl, 2); }) === undefined");
        CHECK_JS_TRUE(in, "for (var r = 0; r < 3; r++) wr(tbl, 2, 'c' + r); delete tbl[0]; twice(function () { return rd(tbl, 0) + rd(tbl, 2); }) === 'undefinedc2'");
        CHECK_JS_TRUE(in, "var h = [1, , 3]; var r1 = twice(function () { return rd(h, 1); }); Array.prototype[1] = 'AP'; var r2 = twice(function () { return rd(h, 1);"
            " }); wr(h, 1, 'own'); delete Array.prototype[1]; r1 === undefined && r2 === 'AP' && rd(h, 1) === 'own'");
        CHECK_JS_TRUE(in, "var hits = []; Object.defineProperty(Array.prototype, '5', { set: function (v) { hits.push(v); }, get: function () { return 'getter'; },"
            " configurable: true }); var arr = [0, 1, 2, 3, 4, , 6]; for (var r = 0; r < 3; r++) wr(arr, 5, 'x' + r); var r3 = twice(function () { return"
            " rd(arr, 5); }); delete Array.prototype[5]; hits.join() === 'x0,x1,x2' && r3 === 'getter' && !arr.hasOwnProperty(5)");
        CHECK_JS_TRUE(in, "var sparse = []; sparse[100000] = 1; for (var r = 0; r < 3; r++) wr(sparse, 99999, r); twice(function () { return rd(sparse, 99999) +"
            " rd(sparse, 100000); }) === 3 && sparse.length === 100001");
        CHECK_JS_TRUE(in, "var grown = [1]; for (var i = 1; i < 50; i++) wr(grown, i, i); twice(function () { return rd(grown, 49) + grown.length; }) === 99");
        CHECK_JS_TRUE(in, "var holes = [1, , 3]; for (var r = 0; r < 3; r++) up(holes, 1); Number.isNaN(holes[1]) && twice(function () { return up(holes, 0); }) !=="
            " 'differs' && holes[0] === 4");
    }

    // --- Writes just past an array's end, and code units of strings.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var a = []; for (var i = 0; i < 40; i++) wr(a, i, i * 2); a.length === 40 && twice(function () { return rd(a, 39) + rd(a, 0); }) === 78");
        CHECK_JS_TRUE(in, "var sealed = Object.seal([1, 2]); var frozen = Object.freeze([1, 2]); var closed = Object.preventExtensions([1, 2]); for (var r = 0; r < 3;"
            " r++) { wr(sealed, 2, 'x'); wr(frozen, 2, 'x'); wr(closed, 2, 'x'); } sealed.length + frozen.length + closed.length === 6 && !(2 in sealed)"
            " && !(2 in frozen) && !(2 in closed)");
        CHECK_JS_TRUE(in, "var threw = 0; for (var r = 0; r < 3; r++) { try { swr(closed, 2, 'x'); } catch (e) { if (e instanceof TypeError) threw++; } } threw === 3");
        CHECK_JS_TRUE(in, "var fixed = [1, 2]; Object.defineProperty(fixed, 'length', { writable: false }); for (var r = 0; r < 3; r++) wr(fixed, 2, 'x'); fixed.length"
            " === 2 && !(2 in fixed)");
        CHECK_JS_TRUE(in, "var calls = []; Object.defineProperty(Array.prototype, '3', { set: function (v) { calls.push(v); }, configurable: true }); var b = [0, 1,"
            " 2]; for (var r = 0; r < 3; r++) wr(b, 3, 'v' + r); delete Array.prototype[3]; calls.join() === 'v0,v1,v2' && b.length === 3");
        CHECK_JS_TRUE(in, "Object.defineProperty(Object.prototype, '2', { value: 'ro', writable: false, configurable: true }); var c = [0, 1]; for (var r = 0; r < 3;"
            " r++) wr(c, 2, 'x'); delete Object.prototype[2]; c.length === 2 && !c.hasOwnProperty(2)");
        CHECK_JS_TRUE(in, "var seen = []; var d = [0, 1]; Object.setPrototypeOf(d, new Proxy(Array.prototype, { set: function (t, k, v, r) { seen.push(k); return"
            " Reflect.set(t, k, v, r); } })); for (var r = 0; r < 3; r++) wr(d, d.length, r); seen.join() === '2,3,4' && d.length === 5");
        CHECK_JS_TRUE(in, "var e = new Array(5); for (var r = 0; r < 3; r++) wr(e, 5, 'end'); var f = [1, 2]; f.length = 10; for (var r = 0; r < 3; r++) wr(f, 10,"
            " 'end'); e.length === 6 && f.length === 11 && !(9 in f) && rd(f, 10) === 'end'");
        CHECK_JS_TRUE(in, "var g = [0]; var log = []; Object.defineProperty(Array.prototype, '1', { get: function () { return 'got'; }, configurable: true }); for (var"
            " r = 0; r < 3; r++) wr(g, 1, 'own'); delete Array.prototype[1]; g[1] === undefined && g.length === 1");
        CHECK_JS_TRUE(in, "var s = 'h\\u00e9llo \\ud83d\\ude00!'; var units = []; for (var r = 0; r < 2; r++) { units = []; for (var i = 0; i < s.length + 2; i++)"
            " units.push(rd(s, i)); } units.length === 11 && units[1] === '\\u00e9' && units[6] === '\\ud83d' && units[7] === '\\ude00' && units[8] === '!'"
            " && units[9] === undefined && units.slice(0, 6).join('') === 'h\\u00e9llo '");
        CHECK_JS_TRUE(in, "var rope = 'a_long_string_made_of_two_halves_' + 'so_that_it_is_a_rope'; twice(function () { return rd(rope, 2) + rd(rope, 40) + rd(rope,"
            " 52) + rd(rope, 53); }) === 'l_eundefined'");
        CHECK_JS_TRUE(in, "var cc = ''; for (var i = 0; i < 128; i++) cc += String.fromCharCode(i); var ok = true; for (var r = 0; r < 2; r++) for (var i = 0; i < 128;"
            " i++) ok = ok && rd(cc, i) === String.fromCharCode(i) && rd(cc, i).length === 1 && cc.charAt(i) === rd(cc, i); ok");
    }

    // --- Many keys over one shape: each answer is its own key's.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var wide = {}; for (var i = 0; i < 600; i++) wide['p' + i] = i; var ok = true; for (var r = 0; r < 3; r++) for (var i = 0; i < 600; i++) ok"
            " = ok && rd(wide, 'p' + i) === i; ok");
        CHECK_JS_TRUE(in, "var nums = {}; for (var i = 0; i < 600; i++) nums[i] = -i; var ok2 = true; for (var r = 0; r < 3; r++) for (var i = 0; i < 600; i++) ok2 ="
            " ok2 && rd(nums, i) === -i; ok2");
        CHECK_JS_TRUE(in, "var proto = {}; for (var i = 0; i < 600; i++) proto['q' + i] = 'v' + i; var child = Object.create(proto); var ok3 = true; for (var r = 0; r"
            " < 3; r++) for (var i = 0; i < 600; i++) ok3 = ok3 && rd(child, 'q' + i) === 'v' + i && rd(child, 'absent' + i) === undefined; ok3");
        CHECK_JS_TRUE(in, "var objs = []; for (var j = 0; j < 4; j++) { var o = {}; for (var i = 0; i < 300; i++) wr(o, 'w' + i, j * 1000 + i); objs.push(o); } var ok4"
            " = true; for (var r = 0; r < 2; r++) for (var j = 0; j < 4; j++) for (var i = 0; i < 300; i++) { ok4 = ok4 && rd(objs[j], 'w' + i) === j *"
            " 1000 + i; wr(objs[j], 'w' + i, j * 1000 + i); } ok4");
    }

    // --- Unusual ways in: exotic objects on the chain of an array that is
    // appended to or of an object read by index, a dictionary's property
    // made read-only or an accessor in place, properties a function makes
    // the first time they are asked for, key texts with no letters, the
    // one-unit strings as keys, symbols that are collected, and a named
    // site and a keyed one that answer the same question.
    for (bool const stress : { false, true }) {
        js::Interpreter in;
        in.heap().set_stress(stress);
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var a0 = []; Object.setPrototypeOf(a0, new Uint8Array(0)); var a2 = []; Object.setPrototypeOf(a2, new Uint8Array(2)); var as = [];"
                          " Object.setPrototypeOf(as, new String('ab')); function args() { return arguments; } var g = args(9); var ag = []; Object.setPrototypeOf(ag, g);"
                          " for (var r = 0; r < 3; r++) { wr(a0, a0.length, 1); wr(a2, a2.length, 1); wr(as, as.length, 'x'); wr(ag, ag.length, 'x'); }"
                          " a0.length === 0 && a2.length === 2 && as.length + ':' + as[0] === '0:a' && ag.length + ':' + ag[0] + ':' + g[0] === '3:x:9'");
        CHECK_JS_TRUE(in, "var pa = [1]; var c = Object.create(pa); var r1 = twice(function () { return rd(c, 1); }); pa.push(7); var r2 = twice(function () { return"
                          " rd(c, 1); }); pa[1] = 8; var r3 = twice(function () { return rd(c, 1); }); r1 + ':' + r2 + ':' + r3 === 'undefined:7:8'");
        CHECK_JS_TRUE(in, "var cs = Object.create(new String('xyz')); var u = new Uint8Array(2); var cu = Object.create(u); var u1 = twice(function () { return rd(cu,"
                          " 1); }); u[1] = 5; twice(function () { return rd(cs, 1) + rd(cs, 'length'); }) === 'y3' && u1 + ':' + twice(function () { return rd(cu, 1);"
                          " }) === '0:5'");
        CHECK_JS_TRUE(in, "var pe = []; var ce = Object.create(pe); for (var r = 0; r < 3; r++) wr(ce, 0, r); ce.hasOwnProperty(0) + ':' + ce[0] + ':' + pe.length ==="
                          " 'true:2:0'");
        CHECK_JS_TRUE(in, "var dict = {}; for (var i = 0; i < 100; i++) dict['p' + i] = i; delete dict.p3; var dk = 'p' + 50; for (var r = 0; r < 3; r++) wr(dict, dk,"
                          " r); Object.defineProperty(dict, dk, { writable: false }); for (var r = 0; r < 3; r++) wr(dict, dk, 'no'); var threw = 0; for (var r = 0;"
                          " r < 3; r++) { try { swr(dict, dk, 'no'); } catch (e) { if (e instanceof TypeError) threw++; } } Object.defineProperty(dict, 'p60', { get:"
                          " function () { return 'G'; }, set: function (v) { this.seen = v; }, configurable: true }); for (var r = 0; r < 3; r++) wr(dict, 'p6' + '0',"
                          " r); rd(dict, dk) + ':' + threw + ':' + twice(function () { return rd(dict, 'p' + 60); }) + ':' + dict.seen === '2:3:G:2'");
        CHECK_JS_TRUE(in, "function f(a, b) {} var f1 = twice(function () { return rd(f, 'len' + 'gth') + rd(f, 'na' + 'me'); }); delete f.length; var f2 ="
                          " twice(function () { return rd(f, 'len' + 'gth'); }); var bf = f.bind(null, 1); f1 + ':' + f2 + ':' + twice(function () { return rd(bf,"
                          " 'length') + rd(bf, 'name'); }) + ':' + typeof rd(f, 'prototype') === '2f:0:0bound f:object'");
        CHECK_JS_TRUE(in, "var odd = {}; var ks = ['', '\\u0000', '\\ud800', '\\udc00\\ud800', 'a\\u0000b', ' ', '__proto__x', 'constructor']; for (var r = 0; r < 3;"
                          " r++) for (var i = 0; i < ks.length; i++) wr(odd, ks[i] + '', i); var s = ''; for (var i = 0; i < ks.length; i++) s += twice(function () {"
                          " return rd(odd, ks[i].slice(0)); }); s + ':' + Object.keys(odd).length === '01234567:8'");
        CHECK_JS_TRUE(in, "var text = 'abcab'; var counts = {}; for (var i = 0; i < text.length; i++) wr(counts, text[i], (rd(counts, text[i]) || 0) + 1);"
                          " Object.keys(counts).join() + ':' + counts.a + counts.b + counts.c + ':' + (text[0] === 'a') + (text[0] + text[1]) === 'a,b,c:221:trueab'");
        CHECK_JS_TRUE(in, "var ok = true; for (var j = 0; j < 30; j++) { var sy = Symbol(j); var o = { a: 1 }; wr(o, sy, j); var p = { a: 1 }; ok = ok && rd(o, sy) ==="
                          " j && rd(p, sy) === undefined; var junk = []; for (var i = 0; i < 200; i++) junk.push({ i: i }); } ok");
        CHECK_JS_TRUE(in, "function SP() {} var objs = []; for (var i = 0; i < 12; i++) { var o = new SP(); o['f' + i] = i; objs.push(o); } function nm(o) { return"
                          " o.shared; } var n1 = ''; for (var r = 0; r < 2; r++) for (var i = 0; i < 12; i++) n1 += nm(objs[i]) + rd(objs[i], 'sha' + 'red');"
                          " SP.prototype.shared = 's'; var n2 = ''; for (var i = 0; i < 12; i++) n2 += nm(objs[i]) + rd(objs[i], 'shared');"
                          " Object.defineProperty(SP.prototype, 'shared', { get: function () { return 'g'; } }); var n3 = ''; for (var i = 0; i < 12; i++) n3 +="
                          " rd(objs[i], 'shared') + nm(objs[i]); n1.length + ':' + n2 + ':' + n3 === '72:' + 'ss'.repeat(12) + ':' + 'gg'.repeat(12)");
        CHECK_JS_TRUE(in, "var bases = [new Float64Array([1.5, 2.5]), new Int16Array([-1, 40000]), { 0: 'zero' }, [7, 8], 'hi']; var s = ''; for (var r = 0; r < 2;"
                          " r++) for (var i = 0; i < bases.length; i++) s += rd(bases[i], 0) + ',' + rd(bases[i], '1') + ',' + rd(bases[i], 2) + ';'; s ==="
                          " '1.5,2.5,undefined;-1,-25536,undefined;zero,undefined,undefined;7,8,undefined;h,i,undefined;'.repeat(2)");
    }

    // --- The cache is reached: a loop over one shape and a few keys is all
    // hits once it has run, and an element of an array or a typed array
    // makes no key at all.
    {
        js::Interpreter in;
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var o = { a: 1, b: 2, c: 3 }; var ks = ['a', 'b', 'c']; var sy = Symbol('s'); o[sy] = 4; var tbl = { 0: 1, 1: 2 };"
                          " function loop() { var s = 0; for (var i = 0; i < 300; i++) { s += o[ks[i % 3]] + o[sy] + tbl[i & 1]; o[ks[(i + 1) % 3]] = i; tbl[i & 1] = i; } return s; }"
                          " loop() > 0");
        std::uint64_t const lookups = in.keyed_cache_lookups();
        std::uint64_t const misses = in.keyed_cache_misses();
        CHECK_JS_TRUE(in, "loop() > 0");
        // Five keyed accesses a round, three hundred rounds; a miss at most
        // once for each of the five, should a collection have emptied the
        // cache before the loop ran.
        CHECK_EQ(in.keyed_cache_lookups() - lookups, std::uint64_t { 1500 });
        CHECK(in.keyed_cache_misses() - misses <= std::uint64_t { 5 });
        std::uint64_t const before_elements = in.keyed_cache_lookups();
        CHECK_JS_TRUE(in, "var arr = [1, 2, 3, 4]; var t = new Float64Array(4); var u = new Uint8Array(4); for (var i = 0; i < 100; i++) { arr[i & 3] = arr[(i + 1) & 3] + 1; t[i & 3] = t[(i + 1) & 3] + 0.5; u[i & 3] = i; }"
                          " arr.join() === '35,36,37,36' && t[3] === 17 && u.join() === '96,97,98,99'");
        CHECK_EQ(in.keyed_cache_lookups(), before_elements);
    }

    // --- A key string that lives across collections keeps its name: the
    // atom it remembers is the table's, whatever was swept meanwhile.
    {
        js::Interpreter in;
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var kk = ['pre', 'fix', 1].join(''); var o = {}; o[kk] = 'kept'; rd(o, kk) === 'kept'");
        in.heap().collect();
        in.heap().set_stress(true);
        CHECK_JS_TRUE(in, "twice(function () { return rd(o, kk) + rd(o, 'prefix1') + rd(o, 'pre' + 'fix' + 1); }) === 'keptkeptkept' && Object.keys(o)[0] === kk");
        CHECK_JS_TRUE(in, "var ok = true; for (var i = 0; i < 200; i++) { var k = 'dyn' + (i % 17) + 'x'; var t = {}; wr(t, k, i); t[i % 5] = i; ok = ok && rd(t, 'dyn' + (i % 17) + 'x') === i && rd(t, k) === i && rd(t, i % 5) === i && rd(t, 'dyn') === undefined; } ok");
        in.heap().set_stress(false);
        in.heap().collect();
        CHECK_JS_TRUE(in, "twice(function () { return rd(o, kk); }) === 'kept'");
    }

    // --- A string no heap owns — a String object's one-unit elements are
    // shared by every heap of the thread — keeps no atom: each heap in turn
    // makes keys of the same cells.
    for (int round = 0; round < 3; ++round) {
        js::Interpreter in;
        CHECK_JS_TRUE(in, prelude);
        CHECK_JS_TRUE(in, "var r = Object.fromEntries([new String('ab')]); var o = {}; wr(o, new String('qz')[0], 1); wr(o, new String('zq')[1], 2);"
                          " r['a'] === 'b' && rd(r, 'a') === 'b' && o.q === 2 && rd(o, 'q') === 2 && Object.keys(o).join() === 'q'");
    }

    return test::report("js keyed");
}
