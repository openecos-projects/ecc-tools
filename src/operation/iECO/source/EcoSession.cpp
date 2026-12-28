// SPDX-License-Identifier: MulanPSL-2.0
#include "ieco/eco_session.hpp"

namespace ieco {

EcoSession::EcoSession()
    : bus_(std::make_unique<EventBus>()),
      design_(std::make_unique<DesignView>(*bus_)),
      timing_(std::make_unique<TimingView>(*design_, *bus_)),
      routing_(std::make_unique<RoutingView>(*design_, *timing_, *bus_)) {}

EcoSession::~EcoSession() {
  flushAllAndDetach();
}

void EcoSession::flushAllAndDetach() {
  if (routing_ && routing_->isAttached()) {
    routing_->detach();
  }
  if (timing_ && timing_->isAttached()) {
    timing_->detach();
  }
  if (design_ && design_->isAttached()) {
    if (design_->isSpeculativeNoPublish()) {
      design_->detach();
    } else {
      design_->flushAndDetach();
    }
  }
}

}  // namespace ieco
