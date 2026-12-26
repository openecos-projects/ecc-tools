// SPDX-License-Identifier: MulanPSL-2.0
#include <iostream>
#include <stdexcept>

#include "ieco/eco_session.hpp"

namespace {

struct CountingListener final : ieco::DesignEventListener {
  int master_changes = 0;
  int inst_moves = 0;
  int pin_connects = 0;
  int full_resyncs = 0;

  void onMasterChanged(ieco::InstId, ieco::MasterId, ieco::MasterId) override { ++master_changes; }
  void onInstMoved(ieco::InstId, ieco::PointDbu, ieco::Orient, ieco::PointDbu, ieco::Orient) override {
    ++inst_moves;
  }
  void onPinConnected(ieco::PinId, ieco::NetId) override { ++pin_connects; }
  void onFullResync() override { ++full_resyncs; }
};

void check(bool cond, const char* msg) {
  if (!cond) throw std::runtime_error(msg);
}

}  // namespace

int main() {
  ieco::EcoSession session;
  CountingListener listener;
  session.eventBus().subscribe(&listener);

  check(!session.design().isAttached(), "design starts detached");
  check(!session.timing().isAttached(), "timing starts detached");
  check(!session.routing().isAttached(), "routing starts detached");

  // Event bus dispatch & ScopedCallbackPause
  session.eventBus().emitMasterChanged(1, 2, 3);
  session.eventBus().emitInstMoved(1, {0, 0}, ieco::Orient::kN, {10, 20}, ieco::Orient::kFS);
  check(listener.master_changes == 1 && listener.inst_moves == 1, "events delivered");

  {
    ieco::ScopedCallbackPause pause(session.eventBus());
    session.eventBus().emitMasterChanged(1, 3, 4);
    session.eventBus().emitPinConnected(5, 6);
  }
  check(listener.master_changes == 1 && listener.pin_connects == 0, "paused events suppressed");

  // Routing dirty-net tracking via internal EventBus
  check(session.routing().attachFromGlobalRoute(), "routing attach");
  session.eventBus().emitPinConnected(10, 42);
  check(session.routing().dirtyNetCount() == 1, "routing captured dirty net from EventBus");
  check(session.routing().updateDirtyNets() == 1, "routing cleared dirty net");
  check(session.routing().handoffToDetailedRouter(), "routing handoff detaches");
  check(!session.routing().isAttached(), "routing detached after handoff");

  // Transaction RAII lifecycle
  {
    ieco::EcoTransaction tx(session.design());
    check(tx.active(), "tx active");
    tx.preserveNetPinOrder(42);
    tx.commit();
    check(!tx.active(), "tx inactive after commit");
  }

  session.flushAllAndDetach();
  session.eventBus().unsubscribe(&listener);
  std::cout << "ieco_smoke_test PASSED\n";
  return 0;
}
