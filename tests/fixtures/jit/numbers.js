(function () {
    function show(v) { return typeof v === 'number' ? (Object.is(v, -0) ? '-0' : String(v)) : typeof v === 'object' ? (v === null ? 'null' : 'obj') : String(v); }
    var vals = [0, -0, 1, -1, 3, 0.5, -1.5, 2147483647, -2147483648, 2147483648, 4294967295, 1e21, NaN, Infinity, -Infinity, 0.1, undefined, null, true, false, {}, '', '5', 5n];
    function ops(a, b) {
        var r = [];
        try { r.push(a + b, a - b, a * b, a / b, a % b); } catch (e) { r.push('E'); }
        try { r.push(a >>> b, a >> b, a << b, a | b, a & b, a ^ b); } catch (e) { r.push('E'); }
        r.push(a === b, a !== b);
        try { r.push(a == b, a != b, a < b, a <= b, a > b, a >= b, -a); } catch (e) { r.push('E'); }
        r.push(!a, !!b);
        var j = 0;
        try { if (a < b) j |= 1; if (a <= b) j |= 2; if (a > b) j |= 4; if (a >= b) j |= 8; } catch (e) { j |= 256; }
        if (a === b) j |= 16; if (a !== b) j |= 32;
        try { if (a == b) j |= 64; if (a != b) j |= 128; } catch (e) { j |= 512; }
        if (a) j |= 1024; if (!b) j |= 2048; if (a && b) j |= 4096; if (a || b) j |= 8192;
        r.push(j);
        return r.map(show).join(',');
    }
    var obj = {}, same = obj, lines = [];
    for (var round = 0; round < 2; round++) {
        var acc = [];
        for (var i = 0; i < vals.length; i++)
            for (var k = 0; k < vals.length; k++)
                acc.push(ops(vals[i], vals[k]));
        acc.push(ops(obj, same), ops(obj, {}), ops(obj, null), ops(undefined, obj), ops(null, undefined));
        lines.push(acc.join('|'));
    }
    function mix(n) { var s = 0.5, t = 1, u = 2147483000, h = 0; for (var i = 0; i < n; i++) { s = s * 1.0000001 + i / 3; t = (t * 31 + i) >>> 0; u = u + 100; h = (h ^ (t >>> 7)) >>> 0; if (s > 1e5) s = s / 7.5 - 0.25; } return [s, t, u, h].join(' '); }
    function neg(n) { var a = 0, b = -2147483648, c = 1.5, z = 0; for (var i = 0; i < n; i++) { a = -a + i; b = -b; c = -c; z = -(i - i); } return [a, b, c, Object.is(z, -0)].join(' '); }
    var text = lines.join('\n'), hash = 0;
    for (var q = 0; q < text.length; q++) hash = (Math.imul(hash, 31) + text.charCodeAt(q)) | 0;
    return (lines[0] === lines[1] ? 'stable ' : 'UNSTABLE ') + hash + ' ' + text.length + '\n' + ops(0.5, 3) + '\n' + ops(-0, 0) + '\n' + ops(4294967295, 1) + '\n' + ops(null, undefined) + '\n' + ops(obj, null) + '\n' + mix(3000) + '\n' + neg(101);
})()
