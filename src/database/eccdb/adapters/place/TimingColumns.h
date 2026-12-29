// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <string_view>

#include "PlaceSession.h"

namespace ista {
struct TimingData;
}

namespace eccdb {

class PhysicalDesignService;
void buildBaseTiming(PlaceTable& timing, const PlaceTable& physical, const PhysicalDesignService& service, const ista::TimingData& snapshot,
                     const PlaceOptions& options, const BufferMasterResolver& resolver);

void buildHoldColumns(PlaceTable& timing, const PlaceTable& physical, const ista::TimingData& snapshot);
void buildSparseColumns(PlaceTable& timing, const PlaceTable& physical, const ista::TimingData& snapshot);

template <class T, class... Values>
void appendTimingRow(std::vector<T>& column, Values... values)
{
  column.insert(column.end(), {static_cast<T>(values)...});
}

}  // namespace eccdb
