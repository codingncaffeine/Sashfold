// What the graph compiler keeps in registers: loop variables as int32s and as doubles, values that meet at
// joins, more values alive at once than there are registers, values alive across calls, swaps round a
// loop, and the ways out when a value stops being what the code was written for.
var log=[];
function sum(n){let s=0;for(let i=0;i<n;i++){s+=i}return s}
function half(n){let s=0;for(let i=0;i<n;i++){s+=i>5?i:0.5}return s}
function nest(n){let s=0;for(let i=0;i<n;i++){for(let j=i;j<n;j++){if((i^j)&1)s+=j-i;else s-=1}}return s}
function many(n){let a=1,b=2,c=3,d=4,e=5,f=6,g=7,h=8,k=9,l=10,m=11,o=12;
  for(let i=0;i<n;i++){a=a+b&1023;b=b+c&1023;c=c+d&1023;d=d+e&1023;e=e+f&1023;f=f+g&1023;g=g+h&1023;h=h+k&1023;k=k+l&1023;l=l+m&1023;m=m+o&1023;o=o+a&1023}
  return a+b*2+c*3+d*4+e*5+f*6+g*7+h*8+k*9+l*10+m*11+o*12}
function manyd(n){let a=1.5,b=2.5,c=3.5,d=4.5,e=5.5,f=6.5,g=7.5,h=8.5,k=9.5,l=10.5,m=11.5,o=12.5,p=13.5,q=14.5,r=15.5,t=16.5,u=17.5;
  for(let i=0;i<n;i++){a=a*0.5+b;b=b*0.5+c;c=c*0.5+d;d=d*0.5+e;e=e*0.5+f;f=f*0.5+g;g=g*0.5+h;h=h*0.5+k;k=k*0.5+l;l=l*0.5+m;m=m*0.5+o;o=o*0.5+p;p=p*0.5+q;q=q*0.5+r;r=r*0.5+t;t=t*0.5+u;u=u*0.5+a}
  return a+b+c+d+e+f+g+h+k+l+m+o+p+q+r+t+u}
function swap(n){let a=1,b=2,c=3;for(let i=0;i<n;i++){let t=a;a=b;b=c;c=t}return a*100+b*10+c}
function fibi(n){let a=0,b=1;for(let i=0;i<n;i++){let t=a+b;a=b;b=t}return a}
function grow(n){let s=1;for(let i=0;i<n;i++){s=s*3+1}return s}
function ident(x){return x}
function across(n){let s=0,p=1,q=0.25;for(let i=0;i<n;i++){s+=ident(i)+p;p=p+2&255;q=q+ident(0.5)}return s+q}
function join(a,b){let x;if(a>b){x=a-b}else{x=b-a}let y=a>0?x:x+0.5;return x+y}
function keep(a,b){return (a&&b)+(a||b)*2+((a??b)===a?4:8)}
function flags(a,b){let lt=a<b,eq=a===b,ne=!eq;let r=0;if(lt)r+=1;if(eq)r+=2;if(ne)r+=4;if(!lt)r+=8;return r}
function bits(a,b){return ((a<<3)^(b>>1)|(a&b))+(a>>>2)+((a|0)-(b^255))}
function big(n){let s=0;for(let i=0;i<n;i++){s=(s+1000003)%2147483;s+=0.125*i}return s+123456789+2.5e10}
function tdz(n){let r=0;for(let i=0;i<n;i++){try{if(i===n-1){r+=later}}catch(e){r+=1000}}let later=5;return r+later}
function brk(n){let i=0,s=0;while(true){if(i>=n)break;i++;if(i%4===0)continue;s+=i}return s}
function ofs(a){let s=0;for(const v of a){if(v>2)s+=v;else s-=v}return s}
function tryit(n){let s=0;for(let i=0;i<n;i++){try{if(i%5===3)throw i;s+=i}catch(e){s-=e}finally{s+=1}}return s}
function args(a,b,c){return (a===undefined?1:0)+(b===undefined?2:0)+(c===undefined?4:0)}
function sw(n){let s=0;for(let i=0;i<n;i++){switch(i%4){case 0:s+=1;break;case 1:s+=10;break;case 2:s+=100;default:s+=1000}}return s}
function negz(a,b){return 1/(a*b)}
function rec(n,a,b){if(n<=0)return a+b;let x=a*2+1,y=b+x;return rec(n-1,y&1023,x&511)+(n&1)}
function mix(v,n){let s=v;for(let i=0;i<n;i++){s=s+i}return s}
function cmpd(a,b){let r=0;if(a<b)r+=1;if(a<=b)r+=2;if(a>b)r+=4;if(a>=b)r+=8;if(a==b)r+=16;if(a!=b)r+=32;return r}
for(let k=0;k<40;k++){
  log.push(sum(k%20)+half(k%9)+nest(k%7)+many(k)+swap(k)+fibi(k)+across(k%11)+brk(k)+tryit(k%13)+sw(k));
  log.push(manyd(k%10).toFixed(6));
  log.push(join(k,20)+join(k-20,3)+keep(k%3,k%2)+flags(k%5,2)+bits(k*37,k+9)+big(k%6)+tdz(k%4+1));
  log.push(ofs([k,1,2,3,k-5])+args()+args(k)+args(k,k)+args(k,k,k)+rec(k%15,k,3)+cmpd(k%7,3)+cmpd(k/4,2.5));
  log.push(grow(k%8)+negz(k+1,2)+mix(k,3));
}
// What the code was written for stops holding: an int32 total that outgrows int32s, a product that is −0,
// a number that turns out a string, a NaN in a comparison.
for(let k=0;k<12;k++)log.push(grow(15+k*3));
log.push(negz(0,-1),negz(-0,3),negz(2,0.5));
log.push(mix(1,5),mix("a",3),mix(1.5,4),mix(2147483640,10),mix(undefined,2),mix(3,4),mix("b",2),mix(2147483647,3),mix(0.5,3));
for(let k=0;k<12;k++)log.push(negz(k-6,k%3-1),sum(k%2?65537:3),join(k%2?k:k+0.5,3),keep(k%4?k:null,k%3?"s":0),flags(k%3?k:"k",5),tdz(k%3+1));
log.push(cmpd(NaN,1),cmpd(1,NaN),cmpd(2147483647,-2147483648));
log.push(fibi(80),sum(70000),half(100),join(0.5,0.25),join("b","a"));
log.push(flags("a","b"),flags(null,undefined),keep(0,""),keep(null,7),keep("x",0));
String(log.join(","))
