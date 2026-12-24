// for-of loops and array patterns over plain arrays at hot sites: holes, arrays that grow and shrink
// under the loop, arrays that are not plain, other iterables at the same site, early exits, and the
// iteration protocol replaced and put back.
var out = [];
function sum(a) { var s = 0; for (var x of a) s += x === undefined ? 1000 : x; return s; }
function pair(a) { var [p, q, r] = a; return p + ',' + q + ',' + r; }
function firstTwo(a) { var [p, q] = a; return [p, q].join('+'); }
var log = [];
var arr = []; for (var i = 0; i < 50; i++) arr.push(i);
for (var n = 0; n < 40; n++) sum(arr); log.push(sum(arr));
var holes = [1, , 3, , 5]; log.push(sum(holes)); Array.prototype[1] = 7; log.push(sum(holes)); delete Array.prototype[1]; log.push(sum(holes));
var grown = [1, 2, 3]; var s1 = 0; for (var x of grown) { if (grown.length < 40) grown.push(x + 1); s1 += x; } log.push(s1);
var shrunk = [1, 2, 3, 4, 5, 6]; var s2 = 0; for (var y of shrunk) { shrunk.length = 3; s2 += y; } log.push(s2);
var dbl = [0.5, 1.5, 'a', null, undefined, {}, [1]]; var s3 = ''; for (var d of dbl) s3 += typeof d; log.push(s3);
var withProp = [1, 2, 3]; withProp.extra = 9; log.push(sum(withProp));
var sub = Object.setPrototypeOf([4, 5, 6], { __proto__: Array.prototype, mark: 1 }); log.push(sum(sub));
var acc = [1, 2, 3]; Object.defineProperty(acc, 1, { get() { return 20; } }); log.push(sum(acc));
log.push(sum(new Set([1, 2, 3])), sum(new Map([[1, 2]]).keys()), sum('123'.split('').map(Number)), sum(new Uint8Array([9, 9])), sum((function* () { yield 4; yield 5; })()));
for (var m = 0; m < 40; m++) { pair(arr); firstTwo(arr); }
log.push(pair(arr), pair([1]), pair([]), pair([, 2]), pair('xyz'), pair(new Set([7, 8, 9, 10])), firstTwo(holes), firstTwo([[1, 2], 3]));
function early(a, stop) { var s = 0; for (var v of a) { if (v === stop) break; s += v; } return s; }
for (var e = 0; e < 40; e++) early(arr, 25); log.push(early(arr, 25), early(arr, -1), early([], 0));
function nested(a) { var t = 0; for (var u of a) for (var w of a) { if (w > u) continue; t += w; } return t; }
log.push(nested(arr));
function swap(a) { var x = a[0], y = a[1]; [x, y] = [y, x]; return x + ':' + y; }
var sw = ''; for (var z0 = 0; z0 < 40; z0++) sw = swap([z0, z0 + 1]); log.push(sw);
out.push(log.join(' '));
// the protocol changed under hot loops, then put back
log = [];
var keptNext = Object.getPrototypeOf([][Symbol.iterator]()).next;
Object.getPrototypeOf([][Symbol.iterator]()).next = function () { var r = keptNext.call(this); if (!r.done) r.value = r.value * 2; return r; };
log.push(sum(arr), pair(arr)); Object.getPrototypeOf([][Symbol.iterator]()).next = keptNext; log.push(sum(arr), pair(arr));
var keptIter = Array.prototype[Symbol.iterator];
Array.prototype[Symbol.iterator] = function* () { yield 100; yield 200; }; log.push(sum(arr), pair(arr)); Array.prototype[Symbol.iterator] = keptIter; log.push(sum(arr), pair(arr));
var closed = 0; Object.getPrototypeOf([][Symbol.iterator]()).return = function () { closed++; return {}; };
log.push(early(arr, 25), firstTwo(arr), closed); delete Object.getPrototypeOf([][Symbol.iterator]()).return; log.push(early(arr, 25), closed);
out.push(log.join(' '));
var text = out.join('\n'); var hash = 0; for (var z = 0; z < text.length; z++) hash = (Math.imul(hash, 31) + text.charCodeAt(z)) | 0;
hash + ' ' + text;
