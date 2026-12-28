// The remainder of int32s in optimized code, with the cases that are no int32: a zero or negative divisor, minus zero.
function m(a, b) { return a % b; }
function wrap(i, n) { return (i % n + n) % n; }
function parity(list) { let c = 0; for (let i = 0; i < list.length; i++) c += list[i] % 2 === 0 ? 1 : list[i] % 3; return c; }
function fmt(v) { return Object.is(v, -0) ? "-0" : String(v); }
var out = [];
var pairs = [[7, 3], [-7, 3], [7, -3], [-7, -3], [0, 5], [-0, 5], [6, 3], [-6, 3], [5, 0], [0, 0], [2147483647, 2], [-2147483648, -1], [-2147483648, 3], [1, 2147483647], [5.5, 2], [5, 2.5], [-4, 2], [4, -2], [NaN, 2], [3, Infinity], ["9", 4], [9, "4"], [null, 3], [true, 2]];
for (var round = 0; round < 3; round++) {
  var s = 0;
  for (var k = 0; k < 400; k++) { s += m(k, 7) + wrap(k - 200, 9) + m(k * 3, k + 1); }
  out.push(s, parity([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, -3, -4]));
  for (var p of pairs) out.push(fmt(m(p[0], p[1])));
  for (var j = 0; j < 300; j++) s += m(-j, 5);      // minus zero at every fifth
  out.push(s, fmt(m(-10, 5)), fmt(wrap(-10, 5)));
}
String(out.join(","))
