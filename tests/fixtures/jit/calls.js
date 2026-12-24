// Calls of Math functions at hot sites, with every kind of argument, odd argument counts, the function
// replaced under the loop and put back, and callees that are not functions.
var out = [];
function show(v) { return typeof v === 'number' ? (Object.is(v, -0) ? '-0' : String(v)) : String(v); }
var vals = [0, -0, 1, -1, 2, 3, 0.5, -0.5, 1.5, 2.5, -2.5, 2147483647, -2147483648, 2147483648, -2147483649, 4294967295, 4294967296, 65536, 46341, 1e21, -1e21, 1e-7, NaN, Infinity, -Infinity, 9007199254740992, 0.1, 123456789.123, undefined, null, true, false, '', '9', ' 16 ', 'a', {}, [], [4], { valueOf() { return 25; } }];
function one(x) {
  var r = [];
  r.push(Math.sqrt(x), Math.floor(x), Math.ceil(x), Math.round(x), Math.trunc(x), Math.abs(x), Math.sign(x), Math.fround(x));
  return r;
}
function two(x, y) {
  var r = [];
  r.push(Math.imul(x, y), Math.max(x, y), Math.min(x, y));
  return r;
}
function sweep() {
  var parts = [];
  for (var i = 0; i < vals.length; i++) {
    parts.push(one(vals[i]).map(show).join(','));
    for (var j = 0; j < vals.length; j++) parts.push(two(vals[i], vals[j]).map(show).join(','));
  }
  return parts.join(';');
}
for (var round = 0; round < 3; round++) out.push(sweep());
// odd argument counts at the same kind of site
function counts(x) { return [Math.sqrt(), Math.sqrt(x, 9), Math.imul(x), Math.imul(x, 3, 4), Math.max(x), Math.max(x, 1, 2), Math.floor()].map(show).join(','); }
var c = ''; for (var k = 0; k < 40; k++) c = counts(k % 7 + 0.5);
out.push(c);
// a hot site, then the function is replaced, then put back; and a site that sees a callee that is no function
function hot(f, n) { var s = 0; for (var i = 0; i < n; i++) s += Math.sqrt(i) + Math.imul(i, 2654435761) % 1000; return s; }
out.push(show(hot(null, 300)));
var real = Math.sqrt; Math.sqrt = function (x) { return x + 1; }; out.push(show(hot(null, 300)));
Math.sqrt = Math.abs; out.push(show(hot(null, 300)));
Math.sqrt = real; out.push(show(hot(null, 300)));
var realImul = Math.imul; Math.imul = Math.max; out.push(show(hot(null, 300))); Math.imul = realImul;
function via(g, x, y) { return g(x, y); }
var acc = []; var fs = [Math.imul, Math.max, Math.sqrt, Math.min, function (a, b) { return a - b; }];
for (var m = 0; m < 200; m++) acc.push(via(fs[m % fs.length], m * 1.5, m - 2000));
out.push(acc.map(show).join(',').length + ':' + acc.slice(190).map(show).join(','));
function bad(g) { try { return g(4); } catch (e) { return e instanceof TypeError ? 'TypeError' : 'other'; } }
var gs = [Math.sqrt, Math.sqrt, undefined, 5, Math.sqrt, {}]; var b = [];
for (var n = 0; n < 60; n++) b.push(bad(gs[n % gs.length]));
out.push(b.slice(0, 6).join(','));
// arguments whose conversion runs script, at a site that has only seen numbers
var log = []; function conv(v) { return Math.floor(v) + Math.imul(v, v); }
for (var p = 0; p < 40; p++) conv(p + 0.25);
out.push(show(conv({ valueOf() { log.push('v'); return 7.9; } })) + log.join(''));
try { conv(1n); out.push('no throw'); } catch (e) { out.push(e instanceof TypeError ? 'TypeError' : 'other'); }
try { conv(Symbol()); out.push('no throw'); } catch (e) { out.push(e instanceof TypeError ? 'TypeError' : 'other'); }
var text = out.join('\n'); var hash = 0; for (var q = 0; q < text.length; q++) hash = (Math.imul(hash, 31) + text.charCodeAt(q)) | 0;
(out[0] === out[2] ? 'stable ' : 'UNSTABLE ') + hash + ' ' + text.length + ' | ' + out.slice(3).join(' | ');
