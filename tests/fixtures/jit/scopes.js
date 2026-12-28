var log=[];
function rng(seed){ var n=seed>>>0; return function(){ n=n+1831565813>>>0; var o=n; o=Math.imul(o^o>>>15,o|1); o^=o+Math.imul(o^o>>>7,o|61); return ((o^o>>>14)>>>0)/4294967296 } }
var r=rng(12345), s=0; for (var i=0;i<5000;i++) s+=r(); log.push(Math.round(s*1e6));
function hash(e,n,o){ var t=Math.imul(n,374761393)^Math.imul(o,668265263)^Math.imul(e,1442695041); return t=Math.imul(t^t>>>13,1274126177),((t^t>>>16)>>>0)/4294967296 }
var h=0; for (var i=0;i<5000;i++) h+=hash(i,i*7,3); log.push(Math.round(h*1e6));
function counter(){ var c=0, d=0.5; function inc(){ c=c+1; d=d*1.0001; return c } function get(){ return c+d } function both(){ inc(); return get() } return { inc, get, both } }
var k=counter(), t=0; for (var i=0;i<4000;i++){ k.inc(); t+=k.get(); t+=k.both() } log.push(Math.round(t));
function cut(x){ return (x|0)+(x>>>0)+(x>>1)+(x&255)+(~x) } var c=0; for (var i=0;i<3000;i++) c+=cut(i*1000003.5)+cut(-i*4000000000.25)+cut(4294967295+i)+cut(i*1e15); log.push(c, cut(NaN), cut(Infinity), cut(-Infinity), cut(1e300), cut(-0), cut(9007199254740993), cut(2147483648), cut(-2147483649), cut(4294967296.9));
function mk(){ const fixed=1; let late; function setFixed(){ fixed=2 } function setLate(v){ late=v; return late } function early(){ return tdz } function setEarly(){ tdz=5 } let tdz=9; return { setFixed, setLate, early, setEarly } }
var m=mk(), q=0; for (var i=0;i<3000;i++) q+=m.setLate(i); log.push(q); try { m.setFixed() } catch (e) { log.push(e.constructor.name) }
for (var i=0;i<3000;i++) m.setEarly(); log.push(m.early());
function tz(){ function w(){ z=1 } try { w() } catch (e) { return e.constructor.name } let z; return "none" } for (var i=0;i<200;i++) tz(); log.push(tz());
function outer(){ var shared=0; function bump(){ shared=shared+2; return shared } function run(n){ var a=0; for (var i=0;i<n;i++){ shared=shared+1; a+=bump(); a+=shared } return a } return run } var run=outer(), u=0; for (var i=0;i<300;i++) u+=run(20); log.push(u);
class P { constructor(){ this.planes=new Map() } plane(n){ let o=this.planes.get(n); return o||(o=make(n),this.planes.set(n,o)),o } at(n,x){ return this.plane(n).v+x } }
function make(n){ return { v:n*10, made:++made } } var made=0; var p=new P(), w=0; for (var i=0;i<6000;i++) w+=p.at(i%7===0&&i>4000?i:i%3, i); log.push(w, made);
log.join("|")
