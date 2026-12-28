#include "../src/overlay_integer_meter.h"
#include <cassert>
#include <cwchar>
#include <cstdio>
using namespace hsf::fractional;
int main() {
  OverlayIntegerMeter m;
  int a=0,b=0;
  assert(std::wcscmp(kOverlayIntegerMapping,L"Local\\NativeFractionalDLSSG.Verified.v3.%lu")==0);
  auto x=m.Observe(&a,0,0,100,2,true); assert(x.publish && !x.payload);
  x=m.Observe(&a,20,20,400,2,true); assert(!x.publish);
  x=m.Observe(&a,30,30,600,2,true); assert(x.publish && !x.payload);
  x=m.Observe(&a,60,60,1100,2,true); assert(x.publish && x.payload==((600ull<<16)|200));
  x=m.Observe(&a,90,90,1600,2,true); assert(x.publish && x.payload==((600ull<<16)|200));
  x=m.Observe(&a,120,150,2100,3,true); assert(x.publish && !x.payload);
  x=m.Observe(&a,150,210,2600,3,true); assert(x.publish && x.payload==((600ull<<16)|300));
  x=m.Observe(&a,180,255,3100,2.5f,true); assert(x.publish && !x.payload);
  x=m.Observe(&a,210,285,3600,2,true); assert(x.publish && !x.payload);
  x=m.Observe(&a,240,315,4100,2,true); assert(x.publish && x.payload);
  x=m.Observe(&b,240,315,4200,2,true); assert(x.publish && !x.payload);
  x=m.Observe(&b,270,345,4700,2,true); assert(x.publish && !x.payload);
  x=m.Observe(&b,300,375,5200,2,true); assert(x.publish && x.payload);
  x=m.Observe(&b,330,405,5700,2,false); assert(x.publish && !x.payload);
  x=m.Observe(&b,360,435,6200,2,true); assert(x.publish && !x.payload);
  x=m.Observe(&b,390,465,9200,2,true); assert(x.publish && !x.payload);
  x=m.Observe(&b,1,1,9700,2,true); assert(x.publish && !x.payload);
  x=m.Observe(nullptr,2,2,10200,2,true); assert(x.publish && !x.payload);
  std::puts("19 overlay assertions passed");
}
