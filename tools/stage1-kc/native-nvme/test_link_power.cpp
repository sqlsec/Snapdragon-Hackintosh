// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "X1ELinkPower.h"
#include <cstdio>
#include <cstring>
#include <vector>
#include <cstdlib>
using namespace linkpower; static int bad=0;
#define CK(c) do{ if(!(c)){bad++; printf("WRONG line %d: %s\n",__LINE__,#c);} }while(0)
struct Dev{ mutable std::vector<uint32_t> w; mutable std::vector<int>* log; int who; uint32_t roMask=0;
  Dev(int k,std::vector<int>*l):w(0x400),log(l),who(k){}
  uint32_t r32(uint32_t o)const{CK(o%4==0&&o<0x1000);return w[o/4];}
  void w32(uint32_t o,uint32_t v)const{CK(o%4==0&&o<0x1000); if(o==0x80){CK(!(v>>16)); log->push_back(who*10+(v&3)); w[o/4]=(w[o/4]&0xffff0000u)|((v&0xffff)&~roMask);} else {log->push_back(who*10+9); w[o/4]=v;}} };
static void mk(Dev&d,bool l1,uint32_t sub){ d.w[0]=0x12342646; d.w[1]=0x00100006; d.w[0x34/4]=0x40; d.w[0x40/4]=0x7001; d.w[0x70/4]=0x10; d.w[0x7c/4]=l1?0xc00:0x400; d.w[0x80/4]=0x10430040; d.w[0x100/4]=0x15010001; d.w[0x150/4]=0x0001001e; d.w[0x158/4]=0x40a00000|sub; }
int main(){
  { std::vector<int> l; Dev rp(1,&l),ep(2,&l),pa(3,&l); mk(rp,1,0xf); mk(ep,1,0xf); pa.w[8]=0x20; Link k;
    CK(k.set(rp,ep,pa,1)==1); CK(l[0]==20&&l[1]==10); CK(l[l.size()-2]==12&&l.back()==22); CK(!(pa.w[8]&0x20)); CK((ep.w[0x158/4]&0xf)==3&&(rp.w[0x158/4]&0xf)==3); CK((ep.w[0x20]&0xffff)==0x42);
    CK(k.deepReady()&&k.set(rp,ep,pa,2)==2); CK((ep.w[0x158/4])==(0x40a00000u|0xf));
    l.clear(); CK(k.set(rp,ep,pa,0)==0); CK(l[0]==20&&l[1]==10&&(pa.w[8]&0x20)); CK((ep.w[0x20]&3)==0); CK(k.set(rp,ep,pa,3)==-1); }
  { std::vector<int> l; Dev rp(1,&l),ep(2,&l),pa(3,&l); mk(rp,1,0xc); mk(ep,1,0x0); Link k; CK(k.set(rp,ep,pa,2)==1); }     // ends disagree: plain L1
  { std::vector<int> l; Dev rp(1,&l),ep(2,&l),pa(3,&l); mk(rp,1,0); mk(ep,0,0); Link k; CK(k.set(rp,ep,pa,1)==-2&&l.empty()); }
  { std::vector<int> l; Dev rp(1,&l),ep(2,&l),pa(3,&l); mk(rp,1,0); mk(ep,1,0); ep.roMask=3; Link k; CK(k.set(rp,ep,pa,1)==-4&&(rp.w[0x20]&3)==0); }
  { std::vector<int> l; Dev rp(1,&l),ep(2,&l),pa(3,&l); mk(rp,1,0); ep.w.assign(0x400,0xffffffff); Link k; CK(k.set(rp,ep,pa,1)==-1&&l.empty()); }
  { uint8_t id[4096]={}; uint64_t t[32]; CK(apstTable(id,t,100000)==0); id[263]=4; id[265]=1;
    auto st=[&](int s,bool nop,uint32_t en,uint32_t ex){uint8_t*d=id+2048+32*s; d[3]=nop?2:0; memcpy(d+4,&en,4); memcpy(d+8,&ex,4);};
    st(0,0,0,0);st(1,0,0,0);st(2,0,0,0);st(3,1,5000,10000);st(4,1,20000,45000);
    CK(apstTable(id,t,100000)==2); CK(t[4]==0); CK(t[3]==(4u<<3|3250ull<<8)); CK(t[2]==(3u<<3|750ull<<8)&&t[0]==t[2]&&t[1]==t[2]&&t[5]==0);
    CK(apstTable(id,t,30000)==1&&t[0]==(3u<<3|750ull<<8)&&t[3]==0); }
  printf("link power test: %d wrong\n",bad); return bad!=0; }
