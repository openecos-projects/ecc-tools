// SPDX-License-Identifier: MulanPSL-2.0
#include "IdbEcoInternal.hpp"

namespace ieco {

// ============================================================================
// EcoTransaction RAII wrapper
// ============================================================================

EcoTransaction::EcoTransaction(DesignView& design) : design_(design) {
  tx_id_ = design_.beginTransaction();
  active_ = true;
}

EcoTransaction::~EcoTransaction() {
  if (active_) {
    rollback();
  }
}

void EcoTransaction::preserveNetPinOrder(NetId net) {
  if (active_) {
    design_.preserveNetPinOrder(tx_id_, net);
  }
}

std::vector<NetId> EcoTransaction::affectedNets() const {
  std::vector<NetId> nets;
  const auto& stack = design_.impl_->tx_stack;
  if (!active_ || stack.empty() || stack.back().tx_id != tx_id_) return nets;
  using Kind = DesignView::Impl::UndoKind;
  for (const auto& cmd : stack.back().cmds) {
    switch (cmd.kind) {
      case Kind::kMoveInst:
      case Kind::kReplaceMaster:
        if (design_.isInstAlive(cmd.id)) {
          for (PinId pin : design_.instPins(cmd.id)) {
            const NetId net = design_.pinNet(pin);
            if (net != kInvalidId) nets.push_back(net);
          }
        }
        break;
      case Kind::kConnectPin:
      case Kind::kDisconnectPin:
        // The journal keeps both sides of a reconnect even after deletion.
        nets.push_back(cmd.aux_id);
        break;
      case Kind::kCreateNet:
      case Kind::kDestroyNet:
      case Kind::kSetClockNet:
        nets.push_back(cmd.id);
        break;
      default:
        break;
    }
  }
  std::sort(nets.begin(), nets.end());
  nets.erase(std::unique(nets.begin(), nets.end()), nets.end());
  return nets;
}

std::vector<NetId> EcoTransaction::nonReplaceAffectedNets() const {
  std::vector<NetId> nets;
  const auto& stack = design_.impl_->tx_stack;
  if (!active_ || stack.empty() || stack.back().tx_id != tx_id_) return nets;
  using Kind = DesignView::Impl::UndoKind;
  for (const auto& cmd : stack.back().cmds) {
    switch (cmd.kind) {
      case Kind::kMoveInst:
        if (design_.isInstAlive(cmd.id)) {
          for (PinId pin : design_.instPins(cmd.id)) {
            const NetId net = design_.pinNet(pin);
            if (net != kInvalidId) nets.push_back(net);
          }
        }
        break;
      case Kind::kConnectPin:
      case Kind::kDisconnectPin:
        // The journal keeps both sides of a reconnect even after deletion.
        nets.push_back(cmd.aux_id);
        break;
      case Kind::kCreateNet:
      case Kind::kDestroyNet:
      case Kind::kSetClockNet:
        nets.push_back(cmd.id);
        break;
      default:
        break;
    }
  }
  std::sort(nets.begin(), nets.end());
  nets.erase(std::unique(nets.begin(), nets.end()), nets.end());
  return nets;
}

std::vector<InstId> EcoTransaction::replacedInsts() const {
  std::vector<InstId> insts;
  const auto& stack = design_.impl_->tx_stack;
  if (!active_ || stack.empty() || stack.back().tx_id != tx_id_) return insts;
  for (const auto& cmd : stack.back().cmds) {
    if (cmd.kind == DesignView::Impl::UndoKind::kReplaceMaster) insts.push_back(cmd.id);
  }
  std::sort(insts.begin(), insts.end());
  insts.erase(std::unique(insts.begin(), insts.end()), insts.end());
  return insts;
}

void EcoTransaction::commit() {
  if (!active_) return;
  design_.commitTransaction(tx_id_);
  active_ = false;
}

void EcoTransaction::rollback() {
  if (!active_) return;
  design_.rollbackTransaction(tx_id_);
  active_ = false;
}

// ============================================================================
// Nested LIFO Transaction Engine
// ============================================================================

uint64_t DesignView::beginTransaction() {
  const uint64_t id = impl_->next_tx_id++;
  Impl::TxFrame frame;
  frame.tx_id = id;
  frame.orig_inst_slots = impl_->insts.size();
  frame.orig_net_slots = impl_->nets.size();
  frame.orig_pin_slots = impl_->pins.size();
  impl_->tx_stack.push_back(std::move(frame));
  return id;
}

void DesignView::preserveNetPinOrder(uint64_t tx_id, NetId net) {
  if (!impl_->isValidNet(net) || impl_->tx_stack.empty()) return;
  for (auto it = impl_->tx_stack.rbegin(); it != impl_->tx_stack.rend(); ++it) {
    if (it->tx_id == tx_id) {
      // Only snapshot pin order before this transaction mutates the net; once mutated,
      // indexed primitive undo reconstructs the true transaction-entry membership/order.
      if (it->mutated_nets.count(net) == 0) {
        it->preserved_pin_orders.try_emplace(net, impl_->nets[net].pins);
      }
      return;
    }
  }
}

uint64_t DesignView::currentTransactionId() const {
  return (impl_ && !impl_->tx_stack.empty()) ? impl_->tx_stack.back().tx_id : 0;
}

uint64_t DesignView::lastEndedTransactionId() const {
  return impl_ ? impl_->last_ended_tx_id : 0;
}

bool DesignView::lastEndedTransactionCommitted() const {
  return impl_ ? impl_->last_ended_tx_committed : false;
}

void DesignView::commitTransaction(uint64_t tx_id) {
  if (impl_->tx_stack.empty() || impl_->tx_stack.back().tx_id != tx_id) return;
  Impl::TxFrame top = std::move(impl_->tx_stack.back());
  impl_->tx_stack.pop_back();
  impl_->last_ended_tx_id = tx_id;
  impl_->last_ended_tx_committed = true;
  ++impl_->committed_tx_count;
  impl_->last_committed_tx_id = tx_id;
  if (!impl_->tx_stack.empty()) {
    auto& parent = impl_->tx_stack.back();
    const size_t needed = parent.cmds.size() + top.cmds.size();
    if (needed > parent.cmds.capacity()) {
      parent.cmds.reserve(std::max(needed, parent.cmds.capacity() * 2));
    }
    for (auto& c : top.cmds) {
      parent.cmds.push_back(std::move(c));
    }
    for (auto& [nid, saved] : top.preserved_pin_orders) {
      // Never propagate a child's post-parent-mutation snapshot into parent: that snapshot
      // reflects mid-parent membership rather than parent's transaction-entry state.
      if (parent.mutated_nets.count(nid) == 0) {
        parent.preserved_pin_orders.try_emplace(nid, std::move(saved));
      }
    }
    for (NetId nid : top.mutated_nets) {
      parent.mutated_nets.insert(nid);
    }
  }
}

void DesignView::rollbackTransaction(uint64_t tx_id) {
  if (impl_->tx_stack.empty() || impl_->tx_stack.back().tx_id != tx_id) return;
  Impl::TxFrame top = std::move(impl_->tx_stack.back());
  impl_->tx_stack.pop_back();
  impl_->last_ended_tx_id = tx_id;
  impl_->last_ended_tx_committed = false;

  const bool prev_rollback = impl_->in_rollback;
  impl_->in_rollback = true;

  for (auto it = top.cmds.rbegin(); it != top.cmds.rend(); ++it) {
    const auto& cmd = *it;
    switch (cmd.kind) {
      case Impl::UndoKind::kMoveInst: {
        if (cmd.id < impl_->insts.size()) {
          auto& ir = impl_->insts[cmd.id];
          const PointDbu cur_loc = ir.loc;
          const Orient cur_orient = ir.orient;
          ir.loc = cmd.old_loc;
          ir.orient = cmd.old_orient;
          ir.status = cmd.old_status;
          impl_->markInstDirty(cmd.id);
          bus_.emitInstMoved(cmd.id, cur_loc, cur_orient, ir.loc, ir.orient);
        }
        break;
      }
      case Impl::UndoKind::kReplaceMaster: {
        if (cmd.id < impl_->insts.size()) {
          auto& ir = impl_->insts[cmd.id];
          const MasterId cur_master = ir.master_id;
          std::unordered_set<PinId> orig_set(cmd.saved_pins.begin(), cmd.saved_pins.end());
          for (PinId pid : ir.pins) {
            if (orig_set.find(pid) == orig_set.end() && pid < impl_->pins.size()) {
              impl_->pins[pid].alive = false;
            }
          }
          for (const auto& [pid, dir] : cmd.saved_pin_dirs) {
            if (pid < impl_->pins.size()) {
              impl_->pins[pid].alive = true;
              impl_->pins[pid].dir = dir;
              const NetId pn = impl_->pins[pid].net_id;
              if (pn != kInvalidId && pn < impl_->nets.size()) {
                impl_->nets[pn].driver_cache_valid = false;
              }
            }
          }
          for (const auto& spn : cmd.saved_pin_names) {
            if (spn.pid < impl_->pins.size()) {
              impl_->pins[spn.pid].pin_name = spn.pin_name;
              impl_->pins[spn.pid].term_name = spn.term_name;
            }
          }
          ir.master_id = cmd.aux_id;
          ir.is_sequential = cmd.old_flag;
          ir.pins = cmd.saved_pins;
          impl_->markInstDirty(cmd.id);
          impl_->recordTopoInst(cmd.id);
          bus_.emitMasterChanged(cmd.id, cur_master, ir.master_id);
        }
        break;
      }
      case Impl::UndoKind::kCreateInst: {
        if (cmd.id < impl_->insts.size()) {
          auto& ir = impl_->insts[cmd.id];
          for (PinId pid : ir.pins) {
            if (pid < impl_->pins.size()) {
              if (impl_->pins[pid].net_id != kInvalidId) {
                impl_->rawDisconnectPin(pid, bus_, /*record_undo=*/false);
              }
              impl_->pins[pid].alive = false;
            }
          }
          if (ir.alive) {
            ir.alive = false;
            impl_->markInstDirty(cmd.id);
            impl_->recordTopoInst(cmd.id);
            impl_->name_to_inst.erase(ir.name);
            --impl_->alive_inst_count;
            bus_.emitInstDestroyed(cmd.id);
          }
        }
        break;
      }
      case Impl::UndoKind::kDestroyInst: {
        if (cmd.id < impl_->insts.size()) {
          auto& ir = impl_->insts[cmd.id];
          if (!ir.alive) {
            ir.alive = true;
            impl_->markInstDirty(cmd.id);
            impl_->recordTopoInst(cmd.id);
            impl_->name_to_inst[ir.name] = cmd.id;
            ++impl_->alive_inst_count;
            for (PinId pid : ir.pins) {
              if (pid < impl_->pins.size()) {
                impl_->pins[pid].alive = true;
              }
            }
            bus_.emitInstCreated(cmd.id, ir.master_id);
          }
        }
        break;
      }
      case Impl::UndoKind::kCreateNet: {
        if (cmd.id < impl_->nets.size()) {
          auto& nr = impl_->nets[cmd.id];
          std::vector<PinId> leftover = nr.pins;
          for (PinId pid : leftover) {
            impl_->rawDisconnectPin(pid, bus_, /*record_undo=*/false);
          }
          if (nr.alive) {
            nr.alive = false;
            impl_->markNetDirty(cmd.id);
            impl_->recordTopoNet(cmd.id);
            impl_->name_to_net.erase(nr.name);
            --impl_->alive_net_count;
            bus_.emitNetDestroyed(cmd.id);
          }
        }
        break;
      }
      case Impl::UndoKind::kDestroyNet: {
        if (cmd.id < impl_->nets.size()) {
          auto& nr = impl_->nets[cmd.id];
          if (!nr.alive) {
            nr.alive = true;
            impl_->markNetDirty(cmd.id);
            impl_->recordTopoNet(cmd.id);
            impl_->name_to_net[nr.name] = cmd.id;
            ++impl_->alive_net_count;
            bus_.emitNetCreated(cmd.id);
          }
        }
        break;
      }
      case Impl::UndoKind::kConnectPin: {
        impl_->rawDisconnectPin(cmd.id, bus_, /*record_undo=*/false);
        break;
      }
      case Impl::UndoKind::kDisconnectPin: {
        impl_->rawConnectPin(cmd.id, cmd.aux_id, bus_, /*record_undo=*/false, cmd.aux_index,
                             /*swap_restore=*/cmd.old_flag);
        break;
      }
      case Impl::UndoKind::kSetDontTouchInst: {
        if (cmd.id < impl_->insts.size()) impl_->insts[cmd.id].dont_touch = cmd.old_flag;
        break;
      }
      case Impl::UndoKind::kSetDontTouchNet: {
        if (cmd.id < impl_->nets.size()) impl_->nets[cmd.id].dont_touch = cmd.old_flag;
        break;
      }
      case Impl::UndoKind::kSetDontUseMaster: {
        if (cmd.id < impl_->masters.size()) impl_->masters[cmd.id].dont_use = cmd.old_flag;
        break;
      }
      case Impl::UndoKind::kSetClockNet: {
        if (cmd.id < impl_->nets.size()) {
          impl_->nets[cmd.id].is_clock = cmd.old_flag;
          impl_->markNetDirty(cmd.id);
          impl_->recordTopoNet(cmd.id);
        }
        break;
      }
    }
  }

  // Restore exact preserved net pin orders while pausing external GR callbacks.
  // Treat preserved_pin_orders strictly as a permutation of the current net pin set so
  // rollback can never corrupt pin<->net incidence.
  std::vector<NetId> restored_nets;
  {
    ScopedCallbackPause pause(bus_);
    for (const auto& [nid, saved_pins] : top.preserved_pin_orders) {
      if (!impl_->isValidNet(nid)) continue;
      auto& nr = impl_->nets[nid];
      if (nr.pins != saved_pins && nr.pins.size() == saved_pins.size()) {
        bool valid_perm = true;
        for (PinId pid : saved_pins) {
          if (!impl_->isValidPin(pid) || impl_->pins[pid].net_id != nid) {
            valid_perm = false;
            break;
          }
        }
        if (valid_perm) {
          std::vector<PinId> cur_sorted = nr.pins;
          std::vector<PinId> saved_sorted = saved_pins;
          std::sort(cur_sorted.begin(), cur_sorted.end());
          std::sort(saved_sorted.begin(), saved_sorted.end());
          valid_perm = (cur_sorted == saved_sorted) &&
                       (std::adjacent_find(saved_sorted.begin(), saved_sorted.end()) ==
                        saved_sorted.end());
        }
        if (valid_perm) {
          nr.pins = saved_pins;
          for (size_t i = 0; i < nr.pins.size(); ++i) {
            const PinId pid = nr.pins[i];
            if (pid < impl_->pins.size()) {
              impl_->pins[pid].net_pin_idx = static_cast<uint32_t>(i);
            }
          }
          impl_->recomputeNetDriver(nid);
          impl_->markNetDirty(nid);
          impl_->recordTopoNet(nid);
          restored_nets.push_back(nid);
        }
      }
    }
  }
  for (NetId nid : restored_nets) {
    bus_.emitNetPinOrderRestored(nid);
  }

  // Reclaim trailing dead trial-created tombstone slots in LIFO order so repeated
  // insert+rollback trials keep numInstSlots/numNetSlots/numPinSlots bounded O(live).
  while (impl_->insts.size() > top.orig_inst_slots &&
         !impl_->insts.back().alive && !impl_->insts.back().in_idb) {
    const InstId tail = static_cast<InstId>(impl_->insts.size() - 1);
    impl_->dirty_flush_insts.erase(tail);
    impl_->insts.pop_back();
  }
  while (impl_->nets.size() > top.orig_net_slots &&
         !impl_->nets.back().alive && !impl_->nets.back().in_idb) {
    const NetId tail = static_cast<NetId>(impl_->nets.size() - 1);
    impl_->dirty_flush_nets.erase(tail);
    impl_->nets.pop_back();
  }
  while (impl_->pins.size() > top.orig_pin_slots &&
         !impl_->pins.back().alive && impl_->pins.back().raw == nullptr) {
    const PinId tail = static_cast<PinId>(impl_->pins.size() - 1);
    impl_->dirty_floating_pins.erase(tail);
    impl_->pins.pop_back();
  }

  impl_->in_rollback = prev_rollback;
  ++impl_->rolled_back_tx_count;
  impl_->last_rolled_back_tx_id = tx_id;
}

uint64_t DesignView::activeTransactionId() const {
  return impl_->tx_stack.empty() ? 0 : impl_->tx_stack.back().tx_id;
}

size_t DesignView::activeTransactionCmdCount() const {
  return impl_->tx_stack.empty() ? 0 : impl_->tx_stack.back().cmds.size();
}

uint64_t DesignView::committedTxCount() const { return impl_->committed_tx_count; }

uint64_t DesignView::rolledBackTxCount() const { return impl_->rolled_back_tx_count; }

uint64_t DesignView::lastCommittedTxId() const { return impl_->last_committed_tx_id; }

uint64_t DesignView::lastRolledBackTxId() const { return impl_->last_rolled_back_tx_id; }

}  // namespace ieco
