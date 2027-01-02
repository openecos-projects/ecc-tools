// SPDX-License-Identifier: GPL-3.0-or-later
#include "OpenStaIncInternal.hpp"

#include <algorithm>
#include <atomic>

namespace ieco::opensta_detail {
namespace {
std::atomic<uint64_t> g_incremental_update_count{0};
std::atomic<uint64_t> g_arrival_update_count{0};
}  // namespace

uint64_t debugIncrementalUpdateCount() {
  return g_incremental_update_count.load(std::memory_order_relaxed);
}

uint64_t debugArrivalUpdateCount() {
  return g_arrival_update_count.load(std::memory_order_relaxed);
}
}  // namespace ieco::opensta_detail
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <thread>
#include <unordered_set>

#include <tcl.h>

#include "search/Genclks.hh"
#include "search/Latches.hh"
#include "search/Levelize.hh"
#include "search/Sim.hh"
#include "search/Tag.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Clock.hh"
#include "sta/ClockLatency.hh"
#include "sta/CycleAccting.hh"
#include "sta/Error.hh"
#include "sta/ExceptionPath.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Network.hh"
#include "sta/Path.hh"
#include "sta/PathEnd.hh"
#include "sta/PathExpanded.hh"
#include "sta/PortDirection.hh"
#include "sta/SearchPred.hh"
#include "sta/StaMain.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/VisitPathEnds.hh"

namespace sta {
extern const char* tcl_inits[];
}

extern "C" {
extern int Sta_Init(Tcl_Interp* interp);
}

namespace ieco {

using namespace opensta_detail;

// ============================================================================
// Factory
// ============================================================================

std::unique_ptr<ITimingBackend> createOpenStaIncBackend(DesignView& design, EventBus& bus) {
  return std::make_unique<OpenStaIncBackend>(design, bus);
}

// ============================================================================
// IecoStaReport & IecoSta
// ============================================================================

size_t IecoStaReport::printConsole(const char* buffer, size_t length) {
  if (!buffer || length == 0) return 0;
  if (verbose_) {
    return std::fwrite(buffer, 1, length, stderr);
  }
  // Suppress routine info banners; still forward explicit Error/Critical messages to stderr.
  const std::string_view sv(buffer, length);
  if (sv.find("Error") != std::string_view::npos ||
      sv.find("Critical") != std::string_view::npos) {
    return std::fwrite(buffer, 1, length, stderr);
  }
  return length;
}

void IecoSta::makeReport() {
  ieco_report_ = new IecoStaReport();
  report_ = ieco_report_;
}

// ============================================================================
// Global OpenSTA / Tcl Coordination
// ============================================================================

std::recursive_mutex& OpenStaIncBackend::staGlobalMutex() {
  static std::recursive_mutex mtx;
  return mtx;
}

void OpenStaIncBackend::ensureOpenStaProcessInit() {
  static std::once_flag once;
  std::call_once(once, []() { sta::initSta(); });
}

OpenStaIncBackend::ScopedStaTcl::ScopedStaTcl(sta::Sta* target) : lock(staGlobalMutex()) {
  prev_sta = sta::Sta::sta();
  sta::Sta::setSta(target);
}

OpenStaIncBackend::ScopedStaTcl::~ScopedStaTcl() { sta::Sta::setSta(prev_sta); }

namespace {

// Advance the slow pointer every other step of the caller's prevPath walk.
// A meeting means the caller has already visited the full tail and cycle.
struct PrevPathCycleGuard {
  const sta::Path* slow;
  size_t steps = 0;

  bool reachedCycle(const sta::Path* cur) {
    ++steps;
    if ((steps & 1u) == 0u && slow && !slow->isNull()) slow = slow->prevPath();
    return cur == slow;
  }
};

bool isClockedLatchArc(const sta::Path* cur, const sta::TimingRole* role,
                       const sta::StaState* st) {
  if (!role || !role->isLatchDtoQ()) return false;
  const sta::Edge* edge = cur->prevEdge(st);
  return st->latches() && edge && st->latches()->isLatchDtoQ(edge, cur->mode(st));
}

bool isIoLaunchPath(const sta::Path* p, const sta::StaState* st) {
  if (!p || p->isNull() || !st) return false;
  const sta::Path* cur = p;
  const sta::Path* start = p;
  PrevPathCycleGuard guard{p};
  while (cur) {
    start = cur;
    const sta::Path* prev = cur->prevPath();
    if (!prev || prev->isNull() || prev->isClock(st)) break;

    // PathExpanded starts at a borrowing latch's Q, but traces through an open latch.
    if (const sta::TimingArc* arc = cur->prevArc(st)) {
      const sta::TimingRole* role = arc->role();
      if (role == sta::TimingRole::regClkToQ() || role == sta::TimingRole::latchEnToQ() ||
          isClockedLatchArc(cur, role, st)) {
        return false;
      }
    }
    cur = prev;
    if (guard.reachedCycle(cur)) return false;
  }
  if (!start || start->isNull()) return false;
  if (const sta::Tag* t = start->tag(st); t && t->inputDelay() != nullptr) return true;
  const sta::Pin* spin = start->pin(st);
  return spin != nullptr && st->network() && st->network()->isTopLevelPort(spin);
}

// PathExpanded stops at a clocked D->Q before the first launch boundary.
// After a register or enable arc it keeps walking the clock path to its root.
bool canExpandPath(const sta::Path* path, const sta::StaState* st) {
  if (!path || path->isNull()) return false;
  PrevPathCycleGuard guard{path};
  bool found_start = false;
  while (const sta::Path* prev = path->prevPath()) {
    if (prev->isNull()) return false;
    if (!found_start) {
      const sta::TimingArc* arc = path->prevArc(st);
      if (!arc || !arc->role()) return false;
      const sta::TimingRole* role = arc->role();
      if (isClockedLatchArc(path, role, st)) return true;
      found_start = role == sta::TimingRole::regClkToQ() || role == sta::TimingRole::latchEnToQ();
    }
    path = prev;
    if (guard.reachedCycle(path)) return false;
  }
  return true;
}

std::string quoteTclWord(std::string_view word) {
  std::string out;
  out.reserve(word.size() + 2);
  out.push_back('{');
  for (char c : word) {
    if (c == '{' || c == '}' || c == '\\') out.push_back('\\');
    out.push_back(c);
  }
  out.push_back('}');
  return out;
}

}  // namespace

// ============================================================================
// Constructor / Destructor / Helpers
// ============================================================================

OpenStaIncBackend::OpenStaIncBackend(DesignView& design, EventBus& bus)
    : design_(design), bus_(bus) {}

OpenStaIncBackend::~OpenStaIncBackend() { detach(); }

void OpenStaIncBackend::clearInternalState() {
  master_caches_.clear();
  inst_to_sta_.clear();
  synced_inst_master_.clear();
  synced_inst_pins_.clear();
  net_to_sta_.clear();
  synced_net_pins_.clear();
  pin_to_sta_.clear();
  synced_pin_net_.clear();
  synced_pin_net_pos_.clear();
  cached_pin_late_slew_.clear();
  sta_pin_to_id_.clear();
  dirty_pins_.clear();
  for (int c = 0; c < 2; ++c) {
    rc_trees_[c].clear();
    pi_elmore_backups_[c].clear();
    has_rc_tree_[c].clear();
    rc_dirty_[c].clear();
  }
  clk_latency_offsets_.clear();
  dirty_insts_.clear();
  dirty_nets_.clear();
  slew_viol_pins_.clear();
  cap_viol_nets_.clear();
  fo_viol_nets_.clear();
  cached_is_clk_net_.clear();
  synced_clk_net_version_ = 0;
  reconciled_topo_seq_ = 0;
  unique_sta_child_seq_ = 1;
  sdc_clock_or_annot_insts_.clear();
  tombstoned_sta_insts_.clear();
  trial_stack_.clear();
  ep_cache_valid_ = false;
  ep_cache_.clear();
  ep_cache_idx_.clear();
  late_scene_seq_.clear();
  early_scene_seq_.clear();
  all_scene_seq_.clear();
  late_scene_ = nullptr;
  early_scene_ = nullptr;
  late_parasitics_ = nullptr;
  early_parasitics_ = nullptr;
  concrete_net_ = nullptr;
  top_inst_ = nullptr;
  dual_corner_ = false;
  has_generated_clocks_ = false;
  genclk_masters_dirty_ = false;
  genclk_cache_.clear();
  split_corner_parasitics_ = false;
  had_spef_loaded_ = false;
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  drv_sets_dirty_ = true;
  rollback_baseline_valid_ = false;
  prev_paths_cleared_ = false;
  ensured_dcalc_max_level_ = -1;
  cached_metrics_ = {};
  cached_group_metrics_ = {};
  primary_clk_period_s_ = 0.0f;
  design_max_slew_s_ = kPosInf;
  design_max_cap_f_ = kPosInf;
  design_max_fanout_ = kPosInf;
}

bool OpenStaIncBackend::evalTclCommand(const std::string& cmd, std::string* err_out) {
  if (!interp_ || !sta_) return false;
  ScopedStaTcl guard(sta_.get());
  const int rc = Tcl_Eval(interp_, cmd.c_str());
  if (rc != TCL_OK) {
    if (err_out) {
      const char* res = Tcl_GetStringResult(interp_);
      *err_out = res ? std::string(res) : "Tcl_Eval failed";
    }
    return false;
  }
  return true;
}

sta::Scene* OpenStaIncBackend::sceneFor(CornerMode mode) const {
  return (mode == CornerMode::kLate) ? late_scene_ : (early_scene_ ? early_scene_ : late_scene_);
}

const sta::SceneSeq& OpenStaIncBackend::scenesFor(CornerMode mode) const {
  return (mode == CornerMode::kLate) ? late_scene_seq_ : early_scene_seq_;
}

sta::Vertex* OpenStaIncBackend::pinVertex(PinId pin) const {
  if (!attached_ || !sta_ || pin >= pin_to_sta_.size() || !design_.isPinAlive(pin)) return nullptr;
  sta::Pin* spin = pin_to_sta_[pin];
  if (!spin) return nullptr;
  sta::Graph* graph = sta_->graph();
  if (!graph) return nullptr;
  if (design_.pinIsIoPort(pin)) {
    return (design_.pinDir(pin) == PinDir::kInput) ? graph->pinDrvrVertex(spin)
                                                   : graph->pinLoadVertex(spin);
  }
  return (design_.pinDir(pin) == PinDir::kOutput) ? graph->pinDrvrVertex(spin)
                                                  : graph->pinLoadVertex(spin);
}

PinId OpenStaIncBackend::lookupPinId(const sta::Pin* pin) const {
  if (!pin) return kInvalidId;
  auto it = sta_pin_to_id_.find(pin);
  return (it != sta_pin_to_id_.end()) ? it->second : kInvalidId;
}

namespace {
constexpr uint8_t kStaClkNetBit = 0x01;
constexpr uint8_t kDvClkNetBit = 0x02;
}  // namespace

bool OpenStaIncBackend::isClockNetEffective(NetId nid) const {
  if (nid == kInvalidId || !design_.isNetAlive(nid)) return false;
  if (design_.isClockNet(nid)) return true;
  if (nid < cached_is_clk_net_.size() && (cached_is_clk_net_[nid] & kStaClkNetBit) != 0) {
    return true;
  }
  return false;
}

void OpenStaIncBackend::refreshClockNetCache() {
  ensureSlotCapacities();
  const std::vector<uint8_t> prev_clk_bits = cached_is_clk_net_;
  std::fill(cached_is_clk_net_.begin(), cached_is_clk_net_.end(), 0);
  for (NetId nid = 0; nid < cached_is_clk_net_.size(); ++nid) {
    if (design_.isNetAlive(nid) && design_.isClockNet(nid)) {
      cached_is_clk_net_[nid] |= kDvClkNetBit;
    }
  }
  if (!sta_ || !late_scene_) return;
  uint64_t ver_hash = 0;
  for (sta::Scene* scene : all_scene_seq_) {
    if (scene != late_scene_ && scene->mode() == late_scene_->mode()) continue;
    sta::Mode* mode = scene->mode();
    sta_->ensureClkNetwork(mode);
    ver_hash = (ver_hash * 1315423911ULL) ^ (mode->clkNetwork()->version() + 0x9e3779b97f4a7c15ULL);
    for (NetId nid = 0; nid < net_to_sta_.size(); ++nid) {
      if (!design_.isNetAlive(nid)) continue;
      if (net_to_sta_[nid] && sta_->isClock(net_to_sta_[nid], mode)) {
        cached_is_clk_net_[nid] |= kStaClkNetBit;
      }
    }
  }
  synced_clk_net_version_ = ver_hash;
  // Purge DRV violations from any net that transitioned into a clock net.
  for (NetId nid = 0; nid < cached_is_clk_net_.size(); ++nid) {
    const bool was_clk = (nid < prev_clk_bits.size()) && (prev_clk_bits[nid] != 0);
    const bool now_clk = (cached_is_clk_net_[nid] != 0);
    if (now_clk && !was_clk) {
      cap_viol_nets_.erase(nid);
      fo_viol_nets_.erase(nid);
      if (design_.isNetAlive(nid)) {
        for (PinId pid : design_.netPins(nid)) {
          slew_viol_pins_.erase(pid);
        }
      }
    }
  }
}

void OpenStaIncBackend::syncClockNetCacheIfNeeded() {
  if (!sta_ || !late_scene_) return;
  uint64_t ver_hash = 0;
  for (sta::Scene* scene : all_scene_seq_) {
    if (scene != late_scene_ && scene->mode() == late_scene_->mode()) continue;
    sta::Mode* mode = scene->mode();
    ver_hash = (ver_hash * 1315423911ULL) ^ (mode->clkNetwork()->version() + 0x9e3779b97f4a7c15ULL);
  }
  if (ver_hash != synced_clk_net_version_) {
    refreshClockNetCache();
  }
}

// ============================================================================
// Lifecycle: attachFromOpenSta / loadMinCornerLiberty / readSpef / detach
// ============================================================================

bool OpenStaIncBackend::attachFromOpenSta(const OpenStaAttachConfig& config) try {
  // Reattachment retains the previous owner slot until the new session commits.
  struct AttachFailureGuard {
    OpenStaIncBackend* self;
    bool committed = false;
    ~AttachFailureGuard() {
      if (!committed) self->detach();
    }
  } failure_guard{this};

  const bool was_attached = attached_;
  if (!design_.isAttached()) {
    return false;
  }
  if (config.max_lib_paths.empty()) {
    std::cerr << "[iECO-OpenSTA] attachFromOpenSta failed: max_lib_paths is empty\n";
    return false;
  }

  if (!config.min_sdc_path.empty() && config.min_lib_paths.empty()) {
    std::cerr << "[iECO-OpenSTA] min_sdc_path requires a min Liberty corner\n";
    return false;
  }
  // Rebuilding the STA session must preserve this view's priority over later views.
  detachInternal(/*preserve_owner_slot=*/was_attached);
  config_ = config;
  ensureOpenStaProcessInit();

  // 1. Initialize per-session Tcl interpreter and OpenSTA instance
  interp_ = Tcl_CreateInterp();
  if (!interp_) {
    return false;
  }
  if (Tcl_Init(interp_) == TCL_ERROR) {
    // Non-fatal in minimal environments without init.tcl; proceed with core commands.
    Tcl_ResetResult(interp_);
  }

  sta_ = std::make_unique<IecoSta>();
  ScopedStaTcl attach_guard(sta_.get());
  sta_->makeComponents();
  sta_->setTclInterp(interp_);
  Sta_Init(interp_);
  sta::evalTclInit(interp_, sta::tcl_inits);
  Tcl_Eval(interp_, "init_sta_cmds");

  const int n_threads =
      (config.thread_count > 0)
          ? config.thread_count
          : static_cast<int>(std::min<unsigned>(8u, std::max<unsigned>(1u, std::thread::hardware_concurrency())));
  sta_->setThreadCount(n_threads);
  if (!config.delay_calc.empty()) {
    sta_->setArcDelayCalc(config.delay_calc);
  }
  sta_->setCrprEnabled(config.crpr_enabled);
  // Do not let create_clock mark virtual I/O clocks propagated. Apply
  // propagation explicitly to physical clocks after all SDCs are loaded.
  sta_->setPropagateAllClocks(false);

  concrete_net_ = dynamic_cast<sta::ConcreteNetwork*>(sta_->network());
  if (!concrete_net_) {
    std::cerr << "[iECO-OpenSTA] unexpected non-ConcreteNetwork inside Sta\n";
    return false;
  }

  // A reference netlist may be linked against a typical library while
  // timing uses SS/FF. Load the link cells first, then replace the default
  // scene. The reference is not an extra timing scene or an RC corner.
  const bool has_explicit_link = !config.link_lib_paths.empty();
  const bool link_first = has_explicit_link && config.link_lib_paths != config.max_lib_paths;
  if (link_first) {
    for (const auto& path : config.link_lib_paths) {
      if (!sta_->readLiberty(path, sta_->cmdScene(), sta::MinMaxAll::all(), true)) {
        std::cerr << "[iECO-OpenSTA] failed to read link Liberty: " << path << "\n";
        return false;
      }
    }
  }
  auto load_liberty = [&](const std::string& path, sta::Scene* scene) {
    if (link_first) {
      if (auto* lib = concrete_net_->findLibertyFilename(path)) {
        sta_->readLibertyAfter(lib, scene, sta::MinMaxAll::all());
        return true;
      }
    }
    return sta_->readLiberty(path, scene, sta::MinMaxAll::all(), true) != nullptr;
  };

  // 2. Configure single-corner or dual-corner Scenes and load Liberty files
  dual_corner_ = !config.min_lib_paths.empty();
  if (dual_corner_) {
    if (config.min_sdc_path.empty()) {
      sta_->makeScenes({"typ", "min"});
    } else {
      // A separate Mode owns each SDC. Loading both into the default Mode
      // would replace e.g. the setup clock period with the hold period.
      sta_->setCmdMode("ieco_setup");
      sta_->makeScene("typ", "ieco_setup", {}, {}, "", "");
      sta_->setCmdMode("ieco_hold");
      sta_->makeScene("min", "ieco_hold", {}, {}, "", "");
    }
    late_scene_ = sta_->findScene("typ");
    early_scene_ = sta_->findScene("min");
    if (!late_scene_ || !early_scene_) {
      return false;
    }
    sta_->setCmdScene(late_scene_);
    for (const auto& path : config.max_lib_paths) {
      if (!load_liberty(path, late_scene_)) {
        std::cerr << "[iECO-OpenSTA] failed to read max Liberty: " << path << "\n";
        return false;
      }
    }
    for (const auto& path : config.min_lib_paths) {
      if (!load_liberty(path, early_scene_)) {
        std::cerr << "[iECO-OpenSTA] failed to read min Liberty: " << path << "\n";
        return false;
      }
    }
    late_scene_seq_ = {late_scene_};
    early_scene_seq_ = {early_scene_};
    all_scene_seq_ = {late_scene_, early_scene_};
  } else {
    if (link_first) sta_->makeScenes({"typ"});
    late_scene_ = sta_->cmdScene();
    early_scene_ = late_scene_;
    if (!late_scene_) {
      return false;
    }
    for (const auto& path : config.max_lib_paths) {
      if (!load_liberty(path, late_scene_)) {
        std::cerr << "[iECO-OpenSTA] failed to read Liberty: " << path << "\n";
        return false;
      }
    }
    late_scene_seq_ = {late_scene_};
    early_scene_seq_ = {late_scene_};
    all_scene_seq_ = {late_scene_};
  }

  // 3. Build Master caches BEFORE ConcreteNetwork link so resolveMasterLibertyCell works O(1)
  buildMasterCaches();
  if (has_explicit_link) {
    std::vector<bool> has_live_inst(master_caches_.size());
    std::vector<bool> has_live_signal_master(master_caches_.size());
    for (InstId iid = 0; iid < design_.numInstSlots(); ++iid) {
      if (!design_.isInstAlive(iid)) continue;
      const auto mid = design_.instMaster(iid);
      if (mid >= has_live_inst.size() || has_live_signal_master[mid]) continue;
      has_live_inst[mid] = true;
      // Physical-only fillers and taps have no signal pins in DesignView.
      has_live_signal_master[mid] = std::ranges::any_of(design_.instPins(iid), [&](PinId pin) {
        return design_.isPinAlive(pin);
      });
    }
    for (MasterId mid = 0; mid < master_caches_.size(); ++mid) {
      const auto& mc = master_caches_[mid];
      if (has_live_signal_master[mid] && !mc.link_cell && !mc.lib_cell[0] && !mc.lib_cell[1]) {
        std::cerr << "[iECO-OpenSTA] live signal master unmodeled in explicit link/corner Liberty: "
                  << design_.masterName(mid) << "\n";
        return false;
      }
      if (has_live_inst[mid] && ((mc.link_cell && !mc.lib_cell[0]) ||
                                 (!mc.link_cell && (mc.lib_cell[0] || mc.lib_cell[1])))) {
        std::cerr << "[iECO-OpenSTA] live master missing from " << (mc.link_cell ? "setup" : "link")
                  << " Liberty: " << design_.masterName(mid) << "\n";
        return false;
      }
      if (mc.link_cell && mc.lib_cell[0] && mc.link_cell != mc.lib_cell[0] &&
          !isLinkCellCompatible(mc.link_cell, mc.lib_cell[0])) {
        std::cerr << "[iECO-OpenSTA] incompatible link and setup cells: "
                  << mc.link_cell->name() << "\n";
        return false;
      }
      if (dual_corner_ && mc.link_cell && mc.lib_cell[1] && mc.link_cell != mc.lib_cell[1] &&
          !isLinkCellCompatible(mc.link_cell, mc.lib_cell[1])) {
        std::cerr << "[iECO-OpenSTA] incompatible link and hold cells: "
                  << mc.link_cell->name() << "\n";
        return false;
      }
    }
  }

  // 4. Build ConcreteNetwork directly from DesignView and link inside OpenSTA
  std::string top_name = config.top_module_name;
  if (top_name.empty()) {
    top_name = std::string(design_.designName());
  }
  if (top_name.empty()) top_name = "top";

  concrete_net_->setLinkFunc(
      [this](std::string_view name, bool /*make_black_boxes*/) -> sta::Instance* {
        return buildConcreteNetworkFromDesign(name);
      });

  if (!sta_->linkDesign(top_name.c_str(), /*make_black_boxes=*/false) || !top_inst_) {
    std::cerr << "[iECO-OpenSTA] linkDesign failed for top=" << top_name << "\n";
    return false;
  }

  // linkDesign clears all non-default parasitics. Bind the stores only
  // after linking. Even identical wire trees need independent reduction
  // caches, since the two libraries can give a load pin different caps.
  late_parasitics_ = late_scene_->parasitics(sta::MinMax::max());
  early_parasitics_ = early_scene_->parasitics(sta::MinMax::min());
  if (!late_parasitics_) {
    late_parasitics_ = sta_->makeConcreteParasitics("ieco_default", "");
    late_scene_->setParasitics(late_parasitics_, sta::MinMaxAll::all());
    if (early_scene_ && early_scene_ != late_scene_) {
      early_scene_->setParasitics(late_parasitics_, sta::MinMaxAll::all());
    }
    early_parasitics_ = late_parasitics_;
  }
  split_corner_parasitics_ = (late_parasitics_ != early_parasitics_);
  if (dual_corner_) ensureSeparateEarlyParasitics();

  // Build timing graph before SDC/SPEF
  sta_->ensureGraph();

  // 5. Read the setup SDC and optionally a separate hold SDC.
  auto read_constraints = [&](sta::Scene* scene, const std::string& path) {
    if (path.empty()) return true;
    sta_->setCmdScene(scene);
    std::string error;
    if (evalTclCommand("read_sdc " + quoteTclWord(path), &error)) return true;
    std::cerr << "[iECO-OpenSTA] read_sdc failed for " << path << ": " << error << "\n";
    return false;
  };
  if (!read_constraints(late_scene_, config.sdc_path) ||
      !read_constraints(early_scene_, config.min_sdc_path)) {
    return false;
  }
  sta_->setCmdScene(late_scene_);
  propagated_clock_ = config.propagate_all_clocks;
  if (propagated_clock_) propagatePhysicalClocks(true);

  // 6. The initial SPEF is shared by default, but a dual-corner run
  // must import it into each independent parasitic store.
  attached_ = true;
  const auto& early_spef = config.min_spef_path.empty() && dual_corner_
                               ? config.spef_path : config.min_spef_path;
  if ((!config.spef_path.empty() && !readSpef(config.spef_path, CornerMode::kLate)) ||
      (!early_spef.empty() && !readSpef(early_spef, CornerMode::kEarly))) {
    std::cerr << "[iECO-OpenSTA] failed to read initial SPEF\n";
    return false;
  }

  // 7. Initial timing propagation, clock/constraint extraction, and EventBus subscription
  syncMasterMetadataToDesign();
  if (sta_->search()) {
    sta_->search()->setTrackDirtyEndpoints(true);
  }
  invalidateEndpointCache();
  pullDesignLimitsAndClocks();
  sta_->updateTiming(/*full=*/true);
  rebuildGenclkProtectionCache();
  sta_->findRequireds();
  requireds_dirty_ = false;
  metrics_dirty_ = false;
  drv_sets_dirty_ = true;
  rollback_baseline_valid_ = false;
  reconciled_topo_seq_ = design_.topologyMutationSeq();
  recomputeGlobalMetrics();

  if (!subscribed_bus_) {
    bus_.subscribe(this);
    subscribed_bus_ = true;
  }
  failure_guard.committed = true;
  return true;
} catch (const sta::Exception& error) {
  std::cerr << "[iECO-OpenSTA] attachFromOpenSta failed: " << error.what() << "\n";
  return false;
}

bool OpenStaIncBackend::loadMinCornerLiberty(const std::vector<std::string>& min_lib_paths) {
  if (!attached_ || min_lib_paths.empty()) return false;
  if (dual_corner_ && config_.min_lib_paths == min_lib_paths) {
    return true;
  }

  // Preserve runtime state across dual-corner scene re-initialization
  OpenStaAttachConfig new_cfg = config_;
  new_cfg.min_lib_paths = min_lib_paths;
  new_cfg.propagate_all_clocks = propagated_clock_;

  const auto saved_rc0 = rc_trees_[0];
  const auto saved_has0 = has_rc_tree_[0];
  const auto saved_rc1 = rc_trees_[1];
  const auto saved_has1 = has_rc_tree_[1];
  const auto saved_split = split_corner_parasitics_;
  std::vector<std::pair<PinId, float>> saved_latencies;
  for (const auto& [pin, offset] : clk_latency_offsets_) {
    saved_latencies.emplace_back(pin, offset.delta_s);
  }
  const float saved_override_fo = override_max_fanout_;

  if (!attachFromOpenSta(new_cfg)) return false;

  override_max_fanout_ = saved_override_fo;
  if (std::isfinite(override_max_fanout_) && override_max_fanout_ > 0.0f) {
    setDesignMaxFanout(override_max_fanout_);
  }
  for (NetId nid = 0; nid < saved_rc0.size(); ++nid) {
    if (saved_has0[nid] && saved_rc0[nid]) {
      if (saved_split && nid < saved_rc1.size() && saved_has1[nid] && saved_rc1[nid]) {
        setNetRcTreeForCorner(CornerMode::kLate, *saved_rc0[nid]);
        setNetRcTreeForCorner(CornerMode::kEarly, *saved_rc1[nid]);
      } else {
        setNetRcTree(*saved_rc0[nid]);
      }
    }
  }
  for (const auto& [pin, delta] : saved_latencies) {
    setClockLatencyOffset(pin, delta);
  }
  updateIncremental();
  return true;
}

namespace {

// SpefReader imports standalone R_NET models only at rise/max. Fill missing
// slots in this store, leaving detailed networks and their reductions alone.
void populateStandalonePiElmores(sta::Parasitics* store, sta::ConcreteNetwork* network,
                                 std::span<sta::Net* const> nets) {
  if (!network) return;
  for (sta::Net* snet : nets) {
    if (!snet || store->findParasiticNetwork(snet)) continue;
    const auto* drivers = network->drivers(snet);
    if (!drivers || drivers->empty()) continue;
    std::vector<const sta::Pin*> loads;
    bool loads_collected = false;
    for (const sta::Pin* dpin : *drivers) {
      if (!dpin) continue;
      const auto* src_pi = store->findPiElmore(dpin, sta::RiseFall::rise(), sta::MinMax::max());
      if (!src_pi || store->isReducedParasiticNetwork(src_pi)) continue;

      bool any_missing = false;
      for (const auto* rf : sta::RiseFall::range()) {
        for (const auto* mm : sta::MinMax::range()) {
          if (!store->findPiElmore(dpin, rf, mm)) {
            any_missing = true;
            break;
          }
        }
        if (any_missing) break;
      }
      if (!any_missing) continue;
      if (!loads_collected) {
        std::unique_ptr<sta::NetConnectedPinIterator> pit(network->connectedPinIterator(snet));
        while (pit->hasNext()) {
          const auto* pin = pit->next();
          if (pin && network->isLoad(pin)) loads.push_back(pin);
        }
        loads_collected = true;
      }

      float c2 = 0.0f, rpi = 0.0f, c1 = 0.0f;
      store->piModel(src_pi, c2, rpi, c1);
      std::vector<std::pair<const sta::Pin*, float>> elmores;
      elmores.reserve(loads.size());
      for (const sta::Pin* load : loads) {
        float delay = 0.0f;
        bool exists = false;
        store->findElmore(src_pi, load, delay, exists);
        if (exists) elmores.emplace_back(load, delay);
      }
      for (const auto* rf : sta::RiseFall::range()) {
        for (const auto* mm : sta::MinMax::range()) {
          if (store->findPiElmore(dpin, rf, mm)) continue;
          auto* copy = store->makePiElmore(dpin, rf, mm, c2, rpi, c1);
          if (!copy) continue;
          store->setIsReducedParasiticNetwork(copy, false);
          for (const auto& [load, delay] : elmores) store->setElmore(copy, load, delay);
        }
      }
    }
  }
}

}  // namespace

bool OpenStaIncBackend::readSpef(std::string_view spef_path, CornerMode mode) {
  if (!attached_ || !sta_ || !top_inst_ || spef_path.empty()) return false;
  if (!std::filesystem::exists(std::string(spef_path))) return false;

  sta::Scene* target_scene = sceneFor(mode);
  const sta::MinMaxAll* mm =
      (mode == CornerMode::kEarly && !dual_corner_) ? sta::MinMaxAll::min() : sta::MinMaxAll::all();

  // OpenSTA can finish several nets before reporting a syntax error. Keep
  // the named store unbound so neither live corner sees a partial read.
  constexpr const char* kStagingName = "ieco_spef_staging";
  sta::Parasitics* staging = sta_->makeConcreteParasitics(kStagingName, "");
  if (!staging) return false;
  struct StagingClearGuard {
    sta::Parasitics* store;
    ~StagingClearGuard() {
      if (store) store->clear();
    }
  } clear_staging{staging};

  // Reducing at read time discards the network and folds the original pin
  // caps into the Pi model. Keep the wire data across ECO load changes.
  bool ok = false;
  bool threw = false;
  try {
    ok = sta_->readSpef(kStagingName, spef_path, top_inst_, target_scene, mm,
                        /*pin_cap_included=*/false,
                        /*keep_coupling_caps=*/false,
                        /*coupling_cap_factor=*/1.0f,
                        /*reduce=*/false);
  } catch (const sta::Exception& error) {
    std::cerr << "[iECO-OpenSTA] readSpef failed: " << error.what() << "\n";
    ok = false;
    threw = true;
  }
  if (!ok) {
    if (!threw) {
      // Sta::readSpef calls delaysInvalid() on a normal false return.
      metrics_dirty_ = true;
      requireds_dirty_ = true;
      rollback_baseline_valid_ = false;
    }
    return false;
  }

  if (mode == CornerMode::kEarly) ensureSeparateEarlyParasitics();
  sta::Parasitics* target_store = target_scene->parasitics(toStaMinMax(mode));
  if (!target_store) return false;
  const int target_c = (mode == CornerMode::kEarly && split_corner_parasitics_) ? 1 : 0;
  const bool shared_store = !split_corner_parasitics_;

  populateStandalonePiElmores(staging, concrete_net_, net_to_sta_);
  auto hasAnyParasitic = [&](sta::Parasitics* par, sta::Net* snet) {
    if (par->findParasiticNetwork(snet)) return true;
    const auto* drivers = concrete_net_ ? concrete_net_->drivers(snet) : nullptr;
    if (!drivers) return false;
    for (const sta::Pin* dpin : *drivers) {
      if (!dpin) continue;
      for (const auto* rf : sta::RiseFall::range()) {
        for (const auto* m : sta::MinMax::range()) {
          if (par->findPiElmore(dpin, rf, m)) return true;
        }
      }
    }
    return false;
  };
  for (NetId nid = 0; nid < net_to_sta_.size(); ++nid) {
    sta::Net* snet = net_to_sta_[nid];
    if (!snet || !hasAnyParasitic(staging, snet)) continue;
    SavedRcSnapshot snap;
    captureCornerSpef(nid, target_c, staging, snap);
    restoreSpefSnapshotToParasitics(nid, target_c, snap, target_store);

    // Supersede both committed trees and pending edits on replaced nets only.
    auto clearTree = [&](int c) {
      has_rc_tree_[c][nid] = 0;
      rc_trees_[c][nid].reset();
      pi_elmore_backups_[c][nid].reset();
      rc_dirty_[c][nid] = 0;
    };
    clearTree(target_c);
    if (shared_store) clearTree(1);
  }

  had_spef_loaded_ = true;
  late_parasitics_ = late_scene_->parasitics(sta::MinMax::max());
  early_parasitics_ = early_scene_->parasitics(sta::MinMax::min());
  sta_->delaysInvalid();
  if (has_generated_clocks_) {
    invalidateGenclksAndArrivals();
  } else {
    genclk_cache_.clear();
  }
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  drv_sets_dirty_ = true;
  rollback_baseline_valid_ = false;
  invalidateEndpointCache();
  return true;
}

void OpenStaIncBackend::setThreadCount(int thread_count) {
  if (sta_ && thread_count > 0) {
    sta_->setThreadCount(thread_count);
  }
  config_.thread_count = thread_count;
}

void OpenStaIncBackend::detachInternal(bool preserve_owner_slot) {
  if (!preserve_owner_slot) {
    if (published_seq_overrides_) {
      design_.clearMasterSequentialOverrides(this);
      published_seq_overrides_ = false;
    }
    if (subscribed_bus_) {
      bus_.unsubscribe(this);
      subscribed_bus_ = false;
    }
  }
  attached_ = false;
  clearInternalState();
  {
    std::lock_guard<std::recursive_mutex> lk(staGlobalMutex());
    if (sta_ && sta::Sta::sta() == sta_.get()) {
      sta::Sta::setSta(nullptr);
    }
    sta_.reset();
    if (interp_) {
      Tcl_DeleteInterp(interp_);
      interp_ = nullptr;
    }
  }
}

void OpenStaIncBackend::syncFromAuthoritativeSta() {
  if (!attached_ || !sta_) return;
  // Consume logged topology mutations and reconcile any paused-callback edits or reclaimed slots
  // before refreshing authoritative timing so reconciled_topo_seq_ never skips unapplied edits.
  reconcileReclaimedSlots();
  if (!attached_ || !sta_) return;
  if (!config_.link_lib_paths.empty()) {
    for (InstId iid = 0; iid < design_.numInstSlots(); ++iid)
      if (!validateLiveInstOrDetach(iid)) return;
  }
  pullDesignLimitsAndClocks();
  refreshGeneratedClockMastersAndWaveforms();
  sta_->updateTiming(/*full=*/true);
  rebuildGenclkProtectionCache();
  sta_->findRequireds();
  requireds_dirty_ = false;
  metrics_dirty_ = false;
  drv_sets_dirty_ = true;
  rollback_baseline_valid_ = false;
  invalidateEndpointCache();
  recomputeGlobalMetrics();
}

// ============================================================================
// Design Limits & Clock Metadata Extraction
// ============================================================================

void OpenStaIncBackend::pullDesignLimitsAndClocks() {
  if (!sta_ || !top_inst_) return;
  sta::Mode* mode = sta_->cmdMode();
  sta::Sdc* sdc = sta_->cmdSdc();

  primary_clk_period_s_ = 0.0f;
  design_max_slew_s_ = kPosInf;
  design_max_cap_f_ = kPosInf;
  design_max_fanout_ = kPosInf;

  if (mode) {
    sta_->ensureClkNetwork(mode);
  }
  refreshClockNetCache();

  if (sdc) {
    for (const sta::Clock* clk : sdc->clocks()) {
      if (!clk) continue;
      const float period = clk->period();
      if (isStaFinite(period) && period > 0.0f) {
        if (primary_clk_period_s_ <= 0.0f || period < primary_clk_period_s_) {
          primary_clk_period_s_ = period;
        }
      }
      // Check clock-level data max slew limit
      float clk_slew = 0.0f;
      bool exists = false;
      sdc->slewLimit(clk, sta::RiseFall::rise(), sta::PathClkOrData::data, sta::MinMax::max(),
                     clk_slew, exists);
      if (exists && isStaFinite(clk_slew) && clk_slew > 0.0f) {
        design_max_slew_s_ = std::min(design_max_slew_s_, clk_slew);
      }
      sdc->slewLimit(clk, sta::RiseFall::fall(), sta::PathClkOrData::data, sta::MinMax::max(),
                     clk_slew, exists);
      if (exists && isStaFinite(clk_slew) && clk_slew > 0.0f) {
        design_max_slew_s_ = std::min(design_max_slew_s_, clk_slew);
      }
    }

    sta::Cell* top_cell = concrete_net_->cell(top_inst_);
    if (top_cell) {
      float lim = 0.0f;
      bool exists = false;
      sdc->slewLimit(top_cell, sta::MinMax::max(), lim, exists);
      if (exists && isStaFinite(lim) && lim > 0.0f) {
        design_max_slew_s_ = std::min(design_max_slew_s_, lim);
      }
      sdc->capacitanceLimit(top_cell, sta::MinMax::max(), lim, exists);
      if (exists && isStaFinite(lim) && lim > 0.0f) {
        design_max_cap_f_ = std::min(design_max_cap_f_, lim);
      }
      sdc->fanoutLimit(top_cell, sta::MinMax::max(), lim, exists);
      if (exists && isStaFinite(lim) && lim > 0.0f) {
        design_max_fanout_ = std::min(design_max_fanout_, lim);
      }
    }
  }

  // Liberty defaults are per-library output fallbacks. Applying the
  // tightest default globally would also clamp explicitly rated pins,
  // other libraries and even input pins without a transition limit.
  if (std::isfinite(override_max_fanout_) && override_max_fanout_ > 0.0f) {
    design_max_fanout_ = std::min(design_max_fanout_, override_max_fanout_);
    if (sdc && top_inst_) {
      if (sta::Cell* top_cell = concrete_net_->cell(top_inst_)) {
        sta_->setFanoutLimit(top_cell, sta::MinMax::max(), design_max_fanout_, sdc);
      }
    }
  }

  // Sync any Liberty/SDC set_dont_use marks into DesignView
  for (MasterId mid = 0; mid < master_caches_.size(); ++mid) {
    const auto* lc = master_caches_[mid].lib_cell[0];
    if (lc && lc->dontUse() && design_.masterName(mid) == lc->name()) {
      design_.setDontUseMaster(mid, true);
    }
  }

  has_generated_clocks_ = detectGeneratedClocks();
  genclk_cache_.clear();
  genclk_masters_dirty_ = has_generated_clocks_;

  // Build O(1) index of sta::Instance*s owning any SDC clock definition pin or pin-level
  // clock annotation (propagated pin / pin latency) so ordinary instance retirement and
  // TrialScope paths take a single branch when empty (true zero overhead on port-clock designs).
  sdc_clock_or_annot_insts_.clear();
  if (sta_ && concrete_net_) {
    auto markPinInst = [&](const sta::Pin* p) {
      if (!p) return;
      if (const sta::Instance* ci = concrete_net_->instance(p)) {
        sdc_clock_or_annot_insts_.insert(ci);
      }
    };
    for (const sta::Mode* mode : sta_->modes()) {
      if (!mode || !mode->sdc()) continue;
      const sta::Sdc* msdc = mode->sdc();
      for (const sta::Clock* clk : msdc->clocks()) {
        if (!clk) continue;
        for (const sta::Pin* p : clk->pins()) markPinInst(p);
        for (const sta::Pin* p : clk->leafPins()) markPinInst(p);
        if (clk->isGenerated()) markPinInst(clk->srcPin());
      }
      for (const sta::Pin* p : pin_to_sta_) {
        if (p && (msdc->isPropagatedClock(p) || msdc->hasClockLatency(p))) {
          markPinInst(p);
        }
      }
    }
  }
}

bool OpenStaIncBackend::detectGeneratedClocks() const {
  if (!sta_) return false;
  for (const sta::Mode* mode : sta_->modes()) {
    if (!mode || !mode->sdc()) continue;
    for (const sta::Clock* clk : mode->sdc()->clocks()) {
      if (clk && clk->isGenerated()) return true;
    }
  }
  return false;
}

bool OpenStaIncBackend::isClockDefinitionPin(const sta::Pin* pin) const {
  if (!sta_ || !pin) return false;
  sta::Pin* mpin = const_cast<sta::Pin*>(pin);
  for (const sta::Mode* mode : sta_->modes()) {
    if (!mode || !mode->sdc()) continue;
    for (const sta::Clock* clk : mode->sdc()->clocks()) {
      if (!clk) continue;
      if (clk->pins().contains(mpin) || clk->leafPins().contains(mpin)) {
        return true;
      }
      if (clk->isGenerated() && clk->srcPin() == pin) {
        return true;
      }
    }
  }
  return false;
}

bool OpenStaIncBackend::instOwnsClockDefinitionPin(const sta::Instance* inst) const {
  if (!sta_ || !concrete_net_ || !inst || sdc_clock_or_annot_insts_.empty() ||
      sdc_clock_or_annot_insts_.count(inst) == 0) {
    return false;
  }
  std::unique_ptr<sta::InstancePinIterator> pins(concrete_net_->pinIterator(inst));
  while (pins->hasNext()) {
    if (isClockDefinitionPin(pins->next())) return true;
  }
  return false;
}

bool OpenStaIncBackend::instHasPinClockAnnotation(const sta::Instance* inst) const {
  if (!sta_ || !concrete_net_ || !inst || sdc_clock_or_annot_insts_.empty() ||
      sdc_clock_or_annot_insts_.count(inst) == 0) {
    return false;
  }
  std::unique_ptr<sta::InstancePinIterator> pins(concrete_net_->pinIterator(inst));
  while (pins->hasNext()) {
    const sta::Pin* p = pins->next();
    if (!p) continue;
    for (const sta::Mode* mode : sta_->modes()) {
      if (!mode || !mode->sdc()) continue;
      const sta::Sdc* sdc = mode->sdc();
      if (sdc->isPropagatedClock(p) || sdc->hasClockLatency(p)) return true;
    }
  }
  return false;
}

bool OpenStaIncBackend::instHasPinnedSdcLatency(const sta::Instance* inst) const {
  if (!sta_ || !concrete_net_ || !inst || sdc_clock_or_annot_insts_.empty() ||
      sdc_clock_or_annot_insts_.count(inst) == 0) {
    return false;
  }
  std::unique_ptr<sta::InstancePinIterator> pins(concrete_net_->pinIterator(inst));
  while (pins->hasNext()) {
    const sta::Pin* p = pins->next();
    if (!p) continue;
    for (const sta::Mode* mode : sta_->modes()) {
      if (!mode || !mode->sdc()) continue;
      if (mode->sdc()->hasClockLatency(p)) return true;
    }
  }
  return false;
}

void OpenStaIncBackend::retireStaInstance(sta::Instance* inst) noexcept {
  if (!sta_ || !inst) return;
  invalidateGenclksIfInstOrPropCapTouched(inst);
  if (!sdc_clock_or_annot_insts_.empty() && sdc_clock_or_annot_insts_.count(inst) > 0) {
    removeClocksReferencingInst(inst);
    // OpenSTA's Sdc::clk_latency_pins_ (a PinSet ordered by network_->id(pin)) never erases
    // pins once a pin-level clock latency has been applied. Keep any such disconnected instance
    // alive as a zero-connectivity tombstone until detach() rather than freeing its ConcretePin*s.
    if (instHasPinnedSdcLatency(inst)) {
      tombstoned_sta_insts_.insert(inst);
      return;
    }
    sdc_clock_or_annot_insts_.erase(inst);
  }
  tombstoned_sta_insts_.erase(inst);
  sta_->deleteInstance(inst);
}

std::string OpenStaIncBackend::makeUniqueStaChildName(const std::string& base) {
  if (!concrete_net_ || !top_inst_) return base;
  if (!concrete_net_->findChild(top_inst_, base)) return base;
  for (;;) {
    std::string cand = base + "__ieco_sta_" + std::to_string(unique_sta_child_seq_++);
    if (!concrete_net_->findChild(top_inst_, cand)) return cand;
  }
}

OpenStaIncBackend::SavedRcSnapshot OpenStaIncBackend::captureTrialRcSnapshot(NetId nid) const {
  SavedRcSnapshot snap;
  if (nid >= rc_trees_[0].size()) return snap;
  for (int c = 0; c < 2; ++c) {
    snap.rc[c] = rc_trees_[c][nid];
    snap.pi_elmore[c] = pi_elmore_backups_[c][nid];
    snap.has_rc[c] = (has_rc_tree_[c][nid] != 0);
    snap.was_dirty[c] = (rc_dirty_[c][nid] != 0);
  }
  if (!had_spef_loaded_ || !concrete_net_ || nid >= net_to_sta_.size() || !net_to_sta_[nid]) {
    return snap;
  }
  captureCornerSpef(nid, 0, late_parasitics_, snap);
  if (split_corner_parasitics_ && early_parasitics_ != late_parasitics_) {
    captureCornerSpef(nid, 1, early_parasitics_, snap);
  }
  return snap;
}

void OpenStaIncBackend::captureCornerSpef(NetId nid, int c, sta::Parasitics* parasitics,
                                          SavedRcSnapshot& snap) const {
  if (!parasitics || snap.has_rc[c] || snap.was_dirty[c]) return;
  sta::Net* snet = net_to_sta_[nid];
  if (const auto* pnet = parasitics->findParasiticNetwork(snet)) {
    auto network = std::make_shared<SavedSpefNetwork>();
    network->includes_pin_caps = parasitics->includesPinCaps(pnet);
    std::unordered_map<const sta::ParasiticNode*, uint32_t> node_idx;
    const auto nodes = parasitics->nodes(pnet);
    network->nodes.reserve(nodes.size());
    node_idx.reserve(nodes.size());
    for (const auto* node : nodes) {
      const auto idx = static_cast<uint32_t>(network->nodes.size());
      node_idx.emplace(node, idx);
      const auto* pin = parasitics->pin(node);
      network->nodes.push_back({lookupPinId(pin), parasitics->netId(node), parasitics->nodeGndCap(node)});
      if (!pin && parasitics->isExternal(node)) {
        const auto* other = parasitics->net(node, concrete_net_);
        network->external_nets.emplace(idx, concrete_net_->name(other));
      }
    }
    auto saveDevices = [&](const auto& devices, auto& saved) {
      saved.reserve(devices.size());
      for (const auto* device : devices) {
        saved.push_back({parasitics->id(device), node_idx.at(parasitics->node1(device)),
                         node_idx.at(parasitics->node2(device)), parasitics->value(device)});
      }
    };
    saveDevices(parasitics->resistors(pnet), network->resistors);
    saveDevices(parasitics->capacitors(pnet), network->capacitors);
    snap.spef_net_rc[c] = std::move(network);
    return;  // Regenerate cached reductions from the detailed network on demand.
  }
  // R_NET has no detailed network. Preserve every driver model and its load delays.
  if (sta::PinSet* drvrs = concrete_net_->drivers(snet)) {
    std::vector<std::pair<PinId, const sta::Pin*>> load_pins;
    for (const sta::Pin* dpin : *drvrs) {
      if (!dpin) continue;
      const PinId dpid = lookupPinId(dpin);
      if (dpid == kInvalidId) continue;
      for (const sta::RiseFall* rf : sta::RiseFall::range()) {
        for (const sta::MinMax* mm : sta::MinMax::range()) {
          sta::Parasitic* pi = parasitics->findPiElmore(dpin, rf, mm);
          if (!pi) continue;
          if (snap.spef_pi_elmore[c].empty()) {
            std::unique_ptr<sta::NetConnectedPinIterator> pit(concrete_net_->connectedPinIterator(snet));
            while (pit->hasNext()) {
              const sta::Pin* p = pit->next();
              if (p && concrete_net_->isLoad(p)) {
                const PinId lpid = lookupPinId(p);
                if (lpid != kInvalidId) load_pins.emplace_back(lpid, p);
              }
            }
          }
          SavedPiElmoreEntry ent;
          ent.drvr_pin = dpid;
          ent.rf_idx = rf->index();
          ent.mm_idx = mm->index();
          ent.is_reduced = parasitics->isReducedParasiticNetwork(pi);
          parasitics->piModel(pi, ent.c2, ent.rpi, ent.c1);
          for (const auto& [lpid, lspin] : load_pins) {
            float elmore = 0.0f;
            bool exists = false;
            parasitics->findElmore(pi, lspin, elmore, exists);
            if (exists) ent.load_elmores.emplace_back(lpid, elmore);
          }
          snap.spef_pi_elmore[c].push_back(std::move(ent));
        }
      }
    }
  }
}

void OpenStaIncBackend::restoreSpefSnapshotToParasitics(NetId nid, int corner_idx,
                                                        const SavedRcSnapshot& snap,
                                                        sta::Parasitics* parasitics) {
  if (!parasitics || !concrete_net_ || nid >= net_to_sta_.size() || !net_to_sta_[nid]) return;
  if (snap.has_rc[corner_idx]) return;
  if (const auto& network = snap.spef_net_rc[corner_idx]) {
    auto* net = net_to_sta_[nid];
    parasitics->deleteParasitics(net);
    auto* pnet = parasitics->makeParasiticNetwork(net, network->includes_pin_caps);
    std::vector<sta::ParasiticNode*> nodes(network->nodes.size());
    for (uint32_t i = 0; i < nodes.size(); ++i) {
      const auto& node = network->nodes[i];
      if (node.pin != kInvalidId) {
        if (node.pin >= pin_to_sta_.size() || !pin_to_sta_[node.pin]) continue;
        nodes[i] = parasitics->ensureParasiticNode(pnet, pin_to_sta_[node.pin], concrete_net_);
      } else {
        const auto it = network->external_nets.find(i);
        auto* owner = it == network->external_nets.end() ? net : concrete_net_->findNet(top_inst_, it->second);
        if (!owner) continue;
        nodes[i] = parasitics->ensureParasiticNode(pnet, owner, node.subnode, concrete_net_);
      }
      parasitics->incrCap(nodes[i], node.ground_cap);
    }
    for (const auto& r : network->resistors) {
      if (nodes[r.u] && nodes[r.v]) parasitics->makeResistor(pnet, r.id, r.value, nodes[r.u], nodes[r.v]);
    }
    for (const auto& cap : network->capacitors) {
      if (nodes[cap.u] && nodes[cap.v]) parasitics->makeCapacitor(pnet, cap.id, cap.value, nodes[cap.u], nodes[cap.v]);
    }
    return;
  }
  if (!snap.spef_pi_elmore[corner_idx].empty()) {
    parasitics->deleteParasitics(net_to_sta_[nid]);
    for (const auto& ent : snap.spef_pi_elmore[corner_idx]) {
      if (ent.drvr_pin >= pin_to_sta_.size() || !pin_to_sta_[ent.drvr_pin]) continue;
      const sta::RiseFall* rf =
          (ent.rf_idx == static_cast<int>(sta::RiseFall::fall()->index())) ? sta::RiseFall::fall()
                                                                           : sta::RiseFall::rise();
      const sta::MinMax* mm =
          (ent.mm_idx == static_cast<int>(sta::MinMax::min()->index())) ? sta::MinMax::min()
                                                                        : sta::MinMax::max();
      sta::Parasitic* pi =
          parasitics->makePiElmore(pin_to_sta_[ent.drvr_pin], rf, mm, ent.c2, ent.rpi, ent.c1);
      if (!pi) continue;
      parasitics->setIsReducedParasiticNetwork(pi, ent.is_reduced);
      for (const auto& [lpid, elmore] : ent.load_elmores) {
        if (lpid < pin_to_sta_.size() && pin_to_sta_[lpid]) {
          parasitics->setElmore(pi, pin_to_sta_[lpid], elmore);
        }
      }
    }
  }
}

void OpenStaIncBackend::removeClocksReferencingInst(sta::Instance* inst) noexcept {
  if (!sta_ || !concrete_net_ || !inst || sdc_clock_or_annot_insts_.empty() ||
      sdc_clock_or_annot_insts_.count(inst) == 0) {
    return;
  }
  std::unordered_set<const sta::Pin*> inst_pins;
  std::unique_ptr<sta::InstancePinIterator> pin_it(concrete_net_->pinIterator(inst));
  while (pin_it->hasNext()) {
    if (const sta::Pin* p = pin_it->next()) inst_pins.insert(p);
  }
  if (inst_pins.empty()) return;

  // Determine up-front whether any SDC clock or pin-level clock annotation references `inst`
  // so ordinary non-clock instances take an O(pins * modes * clocks) fast exit without
  // invalidating OpenSTA Search state.
  bool any_clock_affected = false;
  bool any_pin_annot_affected = false;
  for (sta::Mode* mode : sta_->modes()) {
    if (!mode || !mode->sdc()) continue;
    sta::Sdc* sdc = mode->sdc();
    for (sta::Clock* clk : sdc->clocks()) {
      if (!clk) continue;
      bool refs_inst = clk->isGenerated() && inst_pins.count(clk->srcPin()) > 0;
      if (!refs_inst) {
        for (const sta::Pin* p : clk->pins()) {
          if (inst_pins.count(p) > 0) {
            refs_inst = true;
            break;
          }
        }
      }
      if (!refs_inst) {
        for (const sta::Pin* p : clk->leafPins()) {
          if (inst_pins.count(p) > 0) {
            refs_inst = true;
            break;
          }
        }
      }
      if (refs_inst) {
        any_clock_affected = true;
        break;
      }
    }
    if (!any_pin_annot_affected) {
      for (const sta::Pin* p : inst_pins) {
        if (sdc->isPropagatedClock(p) || sdc->hasClockLatency(p)) {
          any_pin_annot_affected = true;
          break;
        }
      }
    }
  }
  if (!any_clock_affected && !any_pin_annot_affected) return;

  // Clear all Search paths/tags/Genclks BEFORE deleting or redefining any Clock* so OpenSTA
  // can never dereference a freed Clock* or freed Pin* during destructor/rehash cleanup.
  sta_->arrivalsInvalid();

  // Purge any cached useful-skew latency offsets pointing to pins on `inst` or deleted clocks.
  std::unordered_set<const sta::Clock*> removed_clocks;
  for (const sta::Pin* p : inst_pins) {
    const PinId pid = lookupPinId(p);
    if (pid != kInvalidId) clk_latency_offsets_.erase(pid);
  }

  for (sta::Mode* mode : sta_->modes()) {
    if (!mode || !mode->sdc()) continue;
    sta::Sdc* sdc = mode->sdc();
    std::vector<sta::Clock*> affected;
    for (sta::Clock* clk : sdc->clocks()) {
      if (!clk) continue;
      bool refs_inst = clk->isGenerated() && inst_pins.count(clk->srcPin()) > 0;
      if (!refs_inst) {
        for (const sta::Pin* p : clk->pins()) {
          if (inst_pins.count(p) > 0) {
            refs_inst = true;
            break;
          }
        }
      }
      if (!refs_inst) {
        for (const sta::Pin* p : clk->leafPins()) {
          if (inst_pins.count(p) > 0) {
            refs_inst = true;
            break;
          }
        }
      }
      if (refs_inst) affected.push_back(clk);
    }

    for (sta::Clock* clk : affected) {
      const bool src_destroyed = clk->isGenerated() && inst_pins.count(clk->srcPin()) > 0;
      sta::PinSet remaining_pins(concrete_net_);
      if (!src_destroyed) {
        for (const sta::Pin* p : clk->pins()) {
          if (inst_pins.count(p) == 0) {
            remaining_pins.insert(p);
          }
        }
      }
      if (src_destroyed || remaining_pins.empty()) {
        removed_clocks.insert(clk);
        sta_->removeClock(clk, sdc);
      } else if (clk->isGenerated()) {
        const std::string name_copy = clk->name();
        const std::string comment_copy = clk->comment();
        const sta::IntSeq edges_copy = clk->edges();
        const sta::FloatSeq shifts_copy = clk->edgeShifts();
        const bool was_add = clk->addToPins();
        const bool was_prop = clk->isPropagated();
        sta::Clock* explicit_master = clk->masterClkInfered() ? nullptr : clk->masterClk();
        sta_->makeGeneratedClock(name_copy, remaining_pins, /*add_to_pins=*/true, clk->srcPin(),
                                 explicit_master, clk->divideBy(), clk->multiplyBy(),
                                 clk->dutyCycle(), clk->invert(), clk->combinational(),
                                 edges_copy, shifts_copy, comment_copy, mode);
        clk->setAddToPins(was_add);
        clk->setIsPropagated(was_prop);
      } else {
        const std::string name_copy = clk->name();
        const std::string comment_copy = clk->comment();
        const sta::FloatSeq wave_copy = clk->waveform();
        const float period_copy = clk->period();
        const bool was_add = clk->addToPins();
        const bool was_prop = clk->isPropagated();
        sta_->makeClock(name_copy, remaining_pins, /*add_to_pins=*/true, period_copy, wave_copy,
                        comment_copy, mode);
        clk->setAddToPins(was_add);
        clk->setIsPropagated(was_prop);
      }
    }

    for (const sta::Pin* p : inst_pins) {
      sta::Pin* mp = const_cast<sta::Pin*>(p);
      if (sdc->isPropagatedClock(p)) sta_->removePropagatedClock(mp, mode);
      if (sdc->hasClockLatency(p)) {
        // Erase both generic (nullptr, pin) and all clock-specific (clk, pin) latency entries
        // so Sdc::clk_latencies_ never retains a dangling entry referencing `p`.
        sta_->removeClockLatency(nullptr, mp, sdc);
        for (const sta::Clock* clk : sdc->clocks()) {
          if (clk) sta_->removeClockLatency(clk, mp, sdc);
        }
      }
    }
    if (!affected.empty() && mode->clkNetwork()) {
      mode->clkNetwork()->clkPinsInvalid();
    }
  }

  if (!removed_clocks.empty()) {
    for (auto it = clk_latency_offsets_.begin(); it != clk_latency_offsets_.end();) {
      auto& vec = it->second.clocks;
      vec.erase(std::remove_if(vec.begin(), vec.end(),
                               [&](const OffsetClock& oc) {
                                 return removed_clocks.count(oc.clock) > 0;
                               }),
                vec.end());
      if (vec.empty()) it = clk_latency_offsets_.erase(it);
      else ++it;
    }
  }

  has_generated_clocks_ = detectGeneratedClocks();
  invalidateGenclksAndArrivals();
  genclk_masters_dirty_ = has_generated_clocks_;
  refreshClockNetCache();
  if (sta::Sdc* sdc = sta_->cmdSdc()) {
    primary_clk_period_s_ = 0.0f;
    for (const sta::Clock* clk : sdc->clocks()) {
      if (!clk) continue;
      const float period = clk->period();
      if (isStaFinite(period) && period > 0.0f) {
        if (primary_clk_period_s_ <= 0.0f || period < primary_clk_period_s_) {
          primary_clk_period_s_ = period;
        }
      }
    }
  }
}

void OpenStaIncBackend::rebuildGenclkProtectionCache() {
  if (!has_generated_clocks_) {
    genclk_cache_.clear();
    return;
  }
  if (genclk_cache_.valid || !sta_ || !sta_->graph() || !concrete_net_) return;
  genclk_cache_.clear();
  genclk_cache_.valid = true;

  sta::Graph* graph = sta_->graph();
  auto recordPin = [&](const sta::Pin* p, bool record_load_net, bool record_prop_net) {
    if (!p) return;
    genclk_cache_.pins.insert(p);
    sta::Vertex* v1 = nullptr;
    sta::Vertex* v2 = nullptr;
    graph->pinVertices(p, v1, v2);
    if (v1) genclk_cache_.vertices.insert(v1);
    if (v2) genclk_cache_.vertices.insert(v2);
    if (sta::Net* snet = concrete_net_->net(p)) {
      if (record_load_net && concrete_net_->isLoad(p)) {
        genclk_cache_.protected_load_nets.insert(snet);
      }
      if (record_prop_net) {
        genclk_cache_.prop_src_nets.insert(snet);
      }
    }
  };

  for (const sta::Mode* mode : sta_->modes()) {
    if (!mode || !mode->sdc() || !mode->genclks()) continue;
    sta::Genclks* genclks = mode->genclks();
    const sta::Sdc* sdc = mode->sdc();
    for (const sta::Clock* clk : sdc->clocks()) {
      if (!clk || !clk->isGenerated()) continue;
      const sta::Clock* mclk = clk->masterClk();
      const bool clk_prop = clk->isPropagated() || (mclk && mclk->isPropagated());
      if (clk_prop) {
        genclk_cache_.any_propagated_genclk = true;
      }

      // Always protect definition/source/leaf pins even if fanins() is not yet populated
      // (e.g. initially unresolved master clock).
      recordPin(clk->srcPin(), /*record_load_net=*/true, /*record_prop_net=*/clk_prop);
      for (const sta::Pin* p : clk->pins()) {
        recordPin(p, /*record_load_net=*/true, /*record_prop_net=*/clk_prop);
      }
      for (const sta::Pin* p : clk->leafPins()) {
        recordPin(p, /*record_load_net=*/true, /*record_prop_net=*/clk_prop);
      }
      if (mclk) {
        for (const sta::Pin* mp : mclk->leafPins()) {
          recordPin(mp, /*record_load_net=*/false, /*record_prop_net=*/clk_prop);
        }
      }

      sta::VertexSet* fanins = genclks->fanins(clk);
      if (fanins) {
        for (sta::Vertex* v : *fanins) {
          if (!v) continue;
          genclk_cache_.vertices.insert(v);
          if (const sta::Pin* p = v->pin()) {
            recordPin(p, /*record_load_net=*/true, /*record_prop_net=*/clk_prop);
          }
        }
        const sta::EdgeSet& fdbk = genclks->latchFdbkEdges(clk);
        for (const sta::Edge* e : fdbk) {
          if (!e) continue;
          if (sta::Vertex* fv = e->from(graph)) {
            genclk_cache_.vertices.insert(fv);
            if (fv->pin()) genclk_cache_.pins.insert(fv->pin());
          }
          if (sta::Vertex* tv = e->to(graph)) {
            genclk_cache_.vertices.insert(tv);
            if (tv->pin()) recordPin(tv->pin(), /*record_load_net=*/true, /*record_prop_net=*/clk_prop);
          }
        }
        for (const sta::Pin* gp : clk->leafPins()) {
          for (const sta::RiseFall* rf : sta::RiseFall::range()) {
            for (const sta::MinMax* mm : sta::MinMax::range()) {
              const sta::Path* p = genclks->srcPath(clk, gp, rf, mm);
              PrevPathCycleGuard guard{p};
              while (p && !p->isNull()) {
                if (sta::Vertex* pv = p->vertex(sta_.get())) {
                  genclk_cache_.vertices.insert(pv);
                  if (pv->pin()) {
                    recordPin(pv->pin(), /*record_load_net=*/true, /*record_prop_net=*/clk_prop);
                  }
                }
                p = p->prevPath();
                if (guard.reachedCycle(p)) break;
              }
            }
          }
        }
      }

      // When a generated clock has an unresolved master, invalid waveform, missing fanins,
      // or an inferred master (whose upstream cone from srcPin can change master clock),
      // walk backward from srcPin (and leafPins when fanins is null) so reconnecting an
      // upstream pin across separate updateIncremental() calls still triggers refresh.
      if (!fanins || !mclk || !clk->waveformValid() || clk->masterClkInfered()) {
        std::unordered_set<sta::Vertex*> seen;
        std::vector<sta::Vertex*> queue;
        auto enqueuePin = [&](const sta::Pin* p) {
          if (!p) return;
          sta::Vertex* v1 = nullptr;
          sta::Vertex* v2 = nullptr;
          graph->pinVertices(p, v1, v2);
          if (v1 && seen.insert(v1).second) queue.push_back(v1);
          if (v2 && seen.insert(v2).second) queue.push_back(v2);
        };
        enqueuePin(clk->srcPin());
        if (!fanins) {
          for (const sta::Pin* p : clk->leafPins()) enqueuePin(p);
        }
        for (size_t qi = 0; qi < queue.size(); ++qi) {
          sta::Vertex* v = queue[qi];
          genclk_cache_.vertices.insert(v);
          const sta::Pin* vp = v->pin();
          if (vp) {
            recordPin(vp, /*record_load_net=*/true, /*record_prop_net=*/clk_prop);
            // Stop backward expansion once we reach a non-generated clock source pin.
            if (vp != clk->srcPin() && !clk->leafPins().contains(vp) &&
                sdc->isLeafPinNonGeneratedClock(vp)) {
              continue;
            }
          }
          sta::VertexInEdgeIterator in_it(v, graph);
          while (in_it.hasNext()) {
            sta::Edge* e = in_it.next();
            const sta::TimingRole* role = e ? e->role() : nullptr;
            if (!role || role->isTimingCheck()) continue;
            if (sta::Vertex* fv = e->from(graph)) {
              if (seen.insert(fv).second) queue.push_back(fv);
            }
          }
        }
      }
    }
  }
}

void OpenStaIncBackend::refreshGeneratedClockMastersAndWaveforms() {
  if (!has_generated_clocks_ || !sta_ || !genclk_masters_dirty_) return;
  sta_->ensureLevelized();
  bool any_master_or_wave_changed = false;
  for (sta::Mode* mode : sta_->modes()) {
    if (!mode || !mode->sdc() || !mode->genclks()) continue;
    sta::Genclks* genclks = mode->genclks();
    sta::Sdc* sdc = mode->sdc();
    struct SavedGclk {
      sta::Clock* clk = nullptr;
      sta::Clock* old_master = nullptr;
      float old_period = 0.0f;
      sta::FloatSeq old_waveform;
      bool was_inferred = false;
      bool was_propagated = false;
      bool was_add_to_pins = false;
    };
    std::vector<SavedGclk> gclks;
    for (sta::Clock* clk : sdc->clocks()) {
      if (!clk || !clk->isGenerated()) continue;
      const bool inferred = clk->masterClkInfered() || (clk->masterClk() == nullptr);
      gclks.push_back({clk, clk->masterClk(), clk->period(), clk->waveform(), inferred,
                       clk->isPropagated(), clk->addToPins()});
      if (inferred) {
        clk->setInferedMasterClk(nullptr);
      }
      clk->waveformInvalid();
    }
    if (gclks.empty()) continue;

    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto& sg : gclks) {
        sta::Clock* clk = sg.clk;
        if (clk->waveformValid()) continue;
        genclks->ensureMaster(clk, sdc);
        sta::Clock* master_clk = clk->masterClk();
        if (master_clk && master_clk->waveformValid()) {
          clk->generate(master_clk);
          changed = true;
        }
      }
    }

    bool mode_changed = false;
    for (const auto& sg : gclks) {
      if (sg.clk->masterClk() != sg.old_master || sg.clk->period() != sg.old_period ||
          sg.clk->waveform() != sg.old_waveform || !sg.clk->waveformValid()) {
        mode_changed = true;
        any_master_or_wave_changed = true;
        // Re-register in-place (preserving Clock* pointer, slews/uncertainties, and any
        // co-resident -add clocks on the same pin) so OpenSTA clears Sdc::cycle_acctings_,
        // invalidates ClkNetwork, and sets update_genclks_ = true.
        const sta::PinSet pins_copy = sg.clk->pins();
        const sta::IntSeq edges_copy = sg.clk->edges();
        const sta::FloatSeq shifts_copy = sg.clk->edgeShifts();
        const std::string name_copy = sg.clk->name();
        const std::string comment_copy = sg.clk->comment();
        sta::Pin* src_pin_copy = sg.clk->srcPin();
        const int div_copy = sg.clk->divideBy();
        const int mul_copy = sg.clk->multiplyBy();
        const float duty_copy = sg.clk->dutyCycle();
        const bool inv_copy = sg.clk->invert();
        const bool comb_copy = sg.clk->combinational();
        const bool unresolved_now = !sg.clk->waveformValid();
        sta::Clock* explicit_master = sg.was_inferred ? nullptr : sg.old_master;
        if (unresolved_now) {
          // Clock::initGeneratedClk() does not clear period_/clk_edges_ on redefinition;
          // reset them to 0.0 via initClk() first so an unresolved generated clock matches
          // a freshly created OpenSTA Clock before initGeneratedClk() restores generated flags.
          sta_->makeClock(name_copy, pins_copy, /*add_to_pins=*/true, /*period=*/0.0f,
                          sta::FloatSeq{0.0f, 0.0f}, comment_copy, mode);
        }
        sta_->makeGeneratedClock(name_copy, pins_copy, /*add_to_pins=*/true, src_pin_copy,
                                 explicit_master, div_copy, mul_copy, duty_copy, inv_copy,
                                 comb_copy, edges_copy, shifts_copy, comment_copy, mode);
        sg.clk->setAddToPins(sg.was_add_to_pins);
        sg.clk->setIsPropagated(sg.was_propagated);
      }
    }
    if (mode_changed) {
      sta_->updateGeneratedClks();
      mode->clkNetwork()->clkPinsInvalid();
    }
  }

  if (any_master_or_wave_changed) {
    refreshClockNetCache();
    if (sta::Sdc* sdc = sta_->cmdSdc()) {
      primary_clk_period_s_ = 0.0f;
      for (const sta::Clock* clk : sdc->clocks()) {
        if (!clk) continue;
        const float period = clk->period();
        if (isStaFinite(period) && period > 0.0f) {
          if (primary_clk_period_s_ <= 0.0f || period < primary_clk_period_s_) {
            primary_clk_period_s_ = period;
          }
        }
      }
    }
  }
  genclk_masters_dirty_ = false;
}

bool OpenStaIncBackend::pinTouchesGenclks(const sta::Pin* pin) const {
  if (!has_generated_clocks_ || !genclk_cache_.valid || !pin) return false;
  if (genclk_cache_.pins.count(pin) > 0) return true;
  if (sta_ && sta_->graph()) {
    sta::Vertex* v1 = nullptr;
    sta::Vertex* v2 = nullptr;
    sta_->graph()->pinVertices(pin, v1, v2);
    if ((v1 && genclk_cache_.vertices.count(v1) > 0) ||
        (v2 && genclk_cache_.vertices.count(v2) > 0)) {
      return true;
    }
  }
  return false;
}

bool OpenStaIncBackend::pinAffectsPropagatedGenclkLoadCap(const sta::Pin* pin) const {
  if (!has_generated_clocks_ || !genclk_cache_.valid || !genclk_cache_.any_propagated_genclk ||
      !pin || !concrete_net_) {
    return false;
  }
  sta::Net* snet = concrete_net_->net(pin);
  return snet != nullptr && genclk_cache_.prop_src_nets.count(snet) > 0;
}

bool OpenStaIncBackend::instTouchesGenclks(const sta::Instance* inst) const {
  if (!has_generated_clocks_ || !genclk_cache_.valid || !concrete_net_ || !inst) return false;
  std::unique_ptr<sta::InstancePinIterator> pins(concrete_net_->pinIterator(inst));
  while (pins->hasNext()) {
    if (pinTouchesGenclks(pins->next())) return true;
  }
  return false;
}

bool OpenStaIncBackend::instAffectsPropagatedGenclk(const sta::Instance* inst) const {
  if (!has_generated_clocks_ || !genclk_cache_.valid || !genclk_cache_.any_propagated_genclk ||
      !concrete_net_ || !inst) {
    return false;
  }
  std::unique_ptr<sta::InstancePinIterator> pins(concrete_net_->pinIterator(inst));
  while (pins->hasNext()) {
    if (pinAffectsPropagatedGenclkLoadCap(pins->next())) return true;
  }
  return false;
}

bool OpenStaIncBackend::netTouchesGenclks(const sta::Net* net) const {
  if (!has_generated_clocks_ || !genclk_cache_.valid || !concrete_net_ || !net) return false;
  if (genclk_cache_.protected_load_nets.count(net) > 0) return true;
  if (genclk_cache_.any_propagated_genclk && genclk_cache_.prop_src_nets.count(net) > 0) {
    return true;
  }
  std::unique_ptr<sta::NetConnectedPinIterator> pins(concrete_net_->connectedPinIterator(net));
  while (pins->hasNext()) {
    if (pinTouchesGenclks(pins->next())) return true;
  }
  return false;
}

void OpenStaIncBackend::invalidateGenclksAndArrivals() {
  if (!sta_) return;
  // OpenSTA's Search::deleteEdgeBefore()/deleteVertexBefore() do not clear
  // Genclks::vertex_src_paths_map_ / genclk_src_paths_ / genclk_info_map_.
  // Deleting an edge or vertex on a generated-clock source path allows Graph to
  // recycle its EdgeId/VertexId while Genclks still caches stale Path copies,
  // causing copyGenClkSrcPaths() to inject corrupted prev_edge_id_ into Search
  // (SIGSEGV in RequiredCmp::requiredsSave).
  // Search::arrivalsInvalid() cleanly deletes PathGroups, Paths, and Tags
  // (which reference GenclkInfo::src_filter_) BEFORE clearing mode->genclks(),
  // without invalidating GraphDelayCalc delays/slews.
  sta_->arrivalsInvalid();
  genclk_cache_.clear();
  genclk_masters_dirty_ = true;
  rollback_baseline_valid_ = false;
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  invalidateEndpointCache();
  for (auto& frame : trial_stack_) {
    frame.requires_full_timing = true;
    frame.graph_snapshot_valid = false;
    frame.used_local_eval = false;
    frame.sta_mutated_in_trial = true;
    frame.genclk_invalidated = true;
  }
}

void OpenStaIncBackend::invalidateGenclksIfPinTouched(const sta::Pin* pin) {
  if (pinTouchesGenclks(pin)) {
    invalidateGenclksAndArrivals();
  }
}

void OpenStaIncBackend::invalidateGenclksIfPinOrPropCapTouched(const sta::Pin* pin) {
  if (pinTouchesGenclks(pin) || pinAffectsPropagatedGenclkLoadCap(pin)) {
    invalidateGenclksAndArrivals();
  }
}

void OpenStaIncBackend::invalidateGenclksIfInstTouched(const sta::Instance* inst) {
  if (instTouchesGenclks(inst)) {
    invalidateGenclksAndArrivals();
  }
}

void OpenStaIncBackend::invalidateGenclksIfInstOrPropCapTouched(const sta::Instance* inst) {
  if (instTouchesGenclks(inst) || instAffectsPropagatedGenclk(inst)) {
    invalidateGenclksAndArrivals();
  }
}

void OpenStaIncBackend::invalidateGenclksIfNetTouched(const sta::Net* net) {
  if (netTouchesGenclks(net)) {
    invalidateGenclksAndArrivals();
  }
}

// ============================================================================
// Incremental Update & DRV Violation Tracking
// ============================================================================

void OpenStaIncBackend::markDirtyNet(NetId net) {
  if (!attached_ || net == kInvalidId) return;
  dirty_nets_.insert(net);
  for (auto& frame : trial_stack_) frame.touched_nets.insert(net);
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::markDirtyInst(InstId inst) {
  if (!attached_ || inst == kInvalidId) return;
  dirty_insts_.insert(inst);
  for (auto& frame : trial_stack_) frame.touched_insts.insert(inst);
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::updateIncremental() {
  if (!attached_) return;
  const bool has_unseen_topo = design_.topologyMutationSeq() != currentSyncedTopoSeq();
  const bool trial_already_synced =
      !trial_stack_.empty() && !trial_stack_.back().used_local_eval &&
      !metrics_dirty_ && !requireds_dirty_ && sta_ && sta_->graph() && sta_->search() &&
      sta_->search()->requiredsExist();
  if (!has_unseen_topo && dirty_insts_.empty() && dirty_nets_.empty() &&
      (trial_stack_.empty() ? rollback_baseline_valid_ : trial_already_synced)) {
    return;
  }
  rollback_baseline_valid_ = false;
  runIncrementalUpdateImpl(/*need_requireds=*/true);
  if (!attached_) return;
  if (trial_stack_.empty() && dirty_insts_.empty() && dirty_nets_.empty() && sta_ &&
      sta_->graph() && sta_->search() && sta_->search()->requiredsExist()) {
    rollback_baseline_valid_ = true;
  }
}

bool OpenStaIncBackend::canUseReadOnlyBaseline() const {
  return design_.topologyMutationSeq() == reconciled_topo_seq_ &&
         rollback_baseline_valid_ && dirty_insts_.empty() && dirty_nets_.empty() &&
         sta_ && sta_->graph() && sta_->search() && sta_->search()->requiredsExist();
}

void OpenStaIncBackend::ensureTimingUpdated(bool need_requireds) const {
  if (!attached_) return;
  if (!trial_stack_.empty() && trial_stack_.back().used_local_eval) return;
  if (!need_requireds && canUseReadOnlyBaseline()) return;
  auto* self = const_cast<OpenStaIncBackend*>(this);
  if (design_.topologyMutationSeq() != currentSyncedTopoSeq() || self->metrics_dirty_ ||
      (need_requireds && self->requireds_dirty_)) {
    self->rollback_baseline_valid_ = false;
    self->runIncrementalUpdateImpl(need_requireds);
  }
}

void OpenStaIncBackend::savePinSlewForTrial(TrialFrame& frame, PinId pid) {
  if (frame.saved_slew_viol.find(pid) != frame.saved_slew_viol.end()) return;
  SavedPinSlewState st;
  st.viol = (slew_viol_pins_.count(pid) > 0);
  if (pid < cached_pin_late_slew_.size()) {
    st.late_slew = cached_pin_late_slew_[pid];
  }
  frame.saved_slew_viol.emplace(pid, st);
}

bool OpenStaIncBackend::refreshPinSlewViol(PinId pid) {
  constexpr float kSlewDeltaEps = 1e-13f;
  if (pid >= cached_pin_late_slew_.size()) {
    cached_pin_late_slew_.resize(std::max<size_t>(design_.numPinSlots(), static_cast<size_t>(pid) + 1),
                                 {kNegInf, kNegInf});
  }
  const auto prev_slew = cached_pin_late_slew_[pid];
  if (!design_.isPinAlive(pid) || pid >= pin_to_sta_.size() || !pin_to_sta_[pid]) {
    slew_viol_pins_.erase(pid);
    cached_pin_late_slew_[pid] = {kNegInf, kNegInf};
    return false;
  }
  const NetId nid = design_.pinNet(pid);
  if (nid != kInvalidId && nid < cached_is_clk_net_.size()) {
    if (design_.isNetAlive(nid) && design_.isClockNet(nid)) {
      cached_is_clk_net_[nid] |= kDvClkNetBit;
    } else {
      cached_is_clk_net_[nid] &= static_cast<uint8_t>(~kDvClkNetBit);
    }
  }
  const bool is_clk = (nid != kInvalidId && isClockNetEffective(nid));
  if (is_clk && !propagated_clock_) {
    slew_viol_pins_.erase(pid);
    cached_pin_late_slew_[pid] = {kNegInf, kNegInf};
    return false;
  }
  // Trial edits still differ from the baseline cursor. Read slews directly
  // without entering public timing queries that call ensureTimingUpdated().
  auto readLateSlewNoSync = [&](RiseFall rf) -> float {
    if (late_scene_seq_.size() == 1) {
      return readPinSlewDirect(pid, CornerMode::kLate, rf);
    }
    sta::Vertex* v = pinVertex(pid);
    if (!v) return 0.0f;
    const float val = static_cast<float>(
        sta_->slew(v, toStaRfBoth(rf), scenesFor(CornerMode::kLate), sta::MinMax::max()));
    return (isStaFinite(val) && val >= 0.0f) ? val : 0.0f;
  };
  const float sr = readLateSlewNoSync(RiseFall::kRise);
  const float sf = readLateSlewNoSync(RiseFall::kFall);
  cached_pin_late_slew_[pid] = {sr, sf};
  const bool slew_changed =
      (std::isfinite(sr) != std::isfinite(prev_slew[0])) ||
      (std::isfinite(sf) != std::isfinite(prev_slew[1])) ||
      (std::isfinite(sr) && std::abs(sr - prev_slew[0]) > kSlewDeltaEps) ||
      (std::isfinite(sf) && std::abs(sf - prev_slew[1]) > kSlewDeltaEps);

  if (is_clk) {
    slew_viol_pins_.erase(pid);
    return slew_changed;
  }
  const float lim = pinMaxSlewLimit(pid);
  if (!std::isfinite(lim) || lim <= 0.0f) {
    slew_viol_pins_.erase(pid);
    return slew_changed;
  }
  const float s = std::max(sr, sf);
  if (std::isfinite(s) && s > lim) {
    slew_viol_pins_.insert(pid);
  } else {
    slew_viol_pins_.erase(pid);
  }
  return slew_changed;
}

void OpenStaIncBackend::refreshNetDrvViol(NetId nid) {
  if (nid != kInvalidId && nid < cached_is_clk_net_.size()) {
    if (design_.isNetAlive(nid) && design_.isClockNet(nid)) {
      cached_is_clk_net_[nid] |= kDvClkNetBit;
    } else {
      cached_is_clk_net_[nid] &= static_cast<uint8_t>(~kDvClkNetBit);
    }
  }
  if (!design_.isNetAlive(nid) || isClockNetEffective(nid)) {
    cap_viol_nets_.erase(nid);
    fo_viol_nets_.erase(nid);
    return;
  }
  const PinId drv = design_.netDriverPin(nid);
  if (drv == kInvalidId || !design_.isPinAlive(drv)) {
    cap_viol_nets_.erase(nid);
    fo_viol_nets_.erase(nid);
    return;
  }
  const float max_cap = pinMaxCapLimit(drv);
  const float cap = netTotalCap(nid, CornerMode::kLate);
  if (std::isfinite(max_cap) && max_cap > 0.0f && std::isfinite(cap) && cap > max_cap) {
    cap_viol_nets_.insert(nid);
  } else {
    cap_viol_nets_.erase(nid);
  }

  const float max_fo = pinMaxFanoutLimit(drv);
  if (std::isfinite(max_fo) && max_fo > 0.0f) {
    uint32_t fo = 0;
    for (PinId p : design_.netPins(nid)) {
      if (design_.isPinAlive(p) && p != drv) ++fo;
    }
    if (static_cast<float>(fo) > max_fo) {
      fo_viol_nets_.insert(nid);
    } else {
      fo_viol_nets_.erase(nid);
    }
  } else {
    fo_viol_nets_.erase(nid);
  }
}

void OpenStaIncBackend::rebuildDrvViolSets() {
  slew_viol_pins_.clear();
  cap_viol_nets_.clear();
  fo_viol_nets_.clear();
  const uint32_t n_pins = design_.numPinSlots();
  cached_pin_late_slew_.assign(n_pins, {kNegInf, kNegInf});
  for (PinId pid = 0; pid < n_pins; ++pid) {
    if (design_.isPinAlive(pid)) refreshPinSlewViol(pid);
  }
  const uint32_t n_nets = design_.numNetSlots();
  for (NetId nid = 0; nid < n_nets; ++nid) {
    if (design_.isNetAlive(nid)) refreshNetDrvViol(nid);
  }
  dirty_pins_.clear();
  drv_sets_dirty_ = false;
}

void OpenStaIncBackend::refreshDrvSetsIncremental(
    const std::unordered_set<NetId>& seed_nets,
    const std::unordered_set<InstId>& touched_insts,
    TrialFrame* record_frame) {
  if (!attached_ || !sta_) return;
  const size_t n_pins = design_.numPinSlots();
  if (cached_pin_late_slew_.size() < n_pins) {
    cached_pin_late_slew_.resize(n_pins, {kNegInf, kNegInf});
  }

  std::unordered_set<NetId> visited_nets;
  visited_nets.reserve(seed_nets.size() * 4 + 16);
  std::vector<NetId> queue;
  queue.reserve(seed_nets.size() * 4 + 16);

  auto enqueueNet = [&](NetId nid) {
    if (nid != kInvalidId && visited_nets.insert(nid).second) {
      queue.push_back(nid);
    }
  };

  for (NetId nid : seed_nets) enqueueNet(nid);

  // Refresh all pins of touched instances directly (e.g. max_transition limit change on an
  // input pin whose net cap did not change) and seed all their output/inout nets.
  for (InstId iid : touched_insts) {
    if (!design_.isInstAlive(iid)) continue;
    for (PinId pid : design_.instPins(iid)) {
      const NetId nid = design_.pinNet(pid);
      if (design_.pinDir(pid) != PinDir::kInput) {
        if (nid != kInvalidId) {
          enqueueNet(nid);
        } else {
          if (record_frame) savePinSlewForTrial(*record_frame, pid);
          refreshPinSlewViol(pid);
        }
      } else if (nid == kInvalidId || seed_nets.count(nid) == 0) {
        if (record_frame) savePinSlewForTrial(*record_frame, pid);
        refreshPinSlewViol(pid);
      }
    }
  }

  if (!record_frame && !dirty_pins_.empty()) {
    for (PinId pid : dirty_pins_) {
      refreshPinSlewViol(pid);
    }
    dirty_pins_.clear();
  }

  sta::Graph* graph = sta_->graph();
  for (size_t head = 0; head < queue.size(); ++head) {
    const NetId nid = queue[head];
    const bool is_clk = isClockNetEffective(nid);
    if (!is_clk) {
      if (record_frame) {
        if (record_frame->saved_cap_viol.find(nid) == record_frame->saved_cap_viol.end()) {
          record_frame->saved_cap_viol[nid] = (cap_viol_nets_.count(nid) > 0);
        }
        if (record_frame->saved_fo_viol.find(nid) == record_frame->saved_fo_viol.end()) {
          record_frame->saved_fo_viol[nid] = (fo_viol_nets_.count(nid) > 0);
        }
      }
      refreshNetDrvViol(nid);
    }
    if (!design_.isNetAlive(nid)) continue;
    if (is_clk && !propagated_clock_) continue;

    for (PinId pid : design_.netPins(nid)) {
      if (record_frame) savePinSlewForTrial(*record_frame, pid);
      const bool slew_changed = refreshPinSlewViol(pid);
      if (!design_.isPinAlive(pid) || design_.pinIsIoPort(pid)) continue;
      const InstId iid = design_.pinInst(pid);
      const bool inst_touched = (iid != kInvalidId && touched_insts.count(iid) > 0);
      if (!slew_changed && !inst_touched) continue;
      if (!graph || pid >= pin_to_sta_.size() || !pin_to_sta_[pid]) continue;
      sta::Vertex* v = graph->pinLoadVertex(pin_to_sta_[pid]);
      if (!v) continue;
      sta::VertexOutEdgeIterator edge_iter(v, graph);
      while (edge_iter.hasNext()) {
        sta::Edge* edge = edge_iter.next();
        if (!edge || !edge->role() || edge->role()->isTimingCheck()) continue;
        sta::Vertex* to_v = edge->to(graph);
        if (!to_v) continue;
        const PinId out_pid = lookupPinId(to_v->pin());
        if (out_pid == kInvalidId || !design_.isPinAlive(out_pid)) continue;
        const NetId out_nid = design_.pinNet(out_pid);
        if (out_nid != kInvalidId && design_.isNetAlive(out_nid) &&
            (!isClockNetEffective(out_nid) || propagated_clock_)) {
          enqueueNet(out_nid);
        }
      }
    }
  }
}

MeasuredEndpointPins OpenStaIncBackend::measuredEndpointPins() const {
  MeasuredEndpointPins out;
  if (!syncIfTopologyStale() || (!trial_stack_.empty() && trial_stack_.back().used_local_eval)) {
    return out;
  }
  ensureTimingUpdated(/*need_requireds=*/true);
  if (!attached_) return out;
  // Collect identities only when requested. The common sizing and repair path
  // does not allocate sets or perform pin lookups for every timing iteration.
  const_cast<OpenStaIncBackend*>(this)->recomputeGlobalMetrics(&out);
  std::sort(out.setup.begin(), out.setup.end());
  std::sort(out.hold.begin(), out.hold.end());
  return out;
}

TaggedSnapshot OpenStaIncBackend::collectTaggedChecks(std::span<const PinId> pins,
                                                      bool include_all_endpoints) const {
  TaggedSnapshot snap;
  if (!attached_ || !sta_ || !sta_->graph() || !sta_->search() || !late_scene_) {
    snap.complete = false;
    snap.unresolved.push_back("opensta_not_attached");
    return snap;
  }
  if (!trial_stack_.empty() && trial_stack_.back().used_local_eval) {
    snap.complete = false;
    snap.unresolved.push_back("local_projection_incomplete");
    return snap;
  }

  ensureTimingUpdated(/*need_requireds=*/true);
  if (!attached_) return snap;
  // Report `has_early = true` ONLY when a genuinely distinct min/early library & scene
  // is loaded (`dual_corner_ && early_scene_ != late_scene_`), never via single-corner aliasing.
  sta::Scene* hold_sc = (dual_corner_ && early_scene_ && early_scene_ != late_scene_)
                            ? early_scene_
                            : nullptr;
  snap.has_late = (late_scene_ != nullptr);
  snap.has_early = (hold_sc != nullptr);

  // Build deduplicated target pin set; explicitly record any invalid/dead requested pins or
  // unmapped STA endpoints in `snap.unresolved` so `complete` is NEVER falsely true!
  std::vector<PinId> target_pins;
  std::unordered_set<PinId> seen_pins;
  for (PinId pid : pins) {
    if (pid == kInvalidId || !design_.isPinAlive(pid)) {
      snap.unresolved.push_back("dead_or_invalid_pin:" + std::to_string(pid));
      continue;
    }
    if (seen_pins.insert(pid).second) {
      target_pins.push_back(pid);
    }
  }
  if (include_all_endpoints) {
    const sta::VertexSet& ep_set = sta_->endpoints();
    for (sta::Vertex* v : ep_set) {
      if (!v) continue;
      const PinId pid = lookupPinId(v->pin());
      if (pid == kInvalidId || !design_.isPinAlive(pid)) {
        snap.unresolved.push_back("unmapped_sta_endpoint");
        continue;
      }
      if (seen_pins.insert(pid).second) {
        target_pins.push_back(pid);
      }
    }
  }
  std::sort(target_pins.begin(), target_pins.end());

  sta::SceneSeq scene_seq;
  scene_seq.push_back(late_scene_);
  if (hold_sc && hold_sc != late_scene_) scene_seq.push_back(hold_sc);
  const sta::SceneSet scenes_set = sta::Scene::sceneSet(scene_seq);
  const sta::MinMaxAll* mm_all = sta::MinMaxAll::all();
  const sta::Search* srch = sta_->search();

  auto classifyGroup = [&](PinId pid, sta::PathEnd* pe, const std::string& lclk,
                           const std::string& cclk) -> std::string {
    const bool io_launch = isIoLaunchPath(pe->path(), sta_.get());
    const bool io_cap =
        design_.pinIsIoPort(pid) || pe->type() == sta::PathEnd::Type::output_delay;
    const InstId inst = design_.pinInst(pid);
    const bool icg_cap =
        !io_cap &&
        (pe->type() == sta::PathEnd::Type::gated_clk ||
         (inst != kInvalidId && design_.isInstAlive(inst) &&
          isMasterClockGating(design_.instMaster(inst))));
    const bool reg_cap =
        !io_cap && !icg_cap &&
        (pe->type() == sta::PathEnd::Type::check ||
         pe->type() == sta::PathEnd::Type::latch_check);
    if (io_launch && io_cap) return "in2out:" + lclk + "->" + cclk;
    if (io_launch && icg_cap) return "in2icg:" + lclk + "->" + cclk;
    if (io_launch && reg_cap) return "in2reg:" + lclk + "->" + cclk;
    if (!io_launch && io_cap) return "reg2out:" + lclk + "->" + cclk;
    if (!io_launch && icg_cap) return "reg2icg:" + lclk + "->" + cclk;
    if (!io_launch && reg_cap) return "reg2reg:" + lclk + "->" + cclk;
    return std::string(pe->typeName()) + ":" + lclk + "->" + cclk;
  };

  struct TaggedVisitor final : public sta::PathEndVisitor {
    const sta::StaState* st = nullptr;
    const sta::Scene* setup_sc = nullptr;
    const sta::Scene* hold_sc_ptr = nullptr;
    PinId cur_pid = kInvalidId;
    std::function<std::string(PinId, sta::PathEnd*, const std::string&, const std::string&)>
        group_fn;
    std::map<std::string, TaggedCheck> worst_by_key;

    TaggedVisitor(const sta::StaState* s, const sta::Scene* ss, const sta::Scene* hs)
        : st(s), setup_sc(ss), hold_sc_ptr(hs) {}
    sta::PathEndVisitor* copy() const override { return new TaggedVisitor(*this); }

    void visit(sta::PathEnd* pe) override {
      if (!pe || pe->isUnconstrained()) return;
      const sta::Scene* sc = pe->path()->scene(st);
      const sta::MinMax* mm = pe->minMax(st);
      CornerMode cm = CornerMode::kLate;
      if (mm == sta::MinMax::max() && sc == setup_sc) {
        cm = CornerMode::kLate;
      } else if (mm == sta::MinMax::min() && sc == hold_sc_ptr) {
        cm = CornerMode::kEarly;
      } else {
        return;
      }

      const float slk_f = static_cast<float>(pe->slack(st));
      const float arr_f = static_cast<float>(pe->dataArrivalTime(st));
      const float req_f = static_cast<float>(pe->requiredTime(st));
      if (!isStaFinite(slk_f) || !isStaFinite(arr_f) || !isStaFinite(req_f)) return;

      const sta::RiseFall* end_rf = pe->transition(st);
      const RiseFall data_rf =
          (end_rf == sta::RiseFall::fall()) ? RiseFall::kFall : RiseFall::kRise;
      const sta::ClockEdge* src_ce = pe->sourceClkEdge(st);
      const sta::ClockEdge* tgt_ce = pe->targetClkEdge(st);
      const std::string lclk =
          (src_ce && src_ce->clock()) ? std::string(src_ce->clock()->name()) : "";
      const std::string cclk =
          (tgt_ce && tgt_ce->clock()) ? std::string(tgt_ce->clock()->name()) : "";
      const std::string edge_pair =
          std::string((src_ce && src_ce->transition() == sta::RiseFall::fall()) ? "f" : "r") +
          "->" +
          std::string((tgt_ce && tgt_ce->transition() == sta::RiseFall::fall()) ? "f" : "r");
      double period_s = 0.0;
      if (tgt_ce && tgt_ce->clock() && tgt_ce->clock()->period() > 0.0f) {
        period_s = static_cast<double>(tgt_ce->clock()->period());
      } else if (src_ce && src_ce->clock() && src_ce->clock()->period() > 0.0f) {
        period_s = static_cast<double>(src_ce->clock()->period());
      }
      const sta::TimingRole* crole = pe->checkRole(st);
      const std::string role =
          crole ? std::string(crole->to_string())
                : (cm == CornerMode::kLate ? "setup" : "hold");
      const std::string exc = pe->multiCyclePath() ? "mcp" : "";
      const std::string sc_name = sc ? std::string(sc->name()) : "";
      const std::string grp = group_fn(cur_pid, pe, lclk, cclk);

      std::string dedup_key;
      dedup_key.reserve(96);
      dedup_key += std::to_string(cur_pid);
      dedup_key += '|';
      dedup_key += (cm == CornerMode::kLate ? "L" : "E");
      dedup_key += '|';
      dedup_key += (data_rf == RiseFall::kRise ? "r" : "f");
      dedup_key += '|';
      dedup_key += sc_name;
      dedup_key += '|';
      dedup_key += role;
      dedup_key += '|';
      dedup_key += grp;
      dedup_key += '|';
      dedup_key += edge_pair;
      dedup_key += '|';
      dedup_key += exc;

      auto it = worst_by_key.find(dedup_key);
      if (it == worst_by_key.end() || static_cast<double>(slk_f) < it->second.slack_s) {
        TaggedCheck tc;
        tc.pin = cur_pid;
        tc.corner = cm;
        tc.data_rf = data_rf;
        tc.scene = sc_name;
        tc.mode = "func";
        tc.role = role;
        tc.group = grp;
        tc.launch_clock = lclk;
        tc.capture_clock = cclk;
        tc.edge_pair = edge_pair;
        tc.exception_key = exc;
        tc.coverage = CheckCoverage::kFinite;
        tc.arrival_s = static_cast<double>(arr_f);
        tc.required_s = static_cast<double>(req_f);
        tc.slack_s = static_cast<double>(slk_f);
        tc.period_s = period_s;
        worst_by_key[dedup_key] = std::move(tc);
      }
    }
  };

  sta::VisitPathEnds vpe(sta_.get());
  TaggedVisitor vis(sta_.get(), late_scene_, hold_sc);
  vis.group_fn = classifyGroup;

  const float pcp = primaryClockPeriod();
  const double fallback_period =
      (pcp > 0.0f && std::isfinite(pcp)) ? static_cast<double>(pcp) : 0.0;

  for (PinId pid : target_pins) {
    sta::Vertex* v = pinVertex(pid);
    if (!v) {
      snap.unresolved.push_back("missing_vertex:" + std::to_string(pid));
      continue;
    }
    if (isEndpointPin(pid) && srch->tagGroup(v) != nullptr) {
      vis.cur_pid = pid;
      vpe.visitPathEnds(v, scenes_set, mm_all, /*filtered=*/false, &vis);
    } else if (!include_all_endpoints ||
               std::find(pins.begin(), pins.end(), pid) != pins.end()) {
      // Non-endpoint requested pin (e.g. HFN sink / cone boundary): export per-corner,
      // per-edge coverage distinguishing kFinite, kProvenInactive, and kUnknown!
      for (CornerMode cm : {CornerMode::kLate, CornerMode::kEarly}) {
        const std::string sc_name =
            (cm == CornerMode::kLate && late_scene_)
                ? std::string(late_scene_->name())
                : ((hold_sc) ? std::string(hold_sc->name()) : "");
        for (RiseFall rf : {RiseFall::kRise, RiseFall::kFall}) {
          const auto path = readPinPathTiming(pid, cm, toStaRf(rf));
          const float slk = path.slack_s;
          // Preserve one-sided coverage information for unconstrained pins.
          const float arr = isStaFinite(slk) ? path.arrival_s : pinArrival(pid, cm, rf);
          const float req = isStaFinite(slk) ? path.required_s : pinRequired(pid, cm, rf);
          const bool a_fin = isStaFinite(arr);
          const bool r_fin = isStaFinite(req);
          const bool s_fin = isStaFinite(slk);
          TaggedCheck tc;
          tc.pin = pid;
          tc.corner = cm;
          tc.data_rf = rf;
          tc.scene = sc_name;
          tc.mode = "func";
          tc.role = (cm == CornerMode::kLate) ? "setup" : "hold";
          tc.group = "internal";
          tc.period_s = fallback_period;
          if (a_fin && r_fin && s_fin) {
            tc.coverage = CheckCoverage::kFinite;
            tc.arrival_s = static_cast<double>(arr);
            tc.required_s = static_cast<double>(req);
            tc.slack_s = static_cast<double>(slk);
          } else if (!a_fin && !r_fin && !s_fin) {
            tc.coverage = CheckCoverage::kProvenInactive;
          } else {
            // One of arrival/required finite while the other is missing -> Unknown (never 0!).
            tc.coverage = CheckCoverage::kUnknown;
            snap.unresolved.push_back("unknown_internal_pin:" + std::to_string(pid));
          }
          snap.entries.push_back(std::move(tc));
        }
      }
    }
  }

  snap.entries.reserve(snap.entries.size() + vis.worst_by_key.size());
  for (auto& [k, tc] : vis.worst_by_key) {
    snap.entries.push_back(std::move(tc));
  }
  snap.complete = snap.unresolved.empty() && snap.has_late;
  return snap;
}

void OpenStaIncBackend::invalidateEndpointCache() {
  ep_cache_valid_ = false;
  ep_cache_.clear();
  ep_cache_idx_.clear();
  if (sta_ && sta_->search()) {
    sta_->search()->markAllEndpointsDirty();
  }
}

void OpenStaIncBackend::eraseCachedEndpointVertex(sta::Vertex* v) {
  if (!v || ep_cache_idx_.empty()) return;
  auto it = ep_cache_idx_.find(v);
  if (it == ep_cache_idx_.end()) return;
  const size_t rem_idx = it->second;
  const size_t last_idx = ep_cache_.size() - 1u;
  if (rem_idx != last_idx) {
    ep_cache_[rem_idx] = ep_cache_[last_idx];
    ep_cache_idx_[ep_cache_[rem_idx].v] = rem_idx;
  }
  ep_cache_.pop_back();
  ep_cache_idx_.erase(it);
}

void OpenStaIncBackend::recomputeGlobalMetrics(MeasuredEndpointPins* measured) {
  if (!attached_ || !sta_) return;

  TimingMetrics m;
  sta::Scene* hold_sc = early_scene_ ? early_scene_ : late_scene_;
  // Flush OpenSTA's invalid_endpoints_ before checking/consuming dirty endpoints.
  const sta::VertexSet& ep_set = sta_->endpoints();
  const size_t n_ep = ep_set.size();
  const float init_slack = static_cast<float>(sta::MinMax::min()->initValue());

  float raw_setup_wns = init_slack;
  float raw_setup_tns = 0.0f;
  float raw_hold_wns = init_slack;
  float raw_hold_tns = 0.0f;

  // Pure read-only incremental + multi-threaded WNS/TNS directly via VisitPathEnds + per-worker
  // CycleAccting cache. After the initial endpoint build, only endpoints invalidated by OpenSTA's
  // Search arrival/required/check updates are re-visited, preserving bit-exact WNS/TNS/groups.
  if (n_ep > 0 && late_scene_ && hold_sc && sta_->graph() && sta_->search()) {
    sta::Search* srch = sta_->search();
    sta::VertexSeq dirty_eps;
    const bool need_full = !ep_cache_valid_ || srch->consumeDirtyEndpoints(dirty_eps);

    auto classifyCapKind = [&](sta::Vertex* v) -> uint8_t {
      const PinId pid = lookupPinId(v->pin());
      if (pid == kInvalidId || !design_.isPinAlive(pid)) return 0u;
      if (design_.pinIsIoPort(pid)) return 2u;
      const InstId inst = design_.pinInst(pid);
      if (inst != kInvalidId && design_.isInstAlive(inst) &&
          isMasterClockGating(design_.instMaster(inst))) {
        return 1u;
      }
      return 0u;
    };

    sta::SceneSeq scene_seq;
    scene_seq.push_back(late_scene_);
    if (hold_sc != late_scene_) scene_seq.push_back(hold_sc);
    const sta::SceneSet scenes_set = sta::Scene::sceneSet(scene_seq);
    const sta::MinMaxAll* mm_all = sta::MinMaxAll::all();
    const sta::Slack kInit = sta::MinMax::min()->initValue();

    struct CycleCacheEntry {
      sta::Sdc* sdc = nullptr;
      const sta::ClockEdge* src = nullptr;
      const sta::ClockEdge* tgt = nullptr;
      sta::CycleAccting* acct = nullptr;
    };

    struct EndSlackCollector final : public sta::PathEndVisitor {
      const sta::StaState* st = nullptr;
      const sta::Scene* setup_sc = nullptr;
      const sta::Scene* hold_sc_ptr = nullptr;
      uint8_t cur_cap_kind = 0;  // 0=reg, 1=icg, 2=io
      sta::Slack best_max = sta::MinMax::min()->initValue();
      sta::Slack best_min = sta::MinMax::min()->initValue();
      sta::Slack best_r2r_max = sta::MinMax::min()->initValue();
      sta::Slack best_r2r_min = sta::MinMax::min()->initValue();
      sta::Slack best_icg_max = sta::MinMax::min()->initValue();
      sta::Slack best_icg_min = sta::MinMax::min()->initValue();
      sta::Slack best_io_max = sta::MinMax::min()->initValue();
      sta::Slack best_io_min = sta::MinMax::min()->initValue();
      std::array<CycleCacheEntry, 16> cycle_cache{};
      size_t cycle_cache_size = 0;

      EndSlackCollector(const sta::StaState* s, const sta::Scene* ss, const sta::Scene* hs)
          : st(s), setup_sc(ss), hold_sc_ptr(hs) {}
      sta::PathEndVisitor* copy() const override { return new EndSlackCollector(*this); }
      bool isIoLaunch(const sta::Path* p) const {
        return isIoLaunchPath(p, st);
      }
      uint8_t classifyPathGroup(sta::PathEnd* path_end) const {
        const auto ptype = path_end->type();
        if (cur_cap_kind == 2u || ptype == sta::PathEnd::Type::output_delay) {
          return 2u;  // io (reg2out / in2out)
        }
        if (isIoLaunch(path_end->path())) {
          return 2u;  // io (in2reg / in2icg) - NEVER pollutes reg2reg/reg2icg
        }
        if (cur_cap_kind == 1u || ptype == sta::PathEnd::Type::gated_clk) {
          return 1u;  // reg2icg
        }
        if (ptype == sta::PathEnd::Type::check || ptype == sta::PathEnd::Type::latch_check) {
          return 0u;  // reg2reg
        }
        return 3u;  // other
      }
      sta::CycleAccting* lookupCycleAccting(sta::Sdc* sdc, const sta::ClockEdge* src,
                                            const sta::ClockEdge* tgt) {
        for (size_t i = 0; i < cycle_cache_size; ++i) {
          if (cycle_cache[i].sdc == sdc && cycle_cache[i].src == src &&
              cycle_cache[i].tgt == tgt) {
            return cycle_cache[i].acct;
          }
        }
        sta::CycleAccting* acct = sdc->cycleAccting(src, tgt);
        if (cycle_cache_size < cycle_cache.size()) {
          cycle_cache[cycle_cache_size++] = {sdc, src, tgt, acct};
        }
        return acct;
      }
      sta::Slack computeSlackFast(sta::PathEnd* path_end) {
        if (path_end->type() == sta::PathEnd::Type::check && !path_end->multiCyclePath()) {
          const sta::ClockEdge* src_edge = path_end->sourceClkEdge(st);
          const sta::ClockEdge* tgt_edge = path_end->targetClkEdge(st);
          if (src_edge && tgt_edge) {
            const sta::TimingRole* check_role = path_end->checkRole(st);
            sta::Sdc* sdc = path_end->path()->sdc(st);
            if (sta::CycleAccting* acct = lookupCycleAccting(sdc, src_edge, tgt_edge)) {
              const float tgt_clk_time = acct->requiredTime(check_role);
              const sta::Arrival clk_arrival =
                  sta::delaySum(path_end->targetClkDelay(st), tgt_clk_time, st);
              const float uncertainty = path_end->targetClkUncertainty(st);
              const sta::Arrival tgt_clk_arr_nocrpr =
                  sta::delaySum(clk_arrival, uncertainty, st);
              const sta::ArcDelay check_margin = path_end->margin(st);
              const float macro_delay = path_end->macroClkTreeDelay(st);
              const bool is_setup =
                  (path_end->checkGenericRole(st) == sta::TimingRole::setup());
              const sta::Required req_nocrpr =
                  is_setup
                      ? sta::delayDiff(tgt_clk_arr_nocrpr,
                                       sta::delaySum(check_margin, macro_delay, st), st)
                      : sta::delaySum(tgt_clk_arr_nocrpr,
                                      sta::delayDiff(check_margin, macro_delay, st), st);
              const sta::Required req =
                  sta::delaySum(req_nocrpr, path_end->checkCrpr(st), st);
              const sta::Arrival arr = path_end->dataArrivalTime(st);
              return is_setup ? sta::delayDiff(req, arr, st) : sta::delayDiff(arr, req, st);
            }
          }
        }
        return path_end->slack(st);
      }
      void visit(sta::PathEnd* path_end) override {
        if (path_end->isUnconstrained()) return;
        const sta::Scene* sc = path_end->path()->scene(st);
        const sta::MinMax* mm = path_end->minMax(st);
        if (mm == sta::MinMax::max() && sc == setup_sc) {
          const sta::Slack slk = computeSlackFast(path_end);
          if (sta::delayLess(slk, best_max, st)) best_max = slk;
          if (sta::delayLess(slk, best_r2r_max, st) || sta::delayLess(slk, best_icg_max, st) ||
              sta::delayLess(slk, best_io_max, st)) {
            const uint8_t grp = classifyPathGroup(path_end);
            if (grp == 0u) {
              if (sta::delayLess(slk, best_r2r_max, st)) best_r2r_max = slk;
            } else if (grp == 1u) {
              if (sta::delayLess(slk, best_icg_max, st)) best_icg_max = slk;
            } else if (grp == 2u) {
              if (sta::delayLess(slk, best_io_max, st)) best_io_max = slk;
            }
          }
        } else if (mm == sta::MinMax::min() && sc == hold_sc_ptr) {
          const sta::Slack slk = computeSlackFast(path_end);
          if (sta::delayLess(slk, best_min, st)) best_min = slk;
          if (sta::delayLess(slk, best_r2r_min, st) || sta::delayLess(slk, best_icg_min, st) ||
              sta::delayLess(slk, best_io_min, st)) {
            const uint8_t grp = classifyPathGroup(path_end);
            if (grp == 0u) {
              if (sta::delayLess(slk, best_r2r_min, st)) best_r2r_min = slk;
            } else if (grp == 1u) {
              if (sta::delayLess(slk, best_icg_min, st)) best_icg_min = slk;
            } else if (grp == 2u) {
              if (sta::delayLess(slk, best_io_min, st)) best_io_min = slk;
            }
          }
        }
      }
    };

    auto evalCachedEntry = [&](sta::VisitPathEnds& vpe, EndSlackCollector& col, size_t idx) {
      auto& ent = ep_cache_[idx];
      col.cur_cap_kind = ent.cap_kind;
      col.best_max = kInit;
      col.best_min = kInit;
      col.best_r2r_max = kInit;
      col.best_r2r_min = kInit;
      col.best_icg_max = kInit;
      col.best_icg_min = kInit;
      col.best_io_max = kInit;
      col.best_io_min = kInit;
      vpe.visitPathEnds(ent.v, scenes_set, mm_all, /*filtered=*/false, &col);
      ent.max_slk = static_cast<float>(col.best_max);
      ent.min_slk = static_cast<float>(col.best_min);
      ent.r2r_max = static_cast<float>(col.best_r2r_max);
      ent.r2r_min = static_cast<float>(col.best_r2r_min);
      ent.icg_max = static_cast<float>(col.best_icg_max);
      ent.icg_min = static_cast<float>(col.best_icg_min);
      ent.io_max = static_cast<float>(col.best_io_max);
      ent.io_min = static_cast<float>(col.best_io_min);
    };

    if (need_full) {
      ep_cache_.clear();
      ep_cache_.reserve(n_ep);
      ep_cache_idx_.clear();
      ep_cache_idx_.reserve(n_ep * 2 + 16);
      for (sta::Vertex* v : ep_set) {
        if (v && srch->tagGroup(v) != nullptr) {
          const size_t idx = ep_cache_.size();
          CachedEndpointSlacks ent;
          ent.v = v;
          ent.cap_kind = classifyCapKind(v);
          ent.max_slk = init_slack;
          ent.min_slk = init_slack;
          ent.r2r_max = init_slack;
          ent.r2r_min = init_slack;
          ent.icg_max = init_slack;
          ent.icg_min = init_slack;
          ent.io_max = init_slack;
          ent.io_min = init_slack;
          ep_cache_.push_back(ent);
          ep_cache_idx_.emplace(v, idx);
        }
      }
      const size_t nv = ep_cache_.size();
      const unsigned req_thr =
          std::clamp<unsigned>(static_cast<unsigned>(sta_->threadCount()), 1u, 8u);
      const unsigned n_thr =
          (nv < 8192u) ? 1u
                       : std::min<unsigned>(req_thr, static_cast<unsigned>(nv / 2048u));
      if (nv > 0) {
        if (n_thr <= 1u) {
          sta::VisitPathEnds vpe(sta_.get());
          EndSlackCollector col(sta_.get(), late_scene_, hold_sc);
          for (size_t i = 0; i < nv; ++i) {
            evalCachedEntry(vpe, col, i);
          }
        } else {
          std::atomic<size_t> next_i{0};
          auto worker = [&]() {
            constexpr size_t kGrain = 64u;
            sta::VisitPathEnds vpe(sta_.get());
            EndSlackCollector col(sta_.get(), late_scene_, hold_sc);
            while (true) {
              const size_t s = next_i.fetch_add(kGrain, std::memory_order_relaxed);
              if (s >= nv) break;
              const size_t e = std::min(s + kGrain, nv);
              for (size_t i = s; i < e; ++i) {
                evalCachedEntry(vpe, col, i);
              }
            }
          };
          std::vector<std::thread> threads;
          threads.reserve(n_thr - 1u);
          for (unsigned t = 1u; t < n_thr; ++t) threads.emplace_back(worker);
          worker();
          for (auto& th : threads) th.join();
        }
      }
      ep_cache_valid_ = true;
    } else {
      std::vector<size_t> update_indices;
      update_indices.reserve(dirty_eps.size());
      const bool in_trial = !trial_stack_.empty();
      // Pass 1: erase vertices that are no longer active endpoints (swap-and-pop safe).
      for (sta::Vertex* v : dirty_eps) {
        if (!v) continue;
        const bool active_ep = srch->isEndpoint(v) && (srch->tagGroup(v) != nullptr);
        if (!active_ep) {
          if (ep_cache_idx_.count(v) > 0) {
            eraseCachedEndpointVertex(v);
            if (in_trial && v->pin()) {
              const PinId pid = lookupPinId(v->pin());
              if (pid != kInvalidId) {
                trial_stack_.back().trial_recomputed_ep_pins.push_back(pid);
              }
            }
          }
        }
      }
      // Pass 2: insert/refresh remaining active dirty endpoints and collect indices.
      for (sta::Vertex* v : dirty_eps) {
        if (!v) continue;
        const bool active_ep = srch->isEndpoint(v) && (srch->tagGroup(v) != nullptr);
        if (!active_ep) continue;
        auto it = ep_cache_idx_.find(v);
        size_t idx = 0;
        if (it == ep_cache_idx_.end()) {
          idx = ep_cache_.size();
          CachedEndpointSlacks ent;
          ent.v = v;
          ent.cap_kind = classifyCapKind(v);
          ent.max_slk = init_slack;
          ent.min_slk = init_slack;
          ent.r2r_max = init_slack;
          ent.r2r_min = init_slack;
          ent.icg_max = init_slack;
          ent.icg_min = init_slack;
          ent.io_max = init_slack;
          ent.io_min = init_slack;
          ep_cache_.push_back(ent);
          ep_cache_idx_.emplace(v, idx);
        } else {
          idx = it->second;
          ep_cache_[idx].cap_kind = classifyCapKind(v);
        }
        update_indices.push_back(idx);
        if (in_trial && v->pin()) {
          const PinId pid = lookupPinId(v->pin());
          if (pid != kInvalidId) {
            trial_stack_.back().trial_recomputed_ep_pins.push_back(pid);
          }
        }
      }
      const size_t nu = update_indices.size();
      if (nu > 0) {
        const unsigned req_thr =
            std::clamp<unsigned>(static_cast<unsigned>(sta_->threadCount()), 1u, 8u);
        const unsigned n_thr =
            (nu < 128u) ? 1u
                        : std::min<unsigned>(req_thr, static_cast<unsigned>(nu / 64u));
        if (n_thr <= 1u) {
          sta::VisitPathEnds vpe(sta_.get());
          EndSlackCollector col(sta_.get(), late_scene_, hold_sc);
          for (size_t idx : update_indices) {
            evalCachedEntry(vpe, col, idx);
          }
        } else {
          std::atomic<size_t> next_k{0};
          auto worker = [&]() {
            constexpr size_t kGrain = 32u;
            sta::VisitPathEnds vpe(sta_.get());
            EndSlackCollector col(sta_.get(), late_scene_, hold_sc);
            while (true) {
              const size_t s = next_k.fetch_add(kGrain, std::memory_order_relaxed);
              if (s >= nu) break;
              const size_t e = std::min(s + kGrain, nu);
              for (size_t k = s; k < e; ++k) {
                evalCachedEntry(vpe, col, update_indices[k]);
              }
            }
          };
          std::vector<std::thread> threads;
          threads.reserve(n_thr - 1u);
          for (unsigned t = 1u; t < n_thr; ++t) threads.emplace_back(worker);
          worker();
          for (auto& th : threads) th.join();
        }
      }
    }

    const size_t nv = ep_cache_.size();
    if (nv > 0) {
      double sum_setup_tns = 0.0;
      double sum_hold_tns = 0.0;
      uint32_t measured_setup_eps = 0;
      uint32_t measured_hold_eps = 0;
      TimingGroupMetrics grp;
      grp.valid = true;
      double r2r_stns = 0.0, r2r_htns = 0.0;
      double icg_stns = 0.0, icg_htns = 0.0;
      double io_stns = 0.0, io_htns = 0.0;
      auto accumGroup = [](GroupTimingSummary& g, double& stns, double& htns, float sm, float sh) {
        if (isStaFinite(sm)) {
          ++g.measured_setup_endpoints;
          if (sm < g.raw_setup_wns) g.raw_setup_wns = sm;
          if (sm < 0.0f) {
            stns += static_cast<double>(sm);
            ++g.setup_violating_endpoints;
          }
        }
        if (isStaFinite(sh)) {
          ++g.measured_hold_endpoints;
          if (sh < g.raw_hold_wns) g.raw_hold_wns = sh;
          if (sh < 0.0f) {
            htns += static_cast<double>(sh);
            ++g.hold_violating_endpoints;
          }
        }
      };
      for (size_t i = 0; i < nv; ++i) {
        const auto& ent = ep_cache_[i];
        const float sm = ent.max_slk;
        const float sh = ent.min_slk;
        if (measured && (isStaFinite(sm) || isStaFinite(sh))) {
          const PinId id = lookupPinId(ent.v->pin());
          // Missing IDs must be visible as a count mismatch to the verifier.
          if (id != kInvalidId && design_.isPinAlive(id)) {
            if (isStaFinite(sm)) measured->setup.push_back(id);
            if (isStaFinite(sh)) measured->hold.push_back(id);
          }
        }
        if (isStaFinite(sm)) {
          ++measured_setup_eps;
          if (sm < raw_setup_wns) raw_setup_wns = sm;
          if (sm < 0.0f) sum_setup_tns += static_cast<double>(sm);
        }
        if (isStaFinite(sh)) {
          ++measured_hold_eps;
          if (sh < raw_hold_wns) raw_hold_wns = sh;
          if (sh < 0.0f) sum_hold_tns += static_cast<double>(sh);
        }
        accumGroup(grp.reg2reg, r2r_stns, r2r_htns, ent.r2r_max, ent.r2r_min);
        accumGroup(grp.reg2icg, icg_stns, icg_htns, ent.icg_max, ent.icg_min);
        accumGroup(grp.io, io_stns, io_htns, ent.io_max, ent.io_min);
      }
      grp.reg2reg.setup_tns = static_cast<float>(r2r_stns);
      grp.reg2reg.hold_tns = static_cast<float>(r2r_htns);
      grp.reg2icg.setup_tns = static_cast<float>(icg_stns);
      grp.reg2icg.hold_tns = static_cast<float>(icg_htns);
      grp.io.setup_tns = static_cast<float>(io_stns);
      grp.io.hold_tns = static_cast<float>(io_htns);
      cached_group_metrics_ = grp;
      raw_setup_tns = static_cast<float>(sum_setup_tns);
      raw_hold_tns = static_cast<float>(sum_hold_tns);
      cached_measured_setup_endpoints_ = measured_setup_eps;
      cached_measured_hold_endpoints_ = measured_hold_eps;
    } else {
      cached_group_metrics_ = TimingGroupMetrics{};
      cached_group_metrics_.valid = true;
      cached_measured_setup_endpoints_ = 0;
      cached_measured_hold_endpoints_ = 0;
    }
  } else if (n_ep > 0) {
    sta::Slack setup_wns_s = 0.0f;
    sta::Vertex* setup_v = nullptr;
    sta::Slack hold_wns_s = 0.0f;
    sta::Vertex* hold_v = nullptr;
    if (late_scene_) {
      sta_->worstSlack(late_scene_, sta::MinMax::max(), setup_wns_s, setup_v);
    } else {
      setup_wns_s = sta_->worstSlack(sta::MinMax::max());
    }
    raw_setup_wns = static_cast<float>(setup_wns_s);
    raw_setup_tns = static_cast<float>(
        late_scene_ ? sta_->totalNegativeSlack(late_scene_, sta::MinMax::max())
                    : sta_->totalNegativeSlack(sta::MinMax::max()));
    if (hold_sc) {
      sta_->worstSlack(hold_sc, sta::MinMax::min(), hold_wns_s, hold_v);
    } else {
      hold_wns_s = sta_->worstSlack(sta::MinMax::min());
    }
    raw_hold_wns = static_cast<float>(hold_wns_s);
    raw_hold_tns = static_cast<float>(
        hold_sc ? sta_->totalNegativeSlack(hold_sc, sta::MinMax::min())
                : sta_->totalNegativeSlack(sta::MinMax::min()));
    cached_measured_setup_endpoints_ = isStaFinite(raw_setup_wns) ? static_cast<uint32_t>(n_ep) : 0u;
    cached_measured_hold_endpoints_ = isStaFinite(raw_hold_wns) ? static_cast<uint32_t>(n_ep) : 0u;
  } else {
    cached_measured_setup_endpoints_ = 0;
    cached_measured_hold_endpoints_ = 0;
  }

  cached_raw_setup_wns_ = raw_setup_wns;
  cached_raw_hold_wns_ = raw_hold_wns;
  m.setup_wns = isStaFinite(raw_setup_wns) ? std::min(0.0f, raw_setup_wns) : 0.0f;
  m.setup_tns = isStaFinite(raw_setup_tns) ? std::min(0.0f, raw_setup_tns) : 0.0f;
  m.hold_wns = isStaFinite(raw_hold_wns) ? std::min(0.0f, raw_hold_wns) : 0.0f;
  m.hold_tns = isStaFinite(raw_hold_tns) ? std::min(0.0f, raw_hold_tns) : 0.0f;

  if (drv_sets_dirty_) {
    rebuildDrvViolSets();
  }
  m.slew_violations = static_cast<uint32_t>(slew_viol_pins_.size());
  m.cap_violations = static_cast<uint32_t>(cap_viol_nets_.size());
  m.fanout_violations = static_cast<uint32_t>(fo_viol_nets_.size());
  cached_metrics_ = m;
}

namespace {
// Collection advances its cursor even on overflow. Keep the baseline cursor
// unchanged until sync succeeds, and throughout a speculative trial.
bool collectUnseenTopology(const DesignView& design, uint64_t since, std::unordered_set<InstId>& insts,
                           std::unordered_set<NetId>& nets, std::vector<uint8_t>& clock_flags) {
  if (since == design.topologyMutationSeq()) return true;
  std::vector<InstId> mut_insts;
  std::vector<NetId> mut_nets;
  if (!design.collectTopologyMutationsSince(since, mut_insts, mut_nets)) return false;
  insts.insert(mut_insts.begin(), mut_insts.end());
  for (NetId nid : mut_nets) {
    nets.insert(nid);
    if (nid >= clock_flags.size()) continue;
    if (design.isNetAlive(nid) && design.isClockNet(nid)) clock_flags[nid] |= kDvClkNetBit;
    else clock_flags[nid] &= static_cast<uint8_t>(~kDvClkNetBit);
  }
  return true;
}
}  // namespace

bool OpenStaIncBackend::syncIfTopologyStale() const {
  if (!attached_ || !sta_) return false;
  auto* self = const_cast<OpenStaIncBackend*>(this);
  const auto seq = design_.topologyMutationSeq();
  if (trial_stack_.empty()) {
    if (seq == reconciled_topo_seq_) return true;
    self->rollback_baseline_valid_ = false;
    self->metrics_dirty_ = true;
    self->requireds_dirty_ = true;
    self->runIncrementalUpdateImpl(/*need_requireds=*/false);
    return attached_ && sta_ != nullptr;
  }

  auto& frame = self->trial_stack_.back();
  if (seq == frame.synced_topo_seq) return true;
  std::unordered_set<InstId> insts;
  std::unordered_set<NetId> nets;
  const bool log_covered =
      collectUnseenTopology(design_, frame.synced_topo_seq, insts, nets, self->cached_is_clk_net_);
  if (!log_covered) {
    frame.requires_full_timing = true;
    for (InstId iid = 0; iid < std::max<size_t>(design_.numInstSlots(), inst_to_sta_.size()); ++iid)
      insts.insert(iid);
    for (NetId nid = 0; nid < std::max<size_t>(design_.numNetSlots(), net_to_sta_.size()); ++nid)
      nets.insert(nid);
  }
  bool any_actual_diff = false;
  for (InstId iid : insts) {
    if (iid == kInvalidId) continue;
    const bool dv_alive = design_.isInstAlive(iid);
    const MasterId cur_mid = dv_alive ? design_.instMaster(iid) : kInvalidId;
    const bool is_phys = dv_alive && cur_mid != kInvalidId &&
                         (design_.isMasterFiller(cur_mid) || design_.isMasterEndcap(cur_mid) ||
                          design_.isMasterWelltap(cur_mid));
    if (iid >= inst_to_sta_.size()) {
      if (dv_alive && !is_phys) {
        any_actual_diff = true;
        break;
      }
      continue;
    }
    const bool sta_alive =
        (inst_to_sta_[iid] != nullptr) && (frame.soft_deleted_insts.count(iid) == 0);
    const bool should_exist = dv_alive && !is_phys;
    if (should_exist != sta_alive || (should_exist && cur_mid != synced_inst_master_[iid])) {
      any_actual_diff = true;
      break;
    }
  }
  if (!any_actual_diff) {
    for (NetId nid : nets) {
      if (nid == kInvalidId) continue;
      const bool dv_alive = design_.isNetAlive(nid);
      if (nid >= net_to_sta_.size()) {
        if (dv_alive) {
          any_actual_diff = true;
          break;
        }
        continue;
      }
      const bool sta_alive = (net_to_sta_[nid] != nullptr);
      if (dv_alive != sta_alive) {
        any_actual_diff = true;
        break;
      }
      if (dv_alive) {
        const auto cur_pins = design_.netPins(nid);
        if (cur_pins.size() != synced_net_pins_[nid].size()) {
          any_actual_diff = true;
          break;
        }
        for (PinId pid : cur_pins) {
          if (pid >= synced_pin_net_.size() || synced_pin_net_[pid] != nid) {
            any_actual_diff = true;
            break;
          }
        }
        if (any_actual_diff) break;
      }
    }
  }
  if (!any_actual_diff && log_covered) {
    frame.synced_topo_seq = seq;
    return true;
  }
  frame.touched_insts.insert(insts.begin(), insts.end());
  frame.touched_nets.insert(nets.begin(), nets.end());
  self->dirty_insts_.insert(insts.begin(), insts.end());
  self->dirty_nets_.insert(nets.begin(), nets.end());
  frame.sta_mutated_in_trial = true;
  if (any_actual_diff) {
    frame.had_design_diff_at_eval = true;
  }
  // Explicit link validation may detach and discard all trial frames.
  if (!self->syncDesignDeltaToSta(insts, nets, /*record_in_trial=*/true) || !attached_ || !sta_) return false;
  self->metrics_dirty_ = true;
  self->requireds_dirty_ = true;
  frame.used_local_eval = false;
  frame.graph_snapshot_valid = false;
  frame.synced_topo_seq = seq;
  return true;
}

void OpenStaIncBackend::runIncrementalUpdateImpl(bool need_requireds) {
  if (!attached_ || !sta_) return;
  opensta_detail::g_incremental_update_count.fetch_add(1, std::memory_order_relaxed);

  // Capture dirty sets & pre-sync slot count before clearing so we can update DRV caches
  // incrementally in O(|touched|) without scanning 100k+ untouched pins!
  const size_t prev_net_slots = net_to_sta_.size();
  std::unordered_set<NetId> touched_nets = dirty_nets_;
  std::unordered_set<InstId> touched_insts = dirty_insts_;
  std::unordered_set<InstId> extra_insts;
  std::unordered_set<NetId> extra_nets;
  const uint64_t synced_seq = currentSyncedTopoSeq();
  bool topo_reconciled_all = false;
  if (!collectUnseenTopology(design_, synced_seq, extra_insts, extra_nets, cached_is_clk_net_)) {
    reconcileReclaimedSlots();
    if (!attached_ || !sta_) return;
    topo_reconciled_all = true;
  }
  touched_insts.insert(extra_insts.begin(), extra_insts.end());
  touched_nets.insert(extra_nets.begin(), extra_nets.end());

  if (!syncDesignDeltaToSta(extra_insts, extra_nets, /*record_in_trial=*/!trial_stack_.empty(),
                            /*allow_fast_swap=*/false)) return;
  bool need_arrivals =
      metrics_dirty_ || topo_reconciled_all || !extra_insts.empty() || !extra_nets.empty() ||
      !touched_insts.empty() || !touched_nets.empty() || (net_to_sta_.size() > prev_net_slots);
  if (trial_stack_.empty()) {
    reconciled_topo_seq_ = design_.topologyMutationSeq();
  } else {
    const bool any_prop_clk_net =
        propagated_clock_ || (has_generated_clocks_ && genclk_cache_.any_propagated_genclk);
    for (auto& tf : trial_stack_) {
      if (!tf.fast_equiv_swaps.empty()) {
        commitFastEquivSwapInvalidations(tf);
        need_arrivals = true;
      }
      if (!tf.saved_rc_invalidated && !tf.saved_rc.empty()) {
        for (const auto& [nid, snap] : tf.saved_rc) {
          if (!isClockNetEffective(nid) || any_prop_clk_net) {
            invalidateStaNet(nid, /*delete_reduced=*/false);
          }
        }
        tf.saved_rc_invalidated = true;
        need_arrivals = true;
      }
      if (tf.used_local_eval || tf.graph_snapshot_valid) {
        need_arrivals = true;
      }
      tf.graph_snapshot_valid = false;
      tf.used_local_eval = false;
      tf.requires_full_timing = true;
      tf.sta_mutated_in_trial = true;
    }
    rollback_baseline_valid_ = false;
    trial_stack_.back().synced_topo_seq = design_.topologyMutationSeq();
  }
  dirty_insts_.clear();
  dirty_nets_.clear();

  for (size_t nid = prev_net_slots; nid < net_to_sta_.size(); ++nid) {
    touched_nets.insert(static_cast<NetId>(nid));
  }

  if (need_arrivals) {
    opensta_detail::g_arrival_update_count.fetch_add(1, std::memory_order_relaxed);
    refreshGeneratedClockMastersAndWaveforms();
    sta_->updateTiming(/*full=*/false);
    rebuildGenclkProtectionCache();
    prev_paths_cleared_ = false;
    syncClockNetCacheIfNeeded();
    if (!need_requireds) {
      requireds_dirty_ = true;
    }
    metrics_dirty_ = false;
  }
  if (need_requireds && (need_arrivals || requireds_dirty_ || !sta_->search()->requiredsExist())) {
    sta_->findRequireds();
    requireds_dirty_ = false;
  }

  if (need_arrivals && !drv_sets_dirty_) {
    // Exact slew-change-driven incremental DRV refresh in O(|actually affected nets/pins|):
    // handles high-fanout nets (>= 34 pins) without ever triggering a full-chip rebuildDrvViolSets().
    refreshDrvSetsIncremental(touched_nets, touched_insts, /*record_frame=*/nullptr);
  }

  recomputeGlobalMetrics();
}

// ============================================================================
// Read-Only Search Accessors & Local-Subgraph Exact Trial Evaluator
// ============================================================================

// Like Sta::slack, but read-only once requireds exist. The extremal arrival
// and required time may belong to different tags (e.g. in2reg vs. reg2reg).
// Keep the times from the winning path for downstream cone propagation.
static PinPathTiming worstVertexTiming(sta::Vertex* vertex, sta::Sta* sta,
                                       const sta::Scene* scene, const sta::MinMax* mm,
                                       const sta::RiseFall* rf) {
  PinPathTiming worst;
  if (!vertex || !scene) return worst;
  sta::Slack best = sta::MinMax::min()->initValue();
  sta::VertexPathIterator paths(vertex, sta);
  while (paths.hasNext()) {
    const sta::Path* path = paths.next();
    if (path->scene(sta) != scene || path->minMax(sta) != mm ||
        (rf && path->transition(sta) != rf)) {
      continue;
    }
    const sta::Slack slack = path->slack(sta);
    if (isStaFinite(static_cast<float>(slack)) && sta::delayLess(slack, best, sta)) {
      best = slack;
      worst = {static_cast<float>(path->arrival()), static_cast<float>(path->required()),
               static_cast<float>(slack), path->transition(sta) == sta::RiseFall::rise()
                                              ? RiseFall::kRise : RiseFall::kFall};
    }
  }
  return worst;
}

void OpenStaIncBackend::readSearchVertexArrivals(sta::Vertex* v, CornerMode mode, float& out_r,
                                                 float& out_f) const {
  const bool is_late = (mode == CornerMode::kLate);
  out_r = is_late ? kNegInf : kPosInf;
  out_f = out_r;
  if (!v || !sta_ || !sta_->search()) return;

  const sta::Scene* target_scene = sceneFor(mode);
  const sta::MinMax* target_mm = toStaMinMax(mode);
  const bool allow_clk_paths =
      v->isRegClk() || (v->pin() && target_scene && sta_->isClock(v->pin(), target_scene->mode()));

  sta::Arrival best_r = target_mm->initValue();
  sta::Arrival best_f = target_mm->initValue();
  bool found_r = false;
  bool found_f = false;

  sta::VertexPathIterator path_iter(v, sta_.get());
  while (path_iter.hasNext()) {
    const sta::Path* path = path_iter.next();
    if (!allow_clk_paths && path->isClock(sta_.get())) continue;
    if (target_scene && path->scene(sta_.get()) != target_scene) continue;
    if (path->minMax(sta_.get()) != target_mm) continue;
    const sta::Arrival& pa = path->arrival();
    const float pf = static_cast<float>(pa);
    if (!isStaFinite(pf)) continue;
    if (path->transition(sta_.get()) == sta::RiseFall::rise()) {
      if (!found_r || sta::delayGreater(pa, best_r, target_mm, sta_.get())) {
        best_r = pa;
        found_r = true;
      }
    } else {
      if (!found_f || sta::delayGreater(pa, best_f, target_mm, sta_.get())) {
        best_f = pa;
        found_f = true;
      }
    }
  }
  if (found_r) out_r = static_cast<float>(best_r);
  if (found_f) out_f = static_cast<float>(best_f);
}

void OpenStaIncBackend::readSearchVertexRequireds(sta::Vertex* v, CornerMode mode, float& out_r,
                                                  float& out_f) const {
  const bool is_late = (mode == CornerMode::kLate);
  out_r = is_late ? kPosInf : kNegInf;
  out_f = out_r;
  if (!v || !sta_ || !sta_->search()) return;

  const sta::Scene* target_scene = sceneFor(mode);
  const sta::MinMax* target_mm = toStaMinMax(mode);
  const sta::MinMax* req_mm = target_mm->opposite();

  sta::Required best_r = req_mm->initValue();
  sta::Required best_f = req_mm->initValue();
  bool found_r = false;
  bool found_f = false;

  sta::VertexPathIterator path_iter(v, sta_.get());
  while (path_iter.hasNext()) {
    const sta::Path* path = path_iter.next();
    if (target_scene && path->scene(sta_.get()) != target_scene) continue;
    if (path->minMax(sta_.get()) != target_mm) continue;
    const sta::Required pr = path->required();
    const float pf = static_cast<float>(pr);
    if (!isStaFinite(pf)) continue;
    if (path->transition(sta_.get()) == sta::RiseFall::rise()) {
      if (!found_r || sta::delayGreater(pr, best_r, req_mm, sta_.get())) {
        best_r = pr;
        found_r = true;
      }
    } else {
      if (!found_f || sta::delayGreater(pr, best_f, req_mm, sta_.get())) {
        best_f = pr;
        found_f = true;
      }
    }
  }
  if (found_r) out_r = static_cast<float>(best_r);
  if (found_f) out_f = static_cast<float>(best_f);
}

float OpenStaIncBackend::readPinSlewDirect(PinId pin, CornerMode mode, RiseFall rf) const {
  if (!attached_ || !sta_ || !sta_->graph()) return 0.0f;
  sta::Vertex* v = pinVertex(pin);
  if (!v) return 0.0f;
  sta::Scene* sc = sceneFor(mode);
  if (!sc) return 0.0f;
  const sta::DcalcAPIndex ap = sc->dcalcAnalysisPtIndex(toStaMinMax(mode));
  const float val = static_cast<float>(sta_->graph()->slew(v, toStaRf(rf), ap));
  return (isStaFinite(val) && val >= 0.0f) ? val : 0.0f;
}

bool OpenStaIncBackend::readRegClkQDelay(sta::Vertex* dv,
                                         std::array<std::array<float, 2>, 2>& out_d) const {
  out_d = {{{kNegInf, kNegInf}, {kPosInf, kPosInf}}};
  if (!sta_ || !dv || !late_scene_) return false;
  sta::Graph* graph = sta_->graph();
  sta::Search* search = sta_->search();
  sta::Mode* mode_late = late_scene_->mode();
  sta::Sdc* sdc_late = late_scene_->sdc();
  sta::Scene* early_sc = early_scene_ ? early_scene_ : late_scene_;
  sta::Mode* mode_early = early_sc ? early_sc->mode() : mode_late;
  sta::Sdc* sdc_early = early_sc ? early_sc->sdc() : sdc_late;
  if (!graph || !search || !mode_late || !sdc_late || !mode_early || !sdc_early) return false;
  const sta::DcalcAPIndex ap_late = late_scene_->dcalcAnalysisPtIndex(sta::MinMax::max());
  const sta::DcalcAPIndex ap_early = early_sc->dcalcAnalysisPtIndex(sta::MinMax::min());
  const sta::EvalPred* ep = search->evalPred();

  bool has_reg_clk = false;
  sta::VertexInEdgeIterator in_it(dv, graph);
  while (in_it.hasNext()) {
    sta::Edge* ie = in_it.next();
    const sta::TimingRole* role = ie ? ie->role() : nullptr;
    if (!role || role->isTimingCheck()) continue;
    sta::Vertex* from_v = ie->from(graph);
    if (!from_v) return false;
    const bool late_active =
        !ep || (ep->searchFrom(from_v, mode_late) && ep->searchThru(ie, mode_late) &&
                ep->searchTo(dv, mode_late));
    const bool early_active =
        !ep || (ep->searchFrom(from_v, mode_early) && ep->searchThru(ie, mode_early) &&
                ep->searchTo(dv, mode_early));
    if (!late_active && !early_active) continue;
    if (role->genericRole() != sta::TimingRole::regClkToQ()) return false;
    const sta::LibertyPort* lp = concrete_net_->libertyPort(from_v->pin());
    if (!lp || !lp->libertyCell()) return false;
    const sta::TimingArcSet* aset = ie->timingArcSet();
    if (!aset) continue;
    for (const sta::TimingArc* arc : aset->arcs()) {
      if (!arc || !arc->fromEdge() || !arc->toEdge()) continue;
      const sta::RiseFall* trf = arc->toEdge()->asRiseFall();
      if (!trf) continue;
      const int ti = trf->index();
      if (late_active) {
        const float d_late = static_cast<float>(search->deratedDelay(
            from_v, arc, ie, /*is_clk=*/false, sta::MinMax::max(), ap_late, sdc_late));
        if (isStaFinite(d_late)) {
          out_d[0][ti] = std::max(out_d[0][ti], d_late);
          has_reg_clk = true;
        }
      }
      if (early_active) {
        const float d_early = static_cast<float>(search->deratedDelay(
            from_v, arc, ie, /*is_clk=*/false, sta::MinMax::min(), ap_early, sdc_early));
        if (isStaFinite(d_early)) {
          out_d[1][ti] = std::min(out_d[1][ti], d_early);
          has_reg_clk = true;
        }
      }
    }
  }
  return has_reg_clk;
}

bool OpenStaIncBackend::recomputeVertexCheckEdgeDelays(sta::Vertex* ep_v) {
  if (!sta_ || !ep_v || !concrete_net_) return false;
  sta::Graph* graph = sta_->graph();
  sta::GraphDelayCalc* gdc = sta_->graphDelayCalc();
  sta::ArcDelayCalc* adc = sta_->arcDelayCalc();
  if (!graph || !gdc || !adc) return false;
  const sta::Pin* to_pin = ep_v->pin();
  if (!to_pin) return false;
  // Latch D->Q loops require full incremental delay calculation.
  if (concrete_net_->isLatchData(to_pin)) return false;
  if (!ep_v->hasChecks()) return true;

  const sta::Instance* inst = concrete_net_->instance(to_pin);
  sta::VertexInEdgeIterator in_it(ep_v, graph);
  while (in_it.hasNext()) {
    sta::Edge* edge = in_it.next();
    if (!edge || !edge->role() || !edge->role()->isTimingCheck()) continue;
    sta::Vertex* from_vertex = edge->from(graph);
    sta::TimingArcSet* arc_set = edge->timingArcSet();
    if (!from_vertex || !arc_set) continue;
    const sta::LibertyPort* related_out_port = arc_set->relatedOut();
    const sta::Pin* related_out_pin =
        (related_out_port && inst) ? concrete_net_->findPin(inst, related_out_port) : nullptr;
    for (sta::TimingArc* arc : arc_set->arcs()) {
      const sta::RiseFall* from_rf = arc->fromEdge()->asRiseFall();
      const sta::RiseFall* to_rf = arc->toEdge()->asRiseFall();
      if (!from_rf || !to_rf) continue;
      for (sta::Scene* scene : sta_->scenes()) {
        if (!scene) continue;
        const sta::ClkNetwork* clk_net = scene->mode() ? scene->mode()->clkNetwork() : nullptr;
        for (const sta::MinMax* min_max : sta::MinMax::range()) {
          const sta::DcalcAPIndex ap_index = scene->dcalcAnalysisPtIndex(min_max);
          if (graph->arcDelayAnnotated(edge, arc, ap_index)) continue;
          const sta::Slew from_slew =
              (clk_net && clk_net->isIdealClock(from_vertex))
                  ? sta::Slew(clk_net->idealClkSlew(from_vertex->pin(), from_rf,
                                                    scene->checkClkSlewMinMax(min_max)))
                  : graph->slew(from_vertex, from_rf, scene->checkClkSlewIndex(min_max));
          const sta::Slew to_slew = graph->slew(ep_v, to_rf, ap_index);
          float related_out_cap = 0.0f;
          if (related_out_pin) {
            related_out_cap = gdc->loadCap(related_out_pin, to_rf, scene, min_max);
          }
          const sta::ArcDelay check_delay =
              adc->checkDelay(to_pin, arc, from_slew, to_slew, related_out_cap, scene, min_max);
          graph->setArcDelay(edge, arc, ap_index, check_delay);
          adc->finishDrvrPin();
        }
      }
    }
  }
  return true;
}

bool OpenStaIncBackend::evaluateTrialLocal(TrialFrame& frame, TimingMetrics& out_metrics) {
  if (!sta_ || !concrete_net_ || !late_scene_ || !rollback_baseline_valid_) return false;
  if (propagated_clock_ || (has_generated_clocks_ && genclk_cache_.any_propagated_genclk)) {
    for (const auto& [nid, snap] : frame.saved_rc) {
      if (propagated_clock_ && isClockNetEffective(nid)) return false;
      if (has_generated_clocks_ && genclk_cache_.valid && genclk_cache_.any_propagated_genclk &&
          nid < net_to_sta_.size() && net_to_sta_[nid] &&
          genclk_cache_.prop_src_nets.count(net_to_sta_[nid]) > 0) {
        return false;
      }
    }
  }
  sta::Graph* graph = sta_->graph();
  sta::GraphDelayCalc* gdc = sta_->graphDelayCalc();
  sta::Search* search = sta_->search();
  sta::Mode* mode = late_scene_->mode();
  sta::Sdc* sdc_late = late_scene_->sdc();
  sta::Scene* early_sc = early_scene_ ? early_scene_ : late_scene_;
  sta::Sdc* sdc_early = early_sc ? early_sc->sdc() : sdc_late;
  if (!graph || !gdc || !search || !mode || !sdc_late || !sdc_early) return false;
  if (!search->requiredsExist() || !search->evalPred()) return false;
  ++frame.eval_count;

  // Snapshot untouched CK->Q delays of any sequential/memory drivers in touched_insts/touched_nets
  // BEFORE sta_->findDelays(-1) or gdc->findDelays(dv) can overwrite them!
  if (!frame.had_structural_mutation || frame.allow_seq_launch_delta) {
    auto snapSeqDrvr = [&](PinId pid) {
      if (pid == kInvalidId || !design_.isPinAlive(pid) || design_.pinIsIoPort(pid)) return;
      if (sta::Vertex* dv = pinVertex(pid)) {
        if (frame.saved_reg_clk_q_delay.find(dv) == frame.saved_reg_clk_q_delay.end()) {
          std::array<std::array<float, 2>, 2> old_d{};
          if (readRegClkQDelay(dv, old_d)) {
            frame.saved_reg_clk_q_delay.emplace(dv, old_d);
          }
        }
      }
    };
    for (InstId iid : frame.touched_insts) {
      if (!design_.isInstAlive(iid)) continue;
      for (PinId pid : design_.instPins(iid)) {
        if (design_.pinDir(pid) == PinDir::kOutput) snapSeqDrvr(pid);
      }
    }
    for (NetId nid : frame.touched_nets) {
      if (!design_.isNetAlive(nid) || isClockNetEffective(nid)) continue;
      snapSeqDrvr(design_.netDriverPin(nid));
    }
  }

  // For structural trials (RepeaterTreeOpt, removeBuffer, applyBufferTree, pinSwap, clone),
  // ensure OpenSTA graph levels, clock network, and constant simulation are current before
  // running local-subgraph DMP-Ceff + forward/backward propagation — avoiding full-chip
  // sta_->updateTiming(false) on speculative topology trials!
  if (frame.had_structural_mutation && frame.structural_preamble_dirty) {
    sta_->ensureLevelized();
    if (!sta_->levelize() || !sta_->levelize()->levelized()) return false;
    mode->clkNetwork()->ensureClkNetwork();
    mode->sim()->ensureConstantsPropagated();
    mode->sdc()->searchPreamble();
    if (early_sc && early_sc->mode() && early_sc->mode() != mode) {
      early_sc->mode()->clkNetwork()->ensureClkNetwork();
      early_sc->mode()->sim()->ensureConstantsPropagated();
      early_sc->mode()->sdc()->searchPreamble();
    }
    sta_->updateGeneratedClks();
    const int cur_max_lv = static_cast<int>(sta_->levelize()->maxLevel());
    if (cur_max_lv > ensured_dcalc_max_level_) {
      sta_->findDelays(static_cast<sta::Level>(-1));
      ensured_dcalc_max_level_ = cur_max_lv;
    }
    frame.structural_preamble_dirty = false;
  } else if (frame.had_structural_mutation) {
    if (!sta_->levelize() || !sta_->levelize()->levelized()) return false;
  }

  const sta::DcalcAPIndex ap_late = late_scene_->dcalcAnalysisPtIndex(sta::MinMax::max());
  const sta::DcalcAPIndex ap_early = early_sc->dcalcAnalysisPtIndex(sta::MinMax::min());

  // 1. Collect local driver vertices (incident nets of touched insts + touched RC/topo nets).
  //    Skip re-running DMP-Ceff / ReduceToPiElmore on huge-fanout (>32-pin) non-owned input nets
  //    whose driver was NOT mutated and whose RC/topology did NOT change.
  auto& scratch = eval_scratch_;
  std::unordered_set<sta::Vertex*> seen_drvr;
  auto& local_drvrs = scratch.local_drvrs;
  local_drvrs.clear();
  local_drvrs.reserve(frame.touched_nets.size() + frame.touched_insts.size() * 2 + 4);
  auto pushDrvr = [&](sta::Vertex* dv) {
    if (dv && seen_drvr.insert(dv).second) local_drvrs.push_back(dv);
  };
  std::unordered_set<NetId> drvr_owned_nets;
  for (InstId iid : frame.touched_insts) {
    if (!design_.isInstAlive(iid)) continue;
    for (PinId pid : design_.instPins(iid)) {
      if (design_.pinDir(pid) == PinDir::kOutput) {
        const NetId onid = design_.pinNet(pid);
        if (onid != kInvalidId) drvr_owned_nets.insert(onid);
        pushDrvr(pinVertex(pid));
      }
    }
  }
  for (NetId nid : frame.touched_nets) {
    if (!design_.isNetAlive(nid) || isClockNetEffective(nid)) continue;
    const bool is_owned = frame.had_structural_mutation || (drvr_owned_nets.count(nid) > 0) ||
                          (frame.saved_rc.count(nid) > 0);
    if (!is_owned && design_.netPins(nid).size() > 32) continue;
    const PinId drv = design_.netDriverPin(nid);
    if (drv != kInvalidId) pushDrvr(pinVertex(drv));
  }
  std::sort(local_drvrs.begin(), local_drvrs.end(),
            [](const sta::Vertex* a, const sta::Vertex* b) {
              return (a->level() != b->level()) ? (a->level() < b->level()) : (a < b);
            });

  auto read4Slews = [&](const sta::Vertex* v) -> std::array<float, 4> {
    return {static_cast<float>(graph->slew(v, sta::RiseFall::rise(), ap_late)),
            static_cast<float>(graph->slew(v, sta::RiseFall::fall(), ap_late)),
            static_cast<float>(graph->slew(v, sta::RiseFall::rise(), ap_early)),
            static_cast<float>(graph->slew(v, sta::RiseFall::fall(), ap_early))};
  };

  // Snapshot slews & arc/wire/check delays of every driver cone BEFORE gdc->findDelays() mutates
  // them so rolled-back non-structural trials (including trials with RC updates and endpoint
  // timing-check updates!) restore sta::Graph in ~1-5us directly without re-running DMP-Ceff!
  const size_t ap_count = graph->slewCount() / sta::RiseFall::index_count;
  frame.saved_vertex_slews.clear();
  frame.saved_edge_delays.clear();
  frame.snapped_phase2_drvr_pins.clear();
  frame.graph_snapshot_valid = false;
  std::unordered_set<sta::Vertex*> snapped_v;
  std::unordered_set<sta::Edge*> snapped_e;
  bool want_snapshot =
      (frame.eval_count == 1u) && !frame.had_structural_mutation &&
      (!frame.fast_equiv_swaps.empty() || !frame.saved_rc.empty());
  const bool want_phase2_struct_snapshot =
      (frame.eval_count == 1u) && frame.had_structural_mutation;
  auto snapVertex = [&](sta::Vertex* v) {
    if (!want_snapshot || !v || !snapped_v.insert(v).second) return;
    SavedVertexSlew sv;
    sv.v = v;
    sv.slews.reserve(2 * ap_count);
    for (sta::DcalcAPIndex ap = 0; ap < static_cast<sta::DcalcAPIndex>(ap_count); ++ap) {
      sv.slews.push_back(graph->slew(v, sta::RiseFall::rise(), ap));
      sv.slews.push_back(graph->slew(v, sta::RiseFall::fall(), ap));
    }
    frame.saved_vertex_slews.push_back(std::move(sv));
  };
  auto snapNonWireEdge = [&](sta::Edge* ie) {
    if (!want_snapshot || !ie || ie->isWire() || !ie->timingArcSet()) return;
    if (!snapped_e.insert(ie).second) return;
    SavedEdgeDelay se;
    se.edge = ie;
    se.is_wire = false;
    const auto& arcs = ie->timingArcSet()->arcs();
    se.delays.assign(arcs.size() * ap_count, 0.0f);
    for (const sta::TimingArc* arc : arcs) {
      const size_t base_i = static_cast<size_t>(arc->index()) * ap_count;
      for (sta::DcalcAPIndex ap = 0; ap < static_cast<sta::DcalcAPIndex>(ap_count); ++ap) {
        if (base_i + ap < se.delays.size()) {
          se.delays[base_i + ap] = graph->arcDelay(ie, arc, ap);
        }
      }
    }
    frame.saved_edge_delays.push_back(std::move(se));
  };
  auto snapDriverCone = [&](sta::Vertex* dv) {
    if (!want_snapshot || !dv) return;
    if (const sta::Pin* dp = dv->pin()) {
      if (sta::Net* snet = concrete_net_->net(dp)) {
        if (sta::PinSet* drvrs = concrete_net_->drivers(snet); drvrs && drvrs->size() > 1) {
          want_snapshot = false;
          return;
        }
      }
    }
    snapVertex(dv);
    {
      sta::VertexInEdgeIterator in_it(dv, graph);
      while (in_it.hasNext()) {
        snapNonWireEdge(in_it.next());
      }
    }
    {
      sta::VertexOutEdgeIterator out_it(dv, graph);
      while (out_it.hasNext()) {
        sta::Edge* oe = out_it.next();
        if (!oe || !oe->isWire()) continue;
        if (sta::Vertex* lv = oe->to(graph)) snapVertex(lv);
        if (!snapped_e.insert(oe).second) continue;
        SavedEdgeDelay se;
        se.edge = oe;
        se.is_wire = true;
        se.delays.reserve(2 * ap_count);
        for (sta::DcalcAPIndex ap = 0; ap < static_cast<sta::DcalcAPIndex>(ap_count); ++ap) {
          se.delays.push_back(graph->wireArcDelay(oe, sta::RiseFall::rise(), ap));
          se.delays.push_back(graph->wireArcDelay(oe, sta::RiseFall::fall(), ap));
        }
        frame.saved_edge_delays.push_back(std::move(se));
      }
    }
  };
  auto snapCheckEdges = [&](sta::Vertex* ep_v) {
    if (!want_snapshot || !ep_v || !ep_v->hasChecks()) return;
    sta::VertexInEdgeIterator in_it(ep_v, graph);
    while (in_it.hasNext()) {
      sta::Edge* ie = in_it.next();
      if (ie && ie->role() && ie->role()->isTimingCheck()) {
        snapNonWireEdge(ie);
      }
    }
  };

  // 2. Run exact OpenSTA DMP-Ceff delay calculation strictly on local_drvrs + 1-hop slew-changed
  //    downstream drivers (avoiding unbounded full-cone findDelays across thousands of gates!)
  std::unordered_set<sta::Vertex*> phase2_set;
  auto& phase2_drvrs = scratch.phase2_drvrs;
  phase2_drvrs.clear();
  std::unordered_set<PinId> slew_changed_ep_set;
  auto& slew_changed_eps = scratch.slew_changed_eps;
  slew_changed_eps.clear();
  auto& pre_load_slews = scratch.pre_load_slews;
  pre_load_slews.clear();
  pre_load_slews.reserve(32);

  for (sta::Vertex* dv : local_drvrs) {
    snapDriverCone(dv);
    pre_load_slews.clear();
    {
      sta::VertexOutEdgeIterator out_it(dv, graph);
      while (out_it.hasNext()) {
        sta::Edge* edge = out_it.next();
        if (edge && edge->isWire()) {
          if (sta::Vertex* lv = edge->to(graph)) {
            pre_load_slews.emplace_back(lv, read4Slews(lv));
          }
        }
      }
    }
    gdc->findDelays(dv);
    // Refresh slew-dependent setup/hold check margins on any slew-changed endpoint D-pin,
    // and propagate 1-hop downstream slew updates on bounded-fanout nets (<= 32 sinks).
    const bool propagate_phase2 = (pre_load_slews.size() <= 32);
    for (const auto& [lv, old_s] : pre_load_slews) {
      const auto cur_s = read4Slews(lv);
      bool slew_changed = false;
      for (int k = 0; k < 4; ++k) {
        if (std::abs(cur_s[k] - old_s[k]) > 0.5e-12f) {
          slew_changed = true;
          break;
        }
      }
      if (!slew_changed) continue;
      if (search->isEndpoint(lv) && lv->pin()) {
        const PinId ep_pid = lookupPinId(lv->pin());
        if (ep_pid != kInvalidId && slew_changed_ep_set.insert(ep_pid).second) {
          slew_changed_eps.push_back(ep_pid);
        }
      }
      if (!propagate_phase2) continue;
      sta::VertexOutEdgeIterator cell_it(lv, graph);
      while (cell_it.hasNext()) {
        sta::Edge* ce = cell_it.next();
        if (!ce || ce->isWire() || ce->role()->isTimingCheck()) continue;
        sta::Vertex* dv2 = ce->to(graph);
        if (!dv2 || seen_drvr.count(dv2) > 0 || phase2_set.count(dv2) > 0) continue;
        size_t dv2_fo = 0;
        sta::VertexOutEdgeIterator fo_it(dv2, graph);
        while (fo_it.hasNext()) {
          if (fo_it.next()->isWire() && ++dv2_fo > 32) break;
        }
        if (dv2_fo <= 32) {
          phase2_set.insert(dv2);
          phase2_drvrs.push_back(dv2);
        }
      }
    }
  }
  std::sort(phase2_drvrs.begin(), phase2_drvrs.end(),
            [](const sta::Vertex* a, const sta::Vertex* b) {
              return (a->level() != b->level()) ? (a->level() < b->level()) : (a < b);
            });
  for (sta::Vertex* dv2 : phase2_drvrs) {
    if (want_snapshot) {
      snapDriverCone(dv2);
    } else if (want_phase2_struct_snapshot && dv2 && dv2->pin()) {
      // Untouched 1-hop downstream drivers keep identical Graph vertices & edges across
      // structural rollback: snapshot their slews/delays so rollback restores in ~1us!
      const PinId dpid = lookupPinId(dv2->pin());
      bool safe_snap = (dpid != kInvalidId && dpid < frame.orig_pin_slots &&
                        design_.isPinAlive(dpid) && !design_.pinIsIoPort(dpid));
      if (safe_snap) {
        const InstId iid = design_.pinInst(dpid);
        const NetId onid = design_.pinNet(dpid);
        if (iid == kInvalidId || iid >= frame.orig_inst_slots || !design_.isInstAlive(iid) ||
            frame.touched_insts.count(iid) > 0 || onid == kInvalidId ||
            onid >= frame.orig_net_slots || !design_.isNetAlive(onid) ||
            frame.touched_nets.count(onid) > 0 || frame.saved_rc.count(onid) > 0) {
          safe_snap = false;
        }
        if (safe_snap) {
          if (sta::Net* snet = concrete_net_->net(dv2->pin())) {
            if (sta::PinSet* drvrs = concrete_net_->drivers(snet); drvrs && drvrs->size() > 1) {
              safe_snap = false;
            }
          }
        }
        if (safe_snap) {
          for (PinId lpid : design_.netPins(onid)) {
            if (lpid >= frame.orig_pin_slots || !design_.isPinAlive(lpid)) {
              safe_snap = false;
              break;
            }
            if (!design_.pinIsIoPort(lpid)) {
              const InstId liid = design_.pinInst(lpid);
              if (liid == kInvalidId || liid >= frame.orig_inst_slots ||
                  frame.touched_insts.count(liid) > 0) {
                safe_snap = false;
                break;
              }
            }
          }
        }
      }
      if (safe_snap) {
        want_snapshot = true;
        snapDriverCone(dv2);
        if (want_snapshot) {
          frame.snapped_phase2_drvr_pins.insert(dpid);
        }
        want_snapshot = false;
      }
    }
    gdc->findDelays(dv2);
  }
  frame.graph_snapshot_valid = want_snapshot;

  auto& all_dcalc_drvrs = scratch.all_dcalc_drvrs;
  all_dcalc_drvrs.clear();
  all_dcalc_drvrs.reserve(local_drvrs.size() + phase2_drvrs.size());
  all_dcalc_drvrs.insert(all_dcalc_drvrs.end(), local_drvrs.begin(), local_drvrs.end());
  all_dcalc_drvrs.insert(all_dcalc_drvrs.end(), phase2_drvrs.begin(), phase2_drvrs.end());
  std::sort(all_dcalc_drvrs.begin(), all_dcalc_drvrs.end(),
            [](const sta::Vertex* a, const sta::Vertex* b) {
              return (a->level() != b->level()) ? (a->level() < b->level()) : (a < b);
            });
  frame.dcalc_drvr_pins.clear();
  frame.dcalc_drvr_pins.reserve(all_dcalc_drvrs.size());
  for (sta::Vertex* dv : all_dcalc_drvrs) {
    if (dv && dv->pin()) {
      const PinId dpid = lookupPinId(dv->pin());
      if (dpid != kInvalidId) frame.dcalc_drvr_pins.push_back(dpid);
    }
  }

  // Handle sequential master swaps AND slew-changed endpoint D-pins: recompute ONLY the touched
  // endpoint's incoming timing-check edges & seed exact endpoint required in O(1), avoiding
  // full-graph sta_->findDelays(-1)!
  frame.seq_check_endpoint_pins.clear();
  for (PinId ep_pid : slew_changed_eps) {
    if (sta::Vertex* lv = pinVertex(ep_pid)) {
      snapCheckEdges(lv);
      if (!recomputeVertexCheckEdgeDelays(lv)) return false;
      frame.seq_check_endpoint_pins.push_back(ep_pid);
    }
  }
  for (InstId iid : frame.touched_insts) {
    if (!design_.isInstAlive(iid)) continue;
    if (!isMasterSequential(design_.instMaster(iid))) continue;
    for (PinId pid : design_.instPins(iid)) {
      if (design_.pinDir(pid) != PinDir::kInput) continue;
      const NetId nid = design_.pinNet(pid);
      if (nid != kInvalidId && isClockNetEffective(nid)) continue;
      sta::Vertex* lv = pinVertex(pid);
      if (lv && search->isEndpoint(lv) && slew_changed_ep_set.insert(pid).second) {
        snapCheckEdges(lv);
        if (!recomputeVertexCheckEdgeDelays(lv)) return false;
        frame.seq_check_endpoint_pins.push_back(pid);
      }
    }
  }
  if (!frame.seq_check_endpoint_pins.empty()) {
    for (PinId ep_pid : frame.seq_check_endpoint_pins) {
      if (sta::Vertex* ep_v = pinVertex(ep_pid)) {
        search->seedRequired(ep_v);
      }
    }
  }
  frame.graph_snapshot_valid = want_snapshot;

  // 3. Assemble local_verts (all touched inst pins + local_drvrs + phase2_drvrs + bounded loads)
  const size_t max_local_fanout = frame.had_structural_mutation ? 512u : 64u;
  std::unordered_set<sta::Vertex*> local_set;
  auto& local_verts = scratch.local_verts;
  local_verts.clear();
  local_verts.reserve(all_dcalc_drvrs.size() * 6 + 16);
  auto pushLocalV = [&](sta::Vertex* v) {
    if (v && local_set.insert(v).second) local_verts.push_back(v);
  };
  for (InstId iid : frame.touched_insts) {
    if (!design_.isInstAlive(iid)) continue;
    for (PinId pid : design_.instPins(iid)) {
      const NetId nid = design_.pinNet(pid);
      if (nid != kInvalidId && isClockNetEffective(nid) && design_.pinDir(pid) != PinDir::kOutput) {
        continue;
      }
      pushLocalV(pinVertex(pid));
    }
  }
  for (sta::Vertex* dv : all_dcalc_drvrs) {
    pushLocalV(dv);
    size_t fanout = 0;
    {
      sta::VertexOutEdgeIterator cnt_it(dv, graph);
      while (cnt_it.hasNext()) {
        if (cnt_it.next()->isWire() && ++fanout > max_local_fanout) break;
      }
    }
    if (fanout <= max_local_fanout) {
      sta::VertexOutEdgeIterator out_it(dv, graph);
      while (out_it.hasNext()) {
        sta::Edge* edge = out_it.next();
        if (edge && edge->isWire()) pushLocalV(edge->to(graph));
      }
    }
  }
  std::sort(local_verts.begin(), local_verts.end(),
            [](const sta::Vertex* a, const sta::Vertex* b) {
              return (a->level() != b->level()) ? (a->level() < b->level()) : (a < b);
            });

  const size_t n_lv = local_verts.size();
  std::unordered_map<sta::Vertex*, size_t> v_to_idx;
  v_to_idx.reserve(n_lv * 2 + 8);
  for (size_t i = 0; i < n_lv; ++i) v_to_idx[local_verts[i]] = i;

  using CornerRf = std::array<std::array<float, 2>, 2>;  // [0=late,1=early][0=R,1=F]
  auto& base_arr = scratch.base_arr;
  auto& base_req = scratch.base_req;
  auto& new_arr = scratch.new_arr;
  auto& new_req = scratch.new_req;
  base_arr.resize(n_lv);
  base_req.resize(n_lv);
  new_arr.resize(n_lv);
  new_req.resize(n_lv);
  std::unordered_map<sta::Vertex*, CornerRf> ext_entry_arr;

  auto getExtEntryArr = [&](sta::Vertex* u) -> const CornerRf& {
    auto it = ext_entry_arr.find(u);
    if (it != ext_entry_arr.end()) return it->second;
    CornerRf a{};
    readSearchVertexArrivals(u, CornerMode::kLate, a[0][0], a[0][1]);
    readSearchVertexArrivals(u, CornerMode::kEarly, a[1][0], a[1][1]);
    return ext_entry_arr.emplace(u, a).first->second;
  };

  // 4. Read baseline arrivals/requireds & propagate exact local forward arrivals
  auto trySeqLaunchDelta = [&](sta::Vertex* v, CornerRf& out_delta) -> bool {
    if (frame.had_structural_mutation && !frame.allow_seq_launch_delta) return false;
    auto it = frame.saved_reg_clk_q_delay.find(v);
    if (it == frame.saved_reg_clk_q_delay.end()) return false;
    CornerRf cur_d{};
    if (!readRegClkQDelay(v, cur_d)) return false;
    const CornerRf& old_d = it->second;
    for (int c = 0; c < 2; ++c) {
      for (int r = 0; r < 2; ++r) {
        if (std::isfinite(cur_d[c][r]) && std::isfinite(old_d[c][r])) {
          out_delta[c][r] = cur_d[c][r] - old_d[c][r];
        } else {
          out_delta[c][r] = 0.0f;
        }
      }
    }
    return true;
  };
  const sta::EvalPred* eval_pred = search->evalPred();
  auto traversable = [&](sta::Vertex* from, sta::Edge* edge, sta::Vertex* to, sta::Mode* m) {
    return eval_pred->searchFrom(from, m) && eval_pred->searchThru(edge, m) &&
           eval_pred->searchTo(to, m);
  };
  bool any_envelope_mismatch = false;
  bool any_single_seq_delta = false;
  float min_single_early_delta = 0.0f;
  for (size_t i = 0; i < n_lv; ++i) {
    sta::Vertex* v = local_verts[i];
    // Single-pass fused VertexPathIterator reading arrivals, requireds, and worst-path slack
    // for both corners & both transitions (replaces 8 separate path iterations per vertex!).
    base_arr[i] = {{{kNegInf, kNegInf}, {kPosInf, kPosInf}}};
    base_req[i] = {{{kPosInf, kPosInf}, {kNegInf, kNegInf}}};
    std::array<std::array<float, 2>, 2> worst_slk = {{{kPosInf, kPosInf}, {kPosInf, kPosInf}}};
    const bool check_env = !v->isRegClk();
    const bool allow_clk_late =
        v->isRegClk() || (v->pin() && late_scene_ && sta_->isClock(v->pin(), late_scene_->mode()));
    const bool allow_clk_early =
        v->isRegClk() || (v->pin() && early_sc && sta_->isClock(v->pin(), early_sc->mode()));
    {
      sta::VertexPathIterator pit(v, sta_.get());
      while (pit.hasNext()) {
        const sta::Path* p = pit.next();
        const sta::Scene* psc = p->scene(sta_.get());
        const sta::MinMax* pmm = p->minMax(sta_.get());
        int c = -1;
        if (pmm == sta::MinMax::max() && psc == late_scene_) {
          c = 0;
        } else if (pmm == sta::MinMax::min() && psc == early_sc) {
          c = 1;
        } else {
          continue;
        }
        const int r = (p->transition(sta_.get()) == sta::RiseFall::rise()) ? 0 : 1;
        const bool is_late = (c == 0);
        const bool allow_clk = is_late ? allow_clk_late : allow_clk_early;
        if (allow_clk || !p->isClock(sta_.get())) {
          const float pa = static_cast<float>(p->arrival());
          if (isStaFinite(pa)) {
            base_arr[i][c][r] =
                is_late ? std::max(base_arr[i][c][r], pa) : std::min(base_arr[i][c][r], pa);
          }
        }
        const float pr = static_cast<float>(p->required());
        if (isStaFinite(pr)) {
          base_req[i][c][r] =
              is_late ? std::min(base_req[i][c][r], pr) : std::max(base_req[i][c][r], pr);
        }
        if (check_env) {
          const float ps = static_cast<float>(p->slack(sta_.get()));
          if (isStaFinite(ps) && ps < worst_slk[c][r]) {
            worst_slk[c][r] = ps;
          }
        }
      }
    }

    // Check if the single-envelope model is exact at v; if multiple clock/exception tags or CRPR
    // make separate extrema diverge from worstVertexTiming, switch to exact per-tag local propagation.
    if (check_env) {
      for (int c = 0; c < 2; ++c) {
        const bool is_late = (c == 0);
        for (int r = 0; r < 2; ++r) {
          const float arr = base_arr[i][c][r];
          const float req = base_req[i][c][r];
          if (!isStaFinite(arr) || !isStaFinite(req)) continue;
          const float envelope = is_late ? (req - arr) : (arr - req);
          const float ws = worst_slk[c][r];
          if (!isStaFinite(ws) || std::abs(ws - envelope) > 1e-15f) {
            any_envelope_mismatch = true;
            break;
          }
        }
        if (any_envelope_mismatch) break;
      }
    }
    if (any_envelope_mismatch) break;
    const sta::Pin* vpin = v->pin();
    if (sdc_late != sdc_early &&
        (sdc_late->hasInputDelay(vpin) != sdc_early->hasInputDelay(vpin) ||
         sdc_late->isLeafPinClock(vpin) != sdc_early->isLeafPinClock(vpin))) return false;
    if (v->isRoot() || concrete_net_->isTopLevelPort(vpin) || sdc_late->hasInputDelay(vpin) ||
        sdc_late->isLeafPinClock(vpin) || v->isRegClk()) {
      new_arr[i] = base_arr[i];
      continue;
    }

    CornerRf cur = {{{kNegInf, kNegInf}, {kPosInf, kPosInf}}};
    bool any_in = false;
    CornerRf seq_delta{};
    if (trySeqLaunchDelta(v, seq_delta)) {
      any_single_seq_delta = true;
      min_single_early_delta =
          std::min({min_single_early_delta, seq_delta[1][0], seq_delta[1][1]});
      for (int c = 0; c < 2; ++c) {
        for (int r = 0; r < 2; ++r) {
          new_arr[i][c][r] = std::isfinite(base_arr[i][c][r])
                                 ? (base_arr[i][c][r] + seq_delta[c][r])
                                 : base_arr[i][c][r];
        }
      }
      continue;
    }
    sta::VertexInEdgeIterator in_it(v, graph);
    while (in_it.hasNext()) {
      sta::Edge* edge = in_it.next();
      const sta::TimingRole* role = edge->role();
      if (!role || role->isTimingCheck()) continue;
      sta::Vertex* from_v = edge->from(graph);
      if (!from_v) continue;
      const bool active = traversable(from_v, edge, v, mode);
      if (mode != early_sc->mode() && active != traversable(from_v, edge, v, early_sc->mode())) {
        return false;
      }
      if (!active) continue;
      const bool is_reg_clk = (role->genericRole() == sta::TimingRole::regClkToQ());
      if (!role->isWire() && role != sta::TimingRole::combinational() && !is_reg_clk) {
        return false;  // Bail out to full OpenSTA for latches/macros/special timing roles
      }
      if (is_reg_clk) {
        // Recomputing a sequential launch after rewiring requires OpenSTA's
        // clock path tags. The local rise/fall envelope can pick an unrelated
        // clock arrival at CK and propagate it to Q as data.
        if (frame.had_structural_mutation) {
          frame.requires_full_timing = true;
          return false;
        }
        const sta::LibertyPort* lp = concrete_net_->libertyPort(from_v->pin());
        if (!lp || !lp->libertyCell() || lp->libertyCell()->isMacro()) return false;
      }
      const sta::TimingArcSet* aset = edge->timingArcSet();
      if (!aset) continue;

      auto fit = v_to_idx.find(from_v);
      const CornerRf& fa = (fit != v_to_idx.end()) ? new_arr[fit->second] : getExtEntryArr(from_v);
      if (fit != v_to_idx.end() && fit->second >= i) return false;  // Non-topological cycle

      for (const sta::TimingArc* arc : aset->arcs()) {
        if (!arc || !arc->fromEdge() || !arc->toEdge()) continue;
        const sta::RiseFall* frf = arc->fromEdge()->asRiseFall();
        const sta::RiseFall* trf = arc->toEdge()->asRiseFall();
        if (!frf || !trf) continue;
        const int fi = frf->index();
        const int ti = trf->index();
        if (std::isfinite(fa[0][fi])) {
          const float dm = static_cast<float>(search->deratedDelay(
              from_v, arc, edge, /*is_clk=*/false, sta::MinMax::max(), ap_late, sdc_late));
          if (isStaFinite(dm)) {
            cur[0][ti] = std::max(cur[0][ti], fa[0][fi] + dm);
            any_in = true;
          }
        }
        if (std::isfinite(fa[1][fi])) {
          const float dm = static_cast<float>(search->deratedDelay(
              from_v, arc, edge, /*is_clk=*/false, sta::MinMax::min(), ap_early, sdc_early));
          if (isStaFinite(dm)) {
            cur[1][ti] = std::min(cur[1][ti], fa[1][fi] + dm);
            any_in = true;
          }
        }
      }
    }
    new_arr[i] = any_in ? cur : base_arr[i];
  }

  // 4b. Exact per-(ClockEdge, ExceptionStateSet) local subgraph propagation using reusable flat
  //     scratch buffers (zero per-trial 2D heap allocations!). Keys intentionally group by
  //     (ClockEdge, ExceptionStateSet) rather than individual ClkInfo* because OpenSTA's
  //     pruneCrprArrivals() prunes dominated short-path ClkInfo tags at fanin merge vertices;
  //     splitting by ClkInfo* would leave pruned short branches with +INF required time at exits.
  if (any_envelope_mismatch) {
    auto statesEqual = [](const sta::ExceptionStateSet* a,
                          const sta::ExceptionStateSet* b) -> bool {
      const bool empty_a = (!a || a->empty());
      const bool empty_b = (!b || b->empty());
      if (empty_a && empty_b) return true;
      if (empty_a != empty_b || a->size() != b->size()) return false;
      auto it1 = a->begin();
      auto it2 = b->begin();
      while (it1 != a->end()) {
        if (*it1 != *it2 && sta::exceptionStateCmp(*it1, *it2) != 0) return false;
        ++it1;
        ++it2;
      }
      return true;
    };

    // Validate local edges & collect external entry vertices and flat CSR topology once.
    auto& is_start = scratch.is_start;
    auto& is_seq_delta = scratch.is_seq_delta;
    auto& seq_deltas = scratch.seq_deltas;
    auto& is_exit_t = scratch.is_exit_t;
    auto& in_edge_off = scratch.in_edge_off;
    auto& in_edges_flat = scratch.in_edges_flat;
    auto& out_edge_off = scratch.out_edge_off;
    auto& out_edges_flat = scratch.out_edges_flat;
    auto& ext_entry_idx = scratch.ext_entry_idx;
    auto& ext_entries = scratch.ext_entries;

    is_start.assign(n_lv, 0);
    is_seq_delta.assign(n_lv, 0);
    seq_deltas.resize(n_lv);
    is_exit_t.assign(n_lv, 0);
    in_edge_off.clear();
    in_edge_off.reserve(n_lv + 1);
    in_edges_flat.clear();
    out_edge_off.clear();
    out_edge_off.reserve(n_lv + 1);
    out_edges_flat.clear();
    ext_entry_idx.clear();
    ext_entries.clear();

    for (size_t i = 0; i < n_lv; ++i) {
      in_edge_off.push_back(in_edges_flat.size());
      out_edge_off.push_back(out_edges_flat.size());
      sta::Vertex* v = local_verts[i];
      const sta::Pin* vpin = v->pin();
      if (sdc_late != sdc_early &&
          (sdc_late->hasInputDelay(vpin) != sdc_early->hasInputDelay(vpin) ||
           sdc_late->isLeafPinClock(vpin) != sdc_early->isLeafPinClock(vpin))) {
        return false;
      }
      if (v->isRoot() || concrete_net_->isTopLevelPort(vpin) || sdc_late->hasInputDelay(vpin) ||
          sdc_late->isLeafPinClock(vpin) || v->isRegClk()) {
        is_start[i] = 1;
      } else if (trySeqLaunchDelta(v, seq_deltas[i])) {
        is_seq_delta[i] = 1;
        is_start[i] = 1;
      } else {
        sta::VertexInEdgeIterator in_it(v, graph);
        while (in_it.hasNext()) {
          sta::Edge* edge = in_it.next();
          const sta::TimingRole* role = edge->role();
          if (!role || role->isTimingCheck()) continue;
          sta::Vertex* from_v = edge->from(graph);
          if (!from_v) continue;
          const bool active = traversable(from_v, edge, v, mode);
          if (mode != early_sc->mode() && active != traversable(from_v, edge, v, early_sc->mode())) {
            return false;
          }
          if (!active) continue;
          const bool is_reg_clk = (role->genericRole() == sta::TimingRole::regClkToQ());
          if (!role->isWire() && role != sta::TimingRole::combinational() && !is_reg_clk) {
            return false;
          }
          if (is_reg_clk) {
            if (frame.had_structural_mutation) {
              frame.requires_full_timing = true;
              return false;
            }
            const sta::LibertyPort* lp = concrete_net_->libertyPort(from_v->pin());
            if (!lp || !lp->libertyCell() || lp->libertyCell()->isMacro()) return false;
          }
          if (!edge->timingArcSet()) continue;
          auto fit = v_to_idx.find(from_v);
          int fidx = -1;
          if (fit != v_to_idx.end()) {
            if (fit->second >= i) return false;
            fidx = static_cast<int>(fit->second);
          } else {
            auto [eit, inserted] =
                ext_entry_idx.emplace(from_v, static_cast<int>(ext_entries.size()));
            if (inserted) ext_entries.push_back(from_v);
            fidx = -1 - eit->second;
          }
          in_edges_flat.push_back({from_v, edge, fidx});
        }
      }

      bool has_ext_out = search->isEndpoint(v);
      sta::VertexOutEdgeIterator out_it(v, graph);
      while (out_it.hasNext()) {
        sta::Edge* edge = out_it.next();
        const sta::TimingRole* role = edge->role();
        if (!role || role->isTimingCheck()) continue;
        sta::Vertex* to_v = edge->to(graph);
        if (!to_v) continue;
        const bool active = traversable(v, edge, to_v, mode);
        if (mode != early_sc->mode() && active != traversable(v, edge, to_v, early_sc->mode())) {
          return false;
        }
        if (!active) continue;
        auto tit = v_to_idx.find(to_v);
        if (tit == v_to_idx.end()) {
          has_ext_out = true;
        } else if (tit->second > i) {
          if (edge->timingArcSet()) out_edges_flat.push_back({edge, tit->second});
        }
      }
      if (has_ext_out) is_exit_t[i] = 1;
    }
    in_edge_off.push_back(in_edges_flat.size());
    out_edge_off.push_back(out_edges_flat.size());

    auto& keys = scratch.keys;
    constexpr size_t kMaxLocalKeys = 24;
    keys[0].clear();
    keys[1].clear();
    auto keysEqual = [&](const LocalTagKey& a, const LocalTagKey& b) -> bool {
      if (a.clk_edge != b.clk_edge || a.is_segment_start != b.is_segment_start ||
          a.is_gen_clk_src != b.is_gen_clk_src) {
        return false;
      }
      if (a.rep == b.rep) return true;
      return statesEqual(a.rep ? a.rep->states() : nullptr,
                         b.rep ? b.rep->states() : nullptr);
    };
    auto findOrAddKey = [&](int c, const sta::Tag* tag) -> int {
      const LocalTagKey key{tag, tag->clkEdge(), tag->isSegmentStart(), tag->isGenClkSrcPath()};
      auto& vec = keys[c];
      for (size_t idx = 0; idx < vec.size(); ++idx) {
        if (keysEqual(vec[idx], key)) return static_cast<int>(idx);
      }
      if (vec.size() >= kMaxLocalKeys) return -1;
      vec.push_back(key);
      return static_cast<int>(vec.size() - 1);
    };
    auto collectFromV = [&](sta::Vertex* v) -> bool {
      const bool allow_clk_late =
          v->isRegClk() ||
          (v->pin() && late_scene_ && sta_->isClock(v->pin(), late_scene_->mode()));
      const bool allow_clk_early =
          v->isRegClk() ||
          (v->pin() && early_sc && sta_->isClock(v->pin(), early_sc->mode()));
      sta::VertexPathIterator pit(v, sta_.get());
      while (pit.hasNext()) {
        const sta::Path* p = pit.next();
        const sta::Scene* psc = p->scene(sta_.get());
        const sta::MinMax* pmm = p->minMax(sta_.get());
        int c = -1;
        if (pmm == sta::MinMax::max() && psc == late_scene_) {
          c = 0;
        } else if (pmm == sta::MinMax::min() && psc == early_sc) {
          c = 1;
        } else {
          continue;
        }
        const bool allow_clk = (c == 0) ? allow_clk_late : allow_clk_early;
        if (!allow_clk && p->isClock(sta_.get())) continue;
        const sta::Tag* tag = p->tag(sta_.get());
        if (!tag) continue;
        if (findOrAddKey(c, tag) < 0) return false;
      }
      return true;
    };
    for (sta::Vertex* v : local_verts) {
      if (!collectFromV(v)) return false;
    }
    for (sta::Vertex* u : ext_entries) {
      if (!collectFromV(u)) return false;
    }

    auto findKeyIdx = [&](int c, const sta::Tag* tag) -> int {
      const auto& vec = keys[c];
      const sta::ClockEdge* ce = tag->clkEdge();
      const bool seg = tag->isSegmentStart();
      const bool gen = tag->isGenClkSrcPath();
      for (size_t idx = 0; idx < vec.size(); ++idx) {
        const auto& k = vec[idx];
        if (k.clk_edge != ce || k.is_segment_start != seg || k.is_gen_clk_src != gen) continue;
        if (k.rep == tag ||
            statesEqual(k.rep ? k.rep->states() : nullptr, tag->states())) {
          return static_cast<int>(idx);
        }
      }
      return -1;
    };

    const size_t n_ext = ext_entries.size();
    auto& k_base_arr = scratch.k_base_arr;
    auto& k_base_req = scratch.k_base_req;
    auto& k_new_arr = scratch.k_new_arr;
    auto& k_new_req = scratch.k_new_req;
    auto& k_bias = scratch.k_bias;
    auto& k_base_slk = scratch.k_base_slk;
    auto& ext_k_arr = scratch.ext_k_arr;

    for (int c = 0; c < 2; ++c) {
      const bool is_late = (c == 0);
      const size_t K = keys[c].size();
      const float arr_init = is_late ? kNegInf : kPosInf;
      const float req_init = is_late ? kPosInf : kNegInf;
      k_base_arr[c].assign(K * n_lv, {{arr_init, arr_init}});
      k_base_req[c].assign(K * n_lv, {{req_init, req_init}});
      k_new_arr[c].assign(K * n_lv, {{arr_init, arr_init}});
      k_new_req[c].assign(K * n_lv, {{req_init, req_init}});
      k_bias[c].assign(K * n_lv, {{0.0f, 0.0f}});
      k_base_slk[c].assign(K * n_lv, {{kPosInf, kPosInf}});
      ext_k_arr[c].assign(K * n_ext, {{arr_init, arr_init}});
    }

    // Single-pass fused read of external entry arrivals across both corners
    for (size_t ei = 0; ei < n_ext; ++ei) {
      sta::Vertex* u = ext_entries[ei];
      const bool allow_clk_late =
          u->isRegClk() ||
          (u->pin() && late_scene_ && sta_->isClock(u->pin(), late_scene_->mode()));
      const bool allow_clk_early =
          u->isRegClk() ||
          (u->pin() && early_sc && sta_->isClock(u->pin(), early_sc->mode()));
      sta::VertexPathIterator pit(u, sta_.get());
      while (pit.hasNext()) {
        const sta::Path* p = pit.next();
        const sta::Scene* psc = p->scene(sta_.get());
        const sta::MinMax* pmm = p->minMax(sta_.get());
        int c = -1;
        if (pmm == sta::MinMax::max() && psc == late_scene_) {
          c = 0;
        } else if (pmm == sta::MinMax::min() && psc == early_sc) {
          c = 1;
        } else {
          continue;
        }
        const bool is_late = (c == 0);
        const bool allow_clk = is_late ? allow_clk_late : allow_clk_early;
        if (!allow_clk && p->isClock(sta_.get())) continue;
        const sta::Tag* tag = p->tag(sta_.get());
        if (!tag) continue;
        const int ki = findKeyIdx(c, tag);
        if (ki < 0) continue;
        const float pf = static_cast<float>(p->arrival());
        if (!isStaFinite(pf)) continue;
        const int r = (p->transition(sta_.get()) == sta::RiseFall::rise()) ? 0 : 1;
        float& slot = ext_k_arr[c][static_cast<size_t>(ki) * n_ext + ei].rf[r];
        slot = is_late ? std::max(slot, pf) : std::min(slot, pf);
      }
    }

    // Single-pass fused read of local vertex baseline arrivals, requireds, and worst-path slacks
    for (size_t i = 0; i < n_lv; ++i) {
      sta::Vertex* v = local_verts[i];
      const bool allow_clk_late =
          v->isRegClk() ||
          (v->pin() && late_scene_ && sta_->isClock(v->pin(), late_scene_->mode()));
      const bool allow_clk_early =
          v->isRegClk() ||
          (v->pin() && early_sc && sta_->isClock(v->pin(), early_sc->mode()));
      sta::VertexPathIterator pit(v, sta_.get());
      while (pit.hasNext()) {
        const sta::Path* p = pit.next();
        const sta::Scene* psc = p->scene(sta_.get());
        const sta::MinMax* pmm = p->minMax(sta_.get());
        int c = -1;
        if (pmm == sta::MinMax::max() && psc == late_scene_) {
          c = 0;
        } else if (pmm == sta::MinMax::min() && psc == early_sc) {
          c = 1;
        } else {
          continue;
        }
        const bool is_late = (c == 0);
        const bool allow_clk = is_late ? allow_clk_late : allow_clk_early;
        if (!allow_clk && p->isClock(sta_.get())) continue;
        const sta::Tag* tag = p->tag(sta_.get());
        if (!tag) continue;
        const int ki = findKeyIdx(c, tag);
        if (ki < 0) continue;
        const int r = (p->transition(sta_.get()) == sta::RiseFall::rise()) ? 0 : 1;
        const size_t idx = static_cast<size_t>(ki) * n_lv + i;
        const float pa = static_cast<float>(p->arrival());
        if (isStaFinite(pa)) {
          float& a_slot = k_base_arr[c][idx].rf[r];
          a_slot = is_late ? std::max(a_slot, pa) : std::min(a_slot, pa);
        }
        const float pr = static_cast<float>(p->required());
        if (isStaFinite(pr)) {
          float& r_slot = k_base_req[c][idx].rf[r];
          r_slot = is_late ? std::min(r_slot, pr) : std::max(r_slot, pr);
        }
        const float ps = static_cast<float>(p->slack(sta_.get()));
        if (isStaFinite(ps) && ps < k_base_slk[c][idx].rf[r]) {
          k_base_slk[c][idx].rf[r] = ps;
        }
      }
    }

    for (int c = 0; c < 2; ++c) {
      const bool is_late = (c == 0);
      const CornerMode cm = is_late ? CornerMode::kLate : CornerMode::kEarly;
      const sta::MinMax* target_mm = toStaMinMax(cm);
      const sta::DcalcAPIndex ap = is_late ? ap_late : ap_early;
      const sta::Sdc* sdc_c = is_late ? sdc_late : sdc_early;
      const size_t K = keys[c].size();
      const float arr_init = is_late ? kNegInf : kPosInf;
      const float req_init = is_late ? kPosInf : kNegInf;

      for (size_t i = 0; i < n_lv; ++i) {
        if (local_verts[i]->isRegClk()) continue;
        for (size_t ki = 0; ki < K; ++ki) {
          const size_t idx = ki * n_lv + i;
          for (int r = 0; r < 2; ++r) {
            const float a = k_base_arr[c][idx].rf[r];
            const float rq = k_base_req[c][idx].rf[r];
            if (!std::isfinite(a) || !std::isfinite(rq)) continue;
            const float env = is_late ? (rq - a) : (a - rq);
            const float ws = k_base_slk[c][idx].rf[r];
            if (!std::isfinite(ws)) return false;
            const float bias = ws - env;
            if (std::abs(bias) > 150e-12f) return false;
            k_bias[c][idx].rf[r] = bias;
          }
        }
      }

      // Guard against -through exceptions originating strictly inside local_verts
      for (size_t i = 0; i < n_lv; ++i) {
        if (is_start[i]) continue;
        const size_t ie_beg = in_edge_off[i];
        const size_t ie_end = in_edge_off[i + 1];
        for (size_t ki = 0; ki < K; ++ki) {
          const sta::ExceptionStateSet* st = keys[c][ki].rep ? keys[c][ki].rep->states() : nullptr;
          if (!st || st->empty()) continue;
          bool has_thru_exc = false;
          for (const sta::ExceptionState* es : *st) {
            if (es && es->exception() && es->exception()->thrus() &&
                !es->exception()->thrus()->empty()) {
              has_thru_exc = true;
              break;
            }
          }
          if (!has_thru_exc) continue;
          const size_t idx = ki * n_lv + i;
          const bool has_v = std::isfinite(k_base_arr[c][idx].rf[0]) ||
                             std::isfinite(k_base_arr[c][idx].rf[1]);
          if (!has_v) continue;
          bool any_fanin_has = false;
          for (size_t e = ie_beg; e < ie_end; ++e) {
            const auto& ie = in_edges_flat[e];
            const RfPair& fa =
                (ie.from_idx >= 0)
                    ? k_base_arr[c][ki * n_lv + static_cast<size_t>(ie.from_idx)]
                    : ext_k_arr[c][ki * n_ext + static_cast<size_t>(-1 - ie.from_idx)];
            if (std::isfinite(fa.rf[0]) || std::isfinite(fa.rf[1])) {
              any_fanin_has = true;
              break;
            }
          }
          if (!any_fanin_has) return false;
        }
      }

      // Forward propagation per key
      for (size_t ki = 0; ki < K; ++ki) {
        const size_t k_lv_off = ki * n_lv;
        const size_t k_ext_off = ki * n_ext;
        for (size_t i = 0; i < n_lv; ++i) {
          const size_t idx = k_lv_off + i;
          if (is_seq_delta[i]) {
            for (int r = 0; r < 2; ++r) {
              const float ba = k_base_arr[c][idx].rf[r];
              k_new_arr[c][idx].rf[r] =
                  std::isfinite(ba) ? (ba + seq_deltas[i][c][r]) : ba;
            }
            continue;
          }
          if (is_start[i]) {
            k_new_arr[c][idx] = k_base_arr[c][idx];
            continue;
          }
          RfPair cur = {{arr_init, arr_init}};
          bool any_in = false;
          const size_t ie_beg = in_edge_off[i];
          const size_t ie_end = in_edge_off[i + 1];
          for (size_t e = ie_beg; e < ie_end; ++e) {
            const auto& ie = in_edges_flat[e];
            const RfPair& fa =
                (ie.from_idx >= 0)
                    ? k_new_arr[c][k_lv_off + static_cast<size_t>(ie.from_idx)]
                    : ext_k_arr[c][k_ext_off + static_cast<size_t>(-1 - ie.from_idx)];
            const sta::TimingArcSet* aset = ie.edge->timingArcSet();
            for (const sta::TimingArc* arc : aset->arcs()) {
              if (!arc || !arc->fromEdge() || !arc->toEdge()) continue;
              const sta::RiseFall* frf = arc->fromEdge()->asRiseFall();
              const sta::RiseFall* trf = arc->toEdge()->asRiseFall();
              if (!frf || !trf) continue;
              const int fi = frf->index();
              const int ti = trf->index();
              if (!std::isfinite(fa.rf[fi])) continue;
              const float dm = static_cast<float>(search->deratedDelay(
                  ie.from_v, arc, ie.edge, /*is_clk=*/false, target_mm, ap, sdc_c));
              if (!isStaFinite(dm)) continue;
              cur.rf[ti] = is_late ? std::max(cur.rf[ti], fa.rf[fi] + dm)
                                   : std::min(cur.rf[ti], fa.rf[fi] + dm);
              any_in = true;
            }
          }
          k_new_arr[c][idx] = any_in ? cur : k_base_arr[c][idx];
        }

        // Backward propagation per key
        for (size_t rev = n_lv; rev-- > 0;) {
          sta::Vertex* v = local_verts[rev];
          const size_t idx = k_lv_off + rev;
          if (is_exit_t[rev] && frame.had_structural_mutation && c == 0 && ki == 0) {
            bool any_key_req = false;
            for (size_t kj = 0; kj < K; ++kj) {
              const size_t jidx = kj * n_lv + rev;
              if (std::isfinite(k_base_req[0][jidx].rf[0]) ||
                  std::isfinite(k_base_req[0][jidx].rf[1])) {
                any_key_req = true;
                break;
              }
            }
            if (!any_key_req) {
              const PinId pid = lookupPinId(v->pin());
              if (pid != kInvalidId && pid >= frame.orig_pin_slots) return false;
            }
          }
          RfPair rq = is_exit_t[rev] ? k_base_req[c][idx] : RfPair{{req_init, req_init}};
          const size_t oe_beg = out_edge_off[rev];
          const size_t oe_end = out_edge_off[rev + 1];
          for (size_t e = oe_beg; e < oe_end; ++e) {
            const auto& oe = out_edges_flat[e];
            const RfPair& tr = k_new_req[c][k_lv_off + oe.to_idx];
            const sta::TimingArcSet* aset = oe.edge->timingArcSet();
            for (const sta::TimingArc* arc : aset->arcs()) {
              if (!arc || !arc->fromEdge() || !arc->toEdge()) continue;
              const sta::RiseFall* frf = arc->fromEdge()->asRiseFall();
              const sta::RiseFall* trf = arc->toEdge()->asRiseFall();
              if (!frf || !trf) continue;
              const int fi = frf->index();
              const int ti = trf->index();
              if (!std::isfinite(tr.rf[ti])) continue;
              const float dm = static_cast<float>(search->deratedDelay(
                  v, arc, oe.edge, /*is_clk=*/false, target_mm, ap, sdc_c));
              if (!isStaFinite(dm)) continue;
              rq.rf[fi] = is_late ? std::min(rq.rf[fi], tr.rf[ti] - dm)
                                  : std::max(rq.rf[fi], tr.rf[ti] - dm);
            }
          }
          k_new_req[c][idx] = rq;
        }
      }
    }

    // Populate local_pin_arr, local_pin_req, local_pin_worst, and project global metrics
    frame.local_pin_arr.clear();
    frame.local_pin_req.clear();
    frame.local_pin_worst.clear();
    frame.local_pin_arr.reserve(n_lv * 2 + 4);
    frame.local_pin_req.reserve(n_lv * 2 + 4);
    frame.local_pin_worst.reserve(n_lv * 2 + 4);

    bool any_seq_delta = false;
    float min_early_seq_delta = 0.0f;
    for (size_t i = 0; i < n_lv; ++i) {
      if (is_seq_delta[i]) {
        any_seq_delta = true;
        min_early_seq_delta =
            std::min({min_early_seq_delta, seq_deltas[i][1][0], seq_deltas[i][1][1]});
      }
    }
    float min_exit_hold = kPosInf;
    TimingMetrics proj = frame.saved_metrics;
    for (size_t i = 0; i < n_lv; ++i) {
      sta::Vertex* v = local_verts[i];
      CornerRf pin_a = {{{kNegInf, kNegInf}, {kPosInf, kPosInf}}};
      CornerRf pin_r = {{{kPosInf, kPosInf}, {kNegInf, kNegInf}}};
      std::array<std::array<PinPathTiming, 2>, 2> pin_w{};
      float new_s = kPosInf, base_s = kPosInf;
      float new_h = kPosInf, base_h = kPosInf;

      for (int c = 0; c < 2; ++c) {
        const bool is_late = (c == 0);
        const size_t K = keys[c].size();
        for (int r = 0; r < 2; ++r) {
          const RiseFall edge = (r == 0) ? RiseFall::kRise : RiseFall::kFall;
          PinPathTiming best_p;
          for (size_t ki = 0; ki < K; ++ki) {
            const size_t idx = ki * n_lv + i;
            const float na = k_new_arr[c][idx].rf[r];
            const float nr = k_new_req[c][idx].rf[r];
            if (std::isfinite(na)) {
              pin_a[c][r] = is_late ? std::max(pin_a[c][r], na) : std::min(pin_a[c][r], na);
            }
            if (std::isfinite(nr)) {
              pin_r[c][r] = is_late ? std::min(pin_r[c][r], nr) : std::max(pin_r[c][r], nr);
            }
            if (std::isfinite(na) && std::isfinite(nr)) {
              const float slk = (is_late ? (nr - na) : (na - nr)) + k_bias[c][idx].rf[r];
              if (slk < best_p.slack_s) {
                const float adj_a = is_late ? (nr - slk) : na;
                const float adj_r = is_late ? nr : (na - slk);
                best_p = {adj_a, adj_r, slk, edge};
              }
            }
            const float bs = k_base_slk[c][idx].rf[r];
            if (std::isfinite(bs)) {
              if (is_late) base_s = std::min(base_s, bs);
              else base_h = std::min(base_h, bs);
            }
          }
          pin_w[c][r] = best_p;
          if (std::isfinite(best_p.slack_s)) {
            if (is_late) new_s = std::min(new_s, best_p.slack_s);
            else new_h = std::min(new_h, best_p.slack_s);
          }
        }
      }

      const PinId pid = lookupPinId(v->pin());
      if (pid != kInvalidId) {
        frame.local_pin_arr[pid] = pin_a;
        frame.local_pin_req[pid] = pin_r;
        frame.local_pin_worst[pid] = pin_w;
      }
      if (!is_exit_t[i]) continue;
      if (std::isfinite(base_h)) min_exit_hold = std::min(min_exit_hold, base_h);
      if (std::isfinite(new_h)) min_exit_hold = std::min(min_exit_hold, new_h);
      if (std::isfinite(new_s) && new_s < proj.setup_wns) proj.setup_wns = new_s;
      if (std::isfinite(new_h) && new_h < proj.hold_wns) proj.hold_wns = new_h;
      if (search->isEndpoint(v)) {
        if (std::isfinite(new_s) && std::isfinite(base_s)) {
          proj.setup_tns =
              std::min(0.0f, proj.setup_tns + (std::min(0.0f, new_s) - std::min(0.0f, base_s)));
        }
        if (std::isfinite(new_h) && std::isfinite(base_h)) {
          proj.hold_tns =
              std::min(0.0f, proj.hold_tns + (std::min(0.0f, new_h) - std::min(0.0f, base_h)));
        }
      }
    }
    if (frame.had_structural_mutation && any_seq_delta &&
        min_exit_hold < (-min_early_seq_delta) + 6e-12f) {
      frame.requires_full_timing = true;
      return false;
    }
    out_metrics = proj;
    return true;
  }

  // 5. Propagate exact local backward requireds from exit boundary vertices in descending level
  auto& is_exit = scratch.is_exit;
  is_exit.assign(n_lv, 0);
  auto& local_outs = scratch.local_outs;
  for (size_t rev = n_lv; rev-- > 0;) {
    sta::Vertex* v = local_verts[rev];
    bool has_ext_out = search->isEndpoint(v);
    local_outs.clear();
    sta::VertexOutEdgeIterator out_it(v, graph);
    while (out_it.hasNext()) {
      sta::Edge* edge = out_it.next();
      const sta::TimingRole* role = edge->role();
      if (!role || role->isTimingCheck()) continue;
      sta::Vertex* to_v = edge->to(graph);
      if (!to_v) continue;
      const bool active = traversable(v, edge, to_v, mode);
      if (mode != early_sc->mode() && active != traversable(v, edge, to_v, early_sc->mode())) {
        return false;
      }
      if (!active) continue;
      auto tit = v_to_idx.find(to_v);
      if (tit == v_to_idx.end()) {
        has_ext_out = true;
      } else if (tit->second > rev) {
        local_outs.emplace_back(edge, tit->second);
      }
    }
    if (has_ext_out) {
      is_exit[rev] = 1;
      // Newly created structural vertices have no Search baseline requireds: if one exits the
      // local subgraph (e.g. a newly created buffer with >512 fanout), fall back safely!
      if (frame.had_structural_mutation && !std::isfinite(base_req[rev][0][0]) &&
          !std::isfinite(base_req[rev][0][1])) {
        const PinId pid = lookupPinId(v->pin());
        if (pid != kInvalidId && pid >= frame.orig_pin_slots) {
          return false;
        }
      }
    }

    CornerRf req = has_ext_out ? base_req[rev] : CornerRf{{{kPosInf, kPosInf}, {kNegInf, kNegInf}}};
    for (const auto& [edge, to_idx] : local_outs) {
      const sta::TimingArcSet* aset = edge->timingArcSet();
      if (!aset) continue;
      const CornerRf& tr = new_req[to_idx];
      for (const sta::TimingArc* arc : aset->arcs()) {
        if (!arc || !arc->fromEdge() || !arc->toEdge()) continue;
        const sta::RiseFall* frf = arc->fromEdge()->asRiseFall();
        const sta::RiseFall* trf = arc->toEdge()->asRiseFall();
        if (!frf || !trf) continue;
        const int fi = frf->index();
        const int ti = trf->index();
        if (std::isfinite(tr[0][ti])) {
          const float dm = static_cast<float>(search->deratedDelay(
              v, arc, edge, /*is_clk=*/false, sta::MinMax::max(), ap_late, sdc_late));
          if (isStaFinite(dm)) req[0][fi] = std::min(req[0][fi], tr[0][ti] - dm);
        }
        if (std::isfinite(tr[1][ti])) {
          const float dm = static_cast<float>(search->deratedDelay(
              v, arc, edge, /*is_clk=*/false, sta::MinMax::min(), ap_early, sdc_early));
          if (isStaFinite(dm)) req[1][fi] = std::max(req[1][fi], tr[1][ti] - dm);
        }
      }
    }
    new_req[rev] = req;
  }

  // 6. Populate local pin maps and project global setup/hold WNS & endpoint TNS
  frame.local_pin_arr.clear();
  frame.local_pin_req.clear();
  frame.local_pin_worst.clear();
  frame.local_pin_arr.reserve(n_lv * 2 + 4);
  frame.local_pin_req.reserve(n_lv * 2 + 4);

  float min_single_exit_hold = kPosInf;
  TimingMetrics proj = frame.saved_metrics;
  for (size_t i = 0; i < n_lv; ++i) {
    sta::Vertex* v = local_verts[i];
    const PinId pid = lookupPinId(v->pin());
    if (pid != kInvalidId) {
      frame.local_pin_arr[pid] = new_arr[i];
      frame.local_pin_req[pid] = new_req[i];
    }
    if (!is_exit[i]) continue;

    float new_s = kPosInf;
    float base_s = kPosInf;
    float new_h = kPosInf;
    float base_h = kPosInf;
    for (int r = 0; r < 2; ++r) {
      if (std::isfinite(new_arr[i][0][r]) && std::isfinite(new_req[i][0][r])) {
        new_s = std::min(new_s, new_req[i][0][r] - new_arr[i][0][r]);
      }
      if (std::isfinite(base_arr[i][0][r]) && std::isfinite(base_req[i][0][r])) {
        base_s = std::min(base_s, base_req[i][0][r] - base_arr[i][0][r]);
      }
      if (std::isfinite(new_arr[i][1][r]) && std::isfinite(new_req[i][1][r])) {
        new_h = std::min(new_h, new_arr[i][1][r] - new_req[i][1][r]);
      }
      if (std::isfinite(base_arr[i][1][r]) && std::isfinite(base_req[i][1][r])) {
        base_h = std::min(base_h, base_arr[i][1][r] - base_req[i][1][r]);
      }
    }
    if (std::isfinite(base_h)) min_single_exit_hold = std::min(min_single_exit_hold, base_h);
    if (std::isfinite(new_h)) min_single_exit_hold = std::min(min_single_exit_hold, new_h);
    if (std::isfinite(new_s) && new_s < proj.setup_wns) proj.setup_wns = new_s;
    if (std::isfinite(new_h) && new_h < proj.hold_wns) proj.hold_wns = new_h;
    if (search->isEndpoint(v)) {
      if (std::isfinite(new_s) && std::isfinite(base_s)) {
        proj.setup_tns = std::min(0.0f, proj.setup_tns + (std::min(0.0f, new_s) - std::min(0.0f, base_s)));
      }
      if (std::isfinite(new_h) && std::isfinite(base_h)) {
        proj.hold_tns = std::min(0.0f, proj.hold_tns + (std::min(0.0f, new_h) - std::min(0.0f, base_h)));
      }
    }
  }
  if (frame.had_structural_mutation && any_single_seq_delta &&
      min_single_exit_hold < (-min_single_early_delta) + 6e-12f) {
    frame.requires_full_timing = true;
    return false;
  }

  out_metrics = proj;
  return true;
}

// ============================================================================
// TrialScope Speculative Sandbox
// ============================================================================

uint64_t OpenStaIncBackend::beginTrialScope(std::span<const InstId> seed_insts) {
  if (!attached_) return 0;
  // Establish a clean authoritative OpenSTA baseline (arrivals + requireds + DRV caches) ONCE
  // per committed state! Consecutive rolled-back trials reuse rollback_baseline_valid_ with ZERO
  // calls to sta_->updateTiming() or sta_->findRequireds()!
  const bool parent_needs_flush =
      !trial_stack_.empty() &&
      (trial_stack_.back().used_local_eval || !trial_stack_.back().fast_equiv_swaps.empty() ||
       (!trial_stack_.back().saved_rc_invalidated && !trial_stack_.back().saved_rc.empty()));
  if (!canUseReadOnlyBaseline()) {
    if (parent_needs_flush || design_.topologyMutationSeq() != currentSyncedTopoSeq() ||
        metrics_dirty_ || requireds_dirty_ || !sta_->search()->requiredsExist()) {
      runIncrementalUpdateImpl(/*need_requireds=*/true);
      if (!attached_) return 0;
    }
    if (drv_sets_dirty_) {
      rebuildDrvViolSets();
    }
    rollback_baseline_valid_ = true;
  } else if (drv_sets_dirty_) {
    rebuildDrvViolSets();
  }

  TrialFrame frame;
  frame.synced_topo_seq = trial_stack_.empty() ? reconciled_topo_seq_ : trial_stack_.back().synced_topo_seq;
  frame.scope_id = next_scope_id_++;
  frame.orig_tx_id = design_.currentTransactionId();
  frame.orig_last_ended_tx_id = design_.lastEndedTransactionId();
  frame.seed_insts.assign(seed_insts.begin(), seed_insts.end());
  frame.seed_poses.reserve(seed_insts.size());
  frame.orig_inst_slots = design_.numInstSlots();
  frame.orig_net_slots = design_.numNetSlots();
  frame.orig_pin_slots = design_.numPinSlots();
  frame.start_tx_id = design_.activeTransactionId();
  frame.start_tx_cmd_count = design_.activeTransactionCmdCount();
  frame.start_commit_count = design_.committedTxCount();
  frame.start_rollback_count = design_.rolledBackTxCount();
  frame.saved_metrics = cached_metrics_;
  for (InstId iid : seed_insts) {
    frame.touched_insts.insert(iid);
    if (design_.isInstAlive(iid)) {
      frame.seed_poses.push_back(
          SeedPose{iid, design_.instLocation(iid), design_.instOrient(iid), true});
      frame.start_inst_geom.emplace(
          iid, InstGeomSnap{design_.instLocation(iid), design_.instOrient(iid)});
      for (PinId pid : design_.instPins(iid)) {
        const NetId nid = design_.pinNet(pid);
        if (nid != kInvalidId &&
            (!isClockNetEffective(nid) || design_.pinDir(pid) == PinDir::kOutput)) {
          frame.touched_nets.insert(nid);
        }
        // Snapshot exact untouched pre-trial CK->Q arc delays BEFORE any mutation or findDelays!
        if (design_.pinDir(pid) == PinDir::kOutput) {
          if (sta::Vertex* dv = pinVertex(pid)) {
            std::array<std::array<float, 2>, 2> old_d{};
            if (readRegClkQDelay(dv, old_d)) {
              frame.saved_reg_clk_q_delay.emplace(dv, old_d);
            }
          }
        }
      }
    }
  }
  for (NetId nid : frame.touched_nets) {
    if (!design_.isNetAlive(nid) || isClockNetEffective(nid)) continue;
    const PinId dp = design_.netDriverPin(nid);
    if (dp == kInvalidId || design_.pinIsIoPort(dp)) continue;
    if (sta::Vertex* dv = pinVertex(dp)) {
      if (frame.saved_reg_clk_q_delay.find(dv) == frame.saved_reg_clk_q_delay.end()) {
        std::array<std::array<float, 2>, 2> old_d{};
        if (readRegClkQDelay(dv, old_d)) {
          frame.saved_reg_clk_q_delay.emplace(dv, old_d);
        }
      }
    }
  }
  trial_stack_.push_back(std::move(frame));
  return trial_stack_.back().scope_id;
}

TimingMetrics OpenStaIncBackend::evaluateTrialScope(uint64_t scope_id) {
  if (!trial_stack_.empty() && trial_stack_.back().scope_id == scope_id) {
    trial_stack_.back().allow_seq_launch_delta = true;
  }
  return evaluateTrialScopeDetailed(scope_id, TrialAccuracy::kLocalProjection).metrics;
}

TrialTimingResult OpenStaIncBackend::evaluateTrialScopeDetailed(uint64_t scope_id,
                                                                TrialAccuracy accuracy) {
  TrialTimingResult out;
  if (!attached_ || !sta_ || trial_stack_.empty() || trial_stack_.back().scope_id != scope_id) {
    out.metrics = cached_metrics_;
    out.valid = false;
    return out;
  }
  auto& frame = trial_stack_.back();
  frame.sta_mutated_in_trial = true;
  if (!frame.any_design_mutated_in_trial) {
    for (const auto& sp : frame.seed_poses) {
      if (sp.valid && design_.isInstAlive(sp.iid)) {
        const PointDbu cur_loc = design_.instLocation(sp.iid);
        const Orient cur_ori = design_.instOrient(sp.iid);
        if (cur_loc.x != sp.loc.x || cur_loc.y != sp.loc.y || cur_ori != sp.ori) {
          frame.any_design_mutated_in_trial = true;
          break;
        }
      }
    }
  }
  if (!frame.any_design_mutated_in_trial) {
    for (const auto& [iid, orig_pose] : frame.saved_inst_loc) {
      if (design_.isInstAlive(iid)) {
        const PointDbu cur_loc = design_.instLocation(iid);
        const Orient cur_ori = design_.instOrient(iid);
        if (cur_loc.x != orig_pose.first.x || cur_loc.y != orig_pose.first.y ||
            cur_ori != orig_pose.second) {
          frame.any_design_mutated_in_trial = true;
          break;
        }
      }
    }
  }

  // Detect whether DesignView itself was mutated before syncing into OpenSTA (covers move-only,
  // master swaps, and paused-callback edits) and capture trial-time coordinates so endTrialScope
  // can distinguish rolled-back move-only / RC-only trials from genuine commits.
  if (frame.start_tx_id != 0 && design_.activeTransactionId() == frame.start_tx_id &&
      design_.activeTransactionCmdCount() > frame.start_tx_cmd_count) {
    frame.had_design_diff_at_eval = true;
  }
  if (!frame.had_design_diff_at_eval) {
    if (design_.numInstSlots() != frame.orig_inst_slots ||
        design_.numNetSlots() != frame.orig_net_slots ||
        design_.numPinSlots() != frame.orig_pin_slots) {
      frame.had_design_diff_at_eval = true;
    }
  }
  auto checkInstDiffAndSnap = [&](InstId iid) {
    if (iid == kInvalidId) return;
    if (iid >= inst_to_sta_.size()) {
      if (design_.isInstAlive(iid)) frame.had_design_diff_at_eval = true;
      return;
    }
    const bool dv_alive = design_.isInstAlive(iid);
    const bool sta_alive =
        (inst_to_sta_[iid] != nullptr) && (frame.soft_deleted_insts.count(iid) == 0);
    if (dv_alive != sta_alive || (dv_alive && design_.instMaster(iid) != synced_inst_master_[iid])) {
      frame.had_design_diff_at_eval = true;
    }
    if (dv_alive) {
      const InstGeomSnap cur_g{design_.instLocation(iid), design_.instOrient(iid)};
      frame.trial_inst_geom[iid] = cur_g;
      auto sit = frame.start_inst_geom.find(iid);
      if (sit != frame.start_inst_geom.end() &&
          (sit->second.loc != cur_g.loc || sit->second.orient != cur_g.orient)) {
        frame.had_design_diff_at_eval = true;
      }
    }
  };
  for (InstId iid : frame.seed_insts) checkInstDiffAndSnap(iid);
  for (InstId iid : frame.touched_insts) checkInstDiffAndSnap(iid);
  for (InstId iid : dirty_insts_) checkInstDiffAndSnap(iid);
  for (const auto& [nid, snap] : frame.saved_rc) {
    if (!design_.isNetAlive(nid)) {
      frame.had_design_diff_at_eval = true;
      continue;
    }
    const auto npins = design_.netPins(nid);
    if (npins.size() <= 64) {
      for (PinId pid : npins) {
        if (design_.isPinAlive(pid) && !design_.pinIsIoPort(pid)) {
          checkInstDiffAndSnap(design_.pinInst(pid));
        }
      }
    }
  }

  // Sync only local trial edits (including paused-EventBus edits!) into OpenSTA
  std::unordered_set<InstId> seed_set(frame.seed_insts.begin(), frame.seed_insts.end());
  auto extra_nets = frame.touched_nets;
  if (!collectUnseenTopology(design_, frame.synced_topo_seq, seed_set, extra_nets, cached_is_clk_net_)) {
    reconcileReclaimedSlots();
    if (!attached_ || !sta_) return {};
    frame.requires_full_timing = true;
  }
  if (!syncDesignDeltaToSta(seed_set, extra_nets, /*record_in_trial=*/true)) return {};
  frame.synced_topo_seq = design_.topologyMutationSeq();
  if (frame.had_structural_mutation || !frame.fast_equiv_swaps.empty()) {
    frame.had_design_diff_at_eval = true;
  }
  dirty_insts_.clear();
  dirty_nets_.clear();

  bool force_full = (accuracy == TrialAccuracy::kFullIncremental) || frame.requires_full_timing;
  TimingMetrics local_proj;
  if (!force_full) {
    // Fast path: exact local-subgraph OpenSTA DMP-Ceff + topological forward/backward propagation
    // (~0.05 ms/trial vs 30+ ms/trial for unbounded 6,000-gate fanout waves!).
    frame.used_local_eval = evaluateTrialLocal(frame, local_proj);
    force_full = frame.requires_full_timing;
  } else {
    frame.used_local_eval = false;
  }

  // Seed set for authoritative kFullIncremental DRV coverage.
  std::unordered_set<NetId> full_seed_nets;
  if (!frame.used_local_eval && force_full && !drv_sets_dirty_) {
    for (NetId nid : frame.touched_nets) {
      if (!isClockNetEffective(nid) || propagated_clock_) full_seed_nets.insert(nid);
    }
    for (const auto& [nid, snap] : frame.saved_rc) {
      if (!isClockNetEffective(nid) || propagated_clock_) full_seed_nets.insert(nid);
    }
    for (size_t nid = frame.orig_net_slots; nid < design_.numNetSlots(); ++nid) {
      const NetId cnid = static_cast<NetId>(nid);
      if (design_.isNetAlive(cnid) && (!isClockNetEffective(cnid) || propagated_clock_)) {
        full_seed_nets.insert(cnid);
      }
    }
  }

  bool rebuilt_drv_this_eval = false;
  if (!frame.used_local_eval) {
    // Authoritative full incremental OpenSTA path: permanently flush any soft-deleted instances,
    // deferred fast-equiv invalidations, and touched/created nets before sta_->updateTiming(false).
    // Permanently flush soft-deleted instances except those owning SDC clock definition
    // pins (which must stay alive with disconnected pins during speculative trials so
    // OpenSTA's Clock objects never hold dangling Pin* pointers before rollback/commit).
    std::unordered_set<InstId> retained_clock_soft_deleted;
    for (InstId iid : frame.soft_deleted_insts) {
      if (iid < inst_to_sta_.size() && inst_to_sta_[iid]) {
        sta::Instance* sinst = inst_to_sta_[iid];
        if (instOwnsClockDefinitionPin(sinst) || instHasPinClockAnnotation(sinst)) {
          retained_clock_soft_deleted.insert(iid);
          continue;
        }
        for (PinId pid : synced_inst_pins_[iid]) {
          clk_latency_offsets_.erase(pid);
        }
        unbindInstancePins(iid);
        retireStaInstance(sinst);
        inst_to_sta_[iid] = nullptr;
        synced_inst_master_[iid] = kInvalidId;
      }
    }
    frame.soft_deleted_insts = std::move(retained_clock_soft_deleted);
    commitFastEquivSwapInvalidations(frame);
    const bool any_prop_clk_net =
        propagated_clock_ || (has_generated_clocks_ && genclk_cache_.any_propagated_genclk);
    for (NetId nid : frame.touched_nets) {
      if (!isClockNetEffective(nid) || any_prop_clk_net) {
        invalidateStaNet(nid, /*delete_reduced=*/false);
      }
    }
    for (const auto& [nid, snap] : frame.saved_rc) {
      if (frame.touched_nets.count(nid) == 0 &&
          (!isClockNetEffective(nid) || any_prop_clk_net)) {
        invalidateStaNet(nid, /*delete_reduced=*/false);
      }
    }
    frame.saved_rc_invalidated = true;
    for (size_t nid = frame.orig_net_slots; nid < design_.numNetSlots(); ++nid) {
      const NetId cnid = static_cast<NetId>(nid);
      if (design_.isNetAlive(cnid) && (!isClockNetEffective(cnid) || any_prop_clk_net)) {
        invalidateStaNet(cnid, /*delete_reduced=*/false);
      }
    }
    rollback_baseline_valid_ = false;
    refreshGeneratedClockMastersAndWaveforms();
    sta_->updateTiming(/*full=*/false);
    rebuildGenclkProtectionCache();
    prev_paths_cleared_ = false;
    syncClockNetCacheIfNeeded();
    metrics_dirty_ = false;
    if (force_full) {
      sta_->findRequireds();
      requireds_dirty_ = false;
      if (drv_sets_dirty_) {
        rebuildDrvViolSets();
        rebuilt_drv_this_eval = true;
        frame.used_full_drv = true;
      }
    } else {
      requireds_dirty_ = true;
    }
  }

  // Incremental O(|affected|) DRV count refresh (skipped only when rebuildDrvViolSets just ran
  // during this evaluation; frame.used_full_drv remains sticky only for rollback invalidation).
  bool drv_coverage_complete = rebuilt_drv_this_eval;
  if (!frame.used_local_eval && !rebuilt_drv_this_eval && !drv_sets_dirty_) {
    if (force_full) {
      refreshDrvSetsIncremental(full_seed_nets, frame.touched_insts, &frame);
      drv_coverage_complete = !drv_sets_dirty_;
    } else {
      std::unordered_set<NetId> check_nets = frame.touched_nets;
      for (size_t nid = frame.orig_net_slots; nid < design_.numNetSlots(); ++nid) {
        const NetId cnid = static_cast<NetId>(nid);
        if (design_.isNetAlive(cnid) && !isClockNetEffective(cnid)) check_nets.insert(cnid);
      }
      for (NetId nid : frame.touched_nets) {
        if (!design_.isNetAlive(nid) || isClockNetEffective(nid)) continue;
        const auto npins = design_.netPins(nid);
        if (npins.size() > 33) continue;
        for (PinId pid : npins) {
          if (!design_.isPinAlive(pid) || design_.pinIsIoPort(pid)) continue;
          const InstId iid = design_.pinInst(pid);
          if (iid == kInvalidId || !design_.isInstAlive(iid)) continue;
          for (PinId op : design_.instPins(iid)) {
            if (design_.pinDir(op) == PinDir::kOutput) {
              const NetId onid = design_.pinNet(op);
              if (onid != kInvalidId && !isClockNetEffective(onid)) check_nets.insert(onid);
            }
          }
        }
      }
      for (NetId nid : check_nets) {
        if (isClockNetEffective(nid)) continue;
        if (frame.saved_cap_viol.find(nid) == frame.saved_cap_viol.end()) {
          frame.saved_cap_viol[nid] = (cap_viol_nets_.count(nid) > 0);
        }
        if (frame.saved_fo_viol.find(nid) == frame.saved_fo_viol.end()) {
          frame.saved_fo_viol[nid] = (fo_viol_nets_.count(nid) > 0);
        }
        refreshNetDrvViol(nid);
        if (design_.isNetAlive(nid)) {
          const auto npins = design_.netPins(nid);
          const bool skip_huge_scan =
              (npins.size() > 128) && (frame.saved_rc.count(nid) == 0);
          if (!skip_huge_scan) {
            for (PinId pid : npins) {
              savePinSlewForTrial(frame, pid);
              refreshPinSlewViol(pid);
            }
          }
        }
      }
      drv_coverage_complete = false;
    }
  } else if (frame.used_local_eval && !rebuilt_drv_this_eval && !drv_sets_dirty_) {
    std::unordered_set<NetId> check_nets = frame.touched_nets;
    for (size_t nid = frame.orig_net_slots; nid < design_.numNetSlots(); ++nid) {
      const NetId cnid = static_cast<NetId>(nid);
      if (design_.isNetAlive(cnid) && !isClockNetEffective(cnid)) check_nets.insert(cnid);
    }
    for (NetId nid : check_nets) {
      if (isClockNetEffective(nid)) continue;
      if (frame.saved_cap_viol.find(nid) == frame.saved_cap_viol.end()) {
        frame.saved_cap_viol[nid] = (cap_viol_nets_.count(nid) > 0);
      }
      if (frame.saved_fo_viol.find(nid) == frame.saved_fo_viol.end()) {
        frame.saved_fo_viol[nid] = (fo_viol_nets_.count(nid) > 0);
      }
      refreshNetDrvViol(nid);
      if (design_.isNetAlive(nid)) {
        const auto npins = design_.netPins(nid);
        const bool skip_huge_scan =
            (npins.size() > 128) && (frame.saved_rc.count(nid) == 0);
        if (!skip_huge_scan) {
          for (PinId pid : npins) {
            savePinSlewForTrial(frame, pid);
            refreshPinSlewViol(pid);
          }
        }
      }
    }
  }

  if (frame.used_local_eval) {
    local_proj.slew_violations = static_cast<uint32_t>(slew_viol_pins_.size());
    local_proj.cap_violations = static_cast<uint32_t>(cap_viol_nets_.size());
    local_proj.fanout_violations = static_cast<uint32_t>(fo_viol_nets_.size());
    cached_metrics_ = local_proj;
    out.metrics = cached_metrics_;
    out.actual_accuracy = TrialAccuracy::kLocalProjection;
    out.complete_requireds = false;
    out.complete_drv = false;
    out.valid = true;
    out.raw_setup_wns = cached_metrics_.setup_wns;
    out.raw_hold_wns = cached_metrics_.hold_wns;
    out.measured_setup_endpoints = cached_measured_setup_endpoints_;
    out.measured_hold_endpoints = cached_measured_hold_endpoints_;
    return out;
  }
  recomputeGlobalMetrics();
  out.metrics = cached_metrics_;
  out.actual_accuracy = TrialAccuracy::kFullIncremental;
  out.complete_requireds = !requireds_dirty_;
  out.complete_drv = force_full && drv_coverage_complete && !drv_sets_dirty_;
  out.raw_setup_wns = cached_raw_setup_wns_;
  out.raw_hold_wns = cached_raw_hold_wns_;
  out.raw_reg2reg_setup_wns = cached_group_metrics_.reg2reg.raw_setup_wns;
  out.raw_reg2reg_setup_tns = cached_group_metrics_.reg2reg.setup_tns;
  out.raw_reg2icg_setup_wns = cached_group_metrics_.reg2icg.raw_setup_wns;
  out.raw_reg2icg_setup_tns = cached_group_metrics_.reg2icg.setup_tns;
  out.measured_setup_endpoints = cached_measured_setup_endpoints_;
  out.measured_hold_endpoints = cached_measured_hold_endpoints_;
  out.valid = (sta_->endpoints().empty() || cached_measured_setup_endpoints_ > 0);
  return out;
}

void OpenStaIncBackend::commitTrialScope(uint64_t scope_id) {
  for (auto it = trial_stack_.rbegin(); it != trial_stack_.rend(); ++it) {
    if (it->scope_id == scope_id) {
      it->explicitly_committed = true;
      return;
    }
  }
}

void OpenStaIncBackend::invalidateCachedElmore(NetId nid) {
  if (nid >= net_to_sta_.size() || !net_to_sta_[nid]) return;
  auto* net = net_to_sta_[nid];
  // Only a detailed network can regenerate a Pi model. An R_NET Pi is authoritative.
  if (late_parasitics_ && late_parasitics_->findParasiticNetwork(net)) {
    late_parasitics_->deleteReducedParasitics(net);
  }
  if (split_corner_parasitics_ && early_parasitics_ && early_parasitics_->findParasiticNetwork(net)) {
    early_parasitics_->deleteReducedParasitics(net);
  }
}

void OpenStaIncBackend::endTrialScope(uint64_t scope_id) {
  if (!attached_ || trial_stack_.empty() || trial_stack_.back().scope_id != scope_id) {
    return;
  }
  TrialFrame frame = std::move(trial_stack_.back());
  trial_stack_.pop_back();

  // Detect whether DesignView rolled back (differs from OpenSTA's trial state, including
  // placement geometry, or enclosing/inner EcoTransaction rolled back) vs committed.
  bool any_design_diff_from_sta = false;
  for (InstId iid : frame.touched_insts) {
    if (iid >= inst_to_sta_.size()) {
      any_design_diff_from_sta = true;
      break;
    }
    const bool dv_alive = design_.isInstAlive(iid);
    const bool sta_alive =
        (inst_to_sta_[iid] != nullptr) && (frame.soft_deleted_insts.count(iid) == 0);
    if (dv_alive != sta_alive || (dv_alive && design_.instMaster(iid) != synced_inst_master_[iid])) {
      any_design_diff_from_sta = true;
      break;
    }
  }
  if (!any_design_diff_from_sta) {
    for (const auto& [iid, trial_g] : frame.trial_inst_geom) {
      if (!design_.isInstAlive(iid) || design_.instLocation(iid) != trial_g.loc ||
          design_.instOrient(iid) != trial_g.orient) {
        any_design_diff_from_sta = true;
        break;
      }
    }
  }
  if (!any_design_diff_from_sta) {
    for (NetId nid : frame.touched_nets) {
      if (nid >= net_to_sta_.size()) {
        any_design_diff_from_sta = true;
        break;
      }
      if (design_.isNetAlive(nid) != (net_to_sta_[nid] != nullptr)) {
        any_design_diff_from_sta = true;
        break;
      }
      if (design_.isNetAlive(nid)) {
        const auto cur_pins = design_.netPins(nid);
        if (cur_pins.size() != synced_net_pins_[nid].size()) {
          any_design_diff_from_sta = true;
          break;
        }
        for (PinId pid : cur_pins) {
          if (pid >= synced_pin_net_.size() || synced_pin_net_[pid] != nid) {
            any_design_diff_from_sta = true;
            break;
          }
        }
      }
      if (any_design_diff_from_sta) break;
    }
  }

  bool any_loc_changed_from_baseline = false;
  for (const auto& sp : frame.seed_poses) {
    if (sp.valid && design_.isInstAlive(sp.iid)) {
      const PointDbu cur_loc = design_.instLocation(sp.iid);
      const Orient cur_ori = design_.instOrient(sp.iid);
      if (cur_loc.x != sp.loc.x || cur_loc.y != sp.loc.y || cur_ori != sp.ori) {
        any_loc_changed_from_baseline = true;
        break;
      }
    }
  }
  if (!any_loc_changed_from_baseline) {
    for (const auto& [iid, orig_pose] : frame.saved_inst_loc) {
      if (design_.isInstAlive(iid)) {
        const PointDbu cur_loc = design_.instLocation(iid);
        const Orient cur_ori = design_.instOrient(iid);
        if (cur_loc.x != orig_pose.first.x || cur_loc.y != orig_pose.first.y ||
            cur_ori != orig_pose.second) {
          any_loc_changed_from_baseline = true;
          break;
        }
      }
    }
  }

  const uint64_t cur_tx_id = design_.activeTransactionId();
  const bool enclosing_tx_rolled_back =
      (frame.start_tx_id != 0 && cur_tx_id != frame.start_tx_id &&
       design_.lastRolledBackTxId() == frame.start_tx_id);
  const bool enclosing_tx_committed =
      (frame.start_tx_id != 0 && cur_tx_id != frame.start_tx_id &&
       design_.lastCommittedTxId() == frame.start_tx_id);
  const bool any_tx_committed =
      enclosing_tx_committed || (design_.committedTxCount() > frame.start_commit_count);
  const bool any_tx_rolled_back =
      enclosing_tx_rolled_back ||
      (frame.start_tx_id == 0 && design_.rolledBackTxCount() > frame.start_rollback_count);
  const bool committed_rc_only = !frame.saved_rc.empty() && (any_tx_committed || frame.explicitly_committed);
  const bool pure_rc_uncommitted =
      !frame.had_design_diff_at_eval && !frame.explicitly_committed && !any_tx_committed &&
      !any_loc_changed_from_baseline;
  const bool is_rollback =
      !frame.explicitly_committed &&
      (any_design_diff_from_sta || any_tx_rolled_back || pure_rc_uncommitted ||
       (!committed_rc_only && !frame.sta_mutated_in_trial && !any_tx_committed));

  // Fast no-op path: candidate was pruned before evaluateTrialScope() (e.g. Abacus disp reject)
  // and rolled back without ever mutating OpenSTA!
  if (!frame.sta_mutated_in_trial && !frame.genclk_invalidated && !any_design_diff_from_sta &&
      !any_loc_changed_from_baseline && !committed_rc_only && is_rollback) {
    for (const auto& [nid, snap] : frame.saved_rc) {
      if (nid < rc_trees_[0].size()) {
        rc_trees_[0][nid] = snap.rc[0];
        rc_trees_[1][nid] = snap.rc[1];
        pi_elmore_backups_[0][nid] = snap.pi_elmore[0];
        pi_elmore_backups_[1][nid] = snap.pi_elmore[1];
        has_rc_tree_[0][nid] = snap.has_rc[0] ? 1 : 0;
        has_rc_tree_[1][nid] = snap.has_rc[1] ? 1 : 0;
        rc_dirty_[0][nid] = snap.was_dirty[0] ? 1 : 0;
        rc_dirty_[1][nid] = snap.was_dirty[1] ? 1 : 0;
      }
    }
    dirty_insts_.clear();
    dirty_nets_.clear();
    cached_metrics_ = frame.saved_metrics;
    return;
  }

  if (is_rollback) {
    // A query can reduce a net even when a high-fanout swap skipped driver
    // invalidation. Drop only the cached models, after restoring the network.
    auto invalidateTrialElmore = [&] {
      for (NetId nid : frame.speculative_elmore_nets) invalidateCachedElmore(nid);
    };
    // ULTRA-FAST NON-POLLUTING ROLLBACK PATH:
    // For non-structural trials (including trials with RC updates and endpoint check updates!),
    // restore ConcreteNetwork + Edge TimingArcSets + ParasiticNetworks + Graph slews/arcDelays
    // directly in ~1-5us with ZERO gdc->findDelays() recomputation and ZERO Search queue pollution!
    bool can_fast_rollback =
        frame.used_local_eval && frame.graph_snapshot_valid && !frame.had_structural_mutation &&
        frame.soft_replaced_insts.empty() &&
        (!frame.fast_equiv_swaps.empty() || !frame.saved_rc.empty()) && sta_ && sta_->graph();
    if (can_fast_rollback) {
      for (const auto& [nid, snap] : frame.saved_rc) {
        if (nid >= net_to_sta_.size() || rc_dirty_[0][nid] || rc_dirty_[1][nid] ||
            snap.spef_net_rc[0] || snap.spef_net_rc[1] || !snap.spef_pi_elmore[0].empty() ||
            !snap.spef_pi_elmore[1].empty()) {
          can_fast_rollback = false;
          break;
        }
      }
    }
    uint64_t restored_topo_seq = currentSyncedTopoSeq();
    if (can_fast_rollback) {
      std::unordered_map<InstId, const FastEquivSwapRec*> sw_map;
      sw_map.reserve(frame.fast_equiv_swaps.size() * 2 + 4);
      for (const auto& sw : frame.fast_equiv_swaps) sw_map[sw.iid] = &sw;
      for (InstId iid : frame.touched_insts) {
        if (iid >= inst_to_sta_.size() || !design_.isInstAlive(iid) || !inst_to_sta_[iid]) {
          can_fast_rollback = false;
          break;
        }
        const auto it = sw_map.find(iid);
        const MasterId original = it == sw_map.end() ? synced_inst_master_[iid] : it->second->orig_mid;
        if (design_.instMaster(iid) != original) {
          can_fast_rollback = false;
          break;
        }
      }
      // Both replaceMaster and its undo advance the topology log. Consume only
      // verified swaps, leaving unrelated (possibly paused) edits for normal sync.
      if (can_fast_rollback && !sw_map.empty()) {
        auto since = currentSyncedTopoSeq();
        std::vector<InstId> insts;
        std::vector<NetId> nets;
        if (design_.collectTopologyMutationsSince(since, insts, nets) && nets.empty() &&
            std::all_of(insts.begin(), insts.end(), [&](InstId iid) { return sw_map.contains(iid); })) {
          restored_topo_seq = since;
        }
      }
      if (can_fast_rollback) {
        for (NetId nid : frame.touched_nets) {
          if (nid >= net_to_sta_.size() || !design_.isNetAlive(nid) || !net_to_sta_[nid] ||
              design_.netPins(nid).size() != synced_net_pins_[nid].size()) {
            can_fast_rollback = false;
            break;
          }
        }
      }
    }

    if (can_fast_rollback) {
      bool restored_ok = true;
      for (const auto& sw : frame.fast_equiv_swaps) {
        if (!applyFastEquivSwapInPlace(sw.iid, sw.sinst, sw.orig_mid, sw.orig_cell, sw.orig_lcell,
                                       /*invalidate_small_input_pi=*/true)) {
          restored_ok = false;
          break;
        }
      }
      if (restored_ok) {
        for (const auto& [nid, snap] : frame.saved_rc) {
          rc_trees_[0][nid] = snap.rc[0];
          rc_trees_[1][nid] = snap.rc[1];
          pi_elmore_backups_[0][nid] = snap.pi_elmore[0];
          pi_elmore_backups_[1][nid] = snap.pi_elmore[1];
          has_rc_tree_[0][nid] = snap.has_rc[0] ? 1 : 0;
          has_rc_tree_[1][nid] = snap.has_rc[1] ? 1 : 0;
          applyNetRcTreeToParasitics(nid, 0, late_parasitics_);
          rc_dirty_[0][nid] = 0;
          if (split_corner_parasitics_ && early_parasitics_) {
            applyNetRcTreeToParasitics(nid, 1, early_parasitics_);
          }
          rc_dirty_[1][nid] = 0;
        }
        invalidateTrialElmore();
        sta::Graph* graph = sta_->graph();
        const size_t ap_count = graph->slewCount() / sta::RiseFall::index_count;
        for (const auto& sv : frame.saved_vertex_slews) {
          if (!sv.v || sv.slews.size() < 2 * ap_count) continue;
          for (sta::DcalcAPIndex ap = 0; ap < static_cast<sta::DcalcAPIndex>(ap_count); ++ap) {
            graph->setSlew(sv.v, sta::RiseFall::rise(), ap, sv.slews[2 * ap]);
            graph->setSlew(sv.v, sta::RiseFall::fall(), ap, sv.slews[2 * ap + 1]);
          }
        }
        for (const auto& se : frame.saved_edge_delays) {
          if (!se.edge) continue;
          if (se.is_wire) {
            if (se.delays.size() < 2 * ap_count) continue;
            for (sta::DcalcAPIndex ap = 0; ap < static_cast<sta::DcalcAPIndex>(ap_count); ++ap) {
              graph->setWireArcDelay(se.edge, sta::RiseFall::rise(), ap, se.delays[2 * ap]);
              graph->setWireArcDelay(se.edge, sta::RiseFall::fall(), ap, se.delays[2 * ap + 1]);
            }
          } else if (sta::TimingArcSet* aset = se.edge->timingArcSet()) {
            const auto& arcs = aset->arcs();
            if (se.delays.size() == arcs.size() * ap_count) {
              for (const sta::TimingArc* arc : arcs) {
                const size_t base_i = static_cast<size_t>(arc->index()) * ap_count;
                for (sta::DcalcAPIndex ap = 0; ap < static_cast<sta::DcalcAPIndex>(ap_count);
                     ++ap) {
                  if (base_i + ap < se.delays.size()) {
                    graph->setArcDelay(se.edge, arc, ap, se.delays[base_i + ap]);
                  }
                }
              }
            }
          }
        }
        if (!frame.seq_check_endpoint_pins.empty() && sta_->search()) {
          for (PinId ep_pid : frame.seq_check_endpoint_pins) {
            if (sta::Vertex* ep_v = pinVertex(ep_pid)) sta_->search()->seedRequired(ep_v);
          }
        }
        dirty_insts_.clear();
        dirty_nets_.clear();
        for (const auto& [pid, saved_st] : frame.saved_slew_viol) {
          if (saved_st.viol) slew_viol_pins_.insert(pid);
          else slew_viol_pins_.erase(pid);
          if (pid < cached_pin_late_slew_.size()) cached_pin_late_slew_[pid] = saved_st.late_slew;
        }
        for (const auto& [nid, was_viol] : frame.saved_cap_viol) {
          if (was_viol) cap_viol_nets_.insert(nid);
          else cap_viol_nets_.erase(nid);
        }
        for (const auto& [nid, was_viol] : frame.saved_fo_viol) {
          if (was_viol) fo_viol_nets_.insert(nid);
          else fo_viol_nets_.erase(nid);
        }
        cached_metrics_ = frame.saved_metrics;
        if (trial_stack_.empty()) {
          reconciled_topo_seq_ = restored_topo_seq;
        } else {
          trial_stack_.back().synced_topo_seq = restored_topo_seq;
        }
        rollback_baseline_valid_ = true;
        metrics_dirty_ = false;
        requireds_dirty_ = false;
        return;
      }
    }

    // GENERAL ROLLBACK PATH: first restore any soft-replaced clock/annotation-owning instances
    // (reversing speculative port-renaming replacements without ever deleting their SDC clocks!),
    // then restore saved RC/SPEF snapshots, revert OpenSTA to DesignView, and restore local state!
    for (const auto& [iid, rec] : frame.soft_replaced_insts) {
      if (iid < inst_to_sta_.size() && design_.isInstAlive(iid) && rec.orig_sinst) {
        sta::Instance* temp_sinst = inst_to_sta_[iid];
        if (temp_sinst && temp_sinst != rec.orig_sinst) {
          for (PinId pid : synced_inst_pins_[iid]) {
            if (pid < pin_to_sta_.size() && synced_pin_net_[pid] != kInvalidId) {
              const NetId old_nid = synced_pin_net_[pid];
              if (pin_to_sta_[pid]) {
                invalidateGenclksIfPinOrPropCapTouched(pin_to_sta_[pid]);
                sta_->disconnectPin(pin_to_sta_[pid]);
              }
              if (old_nid < synced_net_pins_.size()) {
                auto& vec = synced_net_pins_[old_nid];
                uint32_t idx = (pid < synced_pin_net_pos_.size()) ? synced_pin_net_pos_[pid] : kInvalidId;
                if (idx >= vec.size() || vec[idx] != pid) {
                  auto it = std::find(vec.begin(), vec.end(), pid);
                  idx = (it != vec.end()) ? static_cast<uint32_t>(std::distance(vec.begin(), it)) : kInvalidId;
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
              }
              if (pid < synced_pin_net_pos_.size()) synced_pin_net_pos_[pid] = kInvalidId;
              synced_pin_net_[pid] = kInvalidId;
            }
          }
          unbindInstancePins(iid);
          retireStaInstance(temp_sinst);
        }
        inst_to_sta_[iid] = rec.orig_sinst;
        synced_inst_master_[iid] = rec.orig_mid;
        bindInstancePins(iid, rec.orig_sinst);
      } else if (rec.orig_sinst) {
        if (!trial_stack_.empty() && iid < trial_stack_.back().orig_inst_slots) {
          trial_stack_.back().soft_replaced_insts.try_emplace(iid, rec);
        } else {
          for (PinId pid : rec.orig_pins) clk_latency_offsets_.erase(pid);
          retireStaInstance(rec.orig_sinst);
        }
      }
    }

    std::unordered_set<NetId> spef_restored_nets;
    for (const auto& [nid, snap] : frame.saved_rc) {
      if (nid < net_to_sta_.size()) {
        rc_trees_[0][nid] = snap.rc[0];
        rc_trees_[1][nid] = snap.rc[1];
        pi_elmore_backups_[0][nid] = snap.pi_elmore[0];
        pi_elmore_backups_[1][nid] = snap.pi_elmore[1];
        has_rc_tree_[0][nid] = snap.has_rc[0] ? 1 : 0;
        has_rc_tree_[1][nid] = snap.has_rc[1] ? 1 : 0;
        const bool has_spef0 =
            !snap.has_rc[0] && (snap.spef_net_rc[0] || !snap.spef_pi_elmore[0].empty());
        const bool has_spef1 =
            !snap.has_rc[1] && (snap.spef_net_rc[1] || !snap.spef_pi_elmore[1].empty());
        if (has_spef0 || has_spef1) {
          spef_restored_nets.insert(nid);
          rc_dirty_[0][nid] = has_spef0 ? 0 : 1;
          rc_dirty_[1][nid] = (split_corner_parasitics_ && !has_spef1) ? 1 : 0;
        } else {
          rc_dirty_[0][nid] = 1;
          rc_dirty_[1][nid] = split_corner_parasitics_ ? 1 : 0;
        }
        dirty_nets_.insert(nid);
      }
    }
    // Keep the parent's soft-deleted clock instances alive, but never record a
    // child's reverse swap with its trial master as the parent's original.
    if (!syncDesignDeltaToSta(frame.touched_insts, frame.touched_nets,
                              /*record_in_trial=*/!trial_stack_.empty(), /*allow_fast_swap=*/false)) return;
    for (NetId nid : spef_restored_nets) {
      auto it = frame.saved_rc.find(nid);
      if (it == frame.saved_rc.end()) continue;
      const auto& snap = it->second;
      const bool has_spef0 =
          !snap.has_rc[0] && (snap.spef_net_rc[0] || !snap.spef_pi_elmore[0].empty());
      const bool has_spef1 =
          !snap.has_rc[1] && (snap.spef_net_rc[1] || !snap.spef_pi_elmore[1].empty());
      if (has_spef0) {
        restoreSpefSnapshotToParasitics(nid, 0, snap, late_parasitics_);
      }
      if (split_corner_parasitics_ && early_parasitics_ && has_spef1) {
        restoreSpefSnapshotToParasitics(nid, 1, snap, early_parasitics_);
      }
      if (has_generated_clocks_ && genclk_cache_.valid && genclk_cache_.any_propagated_genclk &&
          nid < net_to_sta_.size() && net_to_sta_[nid] &&
          genclk_cache_.prop_src_nets.count(net_to_sta_[nid]) > 0) {
        invalidateGenclksAndArrivals();
      }
      invalidateStaNet(nid, /*delete_reduced=*/false);
    }
    invalidateTrialElmore();
    trimReclaimedTailSlots();
    dirty_insts_.clear();
    dirty_nets_.clear();

    if (frame.used_local_eval && rollback_baseline_valid_ && sta_ && sta_->graph() &&
        sta_->graphDelayCalc() && sta_->search() && sta_->search()->requiredsExist()) {
      if (frame.had_structural_mutation) {
        sta_->ensureLevelized();
        if (late_scene_ && late_scene_->mode()) {
          late_scene_->mode()->clkNetwork()->ensureClkNetwork();
          late_scene_->mode()->sim()->ensureConstantsPropagated();
          late_scene_->mode()->sdc()->searchPreamble();
        }
        if (early_scene_ && early_scene_->mode() &&
            (!late_scene_ || early_scene_->mode() != late_scene_->mode())) {
          early_scene_->mode()->clkNetwork()->ensureClkNetwork();
          early_scene_->mode()->sim()->ensureConstantsPropagated();
          early_scene_->mode()->sdc()->searchPreamble();
        }
        sta_->updateGeneratedClks();
        if (sta_->levelize() && sta_->levelize()->levelized()) {
          const int cur_max_lv = static_cast<int>(sta_->levelize()->maxLevel());
          if (cur_max_lv > ensured_dcalc_max_level_) {
            sta_->findDelays(static_cast<sta::Level>(-1));
            ensured_dcalc_max_level_ = cur_max_lv;
          }
        }
        prev_paths_cleared_ = true;
      }

      // Safely collect live driver vertices from PinIds / live nets / live insts
      // (never dereferencing stale sta::Vertex* pointers from destroyed trial buffers!).
      std::unordered_set<sta::Vertex*> seen_rd;
      std::vector<sta::Vertex*> restore_drvrs;
      restore_drvrs.reserve(frame.dcalc_drvr_pins.size() + frame.touched_nets.size() + 8);
      auto pushRestorePin = [&](PinId pid) {
        if (pid == kInvalidId || !design_.isPinAlive(pid)) return;
        if (sta::Vertex* v = pinVertex(pid)) {
          if (seen_rd.insert(v).second) restore_drvrs.push_back(v);
        }
      };
      for (PinId dpid : frame.dcalc_drvr_pins) {
        if (frame.snapped_phase2_drvr_pins.count(dpid) > 0) continue;
        pushRestorePin(dpid);
      }
      for (NetId nid : frame.touched_nets) {
        if (!design_.isNetAlive(nid) || isClockNetEffective(nid)) continue;
        pushRestorePin(design_.netDriverPin(nid));
      }
      for (InstId iid : frame.touched_insts) {
        if (!design_.isInstAlive(iid)) continue;
        for (PinId pid : design_.instPins(iid)) {
          if (design_.pinDir(pid) == PinDir::kOutput) pushRestorePin(pid);
        }
      }
      std::sort(restore_drvrs.begin(), restore_drvrs.end(),
                [](const sta::Vertex* a, const sta::Vertex* b) {
                  return (a->level() != b->level()) ? (a->level() < b->level()) : (a < b);
                });
      sta::GraphDelayCalc* gdc = sta_->graphDelayCalc();
      for (sta::Vertex* dv : restore_drvrs) {
        gdc->findDelays(dv);
      }
      if (!frame.snapped_phase2_drvr_pins.empty() && sta_->graph()) {
        sta::Graph* graph = sta_->graph();
        const size_t ap_count = graph->slewCount() / sta::RiseFall::index_count;
        for (const auto& sv : frame.saved_vertex_slews) {
          if (!sv.v || sv.slews.size() < 2 * ap_count) continue;
          for (sta::DcalcAPIndex ap = 0; ap < static_cast<sta::DcalcAPIndex>(ap_count); ++ap) {
            graph->setSlew(sv.v, sta::RiseFall::rise(), ap, sv.slews[2 * ap]);
            graph->setSlew(sv.v, sta::RiseFall::fall(), ap, sv.slews[2 * ap + 1]);
          }
        }
        for (const auto& se : frame.saved_edge_delays) {
          if (!se.edge) continue;
          if (se.is_wire) {
            if (se.delays.size() < 2 * ap_count) continue;
            for (sta::DcalcAPIndex ap = 0; ap < static_cast<sta::DcalcAPIndex>(ap_count); ++ap) {
              graph->setWireArcDelay(se.edge, sta::RiseFall::rise(), ap, se.delays[2 * ap]);
              graph->setWireArcDelay(se.edge, sta::RiseFall::fall(), ap, se.delays[2 * ap + 1]);
            }
          } else if (sta::TimingArcSet* aset = se.edge->timingArcSet()) {
            const auto& arcs = aset->arcs();
            if (se.delays.size() == arcs.size() * ap_count) {
              for (const sta::TimingArc* arc : arcs) {
                const size_t base_i = static_cast<size_t>(arc->index()) * ap_count;
                for (sta::DcalcAPIndex ap = 0; ap < static_cast<sta::DcalcAPIndex>(ap_count);
                     ++ap) {
                  if (base_i + ap < se.delays.size()) {
                    graph->setArcDelay(se.edge, arc, ap, se.delays[base_i + ap]);
                  }
                }
              }
            }
          }
        }
      }
      if (!frame.seq_check_endpoint_pins.empty() && sta_->search()) {
        bool need_full_dcalc = false;
        for (PinId ep_pid : frame.seq_check_endpoint_pins) {
          if (sta::Vertex* ep_v = pinVertex(ep_pid)) {
            if (!recomputeVertexCheckEdgeDelays(ep_v)) {
              gdc->findDelays(ep_v);
              need_full_dcalc = true;
            }
          }
        }
        if (need_full_dcalc) {
          sta_->findDelays(static_cast<sta::Level>(-1));
        }
        for (PinId ep_pid : frame.seq_check_endpoint_pins) {
          if (sta::Vertex* ep_v = pinVertex(ep_pid)) sta_->search()->seedRequired(ep_v);
        }
      }
      rollback_baseline_valid_ = true;
    } else {
      rollback_baseline_valid_ = false;
    }
    if (!frame.trial_recomputed_ep_pins.empty() && sta_ && sta_->search()) {
      for (PinId pid : frame.trial_recomputed_ep_pins) {
        if (sta::Vertex* v = pinVertex(pid)) {
          sta_->search()->markDirtyEndpoint(v);
        }
      }
    }

    if (frame.used_full_drv) {
      drv_sets_dirty_ = true;
    } else {
      // Restore DRV violation sets in O(|touched|)
      for (const auto& [pid, saved_st] : frame.saved_slew_viol) {
        if (saved_st.viol) slew_viol_pins_.insert(pid);
        else slew_viol_pins_.erase(pid);
        if (pid < cached_pin_late_slew_.size()) cached_pin_late_slew_[pid] = saved_st.late_slew;
      }
      for (const auto& [nid, was_viol] : frame.saved_cap_viol) {
        if (was_viol) cap_viol_nets_.insert(nid);
        else cap_viol_nets_.erase(nid);
      }
      for (const auto& [nid, was_viol] : frame.saved_fo_viol) {
        if (was_viol) fo_viol_nets_.insert(nid);
        else fo_viol_nets_.erase(nid);
      }
    }
    cached_metrics_ = frame.saved_metrics;
    metrics_dirty_ = !rollback_baseline_valid_;
    requireds_dirty_ = !rollback_baseline_valid_;
  } else {
    // COMMIT PATH: flush deferred invalidations for fast-equiv swapped cells AND trial RC edits
    // ONCE for the winning candidate!
    commitFastEquivSwapInvalidations(frame);
    const bool any_prop_clk_net =
        propagated_clock_ || (has_generated_clocks_ && genclk_cache_.any_propagated_genclk);
    for (const auto& [nid, snap] : frame.saved_rc) {
      if (!isClockNetEffective(nid) || any_prop_clk_net) {
        invalidateStaNet(nid, /*delete_reduced=*/false);
      }
    }
    const bool nested_commit = !trial_stack_.empty();
    if (!syncDesignDeltaToSta(frame.touched_insts, frame.touched_nets,
                              /*record_in_trial=*/nested_commit)) return;
    if (!nested_commit) {
      for (const auto& [iid, rec] : frame.soft_replaced_insts) {
        for (PinId pid : rec.orig_pins) clk_latency_offsets_.erase(pid);
        if (rec.orig_sinst) retireStaInstance(rec.orig_sinst);
      }
    }
    trimReclaimedTailSlots();
    dirty_insts_.clear();
    dirty_nets_.clear();
    // Preserve touched & newly created nets/insts in dirty sets so the subsequent
    // runIncrementalUpdateImpl() refreshes DRV violation caches in O(|touched|)
    // without triggering a full-chip 150k-pin rebuildDrvViolSets() on pin-swaps!
    for (InstId iid : frame.touched_insts) dirty_insts_.insert(iid);
    for (NetId nid : frame.touched_nets) dirty_nets_.insert(nid);
    for (size_t nid = frame.orig_net_slots; nid < design_.numNetSlots(); ++nid) {
      dirty_nets_.insert(static_cast<NetId>(nid));
    }
    if (nested_commit) {
      auto& parent = trial_stack_.back();
      parent.sta_mutated_in_trial = true;
      parent.speculative_elmore_nets.merge(frame.speculative_elmore_nets);
      parent.genclk_invalidated |= frame.genclk_invalidated;
      parent.any_design_mutated_in_trial |= frame.any_design_mutated_in_trial;
      parent.had_topology_or_master_mutation |= frame.had_topology_or_master_mutation;
      parent.requires_full_timing |= frame.requires_full_timing;
      parent.had_structural_mutation |= frame.had_structural_mutation;
      parent.structural_preamble_dirty |= frame.structural_preamble_dirty;
      parent.used_full_drv |= frame.used_full_drv;
      parent.graph_snapshot_valid = false;
      parent.used_local_eval = false;
      parent.saved_rc_invalidated = false;
      parent.synced_topo_seq = std::max(parent.synced_topo_seq, frame.synced_topo_seq);
      for (InstId iid : frame.touched_insts) parent.touched_insts.insert(iid);
      for (NetId nid : frame.touched_nets) parent.touched_nets.insert(nid);
      for (InstId iid : frame.soft_deleted_insts) {
        if (iid < parent.orig_inst_slots && !design_.isInstAlive(iid) &&
            iid < inst_to_sta_.size() && inst_to_sta_[iid]) {
          parent.soft_deleted_insts.insert(iid);
        } else if (iid >= parent.orig_inst_slots && !design_.isInstAlive(iid) &&
                   iid < inst_to_sta_.size() && inst_to_sta_[iid]) {
          sta::Instance* sinst = inst_to_sta_[iid];
          for (PinId pid : synced_inst_pins_[iid]) clk_latency_offsets_.erase(pid);
          unbindInstancePins(iid);
          retireStaInstance(sinst);
          inst_to_sta_[iid] = nullptr;
          synced_inst_master_[iid] = kInvalidId;
        }
      }
      for (const auto& [iid, rec] : frame.soft_replaced_insts) {
        if (iid < parent.orig_inst_slots) {
          parent.soft_replaced_insts.try_emplace(iid, rec);
        } else if (rec.orig_sinst) {
          for (PinId pid : rec.orig_pins) clk_latency_offsets_.erase(pid);
          retireStaInstance(rec.orig_sinst);
        }
      }
      for (const auto& sp : frame.seed_poses) {
        if (sp.valid && sp.iid < parent.orig_inst_slots && design_.isInstAlive(sp.iid)) {
          const PointDbu cur_loc = design_.instLocation(sp.iid);
          const Orient cur_ori = design_.instOrient(sp.iid);
          if (cur_loc.x != sp.loc.x || cur_loc.y != sp.loc.y || cur_ori != sp.ori) {
            parent.saved_inst_loc.try_emplace(sp.iid, std::pair{sp.loc, sp.ori});
          }
        }
      }
      for (const auto& [iid, pose] : frame.saved_inst_loc) {
        if (iid < parent.orig_inst_slots) {
          parent.saved_inst_loc.try_emplace(iid, pose);
        }
      }
      for (const auto& [nid, snap] : frame.saved_rc) {
        if (nid < parent.orig_net_slots && parent.saved_rc.find(nid) == parent.saved_rc.end()) {
          parent.saved_rc.emplace(nid, snap);
        }
      }
    }
    rollback_baseline_valid_ = false;
    metrics_dirty_ = true;
    requireds_dirty_ = true;
    if (frame.used_full_drv) drv_sets_dirty_ = true;
  }
}

// ============================================================================
// Pin & Global Timing Queries
// ============================================================================

TimingMetrics OpenStaIncBackend::globalMetrics() const {
  if (!attached_) return {};
  if ((!trial_stack_.empty() && trial_stack_.back().used_local_eval) || canUseReadOnlyBaseline()) {
    return cached_metrics_;
  }
  ensureTimingUpdated(/*need_requireds=*/false);
  return cached_metrics_;
}

TrialTimingResult OpenStaIncBackend::globalMetricsDetailed() const {
  TrialTimingResult out;
  if (!attached_ || !sta_) return out;
  if (!trial_stack_.empty() && trial_stack_.back().used_local_eval) {
    out.metrics = cached_metrics_;
    out.actual_accuracy = TrialAccuracy::kLocalProjection;
    out.complete_requireds = false;
    out.complete_drv = false;
    out.raw_setup_wns = cached_metrics_.setup_wns;
    out.raw_hold_wns = cached_metrics_.hold_wns;
    out.measured_setup_endpoints = cached_measured_setup_endpoints_;
    out.measured_hold_endpoints = cached_measured_hold_endpoints_;
    out.valid = true;
    return out;
  }
  ensureTimingUpdated(/*need_requireds=*/true);
  if (!attached_) return out;
  if (drv_sets_dirty_) {
    const_cast<OpenStaIncBackend*>(this)->rebuildDrvViolSets();
    const_cast<OpenStaIncBackend*>(this)->cached_metrics_.slew_violations =
        static_cast<uint32_t>(slew_viol_pins_.size());
    const_cast<OpenStaIncBackend*>(this)->cached_metrics_.cap_violations =
        static_cast<uint32_t>(cap_viol_nets_.size());
    const_cast<OpenStaIncBackend*>(this)->cached_metrics_.fanout_violations =
        static_cast<uint32_t>(fo_viol_nets_.size());
  }
  out.metrics = cached_metrics_;
  out.actual_accuracy = TrialAccuracy::kFullIncremental;
  out.complete_requireds = !requireds_dirty_;
  out.complete_drv = !drv_sets_dirty_;
  out.raw_setup_wns = cached_raw_setup_wns_;
  out.raw_hold_wns = cached_raw_hold_wns_;
  out.raw_reg2reg_setup_wns = cached_group_metrics_.reg2reg.raw_setup_wns;
  out.raw_reg2reg_setup_tns = cached_group_metrics_.reg2reg.setup_tns;
  out.raw_reg2icg_setup_wns = cached_group_metrics_.reg2icg.raw_setup_wns;
  out.raw_reg2icg_setup_tns = cached_group_metrics_.reg2icg.setup_tns;
  out.measured_setup_endpoints = cached_measured_setup_endpoints_;
  out.measured_hold_endpoints = cached_measured_hold_endpoints_;
  out.valid = (sta_->endpoints().empty() || cached_measured_setup_endpoints_ > 0);
  return out;
}

TimingGroupMetrics OpenStaIncBackend::groupMetrics() const {
  if (!attached_ || !sta_) return {};
  if (!trial_stack_.empty() && trial_stack_.back().used_local_eval) {
    return TimingGroupMetrics{};
  }
  if (!canUseReadOnlyBaseline()) {
    ensureTimingUpdated(/*need_requireds=*/false);
  }
  return cached_group_metrics_;
}

void OpenStaIncBackend::rebuildAllDrvSets() {
  if (!attached_ || !sta_) return;
  rebuildDrvViolSets();
  cached_metrics_.slew_violations = static_cast<uint32_t>(slew_viol_pins_.size());
  cached_metrics_.cap_violations = static_cast<uint32_t>(cap_viol_nets_.size());
  cached_metrics_.fanout_violations = static_cast<uint32_t>(fo_viol_nets_.size());
}

void OpenStaIncBackend::reconcileReclaimedSlots() {
  if (!attached_ || !sta_) return;
  // Sparse O(|tx_mutated_slots|) reconciliation using DesignView's monotonic topology mutation
  // log + trailing reclaimed slots + dirty sets, falling back to a full scan only on log overflow.
  const size_t dv_insts = design_.numInstSlots();
  const size_t dv_nets = design_.numNetSlots();
  const size_t dv_pins = design_.numPinSlots();
  const bool has_reclaimed_tail = (inst_to_sta_.size() > dv_insts) ||
                                  (net_to_sta_.size() > dv_nets) ||
                                  (pin_to_sta_.size() > dv_pins);

  std::unordered_set<InstId> extra_insts;
  std::unordered_set<NetId> extra_nets;
  bool any_clock_flag_changed = false;

  auto checkInstSlot = [&](InstId iid) {
    if (iid >= inst_to_sta_.size()) {
      if (iid < dv_insts && design_.isInstAlive(iid)) extra_insts.insert(iid);
      return;
    }
    const bool dv_alive = (iid < dv_insts) && design_.isInstAlive(iid);
    if (!config_.link_lib_paths.empty() && dv_alive && !isExplicitLinkLiveInstValid(iid)) {
      extra_insts.insert(iid);
      return;
    }
    const MasterId cur_mid = dv_alive ? design_.instMaster(iid) : kInvalidId;
    const bool is_phys = dv_alive && cur_mid != kInvalidId &&
                         (design_.isMasterFiller(cur_mid) || design_.isMasterEndcap(cur_mid) ||
                          design_.isMasterWelltap(cur_mid));
    const bool should_exist =
        dv_alive && !is_phys && cur_mid != kInvalidId && (linkCell(cur_mid) != nullptr);
    const bool sta_alive = (inst_to_sta_[iid] != nullptr);
    if (should_exist != sta_alive || (should_exist && cur_mid != synced_inst_master_[iid])) {
      extra_insts.insert(iid);
    }
  };

  auto checkNetSlot = [&](NetId nid) {
    if (nid >= net_to_sta_.size()) {
      if (nid < dv_nets && design_.isNetAlive(nid)) extra_nets.insert(nid);
      return;
    }
    const bool dv_alive = (nid < dv_nets) && design_.isNetAlive(nid);
    const bool sta_alive = (net_to_sta_[nid] != nullptr);
    const bool dv_clk = dv_alive && design_.isClockNet(nid);
    const bool cached_dv_clk =
        (nid < cached_is_clk_net_.size()) && ((cached_is_clk_net_[nid] & kDvClkNetBit) != 0);
    if (dv_clk != cached_dv_clk) {
      any_clock_flag_changed = true;
      if (nid < cached_is_clk_net_.size()) {
        if (dv_clk) {
          cached_is_clk_net_[nid] |= kDvClkNetBit;
        } else {
          cached_is_clk_net_[nid] &= static_cast<uint8_t>(~kDvClkNetBit);
        }
      }
    }
    if (dv_alive != sta_alive) {
      extra_nets.insert(nid);
    } else if (dv_alive) {
      const auto cur_pins = design_.netPins(nid);
      if (cur_pins.size() != synced_net_pins_[nid].size()) {
        extra_nets.insert(nid);
      } else {
        for (PinId pid : cur_pins) {
          if (pid >= synced_pin_net_.size() || synced_pin_net_[pid] != nid) {
            extra_nets.insert(nid);
            break;
          }
        }
      }
    }
  };

  std::vector<InstId> mut_insts;
  std::vector<NetId> mut_nets;
  auto since = currentSyncedTopoSeq();
  const bool log_covered = design_.collectTopologyMutationsSince(since, mut_insts, mut_nets);
  auto publishSyncedSeq = [&]() {
    if (trial_stack_.empty()) {
      reconciled_topo_seq_ = since;
    } else {
      trial_stack_.back().synced_topo_seq = since;
    }
  };

  if (log_covered) {
    for (InstId iid : dirty_insts_) checkInstSlot(iid);
    for (InstId iid : mut_insts) checkInstSlot(iid);
    for (size_t i = dv_insts; i < inst_to_sta_.size(); ++i) {
      checkInstSlot(static_cast<InstId>(i));
    }
    for (NetId nid : dirty_nets_) checkNetSlot(nid);
    for (NetId nid : mut_nets) checkNetSlot(nid);
    for (size_t i = dv_nets; i < net_to_sta_.size(); ++i) {
      checkNetSlot(static_cast<NetId>(i));
    }
  } else {
    for (size_t i = 0; i < std::max(inst_to_sta_.size(), dv_insts); ++i) {
      checkInstSlot(static_cast<InstId>(i));
    }
    for (size_t i = 0; i < std::max(net_to_sta_.size(), dv_nets); ++i) {
      checkNetSlot(static_cast<NetId>(i));
    }
  }

  // Fast path: when endTrialScope() already synchronized OpenSTA back to DesignView and no
  // tail slots, dirty entries, or clock-flag transitions remain, preserve caches!
  if (extra_insts.empty() && extra_nets.empty() && !has_reclaimed_tail && dirty_insts_.empty() &&
      dirty_nets_.empty() && !any_clock_flag_changed) {
    publishSyncedSeq();
    return;
  }

  if (extra_insts.empty() && extra_nets.empty() && !has_reclaimed_tail && dirty_insts_.empty() &&
      dirty_nets_.empty() && any_clock_flag_changed) {
    publishSyncedSeq();
    rollback_baseline_valid_ = false;
    metrics_dirty_ = true;
    drv_sets_dirty_ = true;
    return;
  }

  for (InstId iid : dirty_insts_) extra_insts.insert(iid);
  for (NetId nid : dirty_nets_) extra_nets.insert(nid);
  if (!syncDesignDeltaToSta(extra_insts, extra_nets, /*record_in_trial=*/!trial_stack_.empty())) return;
  publishSyncedSeq();
  trimReclaimedTailSlots();
  dirty_insts_.clear();
  dirty_nets_.clear();
  rollback_baseline_valid_ = false;
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  drv_sets_dirty_ = true;
}

float OpenStaIncBackend::pinArrival(PinId pin, CornerMode mode, RiseFall rf) const {
  if (!attached_ || !sta_) return kNegInf;
  if (!trial_stack_.empty() && trial_stack_.back().used_local_eval) {
    const auto& frame = trial_stack_.back();
    auto it = frame.local_pin_arr.find(pin);
    if (it != frame.local_pin_arr.end()) return it->second[modeIdx(mode)][rfIdx(rf)];
    sta::Vertex* v = pinVertex(pin);
    if (!v) return kNegInf;
    float r = kNegInf, f = kNegInf;
    readSearchVertexArrivals(v, mode, r, f);
    return (rf == RiseFall::kRise) ? r : f;
  }
  if (canUseReadOnlyBaseline()) {
    sta::Vertex* v = pinVertex(pin);
    if (!v) return kNegInf;
    float r = kNegInf, f = kNegInf;
    readSearchVertexArrivals(v, mode, r, f);
    return (rf == RiseFall::kRise) ? r : f;
  }
  ensureTimingUpdated(/*need_requireds=*/false);
  sta::Vertex* v = pinVertex(pin);
  if (!v) return kNegInf;
  const sta::Arrival arr =
      sta_->arrival(v, toStaRfBoth(rf), scenesFor(mode), toStaMinMax(mode));
  const float val = static_cast<float>(arr);
  return isStaFinite(val) ? val : kNegInf;
}

float OpenStaIncBackend::pinRequired(PinId pin, CornerMode mode, RiseFall rf) const {
  if (!attached_ || !sta_) return kPosInf;
  if (!trial_stack_.empty() && trial_stack_.back().used_local_eval) {
    const auto& frame = trial_stack_.back();
    auto it = frame.local_pin_req.find(pin);
    if (it != frame.local_pin_req.end()) return it->second[modeIdx(mode)][rfIdx(rf)];
    sta::Vertex* v = pinVertex(pin);
    if (!v) return kPosInf;
    float r = kPosInf, f = kPosInf;
    readSearchVertexRequireds(v, mode, r, f);
    return (rf == RiseFall::kRise) ? r : f;
  }
  if (canUseReadOnlyBaseline()) {
    sta::Vertex* v = pinVertex(pin);
    if (!v) return kPosInf;
    float r = kPosInf, f = kPosInf;
    readSearchVertexRequireds(v, mode, r, f);
    return (rf == RiseFall::kRise) ? r : f;
  }
  ensureTimingUpdated(/*need_requireds=*/false);
  sta::Vertex* v = pinVertex(pin);
  if (!v) return kPosInf;
  // OpenSTA's Sta::required(v) runs incremental level-bounded findRequired(v->level())!
  const sta::Required req =
      sta_->required(v, toStaRfBoth(rf), scenesFor(mode), toStaMinMax(mode));
  const float val = static_cast<float>(req);
  return isStaFinite(val) ? val : kPosInf;
}

PinPathTiming OpenStaIncBackend::readPinPathTiming(PinId pin, CornerMode mode,
                                                   const sta::RiseFall* rf) const {
  if (!attached_ || !sta_) return {};
  const bool local = !trial_stack_.empty() && trial_stack_.back().used_local_eval;
  if (local) {
    const auto& frame = trial_stack_.back();
    const auto wit = frame.local_pin_worst.find(pin);
    if (wit != frame.local_pin_worst.end()) {
      PinPathTiming worst;
      for (RiseFall edge : {RiseFall::kRise, RiseFall::kFall}) {
        if (rf && toStaRf(edge) != rf) continue;
        const auto& pt = wit->second[modeIdx(mode)][rfIdx(edge)];
        if (isStaFinite(pt.slack_s) && pt.slack_s < worst.slack_s) worst = pt;
      }
      return worst;
    }
    const auto arr = frame.local_pin_arr.find(pin);
    const auto req = frame.local_pin_req.find(pin);
    if (arr != frame.local_pin_arr.end() && req != frame.local_pin_req.end()) {
      PinPathTiming worst;
      for (RiseFall edge : {RiseFall::kRise, RiseFall::kFall}) {
        if (rf && toStaRf(edge) != rf) continue;
        const float a = arr->second[modeIdx(mode)][rfIdx(edge)];
        const float r = req->second[modeIdx(mode)][rfIdx(edge)];
        if (!isStaFinite(a) || !isStaFinite(r)) continue;
        const float slack = mode == CornerMode::kLate ? r - a : a - r;
        if (slack < worst.slack_s) worst = {a, r, slack, edge};
      }
      return worst;
    }
    // Untouched pins keep their tagged baseline even during a local trial.
  }
  const bool read_only = local || canUseReadOnlyBaseline();
  if (!read_only) ensureTimingUpdated(/*need_requireds=*/false);
  if (!attached_ || !sta_) return {};
  sta::Vertex* vertex = pinVertex(pin);
  if (vertex && !read_only) sta_->findRequired(vertex);
  return worstVertexTiming(vertex, sta_.get(), sceneFor(mode), toStaMinMax(mode), rf);
}

float OpenStaIncBackend::pinSlack(PinId pin, CornerMode mode, RiseFall rf) const {
  return readPinPathTiming(pin, mode, toStaRf(rf)).slack_s;
}

float OpenStaIncBackend::pinWorstSlack(PinId pin, CornerMode mode) const {
  return pinWorstPathTiming(pin, mode).slack_s;
}

float OpenStaIncBackend::endpointWorstSlack(PinId pin, CornerMode mode) const {
  if (!attached_ || !sta_) return kPosInf;
  if (!trial_stack_.empty() && trial_stack_.back().used_local_eval) return pinWorstSlack(pin, mode);

  ensureTimingUpdated(/*need_requireds=*/true);
  if (!attached_) return kPosInf;
  if (!ep_cache_valid_ || metrics_dirty_) {
    const_cast<OpenStaIncBackend*>(this)->recomputeGlobalMetrics();
  }
  sta::Vertex* v = pinVertex(pin);
  const auto it = ep_cache_idx_.find(v);
  if (it == ep_cache_idx_.end()) return isEndpointPin(pin) ? kPosInf : pinWorstSlack(pin, mode);
  const auto& ep = ep_cache_[it->second];
  const float slk = (mode == CornerMode::kLate) ? ep.max_slk : ep.min_slk;
  return isStaFinite(slk) ? slk : kPosInf;
}

PinPathTiming OpenStaIncBackend::pinWorstPathTiming(PinId pin, CornerMode mode) const {
  return readPinPathTiming(pin, mode, nullptr);
}

float OpenStaIncBackend::pinSlew(PinId pin, CornerMode mode, RiseFall rf) const {
  if (!attached_ || !sta_) return 0.0f;
  if ((!trial_stack_.empty() && trial_stack_.back().used_local_eval) || canUseReadOnlyBaseline()) {
    return readPinSlewDirect(pin, mode, rf);
  }
  ensureTimingUpdated(/*need_requireds=*/false);
  sta::Vertex* v = pinVertex(pin);
  if (!v) return 0.0f;
  const sta::Slew s = sta_->slew(v, toStaRfBoth(rf), scenesFor(mode), toStaMinMax(mode));
  const float val = static_cast<float>(s);
  return (isStaFinite(val) && val >= 0.0f) ? val : 0.0f;
}

float OpenStaIncBackend::pinMaxSlewLimit(PinId pin) const {
  if (!syncIfTopologyStale()) return design_max_slew_s_;
  if (pin >= pin_to_sta_.size() || !pin_to_sta_[pin]) return design_max_slew_s_;
  sta::Pin* spin = pin_to_sta_[pin];

  float limit = design_max_slew_s_;
  if (sta::LibertyPort* lport = concrete_net_->libertyPort(spin)) {
    float plim = 0.0f;
    bool exists = false;
    sta_->findSlewLimit(lport, late_scene_, sta::MinMax::max(), plim, exists);
    if (exists && isStaFinite(plim) && plim > 0.0f) {
      limit = std::min(limit, plim);
    }
  } else if (design_.pinIsIoPort(pin) && sta_->cmdSdc()) {
    if (sta::Port* port = concrete_net_->port(spin)) {
      float plim = 0.0f;
      bool exists = false;
      sta_->cmdSdc()->slewLimit(port, sta::MinMax::max(), plim, exists);
      if (exists && isStaFinite(plim) && plim > 0.0f) {
        limit = std::min(limit, plim);
      }
    }
  }
  return limit;
}

float OpenStaIncBackend::pinMaxCapLimit(PinId pin) const {
  if (!syncIfTopologyStale()) return design_max_cap_f_;
  if (pin >= pin_to_sta_.size() || !pin_to_sta_[pin]) return design_max_cap_f_;
  sta::Pin* spin = pin_to_sta_[pin];

  float limit = design_max_cap_f_;
  if (sta::Sdc* sdc = sta_->cmdSdc()) {
    float plim = 0.0f;
    bool exists = false;
    sdc->capacitanceLimit(spin, sta::MinMax::max(), plim, exists);
    if (exists && isStaFinite(plim) && plim > 0.0f) limit = std::min(limit, plim);
    if (design_.pinIsIoPort(pin)) {
      if (sta::Port* port = concrete_net_->port(spin)) {
        sdc->capacitanceLimit(port, sta::MinMax::max(), plim, exists);
        if (exists && isStaFinite(plim) && plim > 0.0f) limit = std::min(limit, plim);
      }
    }
  }
  // The network may be linked against a reference library. Match
  // CheckCapacitances::findLimit by looking up the setup scene's port.
  if (const auto* link_port = concrete_net_->libertyPort(spin)) {
    if (const auto* port = link_port->scenePort(late_scene_, sta::MinMax::max())) {
      float plim = 0.0f;
      bool exists = false;
      port->capacitanceLimit(sta::MinMax::max(), plim, exists);
      if (!exists && port->direction()->isAnyOutput()) {
        port->libertyLibrary()->defaultMaxCapacitance(plim, exists);
      }
      if (exists && isStaFinite(plim) && plim > 0.0f) limit = std::min(limit, plim);
    }
  }
  return limit;
}

float OpenStaIncBackend::pinMaxFanoutLimit(PinId pin) const {
  if (!syncIfTopologyStale()) return design_max_fanout_;
  if (pin >= pin_to_sta_.size() || !pin_to_sta_[pin]) return design_max_fanout_;
  sta::Pin* spin = pin_to_sta_[pin];

  float limit = design_max_fanout_;
  if (sta::Sdc* sdc = sta_->cmdSdc()) {
    if (design_.pinIsIoPort(pin)) {
      if (sta::Port* port = concrete_net_->port(spin)) {
        float plim = 0.0f;
        bool exists = false;
        sdc->fanoutLimit(port, sta::MinMax::max(), plim, exists);
        if (exists && isStaFinite(plim) && plim > 0.0f) limit = std::min(limit, plim);
      }
    }
  }
  if (sta::LibertyPort* lport = concrete_net_->libertyPort(spin)) {
    float plim = 0.0f;
    bool exists = false;
    // OpenSTA fanout checks use the linked network (mode, not scene).
    lport->fanoutLimit(sta::MinMax::max(), plim, exists);
    if (!exists && lport->direction()->isAnyOutput()) {
      lport->libertyLibrary()->defaultMaxFanout(plim, exists);
    }
    if (exists && isStaFinite(plim) && plim > 0.0f) limit = std::min(limit, plim);
  }
  return limit;
}

float OpenStaIncBackend::pinFanoutLoad(PinId pin) const {
  if (!syncIfTopologyStale() || !design_.isPinAlive(pin)) return 1.0f;
  if (pin >= pin_to_sta_.size() || !pin_to_sta_[pin]) return 1.0f;
  if (sta::LibertyPort* lport = concrete_net_->libertyPort(pin_to_sta_[pin])) {
    float fload = 1.0f;
    bool exists = false;
    lport->fanoutLoad(fload, exists);
    if (!exists) lport->libertyLibrary()->defaultFanoutLoad(fload, exists);
    if (exists && isStaFinite(fload) && fload >= 0.0f) return fload;
  }
  return 1.0f;
}

float OpenStaIncBackend::pinInputCap(PinId pin, CornerMode mode, RiseFall rf) const {
  if (!syncIfTopologyStale() || !design_.isPinAlive(pin)) return 0.0f;
  if (design_.pinIsIoPort(pin)) {
    if (pin < pin_to_sta_.size() && pin_to_sta_[pin] && sceneFor(mode)->sdc()) {
      if (sta::Port* port = concrete_net_->port(pin_to_sta_[pin])) {
        const float tot = sceneFor(mode)->sdc()->portExtCap(port, toStaRf(rf), toStaMinMax(mode));
        return (isStaFinite(tot) && tot > 0.0f) ? tot : 0.0f;
      }
    }
    return 0.0f;
  }
  const InstId iid = design_.pinInst(pin);
  if (iid == kInvalidId || !design_.isInstAlive(iid)) return 0.0f;
  return masterPinCap(design_.instMaster(iid), design_.pinTermName(pin), mode, rf);
}

float OpenStaIncBackend::netTotalCap(NetId net, CornerMode mode) const {
  if (!syncIfTopologyStale() || !design_.isNetAlive(net)) return 0.0f;
  const int cm = (mode == CornerMode::kEarly && split_corner_parasitics_) ? 1 : 0;
  // Fast O(degree) exact wire + pin capacitance query without triggering full-chip
  // updateTiming() or recomputeGlobalMetrics() (critical for RepairDesign/RepairHold loops!).
  const bool explicit_tree = net < has_rc_tree_[cm].size() && has_rc_tree_[cm][net] && rc_trees_[cm][net];
  const bool clean_sta_net = net < net_to_sta_.size() && net_to_sta_[net] &&
                             (net >= rc_dirty_[cm].size() || !rc_dirty_[cm][net]);
  const PinId drv = design_.netDriverPin(net);
  const sta::Pin* sta_drv = (drv != kInvalidId && drv < pin_to_sta_.size()) ? pin_to_sta_[drv] : nullptr;
  if (!sta_drv && concrete_net_ && net < net_to_sta_.size() && net_to_sta_[net]) {
    if (auto* drivers = concrete_net_->drivers(net_to_sta_[net]); drivers && !drivers->empty()) {
      sta_drv = *drivers->begin();
    }
  }
  auto* scene = sceneFor(mode);
  const auto* mm = toStaMinMax(mode);
  if (!explicit_tree && clean_sta_net && !metrics_dirty_ && (trial_stack_.empty() || canUseReadOnlyBaseline())) {
    if (sta_drv) {
      const float cr = sta_->graphDelayCalc()->loadCap(sta_drv, sta::RiseFall::rise(), scene, mm);
      const float cf = sta_->graphDelayCalc()->loadCap(sta_drv, sta::RiseFall::fall(), scene, mm);
      const float best = (mode == CornerMode::kLate) ? std::max(cr, cf) : std::min(cr, cf);
      if (isStaFinite(best) && best >= 0.0f) return best;
    }
    float pin_cap = 0.0f, connected_wire = 0.0f;
    sta_->connectedCap(net_to_sta_[net], scene, mm, pin_cap, connected_wire);
    const float tot = pin_cap + connected_wire;
    if (isStaFinite(tot) && tot >= 0.0f) return tot;
  }

  // Sdc::connectedCap subtracts pin loads but retains external port wire loads.
  auto* sdc = scene ? scene->sdc() : nullptr;
  double pin_cap_r = 0.0, pin_cap_f = 0.0, wire_cap_r = 0.0, wire_cap_f = 0.0;
  for (PinId p : design_.netPins(net)) {
    if (!design_.isPinAlive(p)) continue;
    if (design_.pinIsIoPort(p)) {
      if (!sdc || p >= pin_to_sta_.size() || !pin_to_sta_[p]) continue;
      sta::Port* port = concrete_net_->port(pin_to_sta_[p]);
      if (!port) continue;
      auto addPortCap = [&](const sta::RiseFall* rf, double& pin_cap, double& wire_cap) {
        float port_pin = 0.0f, port_wire = 0.0f;
        int port_fo = 0;
        bool has_pin = false, has_wire = false, has_fo = false;
        sdc->portExtCap(port, rf, mm, port_pin, has_pin, port_wire, has_wire, port_fo, has_fo);
        if (has_pin && isStaFinite(port_pin) && port_pin > 0.0f) pin_cap += port_pin;
        if (has_wire && isStaFinite(port_wire) && port_wire > 0.0f) wire_cap += port_wire;
      };
      addPortCap(sta::RiseFall::rise(), pin_cap_r, wire_cap_r);
      addPortCap(sta::RiseFall::fall(), pin_cap_f, wire_cap_f);
      continue;
    }
    const float cr = pinInputCap(p, mode, RiseFall::kRise);
    const float cf = pinInputCap(p, mode, RiseFall::kFall);
    if (isStaFinite(cr) && cr > 0.0f) pin_cap_r += cr;
    if (isStaFinite(cf) && cf > 0.0f) pin_cap_f += cf;
  }
  bool has_net_load = false;
  if (sta_drv && sdc) {
    float sdc_net_cap = 0.0f;
    bool subtract_pin_cap = false;
    sdc->drvrPinWireCap(sta_drv, mm, sdc_net_cap, has_net_load, subtract_pin_cap);
    if (subtract_pin_cap) pin_cap_r = pin_cap_f = 0.0;
    if (has_net_load && isStaFinite(sdc_net_cap) && sdc_net_cap > 0.0f) {
      wire_cap_r += sdc_net_cap;
      wire_cap_f += sdc_net_cap;
    }
  }
  if (!has_net_load && explicit_tree) {
    double wire_cap = 0.0;
    const NetRcTree& tree = *rc_trees_[cm][net];
    for (double c : tree.node_cap_f) {
      if (c > 0.0) wire_cap += c;
    }
    for (const auto& seg : tree.segments) {
      if (seg.capacitance_f > 0.0) wire_cap += seg.capacitance_f;
    }
    wire_cap_r += wire_cap;
    wire_cap_f += wire_cap;
  } else if (!has_net_load && had_spef_loaded_ && clean_sta_net) {
    // Prefer the detailed network over reductions cached before a trial resize.
    // A standalone R_NET Pi model already includes the load capacitance.
    auto* par = scene ? scene->parasitics(mm) : nullptr;
    if (const auto* pnet = par ? par->findParasiticNetwork(net_to_sta_[net]) : nullptr) {
      const float cap = par->capacitance(pnet);
      if (isStaFinite(cap) && cap > 0.0f) {
        if (par->includesPinCaps(pnet)) {
          wire_cap_r = cap >= pin_cap_r ? cap - pin_cap_r : 0.0;
          wire_cap_f = cap >= pin_cap_f ? cap - pin_cap_f : 0.0;
        } else {
          wire_cap_r += cap;
          wire_cap_f += cap;
        }
      }
    } else if (par && sta_drv) {
      auto includePi = [&](const sta::RiseFall* rf, double pin_cap, double& wire_cap) {
        if (const auto* pi = par->findPiElmore(sta_drv, rf, mm)) {
          const float cap = par->capacitance(pi);
          if (isStaFinite(cap) && cap > 0.0f) wire_cap = cap >= pin_cap ? cap - pin_cap : 0.0;
        }
      };
      includePi(sta::RiseFall::rise(), pin_cap_r, wire_cap_r);
      includePi(sta::RiseFall::fall(), pin_cap_f, wire_cap_f);
    }
  }
  const double cap_r = pin_cap_r + wire_cap_r;
  const double cap_f = pin_cap_f + wire_cap_f;
  const double best = mode == CornerMode::kLate ? std::max(cap_r, cap_f) : std::min(cap_r, cap_f);
  return (std::isfinite(best) && best >= 0.0) ? static_cast<float>(best) : 0.0f;
}

float OpenStaIncBackend::elmoreDelay(PinId sink_pin, CornerMode mode, RiseFall rf) const {
  if (!syncIfTopologyStale() || !design_.isPinAlive(sink_pin)) return 0.0f;
  const NetId nid = design_.pinNet(sink_pin);
  if (nid == kInvalidId || !design_.isNetAlive(nid)) return 0.0f;
  // A trial swap can change load capacitance without changing the RC tree.
  // Synchronize pending RC edits before acquiring live STA pin pointers.
  const bool dirty_rc = nid < rc_dirty_[0].size() && (rc_dirty_[0][nid] || rc_dirty_[1][nid]);
  const bool live_trial = !trial_stack_.empty() &&
                          (dirty_rc || trial_stack_.back().touched_nets.contains(nid) || !canUseReadOnlyBaseline());
  if (live_trial && dirty_rc) {
    auto* self = const_cast<OpenStaIncBackend*>(this);
    self->trial_stack_.back().sta_mutated_in_trial = true;
    if (!self->syncDesignDeltaToSta({}, {nid}, /*record_in_trial=*/true)) return 0.0f;
  }
  auto resolveDriver = [&](const sta::Pin* load) -> const sta::Pin* {
    const PinId drv = design_.netDriverPin(nid);
    if (drv != kInvalidId && drv < pin_to_sta_.size() && pin_to_sta_[drv]) return pin_to_sta_[drv];
    // OpenSTA also recognizes bidirectional drivers omitted by netDriverPin.
    if (!concrete_net_ || nid >= net_to_sta_.size() || !net_to_sta_[nid]) return nullptr;
    const auto* drivers = concrete_net_->drivers(net_to_sta_[nid]);
    if (!drivers || drivers->empty()) return nullptr;
    for (const sta::Pin* pin : *drivers) {
      if (pin != load) return pin;
    }
    return *drivers->begin();
  };
  if (sink_pin >= pin_to_sta_.size()) return 0.0f;
  const sta::Pin* load_pin = pin_to_sta_[sink_pin];
  const sta::Pin* drv_pin = resolveDriver(load_pin);
  if (!drv_pin || !load_pin) return 0.0f;

  const int cm = modeIdx(mode);
  sta::Scene* sc = sceneFor(mode);
  const sta::MinMax* mm = toStaMinMax(mode);
  sta::Parasitics* par = sc ? sc->parasitics(mm) : late_parasitics_;
  // Fast read-only lookup when this net's RC is clean (avoids full STA trigger on VG queries!)
  if (!live_trial && par && (nid >= rc_dirty_[cm].size() || !rc_dirty_[cm][nid])) {
    if (const sta::Parasitic* pi = par->findPiElmore(drv_pin, toStaRf(rf), mm)) {
      float elmore = 0.0f;
      bool exists = false;
      par->findElmore(pi, load_pin, elmore, exists);
      if (exists && isStaFinite(elmore) && elmore >= 0.0f) return elmore;
    }
  }
  if (!live_trial && !canUseReadOnlyBaseline()) {
    ensureTimingUpdated(/*need_requireds=*/false);
    if (!attached_ || !sta_ || sink_pin >= pin_to_sta_.size()) return 0.0f;
    load_pin = pin_to_sta_[sink_pin];
    drv_pin = resolveDriver(load_pin);
    if (!drv_pin || !load_pin) return 0.0f;
    sc = sceneFor(mode);
    par = sc ? sc->parasitics(mm) : late_parasitics_;
  }
  if (par) {
    const sta::Parasitic* pi = par->findPiElmore(drv_pin, toStaRf(rf), mm);
    if ((live_trial || !pi) && sc && nid < net_to_sta_.size() && net_to_sta_[nid]) {
      if (const sta::Parasitic* pnet = par->findParasiticNetwork(net_to_sta_[nid])) {
        if (!trial_stack_.empty()) {
          auto& frame = const_cast<OpenStaIncBackend*>(this)->trial_stack_.back();
          frame.speculative_elmore_nets.insert(nid);
          frame.sta_mutated_in_trial = true;
        }
        pi = par->reduceToPiElmore(pnet, drv_pin, toStaRf(rf), sc, mm);
      }
    }
    if (pi) {
      float elmore = 0.0f;
      bool exists = false;
      par->findElmore(pi, load_pin, elmore, exists);
      if (exists && isStaFinite(elmore) && elmore >= 0.0f) return elmore;
    }
  }

  // Fallback: inspect wire graph edge delay directly from drv_vertex -> load_vertex
  sta::Graph* graph = sta_->graph();
  sta::Vertex* dv = graph ? graph->pinDrvrVertex(drv_pin) : nullptr;
  sta::Vertex* lv = graph ? graph->pinLoadVertex(load_pin) : pinVertex(sink_pin);
  if (graph && dv && lv && sc) {
    const sta::DcalcAPIndex ap = sc->dcalcAnalysisPtIndex(mm);
    sta::VertexOutEdgeIterator eiter(dv, graph);
    while (eiter.hasNext()) {
      sta::Edge* edge = eiter.next();
      if (edge->isWire() && edge->to(graph) == lv) {
        const float wd = static_cast<float>(graph->wireArcDelay(edge, toStaRf(rf), ap));
        if (isStaFinite(wd) && wd >= 0.0f) return wd;
      }
    }
  }
  return 0.0f;
}

std::vector<PathEndSummary> OpenStaIncBackend::findPathEnds(CornerMode mode,
                                                            uint32_t max_paths) const {
  std::vector<PathEndSummary> out;
  if (!attached_ || !sta_ || max_paths == 0) return out;
  if (prev_paths_cleared_) {
    const_cast<OpenStaIncBackend*>(this)->runIncrementalUpdateImpl(/*need_requireds=*/true);
  } else if (!canUseReadOnlyBaseline()) {
    ensureTimingUpdated(/*need_requireds=*/true);
  }
  if (!attached_) return out;

  const bool is_setup = (mode == CornerMode::kLate);
  const sta::MinMaxAll* mm = is_setup ? sta::MinMaxAll::max() : sta::MinMaxAll::min();
  sta::StringSeq empty_groups;
  sta::PathEndSeq ends = sta_->findPathEnds(
      /*from=*/nullptr,
      /*thrus=*/nullptr,
      /*to=*/nullptr,
      /*unconstrained=*/false,
      scenesFor(mode),
      mm,
      /*group_path_count=*/static_cast<int>(max_paths),
      /*endpoint_path_count=*/1,
      /*unique_pins=*/false,
      /*unique_edges=*/false,
      /*slack_min=*/-sta::INF,
      /*slack_max=*/sta::INF,
      /*sort_by_slack=*/true,
      empty_groups,
      /*setup=*/is_setup,
      /*hold=*/!is_setup,
      /*recovery=*/is_setup,
      /*removal=*/!is_setup,
      /*clk_gating_setup=*/is_setup,
      /*clk_gating_hold=*/!is_setup);

  out.reserve(std::min<size_t>(ends.size(), max_paths));
  for (const sta::PathEnd* pe : ends) {
    if (!pe || out.size() >= max_paths) break;
    const sta::Vertex* end_v = pe->vertex(sta_.get());
    if (!end_v) continue;
    const PinId ep_id = lookupPinId(end_v->pin());
    if (ep_id == kInvalidId) continue;

    PathEndSummary sum;
    sum.endpoint_pin = ep_id;
    sum.mode = mode;
    const sta::RiseFall* end_rf = pe->transition(sta_.get());
    sum.rf = (end_rf == sta::RiseFall::fall()) ? RiseFall::kFall : RiseFall::kRise;
    sum.arrival_s = static_cast<float>(pe->dataArrivalTime(sta_.get()));
    sum.required_s = static_cast<float>(pe->requiredTime(sta_.get()));
    sum.slack_s = static_cast<float>(pe->slack(sta_.get()));

    // Keep the endpoint timing even if a constant-open loop has no launch pin.
    if (const sta::Path* path = pe->path(); canExpandPath(path, sta_.get())) {
      sta::PathExpanded expanded(path, sta_.get());
      const size_t start_idx = expanded.startIndex();
      for (size_t i = start_idx; i < expanded.size(); ++i) {
        const sta::Path* p = expanded.path(i);
        if (!p) continue;
        const sta::Vertex* v = p->vertex(sta_.get());
        if (!v) continue;
        const PinId pid = lookupPinId(v->pin());
        if (pid != kInvalidId) {
          if (sum.path_pins.empty() || sum.path_pins.back() != pid) {
            sum.path_pins.push_back(pid);
          }
        }
      }
    }
    out.push_back(std::move(sum));
  }
  return out;
}

std::vector<SetupDataPath> OpenStaIncBackend::findSetupDataPaths(
    uint32_t max_paths, bool include_non_violating) const {
  std::vector<SetupDataPath> out;
  if (!attached_ || !sta_ || max_paths == 0) return out;
  if (prev_paths_cleared_) {
    const_cast<OpenStaIncBackend*>(this)->runIncrementalUpdateImpl(/*need_requireds=*/true);
  } else if (!canUseReadOnlyBaseline()) {
    ensureTimingUpdated(/*need_requireds=*/true);
  }
  if (!attached_) return out;

  auto hashClockName = [](const sta::Clock* clk) -> uint32_t {
    if (!clk) return 0u;
    uint32_t h = 2166136261u;
    for (unsigned char c : clk->name()) {
      h ^= c;
      h *= 16777619u;
    }
    return (h == 0u) ? 1u : h;
  };

  // Query ONLY setup checks (explicitly excluding recovery/removal/clock-gating checks!).
  const int query_count =
      static_cast<int>(std::max<uint32_t>(max_paths * 4u, max_paths + 64u));
  sta::StringSeq empty_groups;
  sta::PathEndSeq ends = sta_->findPathEnds(
      /*from=*/nullptr,
      /*thrus=*/nullptr,
      /*to=*/nullptr,
      /*unconstrained=*/false,
      scenesFor(CornerMode::kLate),
      sta::MinMaxAll::max(),
      /*group_path_count=*/query_count,
      /*endpoint_path_count=*/1,
      /*unique_pins=*/false,
      /*unique_edges=*/false,
      /*slack_min=*/-sta::INF,
      /*slack_max=*/include_non_violating ? sta::INF : 0.0f,
      /*sort_by_slack=*/true,
      empty_groups,
      /*setup=*/true,
      /*hold=*/false,
      /*recovery=*/false,
      /*removal=*/false,
      /*clk_gating_setup=*/false,
      /*clk_gating_hold=*/false);

  out.reserve(std::min<size_t>(ends.size(), max_paths));
  for (const sta::PathEnd* pe : ends) {
    if (!pe || out.size() >= max_paths) break;
    if (pe->type() != sta::PathEnd::Type::check || pe->isUnconstrained() ||
        pe->isOutputDelay() || pe->isGatedClock()) {
      continue;
    }
    const sta::TimingRole* role = pe->checkRole(sta_.get());
    if (role != sta::TimingRole::setup()) continue;

    const sta::ClockEdge* src_clk_edge = pe->sourceClkEdge(sta_.get());
    const sta::ClockEdge* tgt_clk_edge = pe->targetClkEdge(sta_.get());
    const sta::Clock* src_clk = src_clk_edge ? src_clk_edge->clock() : nullptr;
    const sta::Clock* tgt_clk = tgt_clk_edge ? tgt_clk_edge->clock() : nullptr;
    if (!src_clk || !tgt_clk) continue;

    const sta::Path* path = pe->path();
    const sta::Vertex* end_v = pe->vertex(sta_.get());
    if (!end_v || !canExpandPath(path, sta_.get())) continue;
    const PinId cap_pin = lookupPinId(end_v->pin());
    if (cap_pin == kInvalidId || !design_.isPinAlive(cap_pin) || design_.pinIsIoPort(cap_pin)) {
      continue;
    }

    const float slk_f = static_cast<float>(pe->slack(sta_.get()));
    const float arr_f = static_cast<float>(pe->dataArrivalTime(sta_.get()));
    const float req_f = static_cast<float>(pe->requiredTime(sta_.get()));
    if (!isStaFinite(slk_f) || !isStaFinite(arr_f) || !isStaFinite(req_f)) continue;
    if (!include_non_violating && slk_f >= 0.0f) continue;

    SetupDataPath sdp;
    sdp.capture_data_pin = cap_pin;
    sdp.launch_clock_id = hashClockName(src_clk);
    sdp.capture_clock_id = hashClockName(tgt_clk);
    sdp.cross_clock_domain = (sdp.launch_clock_id != sdp.capture_clock_id);
    if (const sta::Scene* sc = path->scene(sta_.get())) {
      sdp.scene_id = static_cast<uint32_t>(sc->index());
    }
    sdp.slack_s = static_cast<double>(slk_f);
    sdp.data_arrival_s = static_cast<double>(arr_f);
    sdp.data_required_s = static_cast<double>(req_f);
    sdp.is_synchronous = true;
    sdp.is_setup_data_check = true;

    sta::PathExpanded expanded(path, sta_.get());
    const size_t start_idx = expanded.startIndex();
    if (start_idx < expanded.size()) {
      if (const sta::Path* sp = expanded.path(start_idx)) {
        if (const sta::Vertex* sv = sp->vertex(sta_.get())) {
          sdp.launch_data_pin = lookupPinId(sv->pin());
        }
      }
      for (size_t i = start_idx + 1; i < expanded.size(); ++i) {
        const sta::Path* prev_p = expanded.path(i - 1);
        const sta::Path* cur_p = expanded.path(i);
        if (!prev_p || !cur_p) continue;
        const sta::Vertex* pv = prev_p->vertex(sta_.get());
        const sta::Vertex* cv = cur_p->vertex(sta_.get());
        if (!pv || !cv) continue;
        const PinId from_id = lookupPinId(pv->pin());
        const PinId to_id = lookupPinId(cv->pin());
        if (from_id == kInvalidId || to_id == kInvalidId) continue;

        DataPathArc arc;
        arc.from = from_id;
        arc.to = to_id;
        arc.from_rf =
            (prev_p->transition(sta_.get()) == sta::RiseFall::fall()) ? RiseFall::kFall
                                                                      : RiseFall::kRise;
        arc.to_rf =
            (cur_p->transition(sta_.get()) == sta::RiseFall::fall()) ? RiseFall::kFall
                                                                     : RiseFall::kRise;
        const double pa = static_cast<double>(prev_p->arrival());
        const double ca = static_cast<double>(cur_p->arrival());
        arc.derated_delay_s = (std::isfinite(pa) && std::isfinite(ca)) ? (ca - pa) : 0.0;
        const sta::Edge* edge = cur_p->prevEdge(sta_.get());
        const sta::TimingArc* tarc = cur_p->prevArc(sta_.get());
        arc.is_wire = edge ? edge->isWire() : false;
        arc.is_clock_to_q =
            edge && (edge->role() == sta::TimingRole::regClkToQ());
        arc.liberty_arc_id = tarc ? static_cast<uint32_t>(tarc->index()) : 0u;
        sdp.arcs.push_back(arc);
      }
    }
    if (sdp.launch_data_pin == kInvalidId || sdp.arcs.empty()) continue;
    out.push_back(std::move(sdp));
  }
  return out;
}

void OpenStaIncBackend::ensureRequiredsReady() const {
  if (!attached_ || !sta_) return;
  if (prev_paths_cleared_) {
    const_cast<OpenStaIncBackend*>(this)->runIncrementalUpdateImpl(/*need_requireds=*/true);
  } else if (!canUseReadOnlyBaseline()) {
    ensureTimingUpdated(/*need_requireds=*/true);
  }
}

std::vector<PinId> OpenStaIncBackend::allEndpointPins() const {
  std::vector<PinId> out;
  if (!syncIfTopologyStale()) return out;
  ensureRequiredsReady();
  if (!attached_) return out;
  const sta::VertexSet& ep_set = sta_->endpoints();
  out.reserve(ep_set.size());
  std::unordered_set<PinId> seen;
  seen.reserve(ep_set.size() * 2 + 16);
  for (const sta::Vertex* v : ep_set) {
    if (!v || !v->pin()) continue;
    const PinId pid = lookupPinId(v->pin());
    if (pid != kInvalidId && design_.isPinAlive(pid) && seen.insert(pid).second) {
      out.push_back(pid);
    }
  }
  return out;
}

std::vector<TimingFaninArc> OpenStaIncBackend::pinFaninArcs(PinId pin, CornerMode mode) const {
  std::vector<TimingFaninArc> out;
  if (!syncIfTopologyStale() || !sta_->graph() || !sta_->search()) return out;
  if (!canUseReadOnlyBaseline()) {
    ensureTimingUpdated(/*need_requireds=*/false);
    if (!attached_ || !sta_) return out;
  }
  sta::Vertex* v = pinVertex(pin);
  if (!v) return out;

  sta::Graph* graph = sta_->graph();
  sta::Search* search = sta_->search();
  const sta::EvalPred* eval_pred = search->evalPred();
  sta::Scene* sc = sceneFor(mode);
  sta::Mode* sta_mode = sc ? sc->mode() : sta_->cmdMode();
  sta::Sdc* sdc = sta_mode ? sta_mode->sdc() : sta_->cmdSdc();
  if (!sc || !sta_mode || !sdc || !eval_pred) return out;

  const sta::MinMax* mm = toStaMinMax(mode);
  const sta::DcalcAPIndex ap = sc->dcalcAnalysisPtIndex(mm);
  const bool is_late = (mode == CornerMode::kLate);

  std::unordered_map<PinId, size_t> pin_to_idx;
  sta::VertexInEdgeIterator in_it(v, graph);
  while (in_it.hasNext()) {
    sta::Edge* edge = in_it.next();
    if (!edge) continue;
    const sta::TimingRole* role = edge->role();
    if (!role || role->isTimingCheck()) continue;
    sta::Vertex* from_v = edge->from(graph);
    if (!from_v || !from_v->pin()) continue;
    if (!eval_pred->searchFrom(from_v, sta_mode) || !eval_pred->searchThru(edge, sta_mode) ||
        !eval_pred->searchTo(v, sta_mode)) {
      continue;
    }
    const PinId from_id = lookupPinId(from_v->pin());
    if (from_id == kInvalidId || from_id == pin || !design_.isPinAlive(from_id)) continue;

    const bool is_wire = role->isWire();
    const bool is_comb = (role == sta::TimingRole::combinational());
    float best_d = is_late ? kNegInf : kPosInf;
    if (const sta::TimingArcSet* aset = edge->timingArcSet()) {
      for (const sta::TimingArc* arc : aset->arcs()) {
        if (!arc) continue;
        const float d = static_cast<float>(
            search->deratedDelay(from_v, arc, edge, /*is_clk=*/false, mm, ap, sdc));
        if (!isStaFinite(d)) continue;
        best_d = is_late ? std::max(best_d, d) : std::min(best_d, d);
      }
    }
    if (!std::isfinite(best_d)) best_d = 0.0f;

    auto [it, ins] = pin_to_idx.emplace(from_id, out.size());
    if (ins) {
      out.push_back(TimingFaninArc{from_id, std::max(0.0f, best_d), is_wire, is_comb});
    } else {
      auto& prev = out[it->second];
      prev.delay_s = is_late ? std::max(prev.delay_s, std::max(0.0f, best_d))
                             : std::min(prev.delay_s, std::max(0.0f, best_d));
      prev.is_wire = prev.is_wire || is_wire;
      prev.is_combinational = prev.is_combinational || is_comb;
    }
  }
  return out;
}

uint32_t OpenStaIncBackend::pinClockDomainId(PinId pin, CornerMode mode) const {
  if (!attached_ || !sta_ || !sta_->search()) return 0u;
  if (!canUseReadOnlyBaseline()) {
    ensureTimingUpdated(/*need_requireds=*/true);
  }
  sta::Vertex* v = pinVertex(pin);
  if (!v) return 0u;

  const sta::Scene* target_scene = sceneFor(mode);
  const sta::MinMax* target_mm = toStaMinMax(mode);
  float worst_slk = kPosInf;
  const sta::Clock* worst_clk = nullptr;

  sta::VertexPathIterator path_iter(v, sta_.get());
  while (path_iter.hasNext()) {
    const sta::Path* path = path_iter.next();
    if (!path || path->isClock(sta_.get())) continue;
    if (target_scene && path->scene(sta_.get()) != target_scene) continue;
    if (path->minMax(sta_.get()) != target_mm) continue;
    const sta::Clock* clk = path->clock(sta_.get());
    if (!clk) continue;
    const float slk = static_cast<float>(path->slack(sta_.get()));
    if (!isStaFinite(slk)) continue;
    if (!worst_clk || slk < worst_slk) {
      worst_slk = slk;
      worst_clk = clk;
    }
  }
  if (!worst_clk) return 0u;
  uint32_t h = 2166136261u;
  for (unsigned char c : worst_clk->name()) {
    h ^= c;
    h *= 16777619u;
  }
  return (h == 0u) ? 1u : h;
}

bool OpenStaIncBackend::isEndpointPin(PinId pin) const {
  if (!syncIfTopologyStale()) return false;
  sta::Vertex* v = pinVertex(pin);
  return v && sta_->search() && sta_->search()->isEndpoint(v);
}

bool OpenStaIncBackend::isStartpointPin(PinId pin) const {
  if (!syncIfTopologyStale() || !design_.isPinAlive(pin)) return false;
  if (design_.pinIsIoPort(pin)) {
    return design_.pinDir(pin) == PinDir::kInput && !isClockPin(pin);
  }
  sta::Vertex* v = pinVertex(pin);
  const InstId iid = design_.pinInst(pin);
  if (v && iid != kInvalidId && design_.isInstAlive(iid) &&
      isMasterSequential(design_.instMaster(iid)) &&
      design_.pinDir(pin) == PinDir::kOutput) {
    // A register macro can also have independent combinational outputs.
    sta::VertexInEdgeIterator incoming(v, sta_->graph());
    while (incoming.hasNext()) {
      const auto* role = incoming.next()->role();
      if (role == sta::TimingRole::regClkToQ() || role == sta::TimingRole::latchEnToQ()) return true;
    }
  }
  return v && v->isRoot() && !isClockPin(pin);
}

bool OpenStaIncBackend::isClockPin(PinId pin) const {
  if (!syncIfTopologyStale() || pin >= pin_to_sta_.size() || !pin_to_sta_[pin]) return false;
  if (sta_->isClock(pin_to_sta_[pin], late_scene_->mode())) return true;
  if (early_scene_->mode() != late_scene_->mode() &&
      sta_->isClock(pin_to_sta_[pin], early_scene_->mode())) return true;
  if (const sta::LibertyPort* lp = concrete_net_->libertyPort(pin_to_sta_[pin])) {
    if (lp->isClock() || lp->isRegClk() || lp->isClockGateClock()) return true;
  }
  return false;
}

bool OpenStaIncBackend::isClockPin(PinId pin, CornerMode mode) const {
  if (!syncIfTopologyStale() || pin >= pin_to_sta_.size() || !pin_to_sta_[pin]) return false;
  if (sta_->isClock(pin_to_sta_[pin], sceneFor(mode)->mode())) return true;
  if (design_.pinIsIoPort(pin)) return false;
  const auto mid = design_.instMaster(design_.pinInst(pin));
  auto* cell = resolveMasterLibertyCell(mid, modeIdx(mode));
  const auto* port = cell ? cell->findLibertyPort(design_.pinTermName(pin)) : nullptr;
  if (!port) port = concrete_net_->libertyPort(pin_to_sta_[pin]);
  return port && (port->isClock() || port->isRegClk() || port->isClockGateClock());
}

bool OpenStaIncBackend::isClockNet(NetId net) const { return syncIfTopologyStale() && isClockNetEffective(net); }

// ============================================================================
// Design / Clock Constraint Queries
// ============================================================================

float OpenStaIncBackend::primaryClockPeriod() const { return primary_clk_period_s_; }
float OpenStaIncBackend::designMaxSlewLimit() const { return design_max_slew_s_; }
float OpenStaIncBackend::designMaxCapLimit() const { return design_max_cap_f_; }
float OpenStaIncBackend::designMaxFanoutLimit() const { return design_max_fanout_; }

void OpenStaIncBackend::setDesignMaxFanout(float max_fanout) {
  override_max_fanout_ = (max_fanout > 0.0f) ? max_fanout : kPosInf;
  if (attached_ && sta_ && top_inst_ && sta_->cmdSdc()) {
    design_max_fanout_ = std::min(design_max_fanout_, override_max_fanout_);
    if (sta::Cell* top_cell = concrete_net_->cell(top_inst_)) {
      if (std::isfinite(design_max_fanout_)) {
        sta_->setFanoutLimit(top_cell, sta::MinMax::max(), design_max_fanout_, sta_->cmdSdc());
      }
    }
    drv_sets_dirty_ = true;
    metrics_dirty_ = true;
    rollback_baseline_valid_ = false;
    invalidateEndpointCache();
  }
}

// ============================================================================
// Clock / Useful Skew / Parasitic Hooks
// ============================================================================

void OpenStaIncBackend::propagatePhysicalClocks(bool propagated) {
  for (sta::Scene* scene : all_scene_seq_) {
    if (scene != late_scene_ && scene->mode() == late_scene_->mode()) continue;
    for (sta::Clock* clk : scene->sdc()->clocks()) {
      // A virtual clock has no clock tree. Its SDC network latency must
      // survive automatic CTS propagation and later toggles.
      if (!clk || clk->isVirtual()) continue;
      if (propagated) {
        sta_->setPropagatedClock(clk, scene->mode());
      } else {
        sta_->removePropagatedClock(clk, scene->mode());
      }
    }
  }
}

void OpenStaIncBackend::setPropagatedClock(bool propagated) {
  propagated_clock_ = propagated;
  if (!attached_ || !sta_ || !late_scene_) return;
  propagatePhysicalClocks(propagated);
  if (has_generated_clocks_) {
    invalidateGenclksAndArrivals();
  } else {
    genclk_cache_.clear();
  }
  refreshClockNetCache();
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  rollback_baseline_valid_ = false;
  invalidateEndpointCache();
}

void OpenStaIncBackend::setClockLatencyOffset(PinId clk_pin, float delta_s) {
  if (!attached_ || !sta_ || !std::isfinite(delta_s)) return;
  const bool clear = std::abs(delta_s) <= 1e-18f;
  auto it = clk_latency_offsets_.find(clk_pin);
  if (clear && it == clk_latency_offsets_.end()) return;
  if (clk_pin >= pin_to_sta_.size() || !pin_to_sta_[clk_pin]) {
    if (clear) clk_latency_offsets_.erase(clk_pin);
    return;
  }
  sta::Pin* spin = pin_to_sta_[clk_pin];
  if (it == clk_latency_offsets_.end()) {
    ensureTimingUpdated(/*need_requireds=*/false);
    auto* v = pinVertex(clk_pin);
    if (!v) return;
    ClockOffset offset;
    // A raw arrival contains the waveform phase and source insertion.
    // OpenSTA already separates them from network latency for timing checks.
    // Read all tags before writing SDC, which invalidates the search.
    sta::VertexPathIterator paths(v, sta_.get());
    while (paths.hasNext()) {
      const auto* path = paths.next();
      if (!path || !path->isClock(sta_.get())) continue;
      const auto* edge = path->clkEdge(sta_.get());
      const auto* mm = path->minMax(sta_.get());
      auto* scene = path->scene(sta_.get());
      if (!edge || !edge->clock() || !scene || !mm) continue;
      // A shared SDC has a single entry per edge/minmax. If both scenes
      // use that mode, the setup scene owns max and the hold scene owns min.
      if (late_scene_->mode() == early_scene_->mode() &&
          scene != (mm == sta::MinMax::max() ? late_scene_ : early_scene_)) continue;
      auto* mode = scene->mode();
      auto* clock = edge->clock();
      sta::Delay insertion, latency;
      const auto* role = mm == sta::MinMax::max() ? sta::TimingRole::setup()
                                                    : sta::TimingRole::hold();
      sta::PathEnd::checkTgtClkDelay(path, edge, role, sta_.get(), insertion, latency);
      const float base = static_cast<float>(latency);
      if (!isStaFinite(base)) continue;
      auto pos = std::find_if(offset.clocks.begin(), offset.clocks.end(), [&](const auto& c) {
        return c.mode == mode && c.clock == clock;
      });
      if (pos == offset.clocks.end()) {
        auto* sdc = mode->sdc();
        auto& target = offset.clocks.emplace_back(
            OffsetClock{mode, clock, sdc->isPropagatedClock(spin), {}});
        // Only the clock-specific entry will be overwritten. Leave the
        // generic pin latency, clock latency and source insertion intact.
        sta::ClockLatency key(clock, spin);
        const auto* entries = sdc->clockLatencies();
        auto old = entries->find(&key);
        if (old != entries->end()) {
          for (auto* rf : sta::RiseFall::range()) {
            for (auto* side : sta::MinMax::range()) {
              float value = 0.0f;
              bool exists = false;
              (*old)->delay(rf, side, value, exists);
              if (exists) target.values[rf->index()][side->index()].original = value;
            }
          }
        }
        pos = std::prev(offset.clocks.end());
      }
      auto& saved = pos->values[edge->transition()->index()][mm->index()].base;
      if (!std::isfinite(saved) || mm->compare(base, saved)) saved = base;
    }
    if (offset.clocks.empty()) return;
    it = clk_latency_offsets_.emplace(clk_pin, std::move(offset)).first;
  }

  auto& offset = it->second;
  for (const auto& target : offset.clocks) {
    auto* sdc = target.mode->sdc();
    if (clear) sta_->removeClockLatency(target.clock, spin, sdc);
    for (auto* rf : sta::RiseFall::range()) {
      for (auto* side : sta::MinMax::range()) {
        const auto& saved = target.values[rf->index()][side->index()];
        const float value = clear ? saved.original : saved.base + delta_s;
        if (isStaFinite(value)) {
          sta_->setClockLatency(target.clock, spin, rf->asRiseFallBoth(),
                                side->asMinMaxAll(), value, sdc);
          if (concrete_net_) {
            if (const sta::Instance* ci = concrete_net_->instance(spin)) {
              sdc_clock_or_annot_insts_.insert(ci);
            }
          }
        }
      }
    }
    if (clear && target.propagated_pin) sta_->setPropagatedClock(spin, target.mode);
  }
  if (clear) clk_latency_offsets_.erase(it);
  else offset.delta_s = delta_s;
  if (has_generated_clocks_) {
    invalidateGenclksAndArrivals();
  } else {
    genclk_cache_.clear();
  }
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  rollback_baseline_valid_ = false;
  invalidateEndpointCache();
}

void OpenStaIncBackend::setClockLatencyOffsets(
    std::span<const std::pair<PinId, float>> offsets) {
  if (!attached_ || !sta_ || offsets.empty()) return;
  bool need_capture = false;
  for (const auto& [clk_pin, delta_s] : offsets) {
    if (!std::isfinite(delta_s) || std::abs(delta_s) <= 1e-18f) continue;
    if (clk_pin < pin_to_sta_.size() && pin_to_sta_[clk_pin] &&
        !clk_latency_offsets_.count(clk_pin)) {
      need_capture = true;
      break;
    }
  }
  if (need_capture) {
    // Capture baseline latencies for ALL uncached pins in a single STA pass before
    // any sta_->setClockLatency() call invalidates OpenSTA's arrival graph.
    ensureTimingUpdated(/*need_requireds=*/false);
    for (const auto& [clk_pin, delta_s] : offsets) {
      if (!std::isfinite(delta_s) || std::abs(delta_s) <= 1e-18f) continue;
      if (clk_pin >= pin_to_sta_.size() || !pin_to_sta_[clk_pin]) continue;
      if (clk_latency_offsets_.count(clk_pin)) continue;
      sta::Pin* spin = pin_to_sta_[clk_pin];
      auto* v = pinVertex(clk_pin);
      if (!v) continue;
      ClockOffset offset;
      sta::VertexPathIterator paths(v, sta_.get());
      while (paths.hasNext()) {
        const auto* path = paths.next();
        if (!path || !path->isClock(sta_.get())) continue;
        const auto* edge = path->clkEdge(sta_.get());
        const auto* mm = path->minMax(sta_.get());
        auto* scene = path->scene(sta_.get());
        if (!edge || !edge->clock() || !scene || !mm) continue;
        if (late_scene_->mode() == early_scene_->mode() &&
            scene != (mm == sta::MinMax::max() ? late_scene_ : early_scene_)) continue;
        auto* mode = scene->mode();
        auto* clock = edge->clock();
        sta::Delay insertion, latency;
        const auto* role = mm == sta::MinMax::max() ? sta::TimingRole::setup()
                                                    : sta::TimingRole::hold();
        sta::PathEnd::checkTgtClkDelay(path, edge, role, sta_.get(), insertion, latency);
        const float base = static_cast<float>(latency);
        if (!isStaFinite(base)) continue;
        auto pos = std::find_if(offset.clocks.begin(), offset.clocks.end(), [&](const auto& c) {
          return c.mode == mode && c.clock == clock;
        });
        if (pos == offset.clocks.end()) {
          auto* sdc = mode->sdc();
          auto& target = offset.clocks.emplace_back(
              OffsetClock{mode, clock, sdc->isPropagatedClock(spin), {}});
          sta::ClockLatency key(clock, spin);
          const auto* entries = sdc->clockLatencies();
          auto old = entries->find(&key);
          if (old != entries->end()) {
            for (auto* rf : sta::RiseFall::range()) {
              for (auto* side : sta::MinMax::range()) {
                float value = 0.0f;
                bool exists = false;
                (*old)->delay(rf, side, value, exists);
                if (exists) target.values[rf->index()][side->index()].original = value;
              }
            }
          }
          pos = std::prev(offset.clocks.end());
        }
        auto& saved = pos->values[edge->transition()->index()][mm->index()].base;
        if (!std::isfinite(saved) || mm->compare(base, saved)) saved = base;
      }
      if (!offset.clocks.empty()) {
        clk_latency_offsets_.emplace(clk_pin, std::move(offset));
      }
    }
  }
  for (const auto& [clk_pin, delta_s] : offsets) {
    setClockLatencyOffset(clk_pin, delta_s);
  }
}

void OpenStaIncBackend::clearClockLatencyOffsets() {
  if (!attached_ || !sta_) return;
  while (!clk_latency_offsets_.empty()) {
    setClockLatencyOffset(clk_latency_offsets_.begin()->first, 0.0f);
  }
}

float OpenStaIncBackend::clockCpprCredit(PinId launch_clk_pin, PinId capture_clk_pin,
                                         CornerMode mode, RiseFall rf) const {
  if (!attached_ || !sta_ || !sta_->crprEnabled()) return 0.0f;
  ensureTimingUpdated(/*need_requireds=*/false);
  if (!attached_) return 0.0f;
  sta::Vertex* v_launch = pinVertex(launch_clk_pin);
  sta::Vertex* v_capture = pinVertex(capture_clk_pin);
  sta::Graph* graph = sta_->graph();
  if (!v_launch || !v_capture || !graph) return 0.0f;

  // Walk clock-tree fanin chains to find the deepest common ancestor vertex (LCA)
  auto collectAncestors = [&](sta::Vertex* start) -> std::unordered_set<sta::Vertex*> {
    std::unordered_set<sta::Vertex*> anc;
    std::vector<sta::Vertex*> q{start};
    anc.insert(start);
    for (size_t i = 0; i < q.size(); ++i) {
      sta::VertexInEdgeIterator eiter(q[i], graph);
      while (eiter.hasNext()) {
        sta::Edge* e = eiter.next();
        if (e->role() && e->role()->isTimingCheck()) continue;
        sta::Vertex* from = e->from(graph);
        if (from && anc.insert(from).second) q.push_back(from);
      }
    }
    return anc;
  };

  const auto launch_anc = collectAncestors(v_launch);
  sta::Vertex* lca = nullptr;
  sta::Level best_level = -1;
  std::unordered_set<sta::Vertex*> visited{v_capture};
  std::vector<sta::Vertex*> q{v_capture};
  for (size_t i = 0; i < q.size(); ++i) {
    sta::Vertex* cur = q[i];
    if (launch_anc.count(cur) > 0 && cur->level() > best_level) {
      best_level = cur->level();
      lca = cur;
    }
    sta::VertexInEdgeIterator eiter(cur, graph);
    while (eiter.hasNext()) {
      sta::Edge* e = eiter.next();
      if (e->role() && e->role()->isTimingCheck()) continue;
      sta::Vertex* from = e->from(graph);
      if (from && visited.insert(from).second) q.push_back(from);
    }
  }
  if (!lca) return 0.0f;

  const auto& sc = scenesFor(mode);
  const float arr_max =
      static_cast<float>(sta_->arrival(lca, toStaRfBoth(rf), sc, sta::MinMax::max()));
  const float arr_min =
      static_cast<float>(sta_->arrival(lca, toStaRfBoth(rf), sc, sta::MinMax::min()));
  if (!isStaFinite(arr_max) || !isStaFinite(arr_min)) return 0.0f;
  return std::max(0.0f, arr_max - arr_min);
}

void OpenStaIncBackend::setNetRcTree(const NetRcTree& tree) {
  if (!attached_ || tree.net == kInvalidId) return;
  ensureSlotCapacities();
  if (tree.net >= net_to_sta_.size()) return;

  for (auto& frame : trial_stack_) {
    if (tree.net < frame.orig_net_slots && frame.saved_rc.find(tree.net) == frame.saved_rc.end()) {
      frame.saved_rc.emplace(tree.net, captureTrialRcSnapshot(tree.net));
    }
    frame.saved_rc_invalidated = false;
    frame.touched_nets.insert(tree.net);
  }

  const bool valid = !tree.segments.empty() || !tree.node_cap_f.empty();
  auto sp = valid ? std::make_shared<const NetRcTree>(tree) : std::shared_ptr<const NetRcTree>{};
  rc_trees_[0][tree.net] = sp;
  rc_trees_[1][tree.net] = std::move(sp);
  pi_elmore_backups_[0][tree.net].reset();
  pi_elmore_backups_[1][tree.net].reset();
  has_rc_tree_[0][tree.net] = valid ? 1 : 0;
  has_rc_tree_[1][tree.net] = valid ? 1 : 0;
  rc_dirty_[0][tree.net] = 1;
  rc_dirty_[1][tree.net] = split_corner_parasitics_ ? 1 : 0;
  dirty_nets_.insert(tree.net);
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::setNetRcTreeForCorner(CornerMode mode, const NetRcTree& tree) {
  if (!attached_ || tree.net == kInvalidId) return;
  ensureSlotCapacities();
  if (tree.net >= net_to_sta_.size()) return;

  ensureSeparateEarlyParasitics();

  for (auto& frame : trial_stack_) {
    if (tree.net < frame.orig_net_slots && frame.saved_rc.find(tree.net) == frame.saved_rc.end()) {
      frame.saved_rc.emplace(tree.net, captureTrialRcSnapshot(tree.net));
    }
    frame.saved_rc_invalidated = false;
    frame.touched_nets.insert(tree.net);
  }

  const int cm = modeIdx(mode);
  const bool valid = !tree.segments.empty() || !tree.node_cap_f.empty();
  rc_trees_[cm][tree.net] =
      valid ? std::make_shared<const NetRcTree>(tree) : std::shared_ptr<const NetRcTree>{};
  pi_elmore_backups_[cm][tree.net].reset();
  has_rc_tree_[cm][tree.net] = valid ? 1 : 0;
  rc_dirty_[cm][tree.net] = 1;
  dirty_nets_.insert(tree.net);
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

void OpenStaIncBackend::clearNetParasitics(NetId net) {
  if (!attached_ || net >= net_to_sta_.size()) return;
  for (auto& frame : trial_stack_) {
    if (net < frame.orig_net_slots && frame.saved_rc.find(net) == frame.saved_rc.end()) {
      frame.saved_rc.emplace(net, captureTrialRcSnapshot(net));
    }
    frame.saved_rc_invalidated = false;
    frame.touched_nets.insert(net);
  }
  rc_trees_[0][net].reset();
  rc_trees_[1][net].reset();
  pi_elmore_backups_[0][net].reset();
  pi_elmore_backups_[1][net].reset();
  has_rc_tree_[0][net] = 0;
  has_rc_tree_[1][net] = 0;
  rc_dirty_[0][net] = 1;
  rc_dirty_[1][net] = split_corner_parasitics_ ? 1 : 0;
  dirty_nets_.insert(net);
  metrics_dirty_ = true;
  requireds_dirty_ = true;
  if (trial_stack_.empty()) rollback_baseline_valid_ = false;
}

bool OpenStaIncBackend::hasNetRcTree(NetId net) const {
  if (!attached_ || !design_.isNetAlive(net) || net >= net_to_sta_.size()) return false;
  if (has_rc_tree_[0][net] || has_rc_tree_[1][net] || pi_elmore_backups_[0][net] ||
      pi_elmore_backups_[1][net]) {
    return true;
  }
  if (!had_spef_loaded_ || !net_to_sta_[net]) return false;
  const PinId drv = design_.netDriverPin(net);
  auto hasSpef = [&](sta::Parasitics* par, int c) {
    if (!par || rc_dirty_[c][net]) return false;
    if (par->findParasiticNetwork(net_to_sta_[net])) return true;
    auto hasPi = [&](const sta::Pin* pin) {
      for (const auto* rf : sta::RiseFall::range()) {
        for (const auto* mm : sta::MinMax::range()) {
          if (par->findPiElmore(pin, rf, mm)) return true;
        }
      }
      return false;
    };
    const sta::Pin* sta_drv = (drv != kInvalidId && drv < pin_to_sta_.size()) ? pin_to_sta_[drv] : nullptr;
    if (sta_drv && hasPi(sta_drv)) return true;
    if (const auto* drivers = concrete_net_ ? concrete_net_->drivers(net_to_sta_[net]) : nullptr) {
      for (const sta::Pin* pin : *drivers) {
        if (pin && pin != sta_drv && hasPi(pin)) return true;
      }
    }
    return false;
  };
  return hasSpef(late_parasitics_, 0) || (split_corner_parasitics_ && hasSpef(early_parasitics_, 1));
}

}  // namespace ieco
