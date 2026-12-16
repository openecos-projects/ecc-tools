// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <atomic>
#include <exception>
#include <span>
#include <vector>
#include <omp.h>

#include "Database.hpp"

namespace ista::detail {
// Temporary CSR: fanin is in the original source-order/outgoing-arc order.
// A single vertex owns all writes to its TimingPoint. No candidate messages
// or per-thread copy of the database are retained.
class ArrivalLevelPlan
{
 public:
  enum class Purpose { kArrival, kSlew };
  explicit ArrivalLevelPlan(Database& database, Purpose purpose = Purpose::kArrival);
  bool valid() const { return _valid; }
  bool ownsFanout(std::size_t vertex) const { return _owns_fanout[vertex]; }
  int workers(int threads) const
  {
    return !_valid || omp_in_parallel() ? 1 : std::max(1, std::min({threads, 32, static_cast<int>(_widest / 128), omp_get_thread_limit()}));
  }
  std::size_t levelCount() const { return _levels.empty() ? 0 : _levels.size() - 1; }
  std::size_t widestLevel() const { return _widest; }
  std::span<const std::size_t> incoming(std::size_t vertex) const
  {
    return std::span<const std::size_t>(_incoming).subspan(_offsets[vertex], _offsets[vertex + 1] - _offsets[vertex]);
  }
  template <typename Function> bool execute(int threads, Function&& function) const
  {
    const int workers = this->workers(threads);
    if (workers < 2)
      return false;
    // A driver task includes RC fitting and all receivers. A few such tasks
    // already amortize scheduling on levels too narrow for arrival batching.
    const int chunk = _owns_fanout.empty() ? 32 : 4;
    std::vector<std::exception_ptr> errors(workers);
    std::atomic<bool> failed{false};
    const auto visit = [&](std::size_t index) {
      if (failed.load(std::memory_order_relaxed))
        return;
      try {
        function(_vertices[index]);
      } catch (...) {
        errors[omp_get_thread_num()] = std::current_exception();
        failed.store(true, std::memory_order_relaxed);
      }
    };
#pragma omp parallel num_threads(workers)
    {
      for (std::size_t level = 0; level + 1 < _levels.size(); ++level) {
        const auto begin = _levels[level], end = _levels[level + 1];
        if (end - begin >= static_cast<std::size_t>(workers) * 2 * chunk) {
#pragma omp for schedule(dynamic, chunk)
          for (std::size_t index = begin; index < end; ++index)
            visit(index);
        } else {
#pragma omp single
          {
            for (std::size_t index = begin; index < end; ++index)
              visit(index);
          }
        }
      }
    }
    for (const auto& error : errors)
      if (error)
        std::rethrow_exception(error);
    return true;
  }

 private:
  bool _valid = false;
  std::vector<std::uint8_t> _owns_fanout;
  std::size_t _widest = 0;
  std::vector<std::size_t> _offsets, _incoming, _levels;
  std::vector<int32_t> _vertices;
};
}  // namespace ista::detail
