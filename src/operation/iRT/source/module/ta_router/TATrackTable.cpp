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
#include "TATrackTable.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <functional>
#include <queue>
#include <unordered_map>
#include <tuple>
#include <utility>

#include "DataManager.hpp"

namespace irt {

void TATrackTable::clear(int32_t bucket_width, Database* database)
{
  bucket_shift_ = std::max(12, static_cast<int>(std::bit_width(static_cast<uint32_t>(std::max(1, bucket_width) - 1))));
  next_sequence_ = 0;
  wave_epoch_ = 0;
  wave_dirty_intervals_.clear();
  has_spatial_history_ = false;
  dirty_tracks_.clear();
  other_nets_.clear();
  net_index_.clear();
  off_grid_.clear();
  layers_.clear();
  dense_net_count_ = database ? database->get_net_list().size() : 0;
  if (!database)
    return;

  net_index_.resize(dense_net_count_);
  const auto& routing_layers = database->get_routing_layer_list();
  const auto& die = database->get_die().get_real_rect();
  layers_.resize(routing_layers.size());
  for (size_t i = 0; i < layers_.size(); ++i) {
    auto& layer = layers_[i];
    const auto& routing = routing_layers[i];
    layer.coords = RTUTIL.getScaleList(die.get_ll_x(), die.get_ur_x(), routing.getXTrackGridList());
    const auto ys = RTUTIL.getScaleList(die.get_ll_y(), die.get_ur_y(), routing.getYTrackGridList());
    layer.coords.insert(layer.coords.end(), ys.begin(), ys.end());
    std::sort(layer.coords.begin(), layer.coords.end());
    layer.coords.erase(std::unique(layer.coords.begin(), layer.coords.end()), layer.coords.end());
    if (layer.coords.size() > 1) {
      layer.step = int64_t{layer.coords[1]} - layer.coords[0];
      for (size_t j = 2; j < layer.coords.size(); ++j) {
        if (int64_t{layer.coords[j]} - layer.coords[j - 1] != layer.step) {
          layer.step = 0;
          break;
        }
      }
    }
    layer.tracks.resize(layer.coords.size());
    for (size_t j = 0; j < layer.tracks.size(); ++j)
      layer.tracks[j].key = {static_cast<int32_t>(i), layer.coords[j]};
  }
}

void TATrackTable::releaseUsageForRefinement()
{
  clearDirtyTracks();
  beginWave();
  decltype(wave_dirty_intervals_){}.swap(wave_dirty_intervals_);
  decltype(dirty_tracks_){}.swap(dirty_tracks_);
  decltype(net_index_){}.swap(net_index_);
  decltype(other_nets_){}.swap(other_nets_);
  for (auto& layer : layers_)
    for (auto& track : layer.tracks)
      track.usage.reset();
  for (auto& [key, track] : off_grid_)
    track.usage.reset();
  std::erase_if(off_grid_, [](const auto& item) {
    // Release only tracks with no spatial history and a bit-exact positive zero cost.
    return !item.second.spatial_history && std::bit_cast<uint64_t>(item.second.history_cost) == 0;
  });
}

const TATrackTable::TrackState* TATrackTable::findGridTrack(const Key& key) const
{
  if (key.layer_idx < 0 || static_cast<size_t>(key.layer_idx) >= layers_.size())
    return nullptr;
  const auto& layer = layers_[key.layer_idx];
  if (layer.step != 0) {
    const int64_t offset = int64_t{key.track_coord} - layer.coords.front();
    const auto index = static_cast<size_t>(offset / layer.step);
    if (offset >= 0 && index < layer.coords.size() && layer.coords[index] == key.track_coord)
      return &layer.tracks[index];
    return nullptr;
  }
  const auto pos = std::lower_bound(layer.coords.begin(), layer.coords.end(), key.track_coord);
  return pos != layer.coords.end() && *pos == key.track_coord ? &layer.tracks[pos - layer.coords.begin()] : nullptr;
}

const TATrackTable::TrackState* TATrackTable::findTrack(const Key& key) const
{
  if (const auto* track = findGridTrack(key))
    return track;
  const auto found = off_grid_.find(key);
  return found == off_grid_.end() ? nullptr : &found->second;
}

void TATrackTable::beginWave()
{
  ++wave_epoch_;
  wave_dirty_intervals_.clear();
}

void TATrackTable::recordWaveInterval(TrackState& state, int32_t begin, int32_t end)
{
  const auto head = static_cast<uint32_t>(wave_dirty_intervals_.size());
  wave_dirty_intervals_.push_back({begin, end, state.wave_epoch == wave_epoch_ ? state.wave_dirty_head : kNone});
  state.wave_dirty_head = head;
  state.wave_epoch = wave_epoch_;
}

bool TATrackTable::hasWaveConflict(const Key& key, int32_t begin, int32_t end) const
{
  if (begin >= end)
    return false;
  const auto* state = findTrack(key);
  if (!state || state->wave_epoch != wave_epoch_)
    return false;
  for (uint32_t i = state->wave_dirty_head; i != kNone; i = wave_dirty_intervals_[i].next) {
    const auto& interval = wave_dirty_intervals_[i];
    if (interval.begin < end && interval.end > begin)
      return true;
  }
  return false;
}

TATrackTable::TrackState& TATrackTable::getOrCreateTrack(const Key& key)
{
  if (const auto* track = findGridTrack(key))
    return *const_cast<TrackState*>(track);
  auto& track = off_grid_.try_emplace(key).first->second;
  track.key = key;
  return track;
}

void TATrackTable::markDirty(TrackState& track)
{
  if (!track.dirty) {
    dirty_tracks_.push_back(&track);
    track.dirty = 1;
  }
}

void TATrackTable::clearDirtyTracks()
{
  for (auto* track : dirty_tracks_)
    track->dirty = 0;
  dirty_tracks_.clear();
}

uint32_t TATrackTable::getBucket(TrackUsage& track, const Interval& interval)
{
  for (int level = 0; level < kBucketLevels; ++level) {
    const int shift = bucketShift(level);
    const int32_t first = int64_t{interval.begin} >> shift;
    if (((int64_t{interval.end} - 1) >> shift) - first >= kMaxBucketSpan)
      continue;
    auto& buckets = track.buckets[level];
    auto pos = std::lower_bound(buckets.begin(), buckets.end(), first, [](const Bucket& bucket, int32_t coord) { return bucket.coordinate < coord; });
    if (pos == buckets.end() || pos->coordinate != first) {
      pos = buckets.insert(pos, {first, static_cast<uint32_t>(track.heads.size())});
      track.heads.push_back(kNone);
    }
    return pos->head_idx;
  }
  return kNone;
}

void TATrackTable::addUsage(const Key& key, int32_t begin, int32_t end, int32_t net_idx, UsageOrder* order, bool record_wave)
{
  if (begin > end)
    std::swap(begin, end);
  if (begin == end)
    return;

  if (net_index_.empty() && dense_net_count_ != 0)
    net_index_.resize(dense_net_count_);
  auto& state = getOrCreateTrack(key);
  if (record_wave)
    recordWaveInterval(state, begin, end);
  if (!state.usage)
    state.usage = std::make_unique<TrackUsage>();
  auto& track = *state.usage;
  const Interval interval{begin, end, net_idx};
  const auto bucket = getBucket(track, interval);
  const uint32_t link = bucket == kNone ? static_cast<uint32_t>(track.wide_intervals.size()) : track.heads[bucket];
  const auto slot = track.free_slot == kNone ? static_cast<uint32_t>(track.intervals.size()) : track.free_slot;
  const Entry entry{interval, bucket, kNone, link, order ? UsageOrder{order->sequence, order->ordinal++} : UsageOrder{next_sequence_++}};
  if (track.free_slot == kNone) {
    track.intervals.push_back(entry);
  } else {
    track.free_slot = track.intervals[slot].next;
    track.intervals[slot] = entry;
  }
  if (bucket == kNone) {
    track.wide_intervals.push_back(slot);
  } else {
    if (link != kNone)
      track.intervals[link].prev = slot;
    track.heads[bucket] = slot;
  }
  ++track.active_count;
  auto& handles = isDenseNet(net_idx) ? net_index_[net_idx] : other_nets_[net_idx];
  handles.push_back({&state, slot});
  markDirty(state);
}

void TATrackTable::ripupNet(int32_t net_idx, bool record_wave)
{
  const auto remove = [&](const std::vector<Handle>& handles) {
    for (const auto& [state, slot] : handles) {
      auto& track = *state->usage;
      auto& entry = track.intervals[slot];
      if (entry.bucket == kNone) {
        auto& wide = track.wide_intervals;
        wide[entry.next] = wide.back();
        track.intervals[wide[entry.next]].next = entry.next;
        wide.pop_back();
      } else {
        if (entry.prev == kNone)
          track.heads[entry.bucket] = entry.next;
        else
          track.intervals[entry.prev].next = entry.next;
        if (entry.next != kNone)
          track.intervals[entry.next].prev = entry.prev;
      }
      entry.prev = kFree;
      entry.next = track.free_slot;
      track.free_slot = slot;
      if (record_wave) {
        const Interval iv = entry.interval;
        recordWaveInterval(*state, iv.begin, iv.end);
      }
      if (--track.active_count == 0) {
        track.intervals.clear();
        track.free_slot = kNone;
      }
      markDirty(*state);
    }
  };
  if (isDenseNet(net_idx)) {
    auto& handles = net_index_[net_idx];
    remove(handles);
    handles.clear();
  } else if (auto found = other_nets_.find(net_idx); found != other_nets_.end()) {
    remove(found->second);
    other_nets_.erase(found);
  }
}

TATrackTable::Overlap TATrackTable::getOverlap(const Key& key, int32_t begin, int32_t end, int32_t net_idx) const
{
  Overlap overlap;
  if (begin >= end)
    return overlap;
  const auto* state = findTrack(key);
  if (!state || !state->usage || state->usage->active_count == 0)
    return overlap;

  const auto& track = *state->usage;
  const auto& intervals = track.intervals;
  const auto add = [&](const Interval& interval) {
    if (interval.net_idx == net_idx)
      return;
    const int64_t length = int64_t{std::min(end, interval.end)} - std::max(begin, interval.begin);
    if (length > 0) {
      ++overlap.interval_num;
      overlap.length += static_cast<double>(length);
    }
  };
  // Sum in recorded interval order when the overlap bound exceeds double's exact integer range.
  if (track.active_count > (uint64_t{1} << 53) / (int64_t{end} - begin)) {
    std::vector<const Entry*> ordered;
    for (const auto& entry : intervals)
      if (entry.prev != kFree && entry.interval.net_idx != net_idx && entry.interval.begin < end && entry.interval.end > begin)
        ordered.push_back(&entry);
    std::sort(ordered.begin(), ordered.end(),
              [](const Entry* a, const Entry* b) { return std::tie(a->order.sequence, a->order.ordinal) < std::tie(b->order.sequence, b->order.ordinal); });
    for (const Entry* entry : ordered)
      add(entry->interval);
    return overlap;
  }

  const auto add_bucket = [&](uint32_t head) {
    for (uint32_t slot = head; slot != kNone; slot = intervals[slot].next)
      add(intervals[slot].interval);
  };
  for (int level = 0; level < kBucketLevels; ++level) {
    const auto& buckets = track.buckets[level];
    const int shift = bucketShift(level);
    const int32_t first = (int64_t{begin} >> shift) - (kMaxBucketSpan - 1);
    const int32_t last = (int64_t{end} - 1) >> shift;
    auto pos = std::lower_bound(buckets.begin(), buckets.end(), first, [](const Bucket& bucket, int32_t coord) { return bucket.coordinate < coord; });
    for (; pos != buckets.end() && pos->coordinate <= last; ++pos)
      add_bucket(track.heads[pos->head_idx]);
  }
  for (uint32_t slot : track.wide_intervals)
    add(intervals[slot].interval);
  return overlap;
}

bool TATrackTable::hasSpatialHistory(const Key& key) const
{
  const auto* track = has_spatial_history_ ? findTrack(key) : nullptr;
  return track && track->spatial_history;
}

double TATrackTable::getLocalHistoryCost(const Key& key, const std::vector<std::pair<int32_t, int32_t>>& spans) const
{
  const auto* track = has_spatial_history_ ? findTrack(key) : nullptr;
  return track && track->spatial_history ? track->spatial_history->cost(spans) : 0.0;
}

double TATrackTable::getLocalHistoryCost(const Key& key, int32_t begin, int32_t end) const
{
  const auto* track = has_spatial_history_ ? findTrack(key) : nullptr;
  return track && track->spatial_history ? track->spatial_history->cost(begin, end) : 0.0;
}

double TATrackTable::getHistoryCost(const Key& key) const
{
  const auto* track = findTrack(key);
  return track ? track->history_cost : 0.0;
}

std::set<int32_t> TATrackTable::scanLocalOverflow(double history_penalty)
{
  std::vector<TrackState*> tracks;
  tracks.reserve(dirty_tracks_.size());
  for (auto* track : dirty_tracks_)
    if (track->usage && track->usage->active_count > 1)
      tracks.push_back(track);

  std::vector<std::vector<int32_t>> conflicting_nets(tracks.size());
  const int threads = DataManager::hasInst() ? std::max(1, RTDM.getConfig().thread_number) : 1;
#pragma omp parallel num_threads(threads) if (tracks.size() > 1 && threads > 1)
  {
    std::vector<Interval> intervals;
#pragma omp for schedule(dynamic, 1)
    for (size_t i = 0; i < tracks.size(); ++i) {
      const auto& usage = *tracks[i]->usage;
      intervals.clear();
      intervals.reserve(usage.active_count);
      for (const auto& entry : usage.intervals)
        if (entry.prev != kFree)
          intervals.push_back(entry.interval);
      auto conflicts = findTAFlatTrackConflicts(intervals);
      conflicting_nets[i] = std::move(conflicts.nets);
      if (!conflicts.regions.empty()) {
        // Each worker owns this dirty track for the duration of the scan.
        auto& history = tracks[i]->spatial_history;
        if (!history)
          history = std::make_unique<TASpatialHistory>();
        history->add(conflicts.regions, history_penalty);
      }
    }
  }
  std::vector<uint8_t> dense_nets(net_index_.size());
  std::vector<int32_t> other_nets;
  for (const auto& conflicts : conflicting_nets)
    for (int32_t net : conflicts) {
      if (isDenseNet(net))
        dense_nets[net] = 1;
      else
        other_nets.push_back(net);
    }
  std::sort(other_nets.begin(), other_nets.end());
  other_nets.erase(std::unique(other_nets.begin(), other_nets.end()), other_nets.end());
  std::set<int32_t> nets;
  auto other = other_nets.begin();
  for (size_t i = 0; i < dense_nets.size(); ++i) {
    if (!dense_nets[i])
      continue;
    const auto net = static_cast<int32_t>(i);
    while (other != other_nets.end() && *other < net)
      nets.emplace_hint(nets.end(), *other++);
    nets.emplace_hint(nets.end(), net);
  }
  while (other != other_nets.end())
    nets.emplace_hint(nets.end(), *other++);
  has_spatial_history_ |= !nets.empty();
  clearDirtyTracks();
  return nets;
}

std::set<int32_t> TATrackTable::scanOverflow(double history_penalty)
{
  std::set<int32_t> overflow_net_set;
  // reused across tracks to avoid per-track allocations
  std::vector<Entry*> ordered;
  std::set<int32_t> nets_on_track;
  std::set<int32_t> conflict_net_set;
  std::unordered_map<int32_t, int32_t> active_interval_count_by_net;
  std::set<int32_t> active_unmarked_net_set;
  std::priority_queue<std::pair<int32_t, int32_t>, std::vector<std::pair<int32_t, int32_t>>, std::greater<>> active_end_queue;

  // only tracks whose usage changed since the last scan can have a new conflict
  for (TrackState* state : dirty_tracks_) {
    if (!state->usage || state->usage->active_count < 2) {
      continue;
    }
    // Record sweep order for the overlap rounding fallback.
    ordered.clear();
    for (auto& item : state->usage->intervals)
      if (item.prev != kFree)
        ordered.push_back(&item);
    std::sort(ordered.begin(), ordered.end(), [](const Entry* a, const Entry* b) {
      return std::tie(a->interval.begin, a->interval.end, a->order.sequence, a->order.ordinal)
             < std::tie(b->interval.begin, b->interval.end, b->order.sequence, b->order.ordinal);
    });
    nets_on_track.clear();
    for (size_t i = 0; i < ordered.size(); ++i) {
      auto& item = *ordered[i];
      item.order = {next_sequence_++};
      const auto& interval = item.interval;
      nets_on_track.insert(interval.net_idx);
    }
    if (nets_on_track.size() < 2) {
      continue;
    }

    // An interval [begin, end) is live at x iff begin <= x < end. Everything ending at or before the
    // current begin is retired first, so touching endpoints (end == begin) do not count as overlap.
    // a net can hold several intervals on one track, so count live intervals instead of keeping a net set
    conflict_net_set.clear();
    active_interval_count_by_net.clear();
    active_unmarked_net_set.clear();
    while (!active_end_queue.empty()) {
      active_end_queue.pop();
    }

    for (const Entry* item : ordered) {
      const auto& interval = item->interval;
      const int32_t net_idx = interval.net_idx;

      // retire expired intervals; a net stays live until its last interval expires
      while (!active_end_queue.empty() && active_end_queue.top().first <= interval.begin) {
        const int32_t expired_net_idx = active_end_queue.top().second;
        active_end_queue.pop();
        auto count_iter = active_interval_count_by_net.find(expired_net_idx);
        --(count_iter->second);
        if (count_iter->second > 0) {
          continue;
        }
        active_interval_count_by_net.erase(count_iter);
        active_unmarked_net_set.erase(expired_net_idx);
      }

      // every live interval covers the current begin, hence they all overlap each other:
      // one conflict marks the current net and all live nets at once
      // map size == number of live nets
      const bool net_is_live = active_interval_count_by_net.contains(net_idx);
      const bool other_net_is_live = net_is_live ? active_interval_count_by_net.size() > 1 : !active_interval_count_by_net.empty();
      if (other_net_is_live) {
        conflict_net_set.insert(net_idx);
        conflict_net_set.insert(active_unmarked_net_set.begin(), active_unmarked_net_set.end());
        active_unmarked_net_set.clear();
        if (conflict_net_set.size() == nets_on_track.size()) {
          break;  // every net on this track is already in conflict, the rest cannot add anything
        }
      }

      // the current interval becomes live; nets already in conflict never rejoin the unmarked set
      int32_t& active_interval_count = active_interval_count_by_net[net_idx];
      if (active_interval_count == 0 && !conflict_net_set.contains(net_idx)) {
        active_unmarked_net_set.insert(net_idx);
      }
      active_interval_count++;
      active_end_queue.emplace(interval.end, net_idx);
    }

    if (conflict_net_set.empty()) {
      continue;
    }
    // penalize the track once per scan, not once per conflict
    state->history_cost += history_penalty;
    overflow_net_set.insert(conflict_net_set.begin(), conflict_net_set.end());
  }
  clearDirtyTracks();
  return overflow_net_set;
}

}  // namespace irt
