#pragma once
#include <cstdint>

namespace hsf::sub2 {

// A newer ID in this slot has advanced at least one full ring.
inline bool CanRetire(uint64_t previous, uint64_t next, uint64_t capacity) {
  return next > previous && next - previous >= capacity;
}

struct CompletionPair {
  bool real=false, generated=false;
  struct Result { bool real=false, generated=false, duplicate=false, unexpected=false; };
  Result Observe(bool is_generated, bool skip) {
    if (is_generated) {
      if (generated) return {false,false,true,false};
      generated=true; return {false,true,false,skip};
    }
    if (real) return {false,false,true,false};
    real=true; return {true,false,false,false};
  }
  bool Complete(bool skip) const { return real && (skip || generated); }
};
}
