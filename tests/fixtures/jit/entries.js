// Optimized code entered from outside its own flow: at a catch handler after a callee threw, at a switch's
// cases, in a function that was running when its optimized code was made. What was made before such a place
// must be read from the frame after it, in loops above all.
var out = [];
function thrower(i) { if (i % 3 === 0) throw i; return i; }
function deep(i) { return thrower(i) + 1; }
// A callee throws, the caller catches in a loop, and uses a parameter and a local from before the loop.
function caught(a, n) { var k = a * 2, s = 0; for (var i = 0; i < n; i++) { try { s += deep(i); } catch (e) { s += a + k + e; } } return s + k; }
for (var r = 0; r < 60; r++) out.push(caught(r % 5, 20));
// Not in a loop: what follows the catch reads what was made before the try.
function once(a, b) { var k = a * 2, r; try { r = deep(b); } catch (e) { r = e + k; } return r + k + a; }
for (var r = 0; r < 60; r++) out.push(once(r, r % 7));
// Two loops deep, the handler in the inner one, values from before each loop used after it.
function nested(a, n) { var total = 0, k = a + 0.5; for (var i = 0; i < n; i++) { var row = i * 2; for (var j = 0; j < 4; j++) { try { total += thrower(i + j); } catch (e) { total += row + k; } } total += row - a; } return total; }
for (var r = 0; r < 60; r++) out.push(nested(r % 4, 9));
// A finally around the call, a catch around that.
function finals(a, n) { var s = "", k = a + "k"; for (var i = 0; i < n; i++) { try { try { s += thrower(i); } finally { s += k; } } catch (e) { s += "c" + e + a; } } return s; }
for (var r = 0; r < 40; r++) out.push(finals(r % 3, 7));
// A switch in a loop: every case reads values from before the loop.
function cases(a, n) { var k = a * 3, s = 0, t = "x"; for (var i = 0; i < n; i++) { switch (i & 3) { case 0: s += a; break; case 1: s -= k; break; case 2: t += k; break; default: s += i; } } return s + t; }
for (var r = 0; r < 60; r++) out.push(cases(r % 6, 13));
// A walk inside a loop, and a throw out of the walk.
function walks(a, list) { var k = a + 1, s = 0; for (var i = 0; i < 3; i++) { try { for (var v of list) s += thrower(v) + k; } catch (e) { s += e * k - a; } } return s; }
for (var r = 0; r < 60; r++) out.push(walks(r % 5, [1, 2, 4, r % 9, 5]));
// A function called once whose loop runs long: its optimized code is made while it runs, and it goes on
// in that code at the next catch.
out.push((function (seed) { var base = seed * 3, s = 0; for (var i = 0; i < 9000; i++) { try { s += deep(i); } catch (e) { s += base + e; } } return s + base; })(7));
out.push((function (seed) { function c() { throw seed; } function b() { c(); } function a() { b(); } var got = 0; for (var i = 0; i < 9000; i++) { try { a(); } catch (e) { got += e; } } return got; })(2));
// The same with a callee built in around the thrower, in strict code.
var strict = (function () { "use strict";
    const through = (i) => deep(i) * 2;
    function run(a, n) { const k = a * 5; let s = 0; for (let i = 0; i < n; i++) { try { s += through(i); } catch (e) { s += k + e + a; } } return s; }
    var all = []; for (var r = 0; r < 60; r++) all.push(run(r % 5, 17)); all.push(run(3, 7000)); return all.join("/"); })();
out.push(strict);
String(out.join(","))
