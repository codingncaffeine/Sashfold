var log=[];
function f(a,b){ return Math.abs(a-b)+Math.floor(a/3)+Math.max(a,b)+Math.min(a,b,1)+Math.sqrt(a*a)+Math.round(b/2)+Math.hypot(a,b) }
var s=0; for (var i=0;i<3000;i++) s+=f(i,7); log.push(s);
var saved=Math.abs; Math.abs=function(x){ return 1000 }; log.push(f(5,9)); Math.abs=saved; log.push(f(5,9));
Math.extra=function(x){ return x*2 }; function g(x){ return Math.extra(x)+Math.abs(-x) } var t=0; for (var i=0;i<3000;i++) t+=g(i); log.push(t);
delete Math.extra; try { g(1) } catch (e) { log.push(e.constructor.name) }
Math.extra=function(x){ return x*3 }; log.push(g(2));
var G=globalThis; G.counter=0; function h(){ counter++; return counter+Math.floor(2.5) } for (var i=0;i<3000;i++) h(); log.push(counter);
var M=Math; globalThis.Math={ abs(x){ return "fake" }, floor: M.floor, max: M.max, min: M.min, sqrt: M.sqrt, round: M.round, hypot: M.hypot, extra: M.extra }; log.push(f(5,9), g(3)); globalThis.Math=M; log.push(f(5,9));
for (var i=0;i<200;i++) globalThis["dyn"+i]=i; log.push(f(1,2), h());
function k(){ return typeof undefinedThing === "undefined" ? Math.PI : 0 } var u=0; for (var i=0;i<3000;i++) u+=k(); log.push(Math.round(u));
var obj={}; for (var i=0;i<80;i++) obj["p"+i]=i; function rd(o){ return o.p3+o.p70 } var w=0; for (var i=0;i<3000;i++){ w+=rd(obj); if (i%500===0){ obj["q"+i]=1; delete obj["p"+(i/500+10)] } } log.push(w, rd(obj)); obj.p3=100; log.push(rd(obj)); delete obj.p70; log.push(rd(obj));
let lexical=5; function lx(){ return lexical+Math.abs(-1) } var z=0; for (var i=0;i<3000;i++) z+=lx(); lexical=7; log.push(z, lx());
delete Math.extra; log.join("|")
