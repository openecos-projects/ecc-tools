// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ieco/routing_view.hpp"
#include "ieco/types.hpp"

namespace irt {
class Net;
struct GRPin;
struct GRTree;
}  // namespace irt

namespace ieco {

class DesignView;
class TimingView;
class ExactEgrAdapter;

/// Thin adapter driving real iRT (PinAccessor + GlobalRouter + GRGridGraph + RTDM)
/// directly in memory for iECO Post-GR optimization and direct TA -> DR -> SO handoff.
class IrtIncNativeAdapter {
 public:
  IrtIncNativeAdapter(DesignView& design, TimingView& timing);
  ~IrtIncNativeAdapter();

  IrtIncNativeAdapter(const IrtIncNativeAdapter&) = delete;
  IrtIncNativeAdapter& operator=(const IrtIncNativeAdapter&) = delete;

  bool attach(const RoutingConfig& cfg);
  bool handoffToDetailedRouter(bool run_detailed_route);
  void detach();
  bool isAttached() const { return attached_; }
  bool isUsingExactEgr() const { return attached_ && exact_egr_ != nullptr; }
  DetailedRouteSummary lastDetailedRouteSummary() const { return last_dr_summary_; }

  void markDirtyNet(NetId net);
  uint32_t dirtyNetCount() const;
  const std::unordered_set<NetId>& dirtyNets() const;
  void setSkipTimingRcExtract(bool skip);
  bool skipTimingRcExtract() const;
  std::vector<NetId> lastTouchedNets() const;
  uint32_t updateDirtyNets(uint32_t max_overflow_iters,
                           std::vector<NetId>* touched_nets_out = nullptr);

  RouteSnapshot snapshotRoutes(std::span<const NetId> nets);
  bool restoreRoutes(const RouteSnapshot& snapshot,
                     std::vector<NetId>* touched_nets_out = nullptr);
  void releaseSnapshot(const RouteSnapshot& snapshot);
  uint32_t activeSnapshotCount() const;

  RouteTree3D netRouteTree(NetId net) const;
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
  RoutingConfig cfg_{};
  bool attached_ = false;
  bool skip_timing_rc_extract_ = false;
  DetailedRouteSummary last_dr_summary_{};
  std::unordered_set<NetId> dirty_nets_;
  std::vector<NetId> last_touched_nets_;
  std::unique_ptr<ExactEgrAdapter> exact_egr_;
  Impl* impl_ = nullptr;
};

}  // namespace ieco
