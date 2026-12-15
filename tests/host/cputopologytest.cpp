// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/cpu_topology.h: synthetic sysfs trees for Exynos 2400/2500/2600,
// cpu_capacity fallback, symmetric CPUs, process scheduling tiers, and Darwin QoS mapping.
//   scripts/test-host.sh
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../../kernel/cpu_topology.h"

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

namespace {

void mkdir_p(const std::string& path) {
  std::string cur;
  for (size_t i = 0; i < path.size(); ++i) {
    cur.push_back(path[i]);
    if (path[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
  }
  mkdir(cur.c_str(), 0755);
}

void write_file(const std::string& path, const char* content) {
  size_t slash = path.rfind('/');
  if (slash != std::string::npos) mkdir_p(path.substr(0, slash));
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) {
    ssize_t n = write(fd, content, strlen(content));
    (void)n;
    close(fd);
  }
}

std::string make_temp_dir() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char tmpl[512];
  int n = snprintf(tmpl, sizeof tmpl, "%s/idroid-topo-XXXXXX", tmp);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof tmpl) return std::string();
  char* d = mkdtemp(tmpl);
  if (!d) {
    perror("mkdtemp");
    return std::string();
  }
  return std::string(d);
}

void rm_rf(const std::string& path) {
  if (path.empty()) return;
  DIR* dir = opendir(path.c_str());
  if (!dir) {
    unlink(path.c_str());
    return;
  }
  while (dirent* e = readdir(dir)) {
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    std::string child = path + "/" + e->d_name;
    struct stat st;
    if (lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
      rm_rf(child);
    else
      unlink(child.c_str());
  }
  closedir(dir);
  rmdir(path.c_str());
}

struct ScopedTempDir {
  std::string path;
  explicit ScopedTempDir(std::string p) : path(std::move(p)) {}
  ~ScopedTempDir() { rm_rf(path); }
  bool empty() const { return path.empty(); }
  operator const std::string&() const { return path; }
};

void test_exynos_2400_cpufreq() {
  ScopedTempDir dir(make_temp_dir());
  const std::string& root = dir.path;
  check(!dir.empty(), "created temp dir for Exynos 2400 cpufreq tree");
  if (dir.empty()) return;
  write_file(root + "/cpufreq/policy0/cpuinfo_max_freq", "1958400\n");
  write_file(root + "/cpufreq/policy0/related_cpus", "0 1 2 3\n");
  write_file(root + "/cpufreq/policy4/cpuinfo_max_freq", "2592000\n");
  write_file(root + "/cpufreq/policy4/related_cpus", "4-6\n");
  write_file(root + "/cpufreq/policy7/cpuinfo_max_freq", "2900000\n");
  write_file(root + "/cpufreq/policy7/related_cpus", "7 8\n");
  write_file(root + "/cpufreq/policy9/cpuinfo_max_freq", "3206400\n");
  write_file(root + "/cpufreq/policy9/related_cpus", "9\n");
  for (int c = 1; c < 10; ++c) {
    write_file(root + "/cpu" + std::to_string(c) + "/online", c == 9 ? "0\n" : "1\n");
  }

  CpuTopology topo;
  cpu_topology_discover_at(root.c_str(), 10, 9, &topo);
  check(topo.source == kCpuTopoCpufreq, "Exynos 2400 discovered via cpufreq");
  check(topo.configured_cpus == 10 && topo.online_cpus == 9, "configured=10 online=9");
  check(topo.clusters == 4, "Exynos 2400 reports 4 clusters");
  check(topo.nperflevels == 2, "Exynos 2400 reports 2 perflevels");
  check(topo.p_cpus == 6 && topo.e_cpus == 4, "Exynos 2400 separates 6 P-cores and 4 E-cores");
  bool p_ok = true;
  for (int c = 0; c < 10; ++c) {
    bool expect_p = c >= 4;
    if (static_cast<bool>(CPU_ISSET(c, &topo.p_mask)) != expect_p) p_ok = false;
    if (static_cast<bool>(CPU_ISSET(c, &topo.e_mask)) == expect_p) p_ok = false;
  }
  check(p_ok, "Exynos 2400 P-mask is CPUs 4-9 and E-mask is CPUs 0-3");
  char mask_str[64];
  cpu_topology_format_mask(&topo.p_mask, mask_str, sizeof mask_str);
  check(strcmp(mask_str, "4-9") == 0, "formatted P-core mask is 4-9");
  int p_online = cpu_topology_count_online_at(root.c_str(), &topo.p_mask, topo.p_cpus);
  int e_online = cpu_topology_count_online_at(root.c_str(), &topo.e_mask, topo.e_cpus);
  check(p_online == 5 && e_online == 4, "offlining cpu9 drops online P-cores to 5 while E-cores stay 4");
}

void test_cpu_capacity_fallback() {
  ScopedTempDir dir(make_temp_dir());
  const std::string& root = dir.path;
  check(!dir.empty(), "created temp dir for cpu_capacity fallback tree");
  if (dir.empty()) return;
  // No cpufreq directory: simulates SELinux blocking cpufreq policy nodes.
  const char* caps[10] = {"260\n", "260\n", "260\n", "260\n", "630\n",
                          "630\n", "630\n", "750\n", "750\n", "1024\n"};
  for (int c = 0; c < 10; ++c) {
    write_file(root + "/cpu" + std::to_string(c) + "/cpu_capacity", caps[c]);
  }
  CpuTopology topo;
  cpu_topology_discover_at(root.c_str(), 10, 10, &topo);
  check(topo.source == kCpuTopoCapacity, "blocked cpufreq falls back to cpu_capacity");
  check(topo.clusters == 4, "cpu_capacity fallback detects 4 clusters");
  check(topo.nperflevels == 2, "cpu_capacity fallback reports 2 perflevels");
  check(topo.p_cpus == 6 && topo.e_cpus == 4, "cpu_capacity fallback separates 6 P-cores and 4 E-cores");
  bool p_ok = true;
  for (int c = 0; c < 10; ++c) {
    if (static_cast<bool>(CPU_ISSET(c, &topo.p_mask)) != (c >= 4)) p_ok = false;
  }
  check(p_ok, "cpu_capacity fallback selects CPUs 4-9 as P-cores");
}

void test_symmetric_and_missing() {
  ScopedTempDir dir(make_temp_dir());
  const std::string& root = dir.path;
  check(!dir.empty(), "created temp dir for symmetric CPU tree");
  if (dir.empty()) return;
  write_file(root + "/cpufreq/policy0/cpuinfo_max_freq", "2400000\n");
  write_file(root + "/cpufreq/policy0/related_cpus", "0-7\n");
  for (int c = 0; c < 8; ++c) {
    write_file(root + "/cpu" + std::to_string(c) + "/cpu_capacity", "1024\n");
  }
  CpuTopology topo;
  cpu_topology_discover_at(root.c_str(), 8, 8, &topo);
  check(topo.source == kCpuTopoFallback, "symmetric CPU reports fallback source");
  check(topo.nperflevels == 1 && topo.clusters == 1, "symmetric CPU reports 1 perflevel and 1 cluster");
  check(topo.p_cpus == 0 && topo.e_cpus == 0, "symmetric CPU leaves P/E masks empty");

  CpuTopology missing;
  cpu_topology_discover_at("/nonexistent/idroid/sysfs", 4, 4, &missing);
  check(missing.source == kCpuTopoFallback && missing.nperflevels == 1 && missing.clusters == 1,
        "missing sysfs falls back safely to 1 perflevel and 1 cluster");
}

void test_all_p_cores_offline() {
  ScopedTempDir dir(make_temp_dir());
  const std::string& root = dir.path;
  check(!dir.empty(), "created temp dir for all-P-cores-offline tree");
  if (dir.empty()) return;
  write_file(root + "/cpufreq/policy0/cpuinfo_max_freq", "1958400\n");
  write_file(root + "/cpufreq/policy0/related_cpus", "0-3\n");
  write_file(root + "/cpufreq/policy4/cpuinfo_max_freq", "2900000\n");
  write_file(root + "/cpufreq/policy4/related_cpus", "4-9\n");
  // cpu0 is non-hotpluggable (no online file), cpu1-3 (E-cores) online, cpu4-9 (P-cores) offline.
  for (int c = 1; c < 10; ++c) {
    write_file(root + "/cpu" + std::to_string(c) + "/online", c >= 4 ? "0\n" : "1\n");
  }

  CpuTopology topo;
  cpu_topology_discover_at(root.c_str(), 10, 4, &topo);
  check(topo.nperflevels == 2 && topo.p_cpus == 6 && topo.e_cpus == 4,
        "all-P-cores-offline tree still discovers 6 P-cores and 4 E-cores");
  int p_online = cpu_topology_perflevel0_online_at(root.c_str(), &topo, 4);
  int e_online = cpu_topology_count_online_at(root.c_str(), &topo.e_mask, topo.e_cpus);
  check(p_online == 0 && e_online == 4,
        "all P-cores offline reports 0 online perflevel0 CPUs while E-cores stay 4");

  // Unreadable sysfs online nodes still use the non-zero fallback estimate.
  int p_fallback = cpu_topology_perflevel0_online_at("/nonexistent/idroid/sysfs", &topo, 4);
  check(p_fallback == 4, "unreadable sysfs online nodes fall back to min(p_cpus, online_cpus)");
}

void test_cpu_sched_tiers() {
  check(cpu_sched_classify_path("/usr/libexec/backboardd") == kCpuSchedCompositor,
        "backboardd classified as compositor");
  check(cpu_sched_classify_path("/System/Library/CoreServices/WindowServer") == kCpuSchedCompositor,
        "WindowServer classified as compositor");
  check(cpu_sched_classify_path("/System/Library/CoreServices/SpringBoard.app/SpringBoard") == kCpuSchedUi,
        "SpringBoard classified as UI");
  check(cpu_sched_classify_path("/System/Library/CoreServices/ClarityBoard.app/ClarityBoard") == kCpuSchedUi,
        "ClarityBoard classified as UI");
  check(cpu_sched_classify_path("/usr/libexec/cameracaptured") == kCpuSchedThrottle,
        "cameracaptured classified as throttle");
  check(cpu_sched_classify_path("/System/Library/CoreServices/chronod") == kCpuSchedBackground,
        "chronod classified as background");
  check(cpu_sched_classify_path("/Applications/Calculator.app/PlugIns/CalculatorWidget.appex/CalculatorWidget") ==
            kCpuSchedBackground,
        ".appex extension classified as background");
  check(cpu_sched_classify_path("/Applications/MobileSafari.app/MobileSafari") == kCpuSchedDefault,
        "foreground app classified as default");
  check(cpu_sched_classify_path("") == kCpuSchedDefault && cpu_sched_classify_path(nullptr) == kCpuSchedDefault,
        "empty/null path classified as default");

  check(cpu_sched_nice_for_tier(kCpuSchedCompositor) == -6 && cpu_sched_nice_for_tier(kCpuSchedUi) == -4 &&
            cpu_sched_nice_for_tier(kCpuSchedBackground) == 10 &&
            cpu_sched_nice_for_tier(kCpuSchedThrottle) == 8 && cpu_sched_nice_for_tier(kCpuSchedDefault) == 0,
        "nice values match scheduling tiers");

  // Exynos 2400e-like topology: 4 E-cores (0-3) + 6 P-cores (4-9).
  CpuTopology topo{};
  topo.nperflevels = 2;
  topo.p_cpus = 6;
  topo.e_cpus = 4;
  CPU_ZERO(&topo.p_mask);
  CPU_ZERO(&topo.e_mask);
  for (int c = 0; c < 4; ++c) CPU_SET(c, &topo.e_mask);
  for (int c = 4; c < 10; ++c) CPU_SET(c, &topo.p_mask);

  cpu_set_t full{};
  CPU_ZERO(&full);
  for (int c = 0; c < 10; ++c) CPU_SET(c, &full);

  cpu_set_t out{};
  check(cpu_sched_affinity_for_tier(&topo, kCpuSchedCompositor, &full, &out) == 1 && CPU_COUNT(&out) == 6 &&
            CPU_ISSET(4, &out) && !CPU_ISSET(0, &out),
        "compositor pins to P-cores on 6P+4E topology");
  check(cpu_sched_affinity_for_tier(&topo, kCpuSchedUi, &full, &out) == 1 && CPU_COUNT(&out) == 6 &&
            CPU_ISSET(9, &out) && !CPU_ISSET(3, &out),
        "UI shell pins to P-cores on 6P+4E topology");
  check(cpu_sched_affinity_for_tier(&topo, kCpuSchedBackground, &full, &out) == 1 && CPU_COUNT(&out) == 4 &&
            CPU_ISSET(0, &out) && !CPU_ISSET(4, &out),
        "background .appex pins to E-cores on 6P+4E topology");
  check(cpu_sched_affinity_for_tier(&topo, kCpuSchedThrottle, &full, &out) == 0 && CPU_COUNT(&out) == 10,
        "throttle tier keeps full affinity");
  check(cpu_sched_affinity_for_tier(&topo, kCpuSchedDefault, &full, &out) == 0 && CPU_COUNT(&out) == 10,
        "default tier restores full affinity");

  // Restricted base mask with no P-core overlap falls back safely to base_mask.
  cpu_set_t e_only{};
  CPU_ZERO(&e_only);
  for (int c = 0; c < 4; ++c) CPU_SET(c, &e_only);
  check(cpu_sched_affinity_for_tier(&topo, kCpuSchedCompositor, &e_only, &out) == 0 && CPU_COUNT(&out) == 4 &&
            CPU_ISSET(0, &out),
        "no overlap with P-cores falls back safely to base_mask");

  // <4 P-cores or homogeneous CPU falls back to base_mask.
  CpuTopology small_p = topo;
  small_p.p_cpus = 2;
  check(cpu_sched_affinity_for_tier(&small_p, kCpuSchedCompositor, &full, &out) == 0 && CPU_COUNT(&out) == 10,
        "topology with <4 P-cores keeps full affinity");
  CpuTopology homog{};
  homog.nperflevels = 1;
  check(cpu_sched_affinity_for_tier(&homog, kCpuSchedCompositor, &full, &out) == 0 && CPU_COUNT(&out) == 10,
        "homogeneous CPU keeps full affinity");
}

void test_exynos_2500_2600_and_qos() {
  // Exynos 2500 (2E + 5M + 2M + 1P = 10 cores)
  {
    std::string root = make_temp_dir();
    if (!root.empty()) {
      write_file(root + "/cpufreq/policy0/cpuinfo_max_freq", "1800000\n");
      write_file(root + "/cpufreq/policy0/related_cpus", "0-1\n");
      write_file(root + "/cpufreq/policy2/cpuinfo_max_freq", "2360000\n");
      write_file(root + "/cpufreq/policy2/related_cpus", "2-6\n");
      write_file(root + "/cpufreq/policy7/cpuinfo_max_freq", "2740000\n");
      write_file(root + "/cpufreq/policy7/related_cpus", "7-8\n");
      write_file(root + "/cpufreq/policy9/cpuinfo_max_freq", "3300000\n");
      write_file(root + "/cpufreq/policy9/related_cpus", "9\n");
      CpuTopology t{};
      cpu_topology_discover_at(root.c_str(), 10, 10, &t);
      check(t.source == kCpuTopoCpufreq && t.clusters == 4 && t.nperflevels == 2,
            "Exynos 2500 discovers 4 clusters and 2 perflevels");
      check(t.p_cpus == 8 && t.e_cpus == 2, "Exynos 2500 separates 8 P-cores and 2 E-cores");
      rm_rf(root);
    }
  }
  // Exynos 2600 (6M + 3M + 1P = 10 cores)
  {
    std::string root = make_temp_dir();
    if (!root.empty()) {
      write_file(root + "/cpufreq/policy0/cpuinfo_max_freq", "2750000\n");
      write_file(root + "/cpufreq/policy0/related_cpus", "0-5\n");
      write_file(root + "/cpufreq/policy6/cpuinfo_max_freq", "3250000\n");
      write_file(root + "/cpufreq/policy6/related_cpus", "6-8\n");
      write_file(root + "/cpufreq/policy9/cpuinfo_max_freq", "3800000\n");
      write_file(root + "/cpufreq/policy9/related_cpus", "9\n");
      CpuTopology t{};
      cpu_topology_discover_at(root.c_str(), 10, 10, &t);
      check(t.source == kCpuTopoCpufreq && t.clusters == 3 && t.nperflevels == 2,
            "Exynos 2600 discovers 3 clusters and 2 perflevels");
      check(t.p_cpus == 4 && t.e_cpus == 6, "Exynos 2600 separates 4 upper P-cores and 6 base cores");
      rm_rf(root);
    }
  }
  // Background iOS daemons
  check(cpu_sched_classify_path("/usr/libexec/duetexpertd") == kCpuSchedBackground,
        "duetexpertd classified as background");
  check(cpu_sched_classify_path("/usr/libexec/analyticsd") == kCpuSchedBackground,
        "analyticsd classified as background");
  // Darwin pthread_priority_t QoS decoding
  check(cpu_sched_tier_from_pthread_priority(1u << 13 | 0xffu) == kCpuSchedUi,
        "USER_INTERACTIVE QoS maps to P-core UI tier");
  check(cpu_sched_tier_from_pthread_priority(1u << 12 | 0xffu) == kCpuSchedUi,
        "USER_INITIATED QoS maps to P-core UI tier");
  check(cpu_sched_tier_from_pthread_priority(1u << 11 | 0xffu) == kCpuSchedDefault,
        "DEFAULT QoS maps to default tier");
  check(cpu_sched_tier_from_pthread_priority(1u << 10 | 0xffu) == kCpuSchedBackground,
        "UTILITY QoS maps to E-core background tier");
  check(cpu_sched_tier_from_pthread_priority(1u << 9 | 0xffu) == kCpuSchedBackground,
        "BACKGROUND QoS maps to E-core background tier");
  check(cpu_sched_tier_from_pthread_priority(1u << 8 | 0xffu) == kCpuSchedBackground,
        "MAINTENANCE QoS maps to E-core background tier");
  check(cpu_sched_tier_from_pthread_priority(0u) == -1,
        "unspecified QoS returns -1");
  // Darwin bsdthread_ctl SET_SELF (0x100) dispatch & flags
  check(cpu_sched_bsdthread_ctl_qos_tier(0x100, 1u << 13 | 0xffu, 0x1) == kCpuSchedUi,
        "bsdthread_ctl SET_SELF with QoS flag decodes USER_INTERACTIVE");
  check(cpu_sched_bsdthread_ctl_qos_tier(0x100, 1u << 9 | 0xffu, 0x2) == -1,
        "bsdthread_ctl SET_SELF voucher-only update (no QoS flag) is ignored");
  check(cpu_sched_bsdthread_ctl_qos_tier(0x10, 1u << 13 | 0xffu, 0x1) == -1,
        "bsdthread_ctl SET_QOS (0x10) does not decode arg1 as self QoS");
  check(cpu_sched_bsdthread_ctl_qos_tier(0x20, 1u << 13 | 0xffu, 0x1) == -1,
        "bsdthread_ctl GET_QOS (0x20) is not treated as a setter");
  // bsdthread_create child QoS & affinity reset (libpthread PTHREAD_START_QOSCLASS = 0x08000000)
  check(cpu_sched_bsdthread_create_qos_tier(0u) == kCpuSchedDefault,
        "bsdthread_create without QoS flag resets child to default tier");
  check(cpu_sched_bsdthread_create_qos_tier(0x03000019u) == kCpuSchedDefault,
        "bsdthread_create with PTHREAD_START_SETSCHED only (0x02000000) is not mistaken for QoS");
  check(cpu_sched_bsdthread_create_qos_tier(0x090000ffu) == kCpuSchedDefault,
        "bsdthread_create with PTHREAD_START_QOSCLASS and unspecified QoS resets to default tier");
  check(cpu_sched_bsdthread_create_qos_tier(0x090010ffu) == kCpuSchedUi,
        "bsdthread_create with PTHREAD_START_QOSCLASS|USER_INITIATED (0x090010ff) maps to P-core UI tier");
  check(cpu_sched_bsdthread_create_qos_tier(0x090004ffu) == kCpuSchedBackground,
        "bsdthread_create with PTHREAD_START_QOSCLASS|UTILITY (0x090004ff) maps to E-core background tier");
  {
    CpuTopology exynos{};
    exynos.nperflevels = 2;
    exynos.p_cpus = 6;
    exynos.e_cpus = 4;
    cpu_set_t full{}, child_out{};
    CPU_ZERO(&full);
    for (int c = 0; c < 10; ++c) CPU_SET(c, &full);
    for (int c = 4; c < 10; ++c) CPU_SET(c, &exynos.p_mask);
    for (int c = 0; c < 4; ++c) CPU_SET(c, &exynos.e_mask);
    const int child_tier = cpu_sched_bsdthread_create_qos_tier(0x090010ffu);
    cpu_sched_affinity_for_tier(&exynos, child_tier, &full, &child_out);
    check(CPU_COUNT(&child_out) == 6 && CPU_ISSET(4, &child_out) && !CPU_ISSET(0, &child_out),
          "utility parent creating user-initiated child restores P-core mask from process base");
    check(cpu_sched_wq_upcall_qos_tier(0x00044006u) == kCpuSchedUi,
          "workqueue reuse with USER_INTERACTIVE upcall maps to P-core UI tier");
    check(cpu_sched_wq_upcall_qos_tier(0x00044003u) == kCpuSchedBackground,
          "workqueue reuse with UTILITY upcall maps to E-core background tier");
    check(cpu_sched_wq_upcall_qos_tier(0x00040000u) == kCpuSchedDefault,
          "workqueue reuse without PRIO_QOS resets to default tier");
    cpu_set_t default_child_out;
    int default_restricted = cpu_sched_affinity_for_tier(
        &exynos, cpu_sched_bsdthread_create_qos_tier(0u), &full, &default_child_out);
    check(default_restricted == 0 && CPU_COUNT(&default_child_out) == 10 &&
              CPU_ISSET(4, &default_child_out) && CPU_ISSET(0, &default_child_out),
          "E-core parent creating default-tier child restores full process base mask");
    check(cpu_sched_wq_upcall_qos_tier(0x00484004u) == kCpuSchedDefault,
          "immediate workloop/kevent redelivery with default QoS (4) resets prior self-QoS");
  }
}

}  // namespace

int main() {
  test_exynos_2400_cpufreq();
  test_cpu_capacity_fallback();
  test_symmetric_and_missing();
  test_all_p_cores_offline();
  test_cpu_sched_tiers();
  test_exynos_2500_2600_and_qos();
  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
