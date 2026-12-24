#include "JsTest.h"

#include "js/Interpreter.h"

#include <string>

using namespace sashfold;

namespace {

js::Interpreter& fresh()
{
    static js::Interpreter* interpreter = nullptr;
    delete interpreter;
    interpreter = new js::Interpreter();
    interpreter->heap().set_stress(true);
    return *interpreter;
}

// The number-to-string paths through script: the Number library's own
// tests are in test_js_runtime; these are the conversion edges pages hit.
void test_number_strings()
{
    js::Interpreter& in = fresh();
    CHECK_JS_STRING(in, "String(123456789)", "123456789");
    CHECK_JS_STRING(in, "String(0.1)", "0.1");
    CHECK_JS_STRING(in, "String(1e21)", "1e+21");
    CHECK_JS_STRING(in, "String(1e-7)", "1e-7");
    CHECK_JS_STRING(in, "String(123e-20)", "1.23e-18");
    CHECK_JS_STRING(in, "String(-1.5)", "-1.5");
    CHECK_JS_STRING(in, "String(2 ** 53)", "9007199254740992");
    CHECK_JS_STRING(in, "String(1 / 3)", "0.3333333333333333");
    CHECK_JS_STRING(in, "String(5e-324)", "5e-324");
    CHECK_JS_STRING(in, "String(1.7976931348623157e308)", "1.7976931348623157e+308");
    CHECK_JS_STRING(in, "(0.000001).toString()", "0.000001");
    CHECK_JS_STRING(in, "(100).toString(36)", "2s");
    CHECK_JS_STRING(in, "(-0.5).toString(2)", "-0.1");
    CHECK_JS_STRING(in, "(1e21).toString(16)", "3635c9adc5dea00000");
    CHECK_JS_STRING(in, "(12345.6789).toFixed(2)", "12345.68");
    CHECK_JS_STRING(in, "(0.5).toFixed(0)", "1");
    CHECK_JS_STRING(in, "(1.45).toFixed(1)", "1.4");
    CHECK_JS_STRING(in, "(-0).toFixed(2)", "0.00");
    CHECK_JS_STRING(in, "(1000000000000000128).toFixed(0)", "1000000000000000128");
    CHECK_JS_STRING(in, "(1.5e-10).toExponential(3)", "1.500e-10");
    CHECK_JS_STRING(in, "(0).toPrecision(3)", "0.00");
    CHECK_JS_STRING(in, "(123.456).toPrecision(2)", "1.2e+2");
    CHECK_JS_STRING(in, "(0.00001).toPrecision(1)", "0.00001");
    CHECK_JS_STRING(in, "(0.000001).toPrecision(1)", "0.000001");
    CHECK_JS_STRING(in, "(0.0000001).toPrecision(1)", "1e-7");
    CHECK_JS_TRUE(in, "Number('12.5e-1') === 1.25 && Number('  0x1F  ') === 31 && Number('-0x1F') !== Number('-0x1F') && Number('1e') !== Number('1e') && Number('.5') === 0.5 && Number('5.') === 5 && Number('Infinity') === Infinity && Number('infinity') !== Number('infinity')");
    CHECK_JS_TRUE(in, "parseInt('123abc') === 123 && parseInt('  0x10  ') === 16 && parseInt('0x10', 10) === 0 && parseInt('-0') === 0 && Object.is(parseInt('-0'), -0) && parseInt('12', 0) === 12 && parseInt('0b1') === 0 && parseInt('1e3') === 1");
    CHECK_JS_TRUE(in, "parseFloat('1e3x') === 1000 && parseFloat('0x10') === 0 && parseFloat('  .5.5') === 0.5 && parseFloat('-.5') === -0.5 && Object.is(parseFloat('-0'), -0) && parseFloat('Infinityx') === Infinity && parseFloat('1e') === 1 && parseFloat('1e+') === 1");
    CHECK_JS_TRUE(in, "(255).toString(16) === 'ff' && (255).toString(16).toUpperCase() === 'FF' && (0.1 + 0.2).toFixed(10) === '0.3000000000' && (25).toString(2) === '11001'");
    CHECK_JS_TRUE(in, "Number.MAX_SAFE_INTEGER + 2 === Number.MAX_SAFE_INTEGER + 1 && 0.1 * 3 !== 0.3 && 9007199254740993 === 9007199254740992");
}

// ToInt32 and ToUint32 (§7.1.6, §7.1.7) as the bitwise operators apply
// them: truncation toward zero, then modulo 2^32, for numbers of every size —
// those a 64-bit integer holds, which take the short way, and those beyond.
void test_integer_conversions()
{
    js::Interpreter& in = fresh();
    CHECK_JS_TRUE(in, "(2147483647 | 0) === 2147483647 && (2147483648 | 0) === -2147483648 && (-2147483648 | 0) === -2147483648 && (-2147483649 | 0) === 2147483647");
    CHECK_JS_TRUE(in, "(4294967296 | 0) === 0 && (4294967301 | 0) === 5 && (-4294967301 | 0) === -5 && (4294967295 | 0) === -1");
    CHECK_JS_TRUE(in, "(0.9 | 0) === 0 && (-0.9 | 0) === 0 && (1.9 | 0) === 1 && (-1.9 | 0) === -1 && (2147483647.9 | 0) === 2147483647 && (-2147483648.9 | 0) === -2147483648");
    CHECK_JS_TRUE(in, "(NaN | 0) === 0 && (Infinity | 0) === 0 && (-Infinity | 0) === 0 && (-0 | 0) === 0");
    CHECK_JS_TRUE(in, "(2 ** 53 | 0) === 0 && ((2 ** 53 + 2) | 0) === 2 && ((2 ** 62 + 2 ** 40 * 3) | 0) === 0 && (9007199254740991 | 0) === -1");
    // Beyond what a 64-bit integer holds: every such number is a multiple
    // of 2^32 but for the last of these, which is built so that it is not.
    CHECK_JS_TRUE(in, "(2 ** 63 | 0) === 0 && (-(2 ** 63) | 0) === 0 && (1e20 | 0) === 1661992960 && (-1e20 | 0) === -1661992960 && (1e300 | 0) === 0 && (1.7976931348623157e308 | 0) === 0");
    CHECK_JS_TRUE(in, "(-1 >>> 0) === 4294967295 && (4294967296.5 >>> 0) === 0 && (-4294967297 >>> 0) === 4294967295 && (1e20 >>> 0) === 1661992960 && (-0.5 >>> 0) === 0 && (NaN >>> 0) === 0");
    CHECK_JS_TRUE(in, "(1 << 31) === -2147483648 && (5000000000 ^ 1) === 705032705 && (~4294967296) === -1 && (3000000000 & 4294967295) === -1294967296");
}

// The functions of numbers alone, called with numbers and without: the
// same answers either way, extra arguments ignored where the function
// ignores them and heard where it does not.
void test_math_of_numbers()
{
    js::Interpreter& in = fresh();
    CHECK_JS_TRUE(in, "Math.floor(2.7) === 2 && Math.floor(-2.1) === -3 && Object.is(Math.floor(-0), -0) && Math.floor('2.7') === 2 && Math.floor(2.7, 9) === 2 && Math.floor() !== Math.floor()");
    CHECK_JS_TRUE(in, "Math.floor({ valueOf() { return 4.5; } }) === 4 && Math.abs(-3) === 3 && Math.sqrt(16) === 4 && Math.trunc(-4.7) === -4 && Object.is(Math.round(-0.2), -0) && Math.round(2.5) === 3 && Math.round(-2.5) === -2 && Math.sign(-7) === -1");
    CHECK_JS_TRUE(in, "Math.imul(3, 4) === 12 && Math.imul(0xffffffff, 5) === -5 && Math.imul(2147483647, 2147483647) === 1 && Math.imul(4294967296 + 3, 2) === 6 && Math.imul(2.9, 3.9) === 6 && Math.imul('3', 4) === 12 && Math.imul(3) === 0 && Math.imul(3, 4, 99) === 12 && Math.imul(NaN, 4) === 0 && Math.imul(1e20, 1) === 1661992960");
    CHECK_JS_TRUE(in, "Math.max(1, 2) === 2 && Math.max(2, 1) === 2 && Object.is(Math.max(0, -0), 0) && Object.is(Math.max(-0, 0), 0) && Object.is(Math.max(-0, -0), -0) && Math.max(1, NaN) !== Math.max(1, NaN) && Math.max(NaN, 1) !== Math.max(NaN, 1) && Math.max(-Infinity, 5) === 5");
    CHECK_JS_TRUE(in, "Math.min(1, 2) === 1 && Math.min(2, 1) === 1 && Object.is(Math.min(0, -0), -0) && Object.is(Math.min(-0, 0), -0) && Object.is(Math.min(0, 0), 0) && Math.min(1, NaN) !== Math.min(1, NaN) && Math.min(Infinity, 5) === 5");
    CHECK_JS_TRUE(in, "Math.max(1, 2, 3) === 3 && Math.min(3, 2, 1) === 1 && Math.max(7) === 7 && Math.max() === -Infinity && Math.min() === Infinity && Math.max('5', 2) === 5 && Math.max(1, '9') === 9");
    // Both arguments are converted even when the first is already NaN.
    CHECK_JS_STRING(in, "(function () { var log = []; Math.max(NaN, { valueOf() { log.push('second'); return 1; } }); Math.min({ valueOf() { log.push('first'); return NaN; } }, { valueOf() { log.push('again'); return 1; } }); return log.join(); })()", "second,first,again");
    // The functions are ordinary ones still: called by another name, with
    // call and apply, and replaced.
    CHECK_JS_TRUE(in, "(function () { var floor = Math.floor, imul = Math.imul; var kept = Math.max; Math.max = function () { return 'mine'; }; var mine = Math.max(1, 2); Math.max = kept; return floor(3.5) === 3 && imul.call(null, 5, 5) === 25 && Math.min.apply(null, [4, 2]) === 2 && mine === 'mine' && Math.max(1, 2) === 2 && Math.floor.name === 'floor' && Math.imul.length === 2; })()");
}

} // namespace

int main()
{
    test_number_strings();
    test_integer_conversions();
    test_math_of_numbers();
    return sashfold::test::report("js_number");
}
