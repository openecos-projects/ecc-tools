// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace ieco {

using InstId = uint32_t;
using NetId = uint32_t;
using PinId = uint32_t;
using MasterId = uint32_t;
using RowId = uint32_t;
using CornerId = uint8_t;

inline constexpr uint32_t kInvalidId = std::numeric_limits<uint32_t>::max();
inline constexpr CornerId kMaxCorner = 0;  // typ / slow (Setup)
inline constexpr CornerId kMinCorner = 1;  // min / fast (Hold)

struct PointDbu {
  int32_t x = 0;
  int32_t y = 0;
  bool operator==(const PointDbu& o) const { return x == o.x && y == o.y; }
  bool operator!=(const PointDbu& o) const { return !(*this == o); }
};

struct SizeDbu {
  int32_t w = 0;
  int32_t h = 0;
  int64_t area() const { return static_cast<int64_t>(w) * static_cast<int64_t>(h); }
  bool operator==(const SizeDbu& o) const { return w == o.w && h == o.h; }
  bool operator!=(const SizeDbu& o) const { return !(*this == o); }
};

struct BoxDbu {
  int32_t xl = 0;
  int32_t yl = 0;
  int32_t xh = 0;
  int32_t yh = 0;
  int32_t width() const { return xh - xl; }
  int32_t height() const { return yh - yl; }
  int64_t area() const { return static_cast<int64_t>(width()) * static_cast<int64_t>(height()); }
  bool valid() const { return xh > xl && yh > yl; }
  bool operator==(const BoxDbu& o) const {
    return xl == o.xl && yl == o.yl && xh == o.xh && yh == o.yh;
  }
  bool operator!=(const BoxDbu& o) const { return !(*this == o); }
};

struct HaloDbu {
  int32_t left = 0;
  int32_t bottom = 0;
  int32_t right = 0;
  int32_t top = 0;
  bool valid() const { return left > 0 || bottom > 0 || right > 0 || top > 0; }
};

enum class Orient : uint8_t {
  kNone = 0,
  kN,
  kS,
  kW,
  kE,
  kFN,
  kFS,
  kFW,
  kFE,
};

inline bool isRightAngleOrient(Orient o) {
  return o == Orient::kW || o == Orient::kE || o == Orient::kFW || o == Orient::kFE;
}

enum class PlacementStatus : uint8_t {
  kUnplaced = 0,
  kPlaced,
  kFixed,
  kCover,
};

enum class PinDir : uint8_t {
  kUnknown = 0,
  kInput,
  kOutput,
  kInout,
};

enum class MasterClass : uint8_t {
  kUnknown = 0,
  kCore,
  kCoreFiller,
  kCoreWelltap,
  kEndcap,
  kBlock,
  kPad,
  kCover,
  kRing,
};

struct RowInfo {
  RowId id = kInvalidId;
  int32_t origin_x = 0;
  int32_t origin_y = 0;
  int32_t site_count = 0;
  int32_t site_w = 0;
  int32_t site_h = 0;
  int32_t step_x = 0;
  Orient orient = Orient::kN;
  std::string site_name;
  bool horizontal = true;
};

struct RoutingLayerInfo {
  int32_t layer_index = 0;  // 0-based routing layer index (M1=0, M2=1, ...)
  std::string name;
  bool is_horizontal = true;
  int32_t width_dbu = 0;
  int32_t pitch_x_dbu = 0;
  int32_t pitch_y_dbu = 0;
  double res_per_sq_ohm = 0.0;       // LEF RESISTANCE RPERSQ (Ohm/sq)
  double area_cap_pf_per_um2 = 0.0;  // LEF CAPACITANCE CPERSQDIST (pF/um^2)
  double edge_cap_pf_per_um = 0.0;   // LEF EDGECAPACITANCE (pF/um)
  double res_ohm_per_m = 0.0;        // Derived SI Ohm/m at default width
  double cap_f_per_m = 0.0;          // Derived SI F/m at default width
  double via_res_ohm = 5.0;          // Default via resistance to next layer (Ohm)
};

enum class CornerMode : uint8_t {
  kLate = 0,   // Setup (max)
  kEarly = 1,  // Hold (min)
};

enum class RiseFall : uint8_t {
  kRise = 0,
  kFall = 1,
};

struct PlacementCsrSnapshot {
  std::vector<float> node_x;
  std::vector<float> node_y;
  std::vector<float> node_size_x;
  std::vector<float> node_size_y;
  std::vector<int32_t> flat_net2pin_map;
  std::vector<int32_t> flat_net2pin_start_map;
  std::vector<int32_t> pin2net_map;
  std::vector<int32_t> pin2node_map;
  std::vector<float> pin_offset_x;
  std::vector<float> pin_offset_y;
  std::vector<InstId> node_to_inst_id;
  std::vector<NetId> net_index_to_net_id;
  uint32_t num_movable_nodes = 0;
  uint32_t num_terminal_nodes = 0;
  uint32_t num_terminal_nis = 0;
};

}  // namespace ieco
