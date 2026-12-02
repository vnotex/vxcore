#ifndef VXCORE_UTILS_BUFFER_READ_TIMING_H
#define VXCORE_UTILS_BUFFER_READ_TIMING_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>

#include "vxcore/vxcore_types.h"

namespace vxcore {

// Internal, opt-in diagnostics. Only fixed phase names and numeric metadata are recorded.
class BufferReadTiming {
 private:
  using Clock = std::chrono::steady_clock;

 public:
  enum class Stage {
    Lookup,
    Resolve,
    ProtectedLoad,
    Load,
    Provider,
    Path,
    Exists,
    Open,
    Size,
    Resize,
    Seek,
    Read,
    Close,
    Classify,
    Mtime,
    Hash,
    Publish,
    Logger,
    Expose
  };

  BufferReadTiming() noexcept : enabled_(Enabled()) {
    if (!enabled_) {
      return;
    }
    std::fill_n(nanoseconds_, kStageCount, std::uint64_t{0});
    std::fill_n(observed_, kStageCount, false);
    read_id_ = next_read_id_.fetch_add(1, std::memory_order_relaxed);
    thread_id_ =
        static_cast<unsigned long long>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    previous_ = current_;
    started_ = Clock::now();
    current_ = this;
  }

  ~BufferReadTiming() noexcept {
    if (!enabled_) {
      return;
    }
    const auto elapsed = Nanoseconds(Clock::now() - started_);
    current_ = previous_;
    Report(elapsed);
  }

  BufferReadTiming(const BufferReadTiming &) = delete;
  BufferReadTiming &operator=(const BufferReadTiming &) = delete;

  static BufferReadTiming *Current() noexcept { return current_; }

  void SetBufferState(bool cached, bool protected_content) noexcept {
    cached_ = cached ? 1 : 0;
    protected_ = protected_content ? 1 : 0;
  }

  void MarkProtected() noexcept { protected_ = 1; }

  void SetBytes(std::size_t bytes) noexcept { bytes_ = bytes; }

  VxCoreError Finish(VxCoreError result) noexcept {
    result_ = result;
    return result;
  }

  class Step {
   public:
    explicit Step(Stage stage) noexcept : collector_(Current()), stage_(stage) {
      if (collector_) {
        collector_->observed_[static_cast<std::size_t>(stage_)] = true;
        started_ = Clock::now();
      }
    }

    ~Step() noexcept {
      if (collector_) {
        collector_->Accumulate(stage_, Clock::now() - started_);
      }
    }

    Step(const Step &) = delete;
    Step &operator=(const Step &) = delete;

    void Next(Stage stage) noexcept {
      if (!collector_) {
        return;
      }
      const auto now = Clock::now();
      collector_->Accumulate(stage_, now - started_);
      stage_ = stage;
      collector_->observed_[static_cast<std::size_t>(stage_)] = true;
      started_ = now;
    }

   private:
    // Capture the owner: a nested raw read temporarily changes Current().
    BufferReadTiming *const collector_;
    Stage stage_;
    Clock::time_point started_{};
  };

 private:
  static constexpr std::size_t kStageCount = static_cast<std::size_t>(Stage::Expose) + 1;

  static bool Enabled() noexcept {
    static const bool enabled = [] {
      const char *value = std::getenv("VXCORE_PERF_BUFFER_READ");
      return value && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
  }

  static std::uint64_t Nanoseconds(Clock::duration elapsed) noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
  }

  void Accumulate(Stage stage, Clock::duration elapsed) noexcept {
    nanoseconds_[static_cast<std::size_t>(stage)] += Nanoseconds(elapsed);
  }

  template <std::size_t N, typename... Args>
  static void Append(char (&buffer)[N], std::size_t &used, const char *format,
                     Args... args) noexcept {
    // Leave room for the final newline as well as snprintf's terminating null.
    const auto remaining = N - 1 - used;
    const int written = std::snprintf(buffer + used, remaining, format, args...);
    if (written > 0) {
      const auto count = static_cast<std::size_t>(written);
      used += count < remaining ? count : remaining - 1;
    }
  }

  template <std::size_t N>
  static void AppendMilliseconds(char (&buffer)[N], std::size_t &used, const char *name,
                                 std::uint64_t nanoseconds) noexcept {
    // Round to microseconds without addition overflow or locale-dependent decimal separators.
    const auto microseconds = nanoseconds / 1000 + (nanoseconds % 1000 >= 500 ? 1 : 0);
    Append(buffer, used, " %s_ms=%llu.%03llu", name,
           static_cast<unsigned long long>(microseconds / 1000),
           static_cast<unsigned long long>(microseconds % 1000));
  }

  void Report(std::uint64_t elapsed) const noexcept {
    static constexpr const char *kStageNames[kStageCount] = {
        "lookup", "resolve", "protected_load", "load",   "provider", "path",  "exists",
        "open",   "size",    "resize",         "seek",   "read",     "close", "classify",
        "mtime",  "hash",    "publish",        "logger", "expose"};
    // All fields at their widest numeric representation fit comfortably in this fixed buffer.
    char buffer[2048];
    std::size_t used = 0;
    Append(buffer, used, "[bufferread] read=%llu thread=%llu result=%d cached=%d protected=%d",
           read_id_, thread_id_, static_cast<int>(result_), cached_, protected_);
    if (result_ == VXCORE_OK && protected_ == 0) {
      Append(buffer, used, " bytes=%zu", bytes_);
    }
    AppendMilliseconds(buffer, used, "total", elapsed);
    for (std::size_t i = 0; i < kStageCount; ++i) {
      if (observed_[i]) {
        AppendMilliseconds(buffer, used, kStageNames[i], nanoseconds_[i]);
      }
    }
    buffer[used++] = '\n';
    std::fwrite(buffer, 1, used, stderr);
  }

  inline static thread_local BufferReadTiming *current_ = nullptr;
  inline static std::atomic<unsigned long long> next_read_id_{1};

  const bool enabled_;
  BufferReadTiming *previous_ = nullptr;
  Clock::time_point started_{};
  std::uint64_t nanoseconds_[kStageCount];
  bool observed_[kStageCount];
  unsigned long long read_id_ = 0;
  unsigned long long thread_id_ = 0;
  VxCoreError result_ = VXCORE_ERR_UNKNOWN;
  int cached_ = -1;
  int protected_ = -1;
  std::size_t bytes_ = 0;
};

}  // namespace vxcore

#endif  // VXCORE_UTILS_BUFFER_READ_TIMING_H
