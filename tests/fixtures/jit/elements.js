// Elements of arrays and of every kind of typed array read and written by index: inside, past the
// end, at a hole, by a fraction, by a name, with values that are no number.
function rd(a,i){return a[i]}
function wr(a,i,v){a[i]=v}
function wrk(a,i,v){return a[i]=v}
function sumArr(a){let s=0;for(let i=0;i<a.length;i++)s+=a[i];return s}
function fill(a,n){for(let i=0;i<n;i++)a[i]=i*1.5;return a}
function filli(a,n){for(let i=0;i<n;i++)a[i]=i*3-7;return a}
function lerp(re,U,Ro,Dt,Se){for(let Pn=0;Pn<Dt;Pn++){let $r=re[Ro+Pn]+(re[Ro+Dt+Pn]-re[Ro+Pn])*Se;U[Pn]=$r}}
function heap(n){let u=[[0,1]],out=0;
  let push=_=>{u.push(_);for(let p=u.length-1;p>0;){let w=p-1>>1;if(u[w][0]<=u[p][0])break;[u[w],u[p]]=[u[p],u[w]],p=w}};
  for(let i=0;i<n;i++)push([(i*7919)%101,i]);
  for(let i=0;i<u.length;i++)out+=u[i][0]*(i&3)+u[i][1];
  return out}
function flr(t,n,o){return t[(o-Math.floor(o/8)*8)*8+(n-Math.floor(n/8)*8)]}
function self(a,n){for(let i=0;i<n;i++)a[i]=i;return a}
function run(k){
  let s=0;
  let types=[Int8Array,Uint8Array,Uint8ClampedArray,Int16Array,Uint16Array,Int32Array,Uint32Array,Float32Array,Float64Array];
  let f64=new Float64Array(40), f32=new Float32Array(40), u8=new Uint8Array(64), i32=new Int32Array(40), u32=new Uint32Array(8), c8=new Uint8ClampedArray(8), i16=new Int16Array(8), arr=[];
  for(let i=0;i<40;i++)arr.push(i&1?i:i+0.5);
  fill(f64,40);fill(f32,40);filli(i32,40);filli(u8,64);self(arr.slice(),10);
  u32[0]=4294967295;u32[1]=-1;u32[2]=2147483648;u32[3]=7.9;
  for(let i=0;i<8;i++){wr(c8,i,i*60-100);wr(i16,i,i*9000-30000)}
  wr(c8,0,300);wr(c8,1,-5);wr(u8,2,300);wr(u8,3,-1);wr(u8,4,3.99);wr(i32,5,2.5);wr(i32,6,4294967296+5);wr(f32,7,0.1);wr(f64,8,NaN);wr(i32,9,NaN);wr(f64,9,"12");
  for(let r=0;r<k;r++){
    for(let i=0;i<40;i++){
      let v=rd(f64,i);s+=v===v?v:0; s+=rd(f32,i)+rd(i32,i)+rd(u8,i)+rd(arr,i)+rd(u32,i&7)+rd(c8,i&7)+rd(i16,i&7);
    }
    s+=sumArr(arr)+sumArr(i32)+sumArr(f32);
    let U=new Float32Array(8);lerp(f32,U,r%8,8,0.25);s+=U[3]+U[7];
    s+=flr(u8,r%9,(r*5)%11);
    let o=rd(arr,100);s+=o===undefined?1:0; o=rd(f64,-1);s+=o===undefined?2:0;o=rd(f64,40);s+=o===undefined?4:0;
    o=rd(arr,"length");s+=o; o=rd({5:3},5);s+=o; o=rd("hey",1);s+=o.length; o=rd(f64,1.5);s+=o===undefined?8:0;
    let h=[1,,3];o=rd(h,1);s+=o===undefined?16:0;wr(h,1,9);s+=h[1];wr(h,5,2);s+=h.length;
    s+=wrk(arr,r%40,r)+wrk(f64,r%40,r+0.25)+wrk(u8,r%64,r*7)+wrk(i32,r%40,r*0.5)+wrk(c8,r&7,r*3);
    wr(types,0,types[0]); let t=new types[r%9](4); wr(t,1,r+0.75); wr(t,2,-r); s+=rd(t,1)+rd(t,2)+rd(t,3);
    s+=heap(r%30);
  }
  return s;
}
var r=0;for(let k=0;k<4;k++)r+=run(120);
String(r)
