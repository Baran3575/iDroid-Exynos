// SPDX-License-Identifier: GPL-3.0-or-later

#include <assert.h>
#include <errno.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

#include "../../kernel/exynos_perf.h"

namespace {

int rm_entry(const char* path, const struct stat*, int, struct FTW*) {
  return remove(path);
}

void rm_rf(const std::string& dir) {
  nftw(dir.c_str(), rm_entry, 32, FTW_DEPTH | FTW_PHYS);
}

void mkdir_p(const std::string& dir) {
  for (size_t i = 1; i < dir.size(); ++i) {
    if (dir[i] == '/') {
      std::string sub = dir.substr(0, i);
      mkdir(sub.c_str(), 0755);
    }
  }
  mkdir(dir.c_str(), 0755);
}

void write_text(const std::string& path, const char* text) {
  size_t slash = path.rfind('/');
  if (slash != std::string::npos) mkdir_p(path.substr(0, slash));
  FILE* f = fopen(path.c_str(), "w");
  assert(f != nullptr);
  fputs(text, f);
  fclose(f);
}

std::string make_temp_dir() {
  const char* base = getenv("TMPDIR");
  if (!base || !*base) base = "/data/local/tmp";
  if (access(base, W_OK) != 0) base = "/tmp";
  std::string tmpl = std::string(base) + "/exynosperftest-XXXXXX";
  char* dir = mkdtemp(tmpl.data());
  assert(dir != nullptr);
  return std::string(dir);
}

void test_exynos_2400_four_clusters() {
  std::string root = make_temp_dir();
  // Exynos 2400: 4x A520 (0-3 @ 1.96 GHz) + 3x A720 (4-6 @ 2.60 GHz)
  //            + 2x A720 (7-8 @ 2.90 GHz) + 1x X4 (9 @ 3.21 GHz) -> 6 P + 4 E.
  write_text(root + "/cpufreq/policy0/cpuinfo_max_freq", "1958000\n");
  write_text(root + "/cpufreq/policy0/related_cpus", "0 1 2 3\n");
  write_text(root + "/cpufreq/policy4/cpuinfo_max_freq", "2592000\n");
  write_text(root + "/cpufreq/policy4/related_cpus", "4 5 6\n");
  write_text(root + "/cpufreq/policy7/cpuinfo_max_freq", "2900000\n");
  write_text(root + "/cpufreq/policy7/related_cpus", "7 8\n");
  write_text(root + "/cpufreq/policy9/cpuinfo_max_freq", "3210000\n");
  write_text(root + "/cpufreq/policy9/related_cpus", "9\n");

  write_text(root + "/cpu0/cache/index0/level", "1\n");
  write_text(root + "/cpu0/cache/index0/type", "Data\n");
  write_text(root + "/cpu0/cache/index0/size", "64K\n");
  write_text(root + "/cpu0/cache/index0/coherency_line_size", "64\n");
  write_text(root + "/cpu0/cache/index1/level", "1\n");
  write_text(root + "/cpu0/cache/index1/type", "Instruction\n");
  write_text(root + "/cpu0/cache/index1/size", "64K\n");
  write_text(root + "/cpu0/cache/index1/coherency_line_size", "64\n");
  write_text(root + "/cpu0/cache/index2/level", "2\n");
  write_text(root + "/cpu0/cache/index2/type", "Unified\n");
  write_text(root + "/cpu0/cache/index2/size", "512K\n");
  write_text(root + "/cpu0/cache/index2/coherency_line_size", "64\n");

  auto t = exynos_perf::probe_at(root.c_str(), 10);
  assert(t.total_cpus == 10);
  assert(t.nperflevels == 2);
  assert(t.perf0_cpus == 6);
  assert(t.perf1_cpus == 4);
  assert(t.perf0_l2_cpus == 1);
  assert(t.perf1_l2_cpus == 4);
  assert(t.l1d_bytes == 65536);
  assert(t.l1i_bytes == 65536);
  assert(t.cacheline_bytes == 128);
  rm_rf(root);
}

void test_capacity_fallback() {
  std::string root = make_temp_dir();
  for (int i = 0; i < 4; ++i)
    write_text(root + "/cpu" + std::to_string(i) + "/cpu_capacity", "400\n");
  for (int i = 4; i < 8; ++i)
    write_text(root + "/cpu" + std::to_string(i) + "/cpu_capacity", "1024\n");

  auto t = exynos_perf::probe_at(root.c_str(), 8);
  assert(t.total_cpus == 8);
  assert(t.nperflevels == 2);
  assert(t.perf0_cpus == 4);
  assert(t.perf1_cpus == 4);
  rm_rf(root);
}

void test_homogeneous_and_missing_fallback() {
  std::string root = make_temp_dir();
  write_text(root + "/cpufreq/policy0/cpuinfo_max_freq", "2400000\n");
  write_text(root + "/cpufreq/policy0/affected_cpus", "0 1 2 3 4 5 6 7\n");

  auto t = exynos_perf::probe_at(root.c_str(), 8);
  assert(t.nperflevels == 1);
  assert(t.perf0_cpus == 8);
  assert(t.perf1_cpus == 0);
  rm_rf(root);

  auto missing = exynos_perf::probe_at("/nonexistent/sys/cpu/path", 6);
  assert(missing.nperflevels == 1);
  assert(missing.perf0_cpus == 6);
  assert(missing.perf1_cpus == 0);
}

void test_partial_policy_coverage() {
  // 8-core 4+3+1 where middle policy is unreadable: must retry cpu_capacity for all 8 CPUs
  // rather than dropping the middle 3 CPUs (5 != 8).
  std::string root = make_temp_dir();
  write_text(root + "/cpufreq/policy0/cpuinfo_max_freq", "1800000\n");
  write_text(root + "/cpufreq/policy0/related_cpus", "0 1 2 3\n");
  write_text(root + "/cpufreq/policy7/cpuinfo_max_freq", "3000000\n");
  write_text(root + "/cpufreq/policy7/related_cpus", "7\n");
  for (int i = 0; i < 4; ++i)
    write_text(root + "/cpu" + std::to_string(i) + "/cpu_capacity", "350\n");
  for (int i = 4; i < 7; ++i)
    write_text(root + "/cpu" + std::to_string(i) + "/cpu_capacity", "750\n");
  write_text(root + "/cpu7/cpu_capacity", "1024\n");

  auto with_cap = exynos_perf::probe_at(root.c_str(), 8);
  assert(with_cap.total_cpus == 8);
  assert(with_cap.nperflevels == 2);
  assert(with_cap.perf0_cpus == 4);
  assert(with_cap.perf1_cpus == 4);
  assert(with_cap.perf0_cpus + with_cap.perf1_cpus == with_cap.total_cpus);
  rm_rf(root);

  // Partial cpufreq AND incomplete cpu_capacity: must retain single-level fallback with all 8 CPUs.
  std::string partial = make_temp_dir();
  write_text(partial + "/cpufreq/policy0/cpuinfo_max_freq", "1800000\n");
  write_text(partial + "/cpufreq/policy0/related_cpus", "0 1 2 3\n");
  write_text(partial + "/cpufreq/policy7/cpuinfo_max_freq", "3000000\n");
  write_text(partial + "/cpufreq/policy7/related_cpus", "7\n");
  write_text(partial + "/cpu0/cpu_capacity", "350\n");
  write_text(partial + "/cpu7/cpu_capacity", "1024\n");

  auto fallback = exynos_perf::probe_at(partial.c_str(), 8);
  assert(fallback.total_cpus == 8);
  assert(fallback.nperflevels == 1);
  assert(fallback.perf0_cpus == 8);
  assert(fallback.perf1_cpus == 0);
  rm_rf(partial);
}

}  // namespace

int main() {
  test_exynos_2400_four_clusters();
  test_capacity_fallback();
  test_homogeneous_and_missing_fallback();
  test_partial_policy_coverage();
  printf("exynosperftest: ok\n");
  return 0;
}
