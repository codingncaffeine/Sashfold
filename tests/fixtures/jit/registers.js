var log=[];
function wide(n, arr){
  var a0=n,a1=n+1,a2=n+2,a3=n+3,a4=n+4,a5=n+5,a6=n+6,a7=n+7,a8=n+8,a9=n+9,b0=1,b1=2,b2=3,b3=4,b4=5,b5=6,b6=7,b7=8,b8=9,b9=10;
  var c0=a0*2,c1=a1*2,c2=a2*2,c3=a3*2,c4=a4*2,c5=a5*2,c6=a6*2,c7=a7*2,c8=a8*2,c9=a9*2,d0=0,d1=0,d2=0,d3=0,d4=0,d5=0,d6=0,d7=0,d8=0,d9=0;
  var e0="x",e1="y",e2=[1,2],e3={k:n},e4=null,e5,e6=true,e7=1.5,e8=-0,e9=n%3,f0=0,f1=0,f2=0,f3=0,f4=0,f5=0,f6=0,f7=0,f8=0,f9=0,g0=0,g1=0,g2=0,g3=0,g4=0;
  for (var i=0;i<arr.length;i++){ var v=arr[i]; d0+=v; d1+=v*b1; d2+=a2-v; d3+=c3%7; d4+=v&3; d5+=Math.abs(v-n); d6+=e3.k; d7+=e2[i&1]; d8+=e7*v; d9+=e9;
    f0+=d0&1; f1+=i; f2+=a0+b0+c0; f3+=v>5?1:0; f4+=e6?1:0; f5+=e0.length+e1.length; f6+=(e4===null)?1:0; f7+=(e5===undefined)?1:0; f8+=Math.floor(e8+v/2); f9+=c9-a9;
    g0+=f0+f1; g1+=g0&7; g2+=arr.indexOf(v)>=0?1:0; g3+=i%2?b2:b3; g4+=d9+d8; if (i===arr.length-1 && n===77) e3={k:"s"}; }
  return [a0+a1+a2+a3+a4+a5+a6+a7+a8+a9,b0+b1+b2+b3+b4+b5+b6+b7+b8+b9,c0+c1+c2+c3+c4+c5+c6+c7+c8+c9,d0,d1,d2,d3,d4,d5,d6,d7,d8,d9,f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,g0,g1,g2,g3,g4].join(",");
}
var arr=[]; for (var i=0;i<40;i++) arr.push(i*3%11);
var last=""; for (var r=0;r<400;r++) last=wide(r, arr); log.push(last); log.push(wide(77, arr)); log.push(wide(78, arr)); log.push(wide(2.5, [1,2,"3"]));
function rec(n){ var a=n,b=n,c=n,d=n,e=n,f=n,g=n,h=n,i=n,j=n,k=n,l=n,m=n,o=n,p=n,q=n,r=n,s=n,t=n,u=n,v=n,w=n,x=n,y=n,z=n,aa=n,ab=n,ac=n,ad=n,ae=n,af=n,ag=n,ah=n,ai=n,aj=n,ak=n,al=n,am=n,an=n,ao=n,ap=n,aq=n,ar=n,as=n,at=n,au=n,av=n,aw=n,ax=n,ay=n,az=n,ba=n; return n<=0?0:a+rec(n-1)+ba-az }
var t=0; for (var r=0;r<300;r++) t+=rec(20); log.push(t);
log.join("|")
