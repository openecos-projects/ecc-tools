// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include "ClockTrace.hh"

namespace eccdb {
class PhysicalDesignService;

namespace adapter::icts {

auto traceNativeClocks(const PhysicalDesignService& physical, const ::icts::SdcClockData& data, const ::icts::SdcLibertyCellLookup& lookup,
                       std::size_t max_fanout, std::size_t workers) -> ::icts::ClockTraceBuild;

}  // namespace adapter::icts
}  // namespace eccdb
