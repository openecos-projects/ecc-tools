// SPDX-License-Identifier: MulanPSL-2.0
#include "IdbEcoInternal.hpp"

namespace ieco {

using namespace idb_eco_detail;

void DesignView::Impl::clearAll() {
  die_box = {};
  core_box = {};
  dbu_per_micron = 1000;
  row_height_dbu = 0;
  site_width_dbu = 0;
  has_regions = false;
  rows.clear();
  routing_layers.clear();
  routing_layer_name_to_idx.clear();
  placement_blockages.clear();
  masters.clear();
  seq_override_layers.clear();
  insts.clear();
  nets.clear();
  pins.clear();
  name_to_master.clear();
  name_to_inst.clear();
  name_to_net.clear();
  dirty_flush_insts.clear();
  dirty_flush_nets.clear();
  dirty_floating_pins.clear();
  alive_inst_count = 0;
  alive_net_count = 0;
  tx_stack.clear();
  in_rollback = false;
  committed_tx_count = 0;
  rolled_back_tx_count = 0;
  last_committed_tx_id = 0;
  last_rolled_back_tx_id = 0;
  topo_inst_log.clear();
  topo_net_log.clear();
  ++topo_mutation_seq;
  topo_log_base_seq = topo_mutation_seq;
}

PointDbu DesignView::Impl::computePinOffset(const PinRec& p) const {
  if (p.is_io || !isValidInst(p.inst_id)) return {0, 0};
  const auto& ir = insts[p.inst_id];
  if (!isValidMaster(ir.master_id)) return {0, 0};
  const auto& mr = masters[ir.master_id];
  auto tit = mr.term_map.find(p.term_name);
  PointDbu local{mr.size.w / 2, mr.size.h / 2};
  if (tit != mr.term_map.end()) {
    local = mr.terms[tit->second].local_offset;
  }
  return transformPinOffset(local, mr.size, ir.orient);
}

PointDbu DesignView::Impl::computePinLocation(const PinRec& p) const {
  if (p.is_io) return p.io_loc;
  if (!isValidInst(p.inst_id)) return {0, 0};
  const auto& ir = insts[p.inst_id];
  const auto off = computePinOffset(p);
  return {ir.loc.x + off.x, ir.loc.y + off.y};
}

std::vector<std::pair<int32_t, BoxDbu>> DesignView::Impl::computePinShapes(const PinRec& p) const {
  if (p.is_io) return p.io_shapes;
  if (!isValidInst(p.inst_id)) return {};
  const auto& ir = insts[p.inst_id];
  if (!isValidMaster(ir.master_id)) return {};
  const auto& mr = masters[ir.master_id];
  auto tit = mr.term_map.find(p.term_name);
  if (tit == mr.term_map.end()) return {};
  const auto& tr = mr.terms[tit->second];
  std::vector<std::pair<int32_t, BoxDbu>> out;
  out.reserve(tr.local_shapes.size());
  for (const auto& [lidx, lbox] : tr.local_shapes) {
    out.emplace_back(lidx, transformLocalBox(lbox, mr.size, ir.orient, ir.loc));
  }
  return out;
}

PinId DesignView::Impl::findBufferSignalInput(MasterId mid) const {
  if (!isValidMaster(mid)) return kInvalidId;
  const auto& mr = masters[mid];
  uint32_t idx = kInvalidId;
  uint32_t count = 0;
  for (uint32_t i = 0; i < mr.terms.size(); ++i) {
    if (mr.terms[i].is_pg) continue;
    if (mr.terms[i].dir == PinDir::kInput) {
      idx = i;
      ++count;
    }
  }
  return count == 1 ? idx : kInvalidId;
}

PinId DesignView::Impl::findBufferSignalOutput(MasterId mid) const {
  if (!isValidMaster(mid)) return kInvalidId;
  const auto& mr = masters[mid];
  uint32_t idx = kInvalidId;
  uint32_t count = 0;
  for (uint32_t i = 0; i < mr.terms.size(); ++i) {
    if (mr.terms[i].is_pg) continue;
    if (mr.terms[i].dir == PinDir::kOutput) {
      idx = i;
      ++count;
    }
  }
  return count == 1 ? idx : kInvalidId;
}

// ============================================================================
// DesignView Construction & Read Queries
// ============================================================================

DesignView::DesignView(EventBus& bus) : bus_(bus), impl_(new Impl()) {}
DesignView::~DesignView() { delete impl_; }

bool DesignView::isAttached() const { return impl_->attached; }

uint32_t DesignView::numInstSlots() const { return static_cast<uint32_t>(impl_->insts.size()); }
uint32_t DesignView::numNetSlots() const { return static_cast<uint32_t>(impl_->nets.size()); }
uint32_t DesignView::numPinSlots() const { return static_cast<uint32_t>(impl_->pins.size()); }
uint32_t DesignView::numMasters() const { return static_cast<uint32_t>(impl_->masters.size()); }
uint32_t DesignView::aliveInstCount() const { return impl_->alive_inst_count; }
uint32_t DesignView::aliveNetCount() const { return impl_->alive_net_count; }

bool DesignView::isInstAlive(InstId inst) const { return impl_->isValidInst(inst); }
bool DesignView::isNetAlive(NetId net) const { return impl_->isValidNet(net); }
bool DesignView::isPinAlive(PinId pin) const { return impl_->isValidPin(pin); }

std::string_view DesignView::instName(InstId inst) const {
  return impl_->isValidInst(inst) ? std::string_view(impl_->insts[inst].name) : std::string_view{};
}
std::string_view DesignView::netName(NetId net) const {
  return impl_->isValidNet(net) ? std::string_view(impl_->nets[net].name) : std::string_view{};
}
std::string_view DesignView::pinName(PinId pin) const {
  return impl_->isValidPin(pin) ? std::string_view(impl_->pins[pin].pin_name) : std::string_view{};
}
std::string_view DesignView::pinTermName(PinId pin) const {
  return impl_->isValidPin(pin) ? std::string_view(impl_->pins[pin].term_name) : std::string_view{};
}
std::string_view DesignView::masterName(MasterId master) const {
  return impl_->isValidMaster(master) ? std::string_view(impl_->masters[master].name)
                                      : std::string_view{};
}

InstId DesignView::findInst(std::string_view name) const {
  auto it = impl_->name_to_inst.find(std::string(name));
  if (it != impl_->name_to_inst.end() && impl_->isValidInst(it->second)) return it->second;
  return kInvalidId;
}

NetId DesignView::findNet(std::string_view name) const {
  auto it = impl_->name_to_net.find(std::string(name));
  if (it != impl_->name_to_net.end() && impl_->isValidNet(it->second)) return it->second;
  return kInvalidId;
}

MasterId DesignView::findMaster(std::string_view name) const {
  auto it = impl_->name_to_master.find(std::string(name));
  return it != impl_->name_to_master.end() ? it->second : kInvalidId;
}

PinId DesignView::findInstPin(InstId inst, std::string_view term_name) const {
  if (!impl_->isValidInst(inst)) return kInvalidId;
  for (PinId pid : impl_->insts[inst].pins) {
    if (impl_->isValidPin(pid) && impl_->pins[pid].term_name == term_name) {
      return pid;
    }
  }
  return kInvalidId;
}

std::string DesignView::makeUniqueInstName(std::string_view prefix) const {
  std::string base = prefix.empty() ? "eco_inst" : std::string(prefix);
  // Always append a monotonic suffix so a newly created ECO instance NEVER
  // reuses a previously deleted/soft-deleted instance name in OpenSTA/iDB.
  // Inside a trial naming domain, allocate from an isolated counter so shadow/rolled-back
  // trials NEVER advance the persistent unique_counter.
  if (impl_->trial_naming_depth > 0) {
    const std::string tag = impl_->trial_naming_tag.empty() ? "" : ("_" + impl_->trial_naming_tag);
    while (true) {
      std::string cand = base + "_tr" + std::to_string(impl_->trial_domain_gen) + tag + "_" +
                         std::to_string(impl_->trial_unique_counter++);
      if (impl_->name_to_inst.find(cand) == impl_->name_to_inst.end() &&
          impl_->name_to_net.find(cand) == impl_->name_to_net.end()) {
        return cand;
      }
    }
  }
  while (true) {
    std::string cand = base + "_" + std::to_string(impl_->unique_counter++);
    if (impl_->name_to_inst.find(cand) == impl_->name_to_inst.end() &&
        impl_->name_to_net.find(cand) == impl_->name_to_net.end()) {
      return cand;
    }
  }
}

std::string DesignView::makeUniqueNetName(std::string_view prefix) const {
  std::string base = prefix.empty() ? "eco_net" : std::string(prefix);
  // Always append a monotonic suffix so a newly created ECO net NEVER
  // aliases a previously deleted net name during speculative trials.
  if (impl_->trial_naming_depth > 0) {
    const std::string tag = impl_->trial_naming_tag.empty() ? "" : ("_" + impl_->trial_naming_tag);
    while (true) {
      std::string cand = base + "_tr" + std::to_string(impl_->trial_domain_gen) + tag + "_" +
                         std::to_string(impl_->trial_unique_counter++);
      if (impl_->name_to_net.find(cand) == impl_->name_to_net.end() &&
          impl_->name_to_inst.find(cand) == impl_->name_to_inst.end()) {
        return cand;
      }
    }
  }
  while (true) {
    std::string cand = base + "_" + std::to_string(impl_->unique_counter++);
    if (impl_->name_to_net.find(cand) == impl_->name_to_net.end() &&
        impl_->name_to_inst.find(cand) == impl_->name_to_inst.end()) {
      return cand;
    }
  }
}

DesignView::ScopedTrialNaming::ScopedTrialNaming(DesignView& design, std::string_view tag)
    : design_(design), active_(true) {
  design_.pushTrialNamingDomain(tag);
}

DesignView::ScopedTrialNaming::~ScopedTrialNaming() {
  if (active_) design_.popTrialNamingDomain();
}

void DesignView::pushTrialNamingDomain(std::string_view tag) {
  if (impl_->trial_naming_depth == 0) {
    ++impl_->trial_domain_gen;
    impl_->trial_naming_tag = std::string(tag);
  }
  ++impl_->trial_naming_depth;
}

void DesignView::popTrialNamingDomain() {
  if (impl_->trial_naming_depth > 0) {
    --impl_->trial_naming_depth;
    if (impl_->trial_naming_depth == 0) {
      impl_->trial_naming_tag.clear();
    }
  }
}

bool DesignView::inTrialNamingDomain() const { return impl_->trial_naming_depth > 0; }

uint64_t DesignView::uniqueNameCounter() const { return impl_->unique_counter; }

std::string_view DesignView::designName() const { return impl_->design_name; }
BoxDbu DesignView::dieBox() const { return impl_->die_box; }
BoxDbu DesignView::coreBox() const { return impl_->core_box; }
int32_t DesignView::dbuPerMicron() const { return impl_->dbu_per_micron; }
int32_t DesignView::rowHeightDbu() const { return impl_->row_height_dbu; }
int32_t DesignView::siteWidthDbu() const { return impl_->site_width_dbu; }
const std::vector<RowInfo>& DesignView::rows() const { return impl_->rows; }
const std::vector<RoutingLayerInfo>& DesignView::routingLayers() const {
  return impl_->routing_layers;
}
const std::vector<BoxDbu>& DesignView::placementBlockages() const {
  return impl_->placement_blockages;
}
bool DesignView::hasRegions() const { return impl_->has_regions; }

PointDbu DesignView::instLocation(InstId inst) const {
  return impl_->isValidInst(inst) ? impl_->insts[inst].loc : PointDbu{};
}
Orient DesignView::instOrient(InstId inst) const {
  return impl_->isValidInst(inst) ? impl_->insts[inst].orient : Orient::kNone;
}
PlacementStatus DesignView::instStatus(InstId inst) const {
  return impl_->isValidInst(inst) ? impl_->insts[inst].status : PlacementStatus::kUnplaced;
}
MasterId DesignView::instMaster(InstId inst) const {
  return impl_->isValidInst(inst) ? impl_->insts[inst].master_id : kInvalidId;
}

BoxDbu DesignView::instBBox(InstId inst) const {
  if (!impl_->isValidInst(inst)) return {};
  const auto& ir = impl_->insts[inst];
  if (!impl_->isValidMaster(ir.master_id)) return {};
  const auto sz = orientedSize(impl_->masters[ir.master_id].size, ir.orient);
  return {ir.loc.x, ir.loc.y, ir.loc.x + sz.w, ir.loc.y + sz.h};
}

HaloDbu DesignView::instHalo(InstId inst) const {
  if (!impl_->isValidInst(inst)) return {};
  const auto& ir = impl_->insts[inst];
  return transformHalo(ir.raw_halo, ir.orient);
}

bool DesignView::isInstFixed(InstId inst) const {
  if (!impl_->isValidInst(inst)) return false;
  const auto s = impl_->insts[inst].status;
  return s == PlacementStatus::kFixed || s == PlacementStatus::kCover;
}
bool DesignView::isInstPlaced(InstId inst) const {
  if (!impl_->isValidInst(inst)) return false;
  return impl_->insts[inst].status != PlacementStatus::kUnplaced;
}
bool DesignView::isInstDontTouch(InstId inst) const {
  return impl_->isValidInst(inst) && impl_->insts[inst].dont_touch;
}
bool DesignView::isInstSequential(InstId inst) const {
  if (!impl_->isValidInst(inst)) return false;
  const auto& ir = impl_->insts[inst];
  if (impl_->isValidMaster(ir.master_id)) {
    const int8_t lib_seq = impl_->masters[ir.master_id].lib_sequential;
    if (lib_seq != -1) return lib_seq == 1;
  }
  return ir.is_sequential;
}

SizeDbu DesignView::masterSize(MasterId master) const {
  return impl_->isValidMaster(master) ? impl_->masters[master].size : SizeDbu{};
}
MasterClass DesignView::masterClass(MasterId master) const {
  return impl_->isValidMaster(master) ? impl_->masters[master].master_class
                                      : MasterClass::kUnknown;
}
std::string_view DesignView::masterSiteName(MasterId master) const {
  return impl_->isValidMaster(master) ? std::string_view(impl_->masters[master].site_name)
                                      : std::string_view{};
}
std::vector<std::string> DesignView::masterTermNames(MasterId master) const {
  std::vector<std::string> out;
  if (!impl_->isValidMaster(master)) return out;
  for (const auto& t : impl_->masters[master].terms) {
    if (!t.is_pg) out.push_back(t.name);
  }
  return out;
}
bool DesignView::isMasterCore(MasterId m) const {
  const auto c = masterClass(m);
  return c == MasterClass::kCore || c == MasterClass::kCoreFiller ||
         c == MasterClass::kCoreWelltap;
}
bool DesignView::isMasterFiller(MasterId m) const {
  return masterClass(m) == MasterClass::kCoreFiller;
}
bool DesignView::isMasterEndcap(MasterId m) const {
  return masterClass(m) == MasterClass::kEndcap;
}
bool DesignView::isMasterWelltap(MasterId m) const {
  return masterClass(m) == MasterClass::kCoreWelltap;
}
bool DesignView::isMasterBlock(MasterId m) const {
  return masterClass(m) == MasterClass::kBlock;
}
bool DesignView::isMasterPad(MasterId m) const { return masterClass(m) == MasterClass::kPad; }

bool DesignView::isInstProtected(InstId inst) const {
  if (!impl_->isValidInst(inst)) return true;
  const auto& ir = impl_->insts[inst];
  if (ir.dont_touch) return true;
  const auto mc = masterClass(ir.master_id);
  return mc == MasterClass::kBlock || mc == MasterClass::kPad ||
         mc == MasterClass::kCoreFiller || mc == MasterClass::kEndcap ||
         mc == MasterClass::kCoreWelltap;
}

bool DesignView::isClockNet(NetId net) const {
  return impl_->isValidNet(net) && impl_->nets[net].is_clock;
}
bool DesignView::isDontTouchNet(NetId net) const {
  return impl_->isValidNet(net) && impl_->nets[net].dont_touch;
}
bool DesignView::isDontUseMaster(MasterId master) const {
  return impl_->isValidMaster(master) && impl_->masters[master].dont_use;
}

std::vector<PinId> DesignView::instPins(InstId inst) const {
  if (!impl_->isValidInst(inst)) return {};
  std::vector<PinId> out;
  out.reserve(impl_->insts[inst].pins.size());
  for (PinId pid : impl_->insts[inst].pins) {
    if (impl_->isValidPin(pid)) out.push_back(pid);
  }
  return out;
}

std::vector<PinId> DesignView::netPins(NetId net) const {
  if (!impl_->isValidNet(net)) return {};
  return impl_->nets[net].pins;
}

PinId DesignView::netDriverPin(NetId net) const {
  if (!impl_->isValidNet(net)) return kInvalidId;
  const auto& nr = impl_->nets[net];
  if (nr.driver_cache_valid) {
    if (nr.cached_driver == kInvalidId || impl_->isValidPin(nr.cached_driver)) {
      return nr.cached_driver;
    }
  }
  PinId io_driver = kInvalidId;
  for (PinId pid : nr.pins) {
    if (!impl_->isValidPin(pid)) continue;
    const auto& p = impl_->pins[pid];
    if (!p.is_io && p.dir == PinDir::kOutput) {
      return pid;
    }
    if (p.is_io && (p.dir == PinDir::kInput || p.dir == PinDir::kInout) &&
        io_driver == kInvalidId) {
      io_driver = pid;
    }
  }
  return io_driver;
}

InstId DesignView::pinInst(PinId pin) const {
  return impl_->isValidPin(pin) ? impl_->pins[pin].inst_id : kInvalidId;
}
NetId DesignView::pinNet(PinId pin) const {
  return impl_->isValidPin(pin) ? impl_->pins[pin].net_id : kInvalidId;
}
PinDir DesignView::pinDir(PinId pin) const {
  return impl_->isValidPin(pin) ? impl_->pins[pin].dir : PinDir::kUnknown;
}
PointDbu DesignView::pinOffset(PinId pin) const {
  return impl_->isValidPin(pin) ? impl_->computePinOffset(impl_->pins[pin]) : PointDbu{};
}
PointDbu DesignView::pinLocation(PinId pin) const {
  return impl_->isValidPin(pin) ? impl_->computePinLocation(impl_->pins[pin]) : PointDbu{};
}
std::vector<std::pair<int32_t, BoxDbu>> DesignView::pinShapes(PinId pin) const {
  return impl_->isValidPin(pin) ? impl_->computePinShapes(impl_->pins[pin])
                                : std::vector<std::pair<int32_t, BoxDbu>>{};
}
bool DesignView::pinIsIoPort(PinId pin) const {
  return impl_->isValidPin(pin) && impl_->pins[pin].is_io;
}

// ============================================================================
// Flags & Protection Policies
// ============================================================================

void DesignView::setDontTouchInst(InstId inst, bool flag) {
  if (!impl_->isValidInst(inst)) return;
  auto& ir = impl_->insts[inst];
  if (ir.dont_touch == flag) return;
  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kSetDontTouchInst;
  cmd.id = inst;
  cmd.old_flag = ir.dont_touch;
  impl_->pushUndo(std::move(cmd));
  ir.dont_touch = flag;
}

void DesignView::setDontTouchNet(NetId net, bool flag) {
  if (!impl_->isValidNet(net)) return;
  auto& nr = impl_->nets[net];
  if (nr.dont_touch == flag) return;
  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kSetDontTouchNet;
  cmd.id = net;
  cmd.old_flag = nr.dont_touch;
  impl_->pushUndo(std::move(cmd));
  nr.dont_touch = flag;
}

void DesignView::setDontUseMaster(MasterId master, bool flag) {
  if (!impl_->isValidMaster(master)) return;
  auto& mr = impl_->masters[master];
  if (mr.dont_use == flag) return;
  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kSetDontUseMaster;
  cmd.id = master;
  cmd.old_flag = mr.dont_use;
  impl_->pushUndo(std::move(cmd));
  mr.dont_use = flag;
}

DesignView::Impl::SeqOverrideLayer& DesignView::Impl::getOrCreateSeqOverrideLayer(const void* owner) {
  for (auto& layer : seq_override_layers) {
    if (layer.owner == owner) return layer;
  }
  seq_override_layers.push_back({owner, {}});
  return seq_override_layers.back();
}

void DesignView::Impl::recomputeMasterSequentialOverrides() {
  const auto manual = std::find_if(seq_override_layers.begin(), seq_override_layers.end(),
                                   [](const auto& layer) { return layer.owner == nullptr; });
  for (MasterId mid = 0; mid < masters.size(); ++mid) {
    auto& value = masters[mid].lib_sequential;
    value = -1;
    if (manual != seq_override_layers.end() && mid < manual->values.size() && manual->values[mid] != -1) {
      value = manual->values[mid];
      continue;
    }
    for (const auto& layer : seq_override_layers) {
      if (layer.owner && mid < layer.values.size() && layer.values[mid] != -1) {
        value = layer.values[mid];
        break;
      }
    }
  }
}

void DesignView::setMasterSequential(MasterId master, bool is_seq) {
  if (!impl_->isValidMaster(master)) return;
  auto& values = impl_->getOrCreateSeqOverrideLayer(nullptr).values;
  if (master >= values.size()) values.resize(impl_->masters.size(), -1);
  values[master] = is_seq ? 1 : 0;
  impl_->recomputeMasterSequentialOverrides();
}

void DesignView::setMasterSequentialOverrides(const void* owner, std::span<const int8_t> overrides) {
  auto& values = impl_->getOrCreateSeqOverrideLayer(owner).values;
  values.assign(overrides.begin(), overrides.end());
  impl_->recomputeMasterSequentialOverrides();
}

void DesignView::clearMasterSequentialOverrides(const void* owner) {
  std::erase_if(impl_->seq_override_layers, [owner](const auto& layer) { return layer.owner == owner; });
  impl_->recomputeMasterSequentialOverrides();
}

void DesignView::clearMasterSequentialOverrides() {
  impl_->seq_override_layers.clear();
  impl_->recomputeMasterSequentialOverrides();
}

void DesignView::setClockNet(NetId net, bool flag) {
  if (!impl_->isValidNet(net)) return;
  auto& nr = impl_->nets[net];
  if (nr.is_clock == flag) return;
  Impl::UndoCmd cmd;
  cmd.kind = Impl::UndoKind::kSetClockNet;
  cmd.id = net;
  cmd.old_flag = nr.is_clock;
  impl_->pushUndo(std::move(cmd));
  nr.is_clock = flag;
  impl_->markNetDirty(net);
  impl_->recordTopoNet(net);
}

uint64_t DesignView::topologyMutationSeq() const {
  return impl_->topo_mutation_seq;
}

bool DesignView::collectTopologyMutationsSince(uint64_t& since_seq,
                                               std::vector<InstId>& out_insts,
                                               std::vector<NetId>& out_nets) const {
  const uint64_t cur_seq = impl_->topo_mutation_seq;
  if (since_seq >= cur_seq) {
    since_seq = cur_seq;
    return true;
  }
  if (since_seq < impl_->topo_log_base_seq) {
    since_seq = cur_seq;
    return false;
  }
  auto cmp_seq = [](uint64_t seq, const auto& entry) { return seq < entry.first; };
  auto i_it = std::upper_bound(impl_->topo_inst_log.begin(), impl_->topo_inst_log.end(),
                               since_seq, cmp_seq);
  for (; i_it != impl_->topo_inst_log.end(); ++i_it) {
    out_insts.push_back(i_it->second);
  }
  auto n_it = std::upper_bound(impl_->topo_net_log.begin(), impl_->topo_net_log.end(),
                               since_seq, cmp_seq);
  for (; n_it != impl_->topo_net_log.end(); ++n_it) {
    out_nets.push_back(n_it->second);
  }
  since_seq = cur_seq;
  return true;
}

// ============================================================================
// Structural Hash, GPU CSR Bridge & Raw iDB Accessors
// ============================================================================

uint64_t DesignView::computeStructureHash() const {
  uint64_t h = 14695981039346656037ULL;
  std::vector<InstId> alive_insts;
  alive_insts.reserve(impl_->alive_inst_count);
  for (InstId i = 0; i < impl_->insts.size(); ++i) {
    if (impl_->insts[i].alive) alive_insts.push_back(i);
  }
  std::sort(alive_insts.begin(), alive_insts.end(), [&](InstId a, InstId b) {
    return impl_->insts[a].name < impl_->insts[b].name;
  });
  fnv1aHashVal(h, alive_insts.size());
  for (InstId iid : alive_insts) {
    const auto& ir = impl_->insts[iid];
    fnv1aHashStr(h, ir.name);
    fnv1aHashStr(h, masterName(ir.master_id));
    fnv1aHashVal(h, ir.loc.x);
    fnv1aHashVal(h, ir.loc.y);
    fnv1aHashVal(h, static_cast<uint8_t>(ir.orient));
    fnv1aHashVal(h, static_cast<uint8_t>(ir.status));
    fnv1aHashVal(h, static_cast<uint8_t>(ir.dont_touch));
  }

  std::vector<NetId> alive_nets;
  alive_nets.reserve(impl_->alive_net_count);
  for (NetId n = 0; n < impl_->nets.size(); ++n) {
    if (impl_->nets[n].alive) alive_nets.push_back(n);
  }
  std::sort(alive_nets.begin(), alive_nets.end(), [&](NetId a, NetId b) {
    return impl_->nets[a].name < impl_->nets[b].name;
  });
  fnv1aHashVal(h, alive_nets.size());
  for (NetId nid : alive_nets) {
    const auto& nr = impl_->nets[nid];
    fnv1aHashStr(h, nr.name);
    fnv1aHashVal(h, static_cast<uint8_t>(nr.is_clock));
    fnv1aHashVal(h, static_cast<uint8_t>(nr.dont_touch));
    fnv1aHashVal(h, nr.pins.size());
    for (PinId pid : nr.pins) {
      if (!impl_->isValidPin(pid)) continue;
      const auto& pr = impl_->pins[pid];
      fnv1aHashVal(h, static_cast<uint8_t>(pr.is_io));
      if (pr.is_io) {
        fnv1aHashStr(h, pr.pin_name);
      } else {
        fnv1aHashStr(h, instName(pr.inst_id));
        fnv1aHashStr(h, pr.term_name);
      }
    }
  }
  return h;
}

PlacementCsrSnapshot DesignView::exportPlacementCsr() const {
  PlacementCsrSnapshot snap;
  std::vector<InstId> movable;
  std::vector<InstId> fixed_insts;
  for (InstId iid = 0; iid < impl_->insts.size(); ++iid) {
    if (!impl_->insts[iid].alive) continue;
    if (isInstFixed(iid) || isMasterBlock(impl_->insts[iid].master_id)) {
      fixed_insts.push_back(iid);
    } else {
      movable.push_back(iid);
    }
  }
  std::vector<PinId> io_pins;
  for (PinId pid = 0; pid < impl_->pins.size(); ++pid) {
    if (impl_->pins[pid].alive && impl_->pins[pid].is_io) {
      io_pins.push_back(pid);
    }
  }

  snap.num_movable_nodes = static_cast<uint32_t>(movable.size());
  snap.num_terminal_nodes = static_cast<uint32_t>(fixed_insts.size());
  snap.num_terminal_nis = static_cast<uint32_t>(io_pins.size());

  const size_t total_nodes = movable.size() + fixed_insts.size() + io_pins.size();
  snap.node_x.reserve(total_nodes);
  snap.node_y.reserve(total_nodes);
  snap.node_size_x.reserve(total_nodes);
  snap.node_size_y.reserve(total_nodes);
  snap.node_to_inst_id.reserve(total_nodes);

  std::unordered_map<InstId, int32_t> inst_to_node;
  std::unordered_map<PinId, int32_t> io_to_node;
  auto pushInstNode = [&](InstId iid) {
    const int32_t node_idx = static_cast<int32_t>(snap.node_x.size());
    inst_to_node[iid] = node_idx;
    const auto bb = instBBox(iid);
    snap.node_x.push_back(static_cast<float>(bb.xl));
    snap.node_y.push_back(static_cast<float>(bb.yl));
    snap.node_size_x.push_back(static_cast<float>(bb.width()));
    snap.node_size_y.push_back(static_cast<float>(bb.height()));
    snap.node_to_inst_id.push_back(iid);
  };
  for (InstId iid : movable) pushInstNode(iid);
  for (InstId iid : fixed_insts) pushInstNode(iid);
  for (PinId pid : io_pins) {
    const int32_t node_idx = static_cast<int32_t>(snap.node_x.size());
    io_to_node[pid] = node_idx;
    snap.node_x.push_back(static_cast<float>(impl_->pins[pid].io_loc.x));
    snap.node_y.push_back(static_cast<float>(impl_->pins[pid].io_loc.y));
    snap.node_size_x.push_back(0.0f);
    snap.node_size_y.push_back(0.0f);
    snap.node_to_inst_id.push_back(kInvalidId);
  }

  snap.flat_net2pin_start_map.push_back(0);
  for (NetId nid = 0; nid < impl_->nets.size(); ++nid) {
    if (!impl_->nets[nid].alive) continue;
    const int32_t net_idx = static_cast<int32_t>(snap.net_index_to_net_id.size());
    snap.net_index_to_net_id.push_back(nid);
    for (PinId pid : impl_->nets[nid].pins) {
      if (!impl_->isValidPin(pid)) continue;
      const auto& pr = impl_->pins[pid];
      int32_t node_idx = -1;
      PointDbu off{0, 0};
      if (pr.is_io) {
        auto it = io_to_node.find(pid);
        if (it != io_to_node.end()) node_idx = it->second;
      } else {
        auto it = inst_to_node.find(pr.inst_id);
        if (it != inst_to_node.end()) {
          node_idx = it->second;
          off = impl_->computePinOffset(pr);
        }
      }
      if (node_idx < 0) continue;
      const int32_t flat_pin_idx = static_cast<int32_t>(snap.pin2node_map.size());
      snap.pin2node_map.push_back(node_idx);
      snap.pin2net_map.push_back(net_idx);
      snap.pin_offset_x.push_back(static_cast<float>(off.x));
      snap.pin_offset_y.push_back(static_cast<float>(off.y));
      snap.flat_net2pin_map.push_back(flat_pin_idx);
    }
    snap.flat_net2pin_start_map.push_back(static_cast<int32_t>(snap.flat_net2pin_map.size()));
  }
  return snap;
}

void DesignView::writeBackCoordinates(std::span<const float> x, std::span<const float> y,
                                      std::span<const InstId> node_to_inst_id) {
  const size_t n = std::min({x.size(), y.size(), node_to_inst_id.size()});
  for (size_t i = 0; i < n; ++i) {
    const InstId iid = node_to_inst_id[i];
    if (!impl_->isValidInst(iid) || isInstFixed(iid)) continue;
    const PointDbu loc{static_cast<int32_t>(std::lround(x[i])),
                       static_cast<int32_t>(std::lround(y[i]))};
    moveInst(iid, loc, impl_->insts[iid].orient, PlacementStatus::kPlaced);
  }
}

idb::IdbDesign* DesignView::rawIdbDesign() const { return impl_->idb_design; }
idb::IdbLayout* DesignView::rawIdbLayout() const { return impl_->idb_layout; }
idb::IdbInstance* DesignView::rawIdbInstance(InstId inst) const {
  return impl_->isValidInst(inst) ? impl_->insts[inst].raw : nullptr;
}
idb::IdbNet* DesignView::rawIdbNet(NetId net) const {
  return impl_->isValidNet(net) ? impl_->nets[net].raw : nullptr;
}
idb::IdbCellMaster* DesignView::rawIdbMaster(MasterId master) const {
  return impl_->isValidMaster(master) ? impl_->masters[master].raw : nullptr;
}

}  // namespace ieco
