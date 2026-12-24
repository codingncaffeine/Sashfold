(function () {
    var log = [];
    function note() { log.push(Array.prototype.slice.call(arguments).join(',')); }
    function sum(a) { var s = 0; for (var x of a) s += x; return s; }
    function firstTwo(a) { var [p, q] = a; return p + '/' + q; }
    function restOf(a) { var [h, , ...t] = a; return h + '|' + t.join('+'); }
    function defaults(a) { var [p = 'dp', q = 'dq', r = 'dr'] = a; return [p, q, r].join(''); }
    function run(tag) {
      var a = [1, 2, 3, 4];
      note(tag, 'sum', sum(a), firstTwo(a), restOf(a), defaults([undefined, 5]), defaults([]));
      // growing and shrinking while walked
      var b = [1, 2, 3], seen = [];
      for (var x of b) { seen.push(x); if (x === 1) b.push(9); if (x === 2) b.length = 3; }
      note(tag, 'grow', seen.join(' '));
      // holes read up the chain
      var h = [1, , 3]; var hs = [];
      for (var y of h) hs.push(String(y));
      note(tag, 'holes', hs.join(' '), firstTwo([, 7]));
      // break, continue, return and throw inside
      var c = 0; for (var z of [5, 6, 7, 8]) { if (z === 6) continue; if (z === 8) break; c += z; }
      function early(arr) { for (var e of arr) { if (e > 1) return e; } return -1; }
      var caught = ''; try { for (var t of [1, 2]) { throw new Error('in body ' + t); } } catch (err) { caught = err.message; }
      note(tag, 'exits', c, early([1, 2, 3]), caught);
      // nested over the same array, and an inner loop reached many times
      var n = 0; var same = [1, 2, 3];
      for (var i1 of same) for (var i2 of same) { if (i2 === 3) break; n += i1 * i2; }
      note(tag, 'nested', n);
      // other iterables keep the protocol
      var m = new Map([[1, 'a'], [2, 'b']]), ms = [];
      for (var [k, v] of m) ms.push(k + v);
      for (var v2 of m.values()) ms.push(v2);
      for (var ch of 'h\u{1F600}i') ms.push(ch.length);
      for (var el of new Uint8Array([7, 8])) ms.push(el);
      for (var se of new Set([3, 3, 4])) ms.push(se);
      (function () { for (var ar of arguments) ms.push(ar); })('x', 'y');
      note(tag, 'others', ms.join(' '));
      // an array with a property of its own, a subclass, and a frozen one
      var own = [1, 2]; own.extra = 1; class Sub extends Array {} var sub = Sub.from([4, 5]); var fr = Object.freeze([6, 7]);
      note(tag, 'kinds', sum(own), sum(sub), sum(fr), firstTwo(sub));
      // generators
      function* gen(arr) { for (var g of arr) yield g * 2; }
      note(tag, 'gen', Array.from(gen([1, 2, 3])).join(' '), sum(gen([1, 2])));
      // a pattern in a for-of head, and one nested in another
      var pairs = [[1, 2], [3, 4]], ps = 0; for (var [pa, pb] of pairs) ps += pa * pb;
      var [[d1, d2], [d3]] = pairs;
      note(tag, 'patterns', ps, d1, d2, d3);
    }
    for (var warm = 0; warm < 3; warm++) { log.length = 0; run('plain'); }
    var plain = log.slice();
    // A `return` found from an array iterator: a walk that ends early must call it.
    var IteratorPrototype = Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]()));
    var closes = 0;
    IteratorPrototype.return = function () { closes++; return {}; };
    log.length = 0; run('return'); note('closes', closes);
    var withReturn = log.slice();
    delete IteratorPrototype.return;
    // A getter up the chain for a hole.
    Object.defineProperty(Array.prototype, 1, { get: function () { return 'G'; }, set: function (v) { Object.defineProperty(this, 1, { value: v, writable: true, enumerable: true, configurable: true }); }, configurable: true });
    log.length = 0;
    (function () { var h = [1, , 3], hs = []; for (var y of h) hs.push(String(y)); var [g0, g1, g2] = [9, , 8]; var [, ...gr] = [1, , 3]; note('getter', hs.join(' '), g0, g1, g2, gr.join('+')); })();
    var withGetter = log.slice();
    delete Array.prototype[1];
    // next replaced: the protocol's own.
    var ArrayIteratorPrototype = Object.getPrototypeOf([][Symbol.iterator]());
    var realNext = ArrayIteratorPrototype.next, nexts = 0;
    ArrayIteratorPrototype.next = function () { nexts++; return realNext.call(this); };
    log.length = 0; run('next'); note('nexts', nexts > 0);
    var withNext = log.slice();
    ArrayIteratorPrototype.next = realNext;
    // @@iterator replaced.
    var realIter = Array.prototype[Symbol.iterator], iters = 0;
    Array.prototype[Symbol.iterator] = function () { iters++; return realIter.call(this); };
    log.length = 0; run('iter'); note('iters', iters > 0);
    var withIter = log.slice();
    Array.prototype[Symbol.iterator] = realIter;
    // Put back: the direct walk again.
    log.length = 0; run('again'); var again = log.slice();
    // Replaced while a loop runs: the loop already begun keeps what it started with.
    var mid = [], midArr = [1, 2, 3, 4];
    for (var q of midArr) { mid.push(q); if (q === 2) Array.prototype[Symbol.iterator] = function () { return realIter.call([0]); }; }
    for (var q2 of midArr) mid.push('r' + q2);
    Array.prototype[Symbol.iterator] = realIter;
    // `return` added while a loop runs, then the loop broken out of.
    var midCloses = 0;
    for (var q3 of midArr) { if (q3 === 2) { IteratorPrototype.return = function () { midCloses++; return {}; }; break; } }
    delete IteratorPrototype.return;
    var all = [plain, withReturn, withGetter, withNext, withIter, again, mid, ['midCloses', midCloses]].map(function (l) { return l.join(';'); }).join('\n');
    var hash = 0; for (var qi = 0; qi < all.length; qi++) hash = (Math.imul(hash, 31) + all.charCodeAt(qi)) | 0;
    return hash + ' ' + all.length + ' closes=' + closes + ' mid=' + mid.join('') + ' midCloses=' + midCloses + '\n' + plain.join('\n');
})()
