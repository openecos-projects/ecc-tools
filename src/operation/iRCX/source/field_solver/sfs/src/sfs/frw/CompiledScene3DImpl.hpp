#pragma once

#include <optional>

#include "GreenTable.hpp"
#include "LayeredGreenTable.hpp"
#include "SpatialIndex.hpp"
#include "sfs/frw/CompiledScene3D.hpp"

namespace sfs::frw {

const UnitCubeGreenTable& acquire_homo_green_table(
    int panels_per_edge,
    std::optional<UnitCubeGreenTable>& custom_holder);

struct CompiledScene3D::Impl {
  Scene3D scene;
  FRWCompileConfig compile_cfg{};
  bool ground_bottom = true;
  bool has_layered_tables = false;

  std::optional<UnitCubeGreenTable> custom_homo_table;
  const UnitCubeGreenTable* homo_table = nullptr;
  SpatialIndex3D spatial_idx;
  std::optional<LayeredGreenTableSet> layered_tables;
  std::optional<StackMacroGreenBank> macro_tables;
  double compile_ms = 0.0;
};

}  // namespace sfs::frw
