#pragma once

#include <cstdint>

namespace hsf::candidate {

struct Stats {
  bool requested = false;
  bool installed = false;
  bool ready = false;
  uint64_t stock_created = 0;
  uint64_t replacement_created = 0;
  uint64_t replacement_dispatches = 0;
  uint64_t failures = 0;
};

// Install the optional clamped Catmull-Rom candidate replacement on the
// verified DLSS-G provider. Disabled is a no-op and leaves the stock path exact.
void Configure(bool enabled, void (*log)(const char*));
bool InstallNative(void (*log)(const char*));
Stats Read();
void Stop(bool exiting, void (*log)(const char*));

}  // namespace hsf::candidate
