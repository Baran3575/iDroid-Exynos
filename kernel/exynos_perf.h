// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Exynos / ARM DynamIQ CPU performance-level and cache topology probe.
//
// Reads Linux sysfs cpufreq policies, cpu_capacity, and cache descriptors (with safe defaults when
// SELinux hides sysfs) so Darwin sysctl(3) reports accurate hw.nperflevels, hw.perflevel0.*, and
// hw.perflevel1.* counts on heterogeneous SoCs (e.g. Exynos 2400 1+2+3+4 -> 6P + 4E).

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>

namespace exynos_perf {

constexpr int kMaxCpus = 64;

struct CpuTopology {
  int total_cpus = 1;
  int nperflevels = 1;
  int perf0_cpus = 1;
  int perf1_cpus = 0;
  int perf0_l2_cpus = 1;
  int perf1_l2_cpus = 0;
  int64_t cacheline_bytes = 128;
  int64_t l1i_bytes = 131072;
  int64_t l1d_bytes = 65536;
  int64_t l2_bytes = 4194304;
};

namespace detail {

inline bool read_file_buf(const char* path, char* buf, size_t cap) {
  FILE* f = fopen(path, "r");
  if (!f) return false;
  size_t n = fread(buf, 1, cap - 1, f);
  fclose(f);
  buf[n] = '\0';
  return n > 0;
}

inline int64_t read_int64(const char* path, int64_t fallback = -1) {
  char buf[64];
  if (!read_file_buf(path, buf, sizeof buf)) return fallback;
  char* end = nullptr;
  long long v = strtoll(buf, &end, 10);
  return end != buf ? static_cast<int64_t>(v) : fallback;
}

inline int64_t parse_size_bytes(const char* s) {
  char* end = nullptr;
  long long v = strtoll(s, &end, 10);
  if (end == s || v <= 0) return -1;
  if (*end == 'K' || *end == 'k') return static_cast<int64_t>(v) * 1024;
  if (*end == 'M' || *end == 'm') return static_cast<int64_t>(v) * 1024 * 1024;
  return static_cast<int64_t>(v);
}

// Parses a Linux CPU list ("0-3,5,7-8") into mask[0..kMaxCpus-1], returning count of marked CPUs.
inline int parse_cpu_list(const char* s, bool* mask, int max_cpus) {
  int count = 0;
  const char* p = s;
  while (*p) {
    while (*p && !isdigit(static_cast<unsigned char>(*p))) ++p;
    if (!*p) break;
    char* end = nullptr;
    long lo = strtol(p, &end, 10);
    long hi = lo;
    if (*end == '-') {
      char* end2 = nullptr;
      hi = strtol(end + 1, &end2, 10);
      end = end2;
    }
    if (lo < 0) lo = 0;
    if (hi >= max_cpus) hi = max_cpus - 1;
    for (long c = lo; c <= hi; ++c) {
      if (!mask[c]) {
        mask[c] = true;
        ++count;
      }
    }
    p = end;
  }
  return count;
}

inline int parse_cpu_space_list(const char* s, bool* mask, int max_cpus) {
  int count = 0;
  const char* p = s;
  while (*p) {
    while (*p && !isdigit(static_cast<unsigned char>(*p))) ++p;
    if (!*p) break;
    char* end = nullptr;
    long c = strtol(p, &end, 10);
    if (c >= 0 && c < max_cpus && !mask[c]) {
      mask[c] = true;
      ++count;
    }
    p = end;
  }
  return count;
}

}  // namespace detail

inline CpuTopology probe_at(const char* sys_cpu_root, int fallback_ncpu) {
  CpuTopology out{};
  const int ncpu = std::clamp(fallback_ncpu, 1, kMaxCpus);
  out.total_cpus = ncpu;
  out.perf0_cpus = ncpu;
  out.perf0_l2_cpus = std::min(ncpu, 4);

  int64_t score[kMaxCpus] = {};
  bool present[kMaxCpus] = {};

  char path[256];
  char buf[256];

  // 1. Prefer cpufreq policy max frequencies (accurate across all 3/4-cluster Exynos layouts).
  snprintf(path, sizeof path, "%s/cpufreq", sys_cpu_root);
  if (DIR* d = opendir(path)) {
    while (dirent* e = readdir(d)) {
      if (strncmp(e->d_name, "policy", 6) != 0) continue;
      snprintf(path, sizeof path, "%s/cpufreq/%s/cpuinfo_max_freq", sys_cpu_root, e->d_name);
      int64_t max_freq = detail::read_int64(path, -1);
      if (max_freq <= 0) continue;

      bool cpus[kMaxCpus] = {};
      snprintf(path, sizeof path, "%s/cpufreq/%s/related_cpus", sys_cpu_root, e->d_name);
      int count = 0;
      if (detail::read_file_buf(path, buf, sizeof buf)) {
        count = detail::parse_cpu_space_list(buf, cpus, ncpu);
      } else {
        snprintf(path, sizeof path, "%s/cpufreq/%s/affected_cpus", sys_cpu_root, e->d_name);
        if (detail::read_file_buf(path, buf, sizeof buf)) {
          count = detail::parse_cpu_space_list(buf, cpus, ncpu);
        }
      }
      if (count > 0) {
        for (int i = 0; i < ncpu; ++i) {
          if (cpus[i]) {
            present[i] = true;
            if (max_freq > score[i]) score[i] = max_freq;
          }
        }
      }
    }
    closedir(d);
  }

  // 2. Require complete cpufreq coverage of all configured CPUs; if partial or missing, retry
  // all CPUs using cpu_capacity as a consistent scoring source.
  int scored_count = 0;
  for (int i = 0; i < ncpu; ++i) {
    if (present[i] && score[i] > 0) ++scored_count;
  }
  if (scored_count < ncpu) {
    memset(score, 0, sizeof score);
    memset(present, 0, sizeof present);
    scored_count = 0;
    for (int i = 0; i < ncpu; ++i) {
      snprintf(path, sizeof path, "%s/cpu%d/cpu_capacity", sys_cpu_root, i);
      int64_t cap = detail::read_int64(path, -1);
      if (cap > 0) {
        present[i] = true;
        score[i] = cap;
        ++scored_count;
      }
    }
  }

  if (scored_count == ncpu) {
    int64_t min_score = -1;
    int64_t max_score = -1;
    for (int i = 0; i < ncpu; ++i) {
      if (min_score < 0 || score[i] < min_score) min_score = score[i];
      if (max_score < 0 || score[i] > max_score) max_score = score[i];
    }
    if (min_score < max_score) {
      int p0 = 0;
      int p1 = 0;
      for (int i = 0; i < ncpu; ++i) {
        if (score[i] > min_score)
          ++p0;
        else
          ++p1;
      }
      if (p0 > 0 && p1 > 0) {
        out.nperflevels = 2;
        out.perf0_cpus = p0;
        out.perf1_cpus = p1;
        out.perf0_l2_cpus = 1;  // DynamIQ / Exynos 2400+ P-cores have private L2s
        out.perf1_l2_cpus = p1;
      }
    }
  }

  // 3. Probe cache geometry from cpu0 when accessible.
  for (int idx = 0; idx < 6; ++idx) {
    snprintf(path, sizeof path, "%s/cpu0/cache/index%d/level", sys_cpu_root, idx);
    int64_t level = detail::read_int64(path, -1);
    if (level <= 0) break;
    snprintf(path, sizeof path, "%s/cpu0/cache/index%d/type", sys_cpu_root, idx);
    char type_buf[32] = {};
    detail::read_file_buf(path, type_buf, sizeof type_buf);
    snprintf(path, sizeof path, "%s/cpu0/cache/index%d/size", sys_cpu_root, idx);
    int64_t sz = detail::read_file_buf(path, buf, sizeof buf) ? detail::parse_size_bytes(buf) : -1;
    snprintf(path, sizeof path, "%s/cpu0/cache/index%d/coherency_line_size", sys_cpu_root, idx);
    int64_t line = detail::read_int64(path, -1);
    if (line >= 64) out.cacheline_bytes = std::max(out.cacheline_bytes, line);
    if (level == 1 && sz > 0) {
      if (strncmp(type_buf, "Instruction", 11) == 0)
        out.l1i_bytes = sz;
      else if (strncmp(type_buf, "Data", 4) == 0)
        out.l1d_bytes = sz;
    } else if (level == 2 && sz > 0) {
      out.l2_bytes = std::max(out.l2_bytes, sz);
    }
  }

  return out;
}

inline const CpuTopology& topology() {
  static CpuTopology cached{};
  static std::once_flag once;
  std::call_once(once, [] {
    int ncpu = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
    cached = probe_at("/sys/devices/system/cpu", ncpu);
  });
  return cached;
}

}  // namespace exynos_perf
