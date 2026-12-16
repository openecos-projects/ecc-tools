#pragma once

#include <cstdint>
#include <vector>

#include "Database.hpp"
#include "FieldStack.hpp"
#include "sfs/core/Scene.hpp"

namespace ircx::field_solver {

struct LayoutScene3D
{
  sfs::Scene3D scene;
  // Maps iRCX regular net_idx -> sfs Conductor3D index (-1 if net has no routed 3D geometry)
  std::vector<int32_t> net_to_cond;
  // Maps sfs Conductor3D index -> iRCX regular net_idx
  std::vector<int32_t> cond_to_net;
};

class LayoutSceneBuilder
{
 public:
  // Convert iRCX TopoPool (regular signal wires, vias, patches, and special-net power/ground shields)
  // together with FieldStack elevations into a post-shrink silicon 3D electrostatic Scene3D.
  // Each signal Box3D carries Box3D::tag == global_edge_idx in TopoPool.
  static LayoutScene3D build(Database& database, const FieldStack& stack, int32_t corner_idx = 0);
};

}  // namespace ircx::field_solver
