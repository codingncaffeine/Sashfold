function id(x) { return x; }
var O = [{ p: 1 }, { p: 2 }, { p: 9 }, { p: 'w' }];
var T = new Float64Array(16); var A = [1, 2, 3, 7, 5, 6, 7, 8]; var M = new Map([[0, 1], [1, 5], [2, 0.5], [3, -7]]);
function h0(p, q, s) { q = ((q & s) + (-2.25 == q ? p : q)); return O[(p) & 3].p || Math.imul((p + s), 9); }
function bang(x, k) { if (((x | 0) & 3) === k) throw x; return x; }
function bang2(x, k) { return bang(x, k); }
function show(v) { return typeof v === 'number' ? (Object.is(v, -0) ? '-0' : String(v)) : typeof v + ':' + String(v); }
function f0(a, b, c) { let v0 = a, v1 = c, v2 = 8, v3 = -5, v4 = 0, v5 = 0.125, v6 = c, v7 = a, v8 = 4, v9 = a; v6 = v4; v7 = -1; for (let i1 = 0; i1 < 4; i1++) { v1 = (((v8 - v4) + (1000003 / i1)) | ((v6 + 0.5) | (v2 - 4))); if (a == v6) { v2 = ((((v2 | a) / (v0 - v0)) + (c - (c + v1)))) & 255; v7 = (((v3 - a) / (7 + 1000003)) - ((1.5 - 1.5) - v5)); try { v7 = bang(v0, 2); v5 = ((v7 - ((v7 - v0) + v8))) & 1023; b = i1; } catch (e) { v8 = e; } } else { for (let i2 = 0; i2 < 3; i2++) { b = ((8 <= v8 || v1 !== true ? -7 : ((v9 & -5) | (70000 - 70000)))) & 65535; v0 = v7; } } for (let i3 = 0; i3 < 6; i3++) { { let w4 = 0; while (w4 < 4) { w4++;  c = v1; a = (((v6 | i1) & 9) * id((v7 * -3))); v8 = (((v1 & v7) + v2) * v0); } } v8 = (((v6 + v3) - (v0 - -2.25)) * ((v9 + a) - (-1 === 2 ? -2 : i1))); } } v7 = ((-4 | (v7 - v0)) ^ ((-5 | 0) / v7)); return [v0, v1, v2, v3, v4, v5].map(show).join('/'); }
function f1(a, b, c) { let v0 = a, v1 = b, v2 = c, v3 = c, v4 = -6, v5 = b, v6 = 3.75, v7 = 0.125, v8 = b, v9 = a, v10 = false; v4 = (((a - 0) - (v8 + v4)) + ((6 * v6) ^ (v7 >> 5))); v8 = (((v8 + v7) | (v6 * v3)) - v3); b = v7; if (0 <= v6) { try { v9 = bang2((v10 + ((v4 * 1) + (-8 * -2.25))), 1); { let w5 = 0; while (w5 < 1) { w5++; if (v7 != v5 || a !== v3) continue; v4 = -8; v8 = (((3.75 ^ v0) + (v0 | v9)) + 1); } } if (v6 == v3) { v2 = (((-4 | v5) | (v9 * v1)) + v0); } else { v10 = v8; } } catch (e) { v0 = e; } a = (id(((v7 < v6 ? v0 : v4) & h0(-1, a, v9)))) & 255; a = (((b | v6) & (v0 > 1.5 && v3 === v2 || 1.5 == c ? v0 : v7)) & ((7 * -4) + (v9 - v3))); } else {  } if (1.5 <= v2) { for (let i6 = 0; i6 < 4; i6++) { if (v1 !== v9) { b = (c) & 1023; } else { a = h0(v0, ((-6 << 1) | -0.5), id(v1)); } { let t = v2; v2 = v0; v0 = b; b = t; } a = v1; for (let i7 = 0; i7 < 4; i7++) { v10 = id(h0(i6, (v3 - v9), (65535 + v2))); v3 = ((v3 >>> 5)) & 65535; } } } else { v4 = v3; v10 = (((6 - v4) * (a | v4)) * ((v7 - v10) - (v0 / v4))); } for (let i8 = 0; i8 < 6; i8++) { if (i8 < v6) { v5 = v3; } else { v10 = id(((-9 ^ 9) & (b | v3))); v4 = ((((i8 >> 7) + (v9 + -2.25)) * v10)) & 255; } v5 = (((v8 - v2) - (v9 | v5)) - b); if (v4 >= v8) { for (let i9 = 0; i9 < 2; i9++) { c = (id((v10 >>> 3)) + (v1 + (-3 >>> 9))); c = ((2147483647 - -1) + (v2 + (a * b))); b = (((v9 ^ -9) | ((v8 + v2) / v6))) & 65535; } if (65535 !== -0.5) { v5 = b; } else { v5 = ((v8 != -1 && !(v6 < 7) ? (b + (c & v3)) : (h0(v6, a, v10) + (-7 | 3)))) & 255; v7 = c; } v0 = 3; } else { { let w10 = 0; while (w10 < 5) { w10++;  c = (0 + ((v1 - v3) & (v8 ^ 65535))); v1 = (((7 + a) << 2) + ((i8 + -8) + (w10 - 0.125))); b = (((v6 >>> 2) + (c + a)) << 5); } } } } v9 = id(((v6 << 7) - (0 ^ 1e10))); return [v0, v1, v2, v3, v4, v5].map(show).join('/'); }
function f2(a, b, c) { let v0 = a, v1 = c, v2 = 0.125, v3 = b; for (let i11 = 0; i11 < 5; i11++) { if (a > b || v0 < v0 || !(v1 < v3)) { v2 = (v3 + ((2 + i11) + (b ^ -4))); v2 = (((i11 + true) >>> 6) ^ ((2 - i11) / (a - i11))); v3 = ((b - (0.125 & (c - b)))) & 255; } else { { let t = a; a = v3; v3 = v2; v2 = t; } v2 = ((i11 <= v1 ? (c - b) : (a ^ v1)) - ((v3 & c) ^ (v2 * v3))); } } try { if (3 >= 0 && v0 <= a) throw v0; if (-2.25 === 0) { b = ((v1 * v1) | (h0(1023, b, 2147483647) - 0)); if (v1 === v3 || v1 === v0) { c = (((-4 >>> 9) + v3) - (id(c) + (v2 << 2))); } else { v2 = ((((v2 + b) / (v0 & v1)) + ((v0 + v3) * v2))) & 1023; } } else { v1 = ((b << 2)) & 65535; if (v0 > a) { v3 = (((c >> 2) | v1)) & 255; v1 = v3; b = (((v1 & a) | h0(a, -1, 1e10)) - ((0.5 - 1) ^ (v0 === 2 ? v1 : v3))); } else { v1 = (((6 + a) - (v3 & 1000003)) + (-0.5 * id(v2))); } } } catch (e) { c = e; } { let w12 = 0; while (w12 < 4) { w12++; if (a >= a) continue; v0 = (((v1 | 7) + (v0 * w12)) + ((b + c) | (c * -4))); a = (((b * (-2.25 + v0)) / ((c ^ w12) + (v1 + -2147483648)))) & 65535; } } for (let i13 = 0; i13 < 3; i13++) { { let w14 = 0; while (w14 < 5) { w14++;  v3 = (a ^ ((a >>> 6) << 2)); } } for (let i15 = 0; i15 < 2; i15++) { v1 = ((a | (a * c)) ^ ((b >> 8) & (null - 65535))); for (let i16 = 0; i16 < 6; i16++) { v1 = (3.75) & 255; v0 = ((c !== i15 ? 7 : (-4 | i15)) & ((1023 + 0.5) - -1)); } } { let w17 = 0; while (w17 < 2) { w17++; if (i13) continue; v0 = (false) & 1023; v3 = (v0 < v0 && !(4 == 1.5) ? v0 : ((i13 + v0) - (b >> 2))); v2 = 0; } } } v1 = (v0) & 1023; return v0 * 1 + v1 + v2 + v3; }
var out = [];
for (let k = 0; k < 40; k++) {
  out.push(show(f0(k % 7, k - 20, (k * 3) & 15)));
  out.push(show(f1(k % 7, k - 20, (k * 3) & 15)));
  out.push(show(f2(k % 7, k - 20, (k * 3) & 15)));
}
out.push(show(f0(-0, 5, 1e300)));
out.push(show(f0(1e300, NaN, -2147483648)));
out.push(show(f0(0.5, -2147483648, 1e300)));
out.push(show(f0(undefined, 0.5, 1e300)));
out.push(show(f0({}, NaN, {})));
out.push(show(f0(NaN, 's', true)));
out.push(show(f0(-0, -2147483648, 2147483647)));
out.push(show(f0(-0, undefined, -2147483648)));
for (let k = 0; k < 12; k++) out.push(show(f0(k, k * 0.5, k % 3 ? k : 'x')));
out.push(show(f1(2147483647, 4294967296, null)));
out.push(show(f1('s', undefined, 4294967296)));
out.push(show(f1(3, null, true)));
out.push(show(f1(true, -0, 7)));
out.push(show(f1(undefined, undefined, 4294967296)));
out.push(show(f1(4294967296, 2147483647, null)));
out.push(show(f1(null, 5, 0.5)));
out.push(show(f1(null, NaN, -0)));
for (let k = 0; k < 12; k++) out.push(show(f1(k, k * 0.5, k % 3 ? k : 'x')));
out.push(show(f2(4294967296, NaN, NaN)));
out.push(show(f2(4294967296, -0, {})));
out.push(show(f2(true, null, 4294967296)));
out.push(show(f2(true, NaN, 's')));
out.push(show(f2(-2147483648, null, 's')));
out.push(show(f2(undefined, 2147483647, 4294967296)));
out.push(show(f2(-2147483648, -2147483648, 1e300)));
out.push(show(f2(3, null, true)));
for (let k = 0; k < 12; k++) out.push(show(f2(k, k * 0.5, k % 3 ? k : 'x')));
O[1] = { y: 1, p: 9 }; A[2] = 'e'; M.set(1, 'm'); A.length = 5;
for (let k = 0; k < 9; k++) out.push(show(f0(k, k * 3, k - 4)));
for (let k = 0; k < 9; k++) out.push(show(f1(k, k * 3, k - 4)));
for (let k = 0; k < 9; k++) out.push(show(f2(k, k * 3, k - 4)));
out.push(Array.from(T).join(':'));
String(out.join(','))
