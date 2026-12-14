// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Exynos / Samsung Xclipse (RDNA3) host GPU diagnostics and safe thread-priority tuning.

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace xclipse_rdna3 {

struct Info {
  bool is_exynos = false;
  bool is_xclipse = false;
  char soc_model[92] = {};
  char vulkan_hw[92] = {};
  char governor[64] = {};
  long long cur_khz = -1;
  long long min_khz = -1;
  long long max_khz = -1;
};

namespace detail {

inline bool read_line(const char* path, char* out, size_t cap) {
  FILE* f = fopen(path, "r");
  if (!f) return false;
  bool ok = fgets(out, static_cast<int>(cap), f) != nullptr;
  fclose(f);
  if (ok) {
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) out[--len] = '\0';
  }
  return ok;
}

inline long long read_ll(const char* path) {
  char buf[64];
  if (!read_line(path, buf, sizeof buf)) return -1;
  char* end = nullptr;
  long long v = strtoll(buf, &end, 10);
  return end != buf ? v : -1;
}

inline bool contains_ci(const char* hay, const char* needle) {
  if (!hay || !*hay || !needle || !*needle) return false;
  return strcasestr(hay, needle) != nullptr;
}

inline void probe_sgpu_devfreq(Info& info) {
  const char* plat = "/sys/devices/platform";
  DIR* d = opendir(plat);
  if (!d) return;
  char df_root[256];
  char path[384];
  while (dirent* e = readdir(d)) {
    if (!contains_ci(e->d_name, "sgpu")) continue;
    snprintf(df_root, sizeof df_root, "%s/%s/devfreq", plat, e->d_name);
    DIR* df = opendir(df_root);
    if (!df) continue;
    while (dirent* sub = readdir(df)) {
      if (sub->d_name[0] == '.') continue;
      snprintf(path, sizeof path, "%s/%s/governor", df_root, sub->d_name);
      read_line(path, info.governor, sizeof info.governor);
      snprintf(path, sizeof path, "%s/%s/cur_freq", df_root, sub->d_name);
      long long cur = read_ll(path);
      if (cur > 0) info.cur_khz = cur / 1000;
      snprintf(path, sizeof path, "%s/%s/min_freq", df_root, sub->d_name);
      long long mn = read_ll(path);
      if (mn > 0) info.min_khz = mn / 1000;
      snprintf(path, sizeof path, "%s/%s/max_freq", df_root, sub->d_name);
      long long mx = read_ll(path);
      if (mx > 0) info.max_khz = mx / 1000;
      break;
    }
    closedir(df);
    if (info.cur_khz > 0 || info.max_khz > 0 || info.governor[0]) break;
  }
  closedir(d);
}

// Lowers process nice within the caller's RLIMIT_NICE allowance so unprivileged Android builds
// never hit EACCES or permanently trap threads at a higher nice value.
inline int clamp_nice(int target_nice) {
  struct rlimit rl {};
  int min_allowed = 0;
  if (getrlimit(RLIMIT_NICE, &rl) == 0 && rl.rlim_cur > 0 && rl.rlim_cur <= 40) {
    min_allowed = 20 - static_cast<int>(rl.rlim_cur);
  }
  return target_nice < min_allowed ? min_allowed : target_nice;
}

inline void tune_process_nice(int target_nice) {
  int clamped = clamp_nice(target_nice);
  if (clamped < 0) (void)setpriority(PRIO_PROCESS, 0, clamped);
}

}  // namespace detail

inline int clamp_nice(int target_nice) { return detail::clamp_nice(target_nice); }

template <typename LogFn>
inline Info init(LogFn say) {
  Info info{};
#if defined(__ANDROID__)
  char hw[92] = {};
  char platform[92] = {};
  __system_property_get("ro.soc.model", info.soc_model);
  __system_property_get("ro.hardware.vulkan", info.vulkan_hw);
  __system_property_get("ro.hardware", hw);
  __system_property_get("ro.board.platform", platform);

  info.is_exynos = detail::contains_ci(hw, "exynos") ||
                   detail::contains_ci(hw, "s5e") ||
                   detail::contains_ci(platform, "exynos") ||
                   detail::contains_ci(platform, "s5e") ||
                   detail::contains_ci(info.soc_model, "exynos") ||
                   detail::contains_ci(info.soc_model, "s5e");
  info.is_xclipse = detail::contains_ci(info.vulkan_hw, "xclipse") ||
                    detail::contains_ci(info.vulkan_hw, "sgpu") ||
                    info.is_exynos;
#endif
  detail::probe_sgpu_devfreq(info);
  if (info.cur_khz > 0 || info.max_khz > 0) info.is_xclipse = true;

  if (info.is_exynos || info.is_xclipse) {
    detail::tune_process_nice(-4);
    say("xclipse-rdna3: soc=%s vulkan=%s sgpu_gov=%s freq=%lld/%lld/%lld MHz",
        info.soc_model[0] ? info.soc_model : "unknown",
        info.vulkan_hw[0] ? info.vulkan_hw : "unknown",
        info.governor[0] ? info.governor : "unknown",
        info.cur_khz > 0 ? info.cur_khz / 1000 : -1,
        info.min_khz > 0 ? info.min_khz / 1000 : -1,
        info.max_khz > 0 ? info.max_khz / 1000 : -1);
  }
  return info;
}

}  // namespace xclipse_rdna3
