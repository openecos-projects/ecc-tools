#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "FieldDielectric.hpp"
#include "FieldLayer.hpp"
#include "sfs/core/Types.hpp"

namespace ircx::field_solver {

struct FieldStack
{
  std::string technology_name;
  double nominal_temperature_c = 25.0;
  double geometry_scale = 1.0;  // HALF_NODE_SCALE_FACTOR (1.0 if unscaled)
  double background_er = 1.0;

  // Optional lower device reference plane (e.g. GATE / NPOLY below M1)
  std::optional<FieldReferencePlane> gate_plane;

  // Ordered bottom-to-top (e.g. M1, M2, ..., TM, RDL)
  std::vector<FieldLayer> routing_layers;
  // All resolved vias ordered bottom-to-top (filter via is_inter_routing / mapped_in_design)
  std::vector<FieldViaLayer> via_layers;
  std::vector<FieldDielectric> raw_dielectrics;

  // Contiguous, non-overlapping, equal-er-merged planar dielectric slabs (um)
  std::vector<sfs::DielectricLayer> dielectric_layers;
  // Nominal identity remains available independently of extraction limitations.
  std::optional<std::string> capacitance_issue;  // Wires and the dielectric stack.
  std::optional<std::string> resistance_issue;
  std::optional<std::string> via_capacitance_issue;  // Additional check for solvers that model via geometry.

  const FieldLayer* findRoutingByDesignIdx(int32_t design_idx) const noexcept
  {
    if (design_idx < 0) return nullptr;
    for (const auto& layer : routing_layers) {
      if (layer.design_layer_idx == design_idx) return &layer;
    }
    return nullptr;
  }

  const FieldLayer* findRoutingByDesignName(std::string_view name) const noexcept
  {
    for (const auto& layer : routing_layers) {
      if (layer.design_name == name) return &layer;
    }
    return nullptr;
  }

  const FieldLayer* findRoutingByProcessName(std::string_view name) const noexcept
  {
    for (const auto& layer : routing_layers) {
      if (layer.process_name == name) return &layer;
    }
    return nullptr;
  }

  const FieldViaLayer* findViaByDesignIdx(int32_t design_idx) const noexcept
  {
    if (design_idx < 0) return nullptr;
    for (const auto& via : via_layers) {
      if (via.mapped_in_design && via.design_layer_idx == design_idx) return &via;
    }
    return nullptr;
  }

  const FieldViaLayer* findViaByProcessName(std::string_view name) const noexcept
  {
    for (const auto& via : via_layers) {
      if (via.mapped_in_design && via.process_name == name) return &via;
    }
    return nullptr;
  }
};

}  // namespace ircx::field_solver
