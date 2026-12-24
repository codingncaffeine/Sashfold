// ===, !==, == and != at hot sites over every pairing of kinds, strings above all: constants, strings
// built with the same and with other contents, long ones, and the same string twice.
var out = [];
function make(a, b) { return a + b; }
var built1 = make('gra', 'ss'), built2 = make('gr', 'ass'), long1 = make('x'.repeat(40), 'tail'), long2 = make('x'.repeat(40), 'tail'), long3 = make('x'.repeat(40), 'tale');
var sym = Symbol('s'), sym2 = Symbol('s'), obj = {}, obj2 = {}, fn = function () {};
var vals = ['grass', 'water', 'grasz', 'gras', '', ' ', built1, built2, long1, long2, long3, String(5), '5', 5, 5.5, 0, -0, NaN, null, undefined, true, false, sym, sym2, Symbol.iterator, obj, obj2, fn, [], 10n, 10n + 0n, 11n, new String('grass'), { toString() { return 'grass'; } }];
function seq(a, b) { return a === b; } function sne(a, b) { return a !== b; }
function leq(a, b) { try { return a == b; } catch (e) { return 'E'; } } function lne(a, b) { try { return a != b; } catch (e) { return 'E'; } }
function branch(a, b) { var n = 0; if (a === b) n += 1; if (a !== b) n += 2; if (a == 'grass') n += 4; if (b != 'water') n += 8; return n; }
function sweep() {
  var parts = [];
  for (var i = 0; i < vals.length; i++) { var row = '';
    for (var j = 0; j < vals.length; j++) { var a = vals[i], b = vals[j]; var l1 = leq(a, b), l2 = lne(a, b);
      row += (seq(a, b) ? 'T' : 'f') + (sne(a, b) ? 'T' : 'f') + (l1 === 'E' ? 'E' : l1 ? 'T' : 'f') + (l2 === 'E' ? 'E' : l2 ? 'T' : 'f') + branch(a, b).toString(16); }
    parts.push(row); }
  return parts.join('|');
}
for (var r = 0; r < 3; r++) out.push(sweep());
// a site that only ever sees strings: tile kinds compared in a loop, as a world builder does
var kinds = ['grass', 'water', 'sand', 'rock']; var grid = []; for (var g = 0; g < 400; g++) grid.push(g % 7 === 0 ? make('wa', 'ter') : kinds[g % 4]);
function count(grid) { var w = 0, s = 0, o = 0; for (var i = 0; i < grid.length; i++) { var t = grid[i]; if (t === 'water') w++; else if (t === 'sand') s++; else if (t !== 'grass') o++; } return w + ',' + s + ',' + o; }
var c = ''; for (var k = 0; k < 20; k++) c = count(grid); out.push(c);
// typeof comparisons and a switch on strings
function kind(v) { switch (typeof v) { case 'string': return 's'; case 'number': return 'n'; case 'object': return v === null ? '0' : 'o'; case 'undefined': return 'u'; default: return typeof v === 'function' ? 'f' : '?'; } }
var ks = ''; for (var q = 0; q < 30; q++) ks = vals.map(kind).join(''); out.push(ks);
var text = out.join('\n'); var hash = 0; for (var z = 0; z < text.length; z++) hash = (Math.imul(hash, 31) + text.charCodeAt(z)) | 0;
(out[0] === out[2] ? 'stable ' : 'UNSTABLE ') + hash + ' ' + text.length + ' ' + out[3] + ' ' + out[4];
