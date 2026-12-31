// SPDX-License-Identifier: MulanPSL-2.0
#include "ieco/event_bus.hpp"

#include <algorithm>

namespace ieco {

void EventBus::subscribe(DesignEventListener* listener) {
  if (!listener) return;
  if (std::find(listeners_.begin(), listeners_.end(), listener) == listeners_.end()) {
    listeners_.push_back(listener);
  }
}

void EventBus::unsubscribe(DesignEventListener* listener) {
  listeners_.erase(std::remove(listeners_.begin(), listeners_.end(), listener), listeners_.end());
}

void EventBus::emitMasterChanged(InstId inst, MasterId old_master, MasterId new_master) {
  if (paused()) return;
  for (auto* l : listeners_) l->onMasterChanged(inst, old_master, new_master);
}

void EventBus::emitInstMoved(InstId inst, PointDbu old_loc, Orient old_orient,
                             PointDbu new_loc, Orient new_orient) {
  if (paused()) return;
  for (auto* l : listeners_) l->onInstMoved(inst, old_loc, old_orient, new_loc, new_orient);
}

void EventBus::emitInstCreated(InstId inst, MasterId master) {
  if (paused()) return;
  for (auto* l : listeners_) l->onInstCreated(inst, master);
}

void EventBus::emitInstDestroyed(InstId inst) {
  if (paused()) return;
  for (auto* l : listeners_) l->onInstDestroyed(inst);
}

void EventBus::emitPinConnected(PinId pin, NetId net) {
  if (paused()) return;
  for (auto* l : listeners_) l->onPinConnected(pin, net);
}

void EventBus::emitPinDisconnected(PinId pin, NetId net) {
  if (paused()) return;
  for (auto* l : listeners_) l->onPinDisconnected(pin, net);
}

void EventBus::emitNetCreated(NetId net) {
  if (paused()) return;
  for (auto* l : listeners_) l->onNetCreated(net);
}

void EventBus::emitNetDestroyed(NetId net) {
  if (paused()) return;
  for (auto* l : listeners_) l->onNetDestroyed(net);
}

void EventBus::emitNetPinOrderRestored(NetId net) {
  if (paused()) return;
  for (auto* l : listeners_) l->onNetPinOrderRestored(net);
}

void EventBus::emitFullResync() {
  if (paused()) return;
  // A timing backend can detach and unsubscribe during its resync callback.
  const auto listeners = listeners_;
  for (auto* listener : listeners) {
    if (std::ranges::find(listeners_, listener) != listeners_.end()) listener->onFullResync();
  }
}

}  // namespace ieco
