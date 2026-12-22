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
 * @file RealTechLoadFactory.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-11
 * @brief Load-construction helpers for real-tech and synthetic-stand-in tests.
 */

#include "data_manager/realtech/load/RealTechLoadFactory.hh"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "data_manager/realtech/asset/RealTechAssetLoader.hh"
#include "data_manager/design/Inst.hh"
#include "data_manager/design/Pin.hh"
#include "data_manager/design/fixture/data/TestDataGenerator.hh"
#include "geometry/Point.hh"

namespace icts_test::data_manager::realtech::load {
namespace {

constexpr int kSyntheticLoadCanvasWidth = 180000;
constexpr int kSyntheticLoadCanvasHeight = 140000;

auto PickBestNetName(std::string& net_name, bool& is_clock_net) -> bool
{
  const auto& nets = asset::LoadedNets();
  std::size_t best_clock_loads = 0;
  std::size_t best_any_loads = 0;
  std::string best_clock_name;
  std::string best_any_name;

  for (const auto& net : nets) {
    const auto load_count = net.pins.size();
    if (load_count < 2) {
      continue;
    }
    if (net.clock && load_count > best_clock_loads) {
      best_clock_loads = load_count;
      best_clock_name = net.name;
    }
    if (load_count > best_any_loads) {
      best_any_loads = load_count;
      best_any_name = net.name;
    }
  }

  if (!best_clock_name.empty()) {
    net_name = best_clock_name;
    is_clock_net = true;
    return true;
  }
  if (!best_any_name.empty()) {
    net_name = best_any_name;
    is_clock_net = false;
    return true;
  }
  return false;
}

}  // namespace

auto MakeRealDesignLoads(std::size_t target_count, std::string& source_label, unsigned seed) -> data_manager::fixture::data::GeneratedPins
{
  data_manager::fixture::data::GeneratedPins result;
  if (target_count == 0) {
    return result;
  }

  std::string selected_net_name;
  bool is_clock_net = false;
  if (!PickBestNetName(selected_net_name, is_clock_net)) {
    return result;
  }

  const auto& nets = asset::LoadedNets();
  const auto selected_net = std::ranges::find(nets, selected_net_name, &asset::LoadNet::name);
  if (selected_net == nets.end())
    return result;
  const auto& valid_candidate_pins = selected_net->pins;
  if (valid_candidate_pins.size() < 2) {
    return result;
  }

  const std::size_t sample_count = std::min(target_count, valid_candidate_pins.size());
  std::vector<std::size_t> sample_index(valid_candidate_pins.size());
  std::iota(sample_index.begin(), sample_index.end(), 0);
  std::mt19937 generator(seed);
  std::shuffle(sample_index.begin(), sample_index.end(), generator);
  if (sample_index.size() > sample_count) {
    sample_index.resize(sample_count);
  }
  std::ranges::sort(sample_index);

  result.storage.reserve(sample_index.size());
  result.loads.reserve(sample_index.size());

  int min_x = std::numeric_limits<int>::max();
  int min_y = std::numeric_limits<int>::max();
  int max_x = std::numeric_limits<int>::min();
  int max_y = std::numeric_limits<int>::min();

  for (std::size_t index = 0; index < sample_index.size(); ++index) {
    const auto& load = valid_candidate_pins.at(sample_index.at(index));
    const int x_coord = load.x;
    const int y_coord = load.y;
    min_x = std::min(min_x, x_coord);
    min_y = std::min(min_y, y_coord);
    max_x = std::max(max_x, x_coord);
    max_y = std::max(max_y, y_coord);

    std::ostringstream pin_name;
    pin_name << selected_net_name << "_" << load.name << "_" << index;
    auto pin = std::make_unique<icts::Pin>(pin_name.str(), icts::PinType::kClock, icts::Point<int>(x_coord, y_coord));
    result.loads.push_back(pin.get());
    result.storage.push_back(std::move(pin));
  }

  if (result.loads.empty()) {
    return {};
  }

  result.width = std::max(1, max_x - min_x);
  result.height = std::max(1, max_y - min_y);
  source_label = (is_clock_net ? "clock_net:" : "net:") + selected_net_name;
  return result;
}

auto MakeSyntheticLoads(std::size_t target_count, std::string& source_label, unsigned seed) -> data_manager::fixture::data::GeneratedPins
{
  source_label = "synthetic_standin:gaussian_mixture";
  return icts_test::data_manager::fixture::data::MakeGaussianMixture(target_count, {.width = kSyntheticLoadCanvasWidth, .height = kSyntheticLoadCanvasHeight},
                                                                     seed);
}

auto CountPinsWithExactCapContext(const std::vector<icts::Pin*>& loads) -> std::size_t
{
  return static_cast<std::size_t>(std::ranges::count_if(loads, [](const icts::Pin* pin) -> bool {
    return pin != nullptr && pin->get_inst() != nullptr && pin->get_net() != nullptr && !pin->get_name().empty() && !pin->get_inst()->get_name().empty();
  }));
}

}  // namespace icts_test::data_manager::realtech::load
