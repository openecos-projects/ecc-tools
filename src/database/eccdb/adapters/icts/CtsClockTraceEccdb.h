// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include "ClockTrace.hh"

namespace eccdb {
class PhysicalDesignService;

namespace adapter::icts {

auto traceNativeClocks(const PhysicalDesignService& physical, const ::icts::SdcClockData& data,
                       const ::icts::SdcLibertyCellLookup& lookup) -> ::icts::ClockTraceBuild;

}  // namespace adapter::icts
}  // namespace eccdb
