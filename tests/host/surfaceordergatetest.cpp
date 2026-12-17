// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../../gpu/host/surface_order_gate.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
      ++g_failures;                                                              \
    }                                                                            \
  } while (0)

constexpr uint32_t kShift = 32;
constexpr uint64_t kSpan = 0x4000;
constexpr uint64_t kWritersAt = 32;  // matches sizeof(RgfxSurfaceHeader)

uint64_t queue_id(uint32_t context, uint32_t local) {
  return (static_cast<uint64_t>(context) << kShift) | local;
}

void write_slot(uint8_t* block, uint64_t writers_offset, size_t slot, uint64_t q, uint64_t seq) {
  uint8_t* p = block + writers_offset + slot * idroid::kSurfaceWriterSlotBytes;
  memcpy(p, &q, sizeof q);
  memcpy(p + sizeof q, &seq, sizeof seq);
}

void test_bypass_when_surface_order_covers_all_writers() {
  alignas(8) uint8_t block[kSpan] = {};
  const uint64_t q1 = queue_id(1, 1);
  const uint64_t q3 = queue_id(3, 2);
  write_slot(block, kWritersAt, 0, q1, 12);
  write_slot(block, kWritersAt, 1, q3, 7);

  // Reader is context 2; recorded writes include exact match, older seqno on q1, and same-context.
  const idroid::SurfaceWriterList writes = {
      {q1, 10},
      {q1, 12},
      {q3, 7},
      {queue_id(2, 1), 99},
  };
  const auto uncovered = idroid::uncovered_surface_writers(
      true, true, kWritersAt, kSpan, block, 2, kShift, writes);
  CHECK(uncovered.empty());
}

void test_fallback_when_surface_order_disabled() {
  alignas(8) uint8_t block[kSpan] = {};
  const uint64_t q1 = queue_id(1, 1);
  write_slot(block, kWritersAt, 0, q1, 5);

  const idroid::SurfaceWriterList writes = {{q1, 5}, {queue_id(2, 1), 3}};
  const auto uncovered = idroid::uncovered_surface_writers(
      false, true, kWritersAt, kSpan, block, 2, kShift, writes);
  CHECK(uncovered.size() == 1);
  CHECK(uncovered[0] == std::make_pair(q1, uint64_t{5}));
}

void test_fallback_when_reader_does_not_hold_shared_block() {
  alignas(8) uint8_t block[kSpan] = {};
  const uint64_t q1 = queue_id(1, 1);
  write_slot(block, kWritersAt, 0, q1, 5);

  const idroid::SurfaceWriterList writes = {{q1, 5}};
  const auto uncovered = idroid::uncovered_surface_writers(
      true, false, kWritersAt, kSpan, block, 2, kShift, writes);
  CHECK(uncovered.size() == 1);
  CHECK(uncovered[0] == std::make_pair(q1, uint64_t{5}));
}

void test_fallback_on_invalid_writers_offset() {
  alignas(8) uint8_t block[kSpan] = {};
  const uint64_t q1 = queue_id(1, 1);
  write_slot(block, kWritersAt, 0, q1, 5);
  const idroid::SurfaceWriterList writes = {{q1, 5}};

  // Sentinel RGFX_SURFACE_NO_WRITERS
  CHECK(idroid::uncovered_surface_writers(true, true, idroid::kSurfaceNoWritersOffset, kSpan,
                                          block, 2, kShift, writes)
            .size() == 1);
  // Misaligned offset
  CHECK(idroid::uncovered_surface_writers(true, true, kWritersAt + 4, kSpan, block, 2, kShift,
                                          writes)
            .size() == 1);
  // Out of bounds
  CHECK(idroid::uncovered_surface_writers(true, true, kSpan - 32, kSpan, block, 2, kShift, writes)
            .size() == 1);
  // Null block memory
  CHECK(idroid::uncovered_surface_writers(true, true, kWritersAt, kSpan, nullptr, 2, kShift,
                                          writes)
            .size() == 1);
}

void test_partial_fallback_on_slot_overflow_or_newer_seqno() {
  alignas(8) uint8_t block[kSpan] = {};
  const uint64_t q1 = queue_id(1, 1);
  const uint64_t q3 = queue_id(3, 1);
  const uint64_t q4 = queue_id(4, 1);
  // q1 published seqno 5, q3 published seqno 8, q4 missing (slot overflow or cleared).
  write_slot(block, kWritersAt, 0, q1, 5);
  write_slot(block, kWritersAt, 1, q3, 8);
  write_slot(block, kWritersAt, 2, 0, 99);   // zero queue ignored
  write_slot(block, kWritersAt, 3, q4, 0);   // zero seqno ignored

  const idroid::SurfaceWriterList writes = {
      {q1, 5},  // covered
      {q1, 6},  // newer than published seqno 5 -> uncovered
      {q3, 8},  // covered
      {q4, 2},  // missing -> uncovered
  };
  const auto uncovered = idroid::uncovered_surface_writers(
      true, true, kWritersAt, kSpan, block, 2, kShift, writes);
  CHECK(uncovered.size() == 2);
  CHECK(uncovered[0] == std::make_pair(q1, uint64_t{6}));
  CHECK(uncovered[1] == std::make_pair(q4, uint64_t{2}));
}

void test_prune_context_surface_writes() {
  idroid::SurfaceWriterList writes = {
      {queue_id(1, 1), 10},
      {queue_id(2, 1), 20},
      {queue_id(1, 2), 30},
      {queue_id(3, 1), 40},
  };
  idroid::prune_context_surface_writes(writes, 1, kShift);
  CHECK(writes.size() == 2);
  CHECK(writes[0] == std::make_pair(queue_id(2, 1), uint64_t{20}));
  CHECK(writes[1] == std::make_pair(queue_id(3, 1), uint64_t{40}));
}

void test_format_surface_writer_waits() {
  CHECK(idroid::format_surface_writer_waits(0, 0).empty());
  CHECK(idroid::format_surface_writer_waits(3, 12500) == "; surface writer waits 3x12.5ms");
  CHECK(idroid::format_surface_writer_waits(1, 0) == "; surface writer waits 1x0.0ms");
}

}  // namespace

int main() {
  test_bypass_when_surface_order_covers_all_writers();
  test_fallback_when_surface_order_disabled();
  test_fallback_when_reader_does_not_hold_shared_block();
  test_fallback_on_invalid_writers_offset();
  test_partial_fallback_on_slot_overflow_or_newer_seqno();
  test_prune_context_surface_writes();
  test_format_surface_writer_waits();
  if (g_failures) {
    fprintf(stderr, "surfaceordergatetest: %d failure(s)\n", g_failures);
    return 1;
  }
  printf("surfaceordergatetest: ok\n");
  return 0;
}
