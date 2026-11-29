// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <string>
#include <vector>

#include "ClockTreeSchema.h"
#include "session/DomainPack.h"

namespace eccdb {

class ClockTreePack final : public DomainPack
{
 public:
  static constexpr auto kKind = DomainPackKind::kClockTree;
  [[nodiscard]] DomainPackKind kind() const noexcept override { return kKind; }

  ecc::geometry::ClockTreeMetaRecord meta;
  std::vector<ecc::geometry::ClockRecord> clocks;
  std::vector<uint32_t> roots;
  std::vector<ecc::geometry::ClockNodeRecord> nodes;
  std::vector<ecc::geometry::ClockEdgeRecord> edges;
  std::vector<ecc::geometry::ClockTimingRecord> timing;
  std::string strings;

 private:
  void clearRecords() noexcept override
  {
    meta = {};
    clocks.clear();
    roots.clear();
    nodes.clear();
    edges.clear();
    timing.clear();
    strings.clear();
  }
};

}  // namespace eccdb
