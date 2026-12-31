// SPDX-License-Identifier: MulanPSL-2.0
#include "IstaIncInternal.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace ieco {

using namespace ista_inc_detail;

// ============================================================================
// Factory
// ============================================================================

std::unique_ptr<ITimingBackend> createIstaIncBackend(DesignView& design, EventBus& bus) {
  return std::make_unique<IstaIncBackend>(design, bus);
}

// ============================================================================
// EventBus Listener Hooks
// ============================================================================

bool IstaIncBackend::hasBoundaryRoles(MasterId mid) const {
  if (mid >= master_models.size()) return true;
  const auto& mm = master_models[mid];
  return !mm.valid || mm.is_sequential || mm.is_clock_gating || !mm.check_data_ports.empty() ||
         !mm.async_check_data_ports.empty() || std::ranges::any_of(mm.ports, [](const auto& entry) {
           return entry.second.is_clock[0] || entry.second.is_clock[1];
         });
}

bool IstaIncBackend::changesBoundaries(MasterId old_mid, MasterId new_mid) const {
  if (old_mid == new_mid) return false;
  if (!hasBoundaryRoles(old_mid) && !hasBoundaryRoles(new_mid)) return false;
  if (old_mid >= master_models.size() || new_mid >= master_models.size()) return true;
  const auto& a = master_models[old_mid];
  const auto& b = master_models[new_mid];
  return a.equiv_sig.empty() || a.equiv_sig != b.equiv_sig || a.is_sequential != b.is_sequential ||
         a.is_clock_gating != b.is_clock_gating || a.is_falling_edge != b.is_falling_edge;
}

bool IstaIncBackend::affectsCaseValues(InstId iid, MasterId mid) const {
  if (mid < master_models.size()) {
    const auto& mm = master_models[mid];
    if (mm.has_conditional_timing || mm.has_constant_output) return true;
  }
  if (live_pin_const.empty()) return false;
  for (auto pin : design.instPins(iid))
    if (live_pin_const.contains(pin) || live_net_const.contains(design.pinNet(pin))) return true;
  return false;
}

bool IstaIncBackend::clockPinCapChanged(MasterId old_mid, MasterId new_mid, std::string_view term) const {
  auto port = [&](MasterId mid) -> const PortModel* {
    if (mid >= master_models.size() || !master_models[mid].valid) return nullptr;
    const auto& ports = master_models[mid].ports;
    const auto it = ports.find(std::string(term));
    return it == ports.end() ? nullptr : &it->second;
  };
  const auto* a = port(old_mid);
  const auto* b = port(new_mid);
  if (!a || !b) return true;
  for (int m = 0; m < 2; ++m)
    for (int r = 0; r < 2; ++r)
      if (std::abs(a->cap_f[m][r] - b->cap_f[m][r]) > 1e-21f) return true;
  return false;
}

void IstaIncBackend::resetTopologyCursor() {
  synced_inst_master.assign(design.numInstSlots(), kInvalidId);
  for (InstId iid = 0; iid < synced_inst_master.size(); ++iid)
    if (design.isInstAlive(iid)) synced_inst_master[iid] = design.instMaster(iid);
  reconciled_topo_seq = design.topologyMutationSeq();
}

void IstaIncBackend::reconcilePausedTopologyMutations(bool advance_cursor) {
  if (design.topologyMutationSeq() == reconciled_topo_seq) return;
  auto seq = reconciled_topo_seq;
  std::vector<InstId> insts;
  std::vector<NetId> nets;
  const bool covered = design.collectTopologyMutationsSince(seq, insts, nets);
  if (advance_cursor) reconciled_topo_seq = seq;
  if (!covered) {
    boundaries_dirty = topo_dirty = drv_sets_dirty = metrics_dirty = true;
    if (advance_cursor) resetTopologyCursor();
    for (NetId net = 0; net < net_caches.size(); ++net) markDirtyNet(net);
    return;
  }
  // Replay only transitions the callbacks have not already applied. A pin
  // rewire logs the old and new nets, independently of the instance log.
  for (auto iid : insts) {
    const auto old_mid = iid < synced_inst_master.size() ? synced_inst_master[iid] : kInvalidId;
    const auto new_mid = design.isInstAlive(iid) ? design.instMaster(iid) : kInvalidId;
    if (old_mid == new_mid) continue;
    if (old_mid == kInvalidId) onInstCreated(iid, new_mid);
    else if (new_mid == kInvalidId) onInstDestroyed(iid);
    else onMasterChanged(iid, old_mid, new_mid);
  }
  if (!nets.empty()) through_cache.clear();
  for (auto net : nets) {
    markDirtyNet(net);
    boundaries_dirty = topo_dirty = true;
  }
}

bool IstaIncBackend::touchesBoundary(PinId pin, NetId net) const {
  if (design.pinIsIoPort(pin) || isClockNetEffective(net) || boundaries.contains(pin)) return true;
  if (pin < pin_states.size()) {
    const auto& ps = pin_states[pin];
    if (ps.is_clock || ps.is_endpoint || ps.is_startpoint) return true;
  }
  const auto iid = design.pinInst(pin);
  const auto mid = design.instMaster(iid);
  return hasBoundaryRoles(mid) || live_net_const.contains(net) || live_pin_const.contains(pin) ||
         live_clock_insts.contains(iid) || affectsCaseValues(iid, mid);
}

void IstaIncBackend::onMasterChanged(InstId inst, MasterId old_master, MasterId new_master) {
  if (inst >= synced_inst_master.size()) synced_inst_master.resize(inst + 1, kInvalidId);
  // The callback's old master may itself be an unseen paused replacement.
  const MasterId base_master = synced_inst_master[inst];
  if (base_master == kInvalidId || changesBoundaries(base_master, new_master) ||
      changesBoundaries(old_master, new_master) || live_clock_insts.contains(inst) ||
      affectsCaseValues(inst, base_master) || affectsCaseValues(inst, old_master) || affectsCaseValues(inst, new_master))
    boundaries_dirty = topo_dirty = true;
  for (auto& frame : trial_stack) {
    if (frame.saved_inst_set.insert(inst).second) {
      frame.saved_insts.push_back(SavedInstSnapshot{inst, design.instLocation(inst)});
    }
  }
  dirty_insts.insert(inst);
  for (PinId pid : design.instPins(inst)) {
    savePin(pid);
    syncPinMasterState(pid);
    const NetId nid = design.pinNet(pid);
    if (nid == kInvalidId) continue;
    if (design.pinDir(pid) != PinDir::kOutput && isClockNetEffective(nid)) {
      const auto term = design.pinTermName(pid);
      const bool changed = base_master == kInvalidId || clockPinCapChanged(base_master, new_master, term) ||
                           clockPinCapChanged(old_master, new_master, term);
      if (isClockNetEffectiveBoth(nid) && (!changed || !propagated_clock)) {
        if (changed) {
          saveNet(nid);
          if (nid < net_caches.size()) net_caches[nid].rc_eval_dirty = true;
        }
        continue;
      }
      if (changed)
        for (auto& frame : trial_stack) frame.requires_full = true;
    }
    markDirtyNet(nid);
  }
  synced_inst_master[inst] = new_master;
  metrics_dirty = true;
}

void IstaIncBackend::onInstMoved(InstId inst, PointDbu old_loc, Orient, PointDbu, Orient) {
  for (auto& frame : trial_stack) {
    if (frame.saved_inst_set.insert(inst).second) {
      frame.saved_insts.push_back(SavedInstSnapshot{inst, old_loc});
    }
  }
  for (PinId pid : design.instPins(inst)) {
    const NetId nid = design.pinNet(pid);
    if (nid == kInvalidId) continue;
    if (isClockNetEffectiveBoth(nid) && design.pinDir(pid) != PinDir::kOutput) continue;
    dirty_nets.insert(nid);
  }
}

void IstaIncBackend::onInstCreated(InstId inst, MasterId master) {
  if (inst >= synced_inst_master.size()) synced_inst_master.resize(inst + 1, kInvalidId);
  synced_inst_master[inst] = master;
  if (hasBoundaryRoles(master) || affectsCaseValues(inst, master)) boundaries_dirty = true;
  through_cache.clear();
  saveDrv();
  ensureSlotCapacities();
  for (PinId pid : design.instPins(inst)) {
    savePin(pid);
    initFreshPinState(pid);
    slew_viol_pins.erase(pid);
  }
  dirty_insts.insert(inst);
  topo_dirty = true;
  drv_sets_dirty = true;
  metrics_dirty = true;
}

void IstaIncBackend::onInstDestroyed(InstId inst) {
  // Destroy callbacks can arrive after the instance slot has become invalid.
  const auto old_mid = inst < synced_inst_master.size() ? synced_inst_master[inst] : kInvalidId;
  if (hasBoundaryRoles(old_mid) || affectsCaseValues(inst, old_mid) || live_clock_insts.contains(inst)) boundaries_dirty = true;
  for (PinId pin : design.instPins(inst))
    if (touchesBoundary(pin, design.pinNet(pin))) boundaries_dirty = true;
  if (inst < synced_inst_master.size()) synced_inst_master[inst] = kInvalidId;
  through_cache.clear();
  saveDrv();
  dirty_insts.erase(inst);
  topo_dirty = true;
  drv_sets_dirty = true;
  metrics_dirty = true;
}

void IstaIncBackend::onNetCreated(NetId net) {
  through_cache.clear();
  saveDrv();
  saveNet(net);
  ensureSlotCapacities();
  if (net < net_caches.size()) {
    net_caches[net] = NetTimingCache{};
  }
  cap_viol_nets.erase(net);
  fo_viol_nets.erase(net);
  dirty_nets.insert(net);
  topo_dirty = true;
  drv_sets_dirty = true;
  metrics_dirty = true;
}

void IstaIncBackend::onNetDestroyed(NetId net) {
  through_cache.clear();
  saveDrv();
  saveNet(net);
  dirty_nets.erase(net);
  cap_viol_nets.erase(net);
  fo_viol_nets.erase(net);
  if (net < net_caches.size()) {
    net_caches[net] = NetTimingCache{};
  }
  topo_dirty = true;
  drv_sets_dirty = true;
  metrics_dirty = true;
}

void IstaIncBackend::onPinConnected(PinId pin, NetId net) {
  if (touchesBoundary(pin, net)) boundaries_dirty = true;
  through_cache.clear();
  savePin(pin);
  ensureSlotCapacities();
  dirty_nets.insert(net);
  saveNet(net);
  if (net < net_caches.size()) net_caches[net].rc_eval_dirty = true;
  const InstId iid = design.pinInst(pin);
  if (iid != kInvalidId) dirty_insts.insert(iid);
  topo_dirty = true;
  metrics_dirty = true;
}

void IstaIncBackend::onPinDisconnected(PinId pin, NetId net) {
  if (touchesBoundary(pin, net)) boundaries_dirty = true;
  through_cache.clear();
  savePin(pin);
  dirty_nets.insert(net);
  saveNet(net);
  if (net < net_caches.size()) net_caches[net].rc_eval_dirty = true;
  const InstId iid = design.pinInst(pin);
  if (iid != kInvalidId) dirty_insts.insert(iid);
  topo_dirty = true;
  metrics_dirty = true;
}

void IstaIncBackend::onFullResync() {
  if (attached) {
    rebuildAll();
  }
}

// ============================================================================
// ITimingBackend Implementation
// ============================================================================

bool IstaIncBackend::attachFromIsta(ista::Database* max_db_in, ista::DelayCalculator* max_dcalc_in,
                                    ista::Database* min_db_in, ista::DelayCalculator* min_dcalc_in) {
  if (!max_db_in || !design.isAttached()) return false;
  const bool was_attached = attached;
  owned_min_liberty.reset();
  max_db = max_db_in;
  max_dcalc = max_dcalc_in;
  min_db = min_db_in;
  min_dcalc = min_dcalc_in;
  attached = true;
  if (!was_attached) bus.subscribe(this);
  captureAuthoritativeSupplyTies();
  rebuildAll();
  return true;
}

bool IstaIncBackend::loadMinCornerLiberty(const std::vector<std::string>& min_lib_paths) {
  return loadMinCornerLibertyImpl(min_lib_paths);
}

void IstaIncBackend::detach() {
  if (!attached) return;
  if (design.isAttached()) design.clearMasterSequentialOverrides(this);
  bus.unsubscribe(this);
  attached = false;
  dual_corner = false;
  boundaries.clear();
  auth_supply_ties.clear();
  live_pin_const.clear();
  live_net_const.clear();
  live_clock_insts.clear();
  synced_inst_master.clear();
  reconciled_topo_seq = 0;
  through_cache.clear();
  for (auto& nets : propagated_clock_nets) nets.clear();
  design_clock_nets.clear();
  max_db = nullptr;
  max_dcalc = nullptr;
  min_db = nullptr;
  min_dcalc = nullptr;
  owned_min_liberty.reset();
  pin_states.clear();
  clk_nodes.clear();
  net_caches.clear();
  topo_order.clear();
  loop_cut_edges.clear();
  endpoints.clear();
  startpoints.clear();
  dirty_nets.clear();
  dirty_insts.clear();
  slew_viol_pins.clear();
  cap_viol_nets.clear();
  fo_viol_nets.clear();
  drv_sets_dirty = true;
  trial_stack.clear();
}

bool IstaIncBackend::isAttached() const { return attached; }
bool IstaIncBackend::hasDualCorner() const { return dual_corner; }

void IstaIncBackend::syncFromAuthoritativeSta() {
  if (!attached) return;
  captureAuthoritativeSupplyTies();
  rebuildAll();
}

void IstaIncBackend::markDirtyNet(NetId net) {
  if (!attached) return;
  dirty_nets.insert(net);
  saveNet(net);
  if (net < net_caches.size()) net_caches[net].rc_eval_dirty = true;
  metrics_dirty = true;
}

void IstaIncBackend::markDirtyInst(InstId inst) {
  if (!attached) return;
  dirty_insts.insert(inst);
  metrics_dirty = true;
}

void IstaIncBackend::updateIncremental() { runIncrementalUpdate(); }

uint64_t IstaIncBackend::beginTrialScope(std::span<const InstId> seed_insts) {
  return beginTrialScopeImpl(seed_insts);
}

TimingMetrics IstaIncBackend::evaluateTrialScope(uint64_t scope_id) {
  return evaluateTrialScopeDetailed(scope_id, TrialAccuracy::kLocalProjection).metrics;
}

void IstaIncBackend::endTrialScope(uint64_t scope_id) { endTrialScopeImpl(scope_id); }

// --- Pin & Global Timing Queries ---

TimingMetrics IstaIncBackend::globalMetrics() const {
  if (!attached) return {};
  auto* self = const_cast<IstaIncBackend*>(this);
  if (!localTrial()) self->runIncrementalUpdate();
  return cached_metrics;
}

TrialTimingResult IstaIncBackend::globalMetricsDetailed() const {
  if (!attached) return {};
  if (localTrial()) {
    TrialTimingResult result;
    result.valid = true;
    result.metrics = cached_metrics;
    result.raw_setup_wns = cached_metrics.setup_wns;
    result.raw_hold_wns = cached_metrics.hold_wns;
    result.measured_setup_endpoints = cached_detail.measured_setup_endpoints;
    result.measured_hold_endpoints = cached_detail.measured_hold_endpoints;
    return result;
  }
  ensureRequiredsReady();
  if (drv_sets_dirty) const_cast<IstaIncBackend*>(this)->rebuildAllDrvSets();
  return cached_detail;
}

TimingGroupMetrics IstaIncBackend::groupMetrics() const {
  if (!attached || localTrial()) return {};
  ensureRequiredsReady();
  return cached_groups;
}

MeasuredEndpointPins IstaIncBackend::measuredEndpointPins() const {
  MeasuredEndpointPins pins;
  if (!attached || localTrial()) return pins;
  ensureRequiredsReady();
  for (PinId ep : endpoints) {
    if (!design.isPinAlive(ep) || ep >= pin_states.size()) continue;
    const auto& slacks = pin_states[ep].slacks.global;
    if (std::isfinite(slacks[0])) pins.setup.push_back(ep);
    if (std::isfinite(slacks[1])) pins.hold.push_back(ep);
  }
  for (auto* list : {&pins.setup, &pins.hold}) {
    std::sort(list->begin(), list->end());
    list->erase(std::unique(list->begin(), list->end()), list->end());
  }
  return pins;
}

void IstaIncBackend::rebuildAllDrvSets() {
  if (!attached) return;
  saveDrv();
  rebuildDrvViolSets();
  cached_metrics.slew_violations = slew_viol_pins.size();
  cached_metrics.cap_violations = cap_viol_nets.size();
  cached_metrics.fanout_violations = fo_viol_nets.size();
  cached_detail.metrics = cached_metrics;
  cached_detail.complete_drv = true;
}

float IstaIncBackend::pinArrival(PinId pin, CornerMode mode, RiseFall rf) const {
  if (!attached || pin >= pin_states.size()) return kNegInf;
  return pin_states[pin].arrival[modeIdx(mode)][rfIdx(rf)];
}

float IstaIncBackend::pinRequired(PinId pin, CornerMode mode, RiseFall rf) const {
  if (!attached || pin >= pin_states.size()) return kPosInf;
  return pin_states[pin].required[modeIdx(mode)][rfIdx(rf)];
}

const IstaIncBackend::PathLane* IstaIncBackend::worstLane(PinId pin, int m, int rf) const {
  if (!attached || pin >= pin_states.size() || !design.isPinAlive(pin)) return nullptr;
  const PathLane* worst = nullptr;
  for (int r = 0; r < 2; ++r) {
    if (rf >= 0 && r != rf) continue;
    for (const auto& lane : pin_states[pin].lanes[m][r])
      if (lane.slack(m) < (worst ? worst->slack(m) : kPosInf)) worst = &lane;
  }
  return worst;
}

const IstaIncBackend::PathLane* IstaIncBackend::worstEndpointLane(PinId pin, int m, int rf) const {
  if (!attached || pin >= pin_states.size() || !design.isPinAlive(pin)) return nullptr;
  const PathLane* worst = nullptr;
  for (int r = 0; r < 2; ++r) {
    if (rf >= 0 && r != rf) continue;
    for (const auto& lane : pin_states[pin].lanes[m][r]) {
      if (!std::isfinite(lane.endpoint_required_s)) continue;
      if (lane.endpointSlack(m) < (worst ? worst->endpointSlack(m) : kPosInf)) worst = &lane;
    }
  }
  return worst;
}

float IstaIncBackend::pinSlack(PinId pin, CornerMode mode, RiseFall rf) const {
  const auto* lane = worstLane(pin, modeIdx(mode), rfIdx(rf));
  return lane ? lane->slack(modeIdx(mode)) : kPosInf;
}

float IstaIncBackend::pinWorstSlack(PinId pin, CornerMode mode) const {
  const auto* lane = worstLane(pin, modeIdx(mode));
  return lane ? lane->slack(modeIdx(mode)) : kPosInf;
}

float IstaIncBackend::endpointWorstSlack(PinId pin, CornerMode mode) const {
  if (!attached || pin >= pin_states.size() || !design.isPinAlive(pin)) return kPosInf;
  if (!pin_states[pin].is_endpoint) return pinWorstSlack(pin, mode);
  const auto* lane = worstEndpointLane(pin, modeIdx(mode));
  return lane ? lane->endpointSlack(modeIdx(mode)) : kPosInf;
}

PinPathTiming IstaIncBackend::pinWorstPathTiming(PinId pin, CornerMode mode) const {
  PinPathTiming result;
  const int m = modeIdx(mode);
  for (int r = 0; r < 2; ++r) {
    const auto* lane = worstLane(pin, m, r);
    if (lane && lane->slack(m) < result.slack_s)
      result = {lane->arrival_s, lane->required_s, lane->slack(m), rfAt(r)};
  }
  return result;
}

float IstaIncBackend::pinSlew(PinId pin, CornerMode mode, RiseFall rf) const {
  if (!attached || pin >= pin_states.size()) return 0.0f;
  return pin_states[pin].slew[modeIdx(mode)][rfIdx(rf)];
}

float IstaIncBackend::pinMaxSlewLimit(PinId pin) const {
  if (!attached || pin >= pin_states.size()) return design_max_slew_s;
  const_cast<IstaIncBackend*>(this)->syncPinMasterState(pin);
  return pin_states[pin].max_slew_s;
}

float IstaIncBackend::pinMaxCapLimit(PinId pin) const {
  if (!attached || pin >= pin_states.size()) return design_max_cap_f;
  const_cast<IstaIncBackend*>(this)->syncPinMasterState(pin);
  return pin_states[pin].max_cap_f;
}

float IstaIncBackend::pinMaxFanoutLimit(PinId pin) const {
  if (!attached || pin >= pin_states.size()) return design_max_fanout;
  const_cast<IstaIncBackend*>(this)->syncPinMasterState(pin);
  return pin_states[pin].max_fanout;
}

float IstaIncBackend::pinInputCap(PinId pin, CornerMode mode, RiseFall rf) const {
  return getPinInputCap(pin, modeIdx(mode), rfIdx(rf));
}

float IstaIncBackend::netTotalCap(NetId net, CornerMode mode) const {
  if (!attached || !design.isNetAlive(net)) return 0.0f;
  auto* self = const_cast<IstaIncBackend*>(this);
  self->ensureNetRcEvaluated(net, modeIdx(mode), 0);
  if (net >= net_caches.size()) return 0.0f;
  const int m = modeIdx(mode);
  return std::max(net_caches[net].total_cap_f[m][0], net_caches[net].total_cap_f[m][1]);
}

float IstaIncBackend::elmoreDelay(PinId sink_pin, CornerMode mode, RiseFall rf) const {
  if (!attached || !design.isPinAlive(sink_pin)) return 0.0f;
  const NetId nid = design.pinNet(sink_pin);
  if (nid == kInvalidId || nid >= net_caches.size()) return 0.0f;
  auto* self = const_cast<IstaIncBackend*>(this);
  self->ensureNetRcEvaluated(nid, modeIdx(mode), rfIdx(rf));
  const auto& ed = net_caches[nid].eval_data;
  if (!ed) return 0.0f;
  const auto* si = ed->findSink(modeIdx(mode), rfIdx(rf), sink_pin);
  return si ? si->elmore_s : 0.0f;
}

std::vector<PathEndSummary> IstaIncBackend::findPathEnds(CornerMode mode,
                                                         uint32_t max_paths) const {
  std::vector<PathEndSummary> out;
  if (!attached) return out;
  auto* self = const_cast<IstaIncBackend*>(this);
  if (!localTrial()) self->runIncrementalUpdate();

  const int m = modeIdx(mode);
  for (PinId ep : endpoints) {
    if (!design.isPinAlive(ep) || ep >= pin_states.size()) continue;
    for (int r = 0; r < 2; ++r) {
      const RiseFall rf = (r == 0) ? RiseFall::kRise : RiseFall::kFall;
      const auto* lane = worstEndpointLane(ep, m, r);
      if (!lane) continue;
      PathEndSummary sum;
      sum.endpoint_pin = ep;
      sum.mode = mode;
      sum.rf = rf;
      sum.arrival_s = lane->arrival_s;
      sum.required_s = lane->endpoint_required_s;
      sum.slack_s = lane->endpointSlack(m);
      out.push_back(std::move(sum));
    }
  }
  std::sort(out.begin(), out.end(), [](const PathEndSummary& a, const PathEndSummary& b) {
    return a.slack_s < b.slack_s;
  });
  if (out.size() > max_paths) out.resize(max_paths);

  for (auto& p : out) {
    PinId cur = p.endpoint_pin;
    const auto* lane = worstEndpointLane(cur, m, rfIdx(p.rf));
    std::unordered_set<PinId> seen;
    while (lane && seen.insert(cur).second) {
      p.path_pins.push_back(cur);
      cur = lane->pred_pin;
      if (cur >= pin_states.size()) break;
      lane = lookup(pin_states[cur].lanes[m][rfIdx(lane->pred_rf)], lane->pred_tag);
    }
    std::reverse(p.path_pins.begin(), p.path_pins.end());
  }
  return out;
}

void IstaIncBackend::ensureRequiredsReady() const {
  if (!attached) return;
  auto* self = const_cast<IstaIncBackend*>(this);
  if (!localTrial()) self->runIncrementalUpdate();
}

std::vector<PinId> IstaIncBackend::allEndpointPins() const {
  std::vector<PinId> out;
  if (!attached) return out;
  ensureRequiredsReady();
  out.reserve(endpoints.size());
  for (PinId ep : endpoints) {
    if (design.isPinAlive(ep)) out.push_back(ep);
  }
  return out;
}

std::vector<TimingFaninArc> IstaIncBackend::pinFaninArcs(PinId pin, CornerMode mode) const {
  std::vector<TimingFaninArc> out;
  if (!attached || !design.isPinAlive(pin) || pin >= pin_states.size()) return out;
  ensureRequiredsReady();
  const int m = modeIdx(mode);
  const auto* worst = worstLane(pin, m);
  auto delay = [&](PinId from) {
    float best = kPosInf, value = 0;
    for (const auto& arc : pin_states[pin].incoming) {
      if (arc.from != from || arc.mode != m) continue;
      const auto* input = lookup(pin_states[from].lanes[m][arc.in_rf], arc.from_tag);
      const auto* dst = lookup(pin_states[pin].lanes[m][arc.out_rf], arc.to_tag);
      if (!input || !dst) continue;
      if (dst == worst && dst->pred_pin == from && dst->pred_tag == arc.from_tag &&
          rfIdx(dst->pred_rf) == arc.in_rf) return arc.delay_s;
      const float slack = (m ? 1 : -1) * (input->arrival_s + arc.delay_s - dst->required_s);
      if (slack < best) {
        best = slack;
        value = arc.delay_s;
      }
    }
    if (worst && from == worst->launch_clk_pin) return worst->arrival_s - worst->launch_time_s;
    return value;
  };

  // Wire fanin: signal sink pin or primary output port driven by a net.
  if (design.pinDir(pin) == PinDir::kInput ||
      (design.pinIsIoPort(pin) && design.pinDir(pin) == PinDir::kOutput)) {
    const NetId nid = design.pinNet(pin);
    if (nid != kInvalidId && design.isNetAlive(nid) && !isClockNetEffectiveBoth(nid)) {
      const PinId drv = design.netDriverPin(nid);
      if (drv != kInvalidId && drv != pin && design.isPinAlive(drv)) {
        const float wd = delay(drv);
        out.push_back(TimingFaninArc{drv, wd, /*is_wire=*/true, /*is_combinational=*/false});
      }
    }
    return out;
  }

  // Cell arc fanin: instance output pin driven by Liberty cell arcs into this exact output term.
  if (!design.pinIsIoPort(pin) && design.pinDir(pin) == PinDir::kOutput) {
    const InstId iid = design.pinInst(pin);
    if (iid == kInvalidId || !design.isInstAlive(iid)) return out;
    const MasterId mid = design.instMaster(iid);
    if (mid == kInvalidId || mid >= master_models.size() || !master_models[mid].valid) return out;
    const auto& mm = master_models[mid];
    const std::string_view out_term = design.pinTermName(pin);
    std::unordered_set<PinId> seen;
    for (const auto& arc : mm.arcs) {
      if (arc.out_term != out_term) continue;
      const PinId in_pin = design.findInstPin(iid, arc.in_term);
      if (in_pin == kInvalidId || in_pin == pin || !design.isPinAlive(in_pin) ||
          !seen.insert(in_pin).second) {
        continue;
      }
      const auto comb = [&](int m) {
        return !mm.is_clock_gating_corner[m] && !mm.is_sequential_corner[m] && arc.has_corner_arc[m] && !arc.is_clock_arc[m];
      };
      const bool is_comb = comb(0) || comb(1) || arc.anyCombDataArc();
      const float d = delay(in_pin);
      out.push_back(TimingFaninArc{in_pin, d, /*is_wire=*/false, is_comb});
    }
  }
  return out;
}

uint32_t IstaIncBackend::pinClockDomainId(PinId pin, CornerMode mode) const {
  if (!attached || !design.isPinAlive(pin) || pin >= pin_states.size()) return 0u;
  ensureRequiredsReady();
  const auto* lane = worstLane(pin, modeIdx(mode));
  return lane ? tags.values[lane->tag].launch_clk_id : 0;
}

bool IstaIncBackend::isEndpointPin(PinId pin) const {
  return attached && pin < pin_states.size() && pin_states[pin].is_endpoint;
}
bool IstaIncBackend::isStartpointPin(PinId pin) const {
  return attached && pin < pin_states.size() && pin_states[pin].is_startpoint;
}
bool IstaIncBackend::isClockPin(PinId pin) const {
  return attached && pin < pin_states.size() && pin_states[pin].is_clock;
}

bool IstaIncBackend::isClockPin(PinId pin, CornerMode mode) const {
  return attached && pin < pin_states.size() && pin_states[pin].is_clock_corner[modeIdx(mode)];
}
bool IstaIncBackend::isClockNet(NetId net) const {
  return attached && isClockNetEffective(net);
}

float IstaIncBackend::primaryClockPeriod() const { return primary_clk_period_s; }
float IstaIncBackend::designMaxSlewLimit() const { return design_max_slew_s; }
float IstaIncBackend::designMaxCapLimit() const { return design_max_cap_f; }
float IstaIncBackend::designMaxFanoutLimit() const { return design_max_fanout; }

void IstaIncBackend::setDesignMaxFanout(float max_fanout) {
  override_max_fanout = (max_fanout > 0.0f) ? max_fanout : kPosInf;
  if (attached) {
    design_max_fanout = std::min(design_max_fanout, override_max_fanout);
    for (auto& ps : pin_states) {
      ps.sdc_max_fanout = std::min(ps.sdc_max_fanout, override_max_fanout);
      ps.max_fanout = std::min(ps.max_fanout, override_max_fanout);
    }
    drv_sets_dirty = true;
    metrics_dirty = true;
  }
}

// --- Liberty Equivalence, Power & Cell Modeling Queries ---

std::vector<MasterId> IstaIncBackend::equivMasters(MasterId master) const {
  if (!attached || master >= master_models.size()) return {};
  const auto& sig = master_models[master].equiv_sig;
  if (sig.empty()) return {master};
  auto it = equiv_groups.find(sig);
  return it != equiv_groups.end() ? it->second : std::vector<MasterId>{master};
}

uint32_t IstaIncBackend::cmosSeriesStackDepth(MasterId master) const {
  if (!attached || master >= master_models.size()) return 1u;
  return master_models[master].stack_depth;
}

double IstaIncBackend::cellLeakagePowerW(MasterId master) const {
  if (!attached || master >= master_models.size()) return 0.0;
  return master_models[master].leakage_w;
}

double IstaIncBackend::masterLibertyArea(MasterId master) const {
  if (!attached || master >= master_models.size()) return 0.0;
  return master_models[master].lib_area;
}

bool IstaIncBackend::isMasterBuffer(MasterId master) const {
  return attached && master < master_models.size() && master_models[master].is_buffer;
}

bool IstaIncBackend::isMasterInverter(MasterId master) const {
  return attached && master < master_models.size() && master_models[master].is_inverter;
}

bool IstaIncBackend::isMasterSequential(MasterId master) const {
  return attached && master < master_models.size() && master_models[master].is_sequential;
}

bool IstaIncBackend::isMasterClockGating(MasterId master) const {
  return attached && master < master_models.size() && master_models[master].is_clock_gating;
}

bool IstaIncBackend::isMasterThreeState(MasterId master) const {
  return attached && master < master_models.size() && master_models[master].is_three_state;
}

bool IstaIncBackend::isPinThreeState(PinId pin) const {
  if (!attached || !design.isPinAlive(pin)) return false;
  if (design.pinDir(pin) == PinDir::kInout) return true;
  if (design.pinIsIoPort(pin)) return false;
  const InstId inst = design.pinInst(pin);
  if (inst == kInvalidId || !design.isInstAlive(inst)) return false;
  const MasterId mid = design.instMaster(inst);
  if (mid >= master_models.size()) return false;
  const auto& mm = master_models[mid];
  if (!mm.is_three_state) return false;
  auto matches = [&](const std::string& term) {
    if (mm.three_state_ports.contains(term)) return true;
    if (auto pit = mm.ports.find(term); pit != mm.ports.end() && pit->second.is_three_state) return true;
    for (const auto& bus : mm.three_state_buses)
      if (isBusMember(term, bus)) return true;
    return false;
  };
  const std::string term(design.pinTermName(pin));
  return matches(term) || (term.find('\\') != std::string::npos && matches(unescapePortName(term)));
}

bool IstaIncBackend::isMasterMacro(MasterId master) const {
  return attached && master < master_models.size() && master_models[master].is_macro;
}

float IstaIncBackend::masterPinCap(MasterId master, std::string_view term_name, CornerMode mode,
                                   RiseFall rf) const {
  if (!attached || master >= master_models.size()) return 0.0f;
  const auto& mm = master_models[master];
  auto it = mm.ports.find(std::string(term_name));
  if (it == mm.ports.end()) return 0.0f;
  return it->second.cap_f[modeIdx(mode)][rfIdx(rf)];
}

float IstaIncBackend::masterDriveResistance(MasterId master, CornerMode mode) const {
  if (!attached || master >= master_models.size()) return 0.0f;
  return master_models[master].drive_res_ohm[modeIdx(mode)];
}

namespace {

const IstaIncBackend::PortModel* resolveUniqueOutputPortModel(
    const IstaIncBackend::MasterModel& mm, std::string_view out_term, std::string* resolved_name) {
  if (!out_term.empty()) {
    auto it = mm.ports.find(std::string(out_term));
    if (it != mm.ports.end()) {
      if (resolved_name) *resolved_name = it->first;
      return &it->second;
    }
  }
  const IstaIncBackend::PortModel* unique_out = nullptr;
  std::string unique_name;
  int out_count = 0;
  for (const auto& [name, pm] : mm.ports) {
    if (pm.is_output) {
      unique_out = &pm;
      unique_name = name;
      ++out_count;
    }
  }
  if (out_count == 1) {
    if (resolved_name) *resolved_name = std::move(unique_name);
    return unique_out;
  }
  return nullptr;
}

}  // namespace

float IstaIncBackend::masterMaxCap(MasterId master, std::string_view out_term) const {
  if (!attached || master >= master_models.size()) return kPosInf;
  const auto& mm = master_models[master];
  if (!out_term.empty()) {
    const auto* pm = resolveUniqueOutputPortModel(mm, out_term, nullptr);
    return pm ? pm->max_cap_f : kPosInf;
  }
  for (const auto& [name, pm] : mm.ports) {
    (void)name;
    if (pm.is_output) return pm.max_cap_f;
  }
  return kPosInf;
}

float IstaIncBackend::masterMaxSlew(MasterId master, std::string_view term_name) const {
  if (!attached || master >= master_models.size()) return kPosInf;
  const auto& mm = master_models[master];
  if (!term_name.empty()) {
    const auto* pm = resolveUniqueOutputPortModel(mm, term_name, nullptr);
    return pm ? pm->max_slew_s : kPosInf;
  }
  for (const auto& [name, pm] : mm.ports) {
    (void)name;
    if (pm.is_output) return pm.max_slew_s;
  }
  return kPosInf;
}

std::string IstaIncBackend::masterLibraryName(MasterId master) const {
  if (!attached || master >= master_models.size()) return "";
  return master_models[master].lib_name;
}

CellArcPrediction IstaIncBackend::predictCellArc(MasterId master, std::string_view in_term,
                                                 std::string_view out_term, float load_cap_f,
                                                 float in_slew_s, CornerMode mode,
                                                 RiseFall out_rf) const {
  if (!attached || master >= master_models.size() || !master_models[master].valid) {
    return {};
  }
  std::string resolved_out(out_term);
  resolveUniqueOutputPortModel(master_models[master], out_term, &resolved_out);
  return evalCellArcModel(master_models[master], std::string(in_term), resolved_out,
                          load_cap_f, in_slew_s, mode, out_rf);
}

std::vector<LogicTermToken> IstaIncBackend::masterOutputFunction(MasterId master,
                                                                 std::string_view out_term) const {
  if (!attached || master >= master_models.size()) return {};
  const auto& mm = master_models[master];
  auto it = mm.ports.find(std::string(out_term));
  if (it == mm.ports.end()) return {};
  return it->second.func_tokens;
}

std::vector<CellArcNldm> IstaIncBackend::masterNldmArcs(MasterId master, CornerMode mode) const {
  std::vector<CellArcNldm> out;
  if (!attached || master >= master_models.size() || !master_models[master].valid) {
    return out;
  }
  const auto& mm = master_models[master];
  const int mi = modeIdx(mode);

  auto extractSurface = [](const ista::TimingTable& tbl, double time_scale,
                           double cap_scale) -> NldmSurface {
    NldmSurface surf;
    auto& mtbl = const_cast<ista::TimingTable&>(tbl);
    const auto& axes = mtbl.get_axis_list();
    const auto& vals = mtbl.get_value_list();
    if (vals.empty()) return surf;

    const double ts = (time_scale > 0.0) ? time_scale : 1.0;
    const double cs = (cap_scale > 0.0) ? cap_scale : 1.0;
    const double to_ps = 1000.0 / ts;
    const double to_pf = 1.0 / cs;

    if (axes.empty()) {
      const float v = static_cast<float>(vals.front() * to_ps);
      surf.slew_axis_ps = {10.0f, 100.0f};
      surf.cap_axis_pf = {0.001f, 0.050f};
      surf.values_ps = {v, v, v, v};
      return surf;
    }

    const bool cap_first =
        (mtbl.get_variable_type1() == ista::TimingTableVariableType::kOutputCapacitance);
    if (axes.size() == 1) {
      const size_t n0 = axes[0].size();
      if (n0 == 0 || vals.size() < n0) return surf;
      if (cap_first) {
        surf.slew_axis_ps = {10.0f, 100.0f};
        surf.cap_axis_pf.reserve(n0);
        for (double c : axes[0]) surf.cap_axis_pf.push_back(static_cast<float>(c * to_pf));
        surf.values_ps.resize(2 * n0);
        for (size_t j = 0; j < n0; ++j) {
          const float v = static_cast<float>(vals[j] * to_ps);
          surf.values_ps[j] = v;
          surf.values_ps[n0 + j] = v;
        }
      } else {
        surf.slew_axis_ps.reserve(n0);
        for (double s : axes[0]) surf.slew_axis_ps.push_back(static_cast<float>(s * to_ps));
        surf.cap_axis_pf = {0.001f, 0.050f};
        surf.values_ps.resize(n0 * 2);
        for (size_t i = 0; i < n0; ++i) {
          const float v = static_cast<float>(vals[i] * to_ps);
          surf.values_ps[i * 2 + 0] = v;
          surf.values_ps[i * 2 + 1] = v;
        }
      }
      return surf;
    }

    const size_t n0 = axes[0].size();
    const size_t n1 = axes[1].size();
    if (n0 == 0 || n1 == 0 || vals.size() < n0 * n1) return surf;
    if (!cap_first) {
      surf.slew_axis_ps.reserve(n0);
      surf.cap_axis_pf.reserve(n1);
      for (double s : axes[0]) surf.slew_axis_ps.push_back(static_cast<float>(s * to_ps));
      for (double c : axes[1]) surf.cap_axis_pf.push_back(static_cast<float>(c * to_pf));
      surf.values_ps.resize(n0 * n1);
      for (size_t k = 0; k < n0 * n1; ++k) {
        surf.values_ps[k] = static_cast<float>(vals[k] * to_ps);
      }
    } else {
      surf.slew_axis_ps.reserve(n1);
      surf.cap_axis_pf.reserve(n0);
      for (double s : axes[1]) surf.slew_axis_ps.push_back(static_cast<float>(s * to_ps));
      for (double c : axes[0]) surf.cap_axis_pf.push_back(static_cast<float>(c * to_pf));
      surf.values_ps.resize(n1 * n0);
      for (size_t i_slew = 0; i_slew < n1; ++i_slew) {
        for (size_t j_cap = 0; j_cap < n0; ++j_cap) {
          surf.values_ps[i_slew * n0 + j_cap] =
              static_cast<float>(vals[j_cap * n1 + i_slew] * to_ps);
        }
      }
    }
    return surf;
  };

  for (const auto& cam : mm.arcs) {
    if (cam.is_clock_arc[mi]) continue;
    const auto lanes = cam.effectiveLanes(mi);
    if (lanes.empty()) continue;

    // Pick the worst-case complete lane (both rise/fall delay & slew present) and combine
    // sense across lanes so conditional XOR/XNOR/MUX arcs are accurately marked non_unate.
    const ArcTablePair* chosen = nullptr;
    double best_score = -1.0;
    bool saw_pos = false;
    bool saw_neg = false;
    bool saw_non = false;
    for (const auto& lane : lanes) {
      if (lane.sense == ista::TimingArcSense::kPositive) saw_pos = true;
      else if (lane.sense == ista::TimingArcSense::kNegative) saw_neg = true;
      else saw_non = true;

      if (!(lane.has_delay[0] && lane.has_delay[1] && lane.has_slew[0] && lane.has_slew[1])) {
        continue;
      }
      auto& dr = const_cast<ista::TimingTable&>(lane.delay_tbl[0]).get_value_list();
      auto& df = const_cast<ista::TimingTable&>(lane.delay_tbl[1]).get_value_list();
      const double ts = (lane.time_scale > 0.0) ? lane.time_scale : 1.0;
      const double mid_r = dr.empty() ? 0.0 : (dr[dr.size() / 2] / ts);
      const double mid_f = df.empty() ? 0.0 : (df[df.size() / 2] / ts);
      const double score = mid_r + mid_f;
      if (!chosen || score > best_score) {
        chosen = &lane;
        best_score = score;
      }
    }
    if (!chosen) continue;

    CellArcNldm arc;
    arc.in_term = cam.in_term;
    arc.out_term = cam.out_term;
    if (saw_non || (saw_pos && saw_neg)) {
      arc.sense = 0;
    } else if (saw_pos) {
      arc.sense = 1;
    } else if (saw_neg) {
      arc.sense = -1;
    } else {
      arc.sense = 0;
    }
    arc.cell_rise = extractSurface(chosen->delay_tbl[0], chosen->time_scale, chosen->cap_scale);
    arc.cell_fall = extractSurface(chosen->delay_tbl[1], chosen->time_scale, chosen->cap_scale);
    arc.rise_trans = extractSurface(chosen->slew_tbl[0], chosen->time_scale, chosen->cap_scale);
    arc.fall_trans = extractSurface(chosen->slew_tbl[1], chosen->time_scale, chosen->cap_scale);
    if (!arc.cell_rise.values_ps.empty() && !arc.cell_fall.values_ps.empty() &&
        !arc.rise_trans.values_ps.empty() && !arc.fall_trans.values_ps.empty()) {
      out.push_back(std::move(arc));
    }
  }
  return out;
}

// --- Clock / Useful Skew / Parasitic Hooks ---

void IstaIncBackend::setPropagatedClock(bool propagated) {
  if (propagated_clock != propagated || propagated) {
    if (propagated) {
      // New clock flags since levelization are invalidated by topology replay.
      for (NetId nid : design_clock_nets) {
        if (nid >= net_caches.size() || !design.isNetAlive(nid) || !design.isClockNet(nid)) continue;
        saveNet(nid);
        net_caches[nid].rc_eval_dirty = true;
      }
    }
    propagated_clock = propagated;
    topo_dirty = true;
    metrics_dirty = true;
  }
}

bool IstaIncBackend::isPropagatedClock() const { return propagated_clock; }

void IstaIncBackend::setClockLatencyOffset(PinId clk_pin, float delta_s) {
  if (!attached || clk_pin >= pin_states.size()) return;
  savePin(clk_pin);
  pin_states[clk_pin].clk_latency_offset_s = delta_s;
  const InstId iid = design.pinInst(clk_pin);
  if (iid != kInvalidId) {
    dirty_insts.insert(iid);
    for (PinId pid : design.instPins(iid)) {
      const NetId nid = design.pinNet(pid);
      if (nid != kInvalidId && !design.isClockNet(nid)) dirty_nets.insert(nid);
    }
  }
  topo_dirty = true;
  metrics_dirty = true;
}

void IstaIncBackend::clearClockLatencyOffsets() {
  if (!attached) return;
  for (PinId pin = 0; pin < pin_states.size(); ++pin) {
    if (pin_states[pin].clk_latency_offset_s != 0) savePin(pin);
    pin_states[pin].clk_latency_offset_s = 0;
  }
  topo_dirty = true;
  metrics_dirty = true;
}

float IstaIncBackend::clockCpprCredit(PinId launch_clk_pin, PinId capture_clk_pin, CornerMode mode,
                                      RiseFall rf) const {
  if (!attached) return 0.0f;
  return computeClockCpprCredit(launch_clk_pin, rfIdx(rf), capture_clk_pin, rfIdx(rf), modeIdx(mode));
}

void IstaIncBackend::setNetRcTree(const NetRcTree& tree) {
  if (!attached || tree.net == kInvalidId) return;
  ensureSlotCapacities();
  if (tree.net >= net_caches.size()) return;
  saveNet(tree.net);
  auto& nc = net_caches[tree.net];
  const bool valid = !tree.segments.empty() || !tree.node_cap_f.empty();
  auto sp = valid ? std::make_shared<const NetRcTree>(tree) : std::shared_ptr<const NetRcTree>{};
  nc.rc_tree[0] = sp;
  nc.rc_tree[1] = std::move(sp);
  nc.has_rc_tree[0] = valid;
  nc.has_rc_tree[1] = valid;
  nc.eval_data.reset();
  nc.rc_eval_dirty = true;
  dirty_nets.insert(tree.net);
  metrics_dirty = true;
}

void IstaIncBackend::setNetRcTreeForCorner(CornerMode mode, const NetRcTree& tree) {
  if (!attached || tree.net == kInvalidId) return;
  ensureSlotCapacities();
  if (tree.net >= net_caches.size()) return;
  saveNet(tree.net);
  auto& nc = net_caches[tree.net];
  const int cm = modeIdx(mode);
  const bool valid = !tree.segments.empty() || !tree.node_cap_f.empty();
  nc.rc_tree[cm] =
      valid ? std::make_shared<const NetRcTree>(tree) : std::shared_ptr<const NetRcTree>{};
  nc.has_rc_tree[cm] = valid;
  nc.eval_data.reset();
  nc.rc_eval_dirty = true;
  dirty_nets.insert(tree.net);
  metrics_dirty = true;
}

void IstaIncBackend::clearNetParasitics(NetId net) {
  if (!attached || net >= net_caches.size()) return;
  saveNet(net);
  auto& nc = net_caches[net];
  nc.has_rc_tree[0] = nc.has_rc_tree[1] = false;
  nc.rc_tree[0].reset();
  nc.rc_tree[1].reset();
  nc.eval_data.reset();
  nc.has_dmp_pi[0][0] = nc.has_dmp_pi[0][1] = false;
  nc.has_dmp_pi[1][0] = nc.has_dmp_pi[1][1] = false;
  nc.last_driver_arc[0][0] = nc.last_driver_arc[0][1] = nullptr;
  nc.last_driver_arc[1][0] = nc.last_driver_arc[1][1] = nullptr;
  nc.rc_eval_dirty = true;
  dirty_nets.insert(net);
  metrics_dirty = true;
}

bool IstaIncBackend::hasNetRcTree(NetId net) const {
  return attached && net < net_caches.size() &&
         (net_caches[net].has_rc_tree[0] || net_caches[net].has_rc_tree[1]);
}

}  // namespace ieco
