// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <utility>

#include "Design.hh"

namespace icts {

auto Design::swap(Design& other) noexcept -> void
{
  using std::swap;
  swap(_retired_clock_buffers, other._retired_clock_buffers);
  swap(_clocks, other._clocks);
  swap(_insts, other._insts);
  swap(_pins, other._pins);
  swap(_nets, other._nets);
  swap(_clock_by_name_and_net, other._clock_by_name_and_net);
  swap(_inst_name_by_inst, other._inst_name_by_inst);
  swap(_inst_by_name, other._inst_by_name);
  swap(_pin_full_name_by_pin, other._pin_full_name_by_pin);
  swap(_pin_by_full_name, other._pin_by_full_name);
  swap(_net_name_by_net, other._net_name_by_net);
  swap(_net_by_name, other._net_by_name);
  swap(_clock_dag, other._clock_dag);
  swap(_edit_constraints_resolved, other._edit_constraints_resolved);
  swap(_dont_touch_insts, other._dont_touch_insts);
  swap(_size_only_insts, other._size_only_insts);
  swap(_dont_touch_nets, other._dont_touch_nets);
  swap(_constrained_nets, other._constrained_nets);
  swap(_preexisting_clock_edits, other._preexisting_clock_edits);
  swap(_input_net_bypass, other._input_net_bypass);
  swap(_input_stage_pins, other._input_stage_pins);
  swap(_input_insts, other._input_insts);
  swap(_input_nets, other._input_nets);
}

}  // namespace icts
