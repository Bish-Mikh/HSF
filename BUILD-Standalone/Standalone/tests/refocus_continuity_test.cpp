#include "../src/native_pacing_evidence.h"
#include "../src/pacing_policy.h"
#include <cstdio>
using namespace hsf::fractional;
int main() {
  unsigned pass=0,fail=0;
  const auto check=[&](bool ok,const char* name){if(ok)++pass;else ++fail;std::printf("%s %s\n",ok?"ok":"FAIL",name);};
  check(NativeIntegerLock(138,34.5,138,28.984,2000,4,38.8),"recorded integer lock agrees with DXGI");
  check(!NativeIntegerLock(138,38.6,137.6,25.9,2000,3,67.5),"recorded fast scene is not an integer lock");
  check(!NativeIntegerLock(138,34.5,123.2,28.984,2000,4,38.8),"underdelivery cannot establish a native lock");
  check(!NativeIntegerLock(138,34.5,138,25.18,2000,4,38.8),"mismatched native cadence cannot establish a lock");
  check(InferredReflexCapApplied(6944,7246,138,true),"recognize the cap applied by this controller");
  check(!InferredReflexCapApplied(6944,7246,138,false),"display or game caps are not inferred feedback");
  check(!InferredReflexCapApplied(6944,16687,138,true),"separate measured Reflex cadence is not cap feedback");
  check(!InferredReflexCapApplied(7246,7246,138,true),"a game-owned matching period is independent");
  std::printf("%u passed, %u failed\n",pass,fail);
  return fail ? 1 : 0;
}

