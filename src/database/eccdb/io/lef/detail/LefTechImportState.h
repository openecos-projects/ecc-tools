// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <array>
#include <entt/container/dense_set.hpp>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "lef/detail/LefImport.h"
#include "lef/detail/LefTechLayerRules.h"
#include "lef/detail/LefTechObjects.h"
#include "tech/antenna/TechLayerAntennaComponents.h"

namespace eccdb::lef_detail {

namespace tech_import {

struct StagedMaxViaStack
{
  uint32_t max_stack_count = 0;
  std::optional<std::pair<std::string, std::string>> range;
};

struct StagedRoutingLayer
{
  TechRoutingDirection direction = TechRoutingDirection::kUnknown;
  TechRoutingAxisValueForm pitch_form = TechRoutingAxisValueForm::kNone;
  TechRoutingAxisValueForm offset_form = TechRoutingAxisValueForm::kNone;
  bool poly_routing = false;
  std::optional<double> width;
  std::optional<double> min_width;
  std::optional<double> max_width;
  std::optional<double> diag_width;
  std::optional<double> diag_spacing;
  std::optional<std::pair<double, double>> pitch;
  std::optional<std::pair<double, double>> offset;
  std::optional<double> wire_extension;
  std::optional<double> thickness;
  std::optional<double> height;
  std::optional<double> shrinkage;
  std::optional<double> cap_multiplier;
  std::optional<double> fill_active_spacing;
  std::optional<double> area;
  std::optional<double> resistance;
  std::optional<double> capacitance;
  std::optional<double> edge_capacitance;
  std::optional<double> min_density;
  std::optional<double> max_density;
  std::optional<std::pair<double, double>> density_check_window;
  std::optional<double> density_check_step;
  std::optional<std::array<double, 3>> protrusion;
  lef_detail::StagedRoutingRules rules;
};

struct StagedCutLayer
{
  std::optional<double> width;
  std::optional<double> resistance_per_cut;
  lef_detail::StagedCutRules rules;
};

struct StagedImplantSpacing
{
  double min_spacing = 0.0;
  std::optional<std::string> other_layer;
};

struct StagedImplantLayer
{
  std::optional<double> min_width;
  std::vector<StagedImplantSpacing> spacing_rules;
};

struct StagedMastersliceLayer
{
  TechMastersliceType subtype = TechMastersliceType::kNone;
};

struct StagedOverlapLayer
{
};

using StagedLayerPayload = std::variant<StagedRoutingLayer, StagedCutLayer, StagedImplantLayer, StagedMastersliceLayer, StagedOverlapLayer>;

struct StagedLayer
{
  TechLayerInfo info;
  StagedLayerPayload payload;
  std::vector<TechProperty> properties;
  std::optional<TechLayerAntenna> antenna;
};

int layerCallback(LefDefParser::lefrCallbackType_e type, LefDefParser::lefiLayer* source, lefiUserData user_data) noexcept;

}  // namespace tech_import

struct TechImport::State
{
  std::optional<TechGlobalUnits> units;
  std::optional<double> manufacturing_grid;
  std::optional<bool> use_min_spacing_obs;
  std::optional<bool> use_min_spacing_pin;
  std::optional<tech_import::StagedMaxViaStack> max_via_stack;
  std::vector<tech_import::StagedLayer> layers;
  lef_detail::StagedTechObjects objects;
  entt::dense_set<std::string> layer_names;
};

}  // namespace eccdb::lef_detail
