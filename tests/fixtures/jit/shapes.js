// One property read from objects of many shapes: own, inherited, absent, behind a getter, in a
// dictionary; lengths of arrays, strings and plain objects; the objects changed while the reads run.
function mk(i){
  switch(i%9){
    case 0: return {kind:"door",x:i,y:1};
    case 1: return {x:i,kind:"gate",y:2};
    case 2: return {y:3,x:i,kind:"wall"};
    case 3: return {id:i,kind:"door",x:i,y:4,z:1};
    case 4: return {a:1,b:2,kind:"tree",x:i,y:5};
    case 5: { let o={kind:"rock",x:i,y:6,q:1}; delete o.q; return o; }
    case 6: return Object.create({kind:"proto",x:-1},{y:{value:7,enumerable:true}});
    case 7: return {get kind(){return "got"+(i&3)},x:i,y:8};
    default: return {x:i,y:9};
  }
}
function kindOf(t){return t.kind}
function sum(t){return t.x+t.y}
function len(a){return a.length}
function isDoor(t,n,o){return(t.kind==="door"||t.kind==="gate")&&Math.abs(t.x-n)<=1&&Math.abs(t.y-o)<=1}
function two(t){return (t.x|0)+Math.max(t.y,3)+(t.kind?1:0)}
function run(n){
  let s=0, objs=[];
  for(let i=0;i<40;i++)objs.push(mk(i));
  for(let i=0;i<n;i++){
    let t=objs[i%40];
    let k=kindOf(t); s+=k===undefined?1:k.length;
    s+=sum(t)+two(t);
    s+=isDoor(t,i%40,3)?5:0;
    s+=len(i&1?[1,2,3]:[i])+len(i%7?"abcd":[])+ (len({length:i&3})|0);
    if(i%50===0){objs[i%40]=mk(i+1+(i%3)); }
  }
  s+=objs.some(t=>t.kind==="gate"&&t.x>3)?1000:0;
  s+=objs.filter(t=>t.kind!=="door").length;
  return s;
}
var r=0;for(let k=0;k<5;k++)r+=run(600);
String(r)
