var log=[];
function pushes(a,n){ for (var i=0;i<n;i++) a.push(i); return a.length }
function pops(a){ var s=0; while(a.length) s+=a.pop(); return s }
for (var r=0;r<30;r++){ var a=[]; log.push(pushes(a,50)+":"+pops(a)) }
function push3(a,x,y,z){ return a.push(x,y,z) }
var g=[]; for (var r=0;r<200;r++) push3(g,r,r+.5,"s"+r); log.push(g.length, g[599], g[598], g[597]);
var holes=[1,,3]; log.push(holes.pop(), holes.pop(), holes.pop(), holes.pop(), holes.length);
Array.prototype[1]="proto"; var h2=[1,,]; log.push(h2.pop(), h2.length, h2.indexOf("proto"), [1,,3].includes(undefined), [1,,3].indexOf(undefined), [0,,2].includes("proto")); delete Array.prototype[1];
var fr=Object.freeze([1,2]); try { fr.push(3) } catch(e){ log.push(e.constructor.name) } try { fr.pop() } catch(e){ log.push(e.constructor.name) } log.push(fr.length);
var ne=Object.preventExtensions([1]); try { ne.push(2) } catch(e){ log.push(e.constructor.name) } log.push(ne.pop(), ne.length);
var nl=[1,2,3]; Object.defineProperty(nl,"length",{writable:false}); try { nl.push(4) } catch(e){ log.push(e.constructor.name) } try { nl.pop() } catch(e){ log.push(e.constructor.name) } log.push(nl.length, nl[3]);
class Sub extends Array {} var sb=new Sub(); for (var i=0;i<40;i++) sb.push(i,i); log.push(sb.length, sb.pop(), sb instanceof Sub);
var seen=[]; var px={}; Object.defineProperty(Array.prototype, 5, { set(v){ seen.push(v) }, get(){ return "g" }, configurable:true });
var q=[0,1,2,3,4]; q.push("five","six"); log.push(q.length, q[5], q[6], seen.join()); delete Array.prototype[5];
function idx(a,v){ return a.indexOf(v) } function inc(a,v){ return a.includes(v) }
var big=[]; for (var i=0;i<300;i++) big.push(i%7===0?"s"+i:i);
var t=0; for (var r=0;r<300;r++){ t+=idx(big,r); t+=inc(big,"s"+r)?1:0; t+=idx(big,"s"+r) } log.push(t);
log.push(idx([NaN],NaN), inc([NaN],NaN), idx([0],-0), inc([-0],0), idx([1,2,3],2,-1), idx([1,2,3],3,-1), inc([1,2,3],1,1), [1,2,3].lastIndexOf(3), idx("abc","b"), Array.prototype.includes.call({length:2,0:"x",1:"y"},"y"));
var sparse=[]; sparse[100000]=7; sparse[2]=5; log.push(idx(sparse,7), idx(sparse,5), inc(sparse,undefined), idx(sparse,undefined));
var o1={}, o2={}; log.push(idx([o1,o2],o2), inc([o1],o2), idx([1n,2n],2n), idx(["a"+"b"],"ab"), idx([true,null,undefined],undefined), inc([null],undefined));
function mx(a,b,c,d,e){ return Math.max(a,b,c)+Math.min(a,b,c,d)+Math.max(a,b,c,d,e)+Math.min(e,d,c) }
var s=0; for (var i=0;i<400;i++) s+=mx(i,400-i,i*.5,-i,7); log.push(s);
log.push(Math.max(1,NaN,3), Math.max(1,2,"7"), Math.min(3,"x",1), 1/Math.max(-0,-0,-0), 1/Math.max(-0,0,-0), 1/Math.min(0,-0,0), Math.max(), Math.min(), Math.max(1,2,3,4,5,6,7,8,9,10,11,12), Math.min(3,2,1,undefined), Math.max(null,-1,-2));
var order=[]; var v1={valueOf(){ order.push(1); return 1 }}, v2={valueOf(){ order.push(2); return NaN }}, v3={valueOf(){ order.push(3); return 3 }};
function mo(a,b,c){ return Math.max(a,b,c) } for (var i=0;i<50;i++) mo(1,2,3); log.push(mo(v1,v2,v3), order.join(""), mo(1,2,v3), Math.max.length, Math.min.name, String(Math.max));
var pp=[]; log.push(pp.push(), pp.push(1), pp.push(2,3,4,5,6,7,8,9), pp.join(""));
var m=new Map(); for (var i=0;i<100;i++) m.set("k"+i,i); var z=0; for (var i=0;i<100;i++) z+=m.get("k"+i)+(m.has("k"+(i+50))?1:0); log.push(z);
log.join("|")
