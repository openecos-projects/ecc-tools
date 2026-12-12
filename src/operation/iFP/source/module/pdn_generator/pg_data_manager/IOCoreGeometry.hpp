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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "IOCoreTasks.hpp"

namespace ifp {

inline int32_t pinRouteWidth(const InstancePinShape& pin, const RoutingLayer* layer, int32_t target_width)
{
  const int32_t span = std::min(pin.get_width(), pin.get_height());
  return (target_width <= span && target_width >= layer->get_min_width()) ? target_width : 0;
}

inline PGSegment makeIOLine(const std::string& net, const std::string& layer, int32_t width, const PlanarCoord& start, const PlanarCoord& end)
{
  PGSegment line;
  line.set_net_name(net);
  line.set_layer_name(layer);
  line.set_type(PGSegmentType::kIoWire);
  line.set_width(width);
  line.set_start_coord(start.get_x(), start.get_y());
  line.set_end_coord(end.get_x(), end.get_y());
  line.set_generated(true);
  return line;
}

inline bool positiveOverlap(const PlanarRect& first, const PlanarRect& second)
{
  return first.get_ll_x() < second.get_ur_x() && second.get_ll_x() < first.get_ur_x() && first.get_ll_y() < second.get_ur_y()
         && second.get_ll_y() < first.get_ur_y();
}

inline bool coversPinCrossSection(const PlanarRect& wire, const InstancePinShape& pin, DieSide side)
{
  if (!positiveOverlap(wire, pin))
    return false;
  if (side == DieSide::kLeft)
    return wire.get_ur_x() >= pin.get_ur_x() && wire.get_ll_x() < pin.get_ur_x();
  if (side == DieSide::kRight)
    return wire.get_ll_x() <= pin.get_ll_x() && wire.get_ur_x() > pin.get_ll_x();
  if (side == DieSide::kBottom)
    return wire.get_ur_y() >= pin.get_ur_y() && wire.get_ll_y() < pin.get_ur_y();
  return wire.get_ll_y() <= pin.get_ll_y() && wire.get_ur_y() > pin.get_ll_y();
}

inline PlanarRect ioContactBox(const PGSegment& segment)
{
  const int32_t hw = segment.get_width() / 2;
  return PlanarRect(std::min(segment.get_start_x(), segment.get_end_x()) - hw, std::min(segment.get_start_y(), segment.get_end_y()) - hw,
                    std::max(segment.get_start_x(), segment.get_end_x()) + hw, std::max(segment.get_start_y(), segment.get_end_y()) + hw);
}

inline bool coversStripeCrossSection(const PlanarRect& wire, const PGSegment& stripe)
{
  const auto stripe_box = segmentRect(stripe);
  if (!positiveOverlap(wire, stripe_box))
    return false;
  if (stripe.is_horizontal())
    return wire.get_ll_y() <= stripe_box.get_ll_y() && wire.get_ur_y() >= stripe_box.get_ur_y();
  if (stripe.is_vertical())
    return wire.get_ll_x() <= stripe_box.get_ll_x() && wire.get_ur_x() >= stripe_box.get_ur_x();
  return false;
}

inline int32_t snapIOTangentInside(int32_t value, int32_t low, int32_t high, int32_t width, int32_t grid)
{
  const int32_t min_center = low + width / 2;
  const int32_t max_center = high - width / 2;
  if (min_center > max_center)
    return INT32_MIN;
  int32_t result = FPUTIL.alignDown(value, grid);
  if (result < min_center)
    result = FPUTIL.alignUp(min_center, grid);
  if (result > max_center)
    result = FPUTIL.alignDown(max_center, grid);
  return result >= min_center && result <= max_center ? result : INT32_MIN;
}

inline PlanarCoord ioRouteStart(DieSide side, const InstancePinShape& pin, int32_t width, int32_t tangent, int32_t grid)
{
  const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
  const int32_t tangent_coord = normal_x ? snapIOTangentInside(tangent, pin.get_ll_y(), pin.get_ur_y(), width, grid)
                                         : snapIOTangentInside(tangent, pin.get_ll_x(), pin.get_ur_x(), width, grid);
  if (tangent_coord == INT32_MIN)
    return PlanarCoord(INT32_MIN, INT32_MIN);
  if (side == DieSide::kLeft)
    return PlanarCoord(pin.get_ur_x() - width, tangent_coord);
  if (side == DieSide::kRight)
    return PlanarCoord(pin.get_ll_x() + width, tangent_coord);
  if (side == DieSide::kBottom)
    return PlanarCoord(tangent_coord, pin.get_ur_y() - width);
  return PlanarCoord(tangent_coord, pin.get_ll_y() + width);
}

inline PlanarCoord ioInnerBoundaryPoint(DieSide side, const PlanarRect& box, int32_t tangent)
{
  if (side == DieSide::kLeft)
    return PlanarCoord(box.get_ur_x(), tangent);
  if (side == DieSide::kRight)
    return PlanarCoord(box.get_ll_x(), tangent);
  if (side == DieSide::kBottom)
    return PlanarCoord(tangent, box.get_ur_y());
  return PlanarCoord(tangent, box.get_ll_y());
}

inline PlanarCoord directExtensionTarget(DieSide side, const PGSegment& target, const PlanarCoord& start)
{
  const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
  if (target.is_horizontal() && normal_x) {
    return PlanarCoord(side == DieSide::kLeft ? target.get_start_x() : target.get_end_x(), start.get_y());
  }
  if (target.is_vertical() && !normal_x) {
    return PlanarCoord(start.get_x(), side == DieSide::kBottom ? target.get_start_y() : target.get_end_y());
  }
  return PlanarCoord(INT32_MIN, INT32_MIN);
}

inline PlanarCoord bridgeInnerBoundary(DieSide side, const PGSegment& target, const PlanarCoord& start)
{
  if (target.is_horizontal()) {
    const int32_t x_low = target.get_ll_x() + target.get_width() / 2;
    const int32_t x_high = target.get_ur_x() - target.get_width() / 2;
    if (start.get_x() < x_low || start.get_x() > x_high)
      return PlanarCoord(INT32_MIN, INT32_MIN);
    return side == DieSide::kBottom ? PlanarCoord(start.get_x(), target.get_ur_y()) : PlanarCoord(start.get_x(), target.get_ll_y());
  }
  if (target.is_vertical()) {
    const int32_t y_low = target.get_ll_y() + target.get_width() / 2;
    const int32_t y_high = target.get_ur_y() - target.get_width() / 2;
    if (start.get_y() < y_low || start.get_y() > y_high)
      return PlanarCoord(INT32_MIN, INT32_MIN);
    return side == DieSide::kLeft ? PlanarCoord(target.get_ur_x(), start.get_y()) : PlanarCoord(target.get_ll_x(), start.get_y());
  }
  return PlanarCoord(INT32_MIN, INT32_MIN);
}

inline PlanarCoord crossLayerBridgeOuterBoundary(DieSide side, const PGSegment& target, const PlanarCoord& start, int32_t width, int32_t grid)
{
  const PlanarRect target_box = wireRect(target);
  if (target.is_vertical() && (side == DieSide::kLeft || side == DieSide::kRight)) {
    if (start.get_y() - width / 2 < target_box.get_ll_y() || start.get_y() + width / 2 > target_box.get_ur_y()) {
      return PlanarCoord(INT32_MIN, INT32_MIN);
    }
    const int32_t end_x = side == DieSide::kLeft ? FPUTIL.alignUp(target_box.get_ur_x(), grid) : FPUTIL.alignDown(target_box.get_ll_x(), grid);
    return PlanarCoord(end_x, start.get_y());
  }
  if (target.is_horizontal() && (side == DieSide::kBottom || side == DieSide::kTop)) {
    if (start.get_x() - width / 2 < target_box.get_ll_x() || start.get_x() + width / 2 > target_box.get_ur_x()) {
      return PlanarCoord(INT32_MIN, INT32_MIN);
    }
    const int32_t end_y = side == DieSide::kBottom ? FPUTIL.alignUp(target_box.get_ur_y(), grid) : FPUTIL.alignDown(target_box.get_ll_y(), grid);
    return PlanarCoord(start.get_x(), end_y);
  }
  return PlanarCoord(INT32_MIN, INT32_MIN);
}

}  // namespace ifp
