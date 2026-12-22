// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "DCRect.hpp"

namespace imj {

class DCModel;

struct DCRoutingLayer
{
  int32_t order = 0;
  bool horizontal = false;
  bool vertical = false;
  int32_t width = 0;
  int32_t area = 0;
  int32_t offset = 0;
  int32_t pitch = 0;
  int32_t max_spacing = 0;
  std::function<int32_t(int32_t, int32_t)> spacing;
};

using DCObstacleMap = std::map<std::string, std::vector<DCRect>>;

class DCDesignSource
{
 public:
  virtual ~DCDesignSource() = default;
  virtual void wrap(DCModel& model) = 0;
  virtual void appendIOObstacles(const DCModel& model, DCObstacleMap& obstacles) const = 0;
  virtual void commit(const DCModel& model) = 0;
};

}  // namespace imj
