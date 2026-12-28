#include <windows.h>
#include <cstdint>

#include <evntrace.h>
#include <TraceLoggingProvider.h>

TRACELOGGING_DEFINE_PROVIDER(g_hsf_real_present_provider, "HSF.RealPresent",
    (0xf076e05a,0x306e,0x47c3,0x94,0x50,0x7c,0xaa,0x38,0x85,0xcc,0x5f));

namespace hsf::sub2 {

void RegisterPresentIdentity() { TraceLoggingRegister(g_hsf_real_present_provider); }
void UnregisterPresentIdentity() { TraceLoggingUnregister(g_hsf_real_present_provider); }
bool CapturePresentIdentity() {
  return TraceLoggingProviderEnabled(g_hsf_real_present_provider, TRACE_LEVEL_INFORMATION, 0);
}
void MarkRealPresent(uint64_t start,uint64_t end) {
  TraceLoggingWrite(g_hsf_real_present_provider,"RealSubmission",
      TraceLoggingLevel(TRACE_LEVEL_INFORMATION),
      TraceLoggingUInt64(start,"StartQpc"), TraceLoggingUInt64(end,"EndQpc"));
}

} // namespace hsf::sub2
