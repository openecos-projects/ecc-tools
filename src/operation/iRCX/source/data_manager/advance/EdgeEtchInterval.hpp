// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "ircx/process/Geometry.hpp"

namespace ircx {

// Interval coordinates and drawn dimensions use scaled process micrometres.
class EdgeEtchInterval
{
 public:
  EdgeEtchInterval() : EdgeEtchInterval(0, {}, {}) {}
  EdgeEtchInterval(double center, process::WireGeometryQuery drawn, process::EffectiveWireSegment section)
      : _center(center), _drawn(std::move(drawn)), _section(std::move(section)) {}

  double get_start_coord() const { return _section.start; }
  double get_end_coord() const { return _section.end; }
  double get_center() const { return _center; }
  double get_width() const { return _drawn.width; }
  double get_lower_spacing() const { return _drawn.lower_spacing; }
  double get_upper_spacing() const { return _drawn.upper_spacing; }
  const process::WireGeometryQuery& get_drawn_geometry() const { return _drawn; }
  const process::EffectiveWireGeometry& get_resistance_geometry() const { return _section.geometry; }
  const process::EffectiveWireSegment& get_resistance_segment() const { return _section; }

 private:
  double _center;
  process::WireGeometryQuery _drawn;
  process::EffectiveWireSegment _section;
};

}  // namespace ircx
