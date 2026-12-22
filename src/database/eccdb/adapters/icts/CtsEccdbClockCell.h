// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <map>
#include <unordered_set>

#include "CtsEccdbAdapter.hh"
#include "design/Inst.hh"
#include "geometry/PhysicalDesignService.h"

namespace eccdb::adapter::icts::detail {

// One classification cache per clock read. No Liberty or design references
// survive a change of the physical design or timing context.
class ClockCellReader
{
 public:
  ClockCellReader(const PhysicalDesignService& physical, const CtsLibertyCellLookup& lookup,
                  const std::vector<::icts::ClockTraceClockTarget>& targets);

  auto classify(DesignInstanceId id) -> ::icts::InstType;
  auto isGateOutput(const DesignInstance& instance, const LibraryMasterTerm& term) const -> bool;

 private:
  auto hasClockSink(DesignNetId net) const -> bool;
  auto feedsClockSinks(DesignInstanceId id, eccdb::LibCell& cell, const std::string& input) const -> bool;
  const PhysicalDesignService& _physical;
  const CtsLibertyCellLookup& _lookup;
  std::unordered_set<std::string_view> _clock_nets;
  std::map<std::pair<eccdb::LibCell*, uint64_t>, ::icts::InstType> _sequential_types;
};

}  // namespace eccdb::adapter::icts::detail
