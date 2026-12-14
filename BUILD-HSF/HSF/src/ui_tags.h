#pragma once

#include <sl.h>

#include <array>
#include <cstdint>
#include <mutex>

namespace hsf::ui_tags {

enum class Match { None, TaggedPair, MatchingExtent };

class Tracker {
 public:
  Match Observe(uint32_t frame, uint32_t viewport, const sl::ResourceTag* tags, uint32_t count,
                bool command, uint64_t now_ms) {
    if (!tags || viewport == UINT32_MAX) return Match::None;
    std::array<Buffer, 3> incoming{};
    unsigned changed = 0;
    for (uint32_t i = 0; i < count; ++i) {
      const auto& tag = tags[i];
      const int slot = tag.type == sl::kBufferTypeHUDLessColor ? 0 :
                       tag.type == sl::kBufferTypeUIAlpha ? 1 :
                       tag.type == sl::kBufferTypeUIColorAndAlpha ? 2 : -1;
      if (slot < 0 || tag.structType != sl::ResourceTag::s_structType ||
          tag.structVersion != sl::kStructVersion1) continue;
      changed |= 1u << slot;
      incoming[slot] = {};
      auto* resource = tag.resource;
      const bool until_present = tag.lifecycle == sl::eValidUntilPresent ||
          (tag.lifecycle == sl::eOnlyValidNow && command);
      if (!resource || !until_present || resource->type != sl::ResourceType::eTex2d ||
          resource->structType != sl::Resource::s_structType ||
          resource->structVersion != sl::kStructVersion1 || !resource->native) continue;
      // A subrect is only usable when both descriptions agree. Never dereference
      // a native handle or reuse a resource supplied by a different frame.
      auto extent = tag.extent;
      if (!extent.width && !extent.height && !extent.top && !extent.left) {
        extent.width = resource->width;
        extent.height = resource->height;
      }
      incoming[slot] = {resource->native, extent, now_ms};
    }
    if (!changed) return Match::None;
    if (frame == UINT32_MAX) return Pair(incoming, now_ms); // Legacy tags are only matched within one successful call.
    const std::lock_guard guard(lock_);
    auto& entry = entries_[Index(frame, viewport)];
    if (entry.frame != frame || entry.viewport != viewport) entry = {frame, viewport, {}};
    for (unsigned i = 0; i < incoming.size(); ++i)
      if (changed & (1u << i)) entry.buffers[i] = incoming[i];
    return Pair(entry.buffers, now_ms);
  }

  bool GameOwnsHudless(uint32_t frame, uint32_t viewport, uint64_t now_ms) {
    if (frame == UINT32_MAX || viewport == UINT32_MAX) return false;
    const std::lock_guard guard(lock_);
    const auto& entry = entries_[Index(frame, viewport)];
    return entry.frame == frame && entry.viewport == viewport && Fresh(entry.buffers[0], now_ms);
  }

 private:
  struct Buffer { const void* native = nullptr; sl::Extent extent{}; uint64_t stamp = 0; };
  struct Entry { uint32_t frame = UINT32_MAX, viewport = UINT32_MAX; std::array<Buffer, 3> buffers{}; };

  static bool Fresh(const Buffer& buffer, uint64_t now_ms) {
    return buffer.native && now_ms >= buffer.stamp && now_ms - buffer.stamp <= 200;
  }

  static Match Pair(const std::array<Buffer, 3>& b, uint64_t now_ms) {
    const auto& hudless = b[0];
    const auto& ui = Fresh(b[1], now_ms) ? b[1] : b[2];
    if (!Fresh(hudless, now_ms) || !Fresh(ui, now_ms) || hudless.native == ui.native) return Match::None;
    const auto& a = hudless.extent;
    const auto& z = ui.extent;
    if (!a.width || !a.height || !z.width || !z.height) return Match::TaggedPair;
    return a.width == z.width && a.height == z.height && a.left == z.left && a.top == z.top ?
        Match::MatchingExtent : Match::None;
  }

  size_t Index(uint32_t frame, uint32_t viewport) const {
    return (frame * 17u + viewport) % entries_.size();
  }

  std::mutex lock_;
  std::array<Entry, 64> entries_{};
};

}  // namespace hsf::ui_tags
