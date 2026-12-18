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

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "refinement/TARefinement.hpp"

namespace irt {

class Database;

class TATrackTable
{
 public:
  struct Key
  {
    int32_t layer_idx = -1;
    int32_t track_coord = 0;

    bool operator==(const Key& rhs) const
    {
      return layer_idx == rhs.layer_idx && track_coord == rhs.track_coord;
    }

    struct Hash
    {
      size_t operator()(const Key& key) const
      {
        uint64_t value = static_cast<uint64_t>(key.pack()) * 0x9E3779B97F4A7C15ULL;
        return static_cast<size_t>(value ^ (value >> 32));
      }
    };

   private:
    uint64_t pack() const { return (uint64_t{static_cast<uint32_t>(layer_idx)} << 32) | static_cast<uint32_t>(track_coord); }
  };

  struct Overlap
  {
    int32_t interval_num = 0;
    double length = 0.0;
  };

  TATrackTable() = default;
  ~TATrackTable() = default;

  void clear(int32_t bucket_width = 0, Database* database = nullptr);
  void releaseUsageForRefinement();
  void beginWave();
  bool hasWaveConflict(const Key& key, int32_t begin, int32_t end) const;
  void ripupNet(int32_t net_idx, bool record_wave = false);
  Overlap getOverlap(const Key& key, int32_t begin, int32_t end, int32_t net_idx) const;
  std::set<int32_t> scanOverflow(double history_penalty);
  std::set<int32_t> scanLocalOverflow(double history_penalty);
  bool hasSpatialHistory() const { return has_spatial_history_; }
  bool hasSpatialHistory(const Key& key) const;
  double getLocalHistoryCost(const Key& key, const std::vector<std::pair<int32_t, int32_t>>& spans) const;
  double getLocalHistoryCost(const Key& key, int32_t begin, int32_t end) const;
  double getHistoryCost(const Key& key) const;

  struct UsageOrder
  {
    uint64_t sequence;
    uint64_t ordinal = 0;
  };
  uint64_t reserveUsageOrder(size_t count) { return std::exchange(next_sequence_, next_sequence_ + count); }
  void addUsage(const Key& key, int32_t begin, int32_t end, int32_t net_idx, UsageOrder* order = nullptr, bool record_wave = false);

 private:
  using Interval = TATrackInterval;
  static constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();
  static constexpr uint32_t kFree = kNone - 1;
  static constexpr int kBucketLevels = 3;
  static constexpr int kMaxBucketSpan = 4;
  int bucket_shift_ = 12;
  uint64_t next_sequence_ = 0;

  struct Entry
  {
    Interval interval;
    uint32_t bucket;
    uint32_t prev;
    uint32_t next;  // Wide bucket position or next free slot when unlinked.
    UsageOrder order;
  };

  struct Bucket
  {
    int32_t coordinate;
    uint32_t head_idx;
  };

  struct TrackUsage
  {
    std::vector<Entry> intervals;
    // Stable bucket heads and intrusive links keep net handles valid during rip-up.
    std::array<std::vector<Bucket>, kBucketLevels> buckets;
    std::vector<uint32_t> heads;
    std::vector<uint32_t> wide_intervals;
    uint32_t free_slot = kNone;
    size_t active_count = 0;
  };

  struct TrackState
  {
    Key key;
    uint8_t dirty = 0;
    uint32_t wave_dirty_head = kNone;
    uint64_t wave_epoch = 0;
    double history_cost = 0.0;
    std::unique_ptr<TASpatialHistory> spatial_history;
    std::unique_ptr<TrackUsage> usage;
  };
  struct LayerTracks
  {
    std::vector<int32_t> coords;
    std::vector<TrackState> tracks;
    int64_t step = 0;
  };
  struct Handle
  {
    TrackState* track;
    uint32_t slot;
  };
  struct WaveDirtyInterval
  {
    int32_t begin;
    int32_t end;
    uint32_t next;
  };

  int bucketShift(int level) const { return bucket_shift_ + 4 * level; }
  uint32_t getBucket(TrackUsage& track, const Interval& interval);
  const TrackState* findGridTrack(const Key& key) const;
  const TrackState* findTrack(const Key& key) const;
  TrackState& getOrCreateTrack(const Key& key);
  bool isDenseNet(int32_t net_idx) const { return net_idx >= 0 && static_cast<size_t>(net_idx) < net_index_.size(); }
  void recordWaveInterval(TrackState& state, int32_t begin, int32_t end);
  void markDirty(TrackState& track);
  void clearDirtyTracks();

  std::vector<LayerTracks> layers_;
  std::unordered_map<Key, TrackState, Key::Hash> off_grid_;
  size_t dense_net_count_ = 0;
  std::vector<std::vector<Handle>> net_index_;
  std::unordered_map<int32_t, std::vector<Handle>> other_nets_;
  std::vector<TrackState*> dirty_tracks_;
  uint64_t wave_epoch_ = 0;
  std::vector<WaveDirtyInterval> wave_dirty_intervals_;
  bool has_spatial_history_ = false;
};

}  // namespace irt
