// The array methods that take a callback, over arrays that are dense, have holes, are changed by the
// callback, inherit an element, and over things that are not arrays.
var out = [];
function run(a) { var seen = []; var r = [a.some(function (v, i, o) { seen.push(i + ':' + v); return v === 'stop'; }), a.every(function (v) { return v !== 3; }), a.filter(function (v, i) { return i % 2 === 0; }).join('/'), a.map(function (v, i) { return v + '' + i; }).join('/'), String(a.find(function (v) { return v === undefined; })), a.findIndex(function (v) { return v === undefined; }), String(a.findLast(function (v) { return v > 1; })), a.findLastIndex(function (v) { return v === 1; })]; var fe = []; a.forEach(function (v, i) { fe.push(i); }); return r.join(',') + '|' + seen.join(' ') + '|' + fe.join(''); }
out.push(run([1, 2, 3, 4]), run([1, , 3, , 5]), run([]), run([undefined, null, 'stop', 9]), run(new Array(5)), run([0.5, -0, NaN]));
var p = [1, , 3]; Array.prototype[1] = 'proto'; out.push(run(p)); delete Array.prototype[1];
var acc = [1, 2, 3]; Object.defineProperty(acc, 1, { get() { return 'got'; } }); out.push(run(acc));
out.push(Array.prototype.filter.call({ length: 3, 0: 'a', 2: 'c' }, function () { return true; }).join('/'), Array.prototype.some.call({ length: 2, 1: 'z' }, function (v) { return v === 'z'; }));
out.push(Array.prototype.map.call('xyz', function (v, i) { return v + i; }).join(''));
var grow = [1, 2, 3]; var g = []; grow.forEach(function (v, i) { if (i === 0) { grow.push(4); grow[1] = 'changed'; } g.push(v); }); out.push(g.join(','));
var shrink = [1, 2, 3, 4, 5]; var s = []; shrink.forEach(function (v, i) { if (i === 1) shrink.length = 3; s.push(v); }); out.push(s.join(','));
var del = [1, 2, 3, 4]; var d = []; del.forEach(function (v, i) { if (i === 0) delete del[2]; d.push(v); }); out.push(d.join(','));
var big = []; for (var i = 0; i < 300; i++) big.push(i); var total = 0; for (var r = 0; r < 4; r++) { total += big.filter(function (v) { return v % 3 === 0; }).length + (big.some(function (v) { return v === 299; }) ? 1 : 0) + big.map(function (v) { return v * 2; })[299]; } out.push(total);
var typed = new Float64Array([1.5, 2.5]); out.push(Array.prototype.filter.call(typed, function (v) { return v > 2; }).join(','));
class Sub extends Array {} var sub = Sub.from([1, 2, 3]); out.push(sub.map(function (v) { return v + 1; }) instanceof Sub, sub.filter(function () { return true; }).length);
out.join('\n');
