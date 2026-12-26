// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <vector>

#include "ieco/types.hpp"

namespace ieco {

/// Observer interface for synchronous in-process notifications inside iECO.
/// Listeners (ista_inc, irt_inc, external parasitic guards) receive exact
/// topology and geometry delta notifications including orientation changes on undo.
class DesignEventListener {
 public:
  virtual ~DesignEventListener() = default;

  virtual void onMasterChanged(InstId /*inst*/, MasterId /*old_master*/, MasterId /*new_master*/) {}
  virtual void onInstMoved(InstId /*inst*/, PointDbu /*old_loc*/, Orient /*old_orient*/,
                           PointDbu /*new_loc*/, Orient /*new_orient*/) {}
  virtual void onInstCreated(InstId /*inst*/, MasterId /*master*/) {}
  virtual void onInstDestroyed(InstId /*inst*/) {}
  virtual void onPinConnected(PinId /*pin*/, NetId /*net*/) {}
  virtual void onPinDisconnected(PinId /*pin*/, NetId /*net*/) {}
  virtual void onNetCreated(NetId /*net*/) {}
  virtual void onNetDestroyed(NetId /*net*/) {}
  virtual void onNetPinOrderRestored(NetId /*net*/) {}
  virtual void onFullResync() {}
};

/// In-process event dispatcher owned by EcoSession.
class EventBus {
 public:
  void subscribe(DesignEventListener* listener);
  void unsubscribe(DesignEventListener* listener);

  void pause() { ++pause_depth_; }
  void resume() {
    if (pause_depth_ > 0) --pause_depth_;
  }
  bool paused() const { return pause_depth_ > 0; }

  void emitMasterChanged(InstId inst, MasterId old_master, MasterId new_master);
  void emitInstMoved(InstId inst, PointDbu old_loc, Orient old_orient, PointDbu new_loc, Orient new_orient);
  void emitInstCreated(InstId inst, MasterId master);
  void emitInstDestroyed(InstId inst);
  void emitPinConnected(PinId pin, NetId net);
  void emitPinDisconnected(PinId pin, NetId net);
  void emitNetCreated(NetId net);
  void emitNetDestroyed(NetId net);
  void emitNetPinOrderRestored(NetId net);
  void emitFullResync();

 private:
  std::vector<DesignEventListener*> listeners_;
  uint32_t pause_depth_ = 0;
};

/// RAII scope that pauses EventBus callbacks (e.g. during LocalConeEvaluator TrialScope
/// or preserveNetPinOrder restoration so global GR dirty-net callbacks do not fire).
class ScopedCallbackPause {
 public:
  explicit ScopedCallbackPause(EventBus& bus) : bus_(bus) { bus_.pause(); }
  ~ScopedCallbackPause() { bus_.resume(); }
  ScopedCallbackPause(const ScopedCallbackPause&) = delete;
  ScopedCallbackPause& operator=(const ScopedCallbackPause&) = delete;

 private:
  EventBus& bus_;
};

}  // namespace ieco
