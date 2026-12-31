// SPDX-License-Identifier: MulanPSL-2.0
#include "IdbEcoInternal.hpp"

namespace ieco {

// ============================================================================
// Internal Raw Pin Connect / Disconnect (used by forward ops & LIFO rollback)
// ============================================================================

void DesignView::Impl::recomputeNetDriver(NetId nid) {
  if (nid >= nets.size()) return;
  auto& nr = nets[nid];
  PinId inst_drv = kInvalidId;
  PinId io_drv = kInvalidId;
  for (PinId pid : nr.pins) {
    if (!isValidPin(pid)) continue;
    const auto& p = pins[pid];
    if (!p.is_io && p.dir == PinDir::kOutput) {
      inst_drv = pid;
      break;
    }
    if (p.is_io && (p.dir == PinDir::kInput || p.dir == PinDir::kInout) &&
        io_drv == kInvalidId) {
      io_drv = pid;
    }
  }
  nr.cached_driver = (inst_drv != kInvalidId) ? inst_drv : io_drv;
  nr.driver_cache_valid = true;
}

bool DesignView::Impl::rawConnectPin(PinId pid, NetId nid, EventBus& bus, bool record_undo,
                                     std::optional<uint32_t> insert_idx, bool swap_restore) {
  if (!isValidPin(pid) || !isValidNet(nid)) return false;
  auto& pr = pins[pid];
  if (pr.net_id == nid) return true;
  if (pr.net_id != kInvalidId) {
    if (!rawDisconnectPin(pid, bus, record_undo)) return false;
  }
  auto& nr = nets[nid];
  if (insert_idx.has_value()) {
    const uint32_t idx = *insert_idx;
    if (swap_restore) {
      // Exact O(1) LIFO inverse of swap-pop disconnect: move displaced element back to tail
      // and place `pid` back into `idx`.
      if (idx < nr.pins.size()) {
        const PinId displaced = nr.pins[idx];
        nr.pins.push_back(displaced);
        if (displaced < pins.size()) {
          pins[displaced].net_pin_idx = static_cast<uint32_t>(nr.pins.size() - 1);
        }
        nr.pins[idx] = pid;
        pr.net_pin_idx = idx;
      } else {
        pr.net_pin_idx = static_cast<uint32_t>(nr.pins.size());
        nr.pins.push_back(pid);
      }
    } else if (idx <= nr.pins.size()) {
      nr.pins.insert(nr.pins.begin() + static_cast<std::ptrdiff_t>(idx), pid);
      for (size_t i = idx; i < nr.pins.size(); ++i) {
        const PinId moved = nr.pins[i];
        if (moved < pins.size()) pins[moved].net_pin_idx = static_cast<uint32_t>(i);
      }
    } else {
      pr.net_pin_idx = static_cast<uint32_t>(nr.pins.size());
      nr.pins.push_back(pid);
    }
    if ((!pr.is_io && pr.dir == PinDir::kOutput) ||
        (pr.is_io && (pr.dir == PinDir::kInput || pr.dir == PinDir::kInout))) {
      nr.driver_cache_valid = false;
    }
  } else {
    pr.net_pin_idx = static_cast<uint32_t>(nr.pins.size());
    nr.pins.push_back(pid);
    if (nr.driver_cache_valid) {
      if (!pr.is_io && pr.dir == PinDir::kOutput) {
        if (nr.cached_driver == kInvalidId ||
            (nr.cached_driver < pins.size() && pins[nr.cached_driver].is_io)) {
          nr.cached_driver = pid;
        }
      } else if (pr.is_io && (pr.dir == PinDir::kInput || pr.dir == PinDir::kInout)) {
        if (nr.cached_driver == kInvalidId) {
          nr.cached_driver = pid;
        }
      }
    }
  }
  pr.net_id = nid;
  dirty_floating_pins.erase(pid);
  markNetDirty(nid);
  recordTopoNet(nid);
  if (record_undo) {
    if (!in_rollback && !tx_stack.empty()) {
      tx_stack.back().mutated_nets.insert(nid);
    }
    UndoCmd cmd;
    cmd.kind = UndoKind::kConnectPin;
    cmd.id = pid;
    cmd.aux_id = nid;
    pushUndo(std::move(cmd));
  }
  bus.emitPinConnected(pid, nid);
  return true;
}

bool DesignView::Impl::rawDisconnectPin(PinId pid, EventBus& bus, bool record_undo) {
  if (!isValidPin(pid)) return false;
  auto& pr = pins[pid];
  if (pr.net_id == kInvalidId) return true;
  const NetId old_net = pr.net_id;
  uint32_t old_idx = 0;
  bool was_swap_pop = false;
  if (old_net < nets.size()) {
    auto& nr = nets[old_net];
    auto& vec = nr.pins;
    uint32_t idx = pr.net_pin_idx;
    if (idx >= vec.size() || vec[idx] != pid) {
      auto it = std::find(vec.begin(), vec.end(), pid);
      idx = (it != vec.end()) ? static_cast<uint32_t>(std::distance(vec.begin(), it))
                              : kInvalidId;
    }
    if (idx != kInvalidId) {
      old_idx = idx;
      if (vec.size() > kSwapPopPinThreshold) {
        // O(1) swap-pop on high-fanout nets; LIFO rollback reverses via exact O(1) swap-restore.
        was_swap_pop = true;
        const uint32_t last = static_cast<uint32_t>(vec.size() - 1);
        if (idx != last) {
          const PinId moved = vec[last];
          vec[idx] = moved;
          if (moved < pins.size()) pins[moved].net_pin_idx = idx;
        }
        vec.pop_back();
      } else {
        vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(idx));
        for (size_t i = idx; i < vec.size(); ++i) {
          const PinId moved = vec[i];
          if (moved < pins.size()) pins[moved].net_pin_idx = static_cast<uint32_t>(i);
        }
      }
    }
    if (pid == nr.cached_driver) {
      nr.driver_cache_valid = false;
    }
    markNetDirty(old_net);
    recordTopoNet(old_net);
  }
  pr.net_id = kInvalidId;
  pr.net_pin_idx = kInvalidId;
  dirty_floating_pins.insert(pid);
  if (record_undo) {
    if (!in_rollback && !tx_stack.empty()) {
      tx_stack.back().mutated_nets.insert(old_net);
    }
    UndoCmd cmd;
    cmd.kind = UndoKind::kDisconnectPin;
    cmd.id = pid;
    cmd.aux_id = old_net;
    cmd.aux_index = old_idx;
    cmd.old_flag = was_swap_pop;
    pushUndo(std::move(cmd));
  }
  bus.emitPinDisconnected(pid, old_net);
  return true;
}

// ============================================================================
// Atomic Low-Level Transactional Primitives
// ============================================================================

InstId DesignView::createInst(std::string_view name, MasterId master, PointDbu loc,
                              Orient orient, PlacementStatus status) {
  if (!impl_->attached || !impl_->isValidMaster(master) || name.empty()) return kInvalidId;
  std::string sname(name);
  if (impl_->name_to_inst.find(sname) != impl_->name_to_inst.end()) return kInvalidId;

  const InstId iid = static_cast<InstId>(impl_->insts.size());
  Impl::InstRec ir;
  ir.raw = nullptr;
  ir.name = sname;
  ir.master_id = master;
  ir.loc = loc;
  ir.orient = (orient == Orient::kNone) ? Orient::kN : orient;
  ir.status = status;
  ir.alive = true;
  ir.in_idb = false;
  ir.dirty_idb = true;

  const auto& mr = impl_->masters[master];
  ir.is_sequential = mr.lef_sequential;
  for (const auto& t : mr.terms) {
    if (t.is_pg) continue;
    const PinId pid = static_cast<PinId>(impl_->pins.size());
    Impl::PinRec pr;
    pr.raw = nullptr;
    pr.inst_id = iid;
    pr.net_id = kInvalidId;
    pr.pin_name = t.name;
    pr.term_name = t.name;
    pr.dir = t.dir;
    pr.is_io = false;
    pr.alive = true;
    ir.pins.push_back(pid);
    impl_->pins.push_back(std::move(pr));
  }

  impl_->name_to_inst[sname] = iid;
  ++impl_->alive_inst_count;
  impl_->insts.push_back(std::move(ir));
  impl_->markInstDirty(iid);
  impl_->recordTopoInst(iid);

  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kCreateInst;
  cmd.id = iid;
  impl_->pushUndo(std::move(cmd));

  bus_.emitInstCreated(iid, master);
  return iid;
}

bool DesignView::destroyInst(InstId inst) {
  if (!impl_->isValidInst(inst)) return false;
  auto& ir = impl_->insts[inst];
  std::vector<PinId> inst_pins = ir.pins;
  for (PinId pid : inst_pins) {
    if (impl_->isValidPin(pid) && impl_->pins[pid].net_id != kInvalidId) {
      impl_->rawDisconnectPin(pid, bus_, /*record_undo=*/true);
    }
  }
  for (PinId pid : inst_pins) {
    if (pid < impl_->pins.size()) {
      impl_->pins[pid].alive = false;
    }
  }
  ir.alive = false;
  impl_->markInstDirty(inst);
  impl_->recordTopoInst(inst);
  impl_->name_to_inst.erase(ir.name);
  --impl_->alive_inst_count;

  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kDestroyInst;
  cmd.id = inst;
  impl_->pushUndo(std::move(cmd));

  bus_.emitInstDestroyed(inst);
  return true;
}

NetId DesignView::createNet(std::string_view name, bool is_clock) {
  if (!impl_->attached || name.empty()) return kInvalidId;
  std::string sname(name);
  if (impl_->name_to_net.find(sname) != impl_->name_to_net.end()) return kInvalidId;

  const NetId nid = static_cast<NetId>(impl_->nets.size());
  Impl::NetRec nr;
  nr.raw = nullptr;
  nr.name = sname;
  nr.alive = true;
  nr.is_clock = is_clock;
  nr.in_idb = false;
  nr.dirty_idb = true;
  nr.cached_driver = kInvalidId;
  nr.driver_cache_valid = true;
  impl_->name_to_net[sname] = nid;
  ++impl_->alive_net_count;
  impl_->nets.push_back(std::move(nr));
  impl_->markNetDirty(nid);
  impl_->recordTopoNet(nid);

  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kCreateNet;
  cmd.id = nid;
  impl_->pushUndo(std::move(cmd));

  bus_.emitNetCreated(nid);
  return nid;
}

bool DesignView::destroyNet(NetId net) {
  if (!impl_->isValidNet(net)) return false;
  auto& nr = impl_->nets[net];
  std::vector<PinId> npins = nr.pins;
  for (PinId pid : npins) {
    impl_->rawDisconnectPin(pid, bus_, /*record_undo=*/true);
  }
  nr.alive = false;
  impl_->markNetDirty(net);
  impl_->recordTopoNet(net);
  impl_->name_to_net.erase(nr.name);
  --impl_->alive_net_count;

  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kDestroyNet;
  cmd.id = net;
  impl_->pushUndo(std::move(cmd));

  bus_.emitNetDestroyed(net);
  return true;
}

bool DesignView::connectPin(PinId pin, NetId net) {
  return impl_->rawConnectPin(pin, net, bus_, /*record_undo=*/true);
}

bool DesignView::disconnectPin(PinId pin) {
  return impl_->rawDisconnectPin(pin, bus_, /*record_undo=*/true);
}

// ============================================================================
// High-Level Transactional ECO Primitives
// ============================================================================

bool DesignView::replaceMaster(InstId inst, MasterId target_master) {
  if (!impl_->isValidInst(inst) || !impl_->isValidMaster(target_master)) return false;
  auto& ir = impl_->insts[inst];
  if (ir.dont_touch || impl_->masters[target_master].dont_use) return false;
  if (ir.master_id == target_master) return true;

  const auto& old_mr = impl_->masters[ir.master_id];
  const auto& target_mr = impl_->masters[target_master];

  // Detect unique non-PG output pin name on old vs target masters so functionally
  // identical single-output cells whose PDK output pin name differs across drive
  // strengths (e.g., NOR4BX1P4/Z <-> NOR4BX4/Y, OAI2BB1X4/Z <-> OAI2BB1X6/Y)
  // can be cleanly resized without breaking net connectivity.
  auto findUniqueOutputTerm = [](const Impl::MasterRec& mr) -> std::string_view {
    std::string_view out_name;
    int out_count = 0;
    for (const auto& t : mr.terms) {
      if (t.is_pg) continue;
      if (t.dir == PinDir::kOutput) {
        out_name = t.name;
        ++out_count;
      } else if (t.dir == PinDir::kInout) {
        return {};
      }
    }
    return (out_count == 1) ? out_name : std::string_view{};
  };
  const std::string_view old_unique_out = findUniqueOutputTerm(old_mr);
  const std::string_view target_unique_out = findUniqueOutputTerm(target_mr);
  const bool allow_single_out_remap =
      !old_unique_out.empty() && !target_unique_out.empty() &&
      old_unique_out != target_unique_out &&
      target_mr.term_map.find(std::string(old_unique_out)) == target_mr.term_map.end();

  auto mapTermName = [&](const Impl::PinRec& pr) -> std::string {
    if (allow_single_out_remap && pr.term_name == old_unique_out &&
        (pr.dir == PinDir::kOutput || pr.dir == PinDir::kUnknown)) {
      return std::string(target_unique_out);
    }
    return pr.term_name;
  };

  for (PinId pid : ir.pins) {
    if (!impl_->isValidPin(pid)) continue;
    const auto& pr = impl_->pins[pid];
    const std::string mapped = mapTermName(pr);
    auto tit = target_mr.term_map.find(mapped);
    if (pr.net_id != kInvalidId) {
      if (tit == target_mr.term_map.end() || target_mr.terms[tit->second].is_pg) {
        return false;
      }
      if (pr.dir != PinDir::kUnknown && target_mr.terms[tit->second].dir != PinDir::kUnknown &&
          pr.dir != target_mr.terms[tit->second].dir) {
        return false;
      }
    }
  }

  const MasterId old_master = ir.master_id;
  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kReplaceMaster;
  cmd.id = inst;
  cmd.aux_id = old_master;
  cmd.old_flag = ir.is_sequential;
  cmd.saved_pins = ir.pins;
  for (PinId pid : ir.pins) {
    if (pid < impl_->pins.size()) {
      cmd.saved_pin_dirs.emplace_back(pid, impl_->pins[pid].dir);
    }
  }

  std::unordered_map<std::string, PinId> existing_by_term;
  for (PinId pid : ir.pins) {
    if (impl_->isValidPin(pid)) {
      existing_by_term[mapTermName(impl_->pins[pid])] = pid;
    }
  }
  std::vector<PinId> new_pins;
  new_pins.reserve(target_mr.terms.size());
  std::unordered_set<PinId> kept;
  for (const auto& t : target_mr.terms) {
    if (t.is_pg) continue;
    auto eit = existing_by_term.find(t.name);
    if (eit != existing_by_term.end()) {
      const PinId pid = eit->second;
      auto& pr = impl_->pins[pid];
      if (pr.term_name != t.name || pr.pin_name != t.name) {
        cmd.saved_pin_names.push_back({pid, pr.pin_name, pr.term_name});
        pr.pin_name = t.name;
        pr.term_name = t.name;
      }
      if (pr.dir != t.dir && pr.net_id != kInvalidId && pr.net_id < impl_->nets.size()) {
        impl_->nets[pr.net_id].driver_cache_valid = false;
      }
      pr.dir = t.dir;
      new_pins.push_back(pid);
      kept.insert(pid);
    } else {
      const PinId pid = static_cast<PinId>(impl_->pins.size());
      Impl::PinRec pr;
      pr.raw = nullptr;
      pr.inst_id = inst;
      pr.net_id = kInvalidId;
      pr.pin_name = t.name;
      pr.term_name = t.name;
      pr.dir = t.dir;
      pr.is_io = false;
      pr.alive = true;
      impl_->pins.push_back(std::move(pr));
      new_pins.push_back(pid);
      kept.insert(pid);
    }
  }
  for (PinId pid : ir.pins) {
    if (kept.find(pid) == kept.end() && pid < impl_->pins.size()) {
      impl_->pins[pid].alive = false;
    }
  }

  ir.master_id = target_master;
  ir.is_sequential = target_mr.lef_sequential;
  ir.pins = std::move(new_pins);
  impl_->markInstDirty(inst);
  impl_->recordTopoInst(inst);
  impl_->pushUndo(std::move(cmd));

  bus_.emitMasterChanged(inst, old_master, target_master);
  return true;
}

bool DesignView::moveInst(InstId inst, PointDbu loc, Orient orient, PlacementStatus status) {
  if (!impl_->isValidInst(inst)) return false;
  auto& ir = impl_->insts[inst];
  const Orient eff_orient = (orient == Orient::kNone) ? ir.orient : orient;
  if (ir.loc == loc && ir.orient == eff_orient && ir.status == status) {
    return true;
  }

  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kMoveInst;
  cmd.id = inst;
  cmd.old_loc = ir.loc;
  cmd.old_orient = ir.orient;
  cmd.old_status = ir.status;
  impl_->pushUndo(std::move(cmd));

  const PointDbu old_loc = ir.loc;
  const Orient old_orient = ir.orient;
  ir.loc = loc;
  ir.orient = eff_orient;
  ir.status = status;
  impl_->markInstDirty(inst);

  bus_.emitInstMoved(inst, old_loc, old_orient, loc, eff_orient);
  return true;
}

BufferInsertionResult DesignView::insertBuffer(NetId net, std::span<const PinId> loads,
                                               MasterId buf_master,
                                               const BufferInsertionOptions& opts) {
  BufferInsertionResult res;
  if (!impl_->isValidNet(net) || impl_->nets[net].dont_touch) {
    res.status = BufferInsertionStatus::kInvalidNet;
    res.message = "invalid or dont_touch net";
    return res;
  }
  if (!impl_->isValidMaster(buf_master) || impl_->masters[buf_master].dont_use) {
    res.status = BufferInsertionStatus::kInvalidBufferMaster;
    res.message = "invalid or dont_use buffer master";
    return res;
  }
  const uint32_t in_term_idx = impl_->findBufferSignalInput(buf_master);
  const uint32_t out_term_idx = impl_->findBufferSignalOutput(buf_master);
  if (in_term_idx == kInvalidId || out_term_idx == kInvalidId) {
    res.status = BufferInsertionStatus::kInvalidBufferMaster;
    res.message = "buffer master must have exactly 1 signal input and 1 signal output";
    return res;
  }
  const PinId driver = netDriverPin(net);
  if (driver == kInvalidId) {
    res.status = BufferInsertionStatus::kMissingDriver;
    res.message = "net has no driver pin";
    return res;
  }
  if (loads.empty()) {
    res.status = BufferInsertionStatus::kInvalidLoad;
    res.message = "loads list is empty";
    return res;
  }

  std::vector<PinId> unique_loads;
  unique_loads.reserve(loads.size());
  std::unordered_set<PinId> seen;
  seen.reserve(loads.size() * 2 + 4);
  for (PinId lp : loads) {
    if (!impl_->isValidPin(lp) || impl_->pins[lp].net_id != net || lp == driver) {
      res.status = BufferInsertionStatus::kInvalidLoad;
      res.message = "load pin does not belong to net or is the driver";
      return res;
    }
    const bool is_valid_sink = impl_->pins[lp].is_io ? impl_->pins[lp].dir == PinDir::kOutput
                                                    : impl_->pins[lp].dir == PinDir::kInput;
    if (!is_valid_sink) {
      res.status = BufferInsertionStatus::kInvalidLoad;
      res.message = "load pin must be an instance input or IO output port";
      return res;
    }
    if (seen.insert(lp).second) {
      unique_loads.push_back(lp);
    }
  }

  EcoTransaction tx(*this);
  if (impl_->nets[net].pins.size() <= Impl::kAutoPreservePinOrderCap) {
    tx.preserveNetPinOrder(net);
  }

  const PointDbu buf_loc = opts.location.value_or(pinLocation(driver));
  const std::string buf_name = makeUniqueInstName(opts.buffer_name_prefix);
  const std::string out_net_name = makeUniqueNetName(opts.net_name_prefix);

  const InstId buf_inst =
      createInst(buf_name, buf_master, buf_loc, Orient::kN, PlacementStatus::kPlaced);
  const NetId out_net = createNet(out_net_name, isClockNet(net));
  if (buf_inst == kInvalidId || out_net == kInvalidId) {
    res.status = BufferInsertionStatus::kInsertionFailed;
    res.message = "failed to allocate buffer instance or output net";
    return res;
  }

  const std::string& in_term_name = impl_->masters[buf_master].terms[in_term_idx].name;
  const std::string& out_term_name = impl_->masters[buf_master].terms[out_term_idx].name;
  const PinId buf_in = findInstPin(buf_inst, in_term_name);
  const PinId buf_out = findInstPin(buf_inst, out_term_name);
  if (buf_in == kInvalidId || buf_out == kInvalidId) {
    res.status = BufferInsertionStatus::kInsertionFailed;
    res.message = "failed to locate buffer pins";
    return res;
  }

  if (!connectPin(buf_in, net) || !connectPin(buf_out, out_net)) {
    res.status = BufferInsertionStatus::kInsertionFailed;
    res.message = "failed to connect buffer pins";
    return res;
  }
  for (PinId lp : unique_loads) {
    if (!disconnectPin(lp) || !connectPin(lp, out_net)) {
      res.status = BufferInsertionStatus::kInsertionFailed;
      res.message = "failed to rewire load pin";
      return res;
    }
  }

  tx.commit();
  res.status = BufferInsertionStatus::kSuccess;
  res.buffer = buf_inst;
  res.input_pin = buf_in;
  res.output_pin = buf_out;
  res.input_net = net;
  res.output_net = out_net;
  res.affected_nets = {net, out_net};
  return res;
}

bool DesignView::removeBuffer(InstId buf_inst) {
  if (!impl_->isValidInst(buf_inst) || isInstProtected(buf_inst)) return false;
  const auto& ir = impl_->insts[buf_inst];
  PinId in_pin = kInvalidId;
  PinId out_pin = kInvalidId;
  int in_cnt = 0;
  int out_cnt = 0;
  for (PinId pid : ir.pins) {
    if (!impl_->isValidPin(pid)) continue;
    const auto d = impl_->pins[pid].dir;
    if (d == PinDir::kInput) {
      in_pin = pid;
      ++in_cnt;
    } else if (d == PinDir::kOutput) {
      out_pin = pid;
      ++out_cnt;
    } else {
      return false;
    }
  }
  if (in_cnt != 1 || out_cnt != 1) return false;

  const NetId in_net = impl_->pins[in_pin].net_id;
  const NetId out_net = impl_->pins[out_pin].net_id;
  if (!impl_->isValidNet(in_net) || !impl_->isValidNet(out_net) || in_net == out_net) {
    return false;
  }
  if (impl_->nets[in_net].dont_touch || impl_->nets[out_net].dont_touch) return false;

  auto canMerge = [&](NetId nid, bool& has_io) {
    int drivers = 0;
    for (PinId pid : impl_->nets[nid].pins) {
      if (!impl_->isValidPin(pid)) continue;
      const auto& pin = impl_->pins[pid];
      if (pin.dir == PinDir::kInout || pin.dir == PinDir::kUnknown) return false;
      has_io |= pin.is_io;
      if (pin.dir != (pin.is_io ? PinDir::kInput : PinDir::kOutput)) continue;
      if (++drivers > 1 || (nid == out_net && pid != out_pin)) return false;
    }
    return drivers == 1;
  };
  bool in_has_io = false, out_has_io = false;
  if (!canMerge(in_net, in_has_io) || !canMerge(out_net, out_has_io)) return false;
  if (in_has_io && out_has_io) return false;

  EcoTransaction tx(*this);
  if (impl_->nets[in_net].pins.size() <= Impl::kAutoPreservePinOrderCap) {
    tx.preserveNetPinOrder(in_net);
  }
  if (impl_->nets[out_net].pins.size() <= Impl::kAutoPreservePinOrderCap) {
    tx.preserveNetPinOrder(out_net);
  }

  const NetId survivor = (!in_has_io && out_has_io) ? out_net : in_net;
  const NetId victim = (survivor == in_net) ? out_net : in_net;

  if (!disconnectPin(in_pin) || !disconnectPin(out_pin)) return false;
  std::vector<PinId> victim_pins = impl_->nets[victim].pins;
  for (PinId pid : victim_pins) {
    if (!disconnectPin(pid) || !connectPin(pid, survivor)) return false;
  }
  if (!destroyInst(buf_inst) || !destroyNet(victim)) return false;

  tx.commit();
  return true;
}

BufferTreeEdits DesignView::applyBufferTree(const BufferTreePlan& plan,
                                            const BufferInsertionOptions& naming) {
  BufferTreeEdits edits;
  if (!impl_->isValidNet(plan.net)) return edits;

  const size_t n = plan.nodes.size();
  if (n == 0) {
    EcoTransaction tx(*this);
    if (plan.driver_replacement.has_value()) {
      const PinId drv = netDriverPin(plan.net);
      const InstId drv_inst = pinInst(drv);
      if (drv_inst == kInvalidId || !replaceMaster(drv_inst, *plan.driver_replacement)) {
        return edits;
      }
      edits.driver_replaced = true;
    }
    tx.commit();
    edits.ok = true;
    return edits;
  }

  if (impl_->nets[plan.net].dont_touch) return edits;
  const PinId orig_driver = netDriverPin(plan.net);
  if (orig_driver == kInvalidId) return edits;

  // Validate tree structure, buffer masters, and direct leaf loads upfront in O(N_buf + F)
  // so every leaf sink is moved ONCE directly from `plan.net` to its owning buffer's output net
  // instead of O(depth * F) redundant top-down rewiring across intermediate nets.
  std::vector<uint32_t> indeg(n, 0);
  std::vector<std::pair<uint32_t, uint32_t>> node_io_terms(n, {kInvalidId, kInvalidId});
  for (size_t i = 0; i < n; ++i) {
    const MasterId mid = plan.nodes[i].master;
    if (!impl_->isValidMaster(mid) || impl_->masters[mid].dont_use) return edits;
    const uint32_t in_idx = impl_->findBufferSignalInput(mid);
    const uint32_t out_idx = impl_->findBufferSignalOutput(mid);
    if (in_idx == kInvalidId || out_idx == kInvalidId) return edits;
    node_io_terms[i] = {in_idx, out_idx};
    for (size_t ch : plan.nodes[i].children) {
      if (ch >= n) return edits;
      if (++indeg[ch] > 1) return edits;
    }
  }
  for (size_t i = 0; i < n; ++i) {
    if (indeg[i] == 0) edits.roots.push_back(i);
  }
  if (edits.roots.empty()) return edits;

  std::vector<std::vector<PinId>> unique_node_loads(n);
  std::unordered_set<PinId> claimed_loads;
  {
    size_t total_raw_loads = 0;
    for (size_t i = 0; i < n; ++i) total_raw_loads += plan.nodes[i].loads.size();
    claimed_loads.reserve(total_raw_loads * 2 + 4);
    for (size_t i = 0; i < n; ++i) {
      const auto& raw_loads = plan.nodes[i].loads;
      if (raw_loads.empty()) continue;
      auto& dst = unique_node_loads[i];
      dst.reserve(raw_loads.size());
      std::unordered_set<PinId> local_seen;
      if (raw_loads.size() > 8) local_seen.reserve(raw_loads.size() * 2 + 4);
      for (PinId lp : raw_loads) {
        if (!impl_->isValidPin(lp) || impl_->pins[lp].net_id != plan.net || lp == orig_driver) {
          edits.roots.clear();
          return edits;
        }
        if (local_seen.insert(lp).second) {
          if (!claimed_loads.insert(lp).second) {
            // Load claimed by two distinct tree nodes — fail cleanly like nested insertBuffer.
            edits.roots.clear();
            return edits;
          }
          dst.push_back(lp);
        }
      }
    }
  }

  std::vector<uint8_t> visit_state(n, 0);
  std::vector<uint8_t> subtree_has_loads(n, 0);
  size_t visited_nodes = 0;
  auto validateTree = [&](auto&& self, size_t u) -> bool {
    if (visit_state[u] == 2) return true;
    if (visit_state[u] == 1) return false;
    visit_state[u] = 1;
    ++visited_nodes;
    bool has_load = !unique_node_loads[u].empty();
    for (size_t ch : plan.nodes[u].children) {
      if (!self(self, ch)) return false;
      if (subtree_has_loads[ch]) has_load = true;
    }
    if (!has_load) return false;
    subtree_has_loads[u] = 1;
    visit_state[u] = 2;
    return true;
  };
  for (size_t r : edits.roots) {
    if (!validateTree(validateTree, r)) {
      edits.roots.clear();
      return edits;
    }
  }
  if (visited_nodes != n) {
    edits.roots.clear();
    return edits;
  }

  EcoTransaction tx(*this);
  if (impl_->nets[plan.net].pins.size() <= Impl::kAutoPreservePinOrderCap) {
    tx.preserveNetPinOrder(plan.net);
  }

  if (plan.driver_replacement.has_value()) {
    const InstId drv_inst = pinInst(orig_driver);
    if (drv_inst == kInvalidId || !replaceMaster(drv_inst, *plan.driver_replacement)) {
      edits.roots.clear();
      return edits;
    }
    edits.driver_replaced = true;
  }

  const bool net_is_clk = isClockNet(plan.net);
  edits.insertions.resize(n);
  auto buildSubtree = [&](auto&& self, size_t u, NetId parent_net) -> bool {
    const auto& node = plan.nodes[u];
    const auto [in_term_idx, out_term_idx] = node_io_terms[u];
    const std::string buf_name = makeUniqueInstName(naming.buffer_name_prefix);
    const std::string out_net_name = makeUniqueNetName(naming.net_name_prefix);

    const InstId buf_inst =
        createInst(buf_name, node.master, node.location, Orient::kN, PlacementStatus::kPlaced);
    const NetId out_net = createNet(out_net_name, net_is_clk);
    if (buf_inst == kInvalidId || out_net == kInvalidId) return false;

    const std::string& in_term_name = impl_->masters[node.master].terms[in_term_idx].name;
    const std::string& out_term_name = impl_->masters[node.master].terms[out_term_idx].name;
    const PinId buf_in = findInstPin(buf_inst, in_term_name);
    const PinId buf_out = findInstPin(buf_inst, out_term_name);
    if (buf_in == kInvalidId || buf_out == kInvalidId) return false;

    if (!connectPin(buf_in, parent_net) || !connectPin(buf_out, out_net)) return false;

    const auto& direct_loads = unique_node_loads[u];
    if (!direct_loads.empty()) {
      impl_->nets[out_net].pins.reserve(1 + direct_loads.size() + node.children.size());
      for (PinId lp : direct_loads) {
        if (!disconnectPin(lp) || !connectPin(lp, out_net)) return false;
      }
    }

    BufferInsertionResult res;
    res.status = BufferInsertionStatus::kSuccess;
    res.buffer = buf_inst;
    res.input_pin = buf_in;
    res.output_pin = buf_out;
    res.input_net = parent_net;
    res.output_net = out_net;
    res.affected_nets = {parent_net, out_net};
    edits.insertions[u] = std::move(res);

    for (size_t ch : node.children) {
      if (!self(self, ch, out_net)) return false;
    }
    return true;
  };

  for (size_t r : edits.roots) {
    if (!buildSubtree(buildSubtree, r, plan.net)) {
      edits.insertions.clear();
      edits.roots.clear();
      edits.driver_replaced = false;
      return edits;
    }
  }

  tx.commit();
  edits.ok = true;
  return edits;
}

bool DesignView::swapEquivalentPins(InstId inst, PinId pin_a, PinId pin_b) {
  if (!impl_->isValidInst(inst) || !impl_->isValidPin(pin_a) || !impl_->isValidPin(pin_b)) {
    return false;
  }
  if (pin_a == pin_b) return true;
  if (impl_->pins[pin_a].inst_id != inst || impl_->pins[pin_b].inst_id != inst) return false;
  if (impl_->pins[pin_a].dir != PinDir::kInput || impl_->pins[pin_b].dir != PinDir::kInput) {
    return false;
  }
  const NetId net_a = impl_->pins[pin_a].net_id;
  const NetId net_b = impl_->pins[pin_b].net_id;
  if (net_a == net_b) return true;

  EcoTransaction tx(*this);
  if (net_a != kInvalidId) tx.preserveNetPinOrder(net_a);
  if (net_b != kInvalidId) tx.preserveNetPinOrder(net_b);

  if (net_a != kInvalidId && !disconnectPin(pin_a)) return false;
  if (net_b != kInvalidId && !disconnectPin(pin_b)) return false;
  if (net_b != kInvalidId && !connectPin(pin_a, net_b)) return false;
  if (net_a != kInvalidId && !connectPin(pin_b, net_a)) return false;

  tx.commit();
  return true;
}

InstId DesignView::cloneInst(InstId orig, std::span<const PinId> moved_loads, PointDbu loc,
                             std::string_view name_prefix) {
  if (!impl_->isValidInst(orig) || isInstProtected(orig) || isInstSequential(orig)) {
    return kInvalidId;
  }
  if (moved_loads.empty()) return kInvalidId;

  const MasterId orig_master = impl_->insts[orig].master_id;
  const Orient orig_orient = impl_->insts[orig].orient;
  const std::vector<PinId> orig_pins = impl_->insts[orig].pins;
  PinId out_pin = kInvalidId;
  int out_cnt = 0;
  for (PinId pid : orig_pins) {
    if (impl_->isValidPin(pid) && impl_->pins[pid].dir == PinDir::kOutput) {
      out_pin = pid;
      ++out_cnt;
    }
  }
  if (out_cnt != 1 || out_pin == kInvalidId) return kInvalidId;

  const NetId orig_out_net = impl_->pins[out_pin].net_id;
  if (!impl_->isValidNet(orig_out_net) || impl_->nets[orig_out_net].dont_touch ||
      isClockNet(orig_out_net)) {
    return kInvalidId;
  }

  // Protect dont_touch and clock input nets before mutating the design.
  for (PinId orig_pin : orig_pins) {
    if (!impl_->isValidPin(orig_pin) || orig_pin == out_pin) continue;
    const NetId orig_pin_net = impl_->pins[orig_pin].net_id;
    if (orig_pin_net == kInvalidId) continue;
    if (!impl_->isValidNet(orig_pin_net) || impl_->nets[orig_pin_net].dont_touch ||
        isClockNet(orig_pin_net)) {
      return kInvalidId;
    }
  }

  for (PinId lp : moved_loads) {
    if (!impl_->isValidPin(lp) || impl_->pins[lp].net_id != orig_out_net || lp == out_pin) {
      return kInvalidId;
    }
  }

  EcoTransaction tx(*this);
  if (impl_->nets[orig_out_net].pins.size() <= Impl::kAutoPreservePinOrderCap) {
    tx.preserveNetPinOrder(orig_out_net);
  }

  const std::string clone_name = makeUniqueInstName(name_prefix);
  const std::string clone_net_name = makeUniqueNetName(std::string(name_prefix) + "_net");
  const InstId clone_id =
      createInst(clone_name, orig_master, loc, orig_orient, PlacementStatus::kPlaced);
  const NetId clone_net = createNet(clone_net_name, isClockNet(orig_out_net));
  if (clone_id == kInvalidId || clone_net == kInvalidId) return kInvalidId;

  for (PinId orig_pin : orig_pins) {
    if (!impl_->isValidPin(orig_pin)) continue;
    const std::string term_name = impl_->pins[orig_pin].term_name;
    const NetId orig_pin_net = impl_->pins[orig_pin].net_id;
    const PinId cpin = findInstPin(clone_id, term_name);
    if (cpin == kInvalidId) return kInvalidId;
    if (orig_pin == out_pin) {
      if (!connectPin(cpin, clone_net)) return kInvalidId;
    } else if (orig_pin_net != kInvalidId) {
      if (impl_->nets[orig_pin_net].pins.size() <= Impl::kAutoPreservePinOrderCap) {
        tx.preserveNetPinOrder(orig_pin_net);
      }
      if (!connectPin(cpin, orig_pin_net)) return kInvalidId;
    }
  }

  for (PinId lp : moved_loads) {
    if (!disconnectPin(lp) || !connectPin(lp, clone_net)) return kInvalidId;
  }

  tx.commit();
  return clone_id;
}

ConeEdit DesignView::replaceCone(std::span<const InstId> old_cone, const MappedCone& new_cone) {
  ConeEdit edit;
  if (new_cone.output_nets.size() != new_cone.output_driver_signals.size()) {
    edit.message = "output_nets and output_driver_signals size mismatch";
    return edit;
  }
  for (InstId old_id : old_cone) {
    if (!impl_->isValidInst(old_id) || isInstProtected(old_id)) {
      edit.message = "old_cone contains invalid or protected instance";
      return edit;
    }
  }
  for (NetId n : new_cone.input_nets) {
    if (!impl_->isValidNet(n) || impl_->nets[n].dont_touch) {
      edit.message = "invalid or dont_touch input net in MappedCone";
      return edit;
    }
  }
  for (NetId n : new_cone.output_nets) {
    if (!impl_->isValidNet(n) || impl_->nets[n].dont_touch) {
      edit.message = "invalid or dont_touch output net in MappedCone";
      return edit;
    }
  }

  EcoTransaction tx(*this);
  for (NetId n : new_cone.input_nets) tx.preserveNetPinOrder(n);
  for (NetId n : new_cone.output_nets) tx.preserveNetPinOrder(n);

  std::unordered_set<NetId> boundary_nets(new_cone.input_nets.begin(), new_cone.input_nets.end());
  boundary_nets.insert(new_cone.output_nets.begin(), new_cone.output_nets.end());

  std::unordered_set<NetId> candidate_old_internal_nets;
  for (InstId old_id : old_cone) {
    for (PinId pid : impl_->insts[old_id].pins) {
      if (!impl_->isValidPin(pid)) continue;
      const NetId nid = impl_->pins[pid].net_id;
      if (nid != kInvalidId && boundary_nets.find(nid) == boundary_nets.end()) {
        candidate_old_internal_nets.insert(nid);
      }
    }
  }
  for (NetId nid : candidate_old_internal_nets) {
    tx.preserveNetPinOrder(nid);
  }

  const uint32_t num_inputs = static_cast<uint32_t>(new_cone.input_nets.size());
  const uint32_t num_nodes = static_cast<uint32_t>(new_cone.nodes.size());
  std::vector<NetId> signal_net(num_inputs + num_nodes, kInvalidId);
  for (uint32_t i = 0; i < num_inputs; ++i) {
    signal_net[i] = new_cone.input_nets[i];
  }

  for (size_t oi = 0; oi < new_cone.output_nets.size(); ++oi) {
    const uint32_t sig = new_cone.output_driver_signals[oi];
    if (sig >= num_inputs && sig < num_inputs + num_nodes) {
      if (signal_net[sig] == kInvalidId) {
        signal_net[sig] = new_cone.output_nets[oi];
      }
    }
  }

  for (uint32_t ni = 0; ni < num_nodes; ++ni) {
    if (signal_net[num_inputs + ni] == kInvalidId) {
      const std::string nname = makeUniqueNetName(new_cone.name_prefix + "_n");
      const NetId nid = createNet(nname, false);
      if (nid == kInvalidId) {
        edit.message = "failed to create internal cone net";
        return edit;
      }
      signal_net[num_inputs + ni] = nid;
      edit.created_nets.push_back(nid);
    }
  }

  for (InstId old_id : old_cone) {
    if (!destroyInst(old_id)) {
      edit.message = "failed to destroy old cone instance";
      return edit;
    }
    edit.removed_insts.push_back(old_id);
  }

  for (NetId nid : candidate_old_internal_nets) {
    if (impl_->isValidNet(nid) && impl_->nets[nid].pins.empty()) {
      if (destroyNet(nid)) {
        edit.removed_nets.push_back(nid);
      }
    }
  }

  for (uint32_t ni = 0; ni < num_nodes; ++ni) {
    const auto& node = new_cone.nodes[ni];
    if (!impl_->isValidMaster(node.master)) {
      edit.message = "invalid master in MappedConeNode";
      return edit;
    }
    const std::string hint =
        node.name_hint.empty() ? (new_cone.name_prefix + "_g") : node.name_hint;
    const std::string iname = makeUniqueInstName(hint);
    const InstId iid =
        createInst(iname, node.master, node.location, Orient::kN, PlacementStatus::kPlaced);
    if (iid == kInvalidId) {
      edit.message = "failed to create mapped cone instance";
      return edit;
    }
    edit.created_insts.push_back(iid);

    for (const auto& [port_name, sig_idx] : node.input_connections) {
      if (sig_idx >= signal_net.size() || signal_net[sig_idx] == kInvalidId) {
        edit.message = "invalid signal index in MappedConeNode";
        return edit;
      }
      const PinId pin = findInstPin(iid, port_name);
      if (pin == kInvalidId || !connectPin(pin, signal_net[sig_idx])) {
        edit.message = "failed to connect mapped cone input pin";
        return edit;
      }
    }

    PinId out_pin = kInvalidId;
    if (!node.output_port_name.empty()) {
      out_pin = findInstPin(iid, node.output_port_name);
    } else {
      const uint32_t out_idx = impl_->findBufferSignalOutput(node.master);
      if (out_idx != kInvalidId) {
        out_pin = findInstPin(iid, impl_->masters[node.master].terms[out_idx].name);
      }
    }
    if (out_pin == kInvalidId || !connectPin(out_pin, signal_net[num_inputs + ni])) {
      edit.message = "failed to connect mapped cone output pin";
      return edit;
    }
  }

  for (size_t oi = 0; oi < new_cone.output_nets.size(); ++oi) {
    const uint32_t sig = new_cone.output_driver_signals[oi];
    if (sig >= signal_net.size()) {
      edit.message = "output driver signal out of range";
      return edit;
    }
    if (signal_net[sig] != new_cone.output_nets[oi]) {
      edit.message = "shared/feedthrough output driver signal requires explicit buffer node";
      return edit;
    }
  }

  tx.commit();
  edit.ok = true;
  return edit;
}

}  // namespace ieco
