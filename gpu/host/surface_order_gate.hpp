// SPDX-License-Identifier: GPL-3.0-or-later

// Cross-context IOSurface writer coverage check for gpu-host.
//
// When RGFX_FEATURE_SURFACE_ORDER is active on a cached in-place surface block, each writer
// publishes its (queue_obj_id, seqno) into the shared block's RgfxSurfaceWriters slots before
// recording kRgfxAccelMethodSurfaceWrites, and importing contexts read those slots in
// rgfxIOSurfaceNameOrder to emit RGFX_OP_SURFACE_ORDER Vulkan timeline semaphore waits.
//
// On a read-only RGFX_CMD_TEXTURE_FROM_IOSURFACE import, gpu-host only needs to block on the
// CPU in wait_for_surface_writers for cross-context writers not covered by those published
// shared-block slots (for example when SURFACE_ORDER is disabled, the reader did not map the
// shared block, writers_offset is absent/invalid, or writer slots overflowed).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace idroid {

// Wire layout constants matching reims_graphics_wire.h (verified by static_assert in gpu-host.cpp).
constexpr size_t kSurfaceWriterSlots = 4;
constexpr size_t kSurfaceWriterSlotBytes = 16;  // { uint64_t queue_obj_id; uint64_t seqno; }
constexpr size_t kSurfaceWritersBytes = kSurfaceWriterSlots * kSurfaceWriterSlotBytes;
constexpr uint64_t kSurfaceNoWritersOffset = ~uint64_t{0};

using SurfaceWriterList = std::vector<std::pair<uint64_t, uint64_t>>;

// Reads the guest's lock-free RgfxSurfaceWriters record from `writers_mem` using the wire
// acquire protocol (queue, seqno, queue again; torn or zero slots read as empty).
inline size_t read_published_surface_writers(
    const volatile uint8_t* writers_mem,
    std::array<std::pair<uint64_t, uint64_t>, kSurfaceWriterSlots>* out) {
  if (!writers_mem || !out) return 0;
  size_t count = 0;
  for (size_t i = 0; i < kSurfaceWriterSlots; ++i) {
    const volatile uint8_t* slot = writers_mem + i * kSurfaceWriterSlotBytes;
    const auto* queue_ptr = reinterpret_cast<const volatile uint64_t*>(slot);
    const auto* seqno_ptr = reinterpret_cast<const volatile uint64_t*>(slot + sizeof(uint64_t));
    const uint64_t queue = __atomic_load_n(queue_ptr, __ATOMIC_ACQUIRE);
    if (queue == 0) continue;
    const uint64_t seqno = __atomic_load_n(seqno_ptr, __ATOMIC_ACQUIRE);
    if (seqno == 0) continue;
    if (__atomic_load_n(queue_ptr, __ATOMIC_ACQUIRE) != queue) continue;
    (*out)[count++] = {queue, seqno};
  }
  return count;
}

// Returns the cross-context writers from `recorded_writes` that are NOT covered by GPU-side
// SURFACE_ORDER on the shared surface block and therefore require the CPU fallback wait.
inline SurfaceWriterList uncovered_surface_writers(
    bool surface_order_active, bool reader_holds_shared_block, uint64_t writers_offset,
    uint64_t block_span, const volatile uint8_t* block_mem, uint32_t reader_context,
    uint32_t context_shift, const SurfaceWriterList& recorded_writes) {
  SurfaceWriterList cross_context;
  for (const auto& w : recorded_writes) {
    if ((w.first >> context_shift) != reader_context) cross_context.push_back(w);
  }
  if (cross_context.empty()) return cross_context;

  const bool valid_writers_slice =
      surface_order_active && reader_holds_shared_block && block_mem != nullptr &&
      writers_offset != kSurfaceNoWritersOffset && (writers_offset % 8) == 0 &&
      writers_offset <= block_span && (block_span - writers_offset) >= kSurfaceWritersBytes;
  if (!valid_writers_slice) return cross_context;

  std::array<std::pair<uint64_t, uint64_t>, kSurfaceWriterSlots> published = {};
  const size_t published_count =
      read_published_surface_writers(block_mem + writers_offset, &published);

  SurfaceWriterList uncovered;
  for (const auto& w : cross_context) {
    bool covered = false;
    for (size_t i = 0; i < published_count; ++i) {
      if (published[i].first == w.first && published[i].second >= w.second) {
        covered = true;
        break;
      }
    }
    if (!covered) uncovered.push_back(w);
  }
  return uncovered;
}

// Removes all recorded write entries belonging to `context` after that context closes.
inline void prune_context_surface_writes(SurfaceWriterList& writes, uint32_t context,
                                         uint32_t context_shift) {
  writes.erase(std::remove_if(writes.begin(), writes.end(),
                              [context, context_shift](const auto& w) {
                                return (w.first >> context_shift) == context;
                              }),
               writes.end());
}

// Formats the dedicated gpu-host.log counter segment for fallback wait_for_surface_writers calls.
inline std::string format_surface_writer_waits(uint64_t count, uint64_t micros) {
  if (count == 0) return {};
  char text[80];
  snprintf(text, sizeof text, "; surface writer waits %llux%.1fms",
           static_cast<unsigned long long>(count), micros / 1e3);
  return std::string(text);
}

}  // namespace idroid
