#include "../src/pacing_policy.h"
#include <cstdio>
#include <limits>
using hsf::fractional::StartupPairGuard;
using hsf::fractional::ReflexCadenceTrial;
using E=ReflexCadenceTrial::Event;
int main() {
  unsigned checks=0, failures=0;
  auto check=[&](bool ok,const char* name){ ++checks; if(!ok) { ++failures; std::printf("FAIL %s\n",name); }};
  StartupPairGuard g;
  check(StartupPairGuard::Eligible(100,59.6),"fractional startup");
  check(StartupPairGuard::Eligible(120,59.6),"near exact pair");
  check(StartupPairGuard::Eligible(165,90),"arbitrary refresh and real rate");
  check(!StartupPairGuard::Eligible(120,30),"real high-density workload");
  check(!StartupPairGuard::Eligible(60,60),"no generation needed");
  check(!StartupPairGuard::Eligible(100,0),"no baseline");
  check(!StartupPairGuard::Eligible(100,std::numeric_limits<double>::quiet_NaN()),"invalid baseline");
  g.Begin(120,59.6,1000);
  check(g.Limit(4,120,1001,true,0,0,0)==2,"bounded initial pair");
  check(g.Limit(4,120,1200,true,30,2,31)==2,"wait-bound collapse");
  check(g.Limit(1.7,120,1300,true,60,2,14)==1.7,"never raises ratio");
  check(g.Limit(4,120,1300,false,30,2,31)==4,"no driver ownership");
  check(g.Limit(4,100,1300,true,30,2,31)==4,"different target");
  check(g.Limit(4,120,6000,true,30,2,31)==4,"bounded expiry");
  g.Begin(100,60,1000);
  check(g.Limit(3,100,1300,true,33,25,5)==3,"real workload pressure releases guard");
  check(g.Limit(3,100,1400,true,33,2,28)==3,"released guard cannot reengage");
  g.Begin(100,60,2000);
  g.Reset(); check(g.Limit(4,100,2001,true,30,2,31)==4,"session reset");
  g.Begin(120,30,2000); check(g.Limit(4,120,2001,true,30,2,31)==4,"normal high ratio preserved");
  using hsf::fractional::InferredDriverCap;
  using hsf::fractional::ExactSubmittedInteger;
  InferredDriverCap cap;
  cap.Observe(110.4,111);
  check(cap.Value()==110 && !cap.RaiseDensity(111,110),"keep old cap on downward density");
  check(cap.RaiseDensity(111,120) && !cap.Value(),"release 111 request feedback before 120 options");
  cap.Observe(138.4,144);
  cap.Observe(138.1,138);
  check(!cap.RaiseDensity(138,144) && cap.Value()==138,"keep independently measured Reflex cap");
  cap.Reset();
  cap.Observe(109.9,114);
  check(!cap.RaiseDensity(110,120) && cap.Value()==109,"keep independent earlier lower cap");
  check(ExactSubmittedInteger(30,30,2)==2 && ExactSubmittedInteger(30,60,3)==3 &&
        ExactSubmittedInteger(30,150,6)==6,"verified paired and high integer submissions");
  check(!ExactSubmittedInteger(30,29,2) && !ExactSubmittedInteger(30,30,2.15f) &&
        !ExactSubmittedInteger(30,0,1) && !ExactSubmittedInteger(0,30,2),"reject incomplete, fractional and idle samples");
  ReflexCadenceTrial r;
  auto sample=[&](float t,float b,float o,int p,int a){return r.Observe(t,b,o,p,a);};
  check(sample(120,60,120,20900,14000)==E::none,"first valid baseline");
  check(sample(120,60,120,20900,14000)==E::started && r.PeriodUs()==16687,"measured period");
  check(sample(120,60,120,20900,14000)==E::none,"wait for fresh observation");
  check(sample(120,60,120,8000,1000)==E::retained,"retain real improvement");
  check(sample(96,60,96,7200,1100)==E::none && r.PeriodUs()==16687,"density change preserves good trial");
  check(sample(96,60,96,7200,1100)==E::none && r.PeriodUs()==16687,"compare current density");
  check(sample(96,60,95,7200,1100)==E::none && r.PeriodUs()==16687,"minor throughput noise");
  check(sample(120,60,110,8000,1000)==E::none && r.PeriodUs()==16687,"transition ignored");
  check(sample(120,60,120,8000,1000)==E::none && r.PeriodUs()==16687,"return to pair");
  check(sample(120,50,100,8000,1000)==E::none && r.PeriodUs()==16687,"one loss tolerated");
  check(sample(120,50,100,8000,1000)==E::restored && !r.PeriodUs(),"sustained loss reverts");
  check(sample(120,60,120,20900,14000)==E::none && !r.PeriodUs(),"no same-target retry");
  sample(87,60,87,21000,14000);
  check(sample(87,60,87,21000,14000)==E::started,"new target requalifies");
  check(sample(75,60,75,21000,14000)==E::restored && !r.PeriodUs(),"pending trial cannot compare different density");
  sample(75,60,75,21000,14000);
  check(sample(75,60,75,21000,14000)==E::started,"new trial");
  for(int i=0;i<4;++i) check(sample(75,60,75,21000,14000)==E::none,"bounded native convergence observation");
  check(sample(75,60,75,21000,14000)==E::restored && !r.PeriodUs(),"no gain restores old policy");
  r.Reset();
  sample(100,60,100,22000,16000); sample(100,60,100,22000,16000);
  check(sample(100,60,100,21800,15700)==E::none,"gradual driver response one");
  check(sample(100,60,100,21500,15400)==E::none,"do not reject gradual driver response too early");
  check(sample(100,60,100,20000,14000)==E::retained,"measured gain accepts");
  r.Reset(); check(!r.PeriodUs(),"off clears override");
  sample(120,60.0144f,120,20500,14000);
  check(sample(120,60.0144f,120,20500,14000)==E::started && r.PeriodUs()==16687,
        "measured pair includes a bounded native phase margin");
  sample(120,60,120,20500,14000);
  check(sample(120,60,120,17000,10000)==E::none,"paired trial waits for the native phase");
  check(sample(120,60,120,17000,1000)==E::retained,"paired trial retains a measured phase and pipeline gain");

  r.Reset();
  check(r.Resume(120,60,16676,21000) && r.PeriodUs()==16676 && !r.RetainedPeriodUs(),
        "focus return retries the same native period");
  check(sample(120,60,120,8000,1000)==E::none,"cached period needs fresh samples");
  check(sample(120,60,120,8000,1000)==E::retained && r.RetainedPeriodUs()==16676,
        "previous period revalidated at the same paired delivery");
  r.Reset();
  check(!r.Resume(90,60,16676,21000),"focus cache cannot start a different cadence");
  check(r.Resume(120,60,16676,21000),"paired resume can start");
  check(sample(120,60,110,8000,1000)==E::none,"focus transient tolerated");
  check(sample(120,60,110,8000,1000)==E::restored && !r.Active(),
        "failed focus resume restores original pacing");
  std::printf("%u checks, %u failures\n",checks,failures);
  return failures?1:0;
}

