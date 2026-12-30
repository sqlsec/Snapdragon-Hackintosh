/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Loads the plug-in with a fake host while X1EAudio is absent: silent clock, zeroed input, restart when the service appears.
 *   F="-framework CoreAudio -framework CoreFoundation -framework IOKit"
 *   clang -O2 -bundle $F X1EAudioPlugIn.c -o /tmp/p && clang $F test_silent_clock.c -o /tmp/t && /tmp/t /tmp/p
 * For the restart, build the plug-in with the class in X1EAudioAbi.h changed to IOMedia and pass the commands that attach and
 * detach a disk image: /tmp/t /tmp/p '<attach>' '<detach>' */
#include <stdlib.h>
#include <CoreAudio/AudioServerPlugIn.h>
#include <mach/mach_time.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static volatile int changes;
static OSStatus chg(AudioServerPlugInHostRef h, AudioObjectID o, UInt64 a, void *i){(void)h;(void)a;(void)i;if(o==2)changes++;return 0;}
static OSStatus pc(AudioServerPlugInHostRef h, AudioObjectID o, UInt32 n, const AudioObjectPropertyAddress*a){(void)h;(void)o;(void)n;(void)a;return 0;}
static AudioServerPlugInHostInterface H={.PropertiesChanged=pc,.RequestDeviceConfigurationChange=chg};
static int bad; 
#define CK(c) do{int _r=(c);printf("%s %s\n",_r?"ok  ":"FAIL",#c);if(!_r)bad++;}while(0)
int main(int n,char**v){
  void*(*mk)(CFAllocatorRef,CFUUIDRef)=dlsym(dlopen(v[1],RTLD_NOW),"X1EAudio_Create");
  AudioServerPlugInDriverRef d=mk(NULL,kAudioServerPlugInTypeUUID);
  mach_timebase_info_data_t tb;mach_timebase_info(&tb);double ns=(double)tb.numer/tb.denom;
  CK((*d)->Initialize(d,&H)==0);
  if(n>2){ CK((*d)->StartIO(d,2,1)==0); int b=changes; CK(b==0); system(v[2]); for(int i=0;i<50&&changes==b;i++)usleep(100000); CK(changes>b);
    CK((*d)->StopIO(d,2,1)==0); b=changes; system(v[3]); system(v[2]); sleep(2); CK(changes==b); system(v[3]); return bad; }
  Float64 s;UInt64 h,seed,s0;
  uint64_t t0=mach_absolute_time();
  CK((*d)->StartIO(d,2,1)==0); CK((*d)->StartIO(d,2,2)==0);
  CK((*d)->GetZeroTimeStamp(d,2,1,&s,&h,&s0)==0); CK(s==0&&(h-t0)*ns<5e7);
  UInt64 h0=h; int steps=0; double err=0,last=0;
  for(int i=0;i<450;i++){usleep(10000);(*d)->GetZeroTimeStamp(d,2,1,&s,&h,&seed);
    if(seed!=s0||h>mach_absolute_time())bad++; if(s!=last){steps++;last=s;}
    double e=(h-h0)*ns-s/48000*1e9; if(e<0)e=-e; if(e>err)err=e;}
  printf("steps=%d last=%.0f err_ns=%.0f\n",steps,last,err); double el=(mach_absolute_time()-h0)*ns/1e9; int want=(int)(el*48000/65536); printf("elapsed=%.3fs want=%d\n",el,want); CK(steps==want&&last==want*65536.0&&err<1000);
  float buf[1024];for(int i=0;i<1024;i++)buf[i]=.5f; AudioServerPlugInIOCycleInfo ci;memset(&ci,0,sizeof ci);
  CK((*d)->DoIOOperation(d,2,3,1,'rite',512,&ci,buf,0)==0);
  CK((*d)->DoIOOperation(d,2,4,1,kAudioServerPlugInIOOperationReadInput,512,&ci,buf,0)==0);
  int z=1;for(int i=0;i<1024;i++)if(buf[i]!=0)z=0; CK(z);
  CK((*d)->StopIO(d,2,1)==0);CK((*d)->GetZeroTimeStamp(d,2,2,&s,&h,&seed)==0);CK((*d)->StopIO(d,2,2)==0);
  CK((*d)->StartIO(d,2,1)==0);CK((*d)->GetZeroTimeStamp(d,2,1,&s,&h,&seed)==0&&seed==s0+1&&s==0);CK((*d)->StopIO(d,2,1)==0);
  printf("bad=%d\n",bad);return bad;}
