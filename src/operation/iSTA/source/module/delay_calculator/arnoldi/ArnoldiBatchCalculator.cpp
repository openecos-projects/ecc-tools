// SPDX-License-Identifier: MulanPSL-2.0
#include "ArnoldiDelayCalculator.hpp"

#include <algorithm>
#include <exception>
#include <stdexcept>

#include <omp.h>

namespace ista {
std::vector<std::optional<ArnoldiDelayResult>> ArnoldiDelayCalculator::calculateBatch(std::span<const Request> requests, int threads) const
{
  if (threads < 1 || requests.size() > kMaxBatchSize)
    throw std::invalid_argument("Arnoldi batch requires positive threads and at most 4096 requests");
  for (const auto& request : requests)
    if (!request.timing_arc || !request.model)
      throw std::invalid_argument("Arnoldi batch input is null");
  std::vector<std::optional<ArnoldiDelayResult>> results(requests.size());
  std::vector<std::exception_ptr> errors(requests.size());
  const int workers = omp_in_parallel() ? 1 : std::min({threads, static_cast<int>(requests.size()), omp_get_thread_limit()});
  const auto solve = [&](std::size_t index) {
    try {
      const auto& request = requests[index];
      // Legacy Liberty lookup APIs are mutable. Each task owns its LUT copy;
      // a repeated library arc cannot cause concurrent mutation or cache writes.
      TimingArc timing_arc = *request.timing_arc;
      results[index] = calculate(timing_arc, request.edge, request.input_slew, *request.model);
    } catch (...) {
      errors[index] = std::current_exception();
    }
  };
  if (workers > 1) {
#pragma omp parallel for num_threads(workers) schedule(dynamic, 8)
    for (std::size_t index = 0; index < requests.size(); ++index)
      solve(index);
  } else {
    for (std::size_t index = 0; index < requests.size(); ++index)
      solve(index);
  }
  // Exceptions never escape an OpenMP worker. No partially built batch is
  // published; deterministic first-input error reporting matches serial order.
  for (const auto& error : errors)
    if (error)
      std::rethrow_exception(error);
  return results;
}
}  // namespace ista
