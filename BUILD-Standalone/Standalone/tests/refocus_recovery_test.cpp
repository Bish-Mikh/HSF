#include "../src/refocus_recovery.h"
#include <cstdio>

int main() {
  unsigned failures=0;
  const auto check=[&](bool ok,const char* label) {
    if (!ok) {++failures;std::printf("FAIL %s\n",label);}
  };
  hsf::fractional::RefocusRecovery recovery;
  recovery.Context(1,2);
  recovery.Observe(138,144,41.4,137.0,3.31,1000,false);
  recovery.Observe(138,144,41.8,137.5,3.29,3000,false);
  check(recovery.Reference()==41.8,"healthy samples establish a baseline");
  recovery.Observe(138,144,34.5,138.0,4.0,5000,true);
  recovery.Observe(138,144,34.5,138.0,4.0,7000,true);
  check(recovery.Reference()==41.8,"integer lock in continuous play retains the independent baseline");
  recovery.Interrupt();
  check(recovery.FreshReference(144,8000)==41.8,"interruption preserves the measured reference");
  recovery.Observe(138,144,34.5,115.4,3.34,9000,false);
  check(recovery.Reference()==41.8,"underdelivery cannot replace the baseline");
  recovery.Observe(138,144,38.6,137.6,3.57,11000,false);
  recovery.Observe(138,144,38.5,137.3,3.56,13000,false);
  check(recovery.Reference()==38.5,"stable fractional operation learns the new workload");
  recovery.Interrupt();
  check(recovery.FreshReference(120,14000)==0,"a different density cannot reuse the reference");
  check(recovery.FreshReference(144,140000)==0,"an expired reference cannot reuse the reference");
  recovery.Context(1,3);
  check(recovery.Reference()==0,"a different display clears the baseline");
  std::printf("%u failures\n",failures);
  return failures ? 1 : 0;
}
