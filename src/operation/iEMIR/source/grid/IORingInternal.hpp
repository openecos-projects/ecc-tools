// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "IORingBuilder.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace iemir::io_detail {

inline constexpr double kPiOver4 = 0.78539816339744830962;
inline constexpr std::size_t kInvalidNode = std::numeric_limits<std::size_t>::max();
inline constexpr std::size_t kNoCorePort = std::numeric_limits<std::size_t>::max();

enum class LocalSide : uint8_t
{
  kLeft = 0,
  kRight = 1,
  kBottom = 2,
  kTop = 3,
};

LocalSide oppositeSide(LocalSide side);
bool isSideAdjacent(LocalSide a, LocalSide b);
bool findAdjacentSidePair(const std::vector<LocalSide>& sides, LocalSide& out_a, LocalSide& out_b);

int32_t narrowToInt32(int64_t value, const char* context);
Point roundPointD(PointD pt);
PointD inverseTransformLocalPointD(PointD chip_pt, const PlacedIOInstance& inst);

struct Box2x64
{
  int64_t min_x = 0;
  int64_t min_y = 0;
  int64_t max_x = 0;
  int64_t max_y = 0;
};

Box2x64 rectToBox2x64(const Rect& r);
Box2x64 wireSegmentBox2x64(const WireSegment& seg);

bool rectsOverlapPositiveArea(const Rect& a, const Rect& b);
bool rectsOverlapOrTouch(const Rect& a, const Rect& b);
bool rectContainsPoint(const Rect& box, Point pt);
bool rectStrictlyContainsPoint(const Rect& box, Point pt);
bool isRectOnRingFace(const Rect& box, int32_t width, int32_t height, bool vertical_ring_axis);

struct WireRectOverlap
{
  Point midpoint;
  double transverse_width_dbu = 0.0;
};

bool wireOverlapsRect(const WireSegment& seg, const Rect& chip_rect, WireRectOverlap* out = nullptr);
bool viaSideOverlapsRect(const PhysicalVia& via, bool is_top, const Rect& chip_rect,
                         std::vector<detail::Box64>& scratch_boxes, double* out_contact_width = nullptr);

struct BoundaryInterval
{
  LocalSide side = LocalSide::kLeft;
  int32_t layer_id = -1;
  std::string layer_name;
  int32_t lo = 0;  // Local Y for Left/Right, local X for Bottom/Top.
  int32_t hi = 0;
};

struct CorePortModel
{
  LocalSide face = LocalSide::kTop;
  double width_dbu = 0.0;
  double near_dist_dbu = 0.0;
  Point local_anchor;
};

struct MasterPinModel
{
  std::string pin_name;
  NetType pin_type = NetType::kPower;
  std::vector<LocalPinRect> rects;
  std::vector<BoundaryInterval> boundary_intervals;
  std::array<bool, 4> has_side_port{false, false, false, false};
  int32_t primary_layer_id = -1;
  std::string primary_layer_name;
  double ring_center_y = 0.0;
  double ring_center_x = 0.0;
  bool vertical_ring_axis = false;
  std::vector<CorePortModel> core_ports;
  // Parallel to `rects`: index into `core_ports`, or `kNoCorePort`.
  std::vector<std::size_t> rect_core_port_idx;
};

struct MasterModel
{
  std::string master_name;
  int32_t width = 0;
  int32_t height = 0;
  bool master_vertical_ring_axis = false;
  std::map<std::string, MasterPinModel> pins;
};

struct PinSeam
{
  std::size_t inst_a = 0;
  std::size_t term_a = 0;
  LocalSide side_a = LocalSide::kLeft;
  double ov_local_lo_a = 0.0;
  double ov_local_hi_a = 0.0;

  std::size_t inst_b = 0;
  std::size_t term_b = 0;
  LocalSide side_b = LocalSide::kLeft;
  double ov_local_lo_b = 0.0;
  double ov_local_hi_b = 0.0;

  int32_t layer_id = -1;
  std::string layer_name;
  bool is_vertical = true;
  int64_t coord = 0;
  int64_t ov_lo = 0;
  int64_t ov_hi = 0;
};

struct PlacedTerminal
{
  std::size_t id = 0;
  std::size_t inst_idx = 0;
  std::string pin_name;
  const MasterPinModel* master_pin = nullptr;
  std::string explicit_net;
  std::string resolved_net;
};

struct SpacerLane
{
  int32_t layer_id = -1;
  double local_lo = 0.0;
  double local_hi = 0.0;
};

MasterModel buildMasterModel(const std::string& master_name, IOMasterRole role, int32_t width, int32_t height,
                             const std::vector<LocalPinRect>& raw_rects);

void localSideToChipFace(LocalSide side, const PlacedIOInstance& inst, int32_t local_lo, int32_t local_hi,
                         bool& out_is_vertical, int64_t& out_coord, int& out_normal_sign, int64_t& out_lo,
                         int64_t& out_hi);

std::pair<double, double> chipOverlapToLocalInterval(const PlacedIOInstance& inst, LocalSide side, bool is_vertical,
                                                     int64_t coord, int64_t ov_lo, int64_t ov_hi);

double distanceFromSharedCorner(LocalSide side, double local_mid, int32_t width, int32_t height, LocalSide other_side);

// Pairs opposing-face spacer seams strictly on same layer with positive local interval overlap.
std::vector<std::pair<std::size_t, std::size_t>> pairSpacerLanes(const std::vector<SpacerLane>& side_a,
                                                                 const std::vector<SpacerLane>& side_b);

}  // namespace iemir::io_detail

namespace iemir {

struct IORingBuilder::Impl
{
  const Design& design;
  std::map<std::string, io_detail::MasterModel> masters;
  std::vector<const io_detail::MasterModel*> inst_masters;
  std::vector<Rect> inst_bboxes;
  std::vector<io_detail::PlacedTerminal> terminals;
  std::map<std::pair<std::size_t, std::string>, std::size_t> inst_pin_to_terminal;
  std::vector<io_detail::PinSeam> seams;
  std::vector<std::array<std::vector<std::size_t>, 4>> abutting_neighbors;
  std::unordered_set<uint64_t> managed_instances;
  std::unordered_map<std::string, NetType> net_types;
  bool has_corners = false;

  explicit Impl(const Design& d) : design(d) {}

  // Defined in IORingTopology.cpp
  void buildTopology();
  void validateCrossNetOverlaps() const;
  void validatePlocCrossNetShorts(const std::vector<PowerSource>& sources) const;
  void validateRingContinuity() const;

  // Defined in IORingBuilder.cpp
  void assembleNet(const PhysicalNet& net, const Technology& technology, double temperature_c,
                   IOGridContext& context) const;
};

}  // namespace iemir
