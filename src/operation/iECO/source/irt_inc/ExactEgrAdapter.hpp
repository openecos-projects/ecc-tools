// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <span>
#include <unordered_set>

#include "ieco/routing_view.hpp"
#include "ieco/types.hpp"

namespace ieco {

class DesignView;
class TimingView;

/// Fast 3D incremental global routing adapter backed by iRT's ExactEgrSession.
/// Avoids multi-iteration PinAccessor while preserving 3D layer-assigned routes,
/// incremental ECO rerouting, local overflow repair, and bit-exact rollback.
class ExactEgrAdapter {
 public:
  ExactEgrAdapter(DesignView& design, TimingView& timing);
  ~ExactEgrAdapter();

  ExactEgrAdapter(const ExactEgrAdapter&) = delete;
  ExactEgrAdapter& operator=(const ExactEgrAdapter&) = delete;

  bool attach(const RoutingConfig& cfg);
  bool handoffToDetailedRouter(bool run_detailed_route);
  void detach();
  bool isAttached() const { return attached_; }

  void markDirtyNet(NetId net);
  uint32_t dirtyNetCount() const { return static_cast<uint32_t>(dirty_nets_.size()); }
  const std::unordered_set<NetId>& dirtyNets() const { return dirty_nets_; }
  uint32_t updateDirtyNets(uint32_t max_overflow_iters);

  RouteSnapshot snapshotRoutes(std::span<const NetId> nets);
  bool restoreRoutes(const RouteSnapshot& snapshot);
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
  std::unordered_set<NetId> dirty_nets_;
  Impl* impl_ = nullptr;
};

}  // namespace ieco
