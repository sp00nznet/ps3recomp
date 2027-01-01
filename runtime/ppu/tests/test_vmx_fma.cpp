#include <stdio.h>
#include <initializer_list>
#include <assert.h>
#include "../ppu_vmx.h"
static unsigned seed=1;
static unsigned bits(){
 seed=1664525*seed+1013904223;return seed;
}
int main(){
 unsigned edge[]={0,1,0x80000000,0x80000001,0x7f800000,0xff800000,0x7fc00001,0xffa00001,0x7f7fffff,0x80800000,0x7fffff,0x800000,0x3f800000,0xbf800000};
 for(int n=0;n<1000000;n++){
  unsigned char mem[100],ref[16];
  unsigned char *a=mem+1,*b=a+19,*c=b+19,*d=mem+61;
  for(auto p:{a,b,c})for(int k=0;k<4;k++)vmx_sw(p,k,n%5?bits():edge[bits()%14]);
  unsigned v=n%2?VMX_NJ:0;
  if(n%4==0)d=a;if(n%4==1)d=b;if(n%4==2)d=c;
  for(int k=0;k<4;k++){
   unsigned x=vmx_flush(vmx_w(a,k),v),y=vmx_flush(vmx_w(b,k),v),z=vmx_flush(vmx_w(c,k),v);
   unsigned w=n%3==0?vmx_fix(vmx_u(vmx_fmaf(vmx_f(x),vmx_f(z),vmx_f(y)))):vmx_vnan2(vmx_u(n%3==1?vmx_f(x)+vmx_f(y):vmx_f(x)-vmx_f(y)),x,y);
   vmx_sw(ref,k,vmx_flush(w,v));
  }
  if(n%3==0)vmx_vmaddfp(d,a,b,c,v);else if(n%3==1)vmx_vaddfp(d,a,b,v);else vmx_vsubfp(d,a,b,v);
  if(memcmp(ref,d,16)){printf("FAIL %d\n",n);return 1;}
 }
 puts("PASS 1000000 VMX vectors");
}
