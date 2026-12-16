// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>

namespace idroid::commpage {
// Maps and fills both commpages. Call after vm::reserve_all().
void install();
// mach_timebase_info: ticks * numer / denom = nanoseconds.
inline constexpr uint64_t kTimebaseNumer = 125, kTimebaseDenom = 3;
inline constexpr uint64_t kFrequency = 24000000;
struct FastTimeScale {
  uint32_t mode = 0;   // 0=slow, 1=24MHz, 2=19.2MHz, 3=fixed-point
  uint32_t shift = 0;  // <= 8
  uint64_t mul = 0;
};
inline constexpr FastTimeScale compute_fast_time_scale(uint64_t host_rate) {
  if (host_rate == 0) return {};
  if (host_rate == kFrequency) return {1, 0, 0};
  if (host_rate == 19200000) return {2, 0, 0};
  uint32_t shift = 0;
  while (shift <= 8 && (__uint128_t{kFrequency} >= (__uint128_t{host_rate} << shift))) ++shift;
  if (shift > 8) return {};
  __uint128_t num = (__uint128_t{kFrequency} << (64 - shift)) + host_rate - 1;
  return {3, shift, static_cast<uint64_t>(num / host_rate)};
}
inline constexpr uint64_t scale_fast_time(uint64_t elapsed, const FastTimeScale& s) {
  return static_cast<uint64_t>((__uint128_t{elapsed << s.shift} * s.mul) >> 64);
}
uint64_t frequency();
uint64_t absolute_time();
void update_fast_time(bool allow);
// Moves the CPU quiescent counter on when its time has come. Called on guest traps (trap.cpp).
void quiescent_tick();
// CNTVCT_EL0 ticks per second. Validate CNTFRQ_EL0 against CLOCK_MONOTONIC_RAW before
// forking, since some hosts return inconsistent values across reads.
uint64_t host_frequency();
uint64_t reported_frequency();  // original register sample for diagnostics
}  // namespace idroid::commpage
