// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "ieco/timing_view.hpp"
#include "ieco/types.hpp"

namespace ieco {

class DesignView;
class EventBus;

struct RouteSegment3D {
  int32_t x1 = 0, y1 = 0, layer1 = 0;
  int32_t x2 = 0, y2 = 0, layer2 = 0;
};

struct RouteTree3D {
  NetId net = kInvalidId;
  std::vector<RouteSegment3D> segments;
  bool valid() const { return !segments.empty(); }
};

struct RouteSnapshot {
  uint64_t snapshot_id = 0;
  std::vector<RouteTree3D> saved_trees;
};

struct DetailedRouteSummary {
  bool measured = false;
  uint64_t within_net_violations = 0;
  uint64_t among_net_violations = 0;
  uint64_t total_violations = 0;
  uint64_t total_vias = 0;
  uint64_t total_patches = 0;
  double total_wirelength_um = 0.0;
};

struct RoutingConfig {
  int32_t gcell_pitch_dbu = 0;       // 0 => auto-derived from row height / layer pitch
  uint32_t default_track_supply = 8; // Fallback tracks per GCell edge if LEF pitch is absent
  uint32_t max_overflow_iters = 10;  // Hard overflow rip-up/reroute cap (59278a577d)
  int32_t bottom_layer = 0;
  int32_t top_layer = -1;            // < 0 => all available routing layers
  double via_cost = 1.5;
  double congestion_penalty = 8.0;
  bool route_clock_nets = false;
  std::vector<LayerRcEntry> late_layer_rc_override;
  std::vector<LayerRcEntry> early_layer_rc_override;
  // When non-empty, irt_inc drives real iRT (PinAccessor + GlobalRouter + GRGridGraph)
  // and supports direct memory-resident handoff into TA -> DR -> SO.
  std::string rt_config_file;
  std::map<std::string, std::string> rt_overrides;
  // When true, use iRT's fast 3D incremental ExactEgrSession instead of PinAccessor + GlobalRouter.
  bool use_exact_egr = false;
  // When true, attachFromGlobalRoute / updateDirtyNets / restoreRoutes skip writing
  // 1D per-layer RC into TimingView so an external parasitic model (e.g. 3D CapTable)
  // retains exclusive ownership of TimingView RC and refreshes via lastTouchedNets().
  bool skip_timing_rc_extract = false;
  // Skip 3D global routing of unbuffered non-clock signal nets whose alive pin count exceeds
  // this threshold (0 = disabled). Nets at or below the threshold are routed identically;
  // once high-fanout synthesis splits a broadcast net into smaller subnets, incremental
  // dirty-net updates automatically route every resulting subnet.
  uint32_t max_routable_signal_fanout = 4096;
};

/// Single-net 3D-segment RC extraction helper shared by placement Steiner RC
/// estimation (Wave 2) and resident incremental 3D GR (Wave 3).
/// Converts a 3D RouteTree3D into a pin-anchored NetRcTree using either the
/// caller-provided per-layer RC table or DesignView's LEF routing-layer defaults.
NetRcTree extractNetRcFromSegments(const DesignView& design, const RouteTree3D& tree,
                                   std::span<const LayerRcEntry> layer_rc_override = {});

/// Public facade over iECO's irt_inc sub-module (resident incremental 3D GR).
/// Lifecycle: created/attached ONLY after initial 3D GR, torn down / handed off before DR.
class RoutingView {
 public:
  RoutingView(DesignView& design, TimingView& timing, EventBus& bus);
  ~RoutingView();

  RoutingView(const RoutingView&) = delete;
  RoutingView& operator=(const RoutingView&) = delete;

  // --- Lifecycle ---
  bool attachFromGlobalRoute(const RoutingConfig& cfg = {});
  bool handoffToDetailedRouter(bool run_detailed_route = false);
  void detach();
  bool isAttached() const;
  bool isUsingNativeIrt() const;
  bool isUsingExactEgr() const;
  DetailedRouteSummary lastDetailedRouteSummary() const;

  // --- Incremental Dirty-Net Routing ---
  void markDirtyNet(NetId net);
  uint32_t dirtyNetCount() const;
  /// Pending route invalidations, including incident clock nets when enabled.
  std::vector<NetId> dirtyNets() const;
  /// Control whether RoutingView automatically writes 1D RC into TimingView on
  /// attachFromGlobalRoute / updateDirtyNets / restoreRoutes. Dead/invalid nets
  /// still clear stale TimingView parasitics regardless of this setting.
  void setSkipTimingRcExtract(bool skip);
  bool skipTimingRcExtract() const;
  /// Sorted, deduplicated NetIds whose route trees were updated, rerouted
  /// (including collateral overflow rip-up nets), restored, or cleared by the
  /// most recent updateDirtyNets() or restoreRoutes() call.
  std::vector<NetId> lastTouchedNets() const;
  uint32_t updateDirtyNets(uint32_t max_overflow_iters = 10,
                           std::vector<NetId>* touched_nets_out = nullptr);

  // --- Trial Rollback ---
  RouteSnapshot snapshotRoutes(std::span<const NetId> nets) const;
  bool restoreRoutes(const RouteSnapshot& snapshot,
                     std::vector<NetId>* touched_nets_out = nullptr);
  void releaseSnapshot(const RouteSnapshot& snapshot);
  uint32_t activeSnapshotCount() const;

  // --- Query & Parasitic Extraction ---
  RouteTree3D netRouteTree(NetId net) const;
  /// Read-only candidate 3D trial route on the live congestion grid without mutating grid demand.
  /// Supported by ExactEgr; other backends return the current cached route tree.
  RouteTree3D trialRouteNet(NetId net) const;
  bool extractNetRcToTiming(NetId net);
  float congestionOverflowAt(PointDbu loc) const;
  double totalOverflow() const;
  int64_t totalWirelengthDbu() const;
  uint64_t edgeDemandChecksum() const;
  uint32_t gridSizeX() const;
  uint32_t gridSizeY() const;
  uint32_t numRoutingLayers() const;
  uint32_t routedNetSlotCount() const;

 private:
  struct Impl;
  DesignView& design_;
  TimingView& timing_;
  EventBus& bus_;
  Impl* impl_ = nullptr;
};

}  // namespace ieco
