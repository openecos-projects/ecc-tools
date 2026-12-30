// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "ircx/itf/Table.hpp"
#include "ircx/itf/ThicknessModel.hpp"

namespace ircx::itf {

enum class LayerType
{
  kRouting,
  kGate,
  kFieldPoly,
  kDiffusion,
  kBump,
  kTrenchContact,
  kCapacitor,
  kResistor,
  kTallContact,
  kRoutingVia
};
enum class WireResistanceModel
{
  kNone,
  kSheet,
  kResistivity,
  kSheetByWidth,
  kSheetByWidthSpacing,
  kResistivityByWidthSpacing,
  kResistivityByWidthThickness
};

struct GapGeometry
{
  double spacing;
  double width;
  double thickness;
  double bottom_height;
};

struct DielectricFill : GapGeometry
{
  double side_tangent;
  double er;
};

struct MetalFill
{
  enum class Type
  {
    kGrounded,
    kFloating
  };
  double ratio;
  double width;
  double spacing;
  Type type = Type::kGrounded;
};

struct IldVariation
{
  std::string dielectric;
  Table2D thickness_changes;
};

struct LineEndWidth
{
  double width;
  Table2D extension;
};

struct LineEndExtension
{
  Orientation orientation;
  std::optional<double> via_enclosure_distance;
  MaskTables<std::vector<LineEndWidth>> widths;
};

struct CutEndExtension
{
  Orientation orientation;
  MaskTables<Table1D> extensions;
};

struct Conductor
{
  struct Temperature
  {
    double nominal_c = 25.0;
    bool has_explicit_t0 = false;
    double crt1 = 0.0;
    double crt2 = 0.0;
    Table1D crt1_by_width;
    Table1D crt2_by_width;
  };

  std::string name;
  LayerType layer_type = LayerType::kRouting;
  double thickness = 0.0;
  double wmin = 0.0;
  double smin = 0.0;
  double etch = 0.0;
  double resistive_only_etch = 0.0;
  double capacitive_only_etch = 0.0;
  double side_tangent = 0.0;
  bool has_top_etch = false;
  double drop_factor = 0.0;
  bool is_planar = false;
  double fill_spacing = 0.0;
  std::optional<double> gate_to_contact_smin;
  std::string measured_from;
  std::optional<double> explicit_height;
  Temperature temperature;

  WireResistanceModel resistance_model = WireResistanceModel::kNone;
  double sheet_resistance = 0.0;
  double resistivity = 0.0;
  Table1D sheet_resistance_by_width;
  Table2D sheet_resistance_by_width_spacing;
  Table2D resistivity_by_width_thickness;
  Table2D resistivity_by_width_spacing;
  std::vector<EtchTable> etch_tables;
  std::vector<EtchTable> thickness_change_tables;
  std::optional<ThicknessPolynomial> thickness_polynomial;
  std::optional<Table2D> side_tangent_by_si_width_spacing;
  std::optional<IldVariation> ild_variation;
  std::vector<GapGeometry> air_gaps;
  std::vector<DielectricFill> dielectric_fill;
  std::optional<Table2D> dielectric_fill_emulation;
  std::optional<MetalFill> metal_fill;
  std::optional<LineEndExtension> line_end_extension;
  std::optional<CutEndExtension> cut_end_extension;
  std::optional<double> bottom_dielectric_er;
  std::optional<double> bottom_dielectric_thickness;
  std::string linked_to;
  std::vector<EvaluationIssue> evaluation_issues;
};

}  // namespace ircx::itf
