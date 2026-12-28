// Functions called by built-ins: arrows, sloppy and strict functions, ones that throw, call eval,
// call other built-ins with callbacks of their own, or change the array being walked.
var log=0;
function mk(n){let a=[];for(let i=0;i<n;i++)a.push({kind:i%3?"door":"wall",x:i,y:i*2});return a}
function near(e,n,o){return e.some(t=>(t.kind==="door"||t.kind==="gate")&&Math.abs(t.x-n)<=1&&Math.abs(t.y-o)<=1)}
function thrower(a,k){try{return a.findIndex((t,i)=>{if(i===k)throw new Error("stop"+i);return false})}catch(e){return e.message.length}}
function deep(a){return a.map(t=>a.filter(u=>u.x<t.x&&u.x>t.x-3).length).reduce((p,c)=>p+c,0)}
function sorter(a){return a.slice().sort((p,q)=>q.x-p.x)[0].x}
function gen(a){let s=0;a.forEach(function(t,i){s+=this.k+i+t.x},{k:2});return s}
function sloppy(a){let s=0;a.forEach(function(t){s+=this===globalThis?1:0});return s}
function recur(a,d){return d===0?a.length:a.every((t,i)=>i>2||recur(a,d-1)>0)?1:0}
function viaEval(a){return a.some(t=>eval("t.x")===3)}
function manyArgs(a){return a.reduce((p,c,i,arr)=>p+c.x+i+arr.length,0)}
function mutate(a){let b=a.slice(),n=0;b.forEach((t,i)=>{if(i<3)b.push(t);n++});return n+b.length}
function getterCb(a){let o={get v(){return a.some(t=>t.x===2)?5:6}};let s=0;for(let i=0;i<20;i++)s+=o.v;return s}
function strCb(a){return a.map(t=>String(t.x)+t.kind).join("").length}
function run(k){
  let a=mk(30),s=0;
  for(let r=0;r<k;r++){
    s+=near(a,r%30,(r%30)*2)?1:0; s+=thrower(a,r%35); s+=deep(a.slice(0,8)); s+=sorter(a)+gen(a)+sloppy(a)+recur(a.slice(0,5),3)+(viaEval(a)?1:0)+manyArgs(a)+mutate(a)+getterCb(a)+strCb(a);
    s+=[1,2,3].map(Math.sqrt).length+[4,9].map(function(x){return arguments.length+x}).reduce((p,c)=>p+c);
    s+=new Map([[1,2],[3,4]]).size; let m=new Map([[1,2],[3,4]]),q=0; m.forEach((v,key)=>{q+=v*key}); s+=q;
    s+=Array.from({length:4},(_,i)=>i*r).length;
  }
  return s;
}
var r=0;for(let k=0;k<3;k++)r+=run(70);
String(r)
