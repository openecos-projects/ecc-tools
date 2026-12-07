// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
#pragma once

#include <cstdint>

#include "ACViolationType.hpp"
#include "MJHeader.hpp"

namespace imj {

class ACViolation
{
 public:
  std::string net_name;
  std::string layer_name;
  std::string pin_name;
  std::string instance_name;
  ACViolationType type = ACViolationType::kNone;
  double ratio = 0.0;
  double threshold = 0.0;
  double gate_area = 0.0;
  double diff_area = 0.0;
  double metal_area = 0.0;
  double side_area = 0.0;
  double cut_area = 0.0;
  double lx = 0.0;
  double ly = 0.0;
  double hx = 0.0;
  double hy = 0.0;
  int32_t bbox_lx = 0;
  int32_t bbox_ly = 0;
  int32_t bbox_hx = 0;
  int32_t bbox_hy = 0;
};

}  // namespace imj
