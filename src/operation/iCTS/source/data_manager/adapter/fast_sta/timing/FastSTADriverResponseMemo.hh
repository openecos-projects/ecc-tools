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
/** @file FastSTADriverResponseMemo.hh
 *  @brief Session-owned exact DMP response reuse across complete timing views.
 */
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTATypes.hh"
#include "liberty_model/FastSTALibertyModel.hh"
namespace icts {
class FastStaDriverResponseMemo
{
  struct Data;

 public:
  struct Counters
  {
    std::uint64_t queries = 0U;
    std::uint64_t hits = 0U;
    std::size_t entries = 0U;
    std::uint64_t load_queries = 0U;
    std::uint64_t load_hits = 0U;
    std::size_t load_entries = 0U;
  };
  class Frame
  {
   public:
    auto calculate(FastStaNodeId driver, const FastStaLibertyCell& cell, std::size_t arc_index, const FastStaPiModel& pi, FastStaTransition transition,
                   double input_slew_ns) const -> FastStaDmpDriverResult;
    auto calculateLoad(FastStaNodeId driver, FastStaNodeId receiver, const FastStaDmpDriverResult& waveform, double elmore_delay_ns,
                       const FastStaLibertyCell* receiver_cell) const -> FastStaDmpLoadResult;

   private:
    friend class FastStaDriverResponseMemo;
    Frame(std::shared_ptr<Data> data, std::unordered_map<std::string, std::size_t> models);
    std::shared_ptr<Data> _data;
    std::unordered_map<std::string, std::size_t> _models;
  };
  explicit FastStaDriverResponseMemo(std::size_t workers = 1U);
  auto prepare(const std::unordered_map<std::string, FastStaLibertyCell>& models,
               const std::unordered_map<std::string, FastStaLibertyCell>* clock_receivers = nullptr) -> Frame;
  auto counters() const -> Counters;
  void releaseLoadResponses();

 private:
  std::shared_ptr<Data> _data;
};
}  // namespace icts
