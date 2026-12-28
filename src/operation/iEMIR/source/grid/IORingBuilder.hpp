// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "Design.hpp"
#include "GridBuilderInternal.hpp"
#include "PowerGrid.hpp"
#include "PowerSources.hpp"
#include "Technology.hpp"

namespace iemir {

struct IOGridContext
{
  const detail::WireSpatialIndex& wire_index;
  const detail::ViaSpatialIndex& via_index;
  const std::vector<PowerSource>& sources;
  NetGrid& net_grid;
  detail::NetBuildScratch& scratch;
  std::vector<SourceContactRecord>& source_contacts;
  std::vector<bool>& handled_sources;
};

// Pure-LEF full-chip IO-ring builder.
// Uses LEF routing-layer PG pin rectangles to establish exact inter-cell seams,
// DEF special-net membership for net ownership, and a compact distributed
// sheet-resistance terminal model for intra-cell IO paths (em_checkable = false).
class IORingBuilder
{
 public:
  explicit IORingBuilder(const Design& design);
  ~IORingBuilder();

  IORingBuilder(const IORingBuilder&) = delete;
  IORingBuilder& operator=(const IORingBuilder&) = delete;
  IORingBuilder(IORingBuilder&&) noexcept;
  IORingBuilder& operator=(IORingBuilder&&) noexcept;

  bool empty() const;

  // Validate cross-net shorts (IO seams, overlapping IO metal, DEF wires/vias,
  // PLOC landings) and structural ring continuity ([RING_OPEN]).
  void validate(const std::vector<PowerSource>& sources) const;

  // Assemble IO-ring nodes, modeled resistance edges, PLOC source contacts,
  // DEF wire/via landings, and canonical load contacts for one sourced net.
  void assembleNet(const PhysicalNet& net, const Technology& technology, double temperature_c,
                   IOGridContext& context) const;

  // Instance IDs whose PG load contacts are exclusively owned by this builder.
  const std::unordered_set<uint64_t>& managedInstances() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> _impl;
};

}  // namespace iemir
