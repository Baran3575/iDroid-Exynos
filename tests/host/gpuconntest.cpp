// SPDX-License-Identifier: GPL-3.0-or-later

// Host concurrency test for kernel/gpu.cpp take_connection(): verifies that blocking socket
// connect/exchange calls run outside g_lock, concurrent kOpen races close duplicate sockets and
// region descriptors and retry with kAttach, and end_client() generation bumps unblock in-flight
// handshakes without deadlocking or leaking file descriptors.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/gpu.h"
#include "../../kernel/gpu_link.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/log.h"
#include "../../kernel/memobj.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = "gpuconntest";
uint32_t g_log_mask = 0;

void logf(const char* fmt, ...) {
  (void)fmt;
}

[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

namespace path {
const char* root() { return ""; }
}  // namespace path

namespace shm {
static std::mutex g_shm_mtx;
static std::condition_variable g_shm_cv;
void* alloc(size_t n) { return calloc(1, n); }
void Lock::lock() {
  std::unique_lock<std::mutex> lk(g_shm_mtx);
  g_shm_cv.wait(lk, [&] { return s_.load(std::memory_order_relaxed) == 0; });
  s_.store(1, std::memory_order_release);
}
void Lock::unlock() {
  {
    std::lock_guard<std::mutex> lk(g_shm_mtx);
    s_.store(0, std::memory_order_release);
  }
  g_shm_cv.notify_all();
}
bool wait(std::atomic<uint32_t>* addr, uint32_t val, int64_t, bool*) {
  while (addr->load(std::memory_order_relaxed) == val) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}
void wake_all(std::atomic<uint32_t>*) {}
}  // namespace shm

namespace vm {
uint64_t allocate(uint64_t len, uint64_t, uint64_t) {
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}
void release(uint64_t addr, uint64_t len) { munmap(reinterpret_cast<void*>(addr), len); }
}  // namespace vm

namespace iosurface {
bool pages_for_gpu(uint32_t, uint64_t, uint64_t, uint64_t*, uint64_t*) { return false; }
}  // namespace iosurface
}  // namespace idroid

namespace {

using namespace idroid;

int g_fails = 0;

void check(bool ok, const char* what) {
  printf("  %-62s %s\n", what, ok ? "ok" : "FAIL");
  fflush(stdout);
  if (!ok) ++g_fails;
}

int count_open_fds() {
  DIR* d = opendir("/proc/self/fd");
  if (!d) return -1;
  int count = 0;
  while (struct dirent* e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    ++count;
  }
  closedir(d);
  return count - 1;  // exclude opendir's own fd
}

// Record layout matching kernel/gpu.cpp Record (48 bytes).
struct DeviceRecord {
  uint32_t magic;
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;
  uint64_t taken;
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};
static_assert(sizeof(DeviceRecord) == 48);

bool send_reply(int fd, const gpulink::Reply& rp, const void* extra, size_t extra_len, int pass_fd = -1) {
  iovec iov[2] = {{const_cast<gpulink::Reply*>(&rp), sizeof rp},
                  {const_cast<void*>(extra), extra_len}};
  msghdr msg{};
  msg.msg_iov = iov;
  msg.msg_iovlen = extra_len ? 2 : 1;
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  if (pass_fd >= 0) {
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass_fd, sizeof pass_fd);
  }
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  return n == static_cast<ssize_t>(sizeof rp + extra_len);
}

class MockGpuHost {
 public:
  MockGpuHost() {
    snprintf(sock_name_, sizeof sock_name_, "@idroid-gpuconntest-%d-%ld", getpid(),
             static_cast<long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    listen_fd_ = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    const size_t len = strlen(sock_name_);
    memcpy(sa.sun_path, sock_name_, len);
    sa.sun_path[0] = 0;  // abstract namespace
    if (listen_fd_ < 0 ||
        bind(listen_fd_, reinterpret_cast<sockaddr*>(&sa),
             static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len)) != 0 ||
        listen(listen_fd_, 32) != 0) {
      fprintf(stderr, "MockGpuHost: bind/listen failed (errno %d)\n", errno);
      abort();
    }
    accept_thread_ = std::thread([this] { accept_loop(); });
  }

  ~MockGpuHost() { stop(); }

  const char* socket_path() const { return sock_name_; }

  void stop() {
    if (stopped_.exchange(true)) return;
    if (listen_fd_ >= 0) shutdown(listen_fd_, SHUT_RDWR);
    release_all();
    if (accept_thread_.joinable()) accept_thread_.join();
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
    join_workers();
  }

  void join_workers() {
    std::vector<std::thread> to_join;
    {
      std::lock_guard<std::mutex> lk(mtx_);
      to_join.swap(workers_);
    }
    for (auto& t : to_join) {
      if (t.joinable()) t.join();
    }
  }

  // Controls for deterministic concurrency tests.
  void set_hold_open(int count) {
    std::lock_guard<std::mutex> lk(mtx_);
    hold_open_target_ = count;
    open_held_ = 0;
    release_open_ = false;
  }

  void set_hold_attach(bool hold) {
    std::lock_guard<std::mutex> lk(mtx_);
    hold_attach_ = hold;
    attach_arrived_ = 0;
  }

  void set_hold_method(bool hold) {
    std::lock_guard<std::mutex> lk(mtx_);
    hold_method_ = hold;
    method_arrived_ = 0;
  }

  bool wait_open_held(int want, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lk(mtx_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return open_held_ >= want; });
  }

  bool wait_attach_arrived(int want, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lk(mtx_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return attach_arrived_ >= want; });
  }

  bool wait_method_arrived(int want, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lk(mtx_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return method_arrived_ >= want; });
  }

  bool wait_closed_clients(int want, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lk(mtx_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                        [&] { return closed_open_conns_ >= want; });
  }

  void release_open() {
    {
      std::lock_guard<std::mutex> lk(mtx_);
      release_open_ = true;
      hold_open_target_ = 0;
    }
    cv_.notify_all();
  }

  void release_attach() {
    {
      std::lock_guard<std::mutex> lk(mtx_);
      hold_attach_ = false;
    }
    cv_.notify_all();
  }

  void release_method() {
    {
      std::lock_guard<std::mutex> lk(mtx_);
      hold_method_ = false;
    }
    cv_.notify_all();
  }

  void release_all() {
    {
      std::lock_guard<std::mutex> lk(mtx_);
      release_open_ = true;
      hold_open_target_ = 0;
      hold_attach_ = false;
      hold_method_ = false;
    }
    cv_.notify_all();
  }

  void reset_stats() {
    std::lock_guard<std::mutex> lk(mtx_);
    open_count_ = 0;
    attach_count_ = 0;
    method_clients_.clear();
    closed_open_conns_ = 0;
    open_held_ = 0;
    attach_arrived_ = 0;
    method_arrived_ = 0;
  }

  int open_count() {
    std::lock_guard<std::mutex> lk(mtx_);
    return open_count_;
  }
  int attach_count() {
    std::lock_guard<std::mutex> lk(mtx_);
    return attach_count_;
  }
  std::set<uint64_t> method_clients() {
    std::lock_guard<std::mutex> lk(mtx_);
    return method_clients_;
  }
  int active_workers() { return active_workers_.load(); }

 private:
  void accept_loop() {
    while (!stopped_.load()) {
      int fd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR) continue;
        break;
      }
      active_workers_.fetch_add(1);
      std::lock_guard<std::mutex> lk(mtx_);
      workers_.emplace_back([this, fd] { handle_conn(fd); });
    }
  }

  void handle_conn(int fd) {
    uint64_t my_client = 0;
    bool was_opener = false;
    std::vector<uint8_t> buf(sizeof(gpulink::Request) + gpulink::kStructMax);
    while (!stopped_.load()) {
      ssize_t n;
      do n = recv(fd, buf.data(), buf.size(), 0);
      while (n < 0 && errno == EINTR);
      if (n <= 0) break;
      if (static_cast<size_t>(n) < sizeof(gpulink::Request)) break;
      gpulink::Request rq{};
      memcpy(&rq, buf.data(), sizeof rq);
      if (rq.magic != gpulink::kMagic) break;

      gpulink::Reply rp{};
      std::vector<uint8_t> extra;
      int pass_fd = -1;

      if (rq.op == gpulink::kHello) {
        DeviceRecord rec{};
        rec.magic = 0x56444749;  // "IGDV"
        rec.wire_version = 3;
        rec.region_size = 16ull << 20;
        rec.device_info_size = 64;
        extra.resize(sizeof rec + rec.device_info_size, 0);
        memcpy(extra.data(), &rec, sizeof rec);
        rp.struct_out_size = static_cast<uint32_t>(extra.size());
      } else if (rq.op == gpulink::kOpen) {
        {
          std::unique_lock<std::mutex> lk(mtx_);
          ++open_count_;
          if (hold_open_target_ > 0 && !release_open_) {
            ++open_held_;
            cv_.notify_all();
            cv_.wait(lk, [&] { return release_open_ || stopped_.load(); });
          }
          my_client = ++next_client_id_;
          client_keys_[my_client] = my_client * 0x101u;
          was_opener = true;
        }
        rp.client = my_client;
        rp.key = my_client * 0x101u;
        pass_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
      } else if (rq.op == gpulink::kAttach) {
        std::unique_lock<std::mutex> lk(mtx_);
        ++attach_count_;
        ++attach_arrived_;
        cv_.notify_all();
        if (hold_attach_) {
          cv_.wait(lk, [&] { return !hold_attach_ || stopped_.load(); });
        }
        auto it = client_keys_.find(rq.client);
        if (it == client_keys_.end() || it->second != rq.key) {
          rp.result = static_cast<int32_t>(0xE00002CD);  // kIOReturnNotOpen
        } else {
          my_client = rq.client;
        }
      } else if (rq.op == gpulink::kMethod) {
        {
          std::unique_lock<std::mutex> lk(mtx_);
          ++method_arrived_;
          method_clients_.insert(my_client);
          cv_.notify_all();
          if (hold_method_) {
            cv_.wait(lk, [&] { return !hold_method_ || stopped_.load(); });
          }
        }
        rp.scalars_out = rq.scalars_out;
        if (rq.scalars_out > 0) rp.out[0] = my_client;
      }

      const bool sent = send_reply(fd, rp, extra.data(), extra.size(), pass_fd);
      if (pass_fd >= 0) ::close(pass_fd);
      if (!sent) break;
    }
    ::close(fd);
    if (was_opener) {
      std::lock_guard<std::mutex> lk(mtx_);
      ++closed_open_conns_;
      cv_.notify_all();
    }
    active_workers_.fetch_sub(1);
  }

  char sock_name_[128] = {};
  int listen_fd_ = -1;
  std::atomic<bool> stopped_{false};
  std::atomic<int> active_workers_{0};
  std::thread accept_thread_;

  std::mutex mtx_;
  std::condition_variable cv_;
  std::vector<std::thread> workers_;
  uint64_t next_client_id_ = 0;
  std::map<uint64_t, uint64_t> client_keys_;
  int hold_open_target_ = 0;
  int open_held_ = 0;
  bool release_open_ = false;
  bool hold_attach_ = false;
  int attach_arrived_ = 0;
  bool hold_method_ = false;
  int method_arrived_ = 0;
  int open_count_ = 0;
  int attach_count_ = 0;
  int closed_open_conns_ = 0;
  std::set<uint64_t> method_clients_;
};

int32_t call_ping(uint64_t* out_client = nullptr) {
  std::vector<uint64_t> in;
  std::vector<uint64_t> out(1, 0);
  std::vector<uint8_t> struct_out;
  int32_t r = gpu::method(gpu::kBundleClient, 0x200, in, std::string(), 0, out, struct_out);
  if (out_client) *out_client = out[0];
  return r;
}

void test_no_glock_during_handshake(MockGpuHost& host) {
  gpu::reset();
  host.reset_stats();
  check(gpu::open(gpu::kBundleClient) == 0, "open client for handshake non-blocking test");

  // 1. Pause kOpen on thread A; verify thread B can take g_lock (open/close) without blocking.
  host.set_hold_open(1);
  std::atomic<int32_t> rc_a{-1};
  std::thread t_a([&] { rc_a.store(call_ping()); });
  check(host.wait_open_held(1), "kOpen reached mock host");

  // If take_connection() held g_lock during kOpen, these would deadlock.
  check(gpu::open(gpu::kBundleClient) == 0, "gpu::open() succeeds while another thread is in kOpen");
  gpu::close(gpu::kBundleClient);

  host.release_open();
  t_a.join();
  check(rc_a.load() == 0, "thread A completes kOpen + kMethod after release");

  // 2. Keep the first connection busy in kMethod, then pause thread B in kAttach.
  // Verify thread C can take g_lock while thread B is paused in kAttach, and thread A can
  // finish and return its connection (give_connection takes g_lock) without blocking.
  host.set_hold_method(true);
  std::atomic<int32_t> rc_busy{-1};
  std::thread t_busy([&] { rc_busy.store(call_ping()); });
  check(host.wait_method_arrived(1), "first connection busy in kMethod");

  host.set_hold_attach(true);
  std::atomic<int32_t> rc_b{-1};
  std::thread t_b([&] { rc_b.store(call_ping()); });
  check(host.wait_attach_arrived(1), "second thread entered kAttach");

  // Release t_busy's kMethod while t_b is STILL blocked in kAttach: give_connection() must not block!
  host.release_method();
  t_busy.join();
  check(rc_busy.load() == 0, "busy thread returns connection via g_lock during peer kAttach");

  // Now reuse the idle connection while t_b is STILL blocked in kAttach!
  check(call_ping() == 0, "idle connection call succeeds while peer is blocked in kAttach");

  host.release_attach();
  t_b.join();
  check(rc_b.load() == 0, "peer thread finishes kAttach + kMethod after release");

  gpu::reset();
}

void test_concurrent_kopen_race(MockGpuHost& host) {
  gpu::reset();
  host.reset_stats();
  check(gpu::open(gpu::kBundleClient) == 0, "open client for concurrent kOpen race");

  // Hold kOpen until 2 threads enter kOpen simultaneously, and hold kMethod so the winning
  // kOpen connection stays busy while losing kOpen threads retry via kAttach.
  host.set_hold_open(2);
  host.set_hold_method(true);
  constexpr int kThreads = 4;
  std::atomic<int32_t> results[kThreads];
  uint64_t clients[kThreads] = {};
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    results[i].store(-1);
    threads.emplace_back([&, i] { results[i].store(call_ping(&clients[i])); });
  }

  check(host.wait_open_held(2), "at least two threads entered kOpen concurrently");
  host.release_open();
  check(host.wait_method_arrived(kThreads), "all threads reached kMethod on the winning client");
  host.release_method();

  for (auto& t : threads) t.join();

  bool all_ok = true;
  uint64_t winning_client = clients[0];
  bool same_client = winning_client != 0;
  for (int i = 0; i < kThreads; ++i) {
    if (results[i].load() != 0) all_ok = false;
    if (clients[i] != winning_client) same_client = false;
  }
  const int opens = host.open_count();
  const auto seen_clients = host.method_clients();
  check(all_ok, "all concurrent kOpen/kAttach threads succeeded");
  check(same_client && seen_clients.size() == 1, "all methods ran on the single winning client");
  check(opens >= 2, "multiple kOpen handshakes raced concurrently");
  check(host.attach_count() >= 1, "losing kOpen thread(s) retried with kAttach");
  check(host.wait_closed_clients(opens - 1), "duplicate kOpen sockets closed cleanly on host");

  gpu::reset();
}

void test_end_client_during_handshake(MockGpuHost& host) {
  gpu::reset();
  host.reset_stats();
  check(gpu::open(gpu::kBundleClient) == 0, "open client for end_client() generation bump test");

  // Hold kOpen on the mock host; then call gpu::close() to trigger end_client().
  host.set_hold_open(1);
  std::atomic<int32_t> rc{-1};
  std::thread t([&] { rc.store(call_ping()); });
  check(host.wait_open_held(1), "kOpen blocked in exchange() before end_client()");

  // Close the only open context -> end_client() shuts down g_busy fds and bumps g_generation.
  gpu::close(gpu::kBundleClient);

  // Release server handler so its worker can observe EOF/error and exit.
  host.release_open();
  t.join();
  check(rc.load() != 0, "in-flight kOpen unblocked and failed after end_client()");

  // Now open a fresh generation and verify normal operation resumes cleanly.
  check(gpu::open(gpu::kBundleClient) == 0, "re-open client after generation bump");
  uint64_t new_client = 0;
  check(call_ping(&new_client) == 0 && new_client != 0, "fresh generation call succeeds");

  gpu::reset();
}

}  // namespace

int main() {
  printf("gpuconntest\n");
  MockGpuHost host;
  check(gpu::use_host(host.socket_path()), "connect to mock GPU host via use_host()");

  // Wait for kHello worker to finish so baseline fd count is stable.
  for (int i = 0; i < 200 && host.active_workers() > 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const int base_fds = count_open_fds();

  test_no_glock_during_handshake(host);
  test_concurrent_kopen_race(host);
  test_end_client_during_handshake(host);

  // Wait for all mock host connection threads to finish closing their peer sockets.
  for (int i = 0; i < 400 && host.active_workers() > 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const int end_fds = count_open_fds();
  check(base_fds >= 0 && end_fds == base_fds, "no file descriptor leaks across all concurrency tests");
  if (end_fds != base_fds) {
    printf("  fd count mismatch: before=%d after=%d\n", base_fds, end_fds);
  }

  host.stop();
  return g_fails ? 1 : 0;
}
