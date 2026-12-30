// Getters that only read, and methods of strings, as code that has been
// built into its callers: each found out again when what it rested on stops
// holding. The answers are the language's, so every way of running gives them.
(function () {
    var out = [];
    function times(n, f) { var last; for (var i = 0; i < n; i++) last = f(i); return last; }
    class Reader {
        constructor(source) { this.source = source; this.at = 0; this.kind = 'text'; }
        get place() { return this.at; }
        get code() { return this.source.charCodeAt(this.at); }
        get done() { return this.at >= this.source.length; }
        get next() { return this.place + 1; }
        get named() { return this.kind === 'text' ? 'T' : this.kind; }
        get deep() { return this.inner.at; }
        get counted() { this.count = (this.count | 0) + 1; return this.count; }
        get thrown() { throw new RangeError('at ' + this.at); }
        step() { this.at += 1; }
    }
    function walk(r) { var n = 0; while (!r.done) { n = (n * 31 + r.code) | 0; r.step(); } return n; }
    out.push(times(40, function () { return walk(new Reader('the quick brown fox')); }));
    function place(r) { return r.place; }
    var r = new Reader('abc');
    out.push(times(60, function (i) { r.at = i; return place(r); }));
    // The field a double, a string, undefined, and then a number again.
    [1.5, 'x', undefined, null, -0, 2147483647, 7].forEach(function (v) { r.at = v; out.push(String(times(20, function () { return place(r); }))); });
    r.at = 2147483647;
    function next(r) { return r.next; }
    out.push(times(40, function () { return next(r); }));
    r.at = 'z';
    out.push(times(20, function () { return next(r); }));
    r.at = 3;
    function named(r) { return r.named; }
    out.push(times(40, function () { return named(r); }));
    r.kind = 'other';
    out.push(times(40, function () { return named(r); }));
    // One that writes is run once for each read, whatever code it is in.
    function counted(r) { return r.counted; }
    times(70, function () { return counted(r); });
    out.push(r.count);
    // One that throws, and one whose field is missing half of the time.
    function thrown(r) { try { return r.thrown; } catch (e) { return e.name + ' ' + e.message; } }
    out.push(times(40, function () { return thrown(r); }));
    function deep(r) { try { return r.deep; } catch (e) { return e.name; } }
    r.inner = { at: 11 };
    out.push(times(40, function () { return deep(r); }));
    r.inner = null;
    out.push(times(20, function () { return deep(r); }));
    r.inner = { x: 1, at: 12 };
    out.push(times(20, function () { return deep(r); }));
    // The getter defined anew in its place, then a value in front of it,
    // then taken away, then another prototype.
    var replaced = 0;
    Object.defineProperty(Reader.prototype, 'place', { get: function () { replaced++; return 'new' + this.at; }, configurable: true });
    out.push(times(30, function () { return place(r); }), replaced);
    Object.defineProperty(r, 'place', { value: 'own', configurable: true });
    out.push(times(30, function () { return place(r); }));
    delete r.place;
    delete Reader.prototype.place;
    out.push(String(times(30, function () { return place(r); })));
    Object.setPrototypeOf(r, { get place() { return 'proto ' + this.at; } });
    out.push(times(30, function () { return place(r); }));
    // A getter that takes itself away as it runs.
    class Once { get it() { delete Once.prototype.it; Once.prototype.it = 5; return 4; } }
    function it(o) { return o.it; }
    var once = new Once();
    out.push(it(once) + times(30, function () { return it(once); }));
    // Sloppy getters, inherited ones, and ones reached with another receiver.
    function Old() { this.v = 3; }
    Object.defineProperty(Old.prototype, 'twice', { get: function () { return this.v * 2; } });
    function Young() { this.w = 1; this.v = 4; }
    Young.prototype = Object.create(Old.prototype);
    function twice(o) { return o.twice; }
    out.push(times(40, function () { return twice(new Old()); }), times(40, function (i) { return twice(i % 2 ? new Young() : new Old()); }));
    // Methods of strings: the edges of each, the wrong receivers, ropes.
    function code(s, i) { return s.charCodeAt(i); }
    function ends(s, t) { return [s.startsWith(t), s.endsWith(t), s.includes(t), s.indexOf(t), s.length].join(); }
    out.push(times(40, function (i) { return code('hello', i % 5); }));
    [[-1], [5], [1.5], [NaN], ['1'], [undefined], [4]].forEach(function (a) { out.push(String(times(20, function () { return code('hello', a[0]); }))); });
    out.push(times(40, function () { return ends('banana', 'an'); }), ends('', ''), ends('a', ''), ends('an', 'banana'), ends('banana', 'ana'));
    out.push(times(40, function (i) { return ends('x' + i + 'yz', 'yz'); }), ends('a\u0100b', '\u0100b'));
    function bad(s, t) { try { return s.startsWith(t); } catch (e) { return e.name; } }
    times(40, function () { return bad('abc', 'a'); });
    out.push(bad('abc', /a/), bad(null, 'a'), bad(12, 'a'), bad(new String('abc'), 'a'), bad({ startsWith: function () { return 'mine'; } }, 'a'), bad('null', null));
    function size(s) { return s.length; }
    out.push(times(40, function () { return size('four'); }), size([1, 2]), String(size(5)), size(new String('abc')), size({ length: 'L' }), size('\ud83d\ude00'));
    // A method of String.prototype replaced, hidden, given a getter, put back.
    function shout(s) { return s.startsWith('a'); }
    out.push(times(40, function () { return shout('abc'); }));
    var kept = Object.getOwnPropertyDescriptor(String.prototype, 'startsWith');
    String.prototype.startsWith = function (t) { 'use strict'; return typeof this + t; };
    out.push(times(40, function () { return shout('abc'); }));
    Object.defineProperty(String.prototype, 'startsWith', { get: function () { 'use strict'; var self = this; return function () { return 'got ' + self; }; }, configurable: true });
    out.push(times(40, function () { return shout('abc'); }));
    delete String.prototype.startsWith;
    try { shout('abc'); } catch (e) { out.push(e.name); }
    Object.prototype.startsWith = function () { return 'far'; };
    out.push(times(40, function () { return shout('abc'); }));
    delete Object.prototype.startsWith;
    Object.defineProperty(String.prototype, 'startsWith', kept);
    out.push(times(40, function () { return shout('abc'); }));
    // A string's own names, and a property only the prototype has now.
    String.prototype.extra = 9;
    function extra(s) { return s.extra; }
    out.push(times(40, function () { return extra('a'); }));
    String.prototype.extra = 10;
    out.push(times(40, function () { return extra('b'); }), String(extra(5)));
    delete String.prototype.extra;
    out.push(String(times(40, function () { return extra('c'); })));
    // Setters by the short way: strict and sloppy, one that throws.
    class Box { set v(x) { if (x < 0) throw new TypeError('low'); this.kept = x; } get v() { return this.kept; } }
    function put(b, x) { try { b.v = x; return b.v; } catch (e) { return e.message; } }
    var b = new Box();
    out.push(times(60, function (i) { return put(b, i); }), put(b, -1), put(b, 'text'));
    // The same with names nothing has read up a chain before: a getter
    // changed where it is, and a string's method made a getter.
    class Fresh { get onlyHere() { return this.f; } }
    function onlyHere(o) { return o.onlyHere; }
    var fresh = new Fresh();
    fresh.f = 'first';
    out.push(times(60, function () { return onlyHere(fresh); }));
    var told = '';
    for (var turn = 0; turn < 80; turn++) {
        if (turn === 70) Object.defineProperty(Fresh.prototype, 'onlyHere', { get: function () { return 'second'; } });
        told += onlyHere(fresh)[0];
    }
    out.push(told);
    function tail(s) { return s.trimEnd(); }
    out.push(times(60, function () { return tail('ab '); }) + '.');
    Object.defineProperty(String.prototype, 'trimEnd', { get: function () { return function () { return 'made'; }; } });
    out.push(tail('ab '), times(60, function () { return tail('ab '); }));
    // Getters that write where this code can: a variable around them, and an
    // array's end. What they read after that changes its kind, and still
    // each read runs them once.
    var ticks = 0, seen = [];
    class Teller {
        get tick() { ticks = ticks + 1; return this.f.x; }
        get noted() { seen.push(1); return this.f.x; }
    }
    function tick(t) { return t.tick; }
    function noted(t) { return t.noted; }
    var teller = new Teller();
    teller.f = { x: 1 };
    times(100, function () { return tick(teller) + noted(teller); });
    teller.f = { y: 2, x: 'two' };
    out.push(tick(teller), noted(teller), ticks, seen.length);
    times(100, function (i) { teller.f = i % 3 ? { x: i } : { z: i, x: i }; return tick(teller) + noted(teller); });
    out.push(ticks, seen.length);
    return out.join('|');
})()
