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
#include "RTDesignSource.hpp"

#include <utility>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>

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
  throw std::invalid_argument("ECC_RT_STOP_AFTER must be pa, basegr, gr, ta, dr_iter1, dr_middleclean_before, dr_middleclean_after, "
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
    case CheckpointStage::kPA: return "pa.ckpt";
    case CheckpointStage::kGR: return "gr.ckpt";
    case CheckpointStage::kTA: return "ta.ckpt";
    case CheckpointStage::kDR: return "dr.ckpt";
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

  explicit CheckpointIO(const std::filesystem::path& path)
      : _path(path), _stream(path, std::ios::binary), _buffer(1 << 20)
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

  [[noreturn]] void fail(const char* reason) const
  {
    throw std::runtime_error("Routing checkpoint " + _path.string() + ": " + reason);
  }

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

template <typename IO>
void checkpointHeader(IO& io, uint32_t stage, Database& db, const Config& config)
{
  uint64_t pin_count = 0;
  for (auto& net : db.get_net_list()) {
    pin_count += net.get_pin_list().size();
  }
  constexpr uint64_t magic = 0x54504b4354524345;
  constexpr uint32_t version = 1;
  constexpr int32_t kCheckpointMultiAPMode = 2;
  const auto& die = db.get_die().get_real_rect();
  if (io.value(magic) != magic || io.value(version) != version || io.value(stage) != stage
      || io.value(static_cast<uint64_t>(db.get_net_list().size())) != db.get_net_list().size() || io.value(pin_count) != pin_count
      || io.value(die.get_ll_x()) != die.get_ll_x() || io.value(die.get_ll_y()) != die.get_ll_y()
      || io.value(die.get_ur_x()) != die.get_ur_x() || io.value(die.get_ur_y()) != die.get_ur_y()
      || io.value(config.bottom_routing_layer_idx) != config.bottom_routing_layer_idx
      || io.value(config.top_routing_layer_idx) != config.top_routing_layer_idx
      || io.value(kCheckpointMultiAPMode) != kCheckpointMultiAPMode) {
    io.fail("stage, version, or design fingerprint mismatch");
  }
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
void checkpointDRPayload(IO& io, DRCheckpointStage stage, DRModelResult& result, Summary& summary, DRCheckpointMetadata& metadata,
                         DRMiddleCheckpoint* middle)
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
        checkpointVector(io, candidates, 40, checkpointAccessPoint<IO>);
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
  if (io.value(x_size) != x_size || io.value(y_size) != y_size || io.value(net_count) != net_count
      || io.value(tiered_reserve) != tiered_reserve || io.value(layer_balance) != layer_balance) {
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
    const auto has_state = [](const GRWireEdge& edge) {
      return std::bit_cast<uint64_t>(edge.reserved_supply) != 0 || std::bit_cast<uint64_t>(edge.routing_demand) != 0;
    };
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

  const auto has_coord = [&](const PlanarCoord& coord) {
    return coord.get_x() >= 0 && coord.get_x() < x_size && coord.get_y() >= 0 && coord.get_y() < y_size;
  };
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

}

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

RTInterface::~RTInterface() = default;

void RTInterface::setDesignSource(std::shared_ptr<RTDesignSource> source)
{
  _design_source = std::move(source);
}



void RTInterface::initRT(std::map<std::string, std::any> config_map)
{
  _early_route_congestion = {};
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
  _rt_initialized = true;

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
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
  _topo_initialized = true;
  RTGP.init();

  EarlyRouter::initInst();
  _early_route_congestion = {};
  _early_route_congestion = RTER.route(std::move(config_map));
  EarlyRouter::destroyInst();

  RTTB.destroy();
  _topo_initialized = false;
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

void RTInterface::saveDRCheckpoint(const std::filesystem::path& directory, DRCheckpointStage stage, DRModelResult& result,
                                   DRCheckpointMetadata metadata, DRMiddleCheckpoint* middle)
{
  auto& db = RTDM.getDatabase();
  saveCheckpoint(directory / checkpointName(stage), [&](auto& io) {
    checkpointHeader(io, static_cast<uint32_t>(stage), db, RTDM.getConfig());
    checkpointDRPayload(io, stage, result, db.get_summary(), metadata, middle);
  });
}

DRCheckpointMetadata RTInterface::loadDRCheckpoint(const std::filesystem::path& directory, DRCheckpointStage stage, DRModelResult& result,
                                                     DRMiddleCheckpoint* middle)
{
  auto& db = RTDM.getDatabase();
  CheckpointIO<true> io(directory / checkpointName(stage));
  checkpointHeader(io, static_cast<uint32_t>(stage), db, RTDM.getConfig());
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
  if (ecc::replay::enabled()) {
    ecc::replay::sample("routing_start", "run routing", nlohmann::json::object(), "patch", "analysis_state");
  }
  Config& config = RTDM.getConfig();
  config.stop_after_stage = readRoutingStageStop();
  const char* directory = std::getenv("ECC_RT_CHECKPOINT_DIR");
  const std::filesystem::path checkpoint_dir(directory ? directory : "");
  const char* resume_env = std::getenv("ECC_RT_RESUME_FROM");
  std::string resume = resume_env ? resume_env : "";
  std::ranges::transform(resume, resume.begin(), [](unsigned char c) { return std::tolower(c); });
  const auto start = std::ranges::find(kRoutingStages, resume, &RoutingStage::resume_from) - kRoutingStages.begin();
  const auto stop = config.stop_after_stage.empty()
                        ? kEnd
                        : std::ranges::find(kRoutingStages, config.stop_after_stage, &RoutingStage::stop_after) - kRoutingStages.begin();
  const bool resume_refinement = start == kGlobalRoute;
  const bool stop_after_basegr = stop == kBaseGR;
  const bool stop_mid_dr = kDRIter1 <= stop && stop < kDRDone;
  const bool resume_mid_dr = kDRIter1 < start && start <= kDRDone;
  const bool save_mid_dr = readDRCheckpointEnabled();
  if (!resume.empty() && (checkpoint_dir.empty() || start == kEnd)) {
    throw std::invalid_argument(
        "ECC_RT_RESUME_FROM requires ECC_RT_CHECKPOINT_DIR and a stage of gr, gr_refine, ta, dr, dr_iter2, dr_middleclean, "
        "dr_middleclean_after, dr_prerepair, dr_finalclean, dr_residual, dr_postclean, or so");
  }
  if ((stop_after_basegr || stop_mid_dr) && checkpoint_dir.empty()) {
    throw std::invalid_argument("ECC_RT_STOP_AFTER=" + config.stop_after_stage + " requires ECC_RT_CHECKPOINT_DIR");
  }
  if (stop < start) {
    throw std::invalid_argument("ECC_RT_STOP_AFTER precedes ECC_RT_RESUME_FROM");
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

  RTTB.init();
  _topo_initialized = true;
  RTGP.init();
  _drc_engine_initialized = true;
  RTDE.init();
  const auto destroy_stage_services = [&] {
    if (needs_topology) {
      RTTB.destroy();
    }
    RTGP.destroy();
    RTDE.destroy();
  };

  // Restore checkpoint violations after DRC initialization clears the violation tree.
  try {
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
  } catch (...) {
    destroy_stage_services();
    throw;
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
      completed = RTGR.route(checkpoint_dir, resume_refinement, stop_after_basegr);
    } catch (...) {
      GlobalRouter::destroyInst();
      destroy_stage_services();
      throw;
    }
    GlobalRouter::destroyInst();
    RTUTIL.releaseMemory("GlobalRouter");
    if (completed && !stop_after_basegr) {
      save(CheckpointStage::kGR);
    }
  }
  if (completed && start <= kTrackAssign && stop >= kTrackAssign) {
    TARouter::initInst();
    RTTR.route();
    RTDM.getDatabase().get_summary().ta_measured = true;
    TARouter::destroyInst();
    RTUTIL.releaseMemory("TARouter");
    save(CheckpointStage::kTA);
  }
  if (completed && start <= kDRDone && stop >= kDRIter1) {
    DetailedRouter::initInst();
    try {
      completed = RTDR.route({checkpoint_dir, resume_mid_dr ? kRoutingStages[start - 1].dr_checkpoint : DRCheckpointStage::kNone,
                              stop_mid_dr ? kRoutingStages[stop].dr_checkpoint : DRCheckpointStage::kNone, save_mid_dr});
    } catch (...) {
      DetailedRouter::destroyInst();
      destroy_stage_services();
      throw;
    }
    DetailedRouter::destroyInst();
    RTUTIL.releaseMemory("DetailedRouter");
    if (completed && !stop_mid_dr) {
      save(CheckpointStage::kDR);
    }
  }
  if (completed && stop >= kDRDone) {
    RTDM.releaseAfterDR();
  }
  if (completed && stop != kEnd) {
    RTLOG.info(Loc::current(), "Diagnostic stop after ", kRoutingStages[stop].diagnostic_name, " (ECC_RT_STOP_AFTER=", config.stop_after_stage, ")");
  }
  if (completed && stop == kEnd) {
    SpacingOptimizer::initInst();
    RTSO.optimize();
    SpacingOptimizer::destroyInst();
    RTUTIL.releaseMemory("SpacingOptimizer");
    ViolationReporter::initInst();
    RTVR.report();
    RTDM.getDatabase().get_summary().vr_measured = true;
    ViolationReporter::destroyInst();
  }

  RTTB.destroy();
  _topo_initialized = false;
  RTGP.destroy();
  RTDE.destroy();
  _drc_engine_initialized = false;

  RTLOG.info(Loc::current(), completed ? "Completed" : "Stopped early", monitor.getStatsInfo());
  if (!completed) {
    destroyRT(false);
  }
  return completed;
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

const Summary& RTInterface::summary() const
{
  return RTDM.getDatabase().get_summary();
}

void RTInterface::destroyRT()
{
  destroyRT(true);
}

void RTInterface::abortRT()
{
  _early_route_congestion = {};
  // runRT owns these short-lived workers between their init/destroy pairs.
  // An exception skips the pair's trailing destroy call, so release them
  // before the persistent DataManager is torn down.
  PinAccessor::destroyInst();
  GlobalRouter::destroyInst();
  TARouter::destroyInst();
  DetailedRouter::destroyInst();
  ViolationReporter::destroyInst();
  EarlyRouter::destroyInst();
  // RTDE may fail while iDRC is still only partially initialized, so do not
  // rely on _idrc_initialized as the cleanup gate.
  if (_drc_engine_initialized || _idrc_initialized) {
    abortIDRC();
  }
  _drc_engine_initialized = false;
  if (_topo_initialized) {
    RTTB.destroy();
  }
  _topo_initialized = false;

  if (_rt_initialized) {
    RTGP.destroy();
    destroyRT(false);
    return;
  }

  // initRT can fail before publishing _rt_initialized.  Static destruction
  // is null-safe and releases the partially created persistent modules.
  GDSPlotter::destroyInst();
  DRCEngine::destroyInst();
  TOPOBuilder::destroyInst();
  DataManager::destroyInst();
  Logger::destroyInst();
}

void RTInterface::destroyRT(bool write_result)
{
  if (!DataManager::hasInst()) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  GDSPlotter::destroyInst();
  DRCEngine::destroyInst();
  TOPOBuilder::destroyInst();
  if (write_result) {
    RTDM.output();
  }
  DataManager::destroyInst();
  RTUTIL.releaseMemory("DataManager");
  _rt_initialized = false;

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






void RTInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
  wrapDatabase();
}

void RTInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  /////////////////////////////////////////////
  RTDM.getConfig().temp_directory_path = RTUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./rt_temp_directory");
  RTDM.getConfig().thread_number = RTUTIL.getConfigValue<int32_t>(config_map, "-thread_number", 128);
  omp_set_num_threads(std::max(RTDM.getConfig().thread_number, 1));
  RTDM.getConfig().bottom_routing_layer = RTUTIL.getConfigValue<std::string>(config_map, "-bottom_routing_layer", "");
  RTDM.getConfig().top_routing_layer = RTUTIL.getConfigValue<std::string>(config_map, "-top_routing_layer", "");
  RTDM.getConfig().output_inter_result = RTUTIL.getConfigValue<int32_t>(config_map, "-output_inter_result", 0);
  /////////////////////////////////////////////
}

void RTInterface::wrapDatabase()
{
  if (!_design_source) {
    throw std::logic_error("iRT requires an EccDB design source");
  }
  _design_source->wrapDatabase(RTDM.getDatabase(), RTDM.getConfig());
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

void RTInterface::output()
{
  outputTrackGrid();
  outputGCellGrid();
  outputNetList();
}

void RTInterface::outputTrackGrid()
{
  _design_source->outputTrackGrid(RTDM.getDatabase());
}

void RTInterface::outputGCellGrid()
{
  _design_source->outputGCellGrid(RTDM.getDatabase());
}

void RTInterface::outputNetList(bool release_routes)
{
  _design_source->outputNetList(RTDM);
}

void RTInterface::initIDRC()
{
  std::string temp_directory_path = RTDM.getConfig().temp_directory_path;
  int32_t thread_number = RTDM.getConfig().thread_number;

  std::map<std::string, std::any> config_map;
  config_map.insert({"-temp_directory_path", RTUTIL.getString(temp_directory_path, "other_tools/idrc/")});
  config_map.insert({"-thread_number", thread_number});
  DRCI.initDRC(config_map, true);
  _idrc_initialized = true;
}

void RTInterface::destroyIDRC()
{
  if (!_idrc_initialized) {
    return;
  }
  DRCI.destroyDRC();
  _idrc_initialized = false;
}

void RTInterface::abortIDRC()
{
  DRCI.abortDRC();
  _idrc_initialized = false;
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
  std::vector<Violation> violation_list;
  for (ids::Violation& ids_violation : ids_violation_list) {
    EXTLayerRect ext_layer_rect;
    ext_layer_rect.set_real_ll(ids_violation.ll_x, ids_violation.ll_y);
    ext_layer_rect.set_real_ur(ids_violation.ur_x, ids_violation.ur_y);
    ext_layer_rect.set_layer_idx(ids_violation.layer_idx);
    Violation violation;
    violation.set_violation_type(GetViolationTypeByName()(ids_violation.violation_type));
    violation.set_violation_shape(ext_layer_rect);
    violation.set_is_routing(ids_violation.is_routing);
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
    ids_env_shape_list.emplace_back(getIDSShape(-1, env_shape.first->getRealLayerRect(), env_shape.second));
  }
  for (auto& [net_idx, pin_shape_list] : net_pin_shape_map) {
    for (const std::pair<EXTLayerRect*, bool>& pin_shape : pin_shape_list) {
      ids_env_shape_list.emplace_back(getIDSShape(net_idx, pin_shape.first->getRealLayerRect(), pin_shape.second));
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



// private

RTInterface* RTInterface::_rt_interface_instance = nullptr;

}  // namespace irt
