// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>

#include "PowerDataset.hpp"

namespace ipw {

// Each worker writes its own complete windows. Only publish a dataset once
// all windows have been successfully written in chronological order.
class PowerDatasetWriter
{
 public:
  explicit PowerDatasetWriter(const std::filesystem::path& directory);
  PowerDatasetWriter(const PowerDatasetWriter&) = delete;
  PowerDatasetWriter& operator=(const PowerDatasetWriter&) = delete;
  ~PowerDatasetWriter();
  void writeWindow(std::size_t index, double begin_ns, double end_ns) const;
  ecc::PowerDataset publishAverage(double begin_ns, double end_ns) const;
  ecc::PowerDataset publishWindows(std::size_t count) const;

 private:
  std::filesystem::path _destination;
  std::filesystem::path _staging;
};

}  // namespace ipw
