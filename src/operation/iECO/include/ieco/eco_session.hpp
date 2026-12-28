// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <memory>

#include "ieco/design_view.hpp"
#include "ieco/event_bus.hpp"
#include "ieco/routing_view.hpp"
#include "ieco/timing_view.hpp"

namespace ieco {

/// Top-level Exclusive-Writer Coordinator for iECO.
/// Coordinates independent Attach/Flush-Detach lifecycles for:
///   1. idb_eco  (DesignView)
///   2. ista_inc (TimingView)
///   3. irt_inc  (RoutingView)
/// sharing one synchronous in-process EventBus.
class EcoSession {
 public:
  EcoSession();
  ~EcoSession();

  EcoSession(const EcoSession&) = delete;
  EcoSession& operator=(const EcoSession&) = delete;

  EventBus& eventBus() { return *bus_; }
  DesignView& design() { return *design_; }
  TimingView& timing() { return *timing_; }
  RoutingView& routing() { return *routing_; }

  const DesignView& design() const { return *design_; }
  const TimingView& timing() const { return *timing_; }
  const RoutingView& routing() const { return *routing_; }

  /// Enforce Exclusive Writer Protocol before handing iDB to GP / iCTS / iRT / DEF writer.
  void flushAllAndDetach();

 private:
  std::unique_ptr<EventBus> bus_;
  std::unique_ptr<DesignView> design_;
  std::unique_ptr<TimingView> timing_;
  std::unique_ptr<RoutingView> routing_;
};

}  // namespace ieco
