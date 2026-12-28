#include "../src/sub2_history.h"
#include <cassert>
#include <cstdio>

namespace hsf::sub2 {
void RegisterPresentIdentity() {}
void UnregisterPresentIdentity() {}
bool CapturePresentIdentity() { return false; }
void MarkRealPresent(uint64_t, uint64_t) {}
}  // namespace hsf::sub2

namespace {
uint32_t g_last_timing = 0;
uint8_t g_last_max = 0;
uint64_t g_last_slots = 0;
uint64_t g_calls = 0;

uint64_t FakeSetPacer(void* owner, uint32_t timing, uint8_t maximum, uint64_t slots) {
  (void)owner;
  g_last_timing = timing;
  g_last_max = maximum;
  g_last_slots = slots;
  ++g_calls;
  return 1234;
}
}  // namespace

int main() {
  using namespace hsf::sub2;
  detail::set_pacer = FakeSetPacer;
  int dummy = 0;

  // 1. Clamp disabled: passes through unchanged.
  SetDfgMaxClamp(false);
  assert(!DfgMaxClampActive());
  auto ret = detail::Announce(&dummy, 144, 6, 4);
  assert(ret == 1234 && g_calls == 1 && g_last_timing == 144 && g_last_max == 6 && g_last_slots == 4);

  // 2. Clamp enabled with Dynamic parameters (timing>0, max>1): clamps max to 1, preserves timing & slots.
  SetDfgMaxClamp(true);
  assert(DfgMaxClampActive());
  ret = detail::Announce(&dummy, 144, 6, 4);
  assert(ret == 1234 && g_last_timing == 144 && g_last_max == 1 && g_last_slots == 4);

  // 3. Zero target (timing == 0): must pass through max unchanged (do not alter reset/off).
  detail::Announce(&dummy, 0, 6, 1);
  assert(g_last_timing == 0 && g_last_max == 6 && g_last_slots == 1);

  // 4. Max <= 1 (0 or 1): must pass through max unchanged and not count as clamped.
  const auto before_max1 = ReadAnnounceTelemetry();
  detail::Announce(&dummy, 144, 0, 1);
  assert(g_last_timing == 144 && g_last_max == 0 && g_last_slots == 1);
  detail::Announce(&dummy, 144, 1, 2);
  assert(g_last_timing == 144 && g_last_max == 1 && g_last_slots == 2);
  const auto after_max1 = ReadAnnounceTelemetry();
  assert(after_max1.clamped == before_max1.clamped);
  assert(after_max1.total == before_max1.total + 2);

  // 5. Sub-2x announce_skip + clamp: slots 2 -> 1 AND max 6 -> 1, telemetry records slots=1, max 6->1.
  detail::announce_skip = true;
  detail::Announce(&dummy, 144, 6, 2);
  assert(!detail::announce_skip);
  assert(g_last_timing == 144 && g_last_max == 1 && g_last_slots == 1);
  const auto t = ReadAnnounceTelemetry();
  assert(t.last_target == 144 && t.last_orig_max == 6 && t.last_sent_max == 1 && t.last_slots == 1);
  assert(t.clamped == 2);
  assert(t.total == 6);

  // 6. Stop(false) disables clamp.
  Stop(false, nullptr);
  assert(!DfgMaxClampActive());
  detail::Announce(&dummy, 144, 6, 3);
  assert(g_last_max == 6 && g_last_slots == 3);

  std::puts("7 dfg_clamp assertions passed");
  return 0;
}
