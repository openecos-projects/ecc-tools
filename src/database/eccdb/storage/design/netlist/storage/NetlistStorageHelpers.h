// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <algorithm>

#include "design/netlist/storage/DesignNetlistStorage.h"

namespace eccdb::netlist_detail {

inline bool isValidPlacementStatus(DesignPlacementStatus status)
{
  switch (status) {
    case DesignPlacementStatus::kUnplaced:
    case DesignPlacementStatus::kPlaced:
    case DesignPlacementStatus::kFixed:
    case DesignPlacementStatus::kCover:
      return true;
  }
  return false;
}

template <typename Id, typename Component>
std::vector<Id> componentIds(const DesignNetlistStorage::registry_type& registry)
{
  const auto view = registry.view<const Component>();
  std::vector<Id> result;
  for (const auto entity : view) {
    result.emplace_back(entity);
  }
  return result;
}

inline bool isValidSignalUse(DesignSignalUse use)
{
  switch (use) {
    case DesignSignalUse::kNone:
    case DesignSignalUse::kSignal:
    case DesignSignalUse::kAnalog:
    case DesignSignalUse::kPower:
    case DesignSignalUse::kGround:
    case DesignSignalUse::kClock:
    case DesignSignalUse::kTieOff:
    case DesignSignalUse::kScan:
    case DesignSignalUse::kReset:
      return true;
  }
  return false;
}

}  // namespace eccdb::netlist_detail
