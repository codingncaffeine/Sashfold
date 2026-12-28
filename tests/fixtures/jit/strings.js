// String equality in optimized code: names the code holds, strings made at run time, values that are no strings.
var log = "";
function isDoor(t) { return t.kind === "door"; }
function notDoor(t) { return t.kind !== "door"; }
function eitherLoose(a, b) { return a == b; }
function neitherLoose(a, b) { return a != b; }
function both(a, b) { return a === b; }
function bothNot(a, b) { return a !== b; }
function left(t) { return "gate" === t.kind; }
function count(list) { let c = 0; for (let i = 0; i < list.length; i++) { const t = list[i]; if (t.kind === "door" || t.kind === "gate") c++; else if (t.kind !== "wall") c += 100; } return c; }
function viaCallee(list) { let c = 0; for (const t of list) { if (isDoor(t)) c++; if (notDoor(t)) c += 3; if (left(t)) c += 7; } return c; }
var made = ["do", "or"].join("");               // a string that is no atom, with the contents of one
var made2 = "do" + String.fromCharCode(111, 114);
var things = [{kind:"door"},{kind:"wall"},{kind:"gate"},{kind:made},{kind:made2},{kind:"doom"},{kind:"doors"},{kind:""},{kind:"tree"}];
var odd = [{kind:1},{kind:null},{kind:undefined},{kind:NaN},{kind:{}},{kind:true},{kind:Symbol.iterator},{kind:0},{kind:[ "door" ]},{kind:{toString(){ log += "!"; return "door"; }}}];
function run(n) {
  let s = 0;
  for (let k = 0; k < n; k++) {
    s += count(things) + viaCallee(things);
    for (const t of things) { s += isDoor(t) ? 1 : 0; s += notDoor(t) ? 2 : 0; s += left(t) ? 4 : 0; }
    for (let i = 0; i < things.length; i++) for (let j = 0; j < things.length; j++) {
      const a = things[i].kind, b = things[j].kind;
      s += both(a, b) ? 1 : 0; s += bothNot(a, b) ? 2 : 0; s += eitherLoose(a, b) ? 4 : 0; s += neitherLoose(a, b) ? 8 : 0;
    }
  }
  return s;
}
var r = run(60);
// then values that are no strings, through the same code
function runOdd(n) {
  let s = 0;
  for (let k = 0; k < n; k++) {
    s += count(odd) + viaCallee(odd);
    for (const t of odd) { s += isDoor(t) ? 1 : 0; s += notDoor(t) ? 2 : 0; s += left(t) ? 4 : 0; }
    for (let i = 0; i < odd.length; i++) for (let j = 0; j < odd.length; j++) {
      const a = odd[i].kind, b = odd[j].kind;
      s += both(a, b) ? 1 : 0; s += bothNot(a, b) ? 2 : 0;
      if (typeof a !== "symbol" && typeof b !== "symbol") { s += eitherLoose(a, b) ? 4 : 0; s += neitherLoose(a, b) ? 8 : 0; }
      s += eitherLoose(a, "door") ? 16 : 0; s += both("door", a) ? 32 : 0; s += eitherLoose("1", a) ? 64 : 0;
    }
  }
  return s;
}
r = r * 31 + runOdd(40); r = r * 31 + run(20);

// undefined, null, true and false compared strictly: by the value itself
function isU(x) { return x === undefined; } function isV(x) { return x === void 0; } function notU(x) { return void 0 !== x; }
function isN(x) { return x === null; } function notN(x) { return x !== null; }
function isT(x) { return x === true; } function notF(x) { return false !== x; }
function present(o, k) { const v = o[k]; return v !== void 0 || k in o; }
var every = [undefined, null, true, false, 0, -0, NaN, 1, 1.5, "", "undefined", "null", "true", {}, [], function () {}, Symbol.iterator, 10n];
function runPlain(n) {
  let s = 0;
  for (let k = 0; k < n; k++) {
    for (let i = 0; i < every.length; i++) {
      const v = every[i];
      s = (s * 3 + (isU(v) ? 1 : 0) + (isV(v) ? 2 : 0) + (notU(v) ? 4 : 0) + (isN(v) ? 8 : 0) + (notN(v) ? 16 : 0) + (isT(v) ? 32 : 0) + (notF(v) ? 64 : 0)) % 1000003;
      if (v === undefined || v === null) s += 5; else if (v !== true && v !== false) s += 7;
    }
    const holed = [1, , undefined, 4]; holed.length = 6;
    for (let i = 0; i < 8; i++) s += present(holed, i) ? i + 1 : 0;
    s += isT(k > 2) ? 1 : 0; s += notF(k < 1) ? 1 : 0; s += isU((k & 1) ? void 0 : k) ? 3 : 0;
  }
  return s;
}
r = r + ":" + runPlain(120);
String(r + ":" + log.length)
