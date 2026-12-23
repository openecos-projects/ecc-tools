// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Design.hpp"
#include "GridBuilderInternal.hpp"
#include "MasterNetwork.hpp"
#include "PowerGrid.hpp"
#include "PowerSources.hpp"
#include "Technology.hpp"

namespace iemir {

struct IOAssemblyStats
{
  std::size_t unique_masters = 0;
  std::size_t placed_instances = 0;
  std::size_t seam_links = 0;
};

struct IOAssemblyNetContext
{
  struct CoveredTileSpan
  {
    int32_t lo = 0;
    int32_t hi = 0;
    std::size_t io_node = 0;
    double tile_width_dbu = 0.0;
  };

  // (inst_idx, master_tile_id) -> NetGrid node_id for this net.
  std::map<std::pair<std::size_t, std::size_t>, std::size_t> tile_to_node;
  // Source-electrode node IDs clamped by IO-pad PLOC landing polygons.
  std::unordered_set<std::size_t> source_electrode_nodes;
  // Per DEF wire segment covered tile spans (used to stitch intermediate via/pin nodes inside GDS-covered spans).
  std::map<std::size_t, std::vector<CoveredTileSpan>> wire_covered_tiles;
};

class IOAssembly
{
 public:
  IOAssembly() = default;

  static IOAssembly build(const Design& design, const Technology& technology, double temperature_c,
                          const std::map<std::string, RawMasterGeometry>& master_geometries,
                          const std::set<std::string>& sourced_nets);

  bool empty() const { return _masters.empty() || _inst_masters.empty(); }
  IOAssemblyStats stats() const;

  // Instantiate all IO-ring nodes, internal branches, seam branches, DEF wire/via stitches,
  // and IO-polygon PLOC source electrodes for `phys_net`.
  void assembleNet(const PhysicalNet& phys_net, const Design& design, const Technology& technology,
                   double temperature_c, const detail::WireSpatialIndex& wire_index,
                   const detail::ViaSpatialIndex& via_index, const std::vector<PowerSource>& sources,
                   NetGrid& net_grid, detail::NetBuildScratch& scratch,
                   std::vector<SourceContactRecord>& source_records, std::vector<bool>& handled_sources,
                   IOAssemblyNetContext& ctx) const;

  // Stitch any DEF wire nodes (pins/vias/crossings) that landed inside a GDS-covered interval
  // and attach validated non-source GDS pin contacts while scrubbing source-electrode nodes.
  void finalizeNetContacts(const PhysicalNet& phys_net, const Design& design, const Technology& technology,
                           double temperature_c, const IOAssemblyNetContext& ctx, NetGrid& net_grid,
                           detail::NetBuildScratch& scratch) const;

 private:
  struct SeamLink
  {
    std::size_t inst_a = 0;
    std::size_t tile_a = 0;
    std::size_t cond_a = 0;
    std::size_t inst_b = 0;
    std::size_t tile_b = 0;
    std::size_t cond_b = 0;
    int32_t layer_id = -1;
    std::string layer_name;
    double overlap_dbu = 0.0;
    PointD chip_if_mid;
    bool horiz_in_a = false;
    bool horiz_in_b = false;
  };

  std::map<std::string, MasterNetwork> _masters;
  std::vector<const MasterNetwork*> _inst_masters;
  std::vector<Rect> _inst_bboxes;
  std::vector<std::size_t> _inst_cond_offset;
  std::vector<std::string> _cond_net;
  std::vector<SeamLink> _seam_links;
};

}  // namespace iemir
