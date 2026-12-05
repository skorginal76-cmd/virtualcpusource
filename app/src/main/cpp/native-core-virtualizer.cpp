// native-core-virtualizer.cpp
//
// Native half of the Virtual CPU (vCPU) subsystem. C++20, NDK 26+, arm64.
//
// What it does
//   * Parses the topology / cache strings directly in native memory (hand written tokenizer, no regex).
//   * Runs one POSIX worker thread per virtual core. Clusters whose policy is real-time (DEADLINE, FIFO, RR)
//     are "performance" clusters: every worker is hard-pinned to one host CPU and escalated to the strongest
//     scheduling class the OS grants. All other clusters are "efficiency" clusters: soft-pinned to the
//     cluster's host CPUs and throttled with clock_nanosleep so the duty cycle tracks the configured FREQ.
//   * Models the cache hierarchy with heap regions sized from the cache string (private L1d ring, per-cluster
//     L1i and L2 regions, shared L3 region) and a std::atomic coherency directory that cross-cluster
//     traffic contends on.
//
// What it cannot do
//   An unprivileged app has no CAP_SYS_NICE, so SCHED_DEADLINE / SCHED_FIFO / SCHED_RR requests are normally
//   refused with EPERM. The escalation ladder then falls back to nice -20 and finally to the default class;
//   the outcome is reported through nativeSnapshotStats(). Nothing in here changes what other processes see.
//
// Safety rules
//   * Every worker is duty-cycled (<= 5 %) and sleeps to an absolute deadline, so even a real-time worker
//     cannot monopolise a CPU.
//   * Spin waits are bounded and yield, so a real-time spinner cannot livelock a lower priority lock holder.
//   * Parsers, thread bodies and JNI entry points are wrapped in try/catch; pointers, lengths and syscall
//     results are checked before use.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <jni.h>
#include <android/log.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define VC_TAG "VCpuCore"
#define VLOGI(...) __android_log_print(ANDROID_LOG_INFO, VC_TAG, __VA_ARGS__)
#define VLOGW(...) __android_log_print(ANDROID_LOG_WARN, VC_TAG, __VA_ARGS__)
#define VLOGE(...) __android_log_print(ANDROID_LOG_ERROR, VC_TAG, __VA_ARGS__)

namespace vcpu {

// Layout of nativeSnapshotStats(); keep in sync with NativeStats.fromArray() in NativeCore.kt.
//  0 hostCores      1 virtualCores   2 threadsRunning  3 affinityOk      4 affinityFailed
//  5 schedDeadline  6 schedFifo      7 schedRr         8 schedNice       9 schedDefault
// 10 ticks         11 l1 ns*1000    12 l2 ns*1000     13 l3 ns*1000
// 14 coherencyTransfers  15 coherencyTimeouts  16 warmBytes  17 busyNs
constexpr size_t kStatCount = 18;

namespace {

constexpr size_t kCacheLine = 64;
constexpr size_t kMaxWarmBytes = size_t{8} << 20;     // bytes of a region that are first-touched and chased
constexpr size_t kMaxConfigBytes = 4096;
constexpr size_t kMaxMemFdBytes = size_t{1} << 20;
constexpr size_t kWorkerStackBytes = size_t{256} << 10;
constexpr uint64_t kPerformancePeriodNs = 10'000'000ull;  // 10 ms
constexpr uint64_t kEfficiencyPeriodNs = 20'000'000ull;   // 20 ms
constexpr double kBaseDuty = 0.04;                        // busy fraction at the fastest cluster frequency
constexpr double kMaxDuty = 0.05;                         // hard ceiling for every worker
constexpr uint64_t kMinBusyNs = 50'000ull;
constexpr uint64_t kCoherencyTimeoutNs = 200'000ull;      // longest a worker spins for the directory line
constexpr uint64_t kCoherencyHopNs = 60ull;               // modelled cross-cluster ownership transfer cost
constexpr int kSchedDeadlinePolicy = 6;                   // SCHED_DEADLINE (absent from bionic headers)

// ---------------------------------------------------------------------------------------------
// Time, CPU and thread helpers
// ---------------------------------------------------------------------------------------------

inline uint64_t to_ns(const timespec& t) noexcept {
  return static_cast<uint64_t>(t.tv_sec) * 1'000'000'000ull + static_cast<uint64_t>(t.tv_nsec);
}

inline uint64_t now_ns() noexcept {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return to_ns(ts);
}

inline uint64_t thread_cpu_ns() noexcept {
  timespec ts{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return to_ns(ts);
}

inline void add_ns(timespec& t, uint64_t ns) noexcept {
  t.tv_sec += static_cast<time_t>(ns / 1'000'000'000ull);
  t.tv_nsec += static_cast<long>(ns % 1'000'000'000ull);
  if (t.tv_nsec >= 1'000'000'000L) {
    t.tv_nsec -= 1'000'000'000L;
    ++t.tv_sec;
  }
}

inline pid_t current_tid() noexcept { return static_cast<pid_t>(syscall(SYS_gettid)); }

inline void cpu_relax() noexcept {
#if defined(__aarch64__)
  __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
  __asm__ __volatile__("pause" ::: "memory");
#else
  std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

// Sleeps until an absolute CLOCK_MONOTONIC deadline; absolute sleeping keeps the period free of drift.
void sleep_until(const timespec& deadline, const std::atomic<bool>& stop) noexcept {
  while (!stop.load(std::memory_order_acquire)) {
    const int rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr);
    if (rc != EINTR) return;
  }
}

struct XorShift64 {
  explicit XorShift64(uint64_t seed) noexcept : state(seed != 0 ? seed : 0x9E3779B97F4A7C15ull) {}
  uint64_t next() noexcept {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  }
  uint64_t state;
};

// ---------------------------------------------------------------------------------------------
// Tokenizer for the configuration strings
// ---------------------------------------------------------------------------------------------

class ConfigError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

inline bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string_view trim(std::string_view s) noexcept {
  while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
  return s;
}

std::vector<std::string_view> split(std::string_view s, char delimiter) {
  std::vector<std::string_view> out;
  size_t start = 0;
  while (start <= s.size()) {
    size_t end = s.find(delimiter, start);
    if (end == std::string_view::npos) end = s.size();
    const std::string_view token = trim(s.substr(start, end - start));
    if (!token.empty()) out.push_back(token);
    start = end + 1;
  }
  return out;
}

struct KeyValue {
  std::string_view key;
  std::string_view value;
};

KeyValue split_kv(std::string_view token) {
  const size_t eq = token.find('=');
  if (eq == std::string_view::npos || eq == 0 || eq + 1 >= token.size()) {
    throw ConfigError("malformed token '" + std::string(token) + "'");
  }
  return KeyValue{trim(token.substr(0, eq)), trim(token.substr(eq + 1))};
}

inline char upper(char c) noexcept {
  return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (upper(a[i]) != upper(b[i])) return false;
  }
  return true;
}

inline bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

uint64_t parse_u64(std::string_view s, const char* what) {
  uint64_t value = 0;
  const char* first = s.data();
  const char* last = first + s.size();
  const auto result = std::from_chars(first, last, value);
  if (s.empty() || result.ec != std::errc() || result.ptr != last) {
    throw ConfigError(std::string("invalid ") + what + " '" + std::string(s) + "'");
  }
  return value;
}

uint64_t parse_size(std::string_view s) {
  size_t digits = 0;
  while (digits < s.size() && is_digit(s[digits])) ++digits;
  if (digits == 0 || digits > 9) throw ConfigError("invalid size '" + std::string(s) + "'");
  const uint64_t amount = parse_u64(s.substr(0, digits), "size");
  const std::string_view unit = s.substr(digits);
  unsigned shift = 0;
  if (iequals(unit, "B")) {
    shift = 0;
  } else if (iequals(unit, "KB")) {
    shift = 10;
  } else if (iequals(unit, "MB")) {
    shift = 20;
  } else if (iequals(unit, "GB")) {
    shift = 30;
  } else {
    throw ConfigError("invalid size unit in '" + std::string(s) + "'");
  }
  const uint64_t bytes = amount << shift;
  if (bytes == 0 || bytes > (uint64_t{1} << 33)) throw ConfigError("size out of range '" + std::string(s) + "'");
  return bytes;
}

double parse_flops(std::string_view s) {
  size_t i = 0;
  double value = 0.0;
  while (i < s.size() && is_digit(s[i])) {
    value = value * 10.0 + static_cast<double>(s[i] - '0');
    ++i;
  }
  if (i == 0) throw ConfigError("invalid FLOPS value '" + std::string(s) + "'");
  if (i < s.size() && s[i] == '.') {
    ++i;
    double scale = 0.1;
    size_t fraction_digits = 0;
    while (i < s.size() && is_digit(s[i])) {
      value += static_cast<double>(s[i] - '0') * scale;
      scale *= 0.1;
      ++i;
      ++fraction_digits;
    }
    if (fraction_digits == 0) throw ConfigError("invalid FLOPS value '" + std::string(s) + "'");
  }
  std::string_view unit = s.substr(i);
  double multiplier = 1.0;
  if (unit.size() == 6) {
    switch (upper(unit.front())) {
      case 'K': multiplier = 1e3; break;
      case 'M': multiplier = 1e6; break;
      case 'G': multiplier = 1e9; break;
      case 'T': multiplier = 1e12; break;
      case 'P': multiplier = 1e15; break;
      default: throw ConfigError("invalid FLOPS prefix in '" + std::string(s) + "'");
    }
    unit.remove_prefix(1);
  }
  if (!iequals(unit, "FLOPS")) throw ConfigError("invalid FLOPS unit in '" + std::string(s) + "'");
  return value * multiplier;
}

enum class Policy { Normal, Batch, Idle, Fifo, RoundRobin, Deadline };

Policy parse_policy(std::string_view s) {
  if (iequals(s, "SCHED_NORMAL")) return Policy::Normal;
  if (iequals(s, "SCHED_BATCH")) return Policy::Batch;
  if (iequals(s, "SCHED_IDLE")) return Policy::Idle;
  if (iequals(s, "SCHED_FIFO")) return Policy::Fifo;
  if (iequals(s, "SCHED_RR")) return Policy::RoundRobin;
  if (iequals(s, "SCHED_DEADLINE")) return Policy::Deadline;
  throw ConfigError("unknown scheduling policy '" + std::string(s) + "'");
}

constexpr bool is_realtime(Policy p) noexcept {
  return p == Policy::Fifo || p == Policy::RoundRobin || p == Policy::Deadline;
}

struct ClusterSpec {
  int index = 0;
  std::string type;
  int count = 0;
  uint64_t freq_khz = 0;
  int first_cpu = 0;
  int last_cpu = 0;
  Policy policy = Policy::Normal;
};

struct TopologySpec {
  std::string arch;
  std::vector<ClusterSpec> clusters;

  int total_cores() const noexcept {
    int total = 0;
    for (const ClusterSpec& c : clusters) total += c.count;
    return total;
  }
};

struct CacheSpec {
  uint64_t l1d = 0;
  uint64_t l1i = 0;
  uint64_t l3 = 0;
  std::vector<uint64_t> l2;  // indexed by cluster
  double npu_flops = 0.0;
  std::string gpu;
};

struct VirtualConfig {
  TopologySpec topology;
  CacheSpec cache;
  int host_cores = 1;
};

TopologySpec parse_topology(std::string_view raw) {
  if (raw.empty() || raw.size() > kMaxConfigBytes) throw ConfigError("topology string is empty or too long");

  TopologySpec spec;
  int declared = -1;

  for (const std::string_view token : split(raw, ';')) {
    const std::vector<std::string_view> fields = split(token, ':');
    if (fields.empty()) continue;
    const KeyValue head = split_kv(fields[0]);

    if (head.key == "SYS_ARCH") {
      if (!head.value.starts_with("ARM64-V")) throw ConfigError("SYS_ARCH must start with ARM64-V");
      spec.arch.assign(head.value);
    } else if (head.key == "CLUSTERS") {
      const uint64_t n = parse_u64(head.value, "CLUSTERS");
      if (n < 1 || n > 32) throw ConfigError("CLUSTERS out of range");
      declared = static_cast<int>(n);
    } else if (head.key.size() >= 7 && head.key.front() == 'C' && head.key.ends_with("_TYPE")) {
      ClusterSpec cluster;
      const uint64_t index = parse_u64(head.key.substr(1, head.key.size() - 6), "cluster index");
      if (index > 31) throw ConfigError("cluster index out of range");
      cluster.index = static_cast<int>(index);
      cluster.type.assign(head.value);

      bool has_count = false, has_freq = false, has_affinity = false, has_policy = false;
      for (size_t i = 1; i < fields.size(); ++i) {
        const KeyValue kv = split_kv(fields[i]);
        if (kv.key == "COUNT") {
          const uint64_t n = parse_u64(kv.value, "COUNT");
          if (n < 1 || n > 256) throw ConfigError("COUNT out of range");
          cluster.count = static_cast<int>(n);
          has_count = true;
        } else if (kv.key == "FREQ") {
          cluster.freq_khz = parse_u64(kv.value, "FREQ");
          if (cluster.freq_khz == 0 || cluster.freq_khz > 20'000'000ull) throw ConfigError("FREQ out of range");
          has_freq = true;
        } else if (kv.key == "AFFINITY") {
          const size_t dash = kv.value.find('-');
          const uint64_t first =
              parse_u64(dash == std::string_view::npos ? kv.value : kv.value.substr(0, dash), "AFFINITY");
          const uint64_t last =
              dash == std::string_view::npos ? first : parse_u64(kv.value.substr(dash + 1), "AFFINITY");
          if (first > 1023 || last > 1023 || last < first) throw ConfigError("AFFINITY range invalid");
          cluster.first_cpu = static_cast<int>(first);
          cluster.last_cpu = static_cast<int>(last);
          has_affinity = true;
        } else if (kv.key == "POLICY") {
          cluster.policy = parse_policy(kv.value);
          has_policy = true;
        } else {
          throw ConfigError("unknown cluster attribute '" + std::string(kv.key) + "'");
        }
      }
      if (!(has_count && has_freq && has_affinity && has_policy)) {
        throw ConfigError("cluster C" + std::to_string(cluster.index) + " is missing attributes");
      }
      if (cluster.last_cpu - cluster.first_cpu + 1 != cluster.count) {
        throw ConfigError("AFFINITY does not match COUNT in cluster C" + std::to_string(cluster.index));
      }
      spec.clusters.push_back(std::move(cluster));
    } else {
      throw ConfigError("unsupported topology key '" + std::string(head.key) + "'");
    }
  }

  if (spec.arch.empty()) throw ConfigError("SYS_ARCH missing");
  if (declared < 0) throw ConfigError("CLUSTERS missing");
  if (static_cast<int>(spec.clusters.size()) != declared) {
    throw ConfigError("CLUSTERS does not match the number of cluster definitions");
  }
  std::sort(spec.clusters.begin(), spec.clusters.end(),
            [](const ClusterSpec& a, const ClusterSpec& b) { return a.index < b.index; });
  int next_cpu = 0;
  for (size_t i = 0; i < spec.clusters.size(); ++i) {
    const ClusterSpec& c = spec.clusters[i];
    if (c.index != static_cast<int>(i)) throw ConfigError("cluster indexes must be contiguous from C0");
    if (c.first_cpu != next_cpu) throw ConfigError("cluster AFFINITY ranges must be contiguous from cpu0");
    next_cpu = c.last_cpu + 1;
  }
  return spec;
}

CacheSpec parse_cache(std::string_view raw, size_t cluster_count) {
  if (raw.empty() || raw.size() > kMaxConfigBytes) throw ConfigError("cache string is empty or too long");

  CacheSpec cache;
  cache.l2.assign(cluster_count, 0);

  for (const std::string_view token : split(raw, ';')) {
    for (const std::string_view field : split(token, ':')) {
      const KeyValue kv = split_kv(field);
      if (kv.key == "L1d") {
        cache.l1d = parse_size(kv.value);
      } else if (kv.key == "L1i") {
        cache.l1i = parse_size(kv.value);
      } else if (kv.key == "L3_SLC") {
        cache.l3 = parse_size(kv.value);
      } else if (kv.key == "NPU_FLOPS") {
        cache.npu_flops = parse_flops(kv.value);
      } else if (kv.key == "VIRTUAL_GPU") {
        cache.gpu.assign(kv.value);
      } else if (kv.key.starts_with("L2_C")) {
        const uint64_t index = parse_u64(kv.key.substr(4), "L2 cluster index");
        if (index >= cluster_count) throw ConfigError("L2 entry refers to an unknown cluster");
        cache.l2[static_cast<size_t>(index)] = parse_size(kv.value);
      } else {
        throw ConfigError("unsupported cache key '" + std::string(kv.key) + "'");
      }
    }
  }

  if (cache.l1d == 0 || cache.l1i == 0 || cache.l3 == 0) throw ConfigError("L1d, L1i and L3_SLC are required");
  for (const uint64_t bytes : cache.l2) {
    if (bytes == 0) throw ConfigError("every cluster needs an L2 entry");
  }
  return cache;
}

VirtualConfig build_config(std::string_view topology, std::string_view cache) {
  VirtualConfig cfg;
  cfg.topology = parse_topology(topology);
  cfg.cache = parse_cache(cache, cfg.topology.clusters.size());
  const int host = get_nprocs();
  cfg.host_cores = host > 0 ? host : 1;
  return cfg;
}

// ---------------------------------------------------------------------------------------------
// Heap regions that stand in for the cache levels
// ---------------------------------------------------------------------------------------------

class AlignedBuffer {
 public:
  AlignedBuffer() noexcept = default;

  explicit AlignedBuffer(size_t bytes) {
    if (bytes == 0) return;
    const size_t rounded = (bytes + kCacheLine - 1) & ~(kCacheLine - 1);
    void* memory = nullptr;
    if (posix_memalign(&memory, kCacheLine, rounded) != 0 || memory == nullptr) throw std::bad_alloc();
    data_ = static_cast<uint8_t*>(memory);
    size_ = rounded;
  }

  ~AlignedBuffer() { std::free(data_); }

  AlignedBuffer(const AlignedBuffer&) = delete;
  AlignedBuffer& operator=(const AlignedBuffer&) = delete;

  AlignedBuffer(AlignedBuffer&& other) noexcept
      : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)) {}

  AlignedBuffer& operator=(AlignedBuffer&& other) noexcept {
    if (this != &other) {
      std::free(data_);
      data_ = std::exchange(other.data_, nullptr);
      size_ = std::exchange(other.size_, 0);
    }
    return *this;
  }

  uint8_t* data() noexcept { return data_; }
  const uint8_t* data() const noexcept { return data_; }
  size_t size() const noexcept { return size_; }

 private:
  uint8_t* data_ = nullptr;
  size_t size_ = 0;
};

// A heap chunk sized from the cache string. The first kMaxWarmBytes are first-touched and linked into one
// random cycle (Sattolo shuffle), so a dependent-load walk over it exposes the latency of whichever host
// cache level the working set lands in. The rest of the chunk stays untouched (no resident memory).
class ChaseRegion {
 public:
  explicit ChaseRegion(size_t bytes) : buffer_(bytes) {
    warm_lines_ = std::min(buffer_.size(), kMaxWarmBytes) / kCacheLine;
  }

  ChaseRegion(const ChaseRegion&) = delete;
  ChaseRegion& operator=(const ChaseRegion&) = delete;

  bool ready() const noexcept { return ready_.load(std::memory_order_acquire); }
  size_t warm_bytes() const noexcept { return ready() ? warm_lines_ * kCacheLine : 0; }

  // Builds the ring. Returns early (region stays not ready) when `stop` is raised.
  void build(uint64_t seed, const std::atomic<bool>& stop) {
    if (ready() || warm_lines_ < 2) return;

    std::vector<uint32_t> order(warm_lines_);
    std::iota(order.begin(), order.end(), 0u);
    XorShift64 rng(seed);
    for (size_t i = warm_lines_ - 1; i > 0; --i) {
      std::swap(order[i], order[static_cast<size_t>(rng.next() % i)]);
    }

    uint8_t* base = buffer_.data();
    for (size_t k = 0; k < warm_lines_; ++k) {
      if ((k & 0x3FFFu) == 0 && stop.load(std::memory_order_acquire)) return;
      const uint32_t next = order[(k + 1) % warm_lines_];
      std::memcpy(base + static_cast<size_t>(order[k]) * kCacheLine, &next, sizeof(next));
    }
    ready_.store(true, std::memory_order_release);
  }

  // `steps` dependent loads starting at line `index`; returns the line reached.
  uint32_t chase(uint32_t index, size_t steps) const noexcept {
    const uint8_t* base = buffer_.data();
    for (size_t i = 0; i < steps; ++i) {
      index = *reinterpret_cast<const volatile uint32_t*>(base + static_cast<size_t>(index) * kCacheLine);
    }
    return index;
  }

  // Sequential read of one byte per line: stands in for an instruction-cache footprint sweep.
  uint64_t sweep() const noexcept {
    if (!ready()) return 0;
    uint64_t sum = 0;
    const uint8_t* base = buffer_.data();
    for (size_t line = 0; line < warm_lines_; ++line) {
      sum += *reinterpret_cast<const volatile uint8_t*>(base + line * kCacheLine);
    }
    return sum;
  }

 private:
  AlignedBuffer buffer_;
  size_t warm_lines_ = 0;
  std::atomic<bool> ready_{false};
};

// One shared cache line that every cluster contends on. Taking it from another cluster counts as an
// ownership transfer and costs kCoherencyHopNs. The spin is bounded and yields, so a real-time worker
// cannot livelock a lower priority lock holder; on timeout the touch is simply skipped.
class CoherencyDirectory {
 public:
  bool touch(int cluster, uint64_t timeout_ns, uint64_t hop_ns) noexcept {
    const uint64_t started = now_ns();
    uint32_t expected = 0;
    unsigned spins = 0;
    while (!line_.lock.compare_exchange_weak(expected, 1u, std::memory_order_acquire,
                                             std::memory_order_relaxed)) {
      expected = 0;
      if ((++spins & 0x3Fu) == 0) {
        if (now_ns() - started > timeout_ns) {
          line_.timeouts.fetch_add(1, std::memory_order_relaxed);
          return false;
        }
        sched_yield();
      } else {
        cpu_relax();
      }
    }

    const int32_t previous = line_.owner.exchange(cluster, std::memory_order_relaxed);
    if (previous >= 0 && previous != cluster) {
      line_.transfers.fetch_add(1, std::memory_order_relaxed);
      const uint64_t until = now_ns() + hop_ns;
      while (now_ns() < until) cpu_relax();
    }
    line_.payload += 1;
    line_.lock.store(0u, std::memory_order_release);
    return true;
  }

  uint64_t transfers() const noexcept { return line_.transfers.load(std::memory_order_relaxed); }
  uint64_t timeouts() const noexcept { return line_.timeouts.load(std::memory_order_relaxed); }

  void reset() noexcept {
    line_.lock.store(0u, std::memory_order_relaxed);
    line_.owner.store(-1, std::memory_order_relaxed);
    line_.transfers.store(0, std::memory_order_relaxed);
    line_.timeouts.store(0, std::memory_order_relaxed);
  }

 private:
  struct alignas(kCacheLine) Line {
    std::atomic<uint32_t> lock{0};
    std::atomic<int32_t> owner{-1};
    std::atomic<uint64_t> transfers{0};
    std::atomic<uint64_t> timeouts{0};
    uint64_t payload = 0;  // guarded by `lock`
  };
  Line line_;
};

struct Stats {
  std::atomic<uint32_t> host_cores{0};
  std::atomic<uint32_t> virtual_cores{0};
  std::atomic<uint32_t> threads_running{0};
  std::atomic<uint32_t> affinity_ok{0};
  std::atomic<uint32_t> affinity_failed{0};
  std::array<std::atomic<uint32_t>, 5> sched{};  // indexed by SchedMode
  std::atomic<uint64_t> ticks{0};
  std::atomic<uint64_t> busy_ns{0};
  std::atomic<uint64_t> l1_ns_x1000{0};
  std::atomic<uint64_t> l2_ns_x1000{0};
  std::atomic<uint64_t> l3_ns_x1000{0};

  void reset() noexcept {
    host_cores.store(0, std::memory_order_relaxed);
    virtual_cores.store(0, std::memory_order_relaxed);
    threads_running.store(0, std::memory_order_relaxed);
    affinity_ok.store(0, std::memory_order_relaxed);
    affinity_failed.store(0, std::memory_order_relaxed);
    for (auto& slot : sched) slot.store(0, std::memory_order_relaxed);
    ticks.store(0, std::memory_order_relaxed);
    busy_ns.store(0, std::memory_order_relaxed);
    l1_ns_x1000.store(0, std::memory_order_relaxed);
    l2_ns_x1000.store(0, std::memory_order_relaxed);
    l3_ns_x1000.store(0, std::memory_order_relaxed);
  }
};

inline void ema_update(std::atomic<uint64_t>& slot, uint64_t sample_x1000) noexcept {
  const uint64_t old = slot.load(std::memory_order_relaxed);
  slot.store(old == 0 ? sample_x1000 : (old * 7 + sample_x1000) / 8, std::memory_order_relaxed);
}

// Average nanoseconds per dependent load, times 1000.
uint64_t measure_x1000(const ChaseRegion& region, uint32_t& cursor, size_t steps) noexcept {
  const uint64_t started = now_ns();
  cursor = region.chase(cursor, steps);
  const uint64_t elapsed = now_ns() - started;
  return elapsed * 1000ull / steps;
}

std::atomic<uint64_t> g_sink{0};  // keeps the synthetic workload from being optimised away

// Integer + floating point mix, run until the wall clock reaches `deadline_ns`.
void spin_compute(XorShift64& rng, uint64_t deadline_ns) noexcept {
  double acc = 1.0;
  uint64_t x = rng.next();
  do {
    for (int i = 0; i < 128; ++i) {
      x ^= x << 13;
      x ^= x >> 7;
      x ^= x << 17;
      acc = acc * 1.0000001 + static_cast<double>(x & 0xFFu) * 1e-9;
    }
  } while (now_ns() < deadline_ns);
  g_sink.store(x ^ static_cast<uint64_t>(acc), std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------------------------
// Host CPU discovery, affinity and scheduling
// ---------------------------------------------------------------------------------------------

enum class SchedMode : int { Default = 0, Nice = 1, RoundRobin = 2, Fifo = 3, Deadline = 4 };

struct KernelSchedAttr {  // mirrors struct sched_attr (SCHED_ATTR_SIZE_VER0, 48 bytes)
  uint32_t size;
  uint32_t sched_policy;
  uint64_t sched_flags;
  int32_t sched_nice;
  uint32_t sched_priority;
  uint64_t sched_runtime;
  uint64_t sched_deadline;
  uint64_t sched_period;
};

std::vector<int> allowed_cpus() {
  std::vector<int> cpus;
  cpu_set_t set;
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof(set), &set) == 0) {
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
      if (CPU_ISSET(cpu, &set)) cpus.push_back(cpu);
    }
  }
  if (cpus.empty()) {
    const int online = std::max(1, get_nprocs());
    for (int cpu = 0; cpu < online && cpu < CPU_SETSIZE; ++cpu) cpus.push_back(cpu);
  }
  return cpus;
}

uint64_t read_cpu_max_khz(int cpu) {
  char path[96];
  std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  char buffer[32] = {};
  const ssize_t n = read(fd, buffer, sizeof(buffer) - 1);
  close(fd);
  if (n <= 0) return 0;
  uint64_t value = 0;
  const auto result = std::from_chars(buffer, buffer + n, value);
  return result.ec == std::errc() ? value : 0;
}

// Host CPUs ordered fastest to slowest by cpuinfo_max_freq. When sysfs is unreadable (or reports nothing)
// the order is simply ascending, which makes the mapping the literal AFFINITY indexes of the topology.
std::vector<int> rank_host_cpus() {
  const std::vector<int> allowed = allowed_cpus();
  std::vector<std::pair<uint64_t, int>> scored;
  scored.reserve(allowed.size());
  bool any_known = false;
  for (const int cpu : allowed) {
    const uint64_t khz = read_cpu_max_khz(cpu);
    any_known = any_known || khz != 0;
    scored.emplace_back(khz, cpu);
  }
  if (any_known) {
    std::stable_sort(scored.begin(), scored.end(),
                     [](const auto& a, const auto& b) { return a.first > b.first; });
  }
  std::vector<int> ranked;
  ranked.reserve(scored.size());
  for (const auto& entry : scored) ranked.push_back(entry.second);
  return ranked;
}

// Returns 0 on success or the errno of the failure.
int pin_current_thread(const std::vector<int>& cpus) noexcept {
  cpu_set_t set;
  CPU_ZERO(&set);
  size_t added = 0;
  for (const int cpu : cpus) {
    if (cpu >= 0 && cpu < CPU_SETSIZE) {
      CPU_SET(cpu, &set);
      ++added;
    }
  }
  if (added == 0) return EINVAL;
  return sched_setaffinity(current_tid(), sizeof(set), &set) == 0 ? 0 : errno;
}

bool try_deadline() noexcept {
#ifdef __NR_sched_setattr
  KernelSchedAttr attr{};
  attr.size = sizeof(attr);
  attr.sched_policy = kSchedDeadlinePolicy;
  attr.sched_runtime = 800'000ull;  // 0.8 ms of every 10 ms
  attr.sched_deadline = kPerformancePeriodNs;
  attr.sched_period = kPerformancePeriodNs;
  return syscall(__NR_sched_setattr, 0, &attr, 0u) == 0;
#else
  return false;
#endif
}

bool try_realtime(int policy) noexcept {
  sched_param param{};
  param.sched_priority = sched_get_priority_max(policy);
  return pthread_setschedparam(pthread_self(), policy, &param) == 0;
}

// Escalation ladder for performance workers: DEADLINE (if configured), FIFO and RR at maximum priority,
// then nice -20, then the default class. Unprivileged processes normally end up on the last two rungs.
SchedMode escalate_current_thread(Policy wanted) noexcept {
  if (wanted == Policy::Deadline && try_deadline()) return SchedMode::Deadline;
  if (wanted == Policy::RoundRobin) {
    if (try_realtime(SCHED_RR)) return SchedMode::RoundRobin;
    if (try_realtime(SCHED_FIFO)) return SchedMode::Fifo;
  } else {
    if (try_realtime(SCHED_FIFO)) return SchedMode::Fifo;
    if (try_realtime(SCHED_RR)) return SchedMode::RoundRobin;
  }
  if (setpriority(PRIO_PROCESS, static_cast<id_t>(current_tid()), -20) == 0) return SchedMode::Nice;
  return SchedMode::Default;
}

SchedMode apply_regular_policy(Policy wanted) noexcept {
  int policy = SCHED_OTHER;
  if (wanted == Policy::Batch) policy = SCHED_BATCH;
  if (wanted == Policy::Idle) policy = SCHED_IDLE;
  if (policy != SCHED_OTHER) {
    sched_param param{};
    param.sched_priority = 0;
    if (sched_setscheduler(current_tid(), policy, &param) != 0) {
      VLOGW("sched_setscheduler(%d) refused, errno %d", policy, errno);
    }
  }
  return SchedMode::Default;
}

bool spawn(pthread_t* out, void* (*entry)(void*), void* arg) noexcept {
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) != 0) return false;
  pthread_attr_setstacksize(&attr, kWorkerStackBytes);
  const int rc = pthread_create(out, &attr, entry, arg);
  pthread_attr_destroy(&attr);
  return rc == 0;
}

// ---------------------------------------------------------------------------------------------
// Runtime
// ---------------------------------------------------------------------------------------------

struct WorkerPlan {
  int vcpu = 0;
  int cluster = 0;
  bool performance = false;
  Policy policy = Policy::Normal;
  std::vector<int> host_cpus;  // one entry = hard pin, several = soft affinity mask
  double duty = kBaseDuty;
  uint64_t period_ns = kEfficiencyPeriodNs;
};

class VirtualRuntime;

struct WorkerContext {
  VirtualRuntime* runtime;
  WorkerPlan plan;
};

void* worker_entry(void* raw) noexcept;
void* builder_entry(void* raw) noexcept;

class VirtualRuntime {
 public:
  static VirtualRuntime& instance() {
    // Intentionally leaked: worker threads must never race static destruction at process exit.
    static VirtualRuntime* const runtime = new VirtualRuntime();
    return *runtime;
  }

  // Starts the pool and returns immediately; workers warm up on their own threads.
  bool boot(VirtualConfig cfg) {
    std::lock_guard<std::mutex> lock(lifecycle_);
    if (running_ || !threads_.empty() || builder_started_) teardown_locked();

    try {
      cfg_ = std::move(cfg);
      stop_.store(false, std::memory_order_release);
      stats_.reset();
      directory_.reset();
      stats_.host_cores.store(static_cast<uint32_t>(cfg_.host_cores), std::memory_order_relaxed);
      stats_.virtual_cores.store(static_cast<uint32_t>(cfg_.topology.total_cores()), std::memory_order_relaxed);

      build_memory_model();
      const std::vector<WorkerPlan> plans = build_plans();

      threads_.reserve(plans.size());
      for (const WorkerPlan& plan : plans) {
        auto context = std::make_unique<WorkerContext>(WorkerContext{this, plan});
        pthread_t thread{};
        if (!spawn(&thread, &worker_entry, context.get())) {
          throw std::runtime_error("pthread_create failed for vcpu" + std::to_string(plan.vcpu));
        }
        context.release();  // the worker owns its context now
        threads_.push_back(thread);
      }

      builder_started_ = spawn(&builder_, &builder_entry, this);
      if (!builder_started_) VLOGW("memory builder thread did not start; cache regions stay cold");

      running_ = true;
      VLOGI("booted: %zu workers, %d host cores, arch %s", threads_.size(), cfg_.host_cores,
            cfg_.topology.arch.c_str());
      return true;
    } catch (const std::exception& e) {
      VLOGE("boot failed: %s", e.what());
      teardown_locked();
      return false;
    } catch (...) {
      VLOGE("boot failed: unknown exception");
      teardown_locked();
      return false;
    }
  }

  void shutdown() {
    std::lock_guard<std::mutex> lock(lifecycle_);
    if (running_ || !threads_.empty() || builder_started_) {
      teardown_locked();
      VLOGI("shut down");
    }
  }

  bool snapshot(std::array<jlong, kStatCount>& out) {
    std::lock_guard<std::mutex> lock(lifecycle_);
    if (!running_) return false;

    const auto load32 = [](const std::atomic<uint32_t>& v) {
      return static_cast<jlong>(v.load(std::memory_order_relaxed));
    };
    const auto load64 = [](const std::atomic<uint64_t>& v) {
      return static_cast<jlong>(v.load(std::memory_order_relaxed));
    };

    size_t warm = 0;
    for (const auto& region : l2_) warm += region->warm_bytes();
    for (const auto& region : l1i_) warm += region->warm_bytes();
    if (l3_) warm += l3_->warm_bytes();

    out[0] = load32(stats_.host_cores);
    out[1] = load32(stats_.virtual_cores);
    out[2] = load32(stats_.threads_running);
    out[3] = load32(stats_.affinity_ok);
    out[4] = load32(stats_.affinity_failed);
    out[5] = load32(stats_.sched[static_cast<size_t>(SchedMode::Deadline)]);
    out[6] = load32(stats_.sched[static_cast<size_t>(SchedMode::Fifo)]);
    out[7] = load32(stats_.sched[static_cast<size_t>(SchedMode::RoundRobin)]);
    out[8] = load32(stats_.sched[static_cast<size_t>(SchedMode::Nice)]);
    out[9] = load32(stats_.sched[static_cast<size_t>(SchedMode::Default)]);
    out[10] = load64(stats_.ticks);
    out[11] = load64(stats_.l1_ns_x1000);
    out[12] = load64(stats_.l2_ns_x1000);
    out[13] = load64(stats_.l3_ns_x1000);
    out[14] = static_cast<jlong>(directory_.transfers());
    out[15] = static_cast<jlong>(directory_.timeouts());
    out[16] = static_cast<jlong>(warm);
    out[17] = load64(stats_.busy_ns);
    return true;
  }

  void run_worker(const WorkerPlan& plan) {
    stats_.threads_running.fetch_add(1, std::memory_order_relaxed);
    struct OnExit {
      std::atomic<uint32_t>& counter;
      ~OnExit() { counter.fetch_sub(1, std::memory_order_relaxed); }
    } on_exit{stats_.threads_running};

    char name[16];
    std::snprintf(name, sizeof(name), "vcpu-%d", plan.vcpu);
    prctl(PR_SET_NAME, name, 0, 0, 0);

    // 1. Affinity first, so the private region below is first-touched on the CPU this worker will use.
    const int pin_error = pin_current_thread(plan.host_cpus);
    if (pin_error == 0) {
      stats_.affinity_ok.fetch_add(1, std::memory_order_relaxed);
    } else {
      stats_.affinity_failed.fetch_add(1, std::memory_order_relaxed);
      VLOGW("vcpu%d: sched_setaffinity refused, errno %d", plan.vcpu, pin_error);
    }

    // 2. Private L1d region, built at normal priority (a real-time thread must never do bulk work).
    ChaseRegion l1d(cfg_.cache.l1d);
    l1d.build(0xA5A5ull + static_cast<uint64_t>(plan.vcpu), stop_);

    // 3. Scheduling class.
    const SchedMode mode = plan.performance ? escalate_current_thread(plan.policy)
                                            : apply_regular_policy(plan.policy);
    stats_.sched[static_cast<size_t>(mode)].fetch_add(1, std::memory_order_relaxed);

    ChaseRegion& l2 = *l2_[static_cast<size_t>(plan.cluster)];
    ChaseRegion& l1i = *l1i_[static_cast<size_t>(plan.cluster)];
    uint32_t cursor_l1 = 0, cursor_l2 = 0, cursor_l3 = 0;

    // 4. Periodic loop with a bounded busy budget per period.
    const uint64_t period = plan.period_ns;
    const uint64_t desired_busy = static_cast<uint64_t>(static_cast<double>(period) * plan.duty);
    const uint64_t busy_cap = static_cast<uint64_t>(static_cast<double>(period) * kMaxDuty);
    uint64_t busy_budget = std::clamp(desired_busy, kMinBusyNs, busy_cap);

    XorShift64 rng(0x9E37ull * (static_cast<uint64_t>(plan.vcpu) + 1));
    timespec next{};
    clock_gettime(CLOCK_MONOTONIC, &next);
    uint64_t sequence = 0;

    while (!stop_.load(std::memory_order_acquire)) {
      const uint64_t wall_start = now_ns();
      const uint64_t cpu_start = thread_cpu_ns();

      if (l1d.ready()) ema_update(stats_.l1_ns_x1000, measure_x1000(l1d, cursor_l1, 1024));
      if (l2.ready()) ema_update(stats_.l2_ns_x1000, measure_x1000(l2, cursor_l2, 512));
      if ((sequence & 3u) == 0 && l3_->ready()) {
        ema_update(stats_.l3_ns_x1000, measure_x1000(*l3_, cursor_l3, 256));
      }
      if ((sequence & 15u) == 0) (void)l1i.sweep();
      directory_.touch(plan.cluster, kCoherencyTimeoutNs, kCoherencyHopNs);

      spin_compute(rng, wall_start + busy_budget);

      const uint64_t used = thread_cpu_ns() - cpu_start;
      stats_.busy_ns.fetch_add(used, std::memory_order_relaxed);
      stats_.ticks.fetch_add(1, std::memory_order_relaxed);
      ++sequence;

      if (!plan.performance) {
        // Throttle controller: steer the measured CPU time per period onto the duty target. Preemption
        // by other host load shows up as a shortfall and is compensated, up to the hard cap.
        const int64_t error = static_cast<int64_t>(desired_busy) - static_cast<int64_t>(used);
        const int64_t adjusted = static_cast<int64_t>(busy_budget) + error / 4;
        busy_budget = static_cast<uint64_t>(
            std::clamp<int64_t>(adjusted, static_cast<int64_t>(kMinBusyNs), static_cast<int64_t>(busy_cap)));
      }

      add_ns(next, period);
      if (now_ns() > to_ns(next) + 2 * period) clock_gettime(CLOCK_MONOTONIC, &next);  // overran: resync
      sleep_until(next, stop_);
    }
  }

  // Builds the L1i / L2 / L3 rings on a normal-priority helper thread so boot() can return at once.
  void run_memory_builder() {
    prctl(PR_SET_NAME, "vcpu-meminit", 0, 0, 0);
    for (size_t i = 0; i < l2_.size() && !stop_.load(std::memory_order_acquire); ++i) {
      l2_[i]->build(0xC0FFEEull + i, stop_);
      l1i_[i]->build(0x1EEDull + i, stop_);
    }
    if (!stop_.load(std::memory_order_acquire)) l3_->build(0x5CA1AB1Eull, stop_);
  }

 private:
  VirtualRuntime() = default;

  void teardown_locked() {
    stop_.store(true, std::memory_order_release);
    for (const pthread_t thread : threads_) pthread_join(thread, nullptr);
    threads_.clear();
    if (builder_started_) {
      pthread_join(builder_, nullptr);
      builder_started_ = false;
    }
    l2_.clear();
    l1i_.clear();
    l3_.reset();
    running_ = false;
  }

  // One L1i and one L2 region per cluster plus the shared L3, sized from the cache string. Allocation is
  // lazy at the OS level: nothing becomes resident until the builder first-touches the warm part.
  void build_memory_model() {
    l2_.clear();
    l1i_.clear();
    for (size_t cluster = 0; cluster < cfg_.topology.clusters.size(); ++cluster) {
      l2_.push_back(std::make_unique<ChaseRegion>(static_cast<size_t>(cfg_.cache.l2[cluster])));
      l1i_.push_back(std::make_unique<ChaseRegion>(static_cast<size_t>(cfg_.cache.l1i)));
    }
    l3_ = std::make_unique<ChaseRegion>(static_cast<size_t>(cfg_.cache.l3));
  }

  // Performance (real-time policy) clusters take the fastest host CPUs, the other clusters follow in
  // ranking order. Performance workers get a one-CPU mask (hard pin); efficiency workers share the mask
  // of their whole cluster. Virtual cores beyond the host core count wrap around.
  std::vector<WorkerPlan> build_plans() const {
    const std::vector<int> ranked = rank_host_cpus();
    uint64_t max_freq = 1;
    for (const ClusterSpec& c : cfg_.topology.clusters) max_freq = std::max(max_freq, c.freq_khz);

    std::vector<const ClusterSpec*> order;
    for (const ClusterSpec& c : cfg_.topology.clusters) {
      if (is_realtime(c.policy)) order.push_back(&c);
    }
    for (const ClusterSpec& c : cfg_.topology.clusters) {
      if (!is_realtime(c.policy)) order.push_back(&c);
    }

    std::vector<WorkerPlan> plans;
    size_t cursor = 0;
    for (const ClusterSpec* cluster : order) {
      std::vector<int> cluster_cpus;
      for (int i = 0; i < cluster->count; ++i) {
        cluster_cpus.push_back(ranked[(cursor + static_cast<size_t>(i)) % ranked.size()]);
      }
      cursor += static_cast<size_t>(cluster->count);

      const bool performance = is_realtime(cluster->policy);
      const double ratio = static_cast<double>(cluster->freq_khz) / static_cast<double>(max_freq);
      for (int i = 0; i < cluster->count; ++i) {
        WorkerPlan plan;
        plan.vcpu = cluster->first_cpu + i;
        plan.cluster = cluster->index;
        plan.performance = performance;
        plan.policy = cluster->policy;
        plan.host_cpus = performance ? std::vector<int>{cluster_cpus[static_cast<size_t>(i)]} : cluster_cpus;
        plan.duty = std::min(kMaxDuty, kBaseDuty * ratio);
        plan.period_ns = performance ? kPerformancePeriodNs : kEfficiencyPeriodNs;
        plans.push_back(std::move(plan));
      }
    }
    return plans;
  }

  std::mutex lifecycle_;
  VirtualConfig cfg_;
  bool running_ = false;
  bool builder_started_ = false;
  std::atomic<bool> stop_{false};
  std::vector<pthread_t> threads_;
  pthread_t builder_{};
  std::vector<std::unique_ptr<ChaseRegion>> l2_;   // per cluster
  std::vector<std::unique_ptr<ChaseRegion>> l1i_;  // per cluster
  std::unique_ptr<ChaseRegion> l3_;
  CoherencyDirectory directory_;
  Stats stats_;
};

void* worker_entry(void* raw) noexcept {
  std::unique_ptr<WorkerContext> context(static_cast<WorkerContext*>(raw));
  try {
    context->runtime->run_worker(context->plan);
  } catch (const std::exception& e) {
    VLOGE("vcpu%d aborted: %s", context->plan.vcpu, e.what());
  } catch (...) {
    VLOGE("vcpu%d aborted: unknown exception", context->plan.vcpu);
  }
  return nullptr;
}

void* builder_entry(void* raw) noexcept {
  try {
    static_cast<VirtualRuntime*>(raw)->run_memory_builder();
  } catch (const std::exception& e) {
    VLOGE("memory builder aborted: %s", e.what());
  } catch (...) {
    VLOGE("memory builder aborted: unknown exception");
  }
  return nullptr;
}

// ---------------------------------------------------------------------------------------------
// JNI helpers
// ---------------------------------------------------------------------------------------------

bool copy_jstring(JNIEnv* env, jstring text, std::string& out, size_t max_bytes) {
  const char* chars = env->GetStringUTFChars(text, nullptr);
  if (chars == nullptr) {
    if (env->ExceptionCheck()) env->ExceptionClear();
    return false;
  }
  const size_t length = strnlen(chars, max_bytes + 1);
  const bool fits = length <= max_bytes;
  if (fits) out.assign(chars, length);
  env->ReleaseStringUTFChars(text, chars);
  return fits;
}

// Anonymous, sealed, in-memory file holding `length` bytes: a real fd for consumers that cannot take a
// Java stream. Returns the fd (close-on-exec, read-only content) or -1.
int create_sealed_memfd(const char* name, const uint8_t* data, size_t length) noexcept {
  const int fd = static_cast<int>(syscall(__NR_memfd_create, name, MFD_CLOEXEC | MFD_ALLOW_SEALING));
  if (fd < 0) return -1;

  size_t written = 0;
  while (written < length) {
    const ssize_t n = write(fd, data + written, length - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return -1;
    }
    written += static_cast<size_t>(n);
  }
  if (lseek(fd, 0, SEEK_SET) < 0) {
    close(fd);
    return -1;
  }
  (void)fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE);
  return fd;
}

}  // namespace
}  // namespace vcpu

// ---------------------------------------------------------------------------------------------
// JNI exports
// ---------------------------------------------------------------------------------------------

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
  JNIEnv* env = nullptr;
  if (vm == nullptr || vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
  return JNI_VERSION_1_6;
}

// private native boolean nativeBootVirtualSubsystem(String topoConfig, String cacheConfig)
JNIEXPORT jboolean JNICALL Java_com_vcpu_subsystem_AdvancedVirtualCpuService_nativeBootVirtualSubsystem(
    JNIEnv* env, jobject /*thiz*/, jstring topology, jstring cache) {
  try {
    if (env == nullptr || topology == nullptr || cache == nullptr) {
      VLOGE("boot rejected: null argument");
      return JNI_FALSE;
    }
    std::string topology_text;
    std::string cache_text;
    if (!vcpu::copy_jstring(env, topology, topology_text, vcpu::kMaxConfigBytes) ||
        !vcpu::copy_jstring(env, cache, cache_text, vcpu::kMaxConfigBytes)) {
      VLOGE("boot rejected: configuration string unreadable or too long");
      return JNI_FALSE;
    }
    vcpu::VirtualConfig cfg = vcpu::build_config(topology_text, cache_text);
    return vcpu::VirtualRuntime::instance().boot(std::move(cfg)) ? JNI_TRUE : JNI_FALSE;
  } catch (const vcpu::ConfigError& e) {
    VLOGE("configuration rejected: %s", e.what());
  } catch (const std::exception& e) {
    VLOGE("boot failed: %s", e.what());
  } catch (...) {
    VLOGE("boot failed: unknown exception");
  }
  return JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_vcpu_subsystem_NativeCore_nativeShutdownVirtualSubsystem(JNIEnv* /*env*/,
                                                                                         jclass /*clazz*/) {
  try {
    vcpu::VirtualRuntime::instance().shutdown();
  } catch (...) {
    VLOGE("shutdown failed");
  }
}

JNIEXPORT jlongArray JNICALL Java_com_vcpu_subsystem_NativeCore_nativeSnapshotStats(JNIEnv* env,
                                                                                    jclass /*clazz*/) {
  try {
    if (env == nullptr) return nullptr;
    std::array<jlong, vcpu::kStatCount> values{};
    if (!vcpu::VirtualRuntime::instance().snapshot(values)) return nullptr;
    jlongArray result = env->NewLongArray(static_cast<jsize>(values.size()));
    if (result == nullptr) return nullptr;  // OutOfMemoryError is pending
    env->SetLongArrayRegion(result, 0, static_cast<jsize>(values.size()), values.data());
    return result;
  } catch (...) {
    return nullptr;
  }
}

JNIEXPORT jint JNICALL Java_com_vcpu_subsystem_NativeCore_nativeCreateMemFd(JNIEnv* env, jclass /*clazz*/,
                                                                            jstring name, jbyteArray data) {
  try {
    if (env == nullptr || name == nullptr || data == nullptr) return -1;
    const jsize length = env->GetArrayLength(data);
    if (length < 0 || static_cast<size_t>(length) > vcpu::kMaxMemFdBytes) return -1;

    std::vector<uint8_t> bytes(static_cast<size_t>(length));
    if (length > 0) {
      env->GetByteArrayRegion(data, 0, length, reinterpret_cast<jbyte*>(bytes.data()));
      if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return -1;
      }
    }
    std::string label;
    if (!vcpu::copy_jstring(env, name, label, 64)) return -1;
    return vcpu::create_sealed_memfd(label.c_str(), bytes.data(), bytes.size());
  } catch (...) {
    return -1;
  }
}

}  // extern "C"
