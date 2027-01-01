#include "JsTest.h"

#include "js/Interpreter.h"
#include "js/Object.h"
#include "platform/Memory.h"
#include "platform/ScriptThread.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

using namespace sashfold;

namespace {

// Every realm here runs under heap stress: a collection at every
// allocation, so an unrooted value fails the first time.
js::Interpreter& fresh()
{
    static js::Interpreter* interpreter = nullptr;
    delete interpreter;
    interpreter = new js::Interpreter();
    interpreter->heap().set_stress(true);
    return *interpreter;
}

bool is_nan(js::Interpreter& in, std::string_view source)
{
    test::JsRun const run = test::run_js(in, source);
    return run.ok && run.value.is_number() && std::isnan(run.value.as_number());
}

bool is_negative_zero(js::Interpreter& in, std::string_view source)
{
    test::JsRun const run = test::run_js(in, source);
    return run.ok && run.value.is_number() && run.value.as_number() == 0 && std::signbit(run.value.as_number());
}

bool is_undefined(js::Interpreter& in, std::string_view source)
{
    test::JsRun const run = test::run_js(in, source);
    return run.ok && run.value.is_undefined();
}

void test_arithmetic_and_coercion()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "1 + 2", 3);
    CHECK_JS_NUMBER(in, "7 - 10", -3);
    CHECK_JS_NUMBER(in, "6 * 7", 42);
    CHECK_JS_NUMBER(in, "1 / 4", 0.25);
    CHECK_JS_NUMBER(in, "7 % 3", 1);
    CHECK_JS_NUMBER(in, "-7 % 3", -1);
    CHECK_JS_NUMBER(in, "2 ** 10", 1024);
    CHECK_JS_NUMBER(in, "2 ** 3 ** 2", 512);
    CHECK_JS_NUMBER(in, "(-2) ** 2", 4);
    CHECK(is_nan(in, "1 ** Infinity"));
    CHECK(is_nan(in, "(-1) ** Infinity"));
    CHECK_JS_NUMBER(in, "NaN ** 0", 1);
    CHECK_JS_NUMBER(in, "'5' * '2'", 10);
    CHECK_JS_STRING(in, "'5' + 2", "52");
    CHECK_JS_NUMBER(in, "'5' - 2", 3);
    CHECK_JS_NUMBER(in, "true + true", 2);
    CHECK_JS_NUMBER(in, "1 + null", 1);
    CHECK(is_nan(in, "1 + undefined"));
    CHECK_JS_STRING(in, "[] + {}", "[object Object]");
    CHECK_JS_STRING(in, "[] + []", "");
    CHECK_JS_STRING(in, "[1, 2] + ''", "1,2");
    CHECK_JS_STRING(in, "1 + '' + 2", "12");
    CHECK(is_nan(in, "0 / 0"));
    CHECK_JS_NUMBER(in, "1 / 0", INFINITY);
    CHECK_JS_NUMBER(in, "-1 / 0", -INFINITY);
    CHECK(is_negative_zero(in, "-0"));
    CHECK(is_negative_zero(in, "0 * -1"));
    CHECK(is_negative_zero(in, "-7 % 7"));
    CHECK_JS_NUMBER(in, "+'  12  '", 12);
    CHECK_JS_NUMBER(in, "+'0x10'", 16);
    CHECK(is_nan(in, "+'1_0'"));
    CHECK_JS_NUMBER(in, "+''", 0);
    CHECK_JS_NUMBER(in, "+[]", 0);
    CHECK_JS_NUMBER(in, "+[5]", 5);
    CHECK(is_nan(in, "+[1, 2]"));
    CHECK_JS_NUMBER(in, "+true", 1);
    CHECK_JS_NUMBER(in, "-'3'", -3);
    CHECK_JS_NUMBER(in, "~5", -6);
    CHECK_JS_NUMBER(in, "~~3.7", 3);
    CHECK_JS_TRUE(in, "!0");
    CHECK_JS_FALSE(in, "!'a'");
    CHECK_JS_TRUE(in, "!!{}");
    CHECK_JS_NUMBER(in, "0.1 + 0.2", 0.30000000000000004);
    CHECK_JS_STRING(in, "typeof (1 + '1')", "string");
    CHECK_JS_STRING(in, "String(-0)", "0");
    CHECK_JS_STRING(in, "'' + 1e21", "1e+21");
    CHECK_JS_STRING(in, "'' + 123456789012345680000", "123456789012345680000");
    CHECK_JS_STRING(in, "'' + 0.000001", "0.000001");
    CHECK_JS_STRING(in, "'' + 1e-7", "1e-7");
}

void test_comparison_and_equality()
{
    js::Interpreter& in = fresh();
    CHECK_JS_TRUE(in, "1 == 1");
    CHECK_JS_TRUE(in, "'1' == 1");
    CHECK_JS_TRUE(in, "1 == '1'");
    CHECK_JS_FALSE(in, "'1' === 1");
    CHECK_JS_TRUE(in, "null == undefined");
    CHECK_JS_FALSE(in, "null === undefined");
    CHECK_JS_FALSE(in, "null == 0");
    CHECK_JS_FALSE(in, "null == false");
    CHECK_JS_FALSE(in, "undefined == 0");
    CHECK_JS_TRUE(in, "'' == 0");
    CHECK_JS_TRUE(in, "'0' == false");
    CHECK_JS_TRUE(in, "[] == false");
    CHECK_JS_TRUE(in, "[0] == false");
    CHECK_JS_TRUE(in, "[1] == 1");
    CHECK_JS_TRUE(in, "[1,2] == '1,2'");
    CHECK_JS_TRUE(in, "({}) == '[object Object]'");
    CHECK_JS_FALSE(in, "NaN == NaN");
    CHECK_JS_FALSE(in, "NaN === NaN");
    CHECK_JS_TRUE(in, "NaN != NaN");
    CHECK_JS_TRUE(in, "0 === -0");
    CHECK_JS_TRUE(in, "0 == -0");
    CHECK_JS_FALSE(in, "Symbol() == Symbol()");
    CHECK_JS_TRUE(in, "(function () { var s = Symbol(); return s == s; })()");
    CHECK_JS_TRUE(in, "new Number(5) == 5");
    CHECK_JS_FALSE(in, "new Number(5) === 5");
    CHECK_JS_FALSE(in, "new Number(5) == new Number(5)");
    CHECK_JS_TRUE(in, "(function () { var o = {}; return o == o && o === o; })()");
    CHECK_JS_FALSE(in, "({}) == ({})");
    CHECK_JS_TRUE(in, "'a' < 'b'");
    CHECK_JS_TRUE(in, "'10' < '9'");
    CHECK_JS_FALSE(in, "'10' < 9");
    CHECK_JS_TRUE(in, "null < 1");
    CHECK_JS_FALSE(in, "undefined < 1");
    CHECK_JS_FALSE(in, "undefined >= 1");
    CHECK_JS_FALSE(in, "({}) < ({})");
    CHECK_JS_FALSE(in, "[2] < [10]");
    CHECK_JS_TRUE(in, "[2] > [10]");
    CHECK_JS_TRUE(in, "2 <= 2");
    CHECK_JS_TRUE(in, "2 >= 2");
    CHECK_JS_FALSE(in, "NaN <= NaN");
    CHECK_JS_FALSE(in, "NaN >= 0");
    CHECK_JS_TRUE(in, "'B' < 'a'");
    CHECK_JS_TRUE(in, "'abc' < 'abd'");
    CHECK_JS_TRUE(in, "'ab' < 'abc'");
    // Coercion order: the left operand converts first, for > as well.
    CHECK_JS_STRING(in, "(function () { var log = ''; var a = { valueOf: function () { log += 'a'; return 1; } }; var b = { valueOf: function () { log += 'b'; return 2; } }; a < b; a > b; return log; })()", "abab");
}

void test_bitwise_and_shifts()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "5 & 3", 1);
    CHECK_JS_NUMBER(in, "5 | 3", 7);
    CHECK_JS_NUMBER(in, "5 ^ 3", 6);
    CHECK_JS_NUMBER(in, "1 << 31", -2147483648.0);
    CHECK_JS_NUMBER(in, "1 << 32", 1);
    CHECK_JS_NUMBER(in, "-8 >> 1", -4);
    CHECK_JS_NUMBER(in, "-8 >>> 1", 2147483644);
    CHECK_JS_NUMBER(in, "-1 >>> 0", 4294967295.0);
    CHECK_JS_NUMBER(in, "2147483648 | 0", -2147483648.0);
    CHECK_JS_NUMBER(in, "4294967296.5 | 0", 0);
    CHECK_JS_NUMBER(in, "1e21 | 0", -559939584);
    CHECK_JS_NUMBER(in, "NaN | 0", 0);
    CHECK_JS_NUMBER(in, "'12' | 0", 12);
    CHECK_JS_NUMBER(in, "3.9 << 0", 3);
    CHECK_JS_NUMBER(in, "-3.9 >> 0", -3);
    CHECK_JS_NUMBER(in, "1 << -1", -2147483648.0);
}

void test_typeof_and_delete()
{
    js::Interpreter& in = fresh();
    CHECK_JS_STRING(in, "typeof undefined", "undefined");
    CHECK_JS_STRING(in, "typeof null", "object");
    CHECK_JS_STRING(in, "typeof true", "boolean");
    CHECK_JS_STRING(in, "typeof 1", "number");
    CHECK_JS_STRING(in, "typeof 'x'", "string");
    CHECK_JS_STRING(in, "typeof Symbol()", "symbol");
    CHECK_JS_STRING(in, "typeof {}", "object");
    CHECK_JS_STRING(in, "typeof []", "object");
    CHECK_JS_STRING(in, "typeof function () {}", "function");
    CHECK_JS_STRING(in, "typeof (() => 1)", "function");
    CHECK_JS_STRING(in, "typeof Object", "function");
    CHECK_JS_STRING(in, "typeof notDeclaredAnywhere", "undefined");
    CHECK_JS_STRING(in, "typeof typeof 1", "string");
    CHECK_JS_THROWS(in, "notDeclaredAnywhere", "ReferenceError");
    CHECK_JS_TRUE(in, "(function () { var o = { a: 1 }; return delete o.a && !('a' in o); })()");
    CHECK_JS_TRUE(in, "(function () { var o = { a: 1 }; return delete o.b; })()");
    CHECK_JS_TRUE(in, "delete 1");
    CHECK_JS_TRUE(in, "delete notDeclaredAnywhere");
    CHECK_JS_FALSE(in, "(function () { var x = 1; return delete x; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { a: 1 }; var k = 'a'; return delete o[k] && o.a === undefined; })()");
    CHECK_JS_FALSE(in, "delete Object.prototype");
    CHECK_JS_THROWS(in, "'use strict'; delete Object.prototype", "TypeError");
    CHECK_JS_TRUE(in, "(function () { var a = [1, 2, 3]; delete a[1]; return a.length === 3 && !(1 in a); })()");
    CHECK_JS_TRUE(in, "globalVar1 = 1; delete globalVar1");
    CHECK_JS_STRING(in, "typeof globalVar1", "undefined");
    CHECK_JS_TRUE(in, "var globalVar2 = 1; delete globalVar2 === false");
}

void test_closures_and_hoisting()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "(function () { function counter() { var n = 0; return function () { return ++n; }; } var c = counter(); c(); c(); return c(); })()", 3);
    CHECK_JS_NUMBER(in, "(function () { var c1 = (function () { var n = 0; return function () { return ++n; }; })(); var c2 = (function () { var n = 10; return function () { return ++n; }; })(); c1(); return c1() + c2(); })()", 13);
    CHECK_JS_STRING(in, "(function () { var fs = []; for (let i = 0; i < 3; i++) fs[i] = function () { return i; }; return fs[0]() + '' + fs[1]() + fs[2](); })()", "012");
    CHECK_JS_STRING(in, "(function () { var fs = []; for (var i = 0; i < 3; i++) fs[i] = function () { return i; }; return fs[0]() + '' + fs[1]() + fs[2](); })()", "333");
    CHECK_JS_NUMBER(in, "(function () { return hoisted(); function hoisted() { return 5; } })()", 5);
    CHECK_JS_TRUE(in, "(function () { var before = typeof x; var x = 1; return before === 'undefined'; })()");
    CHECK_JS_THROWS(in, "(function () { x; let x = 1; })()", "ReferenceError");
    CHECK_JS_THROWS(in, "(function () { typeof x; let x = 1; })()", "ReferenceError");
    CHECK_JS_THROWS(in, "(function () { const c = 1; c = 2; })()", "TypeError");
    CHECK_JS_THROWS(in, "const c = 1; c++", "TypeError");
    CHECK_JS_NUMBER(in, "(function () { let x = 1; { let x = 2; } return x; })()", 1);
    CHECK_JS_NUMBER(in, "(function () { let x = 1; { x = 2; } return x; })()", 2);
    CHECK_JS_NUMBER(in, "(function () { var x = 1; { var x = 2; } return x; })()", 2);
    CHECK_JS_THROWS(in, "(function () { { x = 1; let x; } })()", "ReferenceError");
    CHECK_JS_NUMBER(in, "(function () { function f() { return 1; } function f() { return 2; } return f(); })()", 2);
    CHECK_JS_NUMBER(in, "(function () { var f = 1; function f() {} return typeof f === 'number' ? 1 : 0; })()", 1);
    CHECK_JS_NUMBER(in, "(function () { let i = 0; for (let i = 5; i < 6; i++) {} return i; })()", 0);
    CHECK_JS_STRING(in, "(function () { var out = ''; for (let i = 0, j = 10; i < 2; i++, j--) out += i + ':' + j + ' '; return out; })()", "0:10 1:9 ");
    // The update expression runs in a fresh copy that saw the body's writes.
    CHECK_JS_STRING(in, "(function () { var fs = []; for (let i = 0; i < 3; i++) { fs[i] = function () { return i; }; i += 0; } return fs[0]() + '' + fs[2](); })()", "02");
    CHECK_JS_NUMBER(in, "(function () { var x = 10; function inner() { return x; } var x = 20; return inner(); })()", 20);
    CHECK_JS_NUMBER(in, "(function (a) { function a() {} return typeof a === 'function' ? 1 : 0; })(5)", 1);
    CHECK_JS_NUMBER(in, "(function (a) { var a; return a; })(5)", 5);
    CHECK_JS_NUMBER(in, "(function (a, a) { return a; })(1, 2)", 2);
}

void test_this_binding()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "(function () { var o = { v: 3, m: function () { return this.v; } }; return o.m(); })()", 3);
    CHECK_JS_TRUE(in, "(function () { return this === globalThis; })()");
    CHECK_JS_TRUE(in, "(function () { 'use strict'; return this === undefined; })()");
    CHECK_JS_TRUE(in, "this === globalThis");
    CHECK_JS_NUMBER(in, "(function () { var o = { v: 4, m: function () { var f = () => this.v; return f(); } }; return o.m(); })()", 4);
    CHECK_JS_NUMBER(in, "(function () { var o = { v: 5, m: function () { function inner() { return this; } return inner() === globalThis ? 5 : 0; } }; return o.m(); })()", 5);
    CHECK_JS_NUMBER(in, "(function () { function f() { return this.v; } return f.call({ v: 6 }); })()", 6);
    CHECK_JS_NUMBER(in, "(function () { function f(a, b) { return this.v + a + b; } return f.apply({ v: 1 }, [2, 3]); })()", 6);
    CHECK_JS_NUMBER(in, "(function () { function f(a) { return this.v + a; } var g = f.bind({ v: 7 }, 1); return g(); })()", 8);
    CHECK_JS_NUMBER(in, "(function () { function F() { this.v = 9; } return new F().v; })()", 9);
    CHECK_JS_STRING(in, "(function () { function f() { return typeof this; } return f.call(5) + f.call('s'); })()", "objectobject");
    CHECK_JS_STRING(in, "(function () { 'use strict'; function f() { return typeof this; } return f.call(5) + f.call(null); })()", "numberobject");
    CHECK_JS_TRUE(in, "(function () { var o = { m() { return this; } }; return o.m() === o; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { m() { return this; } }; var m = o.m; return m() === globalThis; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { m() { return this; } }; return (o.m)() === o; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { m() { return this; } }; return (0, o.m)() === globalThis; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { a: { m() { return this; } } }; return o.a.m() === o.a; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { m() { return this; } }; return o['m']() === o; })()");
}

void test_constructors_and_prototypes()
{
    js::Interpreter& in = fresh();
    CHECK_JS_TRUE(in, "(function () { function F() {} return new F() instanceof F; })()");
    CHECK_JS_TRUE(in, "(function () { function F() {} return F.prototype.constructor === F; })()");
    CHECK_JS_TRUE(in, "(function () { function F() {} return Object.getPrototypeOf(new F()) === F.prototype; })()");
    CHECK_JS_NUMBER(in, "(function () { function F() {} F.prototype.m = function () { return 11; }; return new F().m(); })()", 11);
    CHECK_JS_TRUE(in, "(function () { function F() { return { other: true }; } return new F().other === true; })()");
    CHECK_JS_TRUE(in, "(function () { function F() { this.a = 1; return 5; } return new F().a === 1; })()");
    CHECK_JS_TRUE(in, "(function () { function F() {} var f = new F; return f instanceof F; })()");
    CHECK_JS_TRUE(in, "(function () { function A() {} function B() {} B.prototype = Object.create(A.prototype); var b = new B(); return b instanceof A && b instanceof B && !(new A() instanceof B); })()");
    CHECK_JS_THROWS(in, "new (() => 1)()", "TypeError");
    CHECK_JS_THROWS(in, "new ({ m() {} }).m()", "TypeError");
    CHECK_JS_THROWS(in, "new 5", "TypeError");
    CHECK_JS_THROWS(in, "new Math.max()", "TypeError");
    CHECK_JS_TRUE(in, "(function () { function F() {} var g = F.bind(null); return new g() instanceof F; })()");
    CHECK_JS_TRUE(in, "(function () { var o = Object.create({ get x() { return this; } }); return o.x === o; })()");
    CHECK_JS_TRUE(in, "(function () { var p = { set x(v) { this._x = v * 2; } }; var o = Object.create(p); o.x = 2; return o._x === 4 && !Object.prototype.hasOwnProperty.call(o, 'x'); })()");
    CHECK_JS_TRUE(in, "(function () { var o = {}; o.__proto__ = { inherited: 1 }; return o.inherited === 1; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { __proto__: null }; return Object.getPrototypeOf(o) === null; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { __proto__: 5 }; return Object.getPrototypeOf(o) === Object.prototype; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { ['__proto__']: 1 }; return o.__proto__ === 1 && Object.getPrototypeOf(o) === Object.prototype; })()");
}

void test_object_literals()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "({ a: 1, b: 2 }).b", 2);
    CHECK_JS_NUMBER(in, "(function () { var x = 3; return ({ x }).x; })()", 3);
    CHECK_JS_NUMBER(in, "({ get v() { return 4; } }).v", 4);
    CHECK_JS_NUMBER(in, "(function () { var o = { set v(x) { this.w = x + 1; } }; o.v = 4; return o.w; })()", 5);
    CHECK_JS_NUMBER(in, "(function () { var o = { get v() { return this._v; }, set v(x) { this._v = x * 2; } }; o.v = 3; return o.v; })()", 6);
    CHECK_JS_NUMBER(in, "(function () { var k = 'dyn'; return ({ [k + 'amic']: 7 }).dynamic; })()", 7);
    CHECK_JS_NUMBER(in, "({ 1: 'a', 2: 'b' })[2] === 'b' ? 1 : 0", 1);
    CHECK_JS_STRING(in, "({ 0.5: 'half' })['0.5']", "half");
    CHECK_JS_STRING(in, "(function () { var o = { named: function () {}, arrow: () => 1, method() {}, [ 'comp' + 'uted' ]() {} }; return o.named.name + ',' + o.arrow.name + ',' + o.method.name + ',' + o.computed.name; })()", "named,arrow,method,computed");
    CHECK_JS_STRING(in, "(function () { var o = { get g() {}, set s(v) {} }; var d = Object.getOwnPropertyDescriptor(o, 'g'); var e = Object.getOwnPropertyDescriptor(o, 's'); return d.get.name + ',' + e.set.name; })()", "get g,set s");
    CHECK_JS_STRING(in, "(function () { var s = Symbol('tag'); var o = { [s]: function () {} }; return o[s].name; })()", "[tag]");
    CHECK_JS_STRING(in, "Object.keys({ b: 1, a: 2, 1: 3, 0: 4 })[0]", "0");
    CHECK_JS_TRUE(in, "(function () { var o = { toString() { return 'custom'; } }; return o + '' === 'custom'; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { valueOf() { return 42; } }; return o + 1 === 43 && o * 2 === 84 && o + '' === '42'; })()");
    CHECK_JS_TRUE(in, "(function () { var o = { [Symbol.toPrimitive](hint) { return hint === 'number' ? 1 : hint === 'string' ? 's' : 'd'; } }; return +o === 1 && `${o}` === 's' && o + '' === 'd'; })()");
    CHECK_JS_THROWS(in, "(function () { var o = { toString() { return {}; }, valueOf() { return {}; } }; return o + ''; })()", "TypeError");
}

void test_arrays_and_holes()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "[1, 2, 3].length", 3);
    CHECK_JS_NUMBER(in, "[1, , 3].length", 3);
    CHECK_JS_NUMBER(in, "[,].length", 1);
    CHECK_JS_NUMBER(in, "[1,].length", 1);
    CHECK_JS_NUMBER(in, "[1, , ].length", 2);
    CHECK_JS_FALSE(in, "1 in [1, , 3]");
    CHECK_JS_TRUE(in, "0 in [1, , 3]");
    CHECK_JS_NUMBER(in, "(function () { var a = []; a[5] = 1; return a.length; })()", 6);
    CHECK_JS_NUMBER(in, "(function () { var a = [1, 2, 3]; a.length = 1; return a.length + (a[1] === undefined ? 10 : 0); })()", 11);
    CHECK_JS_NUMBER(in, "[[1, 2], [3]][1][0]", 3);
    CHECK_JS_STRING(in, "typeof [].length", "number");
}

void test_arguments_object()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "(function () { return arguments.length; })(1, 2, 3)", 3);
    CHECK_JS_NUMBER(in, "(function (a) { return arguments[1]; })(1, 2, 3)", 2);
    CHECK_JS_NUMBER(in, "(function (a, b, c) { return arguments.length; })(1)", 1);
    CHECK_JS_TRUE(in, "(function f() { return arguments.callee === f; })()");
    CHECK_JS_THROWS(in, "(function () { 'use strict'; return arguments.callee; })()", "TypeError");
    CHECK_JS_NUMBER(in, "(function (a) { arguments[0] = 9; return a; })(1)", 9);
    CHECK_JS_NUMBER(in, "(function (a) { a = 9; return arguments[0]; })(1)", 9);
    CHECK_JS_NUMBER(in, "(function (a) { 'use strict'; arguments[0] = 9; return a; })(1)", 1);
    CHECK_JS_NUMBER(in, "(function (a) { 'use strict'; a = 9; return arguments[0]; })(1)", 1);
    CHECK_JS_NUMBER(in, "(function (a) { delete arguments[0]; arguments[0] = 5; return a; })(1)", 1);
    CHECK(is_undefined(in, "(function (a) { arguments[0] = 9; return a; })()"));
    CHECK_JS_NUMBER(in, "(function () { var f = () => arguments.length; return f(); })(1, 2)", 2);
    CHECK_JS_STRING(in, "Object.prototype.toString.call((function () { return arguments; })())", "[object Arguments]");
    CHECK_JS_TRUE(in, "(function () { return Object.getPrototypeOf(arguments) === Object.prototype; })()");
    CHECK_JS_NUMBER(in, "(function () { var arguments = 5; return arguments; })()", 5);
    CHECK_JS_NUMBER(in, "(function () { return Object.keys(arguments).length; })(1, 2)", 2);
    CHECK_JS_FALSE(in, "(function () { return Object.getOwnPropertyDescriptor(arguments, 'length').enumerable; })(1)");
    CHECK_JS_NUMBER(in, "(function (a, b) { arguments.length = 7; return arguments.length; })(1, 2)", 7);
    // A direct eval in a default parameter sees the parameters' own
    // record (FunctionDeclarationInstantiation step 20): a var named like
    // one, or like the arguments object bound there, is a SyntaxError,
    // while any other lands beneath and the body reads it. A body eval's
    // var scope is the body's, so it may redeclare a parameter's name.
    CHECK_JS_THROWS(in, "(function (a = eval('var a = 1')) {})()", "SyntaxError");
    CHECK_JS_THROWS(in, "(function (p = eval('var arguments')) {})()", "SyntaxError");
    CHECK_JS_THROWS(in, "(function (p = eval('var arguments')) { function arguments() {} })()", "SyntaxError");
    CHECK_JS_NUMBER(in, "(function (p = eval('var q = 2')) { return q; })()", 2);
    CHECK_JS_NUMBER(in, "(function (a = 1) { eval('var a = 5'); return a; })()", 5);
    CHECK_JS_NUMBER(in, "(function () { 'use strict'; return (function (a = 1) { return eval('var a = 5; a') + a; })(); })()", 6);
}

void test_control_flow()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "(function () { var s = 0; for (var i = 0; i < 10; i++) { if (i % 2) continue; if (i > 6) break; s += i; } return s; })()", 12);
    CHECK_JS_NUMBER(in, "(function () { var i = 0; while (true) { if (++i === 5) break; } return i; })()", 5);
    CHECK_JS_NUMBER(in, "(function () { var i = 0; do { i++; } while (i < 3); return i; })()", 3);
    CHECK_JS_NUMBER(in, "(function () { var i = 0; do { i++; } while (false); return i; })()", 1);
    CHECK_JS_STRING(in, "(function () { var out = ''; outer: for (var i = 0; i < 3; i++) { for (var j = 0; j < 3; j++) { if (j === 1) continue outer; if (i === 2) break outer; out += i + '' + j; } } return out; })()", "0010");
    CHECK_JS_NUMBER(in, "(function () { block: { if (true) break block; return 1; } return 2; })()", 2);
    CHECK_JS_STRING(in, "(function (x) { switch (x) { case 1: return 'one'; case 2: case 3: return 'two-three'; default: return 'other'; } })(3)", "two-three");
    CHECK_JS_STRING(in, "(function (x) { var out = ''; switch (x) { case 1: out += 'a'; case 2: out += 'b'; break; case 3: out += 'c'; } return out; })(1)", "ab");
    CHECK_JS_STRING(in, "(function (x) { var out = ''; switch (x) { case 1: out += 'a'; default: out += 'd'; case 2: out += 'b'; } return out; })(5)", "db");
    CHECK_JS_STRING(in, "(function (x) { var out = ''; switch (x) { case 1: out += 'a'; default: out += 'd'; case 2: out += 'b'; } return out; })(2)", "b");
    CHECK_JS_STRING(in, "(function () { switch (1) { case '1': return 'loose'; case 1: return 'strict'; } })()", "strict");
    CHECK_JS_NUMBER(in, "(function () { var i = 0; switch (i) { case i++: case i++: return i; } })()", 1);
    CHECK_JS_THROWS(in, "(function () { switch (1) { case (function () { throw new RangeError('boom'); })(): } })()", "RangeError");
    CHECK_JS_NUMBER(in, "(function () { for (var i = 0; i < 5; i++) { switch (i) { case 2: continue; } if (i === 3) return i; } })()", 3);
    CHECK_JS_NUMBER(in, "(function () { var n = 0; for (;;) { if (n++ > 3) break; } return n; })()", 5);
    CHECK_JS_NUMBER(in, "(function () { var x = 0; if (x) return 1; else if (x === 0) return 2; else return 3; })()", 2);
    CHECK_JS_STRING(in, "(function () { var out = ''; a: b: for (var i = 0; i < 2; i++) { out += i; continue a; } return out; })()", "01");
}

void test_try_catch_finally()
{
    js::Interpreter& in = fresh();
    CHECK_JS_STRING(in, "(function () { try { throw new Error('x'); } catch (e) { return e.message; } })()", "x");
    CHECK_JS_STRING(in, "(function () { var log = ''; try { log += 't'; return log; } finally { log += 'f'; } })()", "t");
    CHECK_JS_STRING(in, "(function () { var log = ''; function f() { try { log += 't'; return 'r'; } finally { log += 'f'; } } f(); return log; })()", "tf");
    CHECK_JS_STRING(in, "(function () { try { try { throw 1; } finally { return 'finally wins'; } } catch (e) { return 'caught'; } })()", "finally wins");
    CHECK_JS_THROWS(in, "(function () { try { throw 1; } catch (e) { throw 2; } finally { } })()", "2");
    CHECK_JS_THROWS(in, "(function () { try { throw 1; } finally { throw 2; } })()", "2");
    CHECK_JS_NUMBER(in, "(function () { var e = 1; try { throw 2; } catch (e) { e = 3; } return e; })()", 1);
    CHECK_JS_NUMBER(in, "(function () { try { throw 2; } catch { return 5; } })()", 5);
    CHECK_JS_NUMBER(in, "(function () { for (var i = 0; i < 3; i++) { try { continue; } finally { if (i === 1) return i; } } })()", 1);
    CHECK_JS_NUMBER(in, "(function () { for (var i = 0; i < 3; i++) { try { break; } finally { i = 10; } } return i; })()", 10);
    CHECK_JS_STRING(in, "(function () { try { null.x; } catch (e) { return e instanceof TypeError ? 'TypeError' : 'other'; } })()", "TypeError");
    CHECK_JS_STRING(in, "(function () { try { undefinedName; } catch (e) { return e.name + ':' + e.message; } })()", "ReferenceError:undefinedName is not defined");
    CHECK_JS_STRING(in, "(function () { try { null.prop; } catch (e) { return e.message; } })()", "Cannot read properties of null (reading 'prop')");
    CHECK_JS_STRING(in, "(function () { try { var o = {}; o.f(); } catch (e) { return e.message; } })()", "o.f is not a function");
    CHECK_JS_STRING(in, "(function () { try { (void 0)(); } catch (e) { return e.constructor.name; } })()", "TypeError");
    CHECK_JS_STRING(in, "(function () { try { throw 'plain'; } catch (e) { return typeof e + e; } })()", "stringplain");
    CHECK_JS_TRUE(in, "(function () { var caught; try { throw undefined; } catch (e) { caught = e === undefined; } return caught; })()");
    CHECK_JS_STRING(in, "(function () { try { return 'a'; } finally { } })()", "a");
    CHECK_JS_STRING(in, "(function () { var log = ''; try { try { throw 'inner'; } finally { log += 'f1'; } } catch (e) { log += e; } return log; })()", "f1inner");
}

void test_for_in()
{
    js::Interpreter& in = fresh();
    CHECK_JS_STRING(in, "(function () { var out = ''; for (var k in { b: 1, a: 2, 1: 3, 0: 4 }) out += k; return out; })()", "01ba");
    CHECK_JS_STRING(in, "(function () { var out = ''; var p = { inherited: 1 }; var o = Object.create(p); o.own = 2; for (var k in o) out += k + ','; return out; })()", "own,inherited,");
    CHECK_JS_STRING(in, "(function () { var out = ''; var p = { x: 1 }; var o = Object.create(p); Object.defineProperty(o, 'x', { value: 2, enumerable: false }); for (var k in o) out += k; return out; })()", "");
    CHECK_JS_STRING(in, "(function () { var out = ''; var o = { a: 1, b: 2, c: 3 }; for (var k in o) { out += k; delete o.c; } return out; })()", "ab");
    CHECK_JS_STRING(in, "(function () { var out = ''; var o = { a: 1 }; for (var k in o) { out += k; o.z = 1; } return out; })()", "a");
    CHECK_JS_STRING(in, "(function () { var out = ''; for (var k in null) out += k; for (var k in undefined) out += k; return out + 'ok'; })()", "ok");
    CHECK_JS_STRING(in, "(function () { var out = ''; for (var k in 'ab') out += k; return out; })()", "01");
    CHECK_JS_STRING(in, "(function () { var out = ''; for (var k in [7, 8]) out += k + typeof k; return out; })()", "0string1string");
    CHECK_JS_STRING(in, "(function () { var out = ''; for (let k in { a: 1, b: 2 }) out += k; return out; })()", "ab");
    CHECK_JS_STRING(in, "(function () { var fs = []; for (let k in { a: 1, b: 2 }) fs[fs.length] = () => k; return fs[0]() + fs[1](); })()", "ab");
    CHECK_JS_STRING(in, "(function () { var o = {}; for (o.k in { z: 1 }) {} return o.k; })()", "z");
    CHECK_JS_STRING(in, "(function () { var out = ''; for (var k = 'init' in { a: 1 }) out += k; return out; })()", "a");
    CHECK_JS_THROWS(in, "(function () { for (let x in x) {} })()", "ReferenceError");
    CHECK_JS_STRING(in, "(function () { var out = ''; var o = { a: 1 }; var s = Symbol(); o[s] = 2; for (var k in o) out += typeof k; return out; })()", "string");
}

void test_with_and_eval()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "(function () { var o = { x: 1 }; with (o) { x = 2; } return o.x; })()", 2);
    CHECK_JS_NUMBER(in, "(function () { var o = { x: 1 }; var y = 0; with (o) { y = 5; } return y + (o.y === undefined ? 0 : 100); })()", 5);
    CHECK_JS_NUMBER(in, "(function () { var o = { x: 1, m: function () { return this.x; } }; with (o) { return m(); } })()", 1);
    CHECK_JS_NUMBER(in, "(function () { var x = 10; with ({}) { return x; } })()", 10);
    CHECK_JS_NUMBER(in, "(function () { var a = 1; return eval('a + 1'); })()", 2);
    CHECK_JS_NUMBER(in, "(function () { eval('var leaked = 3'); return leaked; })()", 3);
    CHECK_JS_STRING(in, "(function () { 'use strict'; eval('var kept = 3'); return typeof kept; })()", "undefined");
    CHECK_JS_STRING(in, "(function () { eval('\"use strict\"; var kept2 = 3'); return typeof kept2; })()", "undefined");
    CHECK_JS_NUMBER(in, "(function () { var a = 1; var f = eval; return f('typeof a') === 'undefined' ? 1 : 0; })()", 1);
    CHECK_JS_NUMBER(in, "(0, eval)('var indirectGlobal = 4'); indirectGlobal", 4);
    CHECK_JS_NUMBER(in, "eval('1; 2; 3')", 3);
    CHECK(is_undefined(in, "eval('1; if (true) {}')"));
    CHECK_JS_NUMBER(in, "eval('1; ;')", 1);
    CHECK_JS_NUMBER(in, "eval('1; { 2; }')", 2);
    CHECK_JS_NUMBER(in, "eval('var v = 1; v')", 1);
    CHECK_JS_TRUE(in, "eval(5) === 5");
    CHECK_JS_TRUE(in, "eval() === undefined");
    CHECK_JS_THROWS(in, "eval('1 +')", "SyntaxError");
    CHECK_JS_THROWS(in, "(function () { let x = 1; eval('var x = 2'); })()", "SyntaxError");
    CHECK_JS_NUMBER(in, "(function () { let x = 1; eval('x = 2'); return x; })()", 2);
    CHECK_JS_NUMBER(in, "(function () { return eval('(function () { return 7; })')(); })()", 7);
    CHECK_JS_TRUE(in, "(function () { var t = eval('this'); return t === globalThis; })()");
    CHECK_JS_TRUE(in, "(function () { return eval('this') === this; }).call({})");
    CHECK_JS_NUMBER(in, "(function (a) { eval('a = 2'); return a; })(1)", 2);
    CHECK_JS_NUMBER(in, "(function () { var f = new Function('a', 'b', 'return a + b'); return f(2, 3); })()", 5);
    CHECK_JS_STRING(in, "new Function('return 1').name", "anonymous");
    CHECK_JS_TRUE(in, "new Function('return this')() === globalThis");
    CHECK_JS_THROWS(in, "new Function('return }')", "SyntaxError");
    CHECK_JS_NUMBER(in, "Function('a', 'return a * 2')(4)", 8);
    CHECK_JS_NUMBER(in, "(function () { var deleted = eval('var ev = 1; delete ev'); return deleted ? 1 : 0; })()", 1);
}

void test_templates_and_optional_chaining()
{
    js::Interpreter& in = fresh();
    CHECK_JS_STRING(in, "`a${1 + 1}b${'c'}`", "a2bc");
    CHECK_JS_STRING(in, "`${[1, 2]}`", "1,2");
    CHECK_JS_STRING(in, "`${{ toString() { return 'T'; } }}`", "T");
    CHECK_JS_STRING(in, "`line1\nline2`", "line1\nline2");
    CHECK_JS_THROWS(in, "`${Symbol()}`", "TypeError");
    CHECK(is_undefined(in, "(function () { var a = null; return a?.b; })()"));
    CHECK(is_undefined(in, "(function () { var a = null; return a?.b.c.d; })()"));
    CHECK(is_undefined(in, "(function () { var a = undefined; return a?.(); })()"));
    CHECK(is_undefined(in, "(function () { var a = null; return a?.[0]; })()"));
    CHECK(is_undefined(in, "(function () { var o = {}; return o.m?.(); })()"));
    CHECK_JS_NUMBER(in, "(function () { var o = { m() { return 3; } }; return o.m?.(); })()", 3);
    CHECK_JS_NUMBER(in, "(function () { var o = { a: { b: 4 } }; return o?.a?.b; })()", 4);
    CHECK_JS_THROWS(in, "(function () { var a = null; return (a?.b).c; })()", "TypeError");
    CHECK_JS_NUMBER(in, "(function () { var o = { v: 5, m() { return this.v; } }; return o?.m(); })()", 5);
    CHECK_JS_NUMBER(in, "(function () { var o = { v: 6, m() { return this.v; } }; return o.m?.(); })()", 6);
    CHECK_JS_TRUE(in, "(function () { var o = { a: 1 }; return delete o?.a && !('a' in o); })()");
    CHECK_JS_TRUE(in, "(function () { var a = null; return delete a?.b; })()");
    CHECK_JS_NUMBER(in, "(function () { var a = null; var b = 0; return a ?? b; })()", 0);
    CHECK_JS_NUMBER(in, "(function () { var a = 0; return a ?? 5; })()", 0);
    CHECK_JS_NUMBER(in, "(function () { var a = 0; return a || 5; })()", 5);
    CHECK_JS_NUMBER(in, "(function () { var a = null; a ?" "?= 3; a ?" "?= 4; return a; })()", 3);
    CHECK_JS_NUMBER(in, "(function () { var a = 1; a &&= 2; return a; })()", 2);
    CHECK_JS_NUMBER(in, "(function () { var a = 0; a &&= 2; return a; })()", 0);
    CHECK_JS_NUMBER(in, "(function () { var a = 0; a ||= 9; return a; })()", 9);
    CHECK_JS_NUMBER(in, "(function () { var calls = 0; var a = 1; a ||= (calls++, 2); return calls; })()", 0);
    CHECK_JS_STRING(in, "(function () { var f; f ?" "?= function () {}; return f.name; })()", "f");
    CHECK_JS_NUMBER(in, "(1, 2, 3)", 3);
    CHECK(is_undefined(in, "void 1"));
    CHECK_JS_NUMBER(in, "(function () { var o = { a: 1 }; return o?.['a']; })()", 1);
}

void test_assignment_semantics()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "(function () { var n = 0; var o = {}; function key() { n++; return 'k'; } o[key()] = 1; o[key()] += 1; return n + o.k * 10; })()", 22);
    CHECK_JS_NUMBER(in, "(function () { var x = 1; x = x + 1; return x; })()", 2);
    CHECK_JS_STRING(in, "(function () { var x = '5'; ++x; return typeof x + x; })()", "number6");
    CHECK_JS_NUMBER(in, "(function () { var x = 5; var y = x++; return y * 10 + x; })()", 56);
    CHECK_JS_NUMBER(in, "(function () { var x = 5; var y = --x; return y * 10 + x; })()", 44);
    CHECK_JS_NUMBER(in, "(function () { var o = { p: 1 }; o.p++; ++o.p; o.p += 2; return o.p; })()", 5);
    CHECK_JS_NUMBER(in, "(function () { var a = [1]; a[0] **= 3; a[0] -= 1; return a[0]; })()", 0);
    CHECK_JS_NUMBER(in, "(function () { var a, b, c; a = b = c = 7; return a + b + c; })()", 21);
    CHECK_JS_NUMBER(in, "(function () { var x = 1; x <<= 3; x |= 1; x ^= 3; x >>= 1; x >>>= 0; x &= 7; x %= 4; x /= 1; x *= 3; return x; })()", 3);
    CHECK_JS_THROWS(in, "(function () { 'use strict'; undeclaredStrict = 1; })()", "ReferenceError");
    CHECK_JS_NUMBER(in, "(function () { undeclaredSloppy = 4; return globalThis.undeclaredSloppy; })()", 4);
    CHECK_JS_TRUE(in, "(function () { undefined = 1; return undefined === void 0; })()");
    CHECK_JS_THROWS(in, "(function () { 'use strict'; undefined = 1; })()", "TypeError");
    CHECK_JS_TRUE(in, "(function () { NaN = 1; return isNaN(NaN); })()");
    CHECK_JS_STRING(in, "(function () { var log = ''; var o = { get x() { log += 'g'; return 1; }, set x(v) { log += 's' + v; } }; o.x += 1; return log; })()", "gs2");
    CHECK_JS_STRING(in, "(function () { var f = function () {}; var g = () => {}; var h = function named() {}; return f.name + ',' + g.name + ',' + h.name; })()", "f,g,named");
    CHECK_JS_STRING(in, "(function () { var o = {}; o.f = function () {}; return o.f.name; })()", "");
    CHECK_JS_STRING(in, "(function () { let a = () => {}; const b = function () {}; return a.name + b.name; })()", "ab");
    // PutValue comes after the right-hand side: the TypeError for a
    // nullish base is thrown only once the value exists.
    CHECK_JS_NUMBER(in, "(function () { var order = ''; try { null.x = (order += 'r', 1); } catch (e) { order += 'c'; } return order === 'rc' ? 1 : 0; })()", 1);
    CHECK_JS_NUMBER(in, "(function () { var f = function fact(n) { return n <= 1 ? 1 : n * fact(n - 1); }; return f(5); })()", 120);
    CHECK_JS_STRING(in, "(function () { var f = function named() { named = 1; return typeof named; }; return f(); })()", "function");
    CHECK_JS_THROWS(in, "(function () { 'use strict'; var f = function named() { named = 1; }; f(); })()", "TypeError");
    CHECK_JS_STRING(in, "(function () { var s = 'abc'; s.x = 1; return typeof s.x; })()", "undefined");
    CHECK_JS_THROWS(in, "(function () { 'use strict'; var s = 'abc'; s.x = 1; })()", "TypeError");
    CHECK_JS_THROWS(in, "(function () { 'use strict'; var o = Object.freeze({ a: 1 }); o.a = 2; })()", "TypeError");
    CHECK_JS_NUMBER(in, "(function () { var o = Object.freeze({ a: 1 }); o.a = 2; return o.a; })()", 1);
}

void test_global_scope()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "var gv = 1; gv", 1);
    CHECK_JS_TRUE(in, "Object.getOwnPropertyDescriptor(globalThis, 'gv').configurable === false");
    CHECK_JS_NUMBER(in, "let gl = 2; gl", 2);
    CHECK_JS_STRING(in, "typeof globalThis.gl", "undefined");
    CHECK_JS_NUMBER(in, "gl", 2);
    CHECK_JS_THROWS(in, "let gl = 3;", "SyntaxError");
    CHECK_JS_THROWS(in, "var gl = 3;", "SyntaxError");
    CHECK_JS_THROWS(in, "let gv = 3;", "SyntaxError");
    CHECK_JS_THROWS(in, "let undefined = 1;", "SyntaxError");
    CHECK_JS_NUMBER(in, "function gf() { return 4; } gf()", 4);
    CHECK_JS_TRUE(in, "Object.getOwnPropertyDescriptor(globalThis, 'gf').enumerable === true");
    CHECK_JS_NUMBER(in, "globalThis.shadowed = 1; let shadowed = 2; shadowed", 2);
    CHECK_JS_NUMBER(in, "globalThis.shadowed", 1);
    CHECK_JS_NUMBER(in, "eval('var evalVar = 5'); evalVar", 5);
    CHECK_JS_TRUE(in, "delete globalThis.evalVar");
    CHECK(is_undefined(in, "1; if (true) {}"));
    CHECK_JS_NUMBER(in, "2; ;", 2);
    CHECK_JS_NUMBER(in, "3; var unused;", 3);
    CHECK_JS_NUMBER(in, "4; function unusedFn() {}", 4);
    CHECK(is_undefined(in, "var x1;"));
    CHECK_JS_NUMBER(in, "5; { 6; }", 6);
    CHECK_JS_NUMBER(in, "7; try { 8; } finally { 9; }", 8);
    CHECK_JS_NUMBER(in, "10; do { 11; } while (false)", 11);
    CHECK_JS_NUMBER(in, "12; for (var i = 0; i < 2; i++) { i; }", 1);
    CHECK(is_undefined(in, "13; while (false) {}"));
    CHECK_JS_NUMBER(in, "{ let blockLet = 1; } typeof blockLet === 'undefined' ? 14 : 0", 14);
    CHECK_JS_NUMBER(in, "{ function blockFn() { return 15; } } blockFn()", 15);
    CHECK_JS_NUMBER(in, "if (true) function ifFn() { return 16; } ifFn()", 16);
}

void test_limits_and_termination()
{
    js::Interpreter& in = fresh();
    CHECK_JS_THROWS(in, "(function f() { return f(); })()", "RangeError");
    CHECK_JS_NUMBER(in, "(function f(n) { return n === 0 ? 0 : 1 + f(n - 1); })(300)", 300);
    // The depth a page gets. On the thread every script runs on
    // (platform::ScriptThread) with the budget a realm takes from its stack,
    // a recursion goes at least as deep as V8 lets a page on the megabyte
    // of frames it gives one — 12,517 calls of an empty function, measured
    // on Node 26 on 2026-09-24 — and no deeper than the engine's ceiling;
    // the runaway is a RangeError the script catches, and the interpreter
    // is whole afterwards. A script's call to a script function is no C++
    // call (the run loop pushes the callee's frame and goes on), so with the
    // budget of an 8 MB stack a plain recursion still reaches the engine's
    // ceiling; a recursion through a native — a callback that forEach
    // calls — is a C++ call a level, and there the budget ends it far
    // short: the budget guards the thread's stack, not the script's depth.
    {
        int deep_reach = 0;
        int small_reach = 0;
        int small_native_reach = 0;
        bool after_ok = false;
        platform::ScriptThread thread([&] {
            js::Interpreter deep;
            deep.set_stack_budget(platform::js_stack_budget_for(platform::current_thread_stack_bytes()));
            char const* const runaway = "var n = 0; function f() { ++n; f(); } try { f(); } catch (e) { e instanceof RangeError ? n : -1 }";
            char const* const through_native = "var n = 0; function f() { ++n; [0].forEach(f); } try { f(); } catch (e) { e instanceof RangeError ? n : -1 }";
            test::JsRun const run = test::run_js(deep, runaway);
            deep_reach = run.ok && run.value.is_number() ? static_cast<int>(run.value.as_number()) : -1;
            test::JsRun const after = test::run_js(deep, "(function () { return 1 + 1; })()");
            after_ok = after.ok && after.value.is_number() && after.value.as_number() == 2;
            js::Interpreter small;
            small.set_stack_budget(platform::js_stack_budget_for(8u * 1024u * 1024u));
            test::JsRun const short_run = test::run_js(small, runaway);
            small_reach = short_run.ok && short_run.value.is_number() ? static_cast<int>(short_run.value.as_number()) : -1;
            test::JsRun const native_run = test::run_js(small, through_native);
            small_native_reach = native_run.ok && native_run.value.is_number() ? static_cast<int>(native_run.value.as_number()) : -1;
        });
        thread.join();
        CHECK(deep_reach >= 12517);
        CHECK(deep_reach <= 20000);
        CHECK(after_ok);
        CHECK(small_reach >= 12517);
        CHECK(small_reach <= 20000);
        CHECK(small_native_reach > 100);
        CHECK(small_native_reach < 12517);
        std::printf("  recursion: %d deep, %d on an 8 MB budget, %d through a native there\n", deep_reach, small_reach, small_native_reach);
    }
    // A runaway loop is stopped by the interrupt; the finally inside it
    // does not get to run, and the stop is reported as a RangeError.
    {
        js::Interpreter& stopped = fresh();
        int polls = 0;
        stopped.set_interrupt([&polls] { return ++polls >= 3; }, 1000);
        test::JsRun const run = test::run_js(stopped, "var ran = false; try { while (true) {} } finally { ran = true; } 'after'");
        CHECK(!run.ok);
        CHECK(stopped.terminated());
        CHECK(run.thrown.starts_with("RangeError"));
        test::JsRun const check = test::run_js(stopped, "ran");
        CHECK(check.ok && check.value.is_boolean() && !check.value.as_boolean());
    }
    {
        js::Interpreter& deep = fresh();
        deep.set_interrupt([] { return true; }, 100);
        test::JsRun const run = test::run_js(deep, "function f(n) { try { return n ? f(n - 1) : g(); } catch (e) { return 'caught'; } } function g() { while (true) {} } f(20)");
        CHECK(!run.ok);
        CHECK(deep.terminated());
    }
    // Promise jobs run for as long as there are any where the host can stop
    // them, and those that never end are stopped as a loop is.
    {
        js::Interpreter& busy = fresh();
        bool stop = false;
        int errors = 0;
        busy.set_interrupt([&stop] { return stop; });
        busy.on_console = [&errors](std::string_view level, std::string_view) { errors += level == "error"; };
        busy.heap().set_stress(false); // (not a collection for each of a million)
        CHECK(test::run_js(busy, "var turns = 0; (async () => { while (turns < 1100000) { await null; ++turns; } })()").ok);
        busy.run_jobs({});
        test::JsRun const turns = test::run_js(busy, "turns");
        CHECK(turns.ok && turns.value.is_number() && turns.value.as_number() == 1100000);
        CHECK_EQ(errors, 0);
        CHECK(test::run_js(busy, "(async () => { while (true) await null; })()").ok);
        stop = true;
        busy.run_jobs({});
        CHECK_EQ(errors, 1);
    }
    // A heap with a ceiling. A script that KEEPS what it allocates is ended
    // at the ceiling — uncatchably, as a runaway loop is, its finally never
    // run — with the heap a few times the ceiling at most, and no script
    // runs in that heap afterwards.
    {
        js::Interpreter& held = fresh();
        held.heap().set_limit(4u * 1024u * 1024u);
        test::JsRun const run = test::run_js(held,
            "var kept = []; var ended = false; try { while (true) kept.push(new Array(100).fill(7)); } finally { ended = true; }");
        CHECK(!run.ok);
        CHECK(held.terminated());
        CHECK(held.out_of_memory());
        CHECK(run.thrown.starts_with("RangeError"));
        CHECK(held.heap().bytes_allocated() > 4u * 1024u * 1024u);
        CHECK(held.heap().bytes_allocated() < 16u * 1024u * 1024u);
        // Whatever runs next ends at its first step — a call is one, which
        // is every callback a page has: a timer's, a listener's.
        held.clear_termination();
        test::JsRun const after = test::run_js(held, "(function () { return 1 + 1; })()");
        CHECK(!after.ok);
        CHECK(held.terminated());
    }
    // One that lets go of what it allocates — nine times the ceiling in
    // all, a little at a time — runs to its end under the same ceiling:
    // garbage is not the page's fault.
    {
        js::Interpreter& let_go = fresh();
        let_go.heap().set_limit(4u * 1024u * 1024u);
        test::JsRun const run = test::run_js(let_go,
            "var n = 0; for (var i = 0; i < 20000; ++i) { var a = new Array(100).fill(7); n += a.length; } n");
        CHECK(run.ok && run.value.is_number() && run.value.as_number() == 2000000);
        CHECK(!let_go.out_of_memory());
    }
    // Growth that allocates nothing — numbers pushed onto one array — is
    // seen too, by the look the interpreter takes as it steps.
    {
        js::Interpreter& numbers = fresh();
        numbers.heap().set_limit(4u * 1024u * 1024u);
        test::JsRun const run = test::run_js(numbers, "var a = []; while (true) a.push(1);");
        CHECK(!run.ok);
        CHECK(numbers.out_of_memory());
        CHECK(numbers.heap().bytes_allocated() < 64u * 1024u * 1024u);
    }
    // What is held outside the cells counts too, for as long as it is held:
    // copies of it again, and moved ones once.
    {
        js::Interpreter& outside = fresh();
        js::Heap& heap = outside.heap();
        heap.set_limit(4u * 1024u * 1024u);
        std::size_t const before = heap.bytes_counted();
        {
            js::HeldOutside one = heap.hold_outside(1000);
            js::HeldOutside const copy = one;
            js::HeldOutside const moved = std::move(one);
            CHECK_EQ(heap.bytes_counted(), before + 2000);
            one = moved;
            CHECK_EQ(heap.bytes_counted(), before + 3000);
        }
        CHECK_EQ(heap.bytes_counted(), before);
        {
            js::HeldOutside const much = heap.hold_outside(8u * 1024u * 1024u);
        }
        CHECK(test::run_js(outside, "var a = []; for (var i = 0; i < 1000; ++i) a.push({}); a.length").ok);
        js::HeldOutside const much = heap.hold_outside(8u * 1024u * 1024u);
        CHECK(!test::run_js(outside, "var b = []; while (true) b = [b.length];").ok);
        CHECK(outside.out_of_memory());
    }
    // And with no ceiling a script keeps what it likes.
    {
        js::Interpreter& unbounded = fresh();
        test::JsRun const run = test::run_js(unbounded,
            "var kept = []; for (var i = 0; i < 5000; ++i) kept.push(new Array(100).fill(7)); kept.length");
        CHECK(run.ok && run.value.is_number() && run.value.as_number() == 5000);
        CHECK(!unbounded.out_of_memory());
    }
    // The longest string. What would pass it is a RangeError a script can
    // catch, thrown before the memory is asked for — by +, a template
    // literal, concat, join, repeat and padStart alike. (A thousand code
    // units here; 2^30 - 1 unless a heap is told otherwise.)
    {
        js::Interpreter& capped = fresh();
        CHECK_EQ(capped.heap().max_string_length(), std::size_t { 0x3FFFFFFF });
        capped.heap().set_max_string_length(1000);
        CHECK_JS_NUMBER(capped, "var s = 'x'.repeat(1000); s.length", 1000); // the longest itself is a string
        CHECK_JS_NUMBER(capped, "(s.slice(1) + 'y').length", 1000);
        CHECK_JS_THROWS(capped, "s + 'y'", "RangeError");
        CHECK_JS_THROWS(capped, "`${s}y`", "RangeError");
        CHECK_JS_THROWS(capped, "s.concat('y')", "RangeError");
        CHECK_JS_THROWS(capped, "[s, 'y'].join('')", "RangeError");
        CHECK_JS_NUMBER(capped, "new Array(1001).join('x').length", 1000);
        CHECK_JS_THROWS(capped, "new Array(1002).join('x')", "RangeError"); // separators alone
        CHECK_JS_THROWS(capped, "'x'.repeat(1001)", "RangeError");
        CHECK_JS_THROWS(capped, "'x'.padStart(2002, 'y')", "RangeError");
        // The loop that doubles a string ends at its tenth doubling, caught.
        CHECK_JS_STRING(capped,
            "var t = 'ab'; for (var i = 0; i < 40; ++i) { try { t += t; } catch (e) { t = e.name + ':' + t.length; break; } } t",
            "RangeError:512");
    }
    // Two hundred thousand short strings: the collector keeps the heap
    // bounded and nothing in use is swept.
    {
        js::Interpreter& gc = fresh();
        gc.heap().set_stress(false);
        test::JsRun const run = test::run_js(gc, "var keep = []; for (var i = 0; i < 200000; i++) { var s = 'str' + i; if (i % 1000 === 0) keep[keep.length] = s; } keep.length + ':' + keep[3]");
        CHECK(run.ok);
        CHECK_EQ(run.value.is_string() ? run.value.as_string()->to_utf8() : std::string("?"), std::string("200:str3000"));
        CHECK(gc.heap().cell_count() < 100000);
        CHECK(gc.heap().collections() > 0);
    }
    {
        js::Interpreter& stress = fresh();
        test::JsRun const run = test::run_js(stress, "var fs = []; for (var i = 0; i < 2000; i++) { fs[i] = (function (k) { return function () { return k + i; }; })(i); } fs[1999]()");
        CHECK(run.ok);
        CHECK(run.value.is_number() && run.value.as_number() == 3999);
    }
}

void test_describe_and_errors()
{
    js::Interpreter& in = fresh();
    CHECK_EQ(test::eval_throws(in, "throw 5"), std::string("5"));
    CHECK_EQ(test::eval_throws(in, "throw 'text'"), std::string("text"));
    CHECK_EQ(test::eval_throws(in, "throw new TypeError('bad')"), std::string("TypeError: bad"));
    CHECK_EQ(test::eval_throws(in, "throw new Error()"), std::string("Error"));
    CHECK_EQ(test::eval_throws(in, "throw { get message() { throw 1; } }"), std::string("[object Object]"));
    CHECK_EQ(test::eval_throws(in, "throw null"), std::string("null"));
    CHECK_EQ(test::eval_throws(in, "var e = new RangeError('r'); e.name = 'Custom'; throw e"), std::string("Custom: r"));
    CHECK_EQ(test::eval_throws(in, "throw Symbol('s')"), std::string("Symbol(s)"));
    CHECK(test::eval_throws(in, "(").starts_with("SyntaxError"));
    CHECK_EQ(test::eval_string(in, "async function f() {}; typeof f"), std::string("function"));
    CHECK_EQ(test::eval_throws(in, "[].x.y"), std::string("TypeError: Cannot read properties of undefined (reading 'y')"));
    CHECK_EQ(test::eval_throws(in, "var u; u.p = 1"), std::string("TypeError: Cannot set properties of undefined (setting 'p')"));
    CHECK_EQ(test::eval_throws(in, "(function () { let z; z(); })()"), std::string("TypeError: z is not a function"));
    CHECK_EQ(test::eval_throws(in, "new (function () {}).x()"), std::string("TypeError: (function () {}).x is not a constructor"));
    CHECK_EQ(test::eval_throws(in, "'x' in 5"), std::string("TypeError: Cannot use 'in' operator to search for 'x' in 5"));
    CHECK_EQ(test::eval_throws(in, "1 instanceof 2"), std::string("TypeError: Right-hand side of 'instanceof' is not an object"));
    CHECK_EQ(test::eval_throws(in, "1 instanceof {}"), std::string("TypeError: Right-hand side of 'instanceof' is not callable"));
    CHECK_JS_TRUE(in, "(function () { try { throw new Error('m', { cause: 'c' }); } catch (e) { return e.cause === 'c' && e.stack.split('\\n')[0] === 'Error: m'; } })()");
}

void test_function_properties()
{
    js::Interpreter& in = fresh();
    CHECK_JS_NUMBER(in, "(function (a, b, c) {}).length", 3);
    CHECK_JS_NUMBER(in, "((a) => 1).length", 1);
    CHECK_JS_STRING(in, "(function foo() {}).name", "foo");
    CHECK_JS_STRING(in, "Object.getOwnPropertyNames(function f(a) {})[0]", "length");
    CHECK_JS_TRUE(in, "(function () { var d = Object.getOwnPropertyDescriptor(function () {}, 'length'); return !d.writable && !d.enumerable && d.configurable; })()");
    CHECK_JS_TRUE(in, "(function () { var d = Object.getOwnPropertyDescriptor(function () {}, 'prototype'); return d.writable && !d.enumerable && !d.configurable; })()");
    CHECK_JS_TRUE(in, "(() => 1).prototype === undefined");
    CHECK_JS_TRUE(in, "({ m() {} }).m.prototype === undefined");
    CHECK_JS_STRING(in, "(function add(a, b) { return a + b; }).toString()", "function add(a, b) { return a + b; }");
    CHECK_JS_STRING(in, "(x => x * 2).toString()", "x => x * 2");
    CHECK_JS_STRING(in, "({ m(a) { return a; } }).m.toString()", "m(a) { return a; }");
    CHECK_JS_STRING(in, "Object.getOwnPropertyDescriptor({ get g() { return 1; } }, 'g').get.toString()", "get g() { return 1; }");
    CHECK_JS_STRING(in, "Math.max.toString()", "function max() { [native code] }");
    CHECK_JS_STRING(in, "(function () {}).bind().toString()", "function () { [native code] }");
    CHECK_JS_STRING(in, "(function named() {}).bind().name", "bound named");
    CHECK_JS_NUMBER(in, "(function (a, b, c) {}).bind(null, 1).length", 2);
    CHECK_JS_NUMBER(in, "(function (a) {}).bind(null, 1, 2, 3).length", 0);
    CHECK_JS_NUMBER(in, "(function () { function f(a, b) { return [this, a, b]; } var g = f.bind(1, 2); var r = g(3); return r[1] * 10 + r[2]; })()", 23);
    CHECK_JS_TRUE(in, "(function () { function F(a) { this.a = a; } var G = F.bind({ ignored: true }, 5); var g = new G(); return g.a === 5 && g instanceof F && g instanceof G; })()");
    CHECK_JS_STRING(in, "(function () { function f() {} var g = f.bind().bind(); return g.name; })()", "bound bound f");
    CHECK_JS_THROWS(in, "(function () { 'use strict'; return (function () {}).caller; })()", "TypeError");
    CHECK_JS_TRUE(in, "(function () {}).arguments === null && (function () {}).caller === null");
    CHECK_JS_THROWS(in, "(function () { 'use strict'; }).arguments", "TypeError");
    CHECK_JS_THROWS(in, "(() => 1).caller", "TypeError");
    CHECK_JS_TRUE(in, "Function.prototype() === undefined");
    CHECK_JS_TRUE(in, "Object.getPrototypeOf(function () {}) === Function.prototype");
    CHECK_JS_TRUE(in, "Object.getPrototypeOf(Function.prototype) === Object.prototype");
    CHECK_JS_TRUE(in, "Function.prototype[Symbol.hasInstance].call(Object, {})");
    CHECK_JS_TRUE(in, "(function () { var o = {}; Object.defineProperty(o, Symbol.hasInstance, { value: function () { return true; } }); return 1 instanceof o; })()");
}

void test_strict_mode_shapes()
{
    js::Interpreter& in = fresh();
    CHECK_JS_TRUE(in, "(function () { 'use strict'; return (function () { return this; })() === undefined; })()");
    CHECK_JS_THROWS(in, "'use strict'; with ({}) {}", "SyntaxError");
    CHECK_JS_THROWS(in, "'use strict'; var eval = 1;", "SyntaxError");
    CHECK_JS_THROWS(in, "'use strict'; 010", "SyntaxError");
    CHECK_JS_THROWS(in, "function f(a, a) { 'use strict'; }", "SyntaxError");
    CHECK_JS_THROWS(in, "'use strict'; delete x;", "SyntaxError");
    CHECK_JS_THROWS(in, "(function () { 'use strict'; var o = {}; Object.defineProperty(o, 'ro', { value: 1 }); o.ro = 2; })()", "TypeError");
    CHECK_JS_THROWS(in, "(function () { 'use strict'; var o = { get g() { return 1; } }; o.g = 2; })()", "TypeError");
    CHECK_JS_NUMBER(in, "(function () { var o = { get g() { return 1; } }; o.g = 2; return o.g; })()", 1);
    CHECK_JS_THROWS(in, "(function () { 'use strict'; var o = Object.preventExtensions({}); o.n = 1; })()", "TypeError");
    CHECK_JS_NUMBER(in, "(function () { var o = Object.preventExtensions({}); o.n = 1; return o.n === undefined ? 1 : 0; })()", 1);
}

// The engine's account of what source cost: each program parsed once, its
// code units counted, each function body compiled at its first call and
// not again, and an eval a program of its own.
void test_the_account()
{
    js::Interpreter& in = fresh();
    in.heap().set_stress(false);
    js::Interpreter::Account const before = in.account();
    std::string const source = "function f(x) { return x + 1; } var g = function () { return f(1) + f(2); }; g() + g()";
    CHECK_EQ(test::eval_number(in, source), 10);
    js::Interpreter::Account const after = in.account();
    CHECK_EQ(after.programs_parsed - before.programs_parsed, std::size_t { 1 });
    CHECK_EQ(after.source_code_units - before.source_code_units, source.size());
    CHECK(after.parse_ms >= before.parse_ms);
    // The program's body, f and g: three, though f ran four times and g twice.
    CHECK_EQ(after.functions_compiled - before.functions_compiled, std::size_t { 3 });
    CHECK(after.compile_ms >= before.compile_ms);
    CHECK_EQ(test::eval_number(in, "g()"), 5);
    CHECK_EQ(in.account().programs_parsed - after.programs_parsed, std::size_t { 1 });
    CHECK_EQ(in.account().functions_compiled - after.functions_compiled, std::size_t { 1 }); // the new program's body alone
    CHECK_EQ(test::eval_number(in, "eval('f(4)')"), 5);
    CHECK_EQ(in.account().programs_parsed - after.programs_parsed, std::size_t { 3 });
}

// A string built by appending is a rope until it is read: the heap holds
// the pieces and a small cell an append, never a copy of the whole at
// every step, and the whole reads back as it should — compared, keyed and
// hashed by its contents, with its halves kept alive under collection.
void test_ropes()
{
    {
        js::Interpreter& in = fresh();
        in.heap().set_stress(false);
        in.heap().collect();
        std::size_t const collections = in.heap().collections();
        // Twenty thousand appends of eight code units: copied flat that is
        // 1.6 GB of strings made and dropped and hundreds of collections;
        // as ropes it is twenty thousand small cells and none.
        CHECK_EQ(test::eval_number(in, "var s = ''; for (var i = 0; i < 20000; i++) s += 'abcdefgh'; s.length"), 160000);
        CHECK_EQ(in.heap().collections() - collections, std::size_t { 0 });
        CHECK(in.heap().bytes_allocated() < 8u * 1024u * 1024u);
        CHECK_EQ(test::eval_number(in, "s.charCodeAt(159999)"), 104);
        CHECK_EQ(test::eval_string(in, "s.slice(0, 8) + s.slice(-8)"), "abcdefghabcdefgh");
        CHECK_EQ(test::eval_number(in, "s.indexOf('habc')"), 7);
        CHECK_EQ(test::eval_number(in, "JSON.stringify({ k: s }).length"), 160000 + 8);
        // Two hundred thousand single appends: a tree that deep, read whole.
        CHECK_EQ(test::eval_number(in, "var d = ''; for (var i = 0; i < 200000; i++) d += 'x'; d.length"), 200000);
        CHECK_EQ(test::eval_string(in, "d[199999] + d[0] + d.length"), "xx200000");
        // Ropes and flat strings are the same values: equal, one key.
        CHECK(test::eval_bool(in, "var a = 'abcdefghijklmnopqrstuvwxyz0123456789'; var b = a.slice(0, 20) + a.slice(20); a === b"));
        CHECK(test::eval_bool(in, "b === a && b == a && !(b !== a)"));
        CHECK_EQ(test::eval_string(in, "var o = {}; o[a.slice(0, 20) + a.slice(20)] = 'keyed'; o[a] + '|' + Object.keys(o).length"), "keyed|1");
        CHECK(test::eval_bool(in, "new Map([[a, 1]]).get(a.slice(0, 20) + a.slice(20)) === 1"));
        CHECK_EQ(test::eval_string(in, "((a.slice(0, 10) + a.slice(10, 20)) + (a.slice(20, 30) + a.slice(30))).toUpperCase()"), "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");
        CHECK(test::eval_bool(in, "var r = a + a; r.length === 72 && r.lastIndexOf('9a') === 35 && r.split('9').length === 3"));
        CHECK(test::eval_bool(in, "/xyz0123456789abc/.test(a + a) && (a + a).replace(/[0-9]+/g, '#') === 'abcdefghijklmnopqrstuvwxyz#abcdefghijklmnopqrstuvwxyz#'"));
    }
    // Under stress — a collection at every allocation — a rope keeps its
    // halves alive until it is flat.
    {
        js::Interpreter& stress = fresh();
        CHECK_EQ(test::eval_string(stress, "var s = 'abcdefghijklmnopqrstuvwxyz'; for (var i = 0; i < 60; i++) s += String.fromCharCode(65 + (i % 26)) + 'bcdefghijklmnopqrstuvwxyz'; s.length + ':' + s.slice(-26) + ':' + s.slice(26, 52)"),
            "1586:Hbcdefghijklmnopqrstuvwxyz:Abcdefghijklmnopqrstuvwxyz");
    }
}

// The root stack: the reference root() hands out holds while a thousand
// more are pushed past its block's edge, what it roots survives the
// collections in between (the heap is under stress: one at every
// allocation), a nested scope takes its own roots with it and no others,
// and a root updated in place through the reference is what the collector
// sees. Nested calls push and pop the context stack the same way, past its
// block's edge and back, with every frame's context where it was.
void test_root_stack()
{
    js::Interpreter& in = fresh();
    js::Interpreter::Roots const roots(in);
    js::Value& first = in.root(js::Value::string(in.heap().string(std::string_view("first"))));
    std::vector<js::Value*> kept;
    for (int i = 0; i < 1000; ++i)
        kept.push_back(&in.root(js::Value::string(in.heap().string(std::string_view(std::to_string(i))))));
    CHECK(first.is_string() && first.as_string()->equals(u"first"));
    bool all_kept = true;
    for (int i = 0; i < 1000; ++i)
        all_kept = all_kept && kept[i]->is_string() && kept[i]->as_string()->to_utf8() == std::to_string(i);
    CHECK(all_kept);
    {
        js::Interpreter::Roots const inner(in);
        for (int i = 0; i < 300; ++i)
            in.root(js::Value::string(in.heap().string(std::string_view("inner"))));
    }
    in.heap().collect();
    CHECK(first.as_string()->equals(u"first"));
    CHECK(kept[999]->as_string()->to_utf8() == "999");
    first = js::Value::string(in.heap().string(std::string_view("second")));
    in.heap().collect();
    CHECK(first.as_string()->equals(u"second"));
    CHECK_JS_NUMBER(in, "(function f(n) { var c = n; return n === 0 ? 0 : 1 + f(n - 1) + (c - n); })(200)", 200);
}

// What the cells grow to after they are made reaches the heap's estimate
// as it happens: an array filled, an object given properties, a scope
// given bindings, a rope read flat, a buffer resized, a Map given entries.
// Measured with no collection allowed, so the estimate is the adoptions
// plus what the cells told it, and on a heap without stress, so the loops
// allocate nothing of their own.
void test_growth_is_counted()
{
    js::Interpreter in;
    js::Heap::NoCollect const guard(in.heap());
    auto const delta = [&](std::string_view source) {
        std::size_t const before = in.heap().bytes_allocated();
        test::JsRun const run = test::run_js(in, source);
        CHECK(run.ok);
        return in.heap().bytes_allocated() - before;
    };
    std::size_t const sparse = delta("var a = new Array(65536); a.length");
    std::size_t const filled = delta("a.fill(7); a.length");
    CHECK(filled >= 65536 * sizeof(js::Value));
    CHECK(sparse < 65536 * sizeof(js::Value) / 4);
    std::size_t const pushed = delta("var p = []; for (var i = 0; i < 65536; i++) p.push(i); p.length");
    CHECK(pushed >= 65536 * sizeof(js::Value));
    std::size_t const properties = delta("var o = {}; for (var i = 0; i < 5000; i++) o[i] = i; o[0]");
    CHECK(properties >= 5000 * sizeof(js::Property));
    std::string locals = "(function () { var v0";
    for (int i = 1; i < 100; ++i)
        locals += ", v" + std::to_string(i);
    locals += "; return 1; })()";
    std::size_t const with_locals = delta(locals);
    std::size_t const without = delta("(function () { return 1; })()");
    CHECK(with_locals >= without + 100 * sizeof(js::Environment::Binding));
    delta("var s = 'x'.repeat(100000); var t = s + s; t.length");
    std::size_t const flat = delta("t.charCodeAt(0)");
    CHECK(flat >= 200000 * 2);
    std::size_t const resized = delta("var buf = new ArrayBuffer(16, { maxByteLength: 1048576 }); buf.resize(1048576); buf.byteLength");
    CHECK(resized >= 1048576 - 16);
    std::size_t const entries = delta("var m = new Map(); for (var i = 0; i < 10000; i++) m.set(i, i); m.size");
    CHECK(entries >= 10000 * sizeof(js::CollectionTable::Entry));
}

} // namespace

int main()
{
    test_root_stack();
    test_growth_is_counted();
    test_arithmetic_and_coercion();
    test_comparison_and_equality();
    test_bitwise_and_shifts();
    test_typeof_and_delete();
    test_closures_and_hoisting();
    test_this_binding();
    test_constructors_and_prototypes();
    test_object_literals();
    test_arrays_and_holes();
    test_arguments_object();
    test_control_flow();
    test_try_catch_finally();
    test_for_in();
    test_with_and_eval();
    test_templates_and_optional_chaining();
    test_assignment_semantics();
    test_global_scope();
    test_limits_and_termination();
    test_describe_and_errors();
    test_function_properties();
    test_strict_mode_shapes();
    test_the_account();
    test_ropes();
    return sashfold::test::report("js_interpreter");
}
