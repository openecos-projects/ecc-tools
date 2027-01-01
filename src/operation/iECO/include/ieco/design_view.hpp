// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ieco/eco_transaction.hpp"
#include "ieco/types.hpp"

namespace idb {
class IdbCellMaster;
class IdbDesign;
class IdbInstance;
class IdbLayout;
class IdbNet;
}  // namespace idb

namespace ieco {

class EventBus;

/// Controls whether DesignView / EcoSession may publish edits or PG reconnections to raw iDB.
enum class PublicationPolicy : uint8_t {
  kNormal = 0,
  kSpeculativeNoPublish = 1,
};

/// Public facade over iECO's idb_eco sub-module.
/// Follows the Exclusive Writer Protocol:
///   attach(iDB) -> transactional edits (soft-delete tombstones) -> flushAndDetach().
class DesignView {
 public:
  explicit DesignView(EventBus& bus);
  ~DesignView();

  DesignView(const DesignView&) = delete;
  DesignView& operator=(const DesignView&) = delete;

  // --- Lifecycle ---
  bool attach(idb::IdbDesign* design, idb::IdbLayout* layout);
  bool attachFromCurrentIdm();
  bool flushToIdb();
  /// Incremental O(|dirty|) flush of only modified instances/nets/pins to iDB.
  /// If out_dirty_net_names is non-null, appends deduplicated names of nets synced/removed.
  /// If out_any_idb_mutated is non-null, sets true iff at least one real iDB mutation was written.
  bool flushDirtyToIdb(std::vector<std::string>* out_dirty_net_names = nullptr,
                       bool* out_any_idb_mutated = nullptr);
  /// Monotonic counter incremented on load/resync and whenever flushDirtyToIdb writes real changes.
  uint64_t idbWriteEpoch() const;
  /// Publication isolation guard for speculative trials (P0-B): while speculative mode is active
  /// (depth > 0), flushToIdb / flushDirtyToIdb / reconnectSupplies are blocked and flushAndDetach
  /// rolls back and detaches without mutating raw iDB or PG.
  PublicationPolicy publicationPolicy() const;
  bool isSpeculativeNoPublish() const;
  void pushSpeculativeNoPublish();
  void popSpeculativeNoPublish();

  class ScopedSpeculativeNoPublish {
   public:
    explicit ScopedSpeculativeNoPublish(DesignView& design) : design_(&design) {
      design_->pushSpeculativeNoPublish();
    }
    ~ScopedSpeculativeNoPublish() {
      if (design_) design_->popSpeculativeNoPublish();
    }
    ScopedSpeculativeNoPublish(const ScopedSpeculativeNoPublish&) = delete;
    ScopedSpeculativeNoPublish& operator=(const ScopedSpeculativeNoPublish&) = delete;
    ScopedSpeculativeNoPublish(ScopedSpeculativeNoPublish&& other) noexcept
        : design_(other.design_) {
      other.design_ = nullptr;
    }

   private:
    DesignView* design_ = nullptr;
  };

  void flushAndDetach();
  void detach();
  bool resyncFromIdb();
  bool isAttached() const;

  // --- Read Queries ---
  uint32_t numInstSlots() const;
  uint32_t numNetSlots() const;
  uint32_t numPinSlots() const;
  uint32_t numMasters() const;
  uint32_t aliveInstCount() const;
  uint32_t aliveNetCount() const;

  bool isInstAlive(InstId inst) const;
  bool isNetAlive(NetId net) const;
  bool isPinAlive(PinId pin) const;

  std::string_view instName(InstId inst) const;
  std::string_view netName(NetId net) const;
  std::string_view pinName(PinId pin) const;
  std::string_view pinTermName(PinId pin) const;
  std::string_view masterName(MasterId master) const;

  InstId findInst(std::string_view name) const;
  NetId findNet(std::string_view name) const;
  MasterId findMaster(std::string_view name) const;
  PinId findInstPin(InstId inst, std::string_view term_name) const;

  std::string makeUniqueInstName(std::string_view prefix) const;
  std::string makeUniqueNetName(std::string_view prefix) const;

  std::string_view designName() const;
  BoxDbu dieBox() const;
  BoxDbu coreBox() const;
  int32_t dbuPerMicron() const;
  int32_t rowHeightDbu() const;
  int32_t siteWidthDbu() const;
  const std::vector<RowInfo>& rows() const;
  const std::vector<RoutingLayerInfo>& routingLayers() const;
  const std::vector<BoxDbu>& placementBlockages() const;
  bool hasRegions() const;

  PointDbu instLocation(InstId inst) const;
  Orient instOrient(InstId inst) const;
  PlacementStatus instStatus(InstId inst) const;
  MasterId instMaster(InstId inst) const;
  BoxDbu instBBox(InstId inst) const;
  HaloDbu instHalo(InstId inst) const;
  bool isInstFixed(InstId inst) const;
  bool isInstPlaced(InstId inst) const;
  bool isInstDontTouch(InstId inst) const;
  bool isInstSequential(InstId inst) const;

  SizeDbu masterSize(MasterId master) const;
  MasterClass masterClass(MasterId master) const;
  std::string_view masterSiteName(MasterId master) const;
  std::vector<std::string> masterTermNames(MasterId master) const;
  bool isMasterCore(MasterId master) const;
  bool isMasterFiller(MasterId master) const;
  bool isMasterEndcap(MasterId master) const;
  bool isMasterWelltap(MasterId master) const;
  bool isMasterBlock(MasterId master) const;
  bool isMasterPad(MasterId master) const;

  bool isInstProtected(InstId inst) const;
  bool isClockNet(NetId net) const;
  bool isDontTouchNet(NetId net) const;
  bool isDontUseMaster(MasterId master) const;

  std::vector<PinId> instPins(InstId inst) const;
  std::vector<PinId> netPins(NetId net) const;
  PinId netDriverPin(NetId net) const;
  InstId pinInst(PinId pin) const;
  NetId pinNet(PinId pin) const;
  PinDir pinDir(PinId pin) const;
  PointDbu pinOffset(PinId pin) const;
  PointDbu pinLocation(PinId pin) const;
  /// Physical pin metal shapes transformed to die coordinates: (routing_layer_index, BoxDbu).
  std::vector<std::pair<int32_t, BoxDbu>> pinShapes(PinId pin) const;
  bool pinIsIoPort(PinId pin) const;

  // --- Atomic Low-Level Transactional Primitives ---
  InstId createInst(std::string_view name, MasterId master, PointDbu loc,
                    Orient orient = Orient::kN,
                    PlacementStatus status = PlacementStatus::kPlaced);
  bool destroyInst(InstId inst);
  NetId createNet(std::string_view name, bool is_clock = false);
  bool destroyNet(NetId net);
  bool connectPin(PinId pin, NetId net);
  bool disconnectPin(PinId pin);

  // --- High-Level Transactional ECO Primitives ---
  bool replaceMaster(InstId inst, MasterId target_master);
  bool moveInst(InstId inst, PointDbu loc, Orient orient,
                PlacementStatus status = PlacementStatus::kPlaced);
  BufferInsertionResult insertBuffer(NetId net, std::span<const PinId> loads,
                                     MasterId buf_master,
                                     const BufferInsertionOptions& opts = {});
  bool removeBuffer(InstId buf_inst);
  BufferTreeEdits applyBufferTree(const BufferTreePlan& plan,
                                  const BufferInsertionOptions& naming = {});
  bool swapEquivalentPins(InstId inst, PinId pin_a, PinId pin_b);
  InstId cloneInst(InstId orig, std::span<const PinId> moved_loads, PointDbu loc,
                   std::string_view name_prefix = "eco_clone");
  ConeEdit replaceCone(std::span<const InstId> old_cone, const MappedCone& new_cone);

  void setDontTouchInst(InstId inst, bool flag);
  void setDontTouchNet(NetId net, bool flag);
  void setDontUseMaster(MasterId master, bool flag);
  // Manual overrides take priority over all timing backends.
  void setMasterSequential(MasterId master, bool is_seq);
  // Replace one owner's values by MasterId (-1 unset, 0 false, 1 true). The oldest
  // attached backend modeling each master wins. nullptr identifies manual overrides.
  void setMasterSequentialOverrides(const void* owner, std::span<const int8_t> overrides);
  void clearMasterSequentialOverrides(const void* owner);
  // Remove all manual and backend overrides, restoring the LEF clock-pin heuristic.
  void clearMasterSequentialOverrides();
  void setClockNet(NetId net, bool flag);

  // Speculative trial naming isolation: while active, makeUniqueInstName / makeUniqueNetName
  // allocate from an independent monotonic trial counter so rolled-back or shadow trials
  // NEVER mutate the persistent unique_counter or perturb downstream persistent names!
  class ScopedTrialNaming {
   public:
    explicit ScopedTrialNaming(DesignView& design, std::string_view tag = "");
    ~ScopedTrialNaming();
    ScopedTrialNaming(const ScopedTrialNaming&) = delete;
    ScopedTrialNaming& operator=(const ScopedTrialNaming&) = delete;

   private:
    DesignView& design_;
    bool active_ = false;
  };
  void pushTrialNamingDomain(std::string_view tag = "");
  void popTrialNamingDomain();
  bool inTrialNamingDomain() const;
  uint64_t uniqueNameCounter() const;

  // --- Physical & Supply Invariants ---
  uint32_t reconnectSupplies();
  uint32_t markExternalPadOnlyNetsDontTouch();
  uint64_t computeStructureHash() const;

  // --- GPU CSR Bridge ---
  PlacementCsrSnapshot exportPlacementCsr() const;
  void writeBackCoordinates(std::span<const float> x, std::span<const float> y,
                            std::span<const InstId> node_to_inst_id);

  // --- Raw iDB Accessors (for intra-ecc-tools bridges & read-only inspection) ---
  idb::IdbDesign* rawIdbDesign() const;
  idb::IdbLayout* rawIdbLayout() const;
  idb::IdbInstance* rawIdbInstance(InstId inst) const;
  idb::IdbNet* rawIdbNet(NetId net) const;
  idb::IdbCellMaster* rawIdbMaster(MasterId master) const;

  // Internal transaction hooks used by EcoTransaction.
  uint64_t beginTransaction();
  void preserveNetPinOrder(uint64_t tx_id, NetId net);
  void commitTransaction(uint64_t tx_id);
  void rollbackTransaction(uint64_t tx_id);
  uint64_t currentTransactionId() const;
  uint64_t lastEndedTransactionId() const;
  bool lastEndedTransactionCommitted() const;
  uint64_t activeTransactionId() const;
  size_t activeTransactionCmdCount() const;
  uint64_t committedTxCount() const;
  uint64_t rolledBackTxCount() const;
  uint64_t lastCommittedTxId() const;
  uint64_t lastRolledBackTxId() const;

  // Sparse topology mutation log (inst create/destroy/replaceMaster, net create/destroy/connect/disconnect/clock).
  uint64_t topologyMutationSeq() const;
  bool collectTopologyMutationsSince(uint64_t& since_seq,
                                     std::vector<InstId>& out_insts,
                                     std::vector<NetId>& out_nets) const;

  EventBus& eventBus() { return bus_; }

 private:
  friend class EcoTransaction;
  struct Impl;
  EventBus& bus_;
  Impl* impl_ = nullptr;
};

}  // namespace ieco
