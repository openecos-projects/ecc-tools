// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "BufferMaster.h"
#include "PlaceSession.h"

namespace eccdb {

class PhysicalDesignService;
using BufferEndpoint = std::variant<DesignInstanceTermId, DesignBlockTermId>;

struct BufferInsertPlan
{
  const PlaceBufferAction* action;
  DesignNetId source;
  LibraryCellMasterId master;
  BufferPins pins;
  std::vector<BufferEndpoint> sinks;
  std::optional<std::size_t> parent;
};

BufferInsertPlan planBufferInsert(const PhysicalDesignService& physical, const BufferMasterResolver& resolver,
                                  const PlaceBufferAction& action);
void checkBufferNet(const PhysicalDesignService& physical, DesignNetId net, const std::string& expected_driver = {},
                    bool allow_undriven = false);

}  // namespace eccdb
