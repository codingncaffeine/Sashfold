var log=[];
function show(a){ return a.length+":"+JSON.stringify(a) }
var a=[0,1,2,3,4,5,6,7,8,9]; log.push(show(a.splice(2,3)), show(a), show(a.splice(1,0,"x","y")), show(a), show(a.splice(-2)), show(a), show(a.splice(0,1,"only")), show(a), show(a.splice(3)), show(a), show(a.splice()), show(a), show(a.splice(1,1,"p","q","r","s","t","u")), show(a), show(a.splice(100,5,"end")), show(a), show(a.splice(0)), show(a));
var big=[]; for (var i=0;i<500;i++) big.push(i); var t=0; var turns=0; while (big.length>3){ var r=big.splice(big.length>>1,2); t+=r[0]+r.length; if (++turns%40===0) big.splice(1,0,-1,-2,-3) } log.push(t, show(big));
var h=[1,,3,4]; log.push(show(h.splice(1,2)), show(h)); var h2=[1,,3,4]; log.push(show(h2.splice(2,1,"z")), show(h2), 1 in h2);
Array.prototype[1]="proto"; var h3=[0,,2,3]; log.push(show(h3.splice(0,2)), show(h3)); delete Array.prototype[1];
var fr=Object.freeze([1,2,3]); try { fr.splice(0,1) } catch(e){ log.push(e.constructor.name) } log.push(show(fr));
var ne=Object.preventExtensions([1,2,3]); log.push(show(ne.splice(0,2)), show(ne)); try { ne.splice(0,0,"a","b") } catch(e){ log.push(e.constructor.name) } log.push(show(ne));
var nl=[1,2,3]; Object.defineProperty(nl,"length",{writable:false}); try { nl.splice(0,1) } catch(e){ log.push(e.constructor.name) } log.push(show(nl));
class Sub extends Array {} var sb=Sub.from([1,2,3,4]); var out=sb.splice(1,2); log.push(out instanceof Sub, show(out), show(sb));
var sp=[1,2,3,4,5]; sp.constructor={ [Symbol.species]: function(n){ return { length:0, marker:n } } }; var o2=sp.splice(1,2); log.push(JSON.stringify(o2), show(sp));
var tricky=[1,2,3,4,5,6]; Object.defineProperty(tricky,"constructor",{ get(){ tricky.length=3; return Array } }); log.push(show(tricky.splice(1,3)), show(tricky));
var ev=[1,2,3,4]; log.push(show(ev.splice({ valueOf(){ ev.push(9); return 1 } }, 2)), show(ev));
log.push(show(Array.prototype.splice.call({length:3,0:"a",1:"b",2:"c"},1,1)), show([1,2,3].splice(1,undefined)), show([1,2,3].splice(1,-5)), show([1,2,3].splice(NaN,1)), show([1,2,3].splice(1,Infinity)));
var seen=[]; Object.defineProperty(Array.prototype, 4, { set(v){ seen.push(v) }, get(){ return "g" }, configurable:true }); var g=[0,1,2,3]; g.splice(1,0,"a","b"); log.push(show(g), seen.join()); delete Array.prototype[4];
log.push(show(new Array(5).fill(7)), show([1,2,3,4].fill(0,1,3)), show([1,2,3].fill(9,-1)), show([1,2,3].fill(8,5)), show([1,,3].fill("h")), show(new Array(3).fill()), show([1,2,3].fill(4,NaN,2)), show(Array.prototype.fill.call({length:2},1)) );
var f1=new Array(2000).fill(0); var f2=new Array(2000).fill().map((_,i)=>i); var q=0; for (var i=0;i<2000;i++) q+=f1[i]+f2[i]; log.push(q, f1.length, 1999 in f1);
var ff=Object.freeze([1,2]); try { ff.fill(0) } catch(e){ log.push(e.constructor.name) } var fe=Object.preventExtensions([1,,3]); try { fe.fill(5) } catch(e){ log.push(e.constructor.name) } log.push(show(ff), show(fe));
var sparse=[]; sparse[5000]=1; sparse.fill(2,4998); log.push(sparse[4998], sparse[5000], sparse.length, 4997 in sparse);
var s2=[]; Object.defineProperty(Array.prototype, 2, { set(v){ seen.push("f"+v) }, configurable:true }); var f3=new Array(4).fill(1); log.push(show(f3), seen.join()); delete Array.prototype[2];
var grid=[]; for (var y=0;y<50;y++){ var row=new Array(40).fill(y); grid.push(row) } var z=0; for (var y=0;y<50;y++) z+=grid[y][39]+grid[y].length; log.push(z);
log.join("|")
