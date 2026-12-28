var log=[];
function lit(n){ return {a:n,b:n+1,c:n+2,d:n+3,e:n+4,f:n+5,g:n+6,h:n+7,i:n+8} }
function sum(o){ return o.a+o.b+o.c+o.d+o.e+o.f+o.g+o.h+o.i }
var s=0; for (var i=0;i<500;i++){ var o=lit(i); s+=sum(o); o.j=i; o.k=i; s+=o.j+o.k } log.push(s);
function P(x,y){ this.x=x; this.y=y; this.z=x+y; this.w=x*y; this.v=1; this.u=2; this.t=3 }
P.prototype.total=function(){ return this.x+this.y+this.z+this.w+this.v+this.u+this.t };
var t=0; for (var i=0;i<600;i++){ var p=new P(i,2); t+=p.total(); if (i%50===0){ p.extra1=1; p.extra2=2; p.extra3=3; t+=p.extra1+p.extra2+p.extra3+Object.keys(p).length } } log.push(t);
class A { constructor(n){ this.a=n; this.b=n*2 } } class B extends A { constructor(n){ super(n); this.c=1; this.d=2; this.e=3; this.f=4; this.g=5 } get all(){ return this.a+this.b+this.c+this.d+this.e+this.f+this.g } }
var u=0; for (var i=0;i<400;i++){ u+=new B(i).all; u+=new A(i).b } log.push(u);
var big={}; for (var i=0;i<40;i++) big["p"+i]=i; var w=0; for (var i=0;i<40;i++) w+=big["p"+i]; log.push(w, Object.keys(big).length);
var wide={p0:0,p1:1,p2:2,p3:3,p4:4,p5:5,p6:6,p7:7,p8:8,p9:9,p10:10,p11:11,p12:12,p13:13,p14:14,p15:15,p16:16,p17:17,p18:18,p19:19}; log.push(wide.p19+wide.p0+wide.p16+wide.p15, Object.keys(wide).length);
var grow={a:1}; for (var i=0;i<100;i++){ grow["k"+i]=i; if (i%10===0) delete grow["k"+(i-5)] } log.push(Object.keys(grow).length, grow.k99, grow.a, grow.k5);
var acc={ get g(){ return this._g*2 }, set g(v){ this._g=v }, _g:4, x:1, y:2, z:3, q:4 }; acc.g=10; log.push(acc.g, JSON.stringify(acc));
function mk(i){ var o={}; o.a=i; if (i%2) o.b=i; o.c=i; if (i%3) o.d=i; o.e=i; o.f=i; return o }
var c=0; for (var i=0;i<300;i++){ var o=mk(i); c+=o.a+(o.b||0)+o.c+(o.d||0)+o.e+o.f } log.push(c);
var fz=Object.freeze({a:1,b:2,c:3,d:4,e:5}); log.push(Object.isFrozen(fz), fz.e, Object.getOwnPropertyNames(Object.assign({}, fz, {f:6,g:7,h:8})).join(""));
var arr=[]; arr.named="n"; arr.other=2; arr.third=3; log.push(arr.named+arr.other+arr.third, arr.length);
function F(){} F.a=1; F.b=2; F.c=3; log.push(F.a+F.b+F.c, F.name, F.length);
var objs=[]; for (var i=0;i<200;i++) objs.push({kind:i%5?"wall":"door",x:i,y:i*2,w:1,h:1,id:i,tag:"t"+i});
var near=0; for (var r=0;r<50;r++) near+=objs.some(t=>(t.kind==="door"||t.kind==="gate")&&Math.abs(t.x-r)<=1&&Math.abs(t.y-r*2)<=1)?1:0; log.push(near);
var sp={...objs[3], more:1}; log.push(JSON.stringify(sp));
log.join("|")
