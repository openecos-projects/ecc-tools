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
#include "RTInterface.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <thread>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "DRCEngine.hpp"
#include "DRCInterface.hpp"
#include "DetailedRouter.hpp"
#include "EarlyRouter.hpp"
#include "FastEgr.hpp"
#include "FixedRouting.h"
#include "GDSPlotter.hpp"
#include "GlobalRouter.hpp"
#include "Monitor.hpp"
#include "PinAccessor.hpp"
#include "PlanarRect.hpp"
#include "RTHeader.hpp"
#include "ReplayCapture.h"
#include "SpacingOptimizer.hpp"
#include "TARouter.hpp"
#include "TOPOBuilder.hpp"
#include "ViolationReporter.hpp"
#include "feature_irt.h"
#include "feature_manager.h"
#include "idm.h"
#include "refinement/DRRefinement.hpp"

namespace irt {
namespace {
enum
{
  kPinAccess,
  kBaseGR,
  kGlobalRoute,
  kTrackAssign,
  kDRIter1,
  kDRMiddleCleanBefore,
  kDRMiddleCleanAfter,
  kDRIter,
  kDRPreRepair,
  kDRFinalClean,
  kDRResidual,
  kDRDone,
  kSpacingOpt,
  kEnd
};

struct RoutingStage
{
  std::string_view stop_after;
  std::string_view resume_from;
  std::string_view diagnostic_name;
  DRCheckpointStage dr_checkpoint = DRCheckpointStage::kNone;
};

constexpr std::array<RoutingStage, kEnd> kRoutingStages{{
    {"pa", "", "PinAccessor"},
    {"basegr", "gr", "Base GR"},
    {"gr", "gr_refine", "GlobalRouter"},
    {"ta", "ta", "TARouter"},
    {"dr_iter1", "dr", "dr_iter1", DRCheckpointStage::kIter1},
    {"dr_middleclean_before", "dr_iter2", "dr_middleclean_before", DRCheckpointStage::kMiddleCleanBefore},
    {"dr_middleclean_after", "dr_middleclean", "dr_middleclean_after", DRCheckpointStage::kMiddleCleanAfter},
    {"dr_iter", "dr_middleclean_after", "dr_iter", DRCheckpointStage::kIter},
    {"dr_prerepair", "dr_prerepair", "dr_prerepair", DRCheckpointStage::kPreRepair},
    {"dr_finalclean", "dr_finalclean", "dr_finalclean", DRCheckpointStage::kFinalClean},
    {"dr_residual", "dr_residual", "dr_residual", DRCheckpointStage::kResidual},
    {"dr", "dr_postclean", "DetailedRouter"},
    {"", "so", ""},
}};

std::string readRoutingStageStop()
{
  const char* value = std::getenv("ECC_RT_STOP_AFTER");
  if (value == nullptr || *value == '\0') {
    return {};
  }
  std::string stage(value);
  std::ranges::transform(stage, stage.begin(), [](unsigned char ch) { return std::tolower(ch); });
  if (std::ranges::find(kRoutingStages, stage, &RoutingStage::stop_after) != kRoutingStages.end()) {
    return stage;
  }
  throw std::invalid_argument(
      "ECC_RT_STOP_AFTER must be pa, basegr, gr, ta, dr_iter1, dr_middleclean_before, dr_middleclean_after, "
      "dr_iter, dr_prerepair, dr_finalclean, dr_residual, or dr");
}

bool readDRCheckpointEnabled()
{
  const char* value = std::getenv("ECC_RT_DR_CHECKPOINT");
  if (value == nullptr || *value == '\0') {
    return false;
  }
  std::string flag(value);
  std::ranges::transform(flag, flag.begin(), [](unsigned char c) { return std::tolower(c); });
  if (flag == "1" || flag == "true" || flag == "on" || flag == "yes") {
    return true;
  }
  if (flag == "0" || flag == "false" || flag == "off" || flag == "no") {
    return false;
  }
  throw std::invalid_argument("ECC_RT_DR_CHECKPOINT must be 1, true, on, yes, 0, false, off, or no");
}

using CheckpointStage = RTInterface::CheckpointStage;
constexpr uint32_t kBaseGRCheckpointStage = 5;
constexpr auto kBaseGRCheckpointName = "basegr.ckpt";

const char* checkpointName(CheckpointStage stage)
{
  switch (stage) {
    case CheckpointStage::kPA:
      return "pa.ckpt";
    case CheckpointStage::kGR:
      return "gr.ckpt";
    case CheckpointStage::kTA:
      return "ta.ckpt";
    case CheckpointStage::kDR:
      return "dr.ckpt";
  }
  throw std::invalid_argument("Invalid routing checkpoint stage");
}

std::string checkpointName(DRCheckpointStage stage)
{
  const auto it = std::ranges::find(kRoutingStages, stage, &RoutingStage::dr_checkpoint);
  if (stage == DRCheckpointStage::kNone || it == kRoutingStages.end()) {
    throw std::invalid_argument("Invalid mid-DR checkpoint stage");
  }
  return std::string(it->stop_after) + ".ckpt";
}

template <bool Reading>
class CheckpointIO
{
 public:
  using Stream = std::conditional_t<Reading, std::ifstream, std::ofstream>;
  static constexpr bool reading = Reading;

  explicit CheckpointIO(const std::filesystem::path& path) : _path(path), _stream(path, std::ios::binary), _buffer(1 << 20)
  {
    if (!_stream) {
      fail("cannot open file");
    }
    if constexpr (Reading) {
      _remaining = std::filesystem::file_size(path);
    }
  }

  template <typename T>
  T value(T data = {})
  {
    static_assert(std::endian::native == std::endian::little);
    static_assert(std::is_same_v<T, int32_t> || std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t> || std::is_same_v<T, uint8_t>);
    if constexpr (Reading) {
      if (_end - _pos < sizeof(T)) {
        refill();
      }
      if (_end - _pos < sizeof(T)) {
        fail("truncated file");
      }
      std::memcpy(&data, _buffer.data() + _pos, sizeof(T));
      _remaining -= sizeof(T);
    } else {
      if (_buffer.size() - _pos < sizeof(T)) {
        flush();
      }
      std::memcpy(_buffer.data() + _pos, &data, sizeof(T));
    }
    _pos += sizeof(T);
    return data;
  }

  uint64_t count(size_t size, size_t minimum_bytes)
  {
    const auto count = value<uint64_t>(size);
    if constexpr (Reading) {
      if (count > _remaining / minimum_bytes || count > std::numeric_limits<size_t>::max()) {
        fail("invalid item count");
      }
    }
    return count;
  }

  void finish()
  {
    if constexpr (Reading) {
      if (_remaining != 0) {
        fail("trailing data");
      }
    } else {
      flush();
      _stream.close();
      if (!_stream) {
        fail("close failed");
      }
    }
  }

  [[noreturn]] void fail(const char* reason) const { throw std::runtime_error("Routing checkpoint " + _path.string() + ": " + reason); }

 private:
  std::filesystem::path _path;
  Stream _stream;
  std::vector<char> _buffer;
  size_t _pos = 0;
  size_t _end = 0;
  uint64_t _remaining = 0;

  void refill()
  {
    const size_t tail = _end - _pos;
    std::memmove(_buffer.data(), _buffer.data() + _pos, tail);
    _stream.read(_buffer.data() + tail, std::min<uint64_t>(_remaining - tail, _buffer.size() - tail));
    _end = tail + _stream.gcount();
    _pos = 0;
  }

  void flush()
  {
    _stream.write(_buffer.data(), _pos);
    if (!_stream) {
      fail("write failed");
    }
    _pos = 0;
  }
};

uint64_t technologyFingerprint(Database& db, const Config& config)
{
  uint64_t hash = 14695981039346656037ULL;
  const auto append = [&](uint64_t value) {
    for (int i = 0; i < 8; ++i) {
      hash ^= value & 255;
      hash *= 1099511628211ULL;
      value >>= 8;
    }
  };
  const auto axis = [&](const ScaleAxis& tracks) {
    for (const auto* grids : {&tracks.get_x_grid_list(), &tracks.get_y_grid_list()}) {
      std::set<std::array<int32_t, 3>> runs;
      for (const auto& grid : *grids)
        runs.insert({grid.get_start_line(), grid.get_step_length(), grid.get_step_num()});
      append(runs.size());
      for (const auto& run : runs)
        for (int32_t value : run)
          append(value);
    }
  };
  append(config.bottom_routing_layer_idx);
  append(config.top_routing_layer_idx);
  append(db.get_routing_layer_list().size());
  for (auto& layer : db.get_routing_layer_list()) {
    append(layer.get_layer_idx());
    append(layer.get_layer_order());
    append(static_cast<uint32_t>(layer.get_prefer_direction()));
    axis(layer.get_track_axis());
  }
  axis(db.get_gcell_axis());
  return hash;
}

template <typename IO>
void checkpointHeader(IO& io, uint32_t stage, Database& db, const Config& config, uint32_t version = 4)
{
  uint64_t pin_count = 0;
  for (auto& net : db.get_net_list()) {
    pin_count += net.get_pin_list().size();
  }
  constexpr uint64_t magic = 0x54504b4354524345;
  constexpr int32_t kCheckpointMultiAPMode = 2;
  const auto& die = db.get_die().get_real_rect();
  if (io.value(magic) != magic || io.value(version) != version || io.value(stage) != stage
      || io.value(static_cast<uint64_t>(db.get_net_list().size())) != db.get_net_list().size() || io.value(pin_count) != pin_count
      || io.value(die.get_ll_x()) != die.get_ll_x() || io.value(die.get_ll_y()) != die.get_ll_y() || io.value(die.get_ur_x()) != die.get_ur_x()
      || io.value(die.get_ur_y()) != die.get_ur_y() || io.value(config.bottom_routing_layer_idx) != config.bottom_routing_layer_idx
      || io.value(config.top_routing_layer_idx) != config.top_routing_layer_idx || io.value(kCheckpointMultiAPMode) != kCheckpointMultiAPMode) {
    io.fail("stage, version, or design fingerprint mismatch");
  }
  const auto fingerprint = technologyFingerprint(db, config);
  if (io.value(fingerprint) != fingerprint)
    io.fail("routing technology fingerprint mismatch");
}

template <typename IO>
void checkpointRect(IO& io, PlanarRect& rect)
{
  const auto ll_x = io.value(rect.get_ll_x());
  const auto ll_y = io.value(rect.get_ll_y());
  const auto ur_x = io.value(rect.get_ur_x());
  const auto ur_y = io.value(rect.get_ur_y());
  if constexpr (IO::reading) {
    rect = PlanarRect(ll_x, ll_y, ur_x, ur_y);
  }
}

template <typename IO>
void checkpointCoord(IO& io, auto& coord)
{
  const auto x = io.value(coord.get_x());
  const auto y = io.value(coord.get_y());
  if constexpr (IO::reading) {
    coord.set_coord(x, y);
  }
}

template <typename IO, typename Vector, typename Record>
void checkpointVector(IO& io, Vector& values, size_t minimum_bytes, Record record)
{
  const auto count = io.count(values.size(), minimum_bytes);
  if constexpr (IO::reading) {
    values.resize(count);
  }
  for (auto& value : values) {
    record(io, value);
  }
}

template <typename IO, typename T, typename Record>
void checkpointMap(IO& io, std::map<int32_t, T>& map, Record record)
{
  const auto count = io.count(map.size(), sizeof(int32_t));
  if constexpr (IO::reading) {
    map.clear();
    for (uint64_t i = 0; i < count; ++i) {
      const auto key = io.template value<int32_t>();
      if (!map.empty() && key <= map.rbegin()->first) {
        io.fail("unordered map keys");
      }
      auto it = map.emplace_hint(map.end(), key, T{});
      record(io, it->second);
    }
  } else {
    for (auto& [key, value] : map) {
      io.value(key);
      record(io, value);
    }
  }
}

template <typename IO>
void checkpointScalar(IO& io, auto& value)
{
  using T = std::remove_reference_t<decltype(value)>;
  if constexpr (std::is_same_v<T, double>) {
    value = std::bit_cast<double>(io.value(std::bit_cast<uint64_t>(value)));
  } else {
    value = io.value(value);
  }
}

template <typename IO, typename T>
void checkpointScalarMap(IO& io, std::map<int32_t, T>& map)
{
  checkpointMap(io, map, [](auto& stream, T& value) { checkpointScalar(stream, value); });
}

template <typename IO>
void checkpointVia(IO& io, ViaMasterIdx& via)
{
  const auto below = io.value(via.get_below_layer_idx());
  const auto idx = io.value(via.get_via_idx());
  if constexpr (IO::reading) {
    via = ViaMasterIdx(below, idx);
  }
}

template <typename IO>
void checkpointLayerCoord(IO& io, auto& coord)
{
  checkpointCoord(io, coord);
  const auto layer = io.value(coord.get_layer_idx());
  if constexpr (IO::reading) {
    coord.set_layer_idx(layer);
  }
}

template <typename IO>
void checkpointAccessPoint(IO& io, AccessPoint& ap)
{
  checkpointCoord(io, ap.get_real_coord());
  checkpointCoord(io, ap.get_grid_coord());
  const auto layer = io.value(ap.get_layer_idx());
  const auto pin = io.value(ap.get_pin_idx());
  const auto tier = io.value(static_cast<uint8_t>(ap.get_landing_tier()));
  if constexpr (IO::reading) {
    if (tier > static_cast<uint8_t>(PALandingTier::kUncertifiedFallback))
      io.fail("invalid landing tier");
    ap.set_landing_tier(static_cast<PALandingTier>(tier));
  }
  double cost = ap.get_init_cost();
  checkpointScalar(io, cost);
  checkpointVector(io, ap.get_candidate_via_list(), 8, checkpointVia<IO>);
  if constexpr (IO::reading) {
    ap.set_layer_idx(layer);
    ap.set_pin_idx(pin);
    ap.set_init_cost(cost);
  }
}

template <typename IO>
void checkpointPatch(IO& io, EXTLayerRect& rect)
{
  checkpointRect(io, rect.get_real_rect());
  checkpointRect(io, rect.get_grid_rect());
  const auto layer = io.value(rect.get_layer_idx());
  if constexpr (IO::reading) {
    rect.set_layer_idx(layer);
  }
}

template <typename IO>
void checkpointRoutes(IO& io, std::map<int32_t, std::vector<Segment<LayerCoord>>>& routes)
{
  checkpointMap(io, routes, [](IO& stream, auto& segments) {
    checkpointVector(stream, segments, 32, [](IO& in, auto& segment) {
      checkpointLayerCoord(in, segment.get_first());
      checkpointLayerCoord(in, segment.get_second());
      checkpointVia(in, segment.get_via_master_idx());
    });
  });
}

template <typename IO>
void checkpointPatches(IO& io, std::map<int32_t, std::vector<EXTLayerRect>>& patches)
{
  checkpointMap(io, patches, [](IO& stream, auto& list) { checkpointVector(stream, list, 36, checkpointPatch<IO>); });
}

template <typename IO>
void checkpointViolation(IO& io, Violation& violation)
{
  const auto type = io.value(static_cast<int32_t>(violation.get_violation_type()));
  checkpointPatch(io, violation.get_violation_shape());
  const auto routing = io.value(static_cast<uint8_t>(violation.get_is_routing()));
  const auto size = io.value(violation.get_required_size());
  int32_t origin_layer = -1;
  bool origin_is_routing = true;
  if constexpr (!IO::reading) {
    auto& shape = violation.get_violation_shape();
    const auto layer = shape.get_layer_idx();
    shape.set_layer_idx(-1);
    origin_layer = violation.get_origin_layer_idx();
    shape.set_layer_idx(layer);
    origin_is_routing = origin_layer < 0 || violation.get_origin_is_routing();
  }
  const auto origin = io.value(origin_layer);
  const auto origin_routing = io.value(static_cast<uint8_t>(origin_is_routing));
  auto& nets = violation.get_violation_net_set();
  const auto count = io.count(nets.size(), sizeof(int32_t));
  if constexpr (IO::reading) {
    violation.set_violation_type(static_cast<ViolationType>(type));
    violation.set_is_routing(routing);
    violation.set_required_size(size);
    violation.set_origin_layer(origin, origin_routing);
    for (uint64_t i = 0; i < count; ++i) {
      nets.emplace_hint(nets.end(), io.template value<int32_t>());
    }
  } else {
    for (int32_t net : nets) {
      io.value(net);
    }
  }
}

template <typename IO>
void checkpointDetailedState(IO& io, Database& db)
{
  checkpointRoutes(io, db.get_net_detailed_result_map());
  checkpointPatches(io, db.get_net_detailed_patch_map());
  auto& tree = db.get_violation_rtree();
  const auto count = io.count(tree.size(), 42);
  if constexpr (IO::reading) {
    tree.clear();
    std::vector<Database::ViolationRTree::value_type> values;
    values.reserve(count);
    for (uint64_t i = 0; i < count; ++i) {
      auto& [box, violation] = values.emplace_back();
      checkpointViolation(io, violation);
      box = RTUTIL.convertToBGRectInt(violation.get_violation_shape().get_real_rect());
    }
    tree = Database::ViolationRTree(values.begin(), values.end());
  } else {
    for (const auto& [box, value] : tree) {
      auto violation = value;
      checkpointViolation(io, violation);
    }
  }
}

template <typename IO>
void checkpointSummary(IO& io, auto& summary)
{
  checkpointScalarMap(io, summary.routing_wire_length_map);
  checkpointScalar(io, summary.total_wire_length);
  checkpointScalarMap(io, summary.cut_via_num_map);
  checkpointScalar(io, summary.total_via_num);
  if constexpr (requires { summary.total_patch_num; }) {
    checkpointScalarMap(io, summary.routing_patch_num_map);
    checkpointScalar(io, summary.total_patch_num);
  }
  checkpointScalarMap(io, summary.routing_violation_num_map);
  checkpointScalar(io, summary.total_violation_num);
}

template <typename IO>
void checkpointDRSummaries(IO& io, Summary& summary)
{
  checkpointSummary(io, summary.ta_summary);
  checkpointMap(io, summary.iter_dr_summary_map, [](IO& in, auto& dr) { checkpointSummary(in, dr); });
}

template <typename IO, typename Set, typename Record>
void checkpointSet(IO& io, Set& values, size_t minimum_bytes, Record record)
{
  const auto count = io.count(values.size(), minimum_bytes);
  if constexpr (IO::reading) {
    values.clear();
    for (uint64_t i = 0; i < count; ++i) {
      typename Set::value_type value{};
      record(value);
      if (!values.empty() && !values.key_comp()(*values.rbegin(), value)) {
        io.fail("unordered set entries");
      }
      values.emplace_hint(values.end(), std::move(value));
    }
  } else {
    for (auto value : values) {
      record(value);
    }
  }
}

template <typename IO>
void checkpointMiddleClean(IO& io, DRCheckpointStage stage, DRMiddleCheckpoint& middle)
{
  const auto problem = [&](DRMiddleProblem& value) {
    auto& [rule, layer, routing, x, y, nets] = value;
    checkpointScalar(io, rule);
    checkpointScalar(io, layer);
    const auto is_routing = io.value(static_cast<uint8_t>(routing));
    if (is_routing > 1) {
      io.fail("invalid MiddleClean layer type");
    }
    routing = is_routing != 0;
    checkpointScalar(io, x);
    checkpointScalar(io, y);
    checkpointVector(io, nets, sizeof(int32_t), [](IO& stream, int32_t& net) { checkpointScalar(stream, net); });
  };
  constexpr size_t kProblemBytes = 4 * sizeof(int32_t) + sizeof(uint8_t) + sizeof(uint64_t);
  checkpointSet(io, middle.active, kProblemBytes, problem);
  if (stage == DRCheckpointStage::kMiddleCleanBefore) {
    checkpointSet(io, middle.stalled, kProblemBytes, problem);
    checkpointSet(io, middle.yielded_ids, 8, [&](DRBoxId& id) {
      const auto x = io.value(id.get_x());
      const auto y = io.value(id.get_y());
      id = DRBoxId(x, y);
    });
  } else {
    checkpointScalar(io, middle.cooldown);
    if (middle.cooldown < 0) {
      io.fail("invalid MiddleClean cooldown");
    }
  }
}

template <typename IO>
void checkpointDRPayload(IO& io, DRCheckpointStage stage, DRModelResult& result, Summary& summary, DRCheckpointMetadata& metadata, DRMiddleCheckpoint* middle)
{
  checkpointScalar(io, metadata.iter);
  const auto flag = [&](bool& field) {
    const auto value = io.value(static_cast<uint8_t>(field));
    if constexpr (IO::reading) {
      if (value > 1) {
        io.fail("invalid DR phase flag");
      }
      field = value != 0;
    }
  };
  flag(metadata.initial_routing);
  flag(metadata.clean_multi_ap_active);
  auto& unlocked = metadata.unlocked_conflict_pins;
  std::vector<std::pair<int32_t, int32_t>> indices(unlocked.begin(), unlocked.end());
  checkpointVector(io, indices, 8, [](IO& in, auto& pair) {
    checkpointScalar(in, pair.first);
    checkpointScalar(in, pair.second);
  });
  if constexpr (IO::reading) {
    auto& nets = RTDM.getDatabase().get_net_list();
    for (auto [net, pin] : indices) {
      if (net < 0 || size_t(net) >= nets.size() || pin < 0 || size_t(pin) >= nets[net].get_pin_list().size() || !unlocked.emplace(net, pin).second)
        io.fail("invalid unlocked pin");
    }
  }
  flag(metadata.pre_cleaned);
  flag(metadata.clean_verified_connectivity);
  flag(metadata.residual_verified_connectivity);
  flag(metadata.full_route_violations_valid);
  const bool middle_clean = stage == DRCheckpointStage::kMiddleCleanBefore || stage == DRCheckpointStage::kMiddleCleanAfter;
  if constexpr (IO::reading) {
    if (metadata.iter < (middle_clean ? 2 : 1) || metadata.initial_routing || (stage == DRCheckpointStage::kIter1 && metadata.iter != 1)) {
      io.fail("invalid DR iteration");
    }
  }
  checkpointRoutes(io, result.get_net_detailed_result_map());
  checkpointPatches(io, result.get_net_detailed_patch_map());
  checkpointMap(io, result.get_net_pin_access_override_map(), [](IO& stream, auto& list) {
    int32_t previous = -1;
    checkpointVector(stream, list, 24, [&](IO& in, DRPinAccessOverride& entry) {
      checkpointScalar(in, entry.pin_idx);
      checkpointLayerCoord(in, entry.coord);
      checkpointVia(in, entry.via_master_idx);
      if (entry.pin_idx <= previous)
        in.fail("unordered pin overrides");
      previous = entry.pin_idx;
    });
    if (list.empty())
      stream.fail("empty pin override list");
  });
  checkpointVector(io, result.get_route_violation_list(), 58, checkpointViolation<IO>);
  checkpointDRSummaries(io, summary);
  if (middle_clean) {
    DRMiddleCheckpoint empty;
    checkpointMiddleClean(io, stage, middle ? *middle : empty);
  }
}

template <typename IO>
void checkpointPayload(IO& io, CheckpointStage stage, Database& db)
{
  auto& summary = db.get_summary();
  if (stage == CheckpointStage::kGR) {
    checkpointRoutes(io, db.get_net_global_result_map());
    return;
  }
  if (stage == CheckpointStage::kPA) {
    for (auto& net : db.get_net_list()) {
      auto& pin_list = net.get_pin_list();
      if (io.value(net.get_net_idx()) != net.get_net_idx() || io.value(static_cast<uint64_t>(pin_list.size())) != pin_list.size()) {
        io.fail("net or pin layout mismatch");
      }
      auto& bbox = net.get_bounding_box();
      checkpointRect(io, bbox.get_real_rect());
      checkpointRect(io, bbox.get_grid_rect());
      for (auto& pin : pin_list) {
        if (io.value(pin.get_pin_idx()) != pin.get_pin_idx()) {
          io.fail("pin index mismatch");
        }
        checkpointAccessPoint(io, pin.get_access_point());
        auto& candidates = pin.get_candidate_access_point_list();
        checkpointVector(io, candidates, 41, checkpointAccessPoint<IO>);
        checkpointVector(io, pin.get_conflict_candidate_access_point_list(), 41, checkpointAccessPoint<IO>);
        const auto risk = io.value(static_cast<uint8_t>(pin.get_pa_conflict_risk()));
        if constexpr (IO::reading) {
          if (risk > 1)
            io.fail("invalid pin risk flag");
          pin.set_pa_conflict_risk(risk);
        }
        const auto early = io.value(static_cast<uint64_t>(pin.get_early_candidate_access_point_count()));
        if constexpr (IO::reading) {
          if (early > candidates.size()) {
            io.fail("invalid early access point count");
          }
          pin.set_early_candidate_access_point_count(early);
        }
      }
    }
    checkpointScalarMap(io, db.get_net_steiner_length_map());
    checkpointMap(io, summary.iter_pa_summary_map, [](IO& in, auto& pa) { checkpointSummary(in, pa); });
  } else if (stage == CheckpointStage::kDR) {
    checkpointDRSummaries(io, summary);
  } else {
    checkpointSummary(io, summary.ta_summary);
  }
  checkpointDetailedState(io, db);
}

template <typename IO>
void checkpointBaseGRPayload(IO& io, auto& grid, auto& nets, const GRParams& params)
{
  const auto bottom = grid.getBottomLayerIdx(), top = grid.getTopLayerIdx();
  const auto x_size = grid.getXSize(), y_size = grid.getYSize();
  const auto net_count = static_cast<uint64_t>(nets.size());
  constexpr uint8_t tiered_reserve = 1;
  const auto layer_balance = static_cast<uint8_t>(params.enable_layer_balance);
  if (io.value(x_size) != x_size || io.value(y_size) != y_size || io.value(net_count) != net_count || io.value(tiered_reserve) != tiered_reserve
      || io.value(layer_balance) != layer_balance) {
    io.fail("base GR grid, net count, or routing flags mismatch");
  }

  const auto visit_edges = [&](auto&& visit) {
    for (int32_t layer = bottom; layer <= top; ++layer) {
      const auto& edges = grid.getEdgeMap(layer);
      for (int32_t x = 0; x < edges.get_x_size(); ++x) {
        for (int32_t y = 0; y < edges.get_y_size(); ++y) {
          const GRWireEdgeId id{x, y, layer};
          visit(id, grid.getWireEdge(id));
        }
      }
    }
  };
  constexpr size_t edge_bytes = 3 * sizeof(int32_t) + 2 * sizeof(uint64_t);
  if constexpr (IO::reading) {
    const auto edge_count = io.count(0, edge_bytes);
    // Supply analysis can populate reserved supply before the checkpoint is loaded.
    visit_edges([](const auto&, GRWireEdge& edge) { edge.reserved_supply = edge.routing_demand = 0.0; });
    GRWireEdgeId previous;
    for (uint64_t i = 0; i < edge_count; ++i) {
      const auto layer = io.template value<int32_t>();
      const auto x = io.template value<int32_t>(), y = io.template value<int32_t>();
      const GRWireEdgeId id{x, y, layer};
      if (layer < bottom || layer > top || !grid.hasWireEdge(id) || !(previous < id)) {
        io.fail("invalid or unordered base GR edge");
      }
      auto& edge = grid.getWireEdge(id);
      checkpointScalar(io, edge.reserved_supply);
      checkpointScalar(io, edge.routing_demand);
      previous = id;
    }
  } else {
    const auto has_state
        = [](const GRWireEdge& edge) { return std::bit_cast<uint64_t>(edge.reserved_supply) != 0 || std::bit_cast<uint64_t>(edge.routing_demand) != 0; };
    size_t edge_count = 0;
    visit_edges([&](const auto&, const auto& edge) { edge_count += has_state(edge); });
    io.count(edge_count, edge_bytes);
    visit_edges([&](const auto& id, const auto& edge) {
      if (has_state(edge)) {
        io.value(id.layer_idx);
        io.value(id.x);
        io.value(id.y);
        io.value(std::bit_cast<uint64_t>(edge.reserved_supply));
        io.value(std::bit_cast<uint64_t>(edge.routing_demand));
      }
    });
  }

  const auto has_coord = [&](const PlanarCoord& coord) { return coord.get_x() >= 0 && coord.get_x() < x_size && coord.get_y() >= 0 && coord.get_y() < y_size; };
  const auto has_layer = [&](int32_t layer) { return bottom <= layer && layer <= top; };
  const auto checkpoint_tree = [&](auto& tree) {
    checkpointVector(io, tree.wire_list, 6 * sizeof(int32_t), [&](IO& stream, auto& wire) {
      checkpointLayerCoord(stream, wire.first);
      checkpointLayerCoord(stream, wire.second);
      if constexpr (IO::reading) {
        if (!has_coord(wire.first) || !has_coord(wire.second) || !has_layer(wire.first.get_layer_idx())
            || !GRWireEdgeIter(grid, wire.first, wire.second).isLegal()) {
          io.fail("invalid base GR wire segment");
        }
      }
    });
    checkpointVector(io, tree.via_list, 4 * sizeof(int32_t), [&](IO& stream, auto& via) {
      checkpointCoord(stream, via.coord);
      const auto lower = stream.value(via.bottom_layer_idx), upper = stream.value(via.top_layer_idx);
      if constexpr (IO::reading) {
        if (!has_coord(via.coord) || !has_layer(lower) || !has_layer(upper) || lower >= upper) {
          io.fail("invalid base GR via stack");
        }
        via.bottom_layer_idx = lower;
        via.top_layer_idx = upper;
      }
    });
  };
  for (auto& net : nets) {
    const auto net_idx = net.get_origin_net()->get_net_idx();
    if (io.value(net_idx) != net_idx) {
      io.fail("base GR net index mismatch");
    }
    if constexpr (IO::reading) {
      GRTree tree;
      checkpoint_tree(tree);
      net.set_tree(std::move(tree));
    } else {
      checkpoint_tree(net.get_tree());
    }
  }
}

void saveCheckpoint(const std::filesystem::path& path, auto payload)
{
  std::filesystem::create_directories(path.parent_path());
  auto temp = path;
  temp += ".tmp";
  try {
    CheckpointIO<false> io(temp);
    payload(io);
    io.finish();
    std::filesystem::rename(temp, path);
  } catch (...) {
    std::error_code error;
    std::filesystem::remove(temp, error);
    throw;
  }
}

}  // namespace

// public

RTInterface& RTInterface::getInst()
{
  if (_rt_interface_instance == nullptr) {
    _rt_interface_instance = new RTInterface();
  }
  return *_rt_interface_instance;
}

void RTInterface::destroyInst()
{
  if (_rt_interface_instance != nullptr) {
    delete _rt_interface_instance;
    _rt_interface_instance = nullptr;
  }
}

#if 1  // 外部调用RT的API

#if 1  // iRT

void RTInterface::initRT(std::map<std::string, std::any> config_map)
{
  _eco_dirty_nets_enabled = false;
  _eco_routing_succeeded = false;
  _eco_dirty_nets.clear();
  if (const char* path = std::getenv("ECC_RT_DIRTY_NETS_FILE"); path && *path) {
    _eco_dirty_nets_enabled = true;
    std::ifstream input(path);
    std::string name;
    while (std::getline(input, name)) {
      if (!name.empty() && name.back() == '\r') {
        name.pop_back();
      }
      if (!name.empty()) {
        _eco_dirty_nets.insert(name);
      }
    }
    if (!input.eof()) {
      throw std::runtime_error(std::string("Cannot read ECC_RT_DIRTY_NETS_FILE: ") + path);
    }
  }
  const char* directory = std::getenv("ECC_RT_CHECKPOINT_DIR");
  const char* resume_env = std::getenv("ECC_RT_RESUME_FROM");
  if (_eco_dirty_nets_enabled && ((directory && *directory) || (resume_env && *resume_env))) {
    _eco_dirty_nets.clear();
    throw std::invalid_argument("ECC_RT_DIRTY_NETS_FILE cannot be combined with routing checkpoints or ECC_RT_RESUME_FROM");
  }

  Logger::initInst();
  // clang-format off
  RTLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  RTLOG.info(Loc::current(), "_____ ________ ________     _______________________ ________ ________  ");
  RTLOG.info(Loc::current(), "___(_)___  __ \\___  __/     __  ___/___  __/___    |___  __ \\___  __/");
  RTLOG.info(Loc::current(), "__  / __  /_/ /__  /        _____ \\ __  /   __  /| |__  /_/ /__  /    ");
  RTLOG.info(Loc::current(), "_  /  _  _, _/ _  /         ____/ / _  /    _  ___ |_  _, _/ _  /      ");
  RTLOG.info(Loc::current(), "/_/   /_/ |_|  /_/          /____/  /_/     /_/  |_|/_/ |_|  /_/       ");
  RTLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  RTLOG.printLogFilePath();
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  RTDM.input(config_map);
  TOPOBuilder::initInst();
  DRCEngine::initInst();
  GDSPlotter::initInst();

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  _rt_initialized = true;
}

void RTInterface::runERT(std::map<std::string, std::any> config_map)
{
  for (const auto* name : {"-stage", "stage"}) {
    const auto option = config_map.find(name);
    if (option == config_map.end()) {
      continue;
    }
    std::string_view stage;
    if (auto value = std::any_cast<std::string>(&option->second)) {
      stage = *value;
    } else if (auto value = std::any_cast<const char*>(&option->second); value && *value) {
      stage = *value;
    }
    if (stage == "fast_egr") {
      auto session = FastEgrSession::initFromIdb(fastEgrInitOptions(config_map));
      auto result = session->refresh(nullptr, nullptr, 0, nullptr, fastEgrRefreshOptions(config_map));
      RTLOG.info(Loc::current(), "FastEGR overflow nets=", result.num_overflow_nets, " max H/V utilization=", result.h_util_max, "/", result.v_util_max,
                 " elapsed_ms=", result.elapsed_ms);
      return;
    }
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  RTTB.init();
  RTGP.init();

  EarlyRouter::initInst();
  RTER.route(std::move(config_map));
  EarlyRouter::destroyInst();

  RTTB.destroy();
  RTGP.destroy();

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RTInterface::saveStageCheckpoint(const std::filesystem::path& directory, CheckpointStage stage, Database& db, const Config& config)
{
  saveCheckpoint(directory / checkpointName(stage), [&](auto& io) {
    checkpointHeader(io, static_cast<uint32_t>(stage), db, config);
    checkpointPayload(io, stage, db);
  });
}

void RTInterface::loadStageCheckpoint(const std::filesystem::path& directory, CheckpointStage stage, Database& db, const Config& config)
{
  CheckpointIO<true> io(directory / checkpointName(stage));
  checkpointHeader(io, static_cast<uint32_t>(stage), db, config);
  checkpointPayload(io, stage, db);
  io.finish();
}

void RTInterface::saveBaseGRCheckpoint(const std::filesystem::path& directory, const GlobalRouter& router)
{
  saveCheckpoint(directory / kBaseGRCheckpointName, [&](auto& io) {
    checkpointHeader(io, kBaseGRCheckpointStage, RTDM.getDatabase(), RTDM.getConfig());
    checkpointBaseGRPayload(io, router.grid_graph_, router.net_list_, router.params_);
  });
}

void RTInterface::loadBaseGRCheckpoint(const std::filesystem::path& directory, GlobalRouter& router)
{
  CheckpointIO<true> io(directory / kBaseGRCheckpointName);
  checkpointHeader(io, kBaseGRCheckpointStage, RTDM.getDatabase(), RTDM.getConfig());
  checkpointBaseGRPayload(io, router.grid_graph_, router.net_list_, router.params_);
  io.finish();
}

void RTInterface::saveDRCheckpoint(const std::filesystem::path& directory, DRCheckpointStage stage, DRModelResult& result, DRCheckpointMetadata metadata,
                                   DRMiddleCheckpoint* middle)
{
  auto& db = RTDM.getDatabase();
  saveCheckpoint(directory / checkpointName(stage), [&](auto& io) {
    checkpointHeader(io, static_cast<uint32_t>(stage), db, RTDM.getConfig(), 5);
    checkpointDRPayload(io, stage, result, db.get_summary(), metadata, middle);
  });
}

DRCheckpointMetadata RTInterface::loadDRCheckpoint(const std::filesystem::path& directory, DRCheckpointStage stage, DRModelResult& result,
                                                   DRMiddleCheckpoint* middle)
{
  auto& db = RTDM.getDatabase();
  CheckpointIO<true> io(directory / checkpointName(stage));
  checkpointHeader(io, static_cast<uint32_t>(stage), db, RTDM.getConfig(), 5);
  DRCheckpointMetadata metadata;
  checkpointDRPayload(io, stage, result, db.get_summary(), metadata, middle);
  io.finish();
  result.bumpGeometryVersion();
  if (metadata.full_route_violations_valid) {
    result.set_full_route_violation_list(std::move(result.get_route_violation_list()));
  } else {
    result.invalidateFullRouteViolations();
  }
  return metadata;
}

bool RTInterface::runRT()
{
  std::string unused;
  return runRouting(nullptr, unused);
}

std::string RTInterface::checkGlobalRouteRegion(const std::array<int32_t, 4>& bbox)
{
  return nlohmann::json::parse(checkGlobalRouteRegions({bbox}, false)).at(0).dump();
}

std::string RTInterface::checkGlobalRouteRegions(const std::vector<std::array<int32_t, 4>>& bboxes, bool export_overflow_maps)
{
  if (!_rt_initialized) {
    throw std::logic_error("init_rt must be called before routing or regional global-route checks");
  }
  if (_eco_dirty_nets_enabled) {
    destroyRT(false);
    throw std::invalid_argument("ECC_RT_DIRTY_NETS_FILE cannot be combined with regional global-route checks");
  }
  const auto& die = RTDM.getDatabase().get_die().get_real_rect();
  const auto invalid = [&](const auto& bbox) {
    return bbox[0] >= bbox[2] || bbox[1] >= bbox[3] || bbox[0] < die.get_ll_x() || bbox[1] < die.get_ll_y() || bbox[2] > die.get_ur_x()
           || bbox[3] > die.get_ur_y();
  };
  if (bboxes.empty() || std::ranges::any_of(bboxes, invalid)) {
    destroyRT(false);
    throw std::invalid_argument("Expected one or more global routing regions with positive area inside the die (DBU)");
  }
  std::string evidence;
  try {
    runRouting(&bboxes, evidence, export_overflow_maps);
  } catch (...) {
    destroyRT(false);
    throw;
  }
  return evidence;
}

bool RTInterface::runRouting(const std::vector<std::array<int32_t, 4>>* bboxes, std::string& evidence, bool export_overflow_maps)
{
  if (!_rt_initialized) {
    throw std::logic_error("init_rt must be called before routing or regional global-route checks");
  }
  const char* directory = std::getenv("ECC_RT_CHECKPOINT_DIR");
  const std::filesystem::path checkpoint_dir(directory ? directory : "");
  const char* resume_env = std::getenv("ECC_RT_RESUME_FROM");
  std::string resume = resume_env ? resume_env : "";
  if (_eco_dirty_nets_enabled && (!resume.empty() || !checkpoint_dir.empty())) {
    throw std::invalid_argument("ECC_RT_DIRTY_NETS_FILE cannot be combined with routing checkpoints or ECC_RT_RESUME_FROM");
  }
  if (!bboxes && _eco_dirty_nets_enabled && RTDM.getDatabase().get_net_list().empty()) {
    RTLOG.info(Loc::current(), "No routable dirty nets; skipping incremental routing.");
    _eco_routing_succeeded = true;
    return true;
  }
  if (ecc::replay::enabled()) {
    ecc::replay::sample("routing_start", "run routing", nlohmann::json::object(), "patch", "analysis_state");
  }
  Config& config = RTDM.getConfig();
  config.stop_after_stage = readRoutingStageStop();
  std::ranges::transform(resume, resume.begin(), [](unsigned char c) { return std::tolower(c); });
  const auto start = std::ranges::find(kRoutingStages, resume, &RoutingStage::resume_from) - kRoutingStages.begin();
  const auto stop
      = config.stop_after_stage.empty() ? kEnd : std::ranges::find(kRoutingStages, config.stop_after_stage, &RoutingStage::stop_after) - kRoutingStages.begin();
  const bool resume_refinement = start == kGlobalRoute;
  const bool stop_after_basegr = stop == kBaseGR;
  const bool fast_probe = bboxes != nullptr && !export_overflow_maps && stop_after_basegr && checkpoint_dir.empty();
  const bool stop_mid_dr = kDRIter1 <= stop && stop < kDRDone;
  const bool resume_mid_dr = kDRIter1 < start && start <= kDRDone;
  const bool save_mid_dr = readDRCheckpointEnabled();
  if (!resume.empty() && (checkpoint_dir.empty() || start == kEnd)) {
    throw std::invalid_argument(
        "ECC_RT_RESUME_FROM requires ECC_RT_CHECKPOINT_DIR and a stage of gr, gr_refine, ta, dr, dr_iter2, dr_middleclean, "
        "dr_middleclean_after, dr_prerepair, dr_finalclean, dr_residual, dr_postclean, or so");
  }
  if (((stop_after_basegr && !fast_probe) || stop_mid_dr) && checkpoint_dir.empty()) {
    throw std::invalid_argument("ECC_RT_STOP_AFTER=" + config.stop_after_stage + " requires ECC_RT_CHECKPOINT_DIR");
  }
  if (stop < start) {
    throw std::invalid_argument("ECC_RT_STOP_AFTER precedes ECC_RT_RESUME_FROM");
  }
  if (bboxes && (start > kGlobalRoute || stop < kBaseGR)) {
    throw std::invalid_argument("Regional overflow checks require a routing stage range that includes global routing");
  }
  if (!checkpoint_dir.empty()) {
    std::filesystem::create_directories(checkpoint_dir);
  }
  const bool needs_topology = start != kSpacingOpt;
  auto& db = RTDM.getDatabase();
  const auto save = [&](CheckpointStage stage) {
    if (!checkpoint_dir.empty()) {
      saveStageCheckpoint(checkpoint_dir, stage, db, config);
    }
  };
  const auto load = [&](CheckpointStage stage) { loadStageCheckpoint(checkpoint_dir, stage, db, config); };
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  if (needs_topology) {
    RTTB.init();
  }
  RTGP.init();
  RTDE.init();
  struct StageServices
  {
    bool needs_topology;
    ~StageServices()
    {
      if (needs_topology) {
        RTTB.destroy();
      }
      RTGP.destroy();
      RTDE.destroy();
    }
  };
  std::optional<StageServices> stage_services(std::in_place, needs_topology);

  // Restore checkpoint violations after DRC initialization clears the violation tree.
  if (start != kPinAccess) {
    load(CheckpointStage::kPA);
    if (kTrackAssign <= start && start <= kDRDone) {
      load(CheckpointStage::kGR);
      RTDM.rebuildGlobalResultRTree();
    }
    if (start == kDRIter1) {
      load(CheckpointStage::kTA);
    } else if (start == kSpacingOpt) {
      load(CheckpointStage::kDR);
    }
    RTDM.rebuildAccessPointRTree();
  }

  bool completed = true;
  if (start == kPinAccess) {
    PinAccessor::initInst();
    RTPA.access();
    PinAccessor::destroyInst();
    RTUTIL.releaseMemory("PinAccessor");
    initNetSteinerLengthMap();
    save(CheckpointStage::kPA);
  }
  if (needs_topology && stop > kPinAccess) {
    initRegionRoute();
  }
  if (start <= kGlobalRoute && stop >= kBaseGR) {
    GlobalRouter::initInst();
    try {
      completed = RTGR.route(checkpoint_dir, resume_refinement, stop_after_basegr, fast_probe);
      if (export_overflow_maps) {
        RTGR.exportOverflowMaps(std::filesystem::path(config.temp_directory_path) / "global_router");
      }
      if (bboxes != nullptr) {
        auto reports = nlohmann::json::array();
        for (const auto& bbox : *bboxes) {
          auto report = RTGR.regionOverflow(bbox);
          report["global_route_gate_passed"] = completed;
          reports.push_back(std::move(report));
        }
        evidence = reports.dump();
      }
    } catch (...) {
      GlobalRouter::destroyInst();
      throw;
    }
    GlobalRouter::destroyInst();
    RTUTIL.releaseMemory("GlobalRouter");
    if (completed && !stop_after_basegr) {
      save(CheckpointStage::kGR);
    }
  }
  if (!bboxes && completed && start <= kTrackAssign && stop >= kTrackAssign) {
    TARouter::initInst();
    RTTR.route();
    RTDM.getDatabase().get_summary().ta_measured = true;
    TARouter::destroyInst();
    RTUTIL.releaseMemory("TARouter");
    save(CheckpointStage::kTA);
  }
  if (!bboxes && completed && start <= kDRDone && stop >= kDRIter1) {
    DetailedRouter::initInst();
    try {
      completed = RTDR.route({checkpoint_dir, resume_mid_dr ? kRoutingStages[start - 1].dr_checkpoint : DRCheckpointStage::kNone,
                              stop_mid_dr ? kRoutingStages[stop].dr_checkpoint : DRCheckpointStage::kNone, save_mid_dr});
    } catch (...) {
      DetailedRouter::destroyInst();
      throw;
    }
    DetailedRouter::destroyInst();
    RTUTIL.releaseMemory("DetailedRouter");
    if (completed && !stop_mid_dr) {
      save(CheckpointStage::kDR);
    }
  }
  if (!bboxes && completed && stop >= kDRDone) {
    RTDM.releaseAfterDR();
  }
  if (!bboxes && completed && stop != kEnd) {
    RTLOG.info(Loc::current(), "Diagnostic stop after ", kRoutingStages[stop].diagnostic_name, " (ECC_RT_STOP_AFTER=", config.stop_after_stage, ")");
  }
  if (!bboxes && completed && stop == kEnd) {
    SpacingOptimizer::initInst();
    RTSO.optimize();
    SpacingOptimizer::destroyInst();
    RTUTIL.releaseMemory("SpacingOptimizer");
    ViolationReporter::initInst();
    RTVR.report();
    RTDM.getDatabase().get_summary().vr_measured = true;
    ViolationReporter::destroyInst();
  }

  stage_services.reset();

  RTLOG.info(Loc::current(), completed ? "Completed" : "Stopped early", monitor.getStatsInfo());
  if (!bboxes && completed) {
    _eco_routing_succeeded = true;
  }
  if (bboxes || !completed) {
    destroyRT(false);
  }
  return completed;
}

bool RTInterface::initAndRunGlobalRouteResident(std::map<std::string, std::any> config_map)
{
  if (_resident_gr_active) {
    abortResidentGlobalRoute();
  }
  _resident_config_map = config_map;
  initRT(std::move(config_map));

  RTTB.init();
  RTGP.init();
  RTDE.init();

  bool ok = false;
  try {
    PinAccessor::initInst();
    RTPA.access();
    PinAccessor::destroyInst();
    RTUTIL.releaseMemory("PinAccessor");
    initNetSteinerLengthMap();
    initRegionRoute();

    GlobalRouter::initInst();
    ok = RTGR.route({}, false, false);
  } catch (...) {
    GlobalRouter::destroyInst();
    RTTB.destroy();
    RTGP.destroy();
    RTDE.destroy();
    destroyRT(false);
    _resident_config_map.clear();
    throw;
  }

  if (!ok) {
    GlobalRouter::destroyInst();
    RTTB.destroy();
    RTGP.destroy();
    RTDE.destroy();
    destroyRT(false);
    _resident_config_map.clear();
    return false;
  }
  _resident_gr_active = true;
  return true;
}

bool RTInterface::finishDetailedRouteFromResidentGr(const std::unordered_map<std::string, GRTree>& preserved_trees,
                                                    bool netlist_or_placement_mutated)
{
  if (!_resident_gr_active) {
    return false;
  }
  auto saved_cfg = _resident_config_map;
  _resident_gr_active = false;
  _resident_config_map.clear();

  Monitor monitor;
  RTLOG.info(Loc::current(), "Continuing directly from resident GlobalRoute to TA -> DR -> SO (mutated=",
             netlist_or_placement_mutated ? "true" : "false", ", preserved_trees=", preserved_trees.size(), ")...");

  auto destroy_stage_services = [&] {
    RTTB.destroy();
    RTGP.destroy();
    RTDE.destroy();
  };

  bool completed = true;
  try {
    if (!netlist_or_placement_mutated) {
      if (GlobalRouter::hasInst()) {
        RTGR.uploadGRResultPublic();
        GlobalRouter::destroyInst();
        RTUTIL.releaseMemory("GlobalRouter");
      }
    } else {
      if (GlobalRouter::hasInst()) {
        GlobalRouter::destroyInst();
        RTUTIL.releaseMemory("GlobalRouter");
      }
      destroy_stage_services();
      destroyRT(false);

      initRT(saved_cfg);
      RTTB.init();
      RTGP.init();
      RTDE.init();

      PinAccessor::initInst();
      RTPA.access();
      PinAccessor::destroyInst();
      RTUTIL.releaseMemory("PinAccessor");
      initNetSteinerLengthMap();
      initRegionRoute();

      GlobalRouter::initInst();
      completed = RTGR.routeWithPreservedGuides(preserved_trees);
      GlobalRouter::destroyInst();
      RTUTIL.releaseMemory("GlobalRouter");
    }

    if (completed) {
      TARouter::initInst();
      RTTR.route();
      TARouter::destroyInst();
      RTUTIL.releaseMemory("TARouter");
    }
    if (completed) {
      DetailedRouter::initInst();
      completed = RTDR.route();
      DetailedRouter::destroyInst();
      RTUTIL.releaseMemory("DetailedRouter");
    }
    if (completed) {
      RTDM.releaseAfterDR();
      SpacingOptimizer::initInst();
      RTSO.optimize();
      SpacingOptimizer::destroyInst();
      RTUTIL.releaseMemory("SpacingOptimizer");
      ViolationReporter::initInst();
      RTVR.report();
      RTDM.getDatabase().get_summary().vr_measured = true;
      ViolationReporter::destroyInst();
    }
  } catch (...) {
    GlobalRouter::destroyInst();
    destroy_stage_services();
    destroyRT(false);
    throw;
  }

  destroy_stage_services();
  RTLOG.info(Loc::current(), completed ? "Completed resident GR -> DR handoff" : "Stopped early", monitor.getStatsInfo());
  destroyRT(completed);
  return completed;
}

void RTInterface::clearLastDetailedRouteSummary()
{
  auto* summary = featureInst->get_summary();
  if (summary == nullptr) {
    return;
  }
  ecc_feature::RTSummary& top_rt_summary = summary->get_summary_irt();
  top_rt_summary.vr_measured = false;
  top_rt_summary.vr_summary = {};
}

DetailedRouteSummary RTInterface::getLastDetailedRouteSummary() const
{
  DetailedRouteSummary out;
  auto* summary = featureInst->get_summary();
  if (summary == nullptr) {
    return out;
  }
  const ecc_feature::RTSummary& top_rt_summary = summary->get_summary_irt();
  if (!top_rt_summary.vr_measured) {
    return out;
  }
  const auto& vr = top_rt_summary.vr_summary;
  out.measured = true;
  out.within_net_violations = vr.within_net_total_violation_num > 0 ? static_cast<uint64_t>(vr.within_net_total_violation_num) : 0;
  out.among_net_violations = vr.among_net_total_violation_num > 0 ? static_cast<uint64_t>(vr.among_net_total_violation_num) : 0;
  out.total_violations = out.within_net_violations + out.among_net_violations;
  out.total_vias = vr.total_via_num > 0 ? static_cast<uint64_t>(vr.total_via_num) : 0;
  out.total_patches = vr.total_patch_num > 0 ? static_cast<uint64_t>(vr.total_patch_num) : 0;
  out.total_wirelength_um = vr.total_wire_length;
  return out;
}

void RTInterface::abortResidentGlobalRoute()
{
  if (!_resident_gr_active) {
    return;
  }
  _resident_gr_active = false;
  _resident_config_map.clear();
  if (GlobalRouter::hasInst()) {
    GlobalRouter::destroyInst();
    RTUTIL.releaseMemory("GlobalRouter");
  }
  RTTB.destroy();
  RTGP.destroy();
  RTDE.destroy();
  destroyRT(false);
}

void RTInterface::outputDef(const std::string& def_name)
{
  const std::string def_path = RTDM.getConfig().temp_directory_path + def_name;
  RTLOG.info(Loc::current(), "Save def to : ", def_path);

  output();
  if (!dmInst->saveDef(def_path)) {
    RTLOG.error(Loc::current(), "Failed to save DEF: ", def_path);
  }
}

void RTInterface::initRegionRoute()
{
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();
  region_route = RegionRoute();

  const std::optional<PlanarRect> region_rect;
  if (!region_rect.has_value()) {
    return;
  }

  PlanarRect real_rect = region_rect.value();
  Die& die = RTDM.getDatabase().get_die();
  if (real_rect.isIncorrect() || !RTUTIL.isInside(die.get_real_rect(), real_rect)) {
    RTLOG.error(Loc::current(), "The regional routing rectangle is invalid or outside the die!");
  }

  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();
  for (Net& net : net_list) {
    if (net.get_pin_list().size() < 2) {
      continue;
    }
    for (Pin& pin : net.get_pin_list()) {
      if (RTUTIL.isInside(real_rect, pin.get_access_point().get_real_coord())) {
        region_route.get_net_idx_set().insert(net.get_net_idx());
        break;
      }
    }
  }
  if (region_route.get_net_idx_set().empty()) {
    RTLOG.error(Loc::current(), "The regional routing rectangle has no net with at least two pins!");
  }
  region_route.set_enable(true);
  RTLOG.info(Loc::current(), "Enabled regional routing in rect ", real_rect.get_ll_x(), ",", real_rect.get_ll_y(), "-", real_rect.get_ur_x(), ",",
             real_rect.get_ur_y(), " for ", region_route.get_net_idx_set().size(), " complete nets across the die");
}

void RTInterface::initNetSteinerLengthMap()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();
  std::map<int32_t, double>& net_steiner_length_map = RTDM.getDatabase().get_net_steiner_length_map();
  net_steiner_length_map.clear();

  std::vector<double> steiner_length_list(net_list.size(), 0.0);
#pragma omp parallel for schedule(dynamic, 256)
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(net_list.size()); net_idx++) {
    Net& net = net_list[net_idx];
    if (net.get_pin_list().size() < 2) {
      continue;
    }
    std::vector<PlanarCoord> coord_list;
    coord_list.reserve(net.get_pin_list().size());
    for (Pin& pin : net.get_pin_list()) {
      coord_list.push_back(pin.get_access_point().get_real_coord());
    }
    std::ranges::sort(coord_list, CmpPlanarCoordByXASC());
    coord_list.erase(std::unique(coord_list.begin(), coord_list.end()), coord_list.end());
    if (coord_list.size() < 2) {
      continue;
    }
    TBTask tb_task;
    tb_task.set_topo_mode(TBTopoMode::kGeometry);
    tb_task.set_planar_coord_list(coord_list);
    double steiner_length = 0;
    for (Segment<PlanarCoord>& segment : RTTB.getPlanarTopoList(tb_task)) {
      steiner_length += RTUTIL.getManhattanDistance(segment);
    }
    steiner_length_list[net_idx] = steiner_length / micron_dbu;
  }
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(net_list.size()); net_idx++) {
    if (steiner_length_list[net_idx] > 0) {
      net_steiner_length_map.emplace_hint(net_steiner_length_map.end(), net_idx, steiner_length_list[net_idx]);
    }
  }
  RTLOG.info(Loc::current(), "Net steiner length num: ", net_steiner_length_map.size());
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RTInterface::destroyRT()
{
  destroyRT(true);
}

void RTInterface::destroyRT(bool write_result)
{
  _rt_initialized = false;
  if (!DataManager::hasInst()) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  GDSPlotter::destroyInst();
  DRCEngine::destroyInst();
  TOPOBuilder::destroyInst();
  if (write_result && (!_eco_dirty_nets_enabled || (_eco_routing_succeeded && !_eco_dirty_nets.empty()))) {
    RTDM.output();
  }
  _eco_dirty_nets_enabled = false;
  _eco_routing_succeeded = false;
  _eco_dirty_nets.clear();
  DataManager::destroyInst();
  RTUTIL.releaseMemory("DataManager");

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());

  RTLOG.printLogFilePath();
  // clang-format off
  RTLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  RTLOG.info(Loc::current(), "_____ ________ ________     _______________________   ________________________  __  ");
  RTLOG.info(Loc::current(), "___(_)___  __ \\___  __/     ___  ____/____  _/___  | / /____  _/__  ___/___  / / / ");
  RTLOG.info(Loc::current(), "__  / __  /_/ /__  /        __  /_     __  /  __   |/ /  __  /  _____ \\ __  /_/ /  ");
  RTLOG.info(Loc::current(), "_  /  _  _, _/ _  /         _  __/    __/ /   _  /|  /  __/ /   ____/ / _  __  /    ");
  RTLOG.info(Loc::current(), "/_/   /_/ |_|  /_/          /_/       /___/   /_/ |_/   /___/   /____/  /_/ /_/     ");
  RTLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Logger::destroyInst();
}

#endif

#endif

#if 1  // RT调用外部的API

#if 1  // TopData

#if 1  // input

void RTInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
  wrapDatabase();
}

void RTInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  /////////////////////////////////////////////
  RTDM.getConfig().temp_directory_path = RTUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./rt_temp_directory");
  const int32_t default_threads = std::min<int32_t>(16, std::max<int32_t>(1, static_cast<int32_t>(std::thread::hardware_concurrency())));
  RTDM.getConfig().thread_number = RTUTIL.getConfigValue<int32_t>(config_map, "-thread_number", default_threads);
  omp_set_num_threads(std::max(RTDM.getConfig().thread_number, 1));
  RTDM.getConfig().bottom_routing_layer = RTUTIL.getConfigValue<std::string>(config_map, "-bottom_routing_layer", "");
  RTDM.getConfig().top_routing_layer = RTUTIL.getConfigValue<std::string>(config_map, "-top_routing_layer", "");
  RTDM.getConfig().output_inter_result = RTUTIL.getConfigValue<int32_t>(config_map, "-output_inter_result", 0);
  /////////////////////////////////////////////
}

void RTInterface::wrapDatabase()
{
  wrapDBInfo();
  wrapMicronDBU();
  wrapManufactureGrid();
  wrapDie();
  wrapRow();
  wrapLayerList();
  wrapLayerInfo();
  wrapLayerViaMasterList();
  wrapMacroList();
  wrapMacroObsList();
  wrapNetList();
  wrapObstacleList();
}

void RTInterface::wrapDBInfo()
{
  RTDM.getDatabase().set_design_name(dmInst->get_idb_def_service()->get_design()->get_design_name());
  RTDM.getDatabase().set_lef_file_path_list(dmInst->get_idb_lef_service()->get_lef_files());
  RTDM.getDatabase().set_def_file_path(dmInst->get_idb_def_service()->get_def_file());
}

void RTInterface::wrapMicronDBU()
{
  RTDM.getDatabase().set_micron_dbu(dmInst->get_idb_def_service()->get_design()->get_units()->get_micron_dbu());
}

void RTInterface::wrapManufactureGrid()
{
  RTDM.getDatabase().set_manufacture_grid(dmInst->get_idb_lef_service()->get_layout()->get_munufacture_grid());
}

void RTInterface::wrapDie()
{
  idb::IdbDie* idb_die = dmInst->get_idb_lef_service()->get_layout()->get_die();

  EXTPlanarRect& die = RTDM.getDatabase().get_die();
  die.set_real_ll(idb_die->get_llx(), idb_die->get_lly());
  die.set_real_ur(idb_die->get_urx(), idb_die->get_ury());
}

void RTInterface::wrapRow()
{
  int32_t start_x = INT32_MAX;
  int32_t start_y = INT32_MAX;
  for (idb::IdbRow* idb_row : dmInst->get_idb_def_service()->get_layout()->get_rows()->get_row_list()) {
    start_x = std::min(start_x, idb_row->get_original_coordinate()->get_x());
    start_y = std::min(start_y, idb_row->get_original_coordinate()->get_y());
  }
  Row& row = RTDM.getDatabase().get_row();
  row.set_start_x(start_x);
  row.set_start_y(start_y);
  row.set_height(dmInst->get_idb_def_service()->get_layout()->get_rows()->get_row_height());
}

void RTInterface::wrapLayerList()
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();

  std::vector<idb::IdbLayer*>& idb_layers = dmInst->get_idb_lef_service()->get_layout()->get_layers()->get_layers();
  for (idb::IdbLayer* idb_layer : idb_layers) {
    if (idb_layer->is_routing()) {
      idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layer);
      RoutingLayer routing_layer;
      routing_layer.set_layer_idx(idb_routing_layer->get_id());
      routing_layer.set_layer_order(idb_routing_layer->get_order());
      routing_layer.set_layer_name(idb_routing_layer->get_name());
      routing_layer.set_prefer_direction(getRTDirectionByDB(idb_routing_layer->get_direction()));
      wrapTrackAxis(routing_layer, idb_routing_layer);
      wrapRoutingDesignRule(routing_layer, idb_routing_layer);
      routing_layer_list.push_back(std::move(routing_layer));
    } else if (idb_layer->is_cut()) {
      idb::IdbLayerCut* idb_cut_layer = dynamic_cast<idb::IdbLayerCut*>(idb_layer);
      CutLayer cut_layer;
      cut_layer.set_layer_idx(idb_cut_layer->get_id());
      cut_layer.set_layer_order(idb_cut_layer->get_order());
      cut_layer.set_layer_name(idb_cut_layer->get_name());
      wrapCutDesignRule(cut_layer, idb_cut_layer);
      cut_layer_list.push_back(std::move(cut_layer));
    }
  }
}

void RTInterface::wrapTrackAxis(RoutingLayer& routing_layer, idb::IdbLayerRouting* idb_layer)
{
  importTrackAxis(routing_layer, *idb_layer, dmInst->get_idb_def_service()->get_layout()->get_track_grid_list());
}

void RTInterface::importTrackAxis(RoutingLayer& layer, idb::IdbLayerRouting& source, idb::IdbTrackGridList* records)
{
  std::set<idb::IdbTrackGrid*> grids;
  if (records) {
    for (auto* grid : records->get_track_grid_list()) {
      if (!grid)
        continue;
      const auto layers = grid->get_layer_list();
      if (std::ranges::find(layers, &source) != layers.end())
        grids.insert(grid);
    }
  }
  for (auto* grid : source.get_track_grid_list()) {
    if (grid)
      grids.insert(grid);
  }

  ScaleAxis axis;
  for (bool x : {true, false}) {
    const auto direction = x ? idb::IdbTrackDirection::kDirectionX : idb::IdbTrackDirection::kDirectionY;
    const int32_t pitch = x ? source.get_pitch_x() : source.get_pitch_y();
    std::vector<ScaleGrid> runs;
    for (auto* grid : grids) {
      auto* track = grid->get_track();
      const int64_t count = grid->get_track_num();
      if (!track || track->get_direction() != direction || count == 0 || (count > 1 && track->get_pitch() == 0))
        continue;
      // A singleton has no measured interval. Supply a positive nominal step.
      const int64_t step = track->get_pitch() ? track->get_pitch() : std::max(1, pitch);
      const int64_t start = static_cast<int32_t>(track->get_start());
      if (step > INT32_MAX || count - 1 > INT32_MAX || start + (count - 1) * step > INT32_MAX)
        throw std::overflow_error("Track grid exceeds coordinate range");
      auto& run = runs.emplace_back();
      run.set_start_line(start);
      run.set_step_length(step);
      run.set_step_num(count - 1);
      run.set_end_line(start + (count - 1) * step);
    }
    const bool finite = !runs.empty();
    if (!finite) {
      auto& pattern = runs.emplace_back();
      pattern.set_start_line(x ? source.get_offset_x() : source.get_offset_y());
      pattern.set_step_length(pitch);
    }
    axis.setTrackSource(x, std::move(runs), finite);
  }
  layer.set_track_axis(axis);
}

void RTInterface::wrapRoutingDesignRule(RoutingLayer& routing_layer, idb::IdbLayerRouting* idb_layer)
{
  // min width
  {
    routing_layer.set_min_width(idb_layer->get_min_width());
  }
  // min area
  {
    routing_layer.set_min_area(idb_layer->get_area());
  }
  // notch
  {
    IdbLayerSpacingNotchLength& idb_notch = idb_layer->get_spacing_notchlength();
    idb::routinglayer::Lef58SpacingNotchlength* idb_lef58_notch = idb_layer->get_lef58_spacing_notchlength().get();
    if (idb_notch.exist()) {
      routing_layer.set_notch_spacing(idb_notch.get_min_spacing());
    } else if (idb_lef58_notch != nullptr) {
      routing_layer.set_notch_spacing(idb_lef58_notch->get_min_spacing());
    } else {
      RTLOG.warn(Loc::current(), "The idb layer ", idb_layer->get_name(), " notch spacing is empty!");
      routing_layer.set_notch_spacing(0);
    }
  }
  // prl
  {
    std::shared_ptr<idb::IdbParallelSpacingTable> idb_spacing_table;
    if (idb_layer->get_spacing_table().get()->get_parallel() != nullptr && idb_layer->get_spacing_table().get()->is_parallel()) {
      idb_spacing_table = idb_layer->get_spacing_table()->get_parallel();
    } else if (idb_layer->get_spacing_list() != nullptr && !idb_layer->get_spacing_table().get()->is_parallel()) {
      idb_spacing_table = idb_layer->get_spacing_table_from_spacing_list()->get_parallel();
    } else {
      RTLOG.warn(Loc::current(), "The idb layer ", idb_layer->get_name(), " spacing table is empty!");
      idb_spacing_table = std::make_shared<idb::IdbParallelSpacingTable>(1, 1);
      idb_spacing_table.get()->set_parallel_length(0, 0);
      idb_spacing_table.get()->set_width(0, 0);
      idb_spacing_table.get()->set_spacing(0, 0, 0);
    }

    SpacingTable& prl_spacing_table = routing_layer.get_prl_spacing_table();
    std::vector<int32_t>& width_list = prl_spacing_table.get_width_list();
    std::vector<int32_t>& parallel_length_list = prl_spacing_table.get_parallel_length_list();
    GridMap<int32_t>& width_parallel_length_map = prl_spacing_table.get_width_parallel_length_map();

    width_list = idb_spacing_table->get_width_list();
    parallel_length_list = idb_spacing_table->get_parallel_length_list();
    width_parallel_length_map.init(width_list.size(), parallel_length_list.size());
    for (int32_t x = 0; x < width_parallel_length_map.get_x_size(); x++) {
      for (int32_t y = 0; y < width_parallel_length_map.get_y_size(); y++) {
        width_parallel_length_map[x][y] = idb_spacing_table->get_spacing_table()[x][y];
      }
    }
  }
  // eol
  {
    if (!idb_layer->get_lef58_spacing_eol_list().empty()) {
      routinglayer::Lef58SpacingEol* idb_spacing_eol = idb_layer->get_lef58_spacing_eol_list().front().get();

      int32_t eol_spacing = idb_spacing_eol->get_eol_space();
      int32_t eol_ete = 0;
      if (idb_spacing_eol->get_end_to_end().has_value()) {
        eol_ete = idb_spacing_eol->get_end_to_end().value().get_end_to_end_space();
      }
      int32_t eol_within = idb_spacing_eol->get_eol_within().value();
      routing_layer.set_eol_spacing(eol_spacing);
      routing_layer.set_eol_ete(eol_ete);
      routing_layer.set_eol_within(eol_within);
    } else {
      RTLOG.warn(Loc::current(), "The idb layer ", idb_layer->get_name(), " eol_spacing is empty!");
      routing_layer.set_eol_spacing(0);
      routing_layer.set_eol_ete(0);
      routing_layer.set_eol_within(0);
    }
  }
}

void RTInterface::wrapCutDesignRule(CutLayer& cut_layer, idb::IdbLayerCut* idb_layer)
{
  // curr layer
  {
    // prl
    std::optional<int32_t> spacing;
    for (const auto* rule : idb_layer->get_spacings()) {
      if (!rule->get_adjacent_cuts().has_value() && !rule->get_has_same_net()) {
        spacing = rule->get_spacing();
      }
    }
    if (spacing.has_value()) {
      cut_layer.set_curr_spacing(*spacing);
      cut_layer.set_curr_prl(0);
      cut_layer.set_curr_prl_spacing(*spacing);
    } else if (!idb_layer->get_lef58_spacing_table().empty()) {
      idb::cutlayer::Lef58SpacingTable* spacing_table = nullptr;
      for (std::shared_ptr<idb::cutlayer::Lef58SpacingTable>& spacing_table_ptr : idb_layer->get_lef58_spacing_table()) {
        if (spacing_table_ptr.get()->get_second_layer().has_value()) {
          continue;
        }
        spacing_table = spacing_table_ptr.get();
      }
      if (spacing_table != nullptr) {
        idb::cutlayer::Lef58SpacingTable::CutSpacing cut_spacing = spacing_table->get_cutclass().get_cut_spacing(0, 0);

        int32_t curr_spacing = cut_spacing.get_cut_spacing1().value();
        int32_t curr_prl = -1 * spacing_table->get_prl().value().get_prl();
        int32_t curr_prl_spacing = cut_spacing.get_cut_spacing2().value();
        cut_layer.set_curr_spacing(curr_spacing);
        cut_layer.set_curr_prl(curr_prl);
        cut_layer.set_curr_prl_spacing(curr_prl_spacing);
      } else {
        RTLOG.warn(Loc::current(), "The idb layer ", idb_layer->get_name(), " curr layer spacing is empty!");
        cut_layer.set_curr_spacing(0);
        cut_layer.set_curr_prl(0);
        cut_layer.set_curr_prl_spacing(0);
      }
    } else {
      RTLOG.warn(Loc::current(), "The idb layer ", idb_layer->get_name(), " curr layer spacing is empty!");
      cut_layer.set_curr_spacing(0);
      cut_layer.set_curr_prl(0);
      cut_layer.set_curr_prl_spacing(0);
    }
    // eol
    if (idb_layer->get_lef58_eol_spacing() != nullptr) {
      idb::cutlayer::Lef58EolSpacing* idb_eol_spacing = idb_layer->get_lef58_eol_spacing().get();

      int32_t curr_eol_spacing = idb_eol_spacing->get_cut_spacing1();
      int32_t curr_eol_prl = -1 * idb_eol_spacing->get_prl();
      int32_t curr_eol_prl_spacing = idb_eol_spacing->get_cut_spacing2();
      cut_layer.set_curr_eol_spacing(curr_eol_spacing);
      cut_layer.set_curr_eol_prl(curr_eol_prl);
      cut_layer.set_curr_eol_prl_spacing(curr_eol_prl_spacing);
    } else {
      RTLOG.warn(Loc::current(), "The idb layer ", idb_layer->get_name(), " eol_spacing is empty!");
      cut_layer.set_curr_eol_spacing(0);
      cut_layer.set_curr_eol_prl(0);
      cut_layer.set_curr_eol_prl_spacing(0);
    }
  }
  cut_layer.set_has_enclosure_edge(!idb_layer->get_lef58_enclosure_edge_list().empty());
  cut_layer.set_has_enclosure_parallel(idb_layer->get_lef58_eol_enclosure() != nullptr);
  // below layer
  {
    // prl
    if (!idb_layer->get_lef58_spacing_table().empty()) {
      idb::cutlayer::Lef58SpacingTable* spacing_table = nullptr;
      for (std::shared_ptr<idb::cutlayer::Lef58SpacingTable>& spacing_table_ptr : idb_layer->get_lef58_spacing_table()) {
        if (!spacing_table_ptr.get()->get_second_layer().has_value()) {
          continue;
        }
        spacing_table = spacing_table_ptr.get();
      }
      if (spacing_table != nullptr) {
        idb::cutlayer::Lef58SpacingTable::CutSpacing cut_spacing = spacing_table->get_cutclass().get_cut_spacing(0, 0);

        int32_t below_spacing = cut_spacing.get_cut_spacing1().value();
        int32_t below_prl = -1 * spacing_table->get_prl().value().get_prl();
        int32_t below_prl_spacing = cut_spacing.get_cut_spacing2().value();
        cut_layer.set_below_spacing(below_spacing);
        cut_layer.set_below_prl(below_prl);
        cut_layer.set_below_prl_spacing(below_prl_spacing);
      } else {
        cut_layer.set_below_spacing(0);
        cut_layer.set_below_prl(0);
        cut_layer.set_below_prl_spacing(0);
        RTLOG.warn(Loc::current(), "The idb layer ", idb_layer->get_name(), " below layer spacing is empty!");
      }
    } else {
      cut_layer.set_below_spacing(0);
      cut_layer.set_below_prl(0);
      cut_layer.set_below_prl_spacing(0);
      RTLOG.warn(Loc::current(), "The idb layer ", idb_layer->get_name(), " below layer spacing is empty!");
    }
  }
}

void RTInterface::wrapLayerInfo()
{
  std::map<int32_t, int32_t>& routing_idb_layer_id_to_idx_map = RTDM.getDatabase().get_routing_idb_layer_id_to_idx_map();
  std::map<int32_t, int32_t>& cut_idb_layer_id_to_idx_map = RTDM.getDatabase().get_cut_idb_layer_id_to_idx_map();
  std::map<std::string, int32_t>& routing_layer_name_to_idx_map = RTDM.getDatabase().get_routing_layer_name_to_idx_map();
  std::map<std::string, int32_t>& cut_layer_name_to_idx_map = RTDM.getDatabase().get_cut_layer_name_to_idx_map();

  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  for (size_t i = 0; i < routing_layer_list.size(); i++) {
    routing_idb_layer_id_to_idx_map[routing_layer_list[i].get_layer_idx()] = static_cast<int32_t>(i);
    routing_layer_name_to_idx_map[routing_layer_list[i].get_layer_name()] = static_cast<int32_t>(i);
  }
  std::vector<CutLayer>& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();
  for (size_t i = 0; i < cut_layer_list.size(); i++) {
    cut_idb_layer_id_to_idx_map[cut_layer_list[i].get_layer_idx()] = static_cast<int32_t>(i);
    cut_layer_name_to_idx_map[cut_layer_list[i].get_layer_name()] = static_cast<int32_t>(i);
  }

  auto* stack = dmInst->get_idb_lef_service()->get_layout()->get_max_via_stack();
  auto& range = RTDM.getDatabase().get_max_via_stack_routing_range();
  range.reset();
  if (stack != nullptr && !routing_layer_list.empty()) {
    if (stack->is_range()) {
      auto bot_it = routing_layer_name_to_idx_map.find(stack->get_layer_bottom());
      auto top_it = routing_layer_name_to_idx_map.find(stack->get_layer_top());
      if (bot_it != routing_layer_name_to_idx_map.end() && top_it != routing_layer_name_to_idx_map.end()) {
        auto [lo, hi] = std::minmax(bot_it->second, top_it->second);
        range.emplace(lo, hi);
      } else {
        range.emplace(0, static_cast<int32_t>(routing_layer_list.size()) - 1);
      }
    } else {
      range.emplace(0, static_cast<int32_t>(routing_layer_list.size()) - 1);
    }
  }
}

void RTInterface::wrapLayerViaMasterList()
{
  idb::IdbVias* idb_via_list_lib = dmInst->get_idb_lef_service()->get_layout()->get_via_list();
  if (idb_via_list_lib == nullptr) {
    RTLOG.error(Loc::current(), "Via list in tech lef is empty!");
  }

  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  std::vector<idb::IdbLayer*> idb_routing_layers = dmInst->get_idb_lef_service()->get_layout()->get_layers()->get_routing_layers();
  layer_via_master_list.resize(idb_routing_layers.size());

  std::vector<idb::IdbVia*>& idb_via_list = idb_via_list_lib->get_via_list();
  for (idb::IdbVia* idb_via : idb_via_list) {
    if (idb_via == nullptr) {
      RTLOG.error(Loc::current(), "The via is empty!");
    }
    if (!idb_via->get_instance()->is_default()) {
      continue;
    }
    ViaMaster via_master;
    via_master.set_via_name(idb_via->get_name());
    idb::IdbViaMaster* idb_via_master = idb_via->get_instance();
    // top enclosure
    idb::IdbLayerShape* idb_shape_top = idb_via_master->get_top_layer_shape();
    idb::IdbLayerRouting* idb_layer_top = dynamic_cast<idb::IdbLayerRouting*>(idb_shape_top->get_layer());
    idb::IdbRect idb_box_top = idb_shape_top->get_bounding_box();
    LayerRect above_enclosure(idb_box_top.get_low_x(), idb_box_top.get_low_y(), idb_box_top.get_high_x(), idb_box_top.get_high_y(), idb_layer_top->get_id());
    via_master.set_above_enclosure(above_enclosure);
    via_master.set_above_direction(getRTDirectionByDB(idb_layer_top->get_direction()));
    // bottom enclosure
    idb::IdbLayerShape* idb_shape_bottom = idb_via_master->get_bottom_layer_shape();
    idb::IdbLayerRouting* idb_layer_bottom = dynamic_cast<idb::IdbLayerRouting*>(idb_shape_bottom->get_layer());
    idb::IdbRect idb_box_bottom = idb_shape_bottom->get_bounding_box();
    LayerRect below_enclosure(idb_box_bottom.get_low_x(), idb_box_bottom.get_low_y(), idb_box_bottom.get_high_x(), idb_box_bottom.get_high_y(),
                              idb_layer_bottom->get_id());
    via_master.set_below_enclosure(below_enclosure);
    via_master.set_below_direction(getRTDirectionByDB(idb_layer_bottom->get_direction()));
    // cut shape
    idb::IdbLayerShape idb_shape_cut = idb_via->get_cut_layer_shape();
    std::vector<PlanarRect>& cut_shape_list = via_master.get_cut_shape_list();
    for (idb::IdbRect* idb_rect : idb_shape_cut.get_rect_list()) {
      PlanarRect cut_shape;
      cut_shape.set_ll(idb_rect->get_low_x(), idb_rect->get_low_y());
      cut_shape.set_ur(idb_rect->get_high_x(), idb_rect->get_high_y());
      cut_shape_list.push_back(cut_shape);
    }
    via_master.set_cut_layer_idx(idb_shape_cut.get_layer()->get_id());
    layer_via_master_list.front().push_back(std::move(via_master));
  }
}

namespace {
// Move only electrically reachable metal into a pin's access shapes. The fixed
// index includes pin shapes, so other nets still see each rectangle exactly once.
void extendPinAccess(Net& net, std::vector<Obstacle>& metal, size_t first, const std::vector<std::pair<size_t, size_t>>& via_landings)
{
  using MetalIndex = bgi::rtree<std::pair<BGRectInt, size_t>, bgi::quadratic<16>>;
  std::map<int32_t, MetalIndex> layers;
  for (size_t i = first; i < metal.size(); ++i) {
    layers[metal[i].get_layer_idx()].insert({RTUTIL.convertToBGRectInt(metal[i].get_real_rect()), i});
  }
  std::unordered_map<size_t, std::pair<size_t, size_t>> vias;
  for (const auto& range : via_landings) {
    for (size_t i = range.first; i < range.second; ++i) {
      vias.emplace(i, range);
    }
  }
  std::vector<bool> reached(metal.size() - first);
  for (auto& pin : net.get_pin_list()) {
    auto& shapes = pin.get_routing_shape_list();
    const auto attach = [&](size_t index) {
      if (!reached[index - first]) {
        reached[index - first] = true;
        shapes.push_back(metal[index]);
      }
    };
    // Newly reached shapes can lead to another leg or a via, in either DEF order.
    for (size_t i = 0; i < shapes.size(); ++i) {
      const auto layer = layers.find(shapes[i].get_layer_idx());
      if (layer == layers.end()) {
        continue;
      }
      const auto box = RTUTIL.convertToBGRectInt(shapes[i].get_real_rect());
      for (auto it = layer->second.qbegin(bgi::intersects(box)); it != layer->second.qend(); ++it) {
        const auto index = it->second;
        if (reached[index - first]) {
          continue;
        }
        attach(index);
        if (auto via = vias.find(index); via != vias.end()) {
          for (size_t j = via->second.first; j < via->second.second; ++j) {
            attach(j);
          }
        }
      }
    }
  }
  size_t next = first;
  for (size_t i = first; i < metal.size(); ++i) {
    if (!reached[i - first]) {
      metal[next++] = metal[i];
    }
  }
  metal.resize(next);
}
}  // namespace

void RTInterface::wrapObstacleList()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<Obstacle>& routing_obstacle_list = RTDM.getDatabase().get_routing_obstacle_list();
  std::vector<Obstacle>& cut_obstacle_list = RTDM.getDatabase().get_cut_obstacle_list();
  auto* idb_design = dmInst->get_idb_def_service()->get_design();
  std::vector<idb::IdbInstance*>& idb_instance_list = idb_design->get_instance_list()->get_instance_list();
  std::vector<idb::IdbSpecialNet*>& idb_special_net_list = idb_design->get_special_net_list()->get_net_list();
  std::vector<idb::IdbPin*>& idb_io_pin_list = idb_design->get_io_pin_list()->get_pin_list();
  std::unordered_map<idb::IdbNet*, bool> is_skipping_map;
  is_skipping_map.reserve(idb_design->get_net_list()->get_num() + 1);
  auto should_skip = [&](idb::IdbNet* idb_net) {
    auto [iter, inserted] = is_skipping_map.try_emplace(idb_net);
    if (inserted) {
      iter->second = isSkipping(idb_net, false);
    }
    return iter->second;
  };
  std::vector<idb::IdbLayer*> idb_routing_layer_list = dmInst->get_idb_lef_service()->get_layout()->get_layers()->get_routing_layers();
  std::vector<int32_t> active_routing_layer_id_list;
  if (!idb_routing_layer_list.empty()) {
    int32_t bottom_layer_idx = 0;
    int32_t top_layer_idx = static_cast<int32_t>(idb_routing_layer_list.size()) - 1;
    std::string& bottom_routing_layer = RTDM.getConfig().bottom_routing_layer;
    std::string& top_routing_layer = RTDM.getConfig().top_routing_layer;
    for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(idb_routing_layer_list.size()); layer_idx++) {
      if (!bottom_routing_layer.empty() && idb_routing_layer_list[layer_idx]->get_name() == bottom_routing_layer) {
        bottom_layer_idx = layer_idx;
      }
      if (!top_routing_layer.empty() && idb_routing_layer_list[layer_idx]->get_name() == top_routing_layer) {
        top_layer_idx = layer_idx;
      }
    }
    for (int32_t layer_idx = bottom_layer_idx; layer_idx <= top_layer_idx; layer_idx++) {
      active_routing_layer_id_list.push_back(idb_routing_layer_list[layer_idx]->get_id());
    }
  }

  size_t total_routing_obstacle_num = 0;
  size_t total_cut_obstacle_num = 0;
  {
    // instance
    for (idb::IdbInstance* idb_instance : idb_instance_list) {
      // instance obs
      for (idb::IdbLayerShape* obs_box : idb_instance->get_obs_box_list()) {
        if (obs_box->get_layer() == nullptr) {
          // RTLOG.warn(Loc::current(), "The obs box layer is empty for instance ", idb_instance->get_name());
          continue;
        }
        if (obs_box->get_layer()->is_routing()) {
          total_routing_obstacle_num += obs_box->get_rect_list().size();
        } else if (obs_box->get_layer()->is_cut()) {
          total_cut_obstacle_num += obs_box->get_rect_list().size();
        }
      }
      // instance pin without net
      for (idb::IdbPin* idb_pin : idb_instance->get_pin_list()->get_pin_list()) {
        if (!should_skip(idb_pin->get_net())) {
          continue;
        }
        for (idb::IdbLayerShape* port_box : idb_pin->get_port_box_list()) {
          if (port_box->get_layer()->is_routing()) {
            total_routing_obstacle_num += port_box->get_rect_list().size();
          } else if (port_box->get_layer()->is_cut()) {
            total_cut_obstacle_num += port_box->get_rect_list().size();
          }
        }
        for (idb::IdbVia* idb_via : idb_pin->get_via_list()) {
          total_routing_obstacle_num += 2;
          total_cut_obstacle_num += idb_via->get_cut_layer_shape().get_rect_list().size();
        }
      }
    }
    // special net
    for (idb::IdbSpecialNet* idb_net : idb_special_net_list) {
      for (idb::IdbSpecialWire* idb_wire : idb_net->get_wire_list()->get_wire_list()) {
        for (idb::IdbSpecialWireSegment* idb_segment : idb_wire->segments()) {
          total_routing_obstacle_num += idb_segment->get_metal_rects().size();
          for (auto* via : idb_segment->get_via_list()) {
            idb::IdbViaMaster* via_master = via->get_instance();
            total_routing_obstacle_num += via_master->get_top_layer_shape()->get_rect_list().size();
            total_routing_obstacle_num += via_master->get_bottom_layer_shape()->get_rect_list().size();
            total_cut_obstacle_num += via_master->get_cut_layer_shape()->get_rect_list().size();
          }
        }
      }
    }
    // io pin without net
    for (idb::IdbPin* idb_io_pin : idb_io_pin_list) {
      if (!should_skip(idb_io_pin->get_net())) {
        continue;
      }
      for (idb::IdbLayerShape* port_box : idb_io_pin->get_port_box_list()) {
        if (port_box->get_layer()->is_routing()) {
          total_routing_obstacle_num += port_box->get_rect_list().size();
        } else if (port_box->get_layer()->is_cut()) {
          total_cut_obstacle_num += port_box->get_rect_list().size();
        }
      }
    }
    // def routing blockage
    for (idb::IdbBlockage* idb_blockage : idb_design->get_blockage_list()->get_blockage_list()) {
      if (idb_blockage == nullptr || !idb_blockage->is_routing_blockage()) {
        continue;
      }
      auto* idb_routing_blockage = dynamic_cast<idb::IdbRoutingBlockage*>(idb_blockage);
      if (idb_routing_blockage == nullptr || idb_routing_blockage->is_slots() || idb_routing_blockage->is_fills()
          || idb_routing_blockage->get_layer() == nullptr) {
        continue;
      }
      if (idb_routing_blockage->get_layer()->is_routing()) {
        total_routing_obstacle_num += idb_routing_blockage->get_rect_list().size();
      } else if (idb_routing_blockage->get_layer()->is_cut()) {
        total_cut_obstacle_num += idb_routing_blockage->get_rect_list().size();
      }
    }
  }
  routing_obstacle_list.reserve(total_routing_obstacle_num);
  cut_obstacle_list.reserve(total_cut_obstacle_num);
  {
    std::map<int32_t, int32_t> routing_id_to_pin_clearance;
    for (idb::IdbLayer* idb_layer : dmInst->get_idb_lef_service()->get_layout()->get_layers()->get_routing_layers()) {
      if (auto* rl = dynamic_cast<idb::IdbLayerRouting*>(idb_layer); rl != nullptr) {
        const int32_t min_w = std::max(0, rl->get_min_width());
        routing_id_to_pin_clearance[rl->get_id()] = min_w + std::max(0, rl->get_spacing(min_w));
      }
    }
    const auto is_pg_pin = [&](idb::IdbPin* pin) {
      if (pin == nullptr || pin->is_special_net_pin()) {
        return true;
      }
      if (idb::IdbTerm* term = pin->get_term(); term != nullptr && term->is_pdn()) {
        return true;
      }
      if (idb::IdbNet* net = pin->get_net(); net != nullptr && net->is_pdn()) {
        return true;
      }
      return !pin->is_io_pin() && idb_design->findSpecialNetForInstancePin(pin) != nullptr;
    };

    // instance
    std::map<int32_t, std::vector<PlanarRect>> macro_routing_obs;
    for (idb::IdbInstance* idb_instance : idb_instance_list) {
      // instance obs
      idb::IdbCellMaster* cell_master = idb_instance->get_cell_master();
      const bool is_block = cell_master != nullptr && cell_master->is_block();
      const bool normalize_obs = cell_master != nullptr && (is_block || cell_master->is_pad() || cell_master->is_ring() || cell_master->is_cover());
      for (idb::IdbLayerShape* obs_box : idb_instance->get_obs_box_list()) {
        auto* layer = obs_box->get_layer();
        if (layer == nullptr) {
          continue;
        }
        if (normalize_obs && layer->is_routing()) {
          auto& raw_rects = macro_routing_obs[layer->get_id()];
          for (idb::IdbRect* rect : obs_box->get_rect_list()) {
            raw_rects.emplace_back(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
          }
          continue;
        }
        for (idb::IdbRect* rect : obs_box->get_rect_list()) {
          Obstacle obstacle;
          obstacle.set_real_ll(rect->get_low_x(), rect->get_low_y());
          obstacle.set_real_ur(rect->get_high_x(), rect->get_high_y());
          obstacle.set_layer_idx(layer->get_id());
          obstacle.set_is_instance_obs(true);
          if (layer->is_routing()) {
            routing_obstacle_list.push_back(obstacle);
          } else if (layer->is_cut()) {
            cut_obstacle_list.push_back(obstacle);
          }
        }
      }
      if (normalize_obs) {
        for (const auto& [layer_id, raw_rects] : macro_routing_obs) {
          bool fell_back = false;
          const auto normalized = RTUTIL.normalizeMacroRoutingObstacles(raw_rects, &fell_back);
          if (fell_back) {
            RTLOG.warn(Loc::current(), "Routing OBS component fallback for instance ", idb_instance->get_name(), " on layer ", layer_id);
          }
          for (const PlanarRect& rect : normalized) {
            Obstacle& obstacle = routing_obstacle_list.emplace_back();
            obstacle.set_real_rect(rect);
            obstacle.set_layer_idx(layer_id);
            obstacle.set_is_instance_obs(true);
          }
        }
        macro_routing_obs.clear();
      }
      // instance pin without net
      for (idb::IdbPin* idb_pin : idb_instance->get_pin_list()->get_pin_list()) {
        if (!should_skip(idb_pin->get_net())) {
          continue;
        }
        for (idb::IdbLayerShape* port_box : idb_pin->get_port_box_list()) {
          for (idb::IdbRect* rect : port_box->get_rect_list()) {
            Obstacle obstacle;
            obstacle.set_real_ll(rect->get_low_x(), rect->get_low_y());
            obstacle.set_real_ur(rect->get_high_x(), rect->get_high_y());
            obstacle.set_layer_idx(port_box->get_layer()->get_id());
            if (port_box->get_layer()->is_routing()) {
              routing_obstacle_list.push_back(obstacle);
            } else if (port_box->get_layer()->is_cut()) {
              cut_obstacle_list.push_back(obstacle);
            }
          }
        }
        for (idb::IdbVia* idb_via : idb_pin->get_via_list()) {
          {
            idb::IdbLayerShape idb_shape_top = idb_via->get_top_layer_shape();
            idb::IdbRect idb_box_top = idb_shape_top.get_bounding_box();
            Obstacle obstacle;
            obstacle.set_real_ll(idb_box_top.get_low_x(), idb_box_top.get_low_y());
            obstacle.set_real_ur(idb_box_top.get_high_x(), idb_box_top.get_high_y());
            obstacle.set_layer_idx(idb_shape_top.get_layer()->get_id());
            routing_obstacle_list.push_back(obstacle);
          }
          {
            idb::IdbLayerShape idb_shape_bottom = idb_via->get_bottom_layer_shape();
            idb::IdbRect idb_box_bottom = idb_shape_bottom.get_bounding_box();
            Obstacle obstacle;
            obstacle.set_real_ll(idb_box_bottom.get_low_x(), idb_box_bottom.get_low_y());
            obstacle.set_real_ur(idb_box_bottom.get_high_x(), idb_box_bottom.get_high_y());
            obstacle.set_layer_idx(idb_shape_bottom.get_layer()->get_id());
            routing_obstacle_list.push_back(obstacle);
          }
          idb::IdbLayerShape idb_shape_cut = idb_via->get_cut_layer_shape();
          for (idb::IdbRect* idb_rect : idb_shape_cut.get_rect_list()) {
            Obstacle obstacle;
            obstacle.set_real_ll(idb_rect->get_low_x(), idb_rect->get_low_y());
            obstacle.set_real_ur(idb_rect->get_high_x(), idb_rect->get_high_y());
            obstacle.set_layer_idx(idb_shape_cut.get_layer()->get_id());
            cut_obstacle_list.push_back(obstacle);
          }
        }
      }
      // 按照macro的obs边界切块，如果某个块只有一层可用，也设置为obs
      if (!is_block || active_routing_layer_id_list.empty()) {
        continue;
      }
      idb_instance->set_bounding_box();
      idb::IdbRect* idb_bbox = idb_instance->get_bounding_box();
      if (idb_bbox == nullptr) {
        continue;
      }
      PlanarRect body_rect(idb_bbox->get_low_x(), idb_bbox->get_low_y(), idb_bbox->get_high_x(), idb_bbox->get_high_y());
      std::map<int32_t, std::vector<PlanarRect>> routing_obs_rect_list_map;
      std::vector<int32_t> x_coord_list = {body_rect.get_ll_x(), body_rect.get_ur_x()};
      std::vector<int32_t> y_coord_list = {body_rect.get_ll_y(), body_rect.get_ur_y()};
      for (idb::IdbLayerShape* obs_box : idb_instance->get_obs_box_list()) {
        int32_t layer_id = obs_box == nullptr || obs_box->get_layer() == nullptr ? -1 : static_cast<int32_t>(obs_box->get_layer()->get_id());
        if (layer_id == -1 || !obs_box->get_layer()->is_routing() || !RTUTIL.exist(active_routing_layer_id_list, layer_id)) {
          continue;
        }
        for (idb::IdbRect* idb_rect : obs_box->get_rect_list()) {
          PlanarRect obs_rect(idb_rect->get_low_x(), idb_rect->get_low_y(), idb_rect->get_high_x(), idb_rect->get_high_y());
          if (!RTUTIL.isOpenOverlap(body_rect, obs_rect)) {
            continue;
          }
          PlanarRect overlap_rect = RTUTIL.getOverlap(body_rect, obs_rect);
          routing_obs_rect_list_map[layer_id].push_back(overlap_rect);
          x_coord_list.push_back(overlap_rect.get_ll_x());
          x_coord_list.push_back(overlap_rect.get_ur_x());
          y_coord_list.push_back(overlap_rect.get_ll_y());
          y_coord_list.push_back(overlap_rect.get_ur_y());
        }
      }
      std::ranges::sort(x_coord_list);
      x_coord_list.erase(std::ranges::unique(x_coord_list).begin(), x_coord_list.end());
      std::ranges::sort(y_coord_list);
      y_coord_list.erase(std::ranges::unique(y_coord_list).begin(), y_coord_list.end());
      std::map<int32_t, GTLPolySetInt> synthetic_keepout_map;
      for (int32_t x_idx = 0; x_idx + 1 < static_cast<int32_t>(x_coord_list.size()); x_idx++) {
        for (int32_t y_idx = 0; y_idx + 1 < static_cast<int32_t>(y_coord_list.size()); y_idx++) {
          PlanarRect grid_rect(x_coord_list[x_idx], y_coord_list[y_idx], x_coord_list[x_idx + 1], y_coord_list[y_idx + 1]);
          std::vector<int32_t> available_layer_id_list;
          for (int32_t layer_id : active_routing_layer_id_list) {
            bool is_blocked = false;
            for (PlanarRect& obs_rect : routing_obs_rect_list_map[layer_id]) {
              if (RTUTIL.isOpenOverlap(grid_rect, obs_rect)) {
                is_blocked = true;
                break;
              }
            }
            if (!is_blocked) {
              available_layer_id_list.push_back(layer_id);
            }
          }
          if (available_layer_id_list.size() != 1) {
            continue;
          }
          synthetic_keepout_map[available_layer_id_list.front()]
              += GTLRectInt(grid_rect.get_ll_x(), grid_rect.get_ll_y(), grid_rect.get_ur_x(), grid_rect.get_ur_y());
        }
      }
      if (!synthetic_keepout_map.empty()) {
        std::map<int32_t, GTLPolySetInt> inst_pin_clearance_map;
        for (idb::IdbPin* idb_pin : idb_instance->get_pin_list()->get_pin_list()) {
          if (is_pg_pin(idb_pin)) {
            continue;
          }
          for (idb::IdbLayerShape* port_box : idb_pin->get_port_box_list()) {
            if (port_box == nullptr || port_box->get_layer() == nullptr || !port_box->get_layer()->is_routing()) {
              continue;
            }
            const int32_t lid = port_box->get_layer()->get_id();
            if (!synthetic_keepout_map.contains(lid)) {
              continue;
            }
            const int32_t clr = routing_id_to_pin_clearance[lid];
            for (idb::IdbRect* r : port_box->get_rect_list()) {
              if (r != nullptr) {
                const PlanarRect enlarged = RTUTIL.getEnlargedRect(PlanarRect(r->get_low_x(), r->get_low_y(), r->get_high_x(), r->get_high_y()), clr);
                inst_pin_clearance_map[lid] += GTLRectInt(enlarged.get_ll_x(), enlarged.get_ll_y(), enlarged.get_ur_x(), enlarged.get_ur_y());
              }
            }
          }
          for (idb::IdbVia* idb_via : idb_pin->get_via_list()) {
            if (idb_via == nullptr) {
              continue;
            }
            for (idb::IdbLayerShape via_shape : {idb_via->get_top_layer_shape(), idb_via->get_bottom_layer_shape()}) {
              if (via_shape.get_layer() == nullptr || !via_shape.get_layer()->is_routing()) {
                continue;
              }
              const int32_t lid = via_shape.get_layer()->get_id();
              if (!synthetic_keepout_map.contains(lid)) {
                continue;
              }
              const int32_t clr = routing_id_to_pin_clearance[lid];
              idb::IdbRect via_box = via_shape.get_bounding_box();
              const PlanarRect enlarged
                  = RTUTIL.getEnlargedRect(PlanarRect(via_box.get_low_x(), via_box.get_low_y(), via_box.get_high_x(), via_box.get_high_y()), clr);
              inst_pin_clearance_map[lid] += GTLRectInt(enlarged.get_ll_x(), enlarged.get_ll_y(), enlarged.get_ur_x(), enlarged.get_ur_y());
            }
          }
        }
        for (auto& [sole_layer_id, keepout_polyset] : synthetic_keepout_map) {
          if (auto pin_it = inst_pin_clearance_map.find(sole_layer_id); pin_it != inst_pin_clearance_map.end()) {
            keepout_polyset -= pin_it->second;
          }
          std::vector<GTLRectInt> keepout_rects;
          gtl::get_max_rectangles(keepout_rects, keepout_polyset);
          for (const GTLRectInt& rect : keepout_rects) {
            Obstacle obstacle;
            obstacle.set_real_ll(gtl::xl(rect), gtl::yl(rect));
            obstacle.set_real_ur(gtl::xh(rect), gtl::yh(rect));
            obstacle.set_layer_idx(sole_layer_id);
            obstacle.set_is_synthetic_keepout(true);
            routing_obstacle_list.push_back(obstacle);
          }
        }
      }
    }
    auto& nets = RTDM.getDatabase().get_net_list();
    const auto add_fixed = [&](auto* wires, int32_t owner, bool fixed_only = false) {
      const auto first = routing_obstacle_list.size();
      std::vector<std::pair<size_t, size_t>> via_landings;
      const auto append = [&](idb::IdbLayer* layer, const idb::IdbRect& rect) {
        if (!layer || (!layer->is_routing() && !layer->is_cut())) {
          return;
        }
        auto& obstacle = (layer->is_routing() ? routing_obstacle_list : cut_obstacle_list).emplace_back();
        obstacle.set_net_idx(owner);
        obstacle.set_layer_idx(layer->get_id());
        obstacle.set_real_ll(rect.get_low_x(), rect.get_low_y());
        obstacle.set_real_ur(rect.get_high_x(), rect.get_high_y());
      };
      for (auto* wire : wires->get_wire_list()) {
        if (!wire) {
          continue;
        }
        if constexpr (std::is_same_v<decltype(wires), idb::IdbRegularWireList*>) {
          if (fixed_only && !wire->is_fixed()) {
            continue;
          }
        }
        visitWireShapes(*wire, append, [&](idb::IdbVia& via) {
          const auto start = routing_obstacle_list.size();
          visitViaShapes(via, append);
          if (owner >= 0 && start < routing_obstacle_list.size()) {
            via_landings.emplace_back(start, routing_obstacle_list.size());
          }
        });
      }
      if (owner >= 0) {
        extendPinAccess(nets[owner], routing_obstacle_list, first, via_landings);
      }
    };
    for (auto* net : idb_special_net_list) {
      add_fixed(net->get_wire_list(), -1);
    }
    // Use the same dense indices as buildNetList, including when DEF nets were skipped.
    for (size_t idx = 0; idx < nets.size(); ++idx) {
      auto* net = nets[idx].get_idb_net();
      if (net->get_wire_list()->has_fixed_wire()) {
        add_fixed(net->get_wire_list(), static_cast<int32_t>(idx), _eco_dirty_nets_enabled);
      }
      if (net->has_special_wires()) {
        add_fixed(net->get_special_wire_list(), static_cast<int32_t>(idx));
      }
    }
    for (auto* net : idb_design->get_net_list()->get_net_list()) {
      if ((net->has_special_wires() || net->get_wire_list()->get_num()) && should_skip(net)) {
        add_fixed(net->get_wire_list(), -1, _eco_dirty_nets_enabled && _eco_dirty_nets.contains(net->get_net_name()));
        if (net->has_special_wires()) {
          add_fixed(net->get_special_wire_list(), -1);
        }
      }
    }
    // io pin without net
    for (idb::IdbPin* idb_io_pin : idb_io_pin_list) {
      if (!should_skip(idb_io_pin->get_net())) {
        continue;
      }
      for (idb::IdbLayerShape* port_box : idb_io_pin->get_port_box_list()) {
        for (idb::IdbRect* rect : port_box->get_rect_list()) {
          Obstacle obstacle;
          obstacle.set_real_ll(rect->get_low_x(), rect->get_low_y());
          obstacle.set_real_ur(rect->get_high_x(), rect->get_high_y());
          obstacle.set_layer_idx(port_box->get_layer()->get_id());
          if (port_box->get_layer()->is_routing()) {
            routing_obstacle_list.push_back(obstacle);
          } else if (port_box->get_layer()->is_cut()) {
            cut_obstacle_list.push_back(obstacle);
          }
        }
      }
    }
    // def routing blockage
    std::map<idb::IdbLayer*, std::vector<GTLRectInt>> global_macro_io_pin_rects;
    const auto collect_global_pin_rects = [&](idb::IdbPin* idb_pin) {
      if (is_pg_pin(idb_pin)) {
        return;
      }
      for (idb::IdbLayerShape* port_box : idb_pin->get_port_box_list()) {
        if (port_box == nullptr || port_box->get_layer() == nullptr) {
          continue;
        }
        auto& dst = global_macro_io_pin_rects[port_box->get_layer()];
        for (idb::IdbRect* rect : port_box->get_rect_list()) {
          if (rect != nullptr) {
            dst.emplace_back(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
          }
        }
      }
      for (idb::IdbVia* idb_via : idb_pin->get_via_list()) {
        if (idb_via == nullptr) {
          continue;
        }
        for (idb::IdbLayerShape via_shape : {idb_via->get_top_layer_shape(), idb_via->get_bottom_layer_shape()}) {
          if (via_shape.get_layer() != nullptr) {
            idb::IdbRect via_box = via_shape.get_bounding_box();
            global_macro_io_pin_rects[via_shape.get_layer()].emplace_back(via_box.get_low_x(), via_box.get_low_y(), via_box.get_high_x(), via_box.get_high_y());
          }
        }
        idb::IdbLayerShape cut_shape = idb_via->get_cut_layer_shape();
        if (cut_shape.get_layer() != nullptr) {
          auto& dst = global_macro_io_pin_rects[cut_shape.get_layer()];
          for (idb::IdbRect* cut_rect : cut_shape.get_rect_list()) {
            if (cut_rect != nullptr) {
              dst.emplace_back(cut_rect->get_low_x(), cut_rect->get_low_y(), cut_rect->get_high_x(), cut_rect->get_high_y());
            }
          }
        }
      }
    };
    for (idb::IdbInstance* inst : idb_instance_list) {
      if (inst == nullptr || inst->is_unplaced() || inst->get_status() == idb::IdbPlacementStatus::kNone) {
        continue;
      }
      idb::IdbCellMaster* master = inst->get_cell_master();
      if (master == nullptr || (!master->is_block() && !master->is_pad())) {
        continue;
      }
      for (idb::IdbPin* pin : inst->get_pin_list()->get_pin_list()) {
        collect_global_pin_rects(pin);
      }
    }
    for (idb::IdbPin* io_pin : idb_io_pin_list) {
      collect_global_pin_rects(io_pin);
    }

    for (idb::IdbBlockage* idb_blockage : idb_design->get_blockage_list()->get_blockage_list()) {
      if (idb_blockage == nullptr || !idb_blockage->is_routing_blockage()) {
        continue;
      }
      auto* idb_routing_blockage = dynamic_cast<idb::IdbRoutingBlockage*>(idb_blockage);
      if (idb_routing_blockage == nullptr || idb_routing_blockage->is_slots() || idb_routing_blockage->is_fills()) {
        continue;
      }
      idb::IdbLayer* layer = idb_routing_blockage->get_layer();
      if (layer == nullptr || (!layer->is_routing() && !layer->is_cut())) {
        continue;
      }
      GTLPolySetInt blockage_polyset;
      int32_t blk_lx = INT32_MAX, blk_ly = INT32_MAX, blk_ux = INT32_MIN, blk_uy = INT32_MIN;
      for (idb::IdbRect* rect : idb_routing_blockage->get_rect_list()) {
        if (rect != nullptr) {
          blk_lx = std::min(blk_lx, rect->get_low_x());
          blk_ly = std::min(blk_ly, rect->get_low_y());
          blk_ux = std::max(blk_ux, rect->get_high_x());
          blk_uy = std::max(blk_uy, rect->get_high_y());
          blockage_polyset += GTLRectInt(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
        }
      }
      if (blk_lx > blk_ux || blk_ly > blk_uy) {
        continue;
      }
      GTLPolySetInt pin_polyset;
      bool has_pin_overlap = false;
      idb::IdbInstance* idb_instance = idb_routing_blockage->get_instance();
      if (idb_instance != nullptr) {
        for (idb::IdbPin* idb_pin : idb_instance->get_pin_list()->get_pin_list()) {
          for (idb::IdbLayerShape* port_box : idb_pin->get_port_box_list()) {
            if (port_box->get_layer() != layer) {
              continue;
            }
            for (idb::IdbRect* rect : port_box->get_rect_list()) {
              pin_polyset += GTLRectInt(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
              has_pin_overlap = true;
            }
          }
          for (idb::IdbVia* idb_via : idb_pin->get_via_list()) {
            if (layer->is_routing()) {
              for (idb::IdbLayerShape via_shape : {idb_via->get_top_layer_shape(), idb_via->get_bottom_layer_shape()}) {
                if (via_shape.get_layer() != layer) {
                  continue;
                }
                idb::IdbRect via_box = via_shape.get_bounding_box();
                pin_polyset += GTLRectInt(via_box.get_low_x(), via_box.get_low_y(), via_box.get_high_x(), via_box.get_high_y());
                has_pin_overlap = true;
              }
            } else {
              idb::IdbLayerShape cut_shape = idb_via->get_cut_layer_shape();
              if (cut_shape.get_layer() == layer) {
                for (idb::IdbRect* cut_rect : cut_shape.get_rect_list()) {
                  pin_polyset += GTLRectInt(cut_rect->get_low_x(), cut_rect->get_low_y(), cut_rect->get_high_x(), cut_rect->get_high_y());
                  has_pin_overlap = true;
                }
              }
            }
          }
        }
      } else if (auto pin_it = global_macro_io_pin_rects.find(layer); pin_it != global_macro_io_pin_rects.end()) {
        for (const GTLRectInt& pin_rect : pin_it->second) {
          if (gtl::xh(pin_rect) > blk_lx && gtl::xl(pin_rect) < blk_ux && gtl::yh(pin_rect) > blk_ly && gtl::yl(pin_rect) < blk_uy) {
            pin_polyset += pin_rect;
            has_pin_overlap = true;
          }
        }
      }
      if (has_pin_overlap) {
        blockage_polyset -= pin_polyset;
      }
      std::vector<GTLRectInt> blockage_rect_list;
      gtl::get_max_rectangles(blockage_rect_list, blockage_polyset);
      const bool is_except_pgnet = idb_routing_blockage->is_except_pgnet();
      const int32_t min_spacing = std::max(0, idb_routing_blockage->get_min_spacing());
      const int32_t effective_width = std::max(0, idb_routing_blockage->get_effective_width());
      auto& target_obstacle_list = layer->is_routing() ? routing_obstacle_list : cut_obstacle_list;
      for (GTLRectInt& rect : blockage_rect_list) {
        Obstacle obstacle;
        obstacle.set_real_ll(gtl::xl(rect), gtl::yl(rect));
        obstacle.set_real_ur(gtl::xh(rect), gtl::yh(rect));
        obstacle.set_layer_idx(layer->get_id());
        obstacle.set_is_def_blockage(true);
        obstacle.set_is_except_pgnet(is_except_pgnet);
        obstacle.set_min_spacing(min_spacing);
        obstacle.set_effective_width(effective_width);
        target_obstacle_list.push_back(obstacle);
      }
    }
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RTInterface::wrapMacroList()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<Macro>& macro_list = RTDM.getDatabase().get_macro_list();
  auto* idb_design = dmInst->get_idb_def_service()->get_design();
  std::vector<idb::IdbInstance*>& idb_instance_list = idb_design->get_instance_list()->get_instance_list();

  size_t total_macro_num = 0;
  for (idb::IdbInstance* idb_instance : idb_instance_list) {
    if (idb_instance != nullptr && idb_instance->get_cell_master() != nullptr && idb_instance->get_cell_master()->is_block()) {
      total_macro_num++;
    }
  }
  macro_list.reserve(total_macro_num);

  for (idb::IdbInstance* idb_instance : idb_instance_list) {
    if (idb_instance == nullptr || idb_instance->get_cell_master() == nullptr || !idb_instance->get_cell_master()->is_block()) {
      continue;
    }
    idb::IdbCellMaster* idb_cell_master = idb_instance->get_cell_master();
    if (idb_cell_master->has_macro_property()) {
      for (idb::macro::ObsSpacing& obs_spacing : idb_cell_master->get_macro_property()->get_obs_spacing_list()) {
        RTLOG.info(Loc::current(), "macro ", idb_cell_master->get_name(), " obs spacing ", obs_spacing.get_layer()->get_name(), " = ",
                   obs_spacing.get_min_spacing());
      }
    } else {
      RTLOG.info(Loc::current(), "macro ", idb_cell_master->get_name(), " obs spacing is empty!");
    }
    idb_instance->set_bounding_box();
    idb::IdbRect* idb_bbox = idb_instance->get_bounding_box();
    if (idb_bbox == nullptr) {
      continue;
    }

    PlanarRect body_rect(idb_bbox->get_low_x(), idb_bbox->get_low_y(), idb_bbox->get_high_x(), idb_bbox->get_high_y());

    Macro macro;
    macro.set_inst_name(idb_instance->get_name());
    macro.set_body_rect(body_rect);
    macro.set_is_placed(idb_instance->is_fixed() || idb_instance->is_cover() || idb_instance->is_placed());
    macro.set_placement_body_rect(body_rect);
    macro_list.push_back(std::move(macro));
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RTInterface::wrapMacroObsList()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<MacroObs>& macro_obs_list = RTDM.getDatabase().get_macro_obs_list();
  auto* idb_design = dmInst->get_idb_def_service()->get_design();
  std::vector<idb::IdbInstance*>& idb_instance_list = idb_design->get_instance_list()->get_instance_list();

  for (idb::IdbInstance* idb_instance : idb_instance_list) {
    if (idb_instance == nullptr || idb_instance->get_cell_master() == nullptr || !idb_instance->get_cell_master()->is_block()) {
      continue;
    }
    idb::IdbCellMaster* idb_cell_master = idb_instance->get_cell_master();
    if (!idb_cell_master->has_macro_property()) {
      continue;
    }
    idb::macro::MacroProperty* macro_property = idb_cell_master->get_macro_property();
    MacroObs macro_obs;
    for (idb::IdbLayerShape* obs_box : idb_instance->get_obs_box_list()) {
      if (obs_box->get_layer() == nullptr) {
        continue;
      }
      if (!obs_box->get_layer()->is_routing() && !obs_box->get_layer()->is_cut()) {
        continue;
      }
      idb::macro::ObsSpacing* obs_spacing = macro_property->find_obs_spacing(obs_box->get_layer());
      if (obs_spacing == nullptr || obs_spacing->get_min_spacing() <= 0) {
        continue;
      }
      MacroObsLayer macro_obs_layer;
      macro_obs_layer.layer_idx = obs_box->get_layer()->get_id();
      macro_obs_layer.is_routing = obs_box->get_layer()->is_routing();
      macro_obs_layer.min_spacing = obs_spacing->get_min_spacing();
      idb::IdbRect bounding_box = obs_box->get_bounding_box();
      macro_obs_layer.bounding_box = PlanarRect(bounding_box.get_low_x(), bounding_box.get_low_y(), bounding_box.get_high_x(), bounding_box.get_high_y());
      for (idb::IdbRect* rect : obs_box->get_rect_list()) {
        macro_obs_layer.obs_rect_list.emplace_back(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
      }
      macro_obs.obs_layer_list.push_back(std::move(macro_obs_layer));
    }
    if (macro_obs.obs_layer_list.empty()) {
      continue;
    }
    macro_obs_list.push_back(std::move(macro_obs));
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RTInterface::wrapNetList()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();
  std::vector<idb::IdbNet*>& idb_net_list = dmInst->get_idb_def_service()->get_design()->get_net_list()->get_net_list();

  std::vector<idb::IdbNet*> valid_idb_net_list;
  {
    valid_idb_net_list.reserve(idb_net_list.size());
    for (idb::IdbNet* idb_net : idb_net_list) {
      if (isSkipping(idb_net, true)) {
        continue;
      }
      valid_idb_net_list.push_back(idb_net);
    }
  }
  net_list.resize(valid_idb_net_list.size());
#pragma omp parallel for
  for (size_t i = 0; i < valid_idb_net_list.size(); i++) {
    idb::IdbNet* valid_idb_net = valid_idb_net_list[i];
    Net& net = net_list[i];
    net.set_idb_net(valid_idb_net);
    net.set_net_name(valid_idb_net->get_net_name());
    net.set_connect_type(getRTConnectTypeByDB(valid_idb_net->get_connect_type()));
    wrapPinList(net, valid_idb_net);
    wrapDrivenPin(net, valid_idb_net);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

bool RTInterface::isSkipping(idb::IdbNet* idb_net, bool with_log)
{
  if (idb_net == nullptr || (_eco_dirty_nets_enabled && !_eco_dirty_nets.contains(idb_net->get_net_name()))) {
    return true;
  }
  bool has_io_pin = false;
  if (idb_net->has_io_pins() && idb_net->get_io_pins()->get_pin_num() == 1) {
    has_io_pin = true;
  }
  bool has_io_cell = false;
  if (idb_net->get_instance_list() != nullptr) {
    std::vector<idb::IdbInstance*>& idb_instance_list = idb_net->get_instance_list()->get_instance_list();
    if (idb_instance_list.size() == 1) {
      auto* instance = idb_instance_list.front();
      auto* cell_master = instance == nullptr ? nullptr : instance->get_cell_master();
      has_io_cell = cell_master != nullptr && cell_master->is_pad();
    }
  }
  if (has_io_pin && has_io_cell) {
    return true;
  }

  int32_t pin_num = 0;
  for (idb::IdbPin* idb_pin : idb_net->get_instance_pin_list()->get_pin_list()) {
    if (idb_pin == nullptr || idb_pin->get_term() == nullptr || idb_pin->get_term()->get_port_number() <= 0) {
      continue;
    }
    pin_num++;
  }
  for (idb::IdbPin* idb_pin : idb_net->get_io_pins()->get_pin_list()) {
    if (idb_pin == nullptr || idb_pin->get_term() == nullptr || idb_pin->get_term()->get_port_number() <= 0) {
      continue;
    }
    pin_num++;
  }
  if (pin_num <= 1) {
    return true;
  } else if (pin_num >= 500) {
    if (with_log) {
      RTLOG.warn(Loc::current(), "The ultra large net: ", idb_net->get_net_name(), " has ", pin_num, " pins!");
    }
  }
  if (_eco_dirty_nets_enabled) {
    return idb_net->get_wire_list()->has_fixed_wire() && (idb_net->has_special_wires() || fixedGeometryConnectsPins(*idb_net));
  }
  return preserveFixedRouting(*idb_net);
}

void RTInterface::wrapPinList(Net& net, idb::IdbNet* idb_net)
{
  std::vector<Pin>& pin_list = net.get_pin_list();

  for (idb::IdbPin* idb_pin : idb_net->get_instance_pin_list()->get_pin_list()) {
    if (idb_pin->get_term()->get_port_number() <= 0) {
      continue;
    }
    Pin pin;
    idb::IdbInstance* idb_inst = idb_pin->get_instance();
    idb::IdbCellMaster* cell_master = idb_inst->get_cell_master();
    pin.set_pin_name(idb_inst->get_name() + ":" + idb_pin->get_pin_name());
    pin.set_inst_name(idb_inst->get_name());
    pin.set_cell_master_name(cell_master->get_name());
    pin.set_orient(static_cast<int32_t>(idb_inst->get_orient()));
    pin.set_inst_origin(PlanarCoord(idb_inst->get_coordinate()->get_x(), idb_inst->get_coordinate()->get_y()));
    pin.set_local_pin_name(idb_pin->get_pin_name());
    pin.set_is_core(cell_master->is_core());
    wrapPinShapeList(pin, idb_pin);
    pin.set_is_macro(cell_master->is_block());
    pin.set_is_pad(cell_master->is_pad());
    if (pin.get_is_core() || pin.get_is_macro() || pin.get_is_pad()) {
      idb_inst->set_bounding_box();
      idb::IdbRect* inst_bbox = idb_inst->get_bounding_box();
      if (inst_bbox != nullptr) {
        pin.set_inst_bbox(PlanarRect(inst_bbox->get_low_x(), inst_bbox->get_low_y(), inst_bbox->get_high_x(), inst_bbox->get_high_y()));
        if (pin.get_is_macro() || pin.get_is_pad()) {
          MacroPinEdge macro_pin_edge = getMacroPinEdge(pin);
          pin.set_macro_pin_edge(macro_pin_edge);
          if (macro_pin_edge == MacroPinEdge::kNorth || macro_pin_edge == MacroPinEdge::kSouth) {
            pin.set_preferred_escape_direction(Direction::kVertical);
          } else if (macro_pin_edge == MacroPinEdge::kEast || macro_pin_edge == MacroPinEdge::kWest) {
            pin.set_preferred_escape_direction(Direction::kHorizontal);
          }
          pin.set_preferred_conn_layer_idx(getPreferredConnLayerIdx(pin));
        }
      }
    }
    pin_list.push_back(std::move(pin));
  }
  for (idb::IdbPin* idb_pin : idb_net->get_io_pins()->get_pin_list()) {
    if (idb_pin->get_term()->get_port_number() <= 0) {
      continue;
    }
    Pin pin;
    pin.set_pin_name(idb_pin->get_pin_name());
    pin.set_is_core(false);
    wrapPinShapeList(pin, idb_pin);
    pin_list.push_back(std::move(pin));
  }
}

void RTInterface::wrapPinShapeList(Pin& pin, idb::IdbPin* idb_pin)
{
  std::vector<EXTLayerRect>& routing_shape_list = pin.get_routing_shape_list();
  std::vector<EXTLayerRect>& cut_shape_list = pin.get_cut_shape_list();

  const auto append = [&](idb::IdbLayerShape& shape) {
    auto* layer = shape.get_layer();
    if (!layer || (!layer->is_routing() && !layer->is_cut())) {
      return;
    }
    for (auto* rect : shape.get_rect_list()) {
      auto& pin_shape = (layer->is_routing() ? routing_shape_list : cut_shape_list).emplace_back();
      pin_shape.set_real_ll(rect->get_low_x(), rect->get_low_y());
      pin_shape.set_real_ur(rect->get_high_x(), rect->get_high_y());
      pin_shape.set_layer_idx(layer->get_id());
    }
  };
  for (auto* shape : idb_pin->get_port_box_list()) {
    append(*shape);
  }
  for (auto* via : idb_pin->get_via_list()) {
    // The gap between separate via enclosures cannot seed access to a trunk.
    auto top = via->get_top_layer_shape();
    auto bottom = via->get_bottom_layer_shape();
    auto cut = via->get_cut_layer_shape();
    append(top);
    append(bottom);
    append(cut);
  }
}

MacroPinEdge RTInterface::getMacroPinEdge(Pin& pin)
{
  PlanarRect& inst_bbox = pin.get_inst_bbox();
  int32_t north_count = 0;
  int32_t south_count = 0;
  int32_t east_count = 0;
  int32_t west_count = 0;

  for (EXTLayerRect& pin_shape : pin.get_routing_shape_list()) {
    int32_t north_dist = inst_bbox.get_ur_y() - pin_shape.get_real_ur_y();
    int32_t south_dist = pin_shape.get_real_ll_y() - inst_bbox.get_ll_y();
    int32_t east_dist = inst_bbox.get_ur_x() - pin_shape.get_real_ur_x();
    int32_t west_dist = pin_shape.get_real_ll_x() - inst_bbox.get_ll_x();
    int32_t min_dist = std::min({north_dist, south_dist, east_dist, west_dist});
    if (north_dist == min_dist) {
      north_count++;
    } else if (south_dist == min_dist) {
      south_count++;
    } else if (east_dist == min_dist) {
      east_count++;
    } else {
      west_count++;
    }
  }

  int32_t max_count = std::max({north_count, south_count, east_count, west_count});
  if (max_count == 0) {
    return MacroPinEdge::kNone;
  }
  if (north_count == max_count) {
    return MacroPinEdge::kNorth;
  }
  if (south_count == max_count) {
    return MacroPinEdge::kSouth;
  }
  if (east_count == max_count) {
    return MacroPinEdge::kEast;
  }
  return MacroPinEdge::kWest;
}

int32_t RTInterface::getPreferredConnLayerIdx(Pin& pin)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  Direction preferred_direction = pin.get_preferred_escape_direction();
  int32_t best_layer_idx = -1;
  int32_t best_layer_order = -1;
  int32_t fallback_layer_idx = -1;
  int32_t fallback_layer_order = -1;

  for (EXTLayerRect& pin_shape : pin.get_routing_shape_list()) {
    for (RoutingLayer& routing_layer : routing_layer_list) {
      if (routing_layer.get_layer_idx() != pin_shape.get_layer_idx()) {
        continue;
      }
      if (routing_layer.get_layer_order() > fallback_layer_order) {
        fallback_layer_order = routing_layer.get_layer_order();
        fallback_layer_idx = routing_layer.get_layer_idx();
      }
      if (routing_layer.get_prefer_direction() == preferred_direction && routing_layer.get_layer_order() > best_layer_order) {
        best_layer_order = routing_layer.get_layer_order();
        best_layer_idx = routing_layer.get_layer_idx();
      }
    }
  }
  return best_layer_idx == -1 ? fallback_layer_idx : best_layer_idx;
}

void RTInterface::wrapDrivenPin(Net& net, idb::IdbNet* idb_net)
{
  idb::IdbPin* idb_driving_pin = idb_net->get_driving_pin();
  if (idb_driving_pin == nullptr) {
    return;
  }
  std::string driven_pin_name = idb_driving_pin->get_pin_name();
  if (!idb_driving_pin->is_io_pin()) {
    driven_pin_name = idb_driving_pin->get_instance()->get_name() + ":" + driven_pin_name;
  }
  for (Pin& pin : net.get_pin_list()) {
    if (pin.get_pin_name() == driven_pin_name) {
      pin.set_is_driven(true);
    }
  }
}

Direction RTInterface::getRTDirectionByDB(idb::IdbLayerDirection idb_direction)
{
  if (idb_direction == idb::IdbLayerDirection::kHorizontal) {
    return Direction::kHorizontal;
  } else if (idb_direction == idb::IdbLayerDirection::kVertical) {
    return Direction::kVertical;
  } else {
    return Direction::kOblique;
  }
}

ConnectType RTInterface::getRTConnectTypeByDB(idb::IdbConnectType idb_connect_type)
{
  ConnectType connect_type;
  switch (idb_connect_type) {
    case idb::IdbConnectType::kClock:
      connect_type = ConnectType::kClock;
      break;
    default:
      connect_type = ConnectType::kSignal;
      break;
  }
  return connect_type;
}

#endif

#if 1  // output

void RTInterface::output(bool release_routes)
{
  outputTrackGrid();
  outputGCellGrid();
  outputNetList(release_routes);
  outputSummary();
}

void RTInterface::outputTrackGrid()
{
  idb::IdbLayers* idb_layer_list = dmInst->get_idb_def_service()->get_layout()->get_layers();
  idb::IdbTrackGridList* idb_track_grid_list = dmInst->get_idb_def_service()->get_layout()->get_track_grid_list();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  if (idb_layer_list == nullptr || idb_track_grid_list == nullptr) {
    RTLOG.error(Loc::current(), "Missing iDB layer or track grid list!");
  }

  for (int32_t i = static_cast<int32_t>(routing_layer_list.size()) - 1; i >= 0; --i) {
    RoutingLayer& routing_layer = routing_layer_list[i];

    std::string layer_name = routing_layer.get_layer_name();
    idb::IdbLayer* idb_layer = idb_layer_list->find_layer(layer_name);
    idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layer);
    if (idb_routing_layer == nullptr) {
      RTLOG.error(Loc::current(), "Can not find idb routing layer ", layer_name);
    }

    backfillTrackAxis(routing_layer, *idb_routing_layer, *idb_track_grid_list);
  }
}

void RTInterface::backfillTrackAxis(RoutingLayer& routing_layer, idb::IdbLayerRouting& source, idb::IdbTrackGridList& records)
{
  const auto backfill = [&](idb::IdbTrackDirection direction, const std::vector<ScaleGrid>& scale_grid_list) {
    const auto matches = [&](idb::IdbTrackGrid* grid) {
      if (grid == nullptr || grid->get_track() == nullptr || grid->get_track()->get_direction() != direction) {
        return false;
      }
      const auto layers = grid->get_layer_list();
      return std::ranges::find(layers, &source) != layers.end();
    };
    if (std::ranges::any_of(source.get_track_grid_list(),
                            [direction](auto* grid) { return grid && grid->get_track() && grid->get_track()->get_direction() == direction; })
        || std::ranges::any_of(records.get_track_grid_list(), matches)) {
      return;
    }
    for (const ScaleGrid& scale_grid : scale_grid_list) {
      idb::IdbTrackGrid* idb_track_grid = records.add_track_grid();
      idb::IdbTrack* idb_track = idb_track_grid->get_track();
      idb_track->set_direction(direction);
      idb_track->set_start(scale_grid.get_start_line());
      idb_track->set_pitch(scale_grid.get_step_length());
      idb_track_grid->set_track_number(scale_grid.get_step_num() + 1);
      idb_track_grid->add_layer_list(&source);
      source.add_track_grid(idb_track_grid);
    }
  };
  backfill(idb::IdbTrackDirection::kDirectionY, routing_layer.get_track_axis().get_y_grid_list());
  backfill(idb::IdbTrackDirection::kDirectionX, routing_layer.get_track_axis().get_x_grid_list());
}

void RTInterface::outputGCellGrid()
{
  idb::IdbGCellGridList* idb_gcell_grid_list = dmInst->get_idb_lef_service()->get_layout()->get_gcell_grid_list();
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();

  idb_gcell_grid_list->clear();

  for (idb::IdbTrackDirection idb_track_direction : {idb::IdbTrackDirection::kDirectionX, idb::IdbTrackDirection::kDirectionY}) {
    std::vector<ScaleGrid> gcell_grid_list;
    if (idb_track_direction == idb::IdbTrackDirection::kDirectionX) {
      gcell_grid_list = gcell_axis.get_x_grid_list();
    } else {
      gcell_grid_list = gcell_axis.get_y_grid_list();
    }
    for (ScaleGrid& gcell_grid : gcell_grid_list) {
      idb::IdbGCellGrid* idb_gcell_grid = new idb::IdbGCellGrid();
      idb_gcell_grid->set_start(gcell_grid.get_start_line());
      idb_gcell_grid->set_space(gcell_grid.get_step_length());
      idb_gcell_grid->set_num(gcell_grid.get_step_num() + 1);
      idb_gcell_grid->set_direction(idb_track_direction);
      idb_gcell_grid_list->add_gcell_grid(idb_gcell_grid);
    }
  }
}

void RTInterface::outputNetList(bool release_routes)
{
  auto& database = RTDM.getDatabase();
  auto* def_service = dmInst->get_idb_def_service();
  auto* idb_layers = def_service->get_layout()->get_layers();
  auto* lef_vias = dmInst->get_idb_lef_service()->get_layout()->get_via_list();
  auto* def_vias = def_service->get_design()->get_via_list();
  auto* idb_net_list = def_service->get_design()->get_net_list();
  if (idb_net_list == nullptr) {
    RTLOG.error(Loc::current(), "The idb net list is empty!");
  }

  auto& routing_layers = database.get_routing_layer_list();
  std::vector<idb::IdbLayer*> layers(routing_layers.size());
  for (auto& layer : routing_layers) {
    layers.at(layer.get_layer_idx()) = idb_layers->find_layer(layer.get_layer_name());
  }
  auto& via_masters = database.get_layer_via_master_list();
  struct OutputVia
  {
    idb::IdbVia* via;
    idb::IdbLayer* top_layer;
  };
  std::vector<std::vector<OutputVia>> vias(via_masters.size());
  for (size_t below = 0; below < via_masters.size(); ++below) {
    for (auto& master : via_masters[below]) {
      const auto& name = master.get_via_name();
      auto* via = lef_vias->find_via(name);
      if (!via) {
        via = def_vias->find_via(name);
      }
      // Resolve the shared via before worker threads start because initialization is lazy.
      auto* top_shape = via ? via->get_instance()->get_top_layer_shape() : nullptr;
      vias[below].push_back({via, top_shape ? top_shape->get_layer() : nullptr});
    }
  }

  auto& nets = database.get_net_list();
  auto& routes = database.get_net_detailed_result_map();
  auto& patches = database.get_net_detailed_patch_map();
  struct NetOutput
  {
    std::vector<Segment<LayerCoord>>* segments;
    std::vector<EXTLayerRect>* rectangles;
    idb::IdbNet* idb_net;
  };
  if (_eco_dirty_nets_enabled) {
    for (auto* idb_net : idb_net_list->get_net_list()) {
      if (idb_net && _eco_dirty_nets.contains(idb_net->get_net_name())) {
        if (auto* wires = idb_net->get_wire_list()) {
          clearRoutedWires(*wires);
        }
      }
    }
  }

  std::vector<NetOutput> work;
  work.reserve(std::max(routes.size(), patches.size()));
  auto route = routes.begin();
  auto patch = patches.begin();
  while (route != routes.end() || patch != patches.end()) {
    const int32_t net_idx = patch == patches.end() || (route != routes.end() && route->first < patch->first) ? route->first : patch->first;
    auto* segments = route != routes.end() && route->first == net_idx ? &(route++)->second : nullptr;
    auto* rectangles = patch != patches.end() && patch->first == net_idx ? &(patch++)->second : nullptr;
    if ((!segments || segments->empty()) && (!rectangles || rectangles->empty())) {
      continue;
    }
    Net& net = nets.at(net_idx);
    auto* idb_net = net.get_idb_net();
    if (!idb_net) {
      RTLOG.info(Loc::current(), "The idb net named ", net.get_net_name(), " cannot be found!");
      continue;
    }
    work.push_back({segments, rectangles, idb_net});
  }

  // Each net owns its wire list, and workers share the resolved via master read-only.
#pragma omp parallel for schedule(dynamic, 256)
  for (const NetOutput& output : work) {
    const auto& [segments, rectangles, idb_net] = output;
    auto* idb_wire_list = idb_net->get_wire_list();
    if (!idb_wire_list) {
      RTLOG.error(Loc::current(), "The idb wire list is empty!");
    }
    if (!_eco_dirty_nets_enabled) {
      clearRoutedWires(*idb_wire_list);
    }
    auto* idb_wire = idb_wire_list->add_wire();
    idb_wire->set_wire_state(idb::IdbWiringStatement::kRouted);
    bool first = true;
    const auto add = [&](idb::IdbRegularWireSegment* segment) {
      idb_wire->add_segment(segment);
      if (first) {
        segment->set_layer_as_new();
        first = false;
      }
    };
    const auto get_layer = [&](int32_t idx) {
      auto* layer = layers.at(idx);
      if (!layer) {
        RTLOG.error(Loc::current(), "Can not find idb layer ", database.get_routing_layer_list()[idx].get_layer_name());
      }
      return layer;
    };
    if (segments) {
      for (const auto& segment : *segments) {
        const auto begin_layer = segment.get_first().get_layer_idx();
        const auto end_layer = segment.get_second().get_layer_idx();
        if (begin_layer == end_layer) {
          add(getIDBWire(segment, get_layer(begin_layer)));
        } else {
          const auto below = std::min(begin_layer, end_layer);
          const auto& layer_vias = vias.at(below);
          const auto& master = segment.get_via_master_idx();
          const auto via_idx = master.get_via_idx();
          if (master.isValid() && (master.get_below_layer_idx() != below || via_idx < 0 || size_t(via_idx) >= layer_vias.size())) {
            RTLOG.error(Loc::current(), "Invalid explicit via master for layer ", below, ", master layer ", master.get_below_layer_idx(), ", index ", via_idx);
          }
          const auto selected = master.isValid() ? via_idx : 0;
          const auto& [via, top_layer] = layer_vias.at(selected);
          if (!via) {
            RTLOG.error(Loc::current(), "Can not find idb via ", database.get_layer_via_master_list()[below][selected].get_via_name());
          }
          add(getIDBVia(segment, via, top_layer));
        }
      }
      if (release_routes) {
        std::vector<Segment<LayerCoord>>().swap(*segments);
      }
    }
    if (rectangles) {
      for (const auto& rectangle : *rectangles) {
        add(getIDBSegmentByNetPatch(rectangle, get_layer(rectangle.get_layer_idx())));
      }
      if (release_routes) {
        std::vector<EXTLayerRect>().swap(*rectangles);
      }
    }
  }
}

void RTInterface::outputSummary()
{
  ecc_feature::RTSummary& top_rt_summary = featureInst->get_summary()->get_summary_irt();

  Summary& rt_summary = RTDM.getDatabase().get_summary();

  top_rt_summary = {};
  top_rt_summary.dr_connectivity_checked = rt_summary.dr_connectivity_checked;
  top_rt_summary.committed_dr_iter = rt_summary.committed_dr_iter;
  top_rt_summary.sa_measured = rt_summary.sa_measured;
  top_rt_summary.la_measured = rt_summary.la_measured;
  top_rt_summary.pr_measured = rt_summary.pr_measured;
  top_rt_summary.ta_measured = rt_summary.ta_measured;
  top_rt_summary.vr_measured = rt_summary.vr_measured;
  // pa_summary
  {
    for (auto& [iter, pa_summary] : rt_summary.iter_pa_summary_map) {
      ecc_feature::PASummary& top_pa_summary = top_rt_summary.iter_pa_summary_map[iter];
      top_pa_summary.routing_wire_length_map = pa_summary.routing_wire_length_map;
      top_pa_summary.total_wire_length = pa_summary.total_wire_length;
      top_pa_summary.cut_via_num_map = pa_summary.cut_via_num_map;
      top_pa_summary.total_via_num = pa_summary.total_via_num;
      top_pa_summary.routing_patch_num_map = pa_summary.routing_patch_num_map;
      top_pa_summary.total_patch_num = pa_summary.total_patch_num;
      top_pa_summary.routing_violation_num_map = pa_summary.routing_violation_num_map;
      top_pa_summary.total_violation_num = pa_summary.total_violation_num;
    }
  }
  // sa_summary
  {
    top_rt_summary.sa_summary.routing_supply_map = rt_summary.sa_summary.routing_supply_map;
    top_rt_summary.sa_summary.total_supply = rt_summary.sa_summary.total_supply;
  }
  // pr_summary
  {
    top_rt_summary.pr_summary.total_demand = rt_summary.pr_summary.total_demand;
    top_rt_summary.pr_summary.total_overflow = rt_summary.pr_summary.total_overflow;
    top_rt_summary.pr_summary.total_wire_length = rt_summary.pr_summary.total_wire_length;
  }
  // la_summary
  {
    top_rt_summary.la_summary.routing_demand_map = rt_summary.la_summary.routing_demand_map;
    top_rt_summary.la_summary.total_demand = rt_summary.la_summary.total_demand;
    top_rt_summary.la_summary.routing_overflow_map = rt_summary.la_summary.routing_overflow_map;
    top_rt_summary.la_summary.total_overflow = rt_summary.la_summary.total_overflow;
    top_rt_summary.la_summary.routing_wire_length_map = rt_summary.la_summary.routing_wire_length_map;
    top_rt_summary.la_summary.total_wire_length = rt_summary.la_summary.total_wire_length;
    top_rt_summary.la_summary.cut_via_num_map = rt_summary.la_summary.cut_via_num_map;
    top_rt_summary.la_summary.total_via_num = rt_summary.la_summary.total_via_num;
  }
  // sr_summary
  {
    for (auto& [iter, sr_summary] : rt_summary.iter_sr_summary_map) {
      ecc_feature::SRSummary& top_sr_summary = top_rt_summary.iter_sr_summary_map[iter];
      top_sr_summary.routing_demand_map = sr_summary.routing_demand_map;
      top_sr_summary.total_demand = sr_summary.total_demand;
      top_sr_summary.routing_overflow_map = sr_summary.routing_overflow_map;
      top_sr_summary.total_overflow = sr_summary.total_overflow;
      top_sr_summary.routing_wire_length_map = sr_summary.routing_wire_length_map;
      top_sr_summary.total_wire_length = sr_summary.total_wire_length;
      top_sr_summary.cut_via_num_map = sr_summary.cut_via_num_map;
      top_sr_summary.total_via_num = sr_summary.total_via_num;
    }
  }
  // ta_summary
  {
    top_rt_summary.ta_summary.routing_wire_length_map = rt_summary.ta_summary.routing_wire_length_map;
    top_rt_summary.ta_summary.total_wire_length = rt_summary.ta_summary.total_wire_length;
    top_rt_summary.ta_summary.routing_violation_num_map = rt_summary.ta_summary.routing_violation_num_map;
    top_rt_summary.ta_summary.total_violation_num = rt_summary.ta_summary.total_violation_num;
  }
  // dr_summary
  {
    for (auto& [iter, dr_summary] : rt_summary.iter_dr_summary_map) {
      ecc_feature::DRSummary& top_dr_summary = top_rt_summary.iter_dr_summary_map[iter];
      top_dr_summary.routing_wire_length_map = dr_summary.routing_wire_length_map;
      top_dr_summary.total_wire_length = dr_summary.total_wire_length;
      top_dr_summary.cut_via_num_map = dr_summary.cut_via_num_map;
      top_dr_summary.total_via_num = dr_summary.total_via_num;
      top_dr_summary.routing_patch_num_map = dr_summary.routing_patch_num_map;
      top_dr_summary.total_patch_num = dr_summary.total_patch_num;
      top_dr_summary.routing_violation_num_map = dr_summary.routing_violation_num_map;
      top_dr_summary.total_violation_num = dr_summary.total_violation_num;
    }
  }
  // vr_summary
  {
    top_rt_summary.vr_summary.routing_wire_length_map = rt_summary.vr_summary.routing_wire_length_map;
    top_rt_summary.vr_summary.total_wire_length = rt_summary.vr_summary.total_wire_length;
    top_rt_summary.vr_summary.cut_via_num_map = rt_summary.vr_summary.cut_via_num_map;
    top_rt_summary.vr_summary.total_via_num = rt_summary.vr_summary.total_via_num;
    top_rt_summary.vr_summary.routing_patch_num_map = rt_summary.vr_summary.routing_patch_num_map;
    top_rt_summary.vr_summary.total_patch_num = rt_summary.vr_summary.total_patch_num;
    top_rt_summary.vr_summary.within_net_routing_violation_type_num_map = rt_summary.vr_summary.within_net_routing_violation_type_num_map;
    top_rt_summary.vr_summary.within_net_violation_type_num_map = rt_summary.vr_summary.within_net_violation_type_num_map;
    top_rt_summary.vr_summary.within_net_routing_violation_num_map = rt_summary.vr_summary.within_net_routing_violation_num_map;
    top_rt_summary.vr_summary.within_net_total_violation_num = rt_summary.vr_summary.within_net_total_violation_num;
    top_rt_summary.vr_summary.among_net_routing_violation_type_num_map = rt_summary.vr_summary.among_net_routing_violation_type_num_map;
    top_rt_summary.vr_summary.among_net_violation_type_num_map = rt_summary.vr_summary.among_net_violation_type_num_map;
    top_rt_summary.vr_summary.among_net_routing_violation_num_map = rt_summary.vr_summary.among_net_routing_violation_num_map;
    top_rt_summary.vr_summary.among_net_total_violation_num = rt_summary.vr_summary.among_net_total_violation_num;
  }
}

#endif

#if 1  // convert idb

idb::IdbRegularWireSegment* RTInterface::getIDBSegmentByNetPatch(const EXTLayerRect& patch, idb::IdbLayer* layer)
{
  const auto& rect = patch.get_real_rect();
  auto* segment = new idb::IdbRegularWireSegment();
  segment->set_layer(layer);
  segment->set_is_rect(true);
  segment->add_point(rect.get_ll_x(), rect.get_ll_y());
  segment->set_delta_rect(0, 0, rect.get_ur_x() - rect.get_ll_x(), rect.get_ur_y() - rect.get_ll_y());
  return segment;
}

idb::IdbRegularWireSegment* RTInterface::getIDBWire(const Segment<LayerCoord>& segment, idb::IdbLayer* layer)
{
  const auto& first = segment.get_first();
  const auto& second = segment.get_second();
  if (first.get_x() != second.get_x() && first.get_y() != second.get_y()) {
    RTLOG.error(Loc::current(), "The wire is oblique!");
  }
  auto* wire = new idb::IdbRegularWireSegment();
  wire->set_layer(layer);
  wire->add_point(first.get_x(), first.get_y());
  wire->add_point(second.get_x(), second.get_y());
  return wire;
}

idb::IdbRegularWireSegment* RTInterface::getIDBVia(const Segment<LayerCoord>& segment, idb::IdbVia* via, idb::IdbLayer* top_layer)
{
  if (!top_layer) {
    RTLOG.error(Loc::current(), "Can not find layer from idb via ", via->get_name());
  }
  const auto& first = segment.get_first();
  auto* wire = new idb::IdbRegularWireSegment();
  wire->set_layer(top_layer);
  wire->set_is_via(true);
  wire->add_point(first.get_x(), first.get_y());
  wire->copy_via(via)->set_coordinate(first.get_x(), first.get_y());
  return wire;
}

#endif

#endif

#if 1  // iDRC

void RTInterface::initIDRC()
{
  std::string temp_directory_path = RTDM.getConfig().temp_directory_path;
  int32_t thread_number = RTDM.getConfig().thread_number;

  std::map<std::string, std::any> config_map;
  config_map.insert({"-temp_directory_path", RTUTIL.getString(temp_directory_path, "other_tools/idrc/")});
  config_map.insert({"-thread_number", thread_number});
  DRCI.initDRC(config_map, true);
}

void RTInterface::destroyIDRC()
{
  DRCI.destroyDRC();
}

int32_t RTInterface::getDRCClusterPitch()
{
  return DRCI.getClusterPitch();
}

std::vector<int32_t> RTInterface::getDRCEnvOnlyRoutingLayers()
{
  return DRCI.getEnvOnlyRoutingLayers();
}

std::vector<Violation> RTInterface::getViolationList(std::vector<std::pair<EXTLayerRect*, bool>>& env_shape_list,
                                                     std::map<int32_t, std::vector<std::pair<EXTLayerRect*, bool>>>& net_pin_shape_map,
                                                     std::map<int32_t, std::vector<Segment<LayerCoord>*>>& net_result_map,
                                                     std::map<int32_t, std::vector<EXTLayerRect*>>& net_patch_map,
                                                     const std::set<ViolationType>& check_type_set, std::vector<LayerRect>& check_region_list,
                                                     const ids::VerificationOptions* options, bool check_default_macro)
{
  std::vector<ids::Shape> ids_env_shape_list;
  std::vector<ids::Shape> ids_result_shape_list;
  flattenDRCEnvironment(env_shape_list, net_pin_shape_map, ids_env_shape_list);
  for (const auto& [net_idx, segments] : net_result_map) {
    for (Segment<LayerCoord>* segment : segments) {
      appendIDSShapes(net_idx, *segment, ids_result_shape_list);
    }
  }
  for (const auto& [net_idx, patches] : net_patch_map) {
    for (EXTLayerRect* patch : patches) {
      ids_result_shape_list.emplace_back(getIDSShape(net_idx, patch->getRealLayerRect(), true));
    }
  }
  return getViolationList(ids_env_shape_list, ids_result_shape_list, check_type_set, check_region_list, options, check_default_macro);
}

std::vector<Violation> RTInterface::getViolationList(const std::vector<ids::Shape>& ids_env_shape_list, const std::vector<ids::Shape>& ids_result_shape_list,
                                                     const std::set<ViolationType>& check_type_set, const std::vector<LayerRect>& check_region_list,
                                                     const ids::VerificationOptions* options, bool check_default_macro)
{
  std::set<std::string> ids_check_type_set;
  for (const ViolationType& check_type : check_type_set) {
    ids_check_type_set.insert(GetViolationTypeName()(check_type));
  }
  std::vector<ids::Shape> ids_check_region_list;
  ids_check_region_list.reserve(check_region_list.size());
  for (const LayerRect& check_region : check_region_list) {
    ids_check_region_list.emplace_back(getIDSShape(-1, check_region, true));
  }
  std::vector<ids::Violation> ids_violation_list;
  {
    ids_violation_list
        = DRCI.getViolationList(ids_env_shape_list, ids_result_shape_list, ids_check_type_set, ids_check_region_list, options, check_default_macro);
  }
  const auto& cut_to_adjacent_routing_map = RTDM.getDatabase().get_cut_to_adjacent_routing_map();
  std::vector<Violation> violation_list;
  violation_list.reserve(ids_violation_list.size());
  for (ids::Violation& ids_violation : ids_violation_list) {
    int32_t layer_idx = ids_violation.layer_idx;
    bool is_routing = ids_violation.is_routing;
    const bool origin_is_routing = is_routing;
    if (!is_routing) {
      if (const auto adj_it = cut_to_adjacent_routing_map.find(layer_idx);
          adj_it != cut_to_adjacent_routing_map.end() && !adj_it->second.empty()) {
        layer_idx = *std::min_element(adj_it->second.begin(), adj_it->second.end());
        is_routing = true;
      }
    }
    EXTLayerRect ext_layer_rect;
    ext_layer_rect.set_real_ll(ids_violation.ll_x, ids_violation.ll_y);
    ext_layer_rect.set_real_ur(ids_violation.ur_x, ids_violation.ur_y);
    ext_layer_rect.set_layer_idx(layer_idx);
    Violation violation;
    violation.set_violation_type(GetViolationTypeByName()(ids_violation.violation_type));
    violation.set_violation_shape(ext_layer_rect);
    violation.set_is_routing(is_routing);
    if (!origin_is_routing && is_routing) {
      violation.set_origin_layer(layer_idx, false);
    }
    violation.set_violation_net_set(ids_violation.violation_net_set);
    violation.set_required_size(ids_violation.required_size);
    violation_list.push_back(violation);
  }
  return violation_list;
}

void RTInterface::flattenDRCEnvironment(const std::vector<std::pair<EXTLayerRect*, bool>>& env_shape_list,
                                        const std::map<int32_t, std::vector<std::pair<EXTLayerRect*, bool>>>& net_pin_shape_map,
                                        std::vector<ids::Shape>& ids_env_shape_list)
{
  ids_env_shape_list.clear();
  ids_env_shape_list.reserve(env_shape_list.size());
  for (const std::pair<EXTLayerRect*, bool>& env_shape : env_shape_list) {
    ids_env_shape_list.emplace_back(getIDSShape(-1, env_shape.first, env_shape.second));
  }
  for (auto& [net_idx, pin_shape_list] : net_pin_shape_map) {
    for (const std::pair<EXTLayerRect*, bool>& pin_shape : pin_shape_list) {
      ids_env_shape_list.emplace_back(getIDSShape(net_idx, pin_shape.first, pin_shape.second));
    }
  }
}

void RTInterface::appendIDSShapes(int32_t net_idx, Segment<LayerCoord>& segment, std::vector<ids::Shape>& shape_list)
{
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
    shape_list.emplace_back(getIDSShape(net_idx, LayerRect(net_shape), net_shape.get_is_routing()));
  }
}

ids::Shape RTInterface::getIDSShape(int32_t net_idx, LayerRect layer_rect, bool is_routing)
{
  ids::Shape ids_shape;
  ids_shape.net_idx = net_idx;
  ids_shape.ll_x = layer_rect.get_ll_x();
  ids_shape.ll_y = layer_rect.get_ll_y();
  ids_shape.ur_x = layer_rect.get_ur_x();
  ids_shape.ur_y = layer_rect.get_ur_y();
  ids_shape.layer_idx = layer_rect.get_layer_idx();
  ids_shape.is_routing = is_routing;
  return ids_shape;
}

ids::Shape RTInterface::getIDSShape(int32_t net_idx, const EXTLayerRect* fixed_rect, bool is_routing)
{
  if (fixed_rect == nullptr) {
    return {};
  }
  ids::Shape ids_shape = getIDSShape(net_idx, fixed_rect->getRealLayerRect(), is_routing);
  if (net_idx == -1) {
    if (const Obstacle* obs = RTDM.findObstacle(fixed_rect, is_routing); obs != nullptr) {
      if (obs->is_keepout_blockage()) {
        ids_shape.layer_idx = -1;
      } else if (obs->is_instance_obs()) {
        ids_shape.source_type = ids::Shape::SourceType::kInstanceObs;
      }
    }
  }
  return ids_shape;
}

#endif

#endif

// private

RTInterface* RTInterface::_rt_interface_instance = nullptr;

}  // namespace irt
