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
/** @file FastSTADriverResponseMemo.cc
 *  @brief Value-verified library models and exact RC/slew response history.
 */
#include "FastSTADriverResponseMemo.hh"

#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

#include "FastSTADmpCeff.hh"
namespace icts {
namespace {
// Keep a small exact history per driver/arc/transition slot.  The history is
// deliberately bounded because timing trials can generate a large number of
// transient slew/RC combinations.
constexpr std::size_t kWaveHistory = 4U;
constexpr std::size_t kLoadWaveHistory = 4U;
// Keep the cache independent of graph size. This budget covers payloads;
// hash nodes and allocator bookkeeping add a bounded per-entry overhead.
constexpr std::size_t kResponsePayloadBudgetBytes = 64U * 1024U * 1024U;
struct SlotKey
{
  FastStaNodeId driver;
  std::size_t arc;
  FastStaTransition transition;
  auto operator==(const SlotKey&) const -> bool = default;
};
struct SlotHash
{
  auto operator()(const SlotKey& key) const -> std::size_t
  {
    return std::hash<std::size_t>{}(key.driver) ^ (std::hash<std::size_t>{}(key.arc) << 1U) ^ (static_cast<std::size_t>(key.transition) << 2U);
  }
};
struct WaveKey
{
  std::size_t model;
  FastStaPiModel pi;
  double slew;
  auto operator==(const WaveKey&) const -> bool = default;
};
struct History
{
  std::vector<std::pair<WaveKey, FastStaDmpDriverResult>> entries;
  std::size_t next = 0U;
};
struct LoadSlot
{
  FastStaNodeId driver;
  FastStaTransition transition;
  auto operator==(const LoadSlot&) const -> bool = default;
};
struct LoadSlotHash
{
  auto operator()(const LoadSlot& key) const -> std::size_t { return std::hash<std::size_t>{}(key.driver) ^ (static_cast<std::size_t>(key.transition) << 1U); }
};
struct LoadResponse
{
  std::size_t model;
  double elmore_delay_ns;
  FastStaDmpLoadResult result;
};
struct LoadWaveform
{
  FastStaDmpDriverResult driver;
  // Keep only the latest RC/model response for each actual receiver. A trial
  // changing Elmore delay cannot grow an unbounded coordinate history.
  std::unordered_map<FastStaNodeId, LoadResponse> receivers;
};
struct LoadHistory
{
  std::vector<LoadWaveform> entries;
  std::size_t next = 0U;
};
}  // namespace
struct FastStaDriverResponseMemo::Data
{
  std::mutex model_mutex;
  std::size_t next_model = 1U;
  std::unordered_map<std::string, std::vector<std::pair<std::size_t, FastStaLibertyCell>>> models;
  std::size_t model_count = 0U;
  struct Shard
  {
    mutable std::mutex mutex;
    std::unordered_map<SlotKey, History, SlotHash> responses;
    std::unordered_map<LoadSlot, LoadHistory, LoadSlotHash> load_responses;
    std::deque<SlotKey> response_order;
    std::deque<LoadSlot> load_order;
    Counters counts;
  };

  explicit Data(std::size_t workers) : shards(std::max<std::size_t>(workers, 1U)) {}

  auto shardFor(FastStaNodeId driver) -> Shard& { return shards[driver % shards.size()]; }

  auto slotsPerShard(std::size_t history_bytes) const -> std::size_t
  {
    return std::max<std::size_t>(1U, kResponsePayloadBudgetBytes / 2U / shards.size() / history_bytes);
  }

  std::vector<Shard> shards;
};
FastStaDriverResponseMemo::FastStaDriverResponseMemo(std::size_t workers) : _data(std::make_shared<Data>(workers))
{
}
FastStaDriverResponseMemo::Frame::Frame(std::shared_ptr<Data> data, std::unordered_map<std::string, std::size_t> models)
    : _data(std::move(data)), _models(std::move(models))
{
}
auto FastStaDriverResponseMemo::prepare(const std::unordered_map<std::string, FastStaLibertyCell>& models,
                                        const std::unordered_map<std::string, FastStaLibertyCell>* clock_receivers) -> Frame
{
  std::scoped_lock lock(_data->model_mutex);
  // Keep the current/prior model sets. Tokens never repeat, so an evicted
  // model can only cause a future miss even while another frame remains alive.
  const auto size = models.size() + (clock_receivers == nullptr ? 0U : clock_receivers->size());
  if (_data->model_count > size && _data->model_count - size > size) {
    _data->models.clear();
    _data->model_count = 0U;
  }
  std::unordered_map<std::string, std::size_t> ids;
  ids.reserve(size);
  const auto register_models = [&](const auto& library) -> void {
    for (const auto& [name, cell] : library) {
      if (ids.contains(name))
        continue;
      auto& versions = _data->models[name];
      const auto found = std::ranges::find_if(versions, [&](const auto& entry) -> bool { return entry.second == cell; });
      if (found != versions.end()) {
        ids.emplace(name, found->first);
      } else if (_data->next_model != std::numeric_limits<std::size_t>::max()) {
        const auto id = _data->next_model++;
        versions.emplace_back(id, cell);
        ++_data->model_count;
        ids.emplace(name, id);
      }
    }
  };
  register_models(models);
  if (clock_receivers != nullptr)
    register_models(*clock_receivers);
  return Frame{_data, std::move(ids)};
}
auto FastStaDriverResponseMemo::counters() const -> Counters
{
  Counters totals;
  for (const auto& shard : _data->shards) {
    const std::scoped_lock lock(shard.mutex);
    totals.queries += shard.counts.queries;
    totals.hits += shard.counts.hits;
    totals.entries += shard.counts.entries;
    totals.load_queries += shard.counts.load_queries;
    totals.load_hits += shard.counts.load_hits;
    totals.load_entries += shard.counts.load_entries;
  }
  return totals;
}
void FastStaDriverResponseMemo::releaseLoadResponses()
{
  for (auto& shard : _data->shards) {
    const std::scoped_lock lock(shard.mutex);
    decltype(shard.load_responses){}.swap(shard.load_responses);
    decltype(shard.load_order){}.swap(shard.load_order);
    shard.counts.load_entries = 0U;
  }
}

auto FastStaDriverResponseMemo::Frame::calculate(FastStaNodeId driver, const FastStaLibertyCell& cell, std::size_t arc_index, const FastStaPiModel& pi,
                                                 FastStaTransition transition, double input_slew_ns) const -> FastStaDmpDriverResult
{
  if (arc_index >= cell.timing_arcs.size())
    return {};
  const auto& arc = cell.timing_arcs.at(arc_index);
  const auto model = _models.find(cell.cell_master);
  if (model == _models.end() || !std::isfinite(input_slew_ns) || !std::isfinite(pi.near_cap_pf) || !std::isfinite(pi.far_cap_pf)
      || !std::isfinite(pi.resistance_ohm))
    return FastStaDmpCeff::calcDriverTiming(cell, arc, pi, transition, input_slew_ns);
  auto& shard = _data->shardFor(driver);
  const SlotKey slot{driver, arc_index, transition};
  const WaveKey wave{model->second, pi, input_slew_ns};
  {
    std::scoped_lock lock(shard.mutex);
    ++shard.counts.queries;
    if (const auto found = shard.responses.find(slot); found != shard.responses.end()) {
      const auto response = std::ranges::find_if(found->second.entries, [&](const auto& entry) -> bool { return entry.first == wave; });
      if (response != found->second.entries.end()) {
        ++shard.counts.hits;
        return response->second;
      }
    }
  }
  const auto result = FastStaDmpCeff::calcDriverTiming(cell, arc, pi, transition, input_slew_ns);
  if (result.valid) {
    std::scoped_lock lock(shard.mutex);
    auto [slot_iter, inserted] = shard.responses.try_emplace(slot);
    if (inserted) {
      shard.response_order.push_back(slot);
      const auto limit = _data->slotsPerShard(kWaveHistory * sizeof(std::pair<WaveKey, FastStaDmpDriverResult>));
      if (shard.response_order.size() > limit) {
        const auto expired = shard.responses.find(shard.response_order.front());
        shard.counts.entries -= expired->second.entries.size();
        shard.responses.erase(expired);
        shard.response_order.pop_front();
      }
    }
    auto& history = slot_iter->second;
    const auto existing = std::ranges::find_if(history.entries, [&](const auto& entry) -> bool { return entry.first == wave; });
    if (existing == history.entries.end()) {
      if (history.entries.size() < kWaveHistory) {
        history.entries.emplace_back(wave, result);
        // Count resident responses; replacing the oldest one keeps the total.
        ++shard.counts.entries;
      } else {
        history.entries.at(history.next) = {wave, result};
        history.next = (history.next + 1U) % kWaveHistory;
      }
    }
  }
  return result;
}

auto FastStaDriverResponseMemo::Frame::calculateLoad(FastStaNodeId driver, FastStaNodeId receiver, const FastStaDmpDriverResult& waveform,
                                                     double elmore_delay_ns, const FastStaLibertyCell* receiver_cell) const -> FastStaDmpLoadResult
{
  std::size_t model = 0U;  // A null receiver has no library threshold adjustment.
  if (receiver_cell != nullptr) {
    const auto found = _models.find(receiver_cell->cell_master);
    if (found == _models.end())
      return FastStaDmpCeff::calcLoadDelaySlew(waveform, elmore_delay_ns, receiver_cell);
    model = found->second;
  }
  if (!waveform.valid || !std::isfinite(elmore_delay_ns))
    return FastStaDmpCeff::calcLoadDelaySlew(waveform, elmore_delay_ns, receiver_cell);
  auto& shard = _data->shardFor(driver);
  const LoadSlot slot{driver, waveform.transition};
  {
    std::scoped_lock lock(shard.mutex);
    ++shard.counts.load_queries;
    if (const auto found = shard.load_responses.find(slot); found != shard.load_responses.end()) {
      const auto wave = std::ranges::find(found->second.entries, waveform, &LoadWaveform::driver);
      if (wave != found->second.entries.end()) {
        const auto load = wave->receivers.find(receiver);
        if (load != wave->receivers.end() && load->second.model == model && load->second.elmore_delay_ns == elmore_delay_ns) {
          ++shard.counts.load_hits;
          return load->second.result;
        }
      }
    }
  }
  const auto result = FastStaDmpCeff::calcLoadDelaySlew(waveform, elmore_delay_ns, receiver_cell);
  if (result.valid) {
    std::scoped_lock lock(shard.mutex);
    auto [slot_iter, new_slot] = shard.load_responses.try_emplace(slot);
    if (new_slot) {
      shard.load_order.push_back(slot);
      const auto limit = _data->slotsPerShard(kLoadWaveHistory * (sizeof(LoadWaveform) + sizeof(LoadResponse)));
      if (shard.load_order.size() > limit) {
        const auto expired = shard.load_responses.find(shard.load_order.front());
        for (const auto& entry : expired->second.entries)
          shard.counts.load_entries -= entry.receivers.size();
        shard.load_responses.erase(expired);
        shard.load_order.pop_front();
      }
    }
    auto& history = slot_iter->second;
    auto wave = std::ranges::find(history.entries, waveform, &LoadWaveform::driver);
    if (wave == history.entries.end()) {
      if (history.entries.size() < kLoadWaveHistory) {
        history.entries.push_back({waveform, {}});
        wave = std::prev(history.entries.end());
      } else {
        wave = history.entries.begin() + static_cast<std::ptrdiff_t>(history.next);
        shard.counts.load_entries -= wave->receivers.size();
        *wave = {waveform, {}};
        history.next = (history.next + 1U) % kLoadWaveHistory;
      }
    }
    const auto load_entry_limit = _data->slotsPerShard(sizeof(std::pair<const FastStaNodeId, LoadResponse>));
    if (shard.counts.load_entries >= load_entry_limit && !wave->receivers.contains(receiver))
      return result;
    const auto inserted = wave->receivers.insert_or_assign(receiver, LoadResponse{model, elmore_delay_ns, result}).second;
    if (inserted)
      ++shard.counts.load_entries;
  }
  return result;
}
}  // namespace icts
