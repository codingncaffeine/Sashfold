// Conditions of every kind of value, &&, ||, ??, ?: and early returns, in small functions that are
// written into their callers and in loops.
var W=64, log=[];
var xe=e=>Math.floor(e/W), ut=(e,n)=>n*1024+e;
class C{width;height;originX;originY;regions=new Map;clip=null;guard=null;
inBounds(n,o){let t=n-this.originX,r=o-this.originY;return t>=0&&r>=0&&t<this.width&&r<this.height}
get(n,o){if(!this.inBounds(n,o))return 1;let t=this.regions.get(Math.floor(n/64)*256+Math.floor(o/64));return t?t[(o-Math.floor(o/64)*64)*64+(n-Math.floor(n/64)*64)]:1}
within(n,o,t=!1){let r=this.clip,a=t?1:0;return(!r||n>=r.x0&&o>=r.y0&&n<=r.x1+a&&o<=r.y1+a)&&(!this.guard||this.guard(n,o,t))}
}
function pick(a,b,c){return a?b:c}
function clamp(v,lo,hi){if(v<lo)return lo;if(v>hi)return hi;return v}
function sign(v){return v>0?1:v<0?-1:0}
function orz(a,b){return a||b}
function andz(a,b){return a&&b}
function nn(a,b){return a??b}
function not(a){return !a}
function notnot(a,b){return !a||!b}
function mixed(a){if(!a)return "none";if(a===1)return "one";return a>10?"big":"small"}
function early(o){if(!o)return -1;if(!o.x)return -2;return o.x+1}
function chain(o,n){return o&&o.k&&o.k.v>n}
function door(t,n,o){return(t.kind==="door"||t.kind==="gate")&&Math.abs(t.x-n)<=1&&Math.abs(t.y-o)<=1}
function dflt(a,b=5){return a+b}
function loop3(n){let s=0;for(let i=0;i<n;i++){if(i%3===0)continue;if(i>50&&i<60)s+=2;else s+=i&1?1:-1}return s}
function whl(n){let i=0,s=0;while(i<n){s+=i>5?i:0.5;i++}return s}
function tern2(a,b){return (a>b?a:b)+(a<b?a:b)*2}
function use(n){
  let c=new C;c.width=100;c.height=90;c.originX=-5;c.originY=2;c.regions.set(0,new Uint8Array(4096).fill(7));
  let s=0;
  for(let i=0;i<n;i++){
    let x=(i*7)%130-10,y=(i*13)%120-10;
    s+=c.inBounds(x,y)?1:0; s+=c.get(x,y); s+=c.within(x,y)?3:0; s+=c.within(x,y,true)?5:0;
    s+=pick(i&1,2,3)+pick(i%5,"a","b").length+pick(null,1,2)+pick(undefined,1,2)+pick("",1,2)+pick("x",1,2)+pick(0.5,1,2)+pick(NaN,1,2)+pick(c,1,2)+pick(-0,1,2);
    s+=clamp(x,0,50)+clamp(y+0.5,0,50)+sign(x)+sign(y-0.25);
    s+=(orz(i&1,7)|0)+(orz("",3))+(andz(i&2,9)|0)+(andz("q",4))+nn(i%4?null:i,11)+nn(undefined,2)+nn(0,5)+nn("",6).length;
    s+=not(i&1)?1:0; s+=not("")?1:0; s+=not(0.0)?1:0; s+=not(c)?1:0; s+=notnot(i&1,i&2)?1:0;
    s+=mixed(i%13).length+early(i%7?{x:i%3}:null)+ (chain(i%5?{k:{v:i%9}}:(i%2?{k:0}:null),4)?1:0);
    s+=door({kind:i%3?"door":i%2?"gate":"wall",x:x,y:y},3,4)?10:0;
    s+=dflt(i)+dflt(i,undefined)+dflt(i,2.5)+loop3(i%70)+whl(i%9)+tern2(x,y)+tern2(x+0.5,y);
  }
  c.clip={x0:0,y0:0,x1:50,y1:50};c.guard=(a,b,t)=>((a+b)&1)===0||t;
  for(let i=0;i<n;i++){let x=(i*7)%130-10,y=(i*13)%120-10;s+=c.within(x,y)?3:0;s+=c.within(x,y,true)?5:0}
  return s;
}
var r=0;for(let k=0;k<6;k++)r+=use(300);
String(r)
