// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>

#include "Logger.hpp"

namespace ista {

// A phase has one owner. Parallel workers only publish completed batches.
// CPU times include all threads in the process and may exceed elapsed time.
class PhaseProgress
{
 public:
  explicit PhaseProgress(std::string_view phase) : _phase(phase)
  {
    STALOG.info(Loc::current(), "STA_PROGRESS_START phase=", _phase);
  }

  PhaseProgress(std::string_view phase, std::string_view unit, std::size_t total)
      : _phase(phase), _unit(unit), _total(total)
  {
    STALOG.info(Loc::current(), "STA_PROGRESS_START phase=", _phase, " total_", _unit, '=', _total);
  }

  // Call before each serial iteration, so early continues count as visits
  // and a periodic report excludes the iteration about to start.
  void visit()
  {
    if (++_visited % 256 == 0)
      report(_visited - 1);
  }

  // The worklist grows as predecessors are discovered. Its size includes
  // the current entry, which is still pending at the start of a visit.
  void visitPending(std::size_t pending)
  {
    _total = _visited + pending;
    visit();
  }

  void completeBatch(std::size_t count)
  {
    if (count)
      report(_completed.fetch_add(count, std::memory_order_relaxed) + count);
  }

  // Only called after successful completion, including any worker join.
  void finish() const { log("STA_PROGRESS_DONE", _visited + _completed.load(std::memory_order_relaxed)); }

 private:
  using Clock = std::chrono::steady_clock;
  static rusage usage()
  {
    rusage result{};
    if (getrusage(RUSAGE_SELF, &result) != 0)
      throw std::runtime_error("Unable to read STA process CPU time");
    return result;
  }

  static double seconds(timeval end, timeval start)
  {
    return static_cast<double>(end.tv_sec - start.tv_sec) + (end.tv_usec - start.tv_usec) * 1e-6;
  }

  void report(std::size_t completed)
  {
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - _start).count();
    auto next = _next.load(std::memory_order_relaxed);
    if (elapsed >= next && _next.compare_exchange_strong(next, elapsed + 30, std::memory_order_relaxed))
      log("STA_PROGRESS", completed);
  }

  void log(std::string_view event, std::size_t completed) const
  {
    const auto cpu = usage();
    const double elapsed = std::chrono::duration<double>(Clock::now() - _start).count();
    const auto counts = _unit.empty() ? std::string{} : " completed_" + std::string(_unit) + "=" + std::to_string(completed) + "/" + std::to_string(_total);
    STALOG.info(Loc::current(), event, " phase=", _phase, counts, " elapsed_s=", elapsed,
                " user_s=", seconds(cpu.ru_utime, _initial.ru_utime), " sys_s=", seconds(cpu.ru_stime, _initial.ru_stime));
  }

  const std::string_view _phase, _unit;
  std::size_t _total = 0;
  const Clock::time_point _start = Clock::now();
  const rusage _initial = usage();
  std::size_t _visited = 0;
  std::atomic<std::size_t> _completed{0};
  std::atomic<long long> _next{30};
};

}  // namespace ista
