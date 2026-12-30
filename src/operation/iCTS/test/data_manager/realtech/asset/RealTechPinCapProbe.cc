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
/**
 * @file RealTechPinCapProbe.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief Representative real-tech pin capacitance probe discovery for tests.
 */

#include <optional>
#include <string>
#include <vector>

#include "data_manager/DataManager.hh"
#include "data_manager/design/Inst.hh"
#include "data_manager/design/Pin.hh"
#include "data_manager/io/Wrapper.hh"
#include "data_manager/realtech/asset/RealTechAssetLoader.hh"
#include "data_manager/realtech/setup/RealTechDesignSetup.hh"
#include "geometry/Point.hh"

namespace icts_test::data_manager::realtech::asset {
namespace {

auto TryMakeRealPinCapProbe(const LoadPin& pin, const std::string& net_name, bool is_clock_net) -> std::optional<RealPinCapProbe>
{
  if (!pin.input || pin.instance.empty())
    return std::nullopt;

  icts::Inst probe_inst(pin.instance, pin.master, icts::InstType::kUnknown, icts::Point<int>(-1, -1));
  icts::Pin probe_pin(pin.name, icts::PinType::kIn, icts::Point<int>(-1, -1), &probe_inst);
  const auto pin_cap_pf = CTSDM.getWrapper().queryPinCapacitance(&probe_pin);
  if (!pin_cap_pf.has_value() || *pin_cap_pf <= 0.0) {
    return std::nullopt;
  }

  return RealPinCapProbe{
      .net_name = net_name,
      .inst_name = pin.instance,
      .cell_master = pin.master,
      .pin_name = pin.name,
      .is_clock_net = is_clock_net,
      .pre_timing_cap_pf = *pin_cap_pf,
  };
}

}  // namespace

auto TryFindRepresentativeRealPinCapProbe() -> std::optional<RealPinCapProbe>
{
  const auto try_scan = [](bool clock_only) -> std::optional<RealPinCapProbe> {
    for (const auto& net : LoadedNets()) {
      const bool is_clock_net = net.clock;
      if (clock_only && !is_clock_net) {
        continue;
      }
      for (const auto& pin : net.pins) {
        if (auto probe = TryMakeRealPinCapProbe(pin, net.name, is_clock_net); probe.has_value()) {
          return probe;
        }
      }
    }
    return std::nullopt;
  };

  if (auto probe = try_scan(true); probe.has_value()) {
    return probe;
  }
  return try_scan(false);
}

}  // namespace icts_test::data_manager::realtech::asset
