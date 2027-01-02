// SPDX-License-Identifier: GPL-3.0-or-later
#include "OpenStaIncInternal.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <unordered_set>

#include "sta/ConcreteLibrary.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Network.hh"
#include "sta/PortDirection.hh"
#include "sta/Sequential.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"

namespace ieco {

using namespace opensta_detail;

namespace opensta_detail {

std::string toStaFlatEscapedName(std::string_view raw_name) {
  std::string out;
  out.reserve(raw_name.size() + 8);
  for (size_t i = 0; i < raw_name.size(); ++i) {
    const char c = raw_name[i];
    if (c == '\\' && i + 1 < raw_name.size()) {
      const char nxt = raw_name[i + 1];
      if (nxt == '/' || nxt == '[' || nxt == ']' || nxt == '\\') {
        out.push_back('\\');
        out.push_back(nxt);
        ++i;
        continue;
      }
      // Preserve other escapes as escaped char
      out.push_back(nxt);
      ++i;
      continue;
    }
    if (c == '/' || c == '[' || c == ']') {
      out.push_back('\\');
    }
    out.push_back(c);
  }
  return out;
}

}  // namespace opensta_detail

namespace {

sta::PortDirection* toStaPortDir(PinDir d) {
  switch (d) {
    case PinDir::kInput: return sta::PortDirection::input();
    case PinDir::kOutput: return sta::PortDirection::output();
    case PinDir::kInout: return sta::PortDirection::bidirect();
    default: return sta::PortDirection::unknown();
  }
}

bool cellHasLatchOrStatetable(const sta::LibertyCell* cell) {
  if (!cell || cell->statetable()) return true;
  for (const auto& seq : cell->sequentials()) {
    if (!seq.isRegister()) return true;
  }
  for (const auto* arcs : cell->timingArcSets()) {
    const auto* role = arcs ? arcs->role() : nullptr;
    if (role && (role->isLatchDtoQ() || role == sta::TimingRole::latchEnToQ() ||
                 role == sta::TimingRole::latchSetup() || role == sta::TimingRole::latchHold())) {
      return true;
    }
  }
  sta::LibertyCellPortBitIterator ports(cell);
  while (ports.hasNext()) {
    const auto* port = ports.next();
    if (port && port->isLatchData()) return true;
  }
  return false;
}

bool libertyPortCapsEqual(const sta::LibertyPort* a, const sta::LibertyPort* b) {
  if (!a || !b) return false;
  for (const auto* rf : {sta::RiseFall::rise(), sta::RiseFall::fall()}) {
    for (const auto* mm : {sta::MinMax::min(), sta::MinMax::max()}) {
      if (a->capacitance(rf, mm) != b->capacitance(rf, mm)) return false;
    }
  }
  return true;
}

// OpenSTA's equivalent-cell edit updates arc sets leaving input pins.
// Multi-output cells can also contain output-to-output arcs (e.g. carry
// to sum). Visit incoming edges of every pin, including both vertices of
// a bidirectional pin, without walking unrelated high-fanout wire loads.
// Validate the whole edit before changing the first edge so a speculative
// mismatch can fall back to the normal replacement path.
bool rebindInternalArcs(sta::Graph* graph, sta::ConcreteNetwork* network,
                        sta::Instance* inst, sta::LibertyCell* target) {
  if (!graph) return true;
  std::vector<std::pair<sta::Edge*, sta::TimingArcSet*>> updates;
  std::unique_ptr<sta::InstancePinIterator> pins(network->pinIterator(inst));
  while (pins->hasNext()) {
    sta::Vertex* vertex = nullptr;
    sta::Vertex* bidir = nullptr;
    graph->pinVertices(pins->next(), vertex, bidir);
    for (sta::Vertex* v : {vertex, bidir}) {
      if (!v) continue;
      sta::VertexInEdgeIterator edges(v, graph);
      while (edges.hasNext()) {
        auto* edge = edges.next();
        if (edge->isWire() || network->instance(edge->from(graph)->pin()) != inst) continue;
        auto* current = edge->timingArcSet();
        if (!current) return false;
        if (current->libertyCell() == target) continue;
        auto* replacement = target->findTimingArcSet(current);
        if (!replacement || replacement->arcCount() != current->arcCount()) return false;
        updates.emplace_back(edge, replacement);
      }
    }
  }
  for (const auto& [edge, arcs] : updates) edge->setTimingArcSet(arcs);
  return true;
}

bool isPhysicalOnlyMaster(const DesignView& design, MasterId mid) {
  return design.isMasterFiller(mid) || design.isMasterEndcap(mid) || design.isMasterWelltap(mid);
}

}  // namespace

// ============================================================================
// Slot Capacity & Pin Binding Helpers
// ============================================================================

void OpenStaIncBackend::ensureSlotCapacities() {
  const size_t n_insts = design_.numInstSlots();
  if (inst_to_sta_.size() < n_insts) {
    inst_to_sta_.resize(n_insts, nullptr);
    synced_inst_master_.resize(n_insts, kInvalidId);
    synced_inst_pins_.resize(n_insts);
  }

  const size_t n_nets = design_.numNetSlots();
  if (net_to_sta_.size() < n_nets) {
    net_to_sta_.resize(n_nets, nullptr);
    synced_net_pins_.resize(n_nets);
    cached_is_clk_net_.resize(n_nets, 0);
    for (int c = 0; c < 2; ++c) {
      rc_trees_[c].resize(n_nets);
      pi_elmore_backups_[c].resize(n_nets);
      has_rc_tree_[c].resize(n_nets, 0);
      rc_dirty_[c].resize(n_nets, 0);
    }
  }

  const size_t n_pins = design_.numPinSlots();
  if (pin_to_sta_.size() < n_pins) {
    pin_to_sta_.resize(n_pins, nullptr);
    synced_pin_net_.resize(n_pins, kInvalidId);
    synced_pin_net_pos_.resize(n_pins, kInvalidId);
    cached_pin_late_slew_.resize(n_pins, {kNegInf, kNegInf});
  }
}

void OpenStaIncBackend::trimReclaimedTailSlots() {
  // EcoTransaction::rollback() pops newly created trailing slots back to orig_*_slots.
  // Trim trailing dead/null slots here so the next paused-EventBus trial's prev_*_slots
  // scans rediscover newly created objects that reuse those indices.
  const size_t dv_insts = design_.numInstSlots();
  while (inst_to_sta_.size() > dv_insts && inst_to_sta_.back() == nullptr &&
         synced_inst_pins_.back().empty()) {
    inst_to_sta_.pop_back();
    synced_inst_master_.pop_back();
    synced_inst_pins_.pop_back();
  }
  const size_t dv_nets = design_.numNetSlots();
  while (net_to_sta_.size() > dv_nets && net_to_sta_.back() == nullptr &&
         synced_net_pins_.back().empty()) {
    net_to_sta_.pop_back();
    synced_net_pins_.pop_back();
    cached_is_clk_net_.pop_back();
    for (int c = 0; c < 2; ++c) {
      rc_trees_[c].pop_back();
      pi_elmore_backups_[c].pop_back();
      has_rc_tree_[c].pop_back();
      rc_dirty_[c].pop_back();
    }
  }
  const size_t dv_pins = design_.numPinSlots();
  while (pin_to_sta_.size() > dv_pins && pin_to_sta_.back() == nullptr &&
         synced_pin_net_.back() == kInvalidId) {
    pin_to_sta_.pop_back();
    synced_pin_net_.pop_back();
    if (synced_pin_net_pos_.size() > pin_to_sta_.size()) {
      synced_pin_net_pos_.pop_back();
    }
    if (cached_pin_late_slew_.size() > pin_to_sta_.size()) {
      cached_pin_late_slew_.pop_back();
    }
  }
}

void OpenStaIncBackend::bindInstancePins(InstId iid, sta::Instance* sta_inst) {
  if (!sta_inst || !concrete_net_ || iid >= synced_inst_pins_.size()) return;
  synced_inst_pins_[iid].clear();
  for (PinId pid : design_.instPins(iid)) {
    if (!design_.isPinAlive(pid) || pid >= pin_to_sta_.size()) continue;
    const std::string_view tname = design_.pinTermName(pid);
    sta::Pin* spin = concrete_net_->findPin(sta_inst, tname);
    if (!spin) {
      const std::string esc = toStaFlatEscapedName(tname);
      spin = concrete_net_->findPin(sta_inst, esc);
    }
    if (!spin) {
      const std::string unesc = unescapePortName(tname);
      spin = concrete_net_->findPin(sta_inst, unesc);
    }
    if (spin) {
      if (pin_to_sta_[pid] && pin_to_sta_[pid] != spin) {
        sta_pin_to_id_.erase(pin_to_sta_[pid]);
      }
      pin_to_sta_[pid] = spin;
      sta_pin_to_id_[spin] = pid;
      synced_inst_pins_[iid].push_back(pid);
    }
  }
}

void OpenStaIncBackend::unbindInstancePins(InstId iid) {
  if (iid >= synced_inst_pins_.size()) return;
  sta::Graph* graph = (ep_cache_valid_ && sta_) ? sta_->graph() : nullptr;
  for (PinId pid : synced_inst_pins_[iid]) {
    slew_viol_pins_.erase(pid);
    if (pid < pin_to_sta_.size() && pin_to_sta_[pid]) {
      sta::Pin* spin = pin_to_sta_[pid];
      if (graph) {
        if (sta::Vertex* lv = graph->pinLoadVertex(spin)) eraseCachedEndpointVertex(lv);
        if (sta::Vertex* dv = graph->pinDrvrVertex(spin)) eraseCachedEndpointVertex(dv);
      }
      sta_pin_to_id_.erase(spin);
      pin_to_sta_[pid] = nullptr;
      synced_pin_net_[pid] = kInvalidId;
      if (pid < synced_pin_net_pos_.size()) synced_pin_net_pos_[pid] = kInvalidId;
    }
  }
  synced_inst_pins_[iid].clear();
}

// ============================================================================
// Initial DesignView -> ConcreteNetwork Builder (invoked by linkDesign)
// ============================================================================

sta::Instance* OpenStaIncBackend::buildConcreteNetworkFromDesign(std::string_view top_cell_name) {
  if (!concrete_net_) return nullptr;
  ensureSlotCapacities();

  const std::string top_name = top_cell_name.empty() ? "top" : std::string(top_cell_name);
  sta::Library* design_lib = concrete_net_->makeLibrary("ieco_design", "");
  sta::Cell* top_cell = concrete_net_->makeCell(design_lib, top_name, /*is_leaf=*/false, "");

  // 1. Collect top-level IO ports and register them on top_cell
  struct IoPortRec {
    PinId pid = kInvalidId;
    std::string port_name;
    PinDir dir = PinDir::kUnknown;
  };
  std::vector<IoPortRec> io_ports;
  const uint32_t n_pins = design_.numPinSlots();
  for (PinId pid = 0; pid < n_pins; ++pid) {
    if (!design_.isPinAlive(pid) || !design_.pinIsIoPort(pid)) continue;
    const std::string pname = unescapePortName(design_.pinName(pid));
    if (pname.empty()) continue;
    sta::Port* port = concrete_net_->findPort(top_cell, pname);
    if (!port) {
      port = concrete_net_->makePort(top_cell, pname);
      concrete_net_->setDirection(port, toStaPortDir(design_.pinDir(pid)));
    }
    io_ports.push_back({pid, pname, design_.pinDir(pid)});
  }

  // Group flat bus IO bits (e.g. din[0]..din[7]) into bus ports din[7:0] for SDC compatibility.
  concrete_net_->groupBusPorts(top_cell, [](std::string_view) { return true; });

  // 2. Create top instance and its port pins
  sta::Instance* top = concrete_net_->makeInstance(top_cell, "", nullptr);
  concrete_net_->makePins(top);
  top_inst_ = top;

  // Bind IO PinIds -> OpenSTA top pins
  for (const auto& rec : io_ports) {
    sta::Pin* spin = concrete_net_->findPin(top, rec.port_name);
    if (!spin) {
      const std::string esc = toStaFlatEscapedName(rec.port_name);
      spin = concrete_net_->findPin(top, esc);
    }
    if (spin) {
      pin_to_sta_[rec.pid] = spin;
      sta_pin_to_id_[spin] = rec.pid;
    }
  }

  // 3. Create all alive signal/clock nets under top_inst
  const uint32_t n_nets = design_.numNetSlots();
  for (NetId nid = 0; nid < n_nets; ++nid) {
    if (!design_.isNetAlive(nid)) continue;
    const std::string esc_net = toStaFlatEscapedName(design_.netName(nid));
    sta::Net* snet = concrete_net_->findNet(top, esc_net);
    if (!snet) {
      snet = concrete_net_->makeNet(esc_net, top);
    }
    net_to_sta_[nid] = snet;
  }

  // 4. Connect top-level IO pins to their nets (creates ConcreteTerm on each IO pin)
  for (const auto& rec : io_ports) {
    const NetId nid = design_.pinNet(rec.pid);
    if (nid == kInvalidId || nid >= net_to_sta_.size() || !net_to_sta_[nid]) continue;
    sta::Pin* spin = pin_to_sta_[rec.pid];
    if (!spin) continue;
    sta::Port* sport = concrete_net_->port(spin);
    if (!sport) continue;
    sta::Pin* connected = concrete_net_->connect(top, sport, net_to_sta_[nid]);
    if (connected) {
      pin_to_sta_[rec.pid] = connected;
      sta_pin_to_id_[connected] = rec.pid;
      synced_pin_net_[rec.pid] = nid;
      synced_pin_net_pos_[rec.pid] = static_cast<uint32_t>(synced_net_pins_[nid].size());
      synced_net_pins_[nid].push_back(rec.pid);
    }
  }

  // 5. Create all alive Liberty-backed leaf instances and connect their signal pins
  const uint32_t n_insts = design_.numInstSlots();
  for (InstId iid = 0; iid < n_insts; ++iid) {
    if (!design_.isInstAlive(iid)) continue;
    const MasterId mid = design_.instMaster(iid);
    if (mid == kInvalidId || isPhysicalOnlyMaster(design_, mid)) continue;
    sta::LibertyCell* lcell = linkCell(mid);
    if (!lcell) continue;

    const std::string esc_inst = toStaFlatEscapedName(design_.instName(iid));
    sta::Instance* sinst = concrete_net_->makeInstance(lcell, esc_inst, top);
    concrete_net_->makePins(sinst);
    inst_to_sta_[iid] = sinst;
    synced_inst_master_[iid] = mid;
    bindInstancePins(iid, sinst);

    for (PinId pid : design_.instPins(iid)) {
      if (!design_.isPinAlive(pid) || pid >= pin_to_sta_.size()) continue;
      const NetId nid = design_.pinNet(pid);
      if (nid == kInvalidId || nid >= net_to_sta_.size() || !net_to_sta_[nid]) continue;
      sta::Pin* spin = pin_to_sta_[pid];
      if (!spin) continue;
      sta::Port* sport = concrete_net_->port(spin);
      if (!sport) continue;
      sta::Pin* connected = concrete_net_->connect(sinst, sport, net_to_sta_[nid]);
      if (connected) {
        if (connected != spin) {
          sta_pin_to_id_.erase(spin);
          pin_to_sta_[pid] = connected;
          sta_pin_to_id_[connected] = pid;
        }
        synced_pin_net_[pid] = nid;
        synced_pin_net_pos_[pid] = static_cast<uint32_t>(synced_net_pins_[nid].size());
        synced_net_pins_[nid].push_back(pid);
      }
    }
  }

  return top;
}

// ============================================================================
// Exact Incremental DesignView -> OpenSTA Delta Sync
// (Handles both normal EventBus edits AND paused EventBus TrialScope edits!)
// ============================================================================

bool OpenStaIncBackend::isExplicitLinkLiveInstValid(InstId iid) const {
  if (config_.link_lib_paths.empty() || iid == kInvalidId || !design_.isInstAlive(iid)) return true;
  const MasterId mid = design_.instMaster(iid);
  const bool has_signal_pin = std::ranges::any_of(design_.instPins(iid), [&](PinId pin) {
    return design_.isPinAlive(pin);
  });
  if (mid == kInvalidId || mid >= master_caches_.size()) return !has_signal_pin;
  const auto& mc = master_caches_[mid];
  if (has_signal_pin && !mc.link_cell && !mc.lib_cell[0] && !mc.lib_cell[1]) return false;
  if ((mc.link_cell && !mc.lib_cell[0]) || (!mc.link_cell && (mc.lib_cell[0] || mc.lib_cell[1]))) return false;
  return true;
}

bool OpenStaIncBackend::validateLiveInstOrDetach(InstId iid) {
  if (isExplicitLinkLiveInstValid(iid)) return true;
  std::cerr << "[iECO-OpenSTA] live signal master violates explicit link/corner Liberty during sync: "
            << design_.instName(iid) << " (master " << design_.instMaster(iid) << ")\n";
  detach();
  return false;
}

bool OpenStaIncBackend::syncDesignDeltaToSta(const std::unordered_set<InstId>& extra_insts,
                                             const std::unordered_set<NetId>& extra_nets,
                                             bool record_in_trial, bool allow_fast_swap) {
  if (!attached_ || !sta_ || !concrete_net_ || !top_inst_) return false;

  const size_t prev_inst_slots = inst_to_sta_.size();
  const size_t prev_net_slots = net_to_sta_.size();
  const size_t prev_pin_slots = pin_to_sta_.size();
  ensureSlotCapacities();

  // 1. Strictly O(|actual edits|) delta collection — NEVER blindly expand across nets to all
  // sibling instances (which would explode into clock nets / thousands of FFs on 1-cell trials!).
  std::unordered_set<NetId> inspect_nets;
  inspect_nets.reserve(dirty_nets_.size() + extra_nets.size() + 8);
  std::vector<NetId> net_queue;
  net_queue.reserve(dirty_nets_.size() + extra_nets.size() + 8);
  auto enqueueInspectNet = [&](NetId nid) {
    if (nid != kInvalidId && inspect_nets.insert(nid).second) {
      net_queue.push_back(nid);
    }
  };
  for (NetId nid : dirty_nets_) enqueueInspectNet(nid);
  for (NetId nid : extra_nets) enqueueInspectNet(nid);
  const size_t scan_net_start =
      (!trial_stack_.empty()) ? std::min(prev_net_slots, trial_stack_.back().orig_net_slots)
                              : prev_net_slots;
  for (size_t nid = scan_net_start; nid < net_to_sta_.size(); ++nid) {
    enqueueInspectNet(static_cast<NetId>(nid));
  }

  std::unordered_set<InstId> changed_insts;
  changed_insts.reserve(dirty_insts_.size() + extra_insts.size() + 8);
  auto checkAddInst = [&](InstId iid) -> bool {
    if (iid == kInvalidId || iid >= inst_to_sta_.size()) return false;
    const bool dv_alive = design_.isInstAlive(iid);
    const MasterId cur_mid = dv_alive ? design_.instMaster(iid) : kInvalidId;
    const bool sta_alive = (inst_to_sta_[iid] != nullptr);
    const bool is_phys =
        (dv_alive && cur_mid != kInvalidId && isPhysicalOnlyMaster(design_, cur_mid));
    const bool should_exist = (dv_alive && !is_phys && cur_mid != kInvalidId &&
                               linkCell(cur_mid) != nullptr);
    if (should_exist != sta_alive || (should_exist && synced_inst_master_[iid] != cur_mid)) {
      return changed_insts.insert(iid).second;
    }
    return false;
  };

  for (InstId iid : dirty_insts_) checkAddInst(iid);
  for (InstId iid : extra_insts) checkAddInst(iid);
  const size_t scan_inst_start =
      (!trial_stack_.empty()) ? std::min(prev_inst_slots, trial_stack_.back().orig_inst_slots)
                              : prev_inst_slots;
  for (size_t iid = scan_inst_start; iid < inst_to_sta_.size(); ++iid) {
    checkAddInst(static_cast<InstId>(iid));
  }

  // Newly created pins (e.g., paused-EventBus buffer insert / clone)
  std::unordered_set<PinId> changed_pins;
  changed_pins.reserve(16);
  const size_t scan_pin_start =
      (!trial_stack_.empty()) ? std::min(prev_pin_slots, trial_stack_.back().orig_pin_slots)
                              : prev_pin_slots;
  for (size_t pid = scan_pin_start; pid < pin_to_sta_.size(); ++pid) {
    if (!design_.isPinAlive(static_cast<PinId>(pid)) && synced_pin_net_[pid] == kInvalidId) {
      continue;
    }
    changed_pins.insert(static_cast<PinId>(pid));
    if (synced_pin_net_[pid] != kInvalidId) enqueueInspectNet(synced_pin_net_[pid]);
    if (design_.isPinAlive(static_cast<PinId>(pid))) {
      const InstId iid = design_.pinInst(static_cast<PinId>(pid));
      if (iid != kInvalidId) checkAddInst(iid);
      const NetId nid = design_.pinNet(static_cast<PinId>(pid));
      if (nid != kInvalidId) enqueueInspectNet(nid);
    }
  }

  // Check explicit/dirty/changed instances' pins for pin-swaps or connectivity changes
  auto checkInstPinDelta = [&](InstId iid) {
    if (iid == kInvalidId || iid >= inst_to_sta_.size()) return;
    const bool alive = design_.isInstAlive(iid);
    for (PinId pid : synced_inst_pins_[iid]) {
      if (pid >= synced_pin_net_.size()) continue;
      const NetId cur_nid = (alive && design_.isPinAlive(pid)) ? design_.pinNet(pid) : kInvalidId;
      if (cur_nid != synced_pin_net_[pid]) {
        changed_pins.insert(pid);
        if (synced_pin_net_[pid] != kInvalidId) enqueueInspectNet(synced_pin_net_[pid]);
        if (cur_nid != kInvalidId) enqueueInspectNet(cur_nid);
      }
    }
    if (alive) {
      for (PinId pid : design_.instPins(iid)) {
        if (pid >= synced_pin_net_.size()) continue;
        const NetId cur_nid = design_.isPinAlive(pid) ? design_.pinNet(pid) : kInvalidId;
        if (cur_nid != synced_pin_net_[pid]) {
          changed_pins.insert(pid);
          if (synced_pin_net_[pid] != kInvalidId) enqueueInspectNet(synced_pin_net_[pid]);
          if (cur_nid != kInvalidId) enqueueInspectNet(cur_nid);
        }
      }
    }
  };
  for (InstId iid : dirty_insts_) checkInstPinDelta(iid);
  for (InstId iid : extra_insts) checkInstPinDelta(iid);
  for (InstId iid : changed_insts) checkInstPinDelta(iid);

  // Inspect ONLY inspect_nets for actual pin-connectivity or incident-instance deltas
  // WITHOUT pulling untouched sibling instances or their clock nets into changed_insts!
  for (size_t i = 0; i < net_queue.size(); ++i) {
    const NetId nid = net_queue[i];
    if (nid >= net_to_sta_.size()) continue;
    const bool dv_net_alive = design_.isNetAlive(nid);
    const bool sta_net_alive = (net_to_sta_[nid] != nullptr);
    const auto dv_pins = dv_net_alive ? design_.netPins(nid) : std::vector<PinId>{};
    // Fast skip for huge clock nets whose liveness and pin count are unchanged,
    // UNLESS explicitly dirtied (e.g. paused-callback equal-cardinality clock-net swap)
    // or identified by the topology mutation log, including inside a trial.
    if (dirty_nets_.count(nid) == 0 && extra_nets.count(nid) == 0 &&
        isClockNetEffective(nid) && dv_net_alive == sta_net_alive &&
        dv_pins.size() == synced_net_pins_[nid].size()) {
      continue;
    }
    for (PinId pid : synced_net_pins_[nid]) {
      if (pid >= pin_to_sta_.size()) continue;
      const bool p_alive = design_.isPinAlive(pid);
      const InstId iid = design_.pinInst(pid);
      const bool i_alive =
          design_.pinIsIoPort(pid) || (iid != kInvalidId && design_.isInstAlive(iid));
      const NetId cur_nid = (p_alive && i_alive) ? design_.pinNet(pid) : kInvalidId;
      if (cur_nid != nid) {
        changed_pins.insert(pid);
        if (cur_nid != kInvalidId) enqueueInspectNet(cur_nid);
      }
      if (!design_.pinIsIoPort(pid) && iid != kInvalidId) {
        if (checkAddInst(iid)) checkInstPinDelta(iid);
      }
    }
    for (PinId pid : dv_pins) {
      if (pid >= pin_to_sta_.size()) continue;
      if (synced_pin_net_[pid] != nid) {
        changed_pins.insert(pid);
        if (synced_pin_net_[pid] != kInvalidId) enqueueInspectNet(synced_pin_net_[pid]);
      }
      if (!design_.pinIsIoPort(pid)) {
        const InstId iid = design_.pinInst(pid);
        if (iid != kInvalidId) {
          if (checkAddInst(iid)) checkInstPinDelta(iid);
        }
      }
    }
  }

  // A newly live unmodeled master can have neither a linked cell nor an STA
  // instance, so changed_insts alone cannot identify every violation.
  if (!config_.link_lib_paths.empty()) {
    for (InstId iid : dirty_insts_)
      if (!validateLiveInstOrDetach(iid)) return false;
    for (InstId iid : extra_insts)
      if (!validateLiveInstOrDetach(iid)) return false;
    for (InstId iid : changed_insts)
      if (!validateLiveInstOrDetach(iid)) return false;
    for (size_t iid = scan_inst_start; iid < inst_to_sta_.size(); ++iid)
      if (!validateLiveInstOrDetach(static_cast<InstId>(iid))) return false;
    for (PinId pid : changed_pins)
      if (!design_.pinIsIoPort(pid) && !validateLiveInstOrDetach(design_.pinInst(pid))) return false;
  }

  std::unordered_set<NetId> topo_changed_nets;

  // O(1) indexed swap-pop removal from synced_net_pins_[old_nid] (avoids O(F^2) std::find on
  // mega-fanout HFN splits/rollbacks).
  auto unlinkSyncedNetPin = [&](PinId pid, NetId old_nid) {
    if (old_nid == kInvalidId || old_nid >= synced_net_pins_.size()) return;
    auto& vec = synced_net_pins_[old_nid];
    uint32_t idx = (pid < synced_pin_net_pos_.size()) ? synced_pin_net_pos_[pid] : kInvalidId;
    if (idx >= vec.size() || vec[idx] != pid) {
      auto it = std::find(vec.begin(), vec.end(), pid);
      idx = (it != vec.end()) ? static_cast<uint32_t>(std::distance(vec.begin(), it))
                              : kInvalidId;
    }
    if (idx != kInvalidId) {
      const uint32_t last = static_cast<uint32_t>(vec.size() - 1);
      if (idx != last) {
        const PinId moved = vec[last];
        vec[idx] = moved;
        if (moved < synced_pin_net_pos_.size()) synced_pin_net_pos_[moved] = idx;
      }
      vec.pop_back();
    }
    if (pid < synced_pin_net_pos_.size()) synced_pin_net_pos_[pid] = kInvalidId;
  };

  auto shouldInvalidateTopoNet = [&](NetId nid, PinId pid) -> bool {
    if (nid == kInvalidId) return false;
    if (isClockNetEffective(nid) && !propagated_clock_ &&
        design_.pinDir(pid) != PinDir::kOutput) {
      return false;
    }
    return true;
  };

  auto portsMatch = [&](sta::Cell* cur_cell, sta::Cell* target_cell) -> bool {
    if (!cur_cell || !target_cell ||
        concrete_net_->portBitCount(cur_cell) != concrete_net_->portBitCount(target_cell)) {
      return false;
    }
    bool match = true;
    sta::CellPortBitIterator* pbit = concrete_net_->portBitIterator(cur_cell);
    while (pbit->hasNext()) {
      sta::Port* cp = pbit->next();
      if (!concrete_net_->findPort(target_cell, concrete_net_->name(cp))) {
        match = false;
        break;
      }
    }
    delete pbit;
    return match;
  };

  bool any_dv_delta_applied = false;
  std::unordered_set<NetId> pin_swap_nets;

  auto snapshotNetRcForActiveTrials = [&](NetId nid) {
    if (!record_in_trial || nid == kInvalidId) return;
    for (auto& tf : trial_stack_) {
      if (nid < tf.orig_net_slots && tf.saved_rc.find(nid) == tf.saved_rc.end()) {
        tf.saved_rc.emplace(nid, captureTrialRcSnapshot(nid));
      }
      tf.saved_rc_invalidated = false;
      tf.touched_nets.insert(nid);
    }
  };

  // Phase A: Disconnect pins whose net changed or whose inst/net was destroyed
  for (PinId pid : changed_pins) {
    if (pid >= pin_to_sta_.size()) continue;
    const NetId old_nid = synced_pin_net_[pid];
    if (old_nid == kInvalidId) continue;
    const bool pin_alive = design_.isPinAlive(pid);
    const InstId iid = design_.pinInst(pid);
    const bool inst_alive =
        design_.pinIsIoPort(pid) || (iid != kInvalidId && design_.isInstAlive(iid));
    const NetId new_nid = (pin_alive && inst_alive) ? design_.pinNet(pid) : kInvalidId;
    if (new_nid != old_nid) {
      snapshotNetRcForActiveTrials(old_nid);
      if (new_nid != kInvalidId) snapshotNetRcForActiveTrials(new_nid);
      if (sta::Pin* spin = pin_to_sta_[pid]) {
        invalidateGenclksIfPinOrPropCapTouched(spin);
        sta_->disconnectPin(spin);
      }
      unlinkSyncedNetPin(pid, old_nid);
      synced_pin_net_[pid] = kInvalidId;
      any_dv_delta_applied = true;
      pin_swap_nets.insert(old_nid);
      if (new_nid != kInvalidId) pin_swap_nets.insert(new_nid);
      if (shouldInvalidateTopoNet(old_nid, pid)) topo_changed_nets.insert(old_nid);
      if (shouldInvalidateTopoNet(new_nid, pid)) topo_changed_nets.insert(new_nid);
      if (record_in_trial && !trial_stack_.empty()) {
        trial_stack_.back().had_structural_mutation = true;
        trial_stack_.back().structural_preamble_dirty = true;
      }
    }
  }

  // Phase B: Delete destroyed instances (all their pins were disconnected in Phase A)
  for (InstId iid : changed_insts) {
    if (iid >= inst_to_sta_.size() || !inst_to_sta_[iid]) continue;
    const bool alive = design_.isInstAlive(iid);
    const MasterId cur_mid = alive ? design_.instMaster(iid) : kInvalidId;
    sta::LibertyCell* cur_lcell =
        (alive && cur_mid != kInvalidId && !isPhysicalOnlyMaster(design_, cur_mid))
            ? linkCell(cur_mid)
            : nullptr;
    if (!alive || !cur_lcell) {
      // Ensure every pin of this instance is disconnected before deleteInstance
      // (use synced_inst_pins_ because DesignView::instPins() returns empty on dead insts!)
      for (PinId pid : synced_inst_pins_[iid]) {
        if (record_in_trial && !trial_stack_.empty()) {
          savePinSlewForTrial(trial_stack_.back(), pid);
        }
        slew_viol_pins_.erase(pid);
        if (pid < cached_pin_late_slew_.size()) {
          cached_pin_late_slew_[pid] = {kNegInf, kNegInf};
        }
        if (pid < pin_to_sta_.size() && synced_pin_net_[pid] != kInvalidId) {
          const NetId old_nid = synced_pin_net_[pid];
          snapshotNetRcForActiveTrials(old_nid);
          if (pin_to_sta_[pid]) {
            invalidateGenclksIfPinOrPropCapTouched(pin_to_sta_[pid]);
            sta_->disconnectPin(pin_to_sta_[pid]);
          }
          if (shouldInvalidateTopoNet(old_nid, pid)) topo_changed_nets.insert(old_nid);
          unlinkSyncedNetPin(pid, old_nid);
          synced_pin_net_[pid] = kInvalidId;
        }
      }
      sta::Instance* sinst = inst_to_sta_[iid];
      any_dv_delta_applied = true;
      if (record_in_trial && !trial_stack_.empty() && iid < trial_stack_.back().orig_inst_slots) {
        // Soft-delete pre-existing instances during speculative trials: all pins are already
        // disconnected from OpenSTA nets (zero electrical/timing effect), while keeping sinst's
        // Vertex + Search arrival/required paths alive so rollback reconnects in O(1) without
        // invalidating the read-only baseline! Permanent deleteInstance runs on commit.
        invalidateGenclksIfInstOrPropCapTouched(sinst);
        trial_stack_.back().soft_deleted_insts.insert(iid);
        trial_stack_.back().had_structural_mutation = true;
        trial_stack_.back().structural_preamble_dirty = true;
      } else {
        for (PinId pid : synced_inst_pins_[iid]) {
          clk_latency_offsets_.erase(pid);
        }
        unbindInstancePins(iid);
        retireStaInstance(sinst);
        inst_to_sta_[iid] = nullptr;
        synced_inst_master_[iid] = kInvalidId;
        if (record_in_trial && !trial_stack_.empty()) {
          trial_stack_.back().had_structural_mutation = true;
          trial_stack_.back().structural_preamble_dirty = true;
        }
      }
    }
  }

  // Phase C: Delete destroyed nets
  for (NetId nid : inspect_nets) {
    if (nid >= net_to_sta_.size() || !net_to_sta_[nid]) continue;
    if (!design_.isNetAlive(nid)) {
      // Save pre-deletion RC/SPEF snapshot into active trial frames before clearing so a
      // rolled-back deleted original net recovers its exact RC/SPEF, while reclaimed tail slots
      // never see stale parasitics.
      if (record_in_trial && !trial_stack_.empty()) {
        snapshotNetRcForActiveTrials(nid);
      } else if (!record_in_trial && design_.currentTransactionId() != 0) {
        materializeSpefNetIfNeeded(nid);
      }
      sta::Net* snet = net_to_sta_[nid];
      if (late_parasitics_) late_parasitics_->deleteParasitics(snet);
      if (early_parasitics_ && early_parasitics_ != late_parasitics_) {
        early_parasitics_->deleteParasitics(snet);
      }
      invalidateGenclksIfNetTouched(snet);
      sta_->deleteNet(snet);
      any_dv_delta_applied = true;
      net_to_sta_[nid] = nullptr;
      for (PinId old_p : synced_net_pins_[nid]) {
        if (old_p < synced_pin_net_pos_.size()) synced_pin_net_pos_[old_p] = kInvalidId;
      }
      synced_net_pins_[nid].clear();
      // A query can synchronize an open EcoTransaction without a timing
      // trial. Keep the tree on the tombstone in case rollback revives it.
      for (int c = 0; c < 2; ++c) {
        if (record_in_trial || !design_.currentTransactionId()) {
          rc_trees_[c][nid].reset();
          pi_elmore_backups_[c][nid].reset();
          has_rc_tree_[c][nid] = 0;
        }
        rc_dirty_[c][nid] = 0;
      }
      if (record_in_trial && !trial_stack_.empty()) {
        auto& tf = trial_stack_.back();
        if (tf.saved_cap_viol.find(nid) == tf.saved_cap_viol.end()) {
          tf.saved_cap_viol[nid] = (cap_viol_nets_.count(nid) > 0);
        }
        if (tf.saved_fo_viol.find(nid) == tf.saved_fo_viol.end()) {
          tf.saved_fo_viol[nid] = (fo_viol_nets_.count(nid) > 0);
        }
      }
      cap_viol_nets_.erase(nid);
      fo_viol_nets_.erase(nid);
      topo_changed_nets.erase(nid);
      if (record_in_trial && !trial_stack_.empty()) {
        trial_stack_.back().had_structural_mutation = true;
      trial_stack_.back().structural_preamble_dirty = true;
      }
    }
  }

  // Phase D: Create newly alive nets
  std::unordered_set<NetId> newly_created_nets;
  for (NetId nid : inspect_nets) {
    if (nid >= net_to_sta_.size() || net_to_sta_[nid]) continue;
    if (!design_.isNetAlive(nid)) continue;
    const std::string esc_net = toStaFlatEscapedName(design_.netName(nid));
    sta::Net* snet = concrete_net_->findNet(top_inst_, esc_net);
    if (!snet) {
      snet = concrete_net_->makeNet(esc_net, top_inst_);
    }
    net_to_sta_[nid] = snet;
    any_dv_delta_applied = true;
    topo_changed_nets.insert(nid);
    newly_created_nets.insert(nid);
    if (has_rc_tree_[0][nid] || pi_elmore_backups_[0][nid]) {
      rc_dirty_[0][nid] = 1;
    }
    if (split_corner_parasitics_ && (has_rc_tree_[1][nid] || pi_elmore_backups_[1][nid])) {
      rc_dirty_[1][nid] = 1;
    }
    if (record_in_trial && !trial_stack_.empty()) {
      trial_stack_.back().had_structural_mutation = true;
      trial_stack_.back().structural_preamble_dirty = true;
    }
  }

  // Phase E: Create newly alive instances OR replaceCell on master-changed instances
  for (InstId iid : changed_insts) {
    if (iid >= inst_to_sta_.size() || !design_.isInstAlive(iid)) continue;
    const MasterId cur_mid = design_.instMaster(iid);
    if (cur_mid == kInvalidId || isPhysicalOnlyMaster(design_, cur_mid)) continue;
    sta::LibertyCell* target_lcell = linkCell(cur_mid);
    if (!target_lcell) continue;

    if (!inst_to_sta_[iid]) {
      const std::string esc_inst = toStaFlatEscapedName(design_.instName(iid));
      // Guard against name collision with any soft-deleted or tombstoned instance still in
      // top_inst_->children_: evicting a live/soft-deleted/tombstoned child would orphan its
      // vertices from VertexIterator (breaking Search::deletePaths -> dangling TagGroup* UAF!).
      // If a soft-deleted child owns an SDC clock definition or pin-level clock annotation
      // during a speculative trial, keep it intact for rollback and disambiguate the trial name.
      std::string sta_inst_name = esc_inst;
      if (sta::Instance* colliding = concrete_net_->findChild(top_inst_, esc_inst)) {
        bool preserve_colliding = tombstoned_sta_insts_.count(colliding) > 0;
        if (!preserve_colliding) {
          for (auto& tf : trial_stack_) {
            for (auto it = tf.soft_deleted_insts.begin(); it != tf.soft_deleted_insts.end(); ++it) {
              const InstId old_iid = *it;
              if (old_iid < inst_to_sta_.size() && inst_to_sta_[old_iid] == colliding) {
                if (record_in_trial && (instOwnsClockDefinitionPin(colliding) ||
                                        instHasPinClockAnnotation(colliding))) {
                  preserve_colliding = true;
                } else {
                  unbindInstancePins(old_iid);
                  retireStaInstance(colliding);
                  inst_to_sta_[old_iid] = nullptr;
                  synced_inst_master_[old_iid] = kInvalidId;
                  tf.soft_deleted_insts.erase(it);
                  rollback_baseline_valid_ = false;
                  if (tombstoned_sta_insts_.count(colliding) > 0) preserve_colliding = true;
                  colliding = nullptr;
                }
                break;
              }
            }
            if (!colliding || preserve_colliding) break;
          }
        }
        if (preserve_colliding || concrete_net_->findChild(top_inst_, sta_inst_name) != nullptr) {
          sta_inst_name = makeUniqueStaChildName(esc_inst);
        }
      }
      sta::Instance* sinst = sta_->makeInstance(sta_inst_name.c_str(), target_lcell, top_inst_);
      any_dv_delta_applied = true;
      inst_to_sta_[iid] = sinst;
      synced_inst_master_[iid] = cur_mid;
      bindInstancePins(iid, sinst);
      for (PinId pid : design_.instPins(iid)) changed_pins.insert(pid);
      if (record_in_trial && !trial_stack_.empty()) {
        trial_stack_.back().had_structural_mutation = true;
      trial_stack_.back().structural_preamble_dirty = true;
      }
    } else if (synced_inst_master_[iid] != cur_mid) {
      any_dv_delta_applied = true;
      sta::Instance* sinst = inst_to_sta_[iid];
      sta::Cell* cur_cell = concrete_net_->cell(sinst);
      sta::Cell* target_cell = concrete_net_->cell(target_lcell);
      const bool same_ports = portsMatch(cur_cell, target_cell);
      if (same_ports) {
        // Defer Search invalidation for equivalent logic and edge-triggered FFs.
        // Clock sources and transparent storage need the normal replacement path.
        const MasterId prev_mid = synced_inst_master_[iid];
        sta::LibertyCell* from_lcell = concrete_net_->libertyCell(sinst);
        auto drives_clock = [&] {
          for (PinId pid : design_.instPins(iid)) {
            const PinDir dir = design_.pinDir(pid);
            if ((dir == PinDir::kOutput || dir == PinDir::kInout) &&
                isClockNetEffective(design_.pinNet(pid))) return true;
          }
          return false;
        };
        bool did_fast_swap = false;
        if (allow_fast_swap && record_in_trial && !trial_stack_.empty() && sta_->graph() &&
            !isMasterMacro(cur_mid) && !isMasterMacro(prev_mid) &&
            !isMasterClockGating(cur_mid) && !isMasterClockGating(prev_mid) &&
            from_lcell && !from_lcell->isMacro() && !target_lcell->isMacro() &&
            !from_lcell->isClockGate() && !target_lcell->isClockGate() &&
            !cellHasLatchOrStatetable(from_lcell) && !cellHasLatchOrStatetable(target_lcell) &&
            sta::equivCellsArcs(from_lcell, target_lcell) &&
            !(has_generated_clocks_ && genclk_cache_.valid &&
              (instTouchesGenclks(sinst) ||
               (genclk_cache_.any_propagated_genclk && instAffectsPropagatedGenclk(sinst)))) &&
            !instOwnsClockDefinitionPin(sinst) && !instHasPinClockAnnotation(sinst) && !drives_clock()) {
          auto& tf = trial_stack_.back();
          bool already_recorded = false;
          for (const auto& sw : tf.fast_equiv_swaps) {
            if (sw.iid == iid) {
              already_recorded = true;
              break;
            }
          }
          if (applyFastEquivSwapInPlace(iid, sinst, cur_mid, target_cell, target_lcell,
                                        /*invalidate_small_input_pi=*/true)) {
            if (!already_recorded) {
              tf.fast_equiv_swaps.push_back({iid, sinst, prev_mid, cur_cell, from_lcell});
            }
            did_fast_swap = true;
          }
        }
        if (!did_fast_swap) {
          // Sta::replaceCell already invalidates input net drivers (when cap changed, skipping
          // ideal clock pins) + reduced parasitics on input nets + output driver delay.
          // Non-equiv replaceCell also deletes internal instance edges; invalidate Genclks first
          // if this instance touches any generated-clock fanin/source path or propagated load net.
          invalidateGenclksIfInstOrPropCapTouched(sinst);
          // replaceCell drops input Pi models. Only standalone R_NET models
          // lack a detailed network from which to regenerate them.
          std::vector<std::pair<NetId, SavedRcSnapshot>> preserved_rnet_in_nets;
          if (had_spef_loaded_) {
            std::unordered_set<NetId> seen;
            for (PinId pid : design_.instPins(iid)) {
              const PinDir dir = design_.pinDir(pid);
              if (dir != PinDir::kInput && dir != PinDir::kInout) continue;
              const NetId nid = design_.pinNet(pid);
              if (nid == kInvalidId || nid >= net_to_sta_.size() || !net_to_sta_[nid] ||
                  !seen.insert(nid).second) continue;
              SavedRcSnapshot snap;
              for (int c = 0; c < (split_corner_parasitics_ ? 2 : 1); ++c) {
                auto* par = c == 0 ? late_parasitics_ : early_parasitics_;
                if (par && !has_rc_tree_[c][nid] && !rc_dirty_[c][nid] &&
                    !par->findParasiticNetwork(net_to_sta_[nid])) {
                  captureCornerSpef(nid, c, par, snap);
                }
              }
              if (snap.spef_pi_elmore[0].empty() && snap.spef_pi_elmore[1].empty()) continue;
              snapshotNetRcForActiveTrials(nid);
              preserved_rnet_in_nets.emplace_back(nid, std::move(snap));
            }
          }
          sta_->replaceCell(sinst, target_lcell);
          if (!rebindInternalArcs(sta_->graph(), concrete_net_, sinst, target_lcell)) {
            throw std::runtime_error("OpenSTA could not rebind internal arcs for " +
                                     std::string(design_.instName(iid)));
          }
          synced_inst_master_[iid] = cur_mid;
          bindInstancePins(iid, sinst);
          for (const auto& [nid, snap] : preserved_rnet_in_nets) {
            if (!snap.spef_pi_elmore[0].empty()) {
              restoreSpefSnapshotToParasitics(nid, 0, snap, late_parasitics_);
            }
            if (split_corner_parasitics_ && early_parasitics_ && !snap.spef_pi_elmore[1].empty()) {
              restoreSpefSnapshotToParasitics(nid, 1, snap, early_parasitics_);
            }
          }
          for (PinId pid : design_.instPins(iid)) {
            const PinDir dir = design_.pinDir(pid);
            if ((dir == PinDir::kOutput || dir == PinDir::kInout) && pid < pin_to_sta_.size() && pin_to_sta_[pid]) {
              sta_->delaysInvalidFrom(pin_to_sta_[pid]);
            }
          }
        }
      } else {
        // Safe fallback if port bit count or port names differ (e.g. single-output Y <-> Z remap):
        // mark structural mutation so active TrialScope uses full rollback/levelize cleanly!
        if (record_in_trial && !trial_stack_.empty()) {
          trial_stack_.back().had_structural_mutation = true;
      trial_stack_.back().structural_preamble_dirty = true;
        }
        for (PinId pid : synced_inst_pins_[iid]) {
          if (pid < pin_to_sta_.size() && synced_pin_net_[pid] != kInvalidId) {
            const NetId old_nid = synced_pin_net_[pid];
            snapshotNetRcForActiveTrials(old_nid);
            if (pin_to_sta_[pid]) {
              invalidateGenclksIfPinOrPropCapTouched(pin_to_sta_[pid]);
              sta_->disconnectPin(pin_to_sta_[pid]);
            }
            // OpenSTA converts each disconnected pin to an anonymous RC node.
            // A port rename keeps the DesignView PinId, but recreates all STA
            // pins. Reinstall the saved trees after Phase F reconnects them.
            if (has_rc_tree_[0][old_nid]) rc_dirty_[0][old_nid] = 1;
            if (split_corner_parasitics_ && has_rc_tree_[1][old_nid]) rc_dirty_[1][old_nid] = 1;
            inspect_nets.insert(old_nid);
            if (shouldInvalidateTopoNet(old_nid, pid)) topo_changed_nets.insert(old_nid);
            unlinkSyncedNetPin(pid, old_nid);
            synced_pin_net_[pid] = kInvalidId;
          }
          changed_pins.insert(pid);
        }
        const bool defer_clock_retire =
            record_in_trial && !trial_stack_.empty() && iid < trial_stack_.back().orig_inst_slots &&
            (instOwnsClockDefinitionPin(sinst) || instHasPinClockAnnotation(sinst));
        const MasterId prev_mid_for_replace = synced_inst_master_[iid];
        std::vector<PinId> orig_pins_for_replace = synced_inst_pins_[iid];
        if (!defer_clock_retire) {
          for (PinId pid : orig_pins_for_replace) clk_latency_offsets_.erase(pid);
        }
        unbindInstancePins(iid);
        if (defer_clock_retire) {
          invalidateGenclksIfInstOrPropCapTouched(sinst);
          trial_stack_.back().soft_replaced_insts.try_emplace(
              iid, SoftReplacedInstRec{sinst, prev_mid_for_replace, std::move(orig_pins_for_replace)});
        } else {
          retireStaInstance(sinst);
        }
        const std::string esc_inst = toStaFlatEscapedName(design_.instName(iid));
        const std::string sta_inst_name = makeUniqueStaChildName(esc_inst);
        sta::Instance* new_sinst =
            sta_->makeInstance(sta_inst_name.c_str(), target_lcell, top_inst_);
        inst_to_sta_[iid] = new_sinst;
        synced_inst_master_[iid] = cur_mid;
        bindInstancePins(iid, new_sinst);
        for (PinId pid : design_.instPins(iid)) changed_pins.insert(pid);
      }
    }
  }

  // Phase F: Connect pins whose current DesignView net != synced_pin_net_
  for (PinId pid : changed_pins) {
    if (pid >= pin_to_sta_.size() || !design_.isPinAlive(pid)) continue;
    const NetId target_nid = design_.pinNet(pid);
    if (target_nid == kInvalidId || target_nid == synced_pin_net_[pid]) continue;
    if (target_nid >= net_to_sta_.size() || !net_to_sta_[target_nid]) continue;

    sta::Net* snet = net_to_sta_[target_nid];
    sta::Instance* sinst = nullptr;
    sta::Port* sport = nullptr;
    if (design_.pinIsIoPort(pid)) {
      sinst = top_inst_;
      if (pin_to_sta_[pid]) sport = concrete_net_->port(pin_to_sta_[pid]);
    } else {
      const InstId iid = design_.pinInst(pid);
      if (iid == kInvalidId || iid >= inst_to_sta_.size() || !inst_to_sta_[iid]) continue;
      sinst = inst_to_sta_[iid];
      if (!pin_to_sta_[pid]) bindInstancePins(iid, sinst);
      if (pin_to_sta_[pid]) sport = concrete_net_->port(pin_to_sta_[pid]);
    }
    if (!sinst || !sport) continue;

    // Also covers pins with no previous net, which skipped Phase A.
    snapshotNetRcForActiveTrials(target_nid);
    sta_->connectPin(sinst, sport, snet);
    sta::Pin* connected = concrete_net_->findPin(sinst, sport);
    if (connected) {
      if (pin_to_sta_[pid] && pin_to_sta_[pid] != connected) {
        sta_pin_to_id_.erase(pin_to_sta_[pid]);
      }
      pin_to_sta_[pid] = connected;
      sta_pin_to_id_[connected] = pid;
      if (has_generated_clocks_ && genclk_cache_.valid) {
        if (pinTouchesGenclks(connected) ||
            (concrete_net_->isDriver(connected) &&
             genclk_cache_.protected_load_nets.count(snet) > 0) ||
            (genclk_cache_.any_propagated_genclk &&
             genclk_cache_.prop_src_nets.count(snet) > 0)) {
          invalidateGenclksAndArrivals();
        }
      }
    }
    synced_pin_net_[pid] = target_nid;
    if (pid < synced_pin_net_pos_.size()) {
      synced_pin_net_pos_[pid] = static_cast<uint32_t>(synced_net_pins_[target_nid].size());
    }
    synced_net_pins_[target_nid].push_back(pid);
    any_dv_delta_applied = true;
    pin_swap_nets.insert(target_nid);
    if (shouldInvalidateTopoNet(target_nid, pid)) topo_changed_nets.insert(target_nid);
  }

  // Propagate clock-net cache bits for DEF flags and newly created nets driven by
  // non-sequential cells (e.g. split SDC-only clock buffers or combinational clock gates);
  // authoritative reconciliation runs via syncClockNetCacheIfNeeded() after updateTiming().
  constexpr uint8_t kStaClkBit = 0x01;
  constexpr uint8_t kDvClkBit = 0x02;
  for (NetId nid : inspect_nets) {
    if (nid >= cached_is_clk_net_.size()) continue;
    if (!design_.isNetAlive(nid)) {
      cached_is_clk_net_[nid] = 0;
      continue;
    }
    if (design_.isClockNet(nid)) {
      cached_is_clk_net_[nid] |= kDvClkBit;
    } else {
      cached_is_clk_net_[nid] &= static_cast<uint8_t>(~kDvClkBit);
    }
    if (newly_created_nets.count(nid) > 0 && (cached_is_clk_net_[nid] & kStaClkBit) == 0) {
      const PinId drv = design_.netDriverPin(nid);
      if (drv != kInvalidId && design_.isPinAlive(drv) && !design_.pinIsIoPort(drv)) {
        const InstId drv_inst = design_.pinInst(drv);
        if (drv_inst != kInvalidId && design_.isInstAlive(drv_inst) &&
            !isMasterSequential(design_.instMaster(drv_inst))) {
          for (PinId ipid : design_.instPins(drv_inst)) {
            if (design_.pinDir(ipid) == PinDir::kInput) {
              const NetId in_nid = design_.pinNet(ipid);
              if (in_nid != kInvalidId && isClockNetEffective(in_nid)) {
                cached_is_clk_net_[nid] |= kStaClkBit;
                break;
              }
            }
          }
        }
      }
    }
  }

  // Record ONLY actually mutated objects into active TrialFrame so endTrialScope stays O(|edits|)
  if (record_in_trial && !trial_stack_.empty()) {
    auto& frame = trial_stack_.back();
    if (any_dv_delta_applied) {
      frame.had_topology_or_master_mutation = true;
      frame.any_design_mutated_in_trial = true;
    }
    for (InstId iid : changed_insts) frame.touched_insts.insert(iid);
    for (NetId nid : pin_swap_nets) frame.touched_nets.insert(nid);
    for (NetId nid : topo_changed_nets) frame.touched_nets.insert(nid);
    const bool any_prop_clk_net =
        propagated_clock_ || (has_generated_clocks_ && genclk_cache_.any_propagated_genclk);
    for (NetId nid : dirty_nets_) {
      if (!isClockNetEffective(nid) || any_prop_clk_net) {
        frame.touched_nets.insert(nid);
      }
    }
  }

  // OpenSTA anonymizes disconnected RC nodes. Rebind a restored pin to
  // its tree after reconnecting, including after an EcoTransaction rollback.
  for (NetId nid : pin_swap_nets) {
    if (nid >= net_to_sta_.size() || !net_to_sta_[nid]) continue;
    if (has_rc_tree_[0][nid]) rc_dirty_[0][nid] = 1;
    if (split_corner_parasitics_ && has_rc_tree_[1][nid]) rc_dirty_[1][nid] = 1;
  }

  // Phase G: Sync ONLY genuinely dirty NetRcTree parasitics and invalidate ONLY affected drivers!
  // During non-structural speculative trials, defer Search/Graph invalidation for trial RC edits
  // until commit or full-STA fallback so rolled-back trials avoid polluting OpenSTA queues.
  std::unordered_set<NetId> rc_changed_nets;
  syncAllDirtyParasiticsToSta(inspect_nets, rc_changed_nets);
  // Propagated generated-clock source-path RC edits must invalidate Genclks even when
  // ordinary trial RC invalidation is deferred (so fallback full eval / commit never sees
  // a stale cached insertion delay after rc_dirty_ is consumed).
  if (has_generated_clocks_ && genclk_cache_.valid && genclk_cache_.any_propagated_genclk) {
    for (NetId nid : rc_changed_nets) {
      if (nid < net_to_sta_.size() && net_to_sta_[nid] &&
          genclk_cache_.prop_src_nets.count(net_to_sta_[nid]) > 0) {
        invalidateGenclksAndArrivals();
        break;
      }
    }
  }
  const bool defer_trial_rc_invalidation =
      record_in_trial && !trial_stack_.empty() && topo_changed_nets.empty() &&
      !trial_stack_.back().had_structural_mutation &&
      !trial_stack_.back().requires_full_timing;
  if (!defer_trial_rc_invalidation) {
    for (NetId nid : rc_changed_nets) {
      invalidateStaNet(nid, /*delete_reduced=*/false);
    }
  }
  for (NetId nid : topo_changed_nets) {
    if (rc_changed_nets.count(nid) == 0) {
      invalidateStaNet(nid, /*delete_reduced=*/true);
    }
  }
  const bool skip_trial_dirty_invalidation =
      record_in_trial && !trial_stack_.empty() && topo_changed_nets.empty() &&
      !trial_stack_.back().had_structural_mutation;
  if (!skip_trial_dirty_invalidation) {
    const bool any_prop_clk_net =
        propagated_clock_ || (has_generated_clocks_ && genclk_cache_.any_propagated_genclk);
    for (NetId nid : dirty_nets_) {
      if (rc_changed_nets.count(nid) == 0 && topo_changed_nets.count(nid) == 0) {
        if (!isClockNetEffective(nid) || any_prop_clk_net) {
          invalidateStaNet(nid, /*delete_reduced=*/false);
        }
      }
    }
  }
  return true;
}

bool OpenStaIncBackend::applyFastEquivSwapInPlace(InstId iid, sta::Instance* sinst,
                                                  MasterId target_mid, sta::Cell* target_cell,
                                                  sta::LibertyCell* target_lcell,
                                                  bool invalidate_small_input_pi) {
  if (!sta_ || !sta_->graph() || !concrete_net_ || !sinst || !target_cell || !target_lcell) {
    return false;
  }
  sta::LibertyCell* from_lcell = concrete_net_->libertyCell(sinst);
  if (!from_lcell || !sta::equivCellsArcs(from_lcell, target_lcell)) return false;

  if (!rebindInternalArcs(sta_->graph(), concrete_net_, sinst, target_lcell)) return false;
  concrete_net_->replaceCell(sinst, target_cell);
  synced_inst_master_[iid] = target_mid;
  bindInstancePins(iid, sinst);

  if (invalidate_small_input_pi && design_.isInstAlive(iid)) {
    for (PinId pid : design_.instPins(iid)) {
      const PinDir dir = design_.pinDir(pid);
      if ((dir != PinDir::kInput && dir != PinDir::kInout) || pid >= pin_to_sta_.size() || !pin_to_sta_[pid]) {
        continue;
      }
      const NetId nid = design_.pinNet(pid);
      if (nid == kInvalidId || !design_.isNetAlive(nid) || isClockNetEffective(nid)) continue;
      if (design_.netPins(nid).size() > 32) continue;
      // Link-port equality alone cannot establish equal loads across separate libraries.
      if (!dual_corner_ && config_.link_lib_paths.empty()) {
        const auto* port = concrete_net_->libertyPort(pin_to_sta_[pid]);
        if (port && libertyPortCapsEqual(from_lcell->findLibertyPort(port->name()), port)) continue;
      }
      invalidateCachedElmore(nid);
    }
  }
  return true;
}

void OpenStaIncBackend::commitFastEquivSwapInvalidations(const TrialFrame& frame) {
  if (!sta_ || frame.fast_equiv_swaps.empty()) return;
  // The SDC may propagate clocks independently of propagate_all_clocks.
  const bool ideal_mode = !propagated_clock_ && sta_->idealClockMode();
  for (const auto& sw : frame.fast_equiv_swaps) {
    if (!design_.isInstAlive(sw.iid) || sw.iid >= inst_to_sta_.size() ||
        inst_to_sta_[sw.iid] != sw.sinst) {
      continue;
    }
    invalidateGenclksIfInstOrPropCapTouched(sw.sinst);
    for (PinId pid : design_.instPins(sw.iid)) {
      if (!design_.isPinAlive(pid) || pid >= pin_to_sta_.size() || !pin_to_sta_[pid]) continue;
      sta::Pin* spin = pin_to_sta_[pid];
      const PinDir dir = design_.pinDir(pid);
      if (dir == PinDir::kInput || dir == PinDir::kInout) {
        const NetId nid = design_.pinNet(pid);
        const bool ideal_clock = ideal_mode && nid != kInvalidId && isClockNetEffective(nid);
        if (!ideal_clock) {
          sta_->delaysInvalidFromFanin(spin);
        }
        invalidateCachedElmore(nid);
      }
      // Even an ideal CK launches new CK->Q delays and setup/hold or recovery/removal
      // checks. Invalidate the pin itself also when it has no upstream driver.
      if (dir == PinDir::kInput || dir == PinDir::kOutput || dir == PinDir::kInout) {
        sta_->delaysInvalidFrom(spin);
      }
    }
  }
}

void OpenStaIncBackend::materializeSpefNetIfNeeded(NetId nid) {
  if (!had_spef_loaded_ || !attached_ || !sta_ || !concrete_net_ || nid >= net_to_sta_.size()) {
    return;
  }
  sta::Net* snet = net_to_sta_[nid];
  if (!snet) return;

  const int n_corners = split_corner_parasitics_ ? 2 : 1;
  for (int cm = 0; cm < n_corners; ++cm) {
    if (has_rc_tree_[cm][nid] || pi_elmore_backups_[cm][nid]) continue;
    sta::Parasitics* par = (cm == 0) ? late_parasitics_ : early_parasitics_;
    if (!par) continue;

    if (sta::Parasitic* pnet = par->findParasiticNetwork(snet)) {
      auto tree = std::make_shared<NetRcTree>();
      tree->net = nid;
      const sta::ParasiticNodeSeq nodes = par->nodes(pnet);
      std::unordered_map<const sta::ParasiticNode*, uint32_t> node_to_idx;
      node_to_idx.reserve(nodes.size() * 2 + 4);
      tree->node_pins.reserve(nodes.size());
      tree->node_cap_f.reserve(nodes.size());
      for (const sta::ParasiticNode* pnode : nodes) {
        if (!pnode) continue;
        const uint32_t idx = static_cast<uint32_t>(tree->node_pins.size());
        node_to_idx.emplace(pnode, idx);
        const sta::Pin* spin = par->pin(pnode);
        tree->node_pins.push_back(spin ? lookupPinId(spin) : kInvalidId);
        tree->node_cap_f.push_back(static_cast<double>(par->nodeGndCap(pnode)));
      }
      for (const sta::ParasiticCapacitor* cap : par->capacitors(pnet)) {
        if (!cap) continue;
        const double cval = static_cast<double>(par->value(cap));
        if (cval <= 0.0) continue;
        auto it1 = node_to_idx.find(par->node1(cap));
        auto it2 = node_to_idx.find(par->node2(cap));
        if (it1 != node_to_idx.end()) tree->node_cap_f[it1->second] += cval;
        if (it2 != node_to_idx.end()) tree->node_cap_f[it2->second] += cval;
      }
      const sta::ParasiticResistorSeq resistors = par->resistors(pnet);
      tree->segments.reserve(resistors.size());
      for (const sta::ParasiticResistor* res : resistors) {
        if (!res) continue;
        auto it1 = node_to_idx.find(par->node1(res));
        auto it2 = node_to_idx.find(par->node2(res));
        if (it1 == node_to_idx.end() || it2 == node_to_idx.end()) continue;
        tree->segments.push_back(
            NetRcSegment{it1->second, it2->second, static_cast<double>(par->value(res)), 0.0});
      }
      if (!tree->segments.empty() || !tree->node_cap_f.empty()) {
        rc_trees_[cm][nid] = tree;
        has_rc_tree_[cm][nid] = 1;
        if (!split_corner_parasitics_ && cm == 0) {
          rc_trees_[1][nid] = tree;
          has_rc_tree_[1][nid] = 1;
        }
      }
      continue;
    }

    // No ParasiticNetwork: check for standalone PiElmore (e.g. reduced *R_NET SPEF).
    sta::PinSet* drvrs = concrete_net_->drivers(snet);
    if (!drvrs || drvrs->empty()) continue;
    auto backup = std::make_shared<SavedPiElmoreNet>();
    for (const sta::Pin* dpin : *drvrs) {
      if (!dpin) continue;
      const PinId dpid = lookupPinId(dpin);
      if (dpid == kInvalidId) continue;
      for (int mm_i = 0; mm_i < 2; ++mm_i) {
        const sta::MinMax* mm = (mm_i == 0) ? sta::MinMax::max() : sta::MinMax::min();
        for (int rf_i = 0; rf_i < 2; ++rf_i) {
          const sta::RiseFall* rf = (rf_i == 0) ? sta::RiseFall::rise() : sta::RiseFall::fall();
          sta::Parasitic* pe = par->findPiElmore(dpin, rf, mm);
          if (!pe) continue;
          SavedPiElmoreEntry ent;
          ent.drvr_pin = dpid;
          ent.rf_idx = rf_i;
          ent.mm_idx = mm_i;
          par->piModel(pe, ent.c2, ent.rpi, ent.c1);
          ent.is_reduced = par->isReducedParasiticNetwork(pe);
          sta::NetConnectedPinIterator* piter = concrete_net_->connectedPinIterator(snet);
          while (piter->hasNext()) {
            const sta::Pin* lpin = piter->next();
            if (!lpin || lpin == dpin) continue;
            float elmore = 0.0f;
            bool exists = false;
            par->findElmore(pe, lpin, elmore, exists);
            if (exists) {
              const PinId lpid = lookupPinId(lpin);
              if (lpid != kInvalidId) {
                ent.load_elmores.emplace_back(lpid, elmore);
              }
            }
          }
          delete piter;
          backup->entries.push_back(std::move(ent));
        }
      }
    }
    if (!backup->entries.empty()) {
      pi_elmore_backups_[cm][nid] = backup;
      if (!split_corner_parasitics_ && cm == 0) {
        pi_elmore_backups_[1][nid] = backup;
      }
    }
  }
}

void OpenStaIncBackend::ensureSeparateEarlyParasitics() {
  if (split_corner_parasitics_ || !sta_ || !early_scene_) return;
  auto* prev_shared_parasitics = late_parasitics_;
  early_parasitics_ = sta_->makeConcreteParasitics("ieco_early", "");
  if (dual_corner_ && early_scene_ != late_scene_) {
    early_scene_->setParasitics(early_parasitics_, sta::MinMaxAll::all());
  } else {
    early_scene_->setParasitics(early_parasitics_, sta::MinMaxAll::min());
  }
  split_corner_parasitics_ = true;
  // Preserve shared RC before either a corner edit or a partial early SPEF read.
  for (NetId nid = 0; nid < net_to_sta_.size(); ++nid) {
    if ((!has_rc_tree_[1][nid] || !rc_trees_[1][nid]) && has_rc_tree_[0][nid] && rc_trees_[0][nid]) {
      rc_trees_[1][nid] = rc_trees_[0][nid];
      has_rc_tree_[1][nid] = 1;
      rc_dirty_[1][nid] = rc_dirty_[0][nid];
    }
    if (!pi_elmore_backups_[1][nid] && pi_elmore_backups_[0][nid]) {
      pi_elmore_backups_[1][nid] = pi_elmore_backups_[0][nid];
    }
    if (has_rc_tree_[1][nid] && rc_trees_[1][nid]) {
      // setNetRcTree shares the tree pointer but marks only the shared store dirty.
      if (rc_dirty_[1][nid] || (rc_dirty_[0][nid] && rc_trees_[1][nid] == rc_trees_[0][nid])) {
        rc_dirty_[1][nid] = 1;
        dirty_nets_.insert(nid);
      } else {
        applyNetRcTreeToParasitics(nid, 1, early_parasitics_);
      }
    } else if (pi_elmore_backups_[1][nid]) {
      if (rc_dirty_[1][nid] || rc_dirty_[0][nid]) {
        rc_dirty_[1][nid] = 1;
        dirty_nets_.insert(nid);
      } else {
        applyNetRcTreeToParasitics(nid, 1, early_parasitics_);
      }
    } else if (had_spef_loaded_ && prev_shared_parasitics && net_to_sta_[nid]) {
      if (rc_dirty_[0][nid]) {
        rc_dirty_[1][nid] = 1;
        dirty_nets_.insert(nid);
      } else {
        SavedRcSnapshot snap;
        captureCornerSpef(nid, 1, prev_shared_parasitics, snap);
        restoreSpefSnapshotToParasitics(nid, 1, snap, early_parasitics_);
      }
    }
  }
  // Every open trial saved the shared store before the split. Rollback
  // must restore that same pre-edit state in both corners.
  for (auto& frame : trial_stack_) {
    frame.sta_mutated_in_trial = true;
    for (auto& [nid, snap] : frame.saved_rc) {
      (void)nid;
      if (!snap.has_rc[1] && !snap.pi_elmore[1] && !snap.spef_net_rc[1] &&
          snap.spef_pi_elmore[1].empty()) {
        snap.rc[1] = snap.rc[0];
        snap.pi_elmore[1] = snap.pi_elmore[0];
        snap.has_rc[1] = snap.has_rc[0];
        snap.was_dirty[1] = snap.was_dirty[0];
        snap.spef_net_rc[1] = snap.spef_net_rc[0];
        snap.spef_pi_elmore[1] = snap.spef_pi_elmore[0];
      }
    }
  }
}

void OpenStaIncBackend::applyNetRcTreeToParasitics(NetId nid, int corner_idx,
                                                   sta::Parasitics* parasitics) {
  if (!parasitics || !concrete_net_ || nid >= net_to_sta_.size()) return;
  sta::Net* snet = net_to_sta_[nid];
  if (!snet) return;

  parasitics->deleteParasitics(snet);
  if (!has_rc_tree_[corner_idx][nid] || !rc_trees_[corner_idx][nid]) {
    if (pi_elmore_backups_[corner_idx][nid]) {
      for (const auto& ent : pi_elmore_backups_[corner_idx][nid]->entries) {
        if (ent.drvr_pin == kInvalidId || ent.drvr_pin >= pin_to_sta_.size() ||
            !pin_to_sta_[ent.drvr_pin]) {
          continue;
        }
        const sta::RiseFall* rf =
            (ent.rf_idx == 0) ? sta::RiseFall::rise() : sta::RiseFall::fall();
        const sta::MinMax* mm = (ent.mm_idx == 0) ? sta::MinMax::max() : sta::MinMax::min();
        sta::Parasitic* pe = parasitics->makePiElmore(pin_to_sta_[ent.drvr_pin], rf, mm, ent.c2,
                                                      ent.rpi, ent.c1);
        if (!pe) continue;
        parasitics->setIsReducedParasiticNetwork(pe, ent.is_reduced);
        for (const auto& [lpid, elmore] : ent.load_elmores) {
          if (lpid != kInvalidId && lpid < pin_to_sta_.size() && pin_to_sta_[lpid]) {
            parasitics->setElmore(pe, pin_to_sta_[lpid], elmore);
          }
        }
      }
    }
    return;
  }

  const NetRcTree& tree = *rc_trees_[corner_idx][nid];
  const size_t n_nodes = std::max(tree.node_pins.size(), tree.node_cap_f.size());
  if (n_nodes == 0 && tree.segments.empty()) return;

  sta::Parasitic* pnet = parasitics->makeParasiticNetwork(snet, /*includes_pin_caps=*/false);
  if (!pnet) return;

  std::vector<sta::ParasiticNode*> pnodes(n_nodes, nullptr);
  uint32_t next_subnode_id = 1;
  for (size_t i = 0; i < n_nodes; ++i) {
    const PinId pid = (i < tree.node_pins.size()) ? tree.node_pins[i] : kInvalidId;
    sta::Pin* spin = (pid != kInvalidId && pid < pin_to_sta_.size()) ? pin_to_sta_[pid] : nullptr;
    if (spin && concrete_net_->net(spin) == snet) {
      pnodes[i] = parasitics->ensureParasiticNode(pnet, spin, concrete_net_);
    } else if (spin && design_.pinIsIoPort(pid)) {
      // Top-level IO port pin connects via ConcreteTerm to snet
      pnodes[i] = parasitics->ensureParasiticNode(pnet, spin, concrete_net_);
    } else {
      pnodes[i] = parasitics->ensureParasiticNode(pnet, snet, next_subnode_id++, concrete_net_);
    }
    if (pnodes[i] && i < tree.node_cap_f.size() && tree.node_cap_f[i] > 0.0) {
      parasitics->incrCap(pnodes[i], static_cast<float>(tree.node_cap_f[i]));
    }
  }

  uint32_t res_id = 1;
  for (const auto& seg : tree.segments) {
    if (seg.u >= pnodes.size() || seg.v >= pnodes.size()) continue;
    sta::ParasiticNode* n1 = pnodes[seg.u];
    sta::ParasiticNode* n2 = pnodes[seg.v];
    if (!n1 || !n2) continue;
    const float r = static_cast<float>(std::max(1e-6, seg.resistance_ohm));
    parasitics->makeResistor(pnet, res_id++, r, n1, n2);
    if (seg.capacitance_f > 0.0) {
      const float half_c = static_cast<float>(0.5 * seg.capacitance_f);
      parasitics->incrCap(n1, half_c);
      parasitics->incrCap(n2, half_c);
    }
  }
}

void OpenStaIncBackend::syncAllDirtyParasiticsToSta(const std::unordered_set<NetId>& extra_nets,
                                                    std::unordered_set<NetId>& rc_changed_nets) {
  if (!attached_ || !sta_ || !late_parasitics_) return;
  auto syncNet = [&](NetId nid) {
    if (nid >= net_to_sta_.size()) return;
    bool changed = false;
    if (rc_dirty_[0][nid]) {
      applyNetRcTreeToParasitics(nid, 0, late_parasitics_);
      rc_dirty_[0][nid] = 0;
      if (!split_corner_parasitics_) {
        rc_dirty_[1][nid] = 0;
      }
      changed = true;
    }
    if (split_corner_parasitics_ && early_parasitics_ && rc_dirty_[1][nid]) {
      applyNetRcTreeToParasitics(nid, 1, early_parasitics_);
      rc_dirty_[1][nid] = 0;
      changed = true;
    }
    if (changed) rc_changed_nets.insert(nid);
  };
  for (NetId nid : dirty_nets_) syncNet(nid);
  for (NetId nid : extra_nets) syncNet(nid);
}

void OpenStaIncBackend::invalidateStaNet(NetId nid, bool delete_reduced) {
  if (!sta_ || nid >= net_to_sta_.size() || !net_to_sta_[nid]) return;
  sta::Net* snet = net_to_sta_[nid];
  if (delete_reduced) {
    if (late_parasitics_) late_parasitics_->deleteReducedParasitics(snet);
    if (early_parasitics_ && early_parasitics_ != late_parasitics_) {
      early_parasitics_->deleteReducedParasitics(snet);
    }
  }
  // Invalidate ONLY driver pin(s) of the net — NEVER delaysInvalidFromFanin(snet), which
  // would invalidate every load cell on high-fanout nets! GraphDelayCalc::findVertexDelay on
  // the driver automatically recomputes gate+wire delays & load slews and propagates downstream
  // only when slews actually change.
  bool invalidated_any = false;
  if (design_.isNetAlive(nid)) {
    const PinId drv = design_.netDriverPin(nid);
    if (drv != kInvalidId && drv < pin_to_sta_.size() && pin_to_sta_[drv]) {
      sta_->delaysInvalidFrom(pin_to_sta_[drv]);
      invalidated_any = true;
    }
  }
  if (sta::PinSet* drvrs = concrete_net_->drivers(snet)) {
    for (const sta::Pin* dpin : *drvrs) {
      if (dpin) {
        sta_->delaysInvalidFrom(dpin);
        invalidated_any = true;
      }
    }
  }
  if (!invalidated_any) {
    sta_->delaysInvalidFromFanin(snet);
  }
}

// ============================================================================
// EventBus Listener Hooks
// ============================================================================

void OpenStaIncBackend::onMasterChanged(InstId inst, MasterId old_master, MasterId new_master) {
  if (!attached_) return;
  dirty_insts_.insert(inst);
  for (auto& frame : trial_stack_) frame.touched_insts.insert(inst);
  auto inputPortCapUnchanged = [&](std::string_view term) -> bool {
    if (old_master == kInvalidId || new_master == kInvalidId || old_master == new_master) {
      return false;
    }
    const int n_corners = dual_corner_ ? 2 : 1;
    for (int cm = 0; cm < n_corners; ++cm) {
      sta::LibertyCell* old_lc = resolveMasterLibertyCell(old_master, cm);
      sta::LibertyCell* new_lc = resolveMasterLibertyCell(new_master, cm);
      if (!old_lc || !new_lc) return false;
      const sta::LibertyPort* old_p = old_lc->findLibertyPort(term);
      const sta::LibertyPort* new_p = new_lc->findLibertyPort(term);
      if (!old_p || !new_p) return false;
      const sta::MinMax* mm = (cm == 0) ? sta::MinMax::max() : sta::MinMax::min();
      for (const sta::RiseFall* rf : {sta::RiseFall::rise(), sta::RiseFall::fall()}) {
        const float c0 = old_p->capacitance(rf, mm);
        const float c1 = new_p->capacitance(rf, mm);
        const bool f0 = isStaFinite(c0);
        const bool f1 = isStaFinite(c1);
        if (f0 != f1) return false;
        if (f0 && std::abs(c0 - c1) > 1e-21f) return false;
      }
    }
    return true;
  };
  for (PinId pid : design_.instPins(inst)) {
    const NetId nid = design_.pinNet(pid);
    if (nid == kInvalidId) continue;
    if (isClockNetEffective(nid) && design_.pinDir(pid) != PinDir::kOutput) continue;
    if (design_.pinDir(pid) == PinDir::kInput && inputPortCapUnchanged(design_.pinTermName(pid))) {
      continue;
    }
    dirty_nets_.insert(nid);
    for (auto& frame : trial_stack_) frame.touched_nets.insert(nid);
  }
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::onInstMoved(InstId inst, PointDbu old_loc, Orient old_ori,
                                    PointDbu new_loc, Orient new_ori) {
  if (!attached_) return;
  const bool moved = (old_loc.x != new_loc.x || old_loc.y != new_loc.y || old_ori != new_ori);
  for (auto& frame : trial_stack_) {
    frame.touched_insts.insert(inst);
    frame.saved_inst_loc.try_emplace(inst, std::pair{old_loc, old_ori});
    frame.start_inst_geom.emplace(inst, InstGeomSnap{old_loc, old_ori});
    if (moved) frame.any_design_mutated_in_trial = true;
  }
  for (PinId pid : design_.instPins(inst)) {
    const NetId nid = design_.pinNet(pid);
    if (nid == kInvalidId) continue;
    if (isClockNetEffective(nid) && design_.pinDir(pid) != PinDir::kOutput) continue;
    dirty_nets_.insert(nid);
    for (auto& frame : trial_stack_) frame.touched_nets.insert(nid);
  }
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::onInstCreated(InstId inst, MasterId) {
  if (!attached_) return;
  ensureSlotCapacities();
  dirty_insts_.insert(inst);
  for (auto& frame : trial_stack_) {
    frame.touched_insts.insert(inst);
    frame.had_structural_mutation = true;
    frame.structural_preamble_dirty = true;
  }
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::onInstDestroyed(InstId inst) {
  if (!attached_) return;
  dirty_insts_.insert(inst);
  for (auto& frame : trial_stack_) {
    frame.touched_insts.insert(inst);
    frame.had_structural_mutation = true;
    frame.structural_preamble_dirty = true;
  }
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::onNetCreated(NetId net) {
  if (!attached_) return;
  ensureSlotCapacities();
  dirty_nets_.insert(net);
  for (auto& frame : trial_stack_) {
    frame.touched_nets.insert(net);
    frame.had_structural_mutation = true;
    frame.structural_preamble_dirty = true;
  }
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::onNetDestroyed(NetId net) {
  if (!attached_) return;
  dirty_nets_.insert(net);
  for (auto& frame : trial_stack_) {
    frame.touched_nets.insert(net);
    frame.had_structural_mutation = true;
    frame.structural_preamble_dirty = true;
  }
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::onPinConnected(PinId pin, NetId net) {
  if (!attached_) return;
  ensureSlotCapacities();
  dirty_nets_.insert(net);
  for (auto& frame : trial_stack_) {
    frame.touched_nets.insert(net);
    frame.had_structural_mutation = true;
    frame.structural_preamble_dirty = true;
  }
  const InstId iid = design_.pinInst(pin);
  if (iid != kInvalidId) {
    dirty_insts_.insert(iid);
    for (auto& frame : trial_stack_) frame.touched_insts.insert(iid);
  }
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::onPinDisconnected(PinId pin, NetId net) {
  if (!attached_) return;
  dirty_nets_.insert(net);
  if (trial_stack_.empty()) dirty_pins_.insert(pin);
  for (auto& frame : trial_stack_) {
    frame.touched_nets.insert(net);
    frame.had_structural_mutation = true;
    frame.structural_preamble_dirty = true;
  }
  const InstId iid = design_.pinInst(pin);
  if (iid != kInvalidId) {
    dirty_insts_.insert(iid);
    for (auto& frame : trial_stack_) frame.touched_insts.insert(iid);
  }
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::onFullResync() {
  if (attached_) {
    syncMasterMetadataToDesign();
    syncFromAuthoritativeSta();
  }
}

}  // namespace ieco
