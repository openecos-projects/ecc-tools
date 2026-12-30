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

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "ircx/itf/Conductor.hpp"
#include "ircx/itf/Table.hpp"

namespace ircx::itf {

enum class CoverageLayer
{
  kBoth,
  kUpper,
  kLower
};

struct ViaSizeResistance
{
  double x;
  double y;
  Table2D resistance;
};

struct CoverageResistance
{
  CoverageLayer layer = CoverageLayer::kBoth;
  bool post_etch = false;
  std::vector<ViaSizeResistance> sizes;
};

struct ViaCoverageMode
{
  enum class Side
  {
    kBoth,
    kLanding,
    kCoverage
  };
  enum class Direction
  {
    kUnspecified,
    kHorizontal,
    kVertical,
    kBidirectional
  };
  Side side = Side::kBoth;
  Direction direction = Direction::kUnspecified;
  std::array<double, 6> landing;
  std::array<double, 6> coverage;
  std::optional<std::array<double, 16>> resistance;
};

struct ViaCoverageRange
{
  double xmin;
  double xmax;
  double ymin;
  double ymax;
  std::vector<ViaCoverageMode> modes;
};

struct Via
{
  struct Temperature
  {
    double nominal_c = 25.0;
    bool has_explicit_t0 = false;
    double crt1 = 0.0;
    double crt2 = 0.0;
    Table1D crt1_by_area;
    Table1D crt2_by_area;
  };

  std::string name;
  std::string from_layer;
  std::string to_layer;
  double area = -1.0;  // Abbreviated declarations can omit the reference area.
  std::optional<double> wmin;
  std::optional<double> smin;
  LayerType layer_type = LayerType::kRouting;
  double side_tangent = 0.0;
  Temperature temperature;
  double resistance = 0.0;
  double resistivity = 0.0;
  Table1D resistance_by_area;
  std::vector<ViaEtchTable> etch_tables;
  std::vector<CoverageResistance> resistance_by_coverage;
  std::vector<ViaCoverageRange> coverage;
  std::vector<EvaluationIssue> evaluation_issues;
};

}  // namespace ircx::itf
