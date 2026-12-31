// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbLayout.h"
#include "IdbLayerShape.h"
#include "db_design/IdbBlockages.h"
#include "db_design/IdbHalo.h"
#include "db_design/IdbInstance.h"
#include "db_design/IdbNet.h"
#include "db_design/IdbPins.h"
#include "db_design/IdbRegion.h"
#include "db_design/IdbSpecialNet.h"
#include "db_layout/IdbCellMaster.h"
#include "db_layout/IdbCore.h"
#include "db_layout/IdbDie.h"
#include "db_layout/IdbRow.h"
#include "db_layout/IdbSite.h"
#include "db_layout/IdbTerm.h"
#include "ieco/design_view.hpp"
#include "ieco/eco_transaction.hpp"
#include "ieco/event_bus.hpp"

namespace ieco {

namespace idb_eco_detail {

inline Orient fromIdbOrient(idb::IdbOrient o) {
  switch (o) {
    case idb::IdbOrient::kN_R0: return Orient::kN;
    case idb::IdbOrient::kS_R180: return Orient::kS;
    case idb::IdbOrient::kW_R90: return Orient::kW;
    case idb::IdbOrient::kE_R270: return Orient::kE;
    case idb::IdbOrient::kFN_MY: return Orient::kFN;
    case idb::IdbOrient::kFS_MX: return Orient::kFS;
    case idb::IdbOrient::kFW_MX90: return Orient::kFW;
    case idb::IdbOrient::kFE_MY90: return Orient::kFE;
    default: return Orient::kNone;
  }
}

inline idb::IdbOrient toIdbOrient(Orient o) {
  switch (o) {
    case Orient::kN: return idb::IdbOrient::kN_R0;
    case Orient::kS: return idb::IdbOrient::kS_R180;
    case Orient::kW: return idb::IdbOrient::kW_R90;
    case Orient::kE: return idb::IdbOrient::kE_R270;
    case Orient::kFN: return idb::IdbOrient::kFN_MY;
    case Orient::kFS: return idb::IdbOrient::kFS_MX;
    case Orient::kFW: return idb::IdbOrient::kFW_MX90;
    case Orient::kFE: return idb::IdbOrient::kFE_MY90;
    default: return idb::IdbOrient::kN_R0;
  }
}

inline PlacementStatus fromIdbStatus(idb::IdbPlacementStatus s) {
  switch (s) {
    case idb::IdbPlacementStatus::kPlaced: return PlacementStatus::kPlaced;
    case idb::IdbPlacementStatus::kFixed: return PlacementStatus::kFixed;
    case idb::IdbPlacementStatus::kCover: return PlacementStatus::kCover;
    default: return PlacementStatus::kUnplaced;
  }
}

inline idb::IdbPlacementStatus toIdbStatus(PlacementStatus s) {
  switch (s) {
    case PlacementStatus::kPlaced: return idb::IdbPlacementStatus::kPlaced;
    case PlacementStatus::kFixed: return idb::IdbPlacementStatus::kFixed;
    case PlacementStatus::kCover: return idb::IdbPlacementStatus::kCover;
    default: return idb::IdbPlacementStatus::kUnplaced;
  }
}

inline PinDir fromIdbDir(idb::IdbConnectDirection d) {
  switch (d) {
    case idb::IdbConnectDirection::kInput: return PinDir::kInput;
    case idb::IdbConnectDirection::kOutput:
    case idb::IdbConnectDirection::kOutputTriState: return PinDir::kOutput;
    case idb::IdbConnectDirection::kInOut:
    case idb::IdbConnectDirection::kFeedThru: return PinDir::kInout;
    default: return PinDir::kUnknown;
  }
}

inline MasterClass classifyMaster(idb::IdbCellMaster* m) {
  if (!m) return MasterClass::kUnknown;
  if (m->is_core_filler() || m->is_spacer()) return MasterClass::kCoreFiller;
  if (m->get_type() == idb::CellMasterType::kCoreWelltap) return MasterClass::kCoreWelltap;
  if (m->is_endcap()) return MasterClass::kEndcap;
  if (m->is_block()) return MasterClass::kBlock;
  if (m->is_pad() || m->is_pad_filler()) return MasterClass::kPad;
  if (m->is_cover()) return MasterClass::kCover;
  if (m->is_ring()) return MasterClass::kRing;
  if (m->is_core()) return MasterClass::kCore;
  return MasterClass::kUnknown;
}

inline PointDbu transformPinOffset(PointDbu local_pt, SizeDbu master_size, Orient orient) {
  const int32_t x = local_pt.x;
  const int32_t y = local_pt.y;
  const int32_t w = master_size.w;
  const int32_t h = master_size.h;
  switch (orient) {
    case Orient::kN:
    case Orient::kNone: return {x, y};
    case Orient::kS: return {w - x, h - y};
    case Orient::kW: return {h - y, x};
    case Orient::kE: return {y, w - x};
    case Orient::kFN: return {w - x, y};
    case Orient::kFS: return {x, h - y};
    case Orient::kFW: return {y, x};
    case Orient::kFE: return {h - y, w - x};
  }
  return {x, y};
}

inline BoxDbu transformLocalBox(BoxDbu local_box, SizeDbu master_size, Orient orient,
                                PointDbu origin) {
  const PointDbu p1 = transformPinOffset({local_box.xl, local_box.yl}, master_size, orient);
  const PointDbu p2 = transformPinOffset({local_box.xh, local_box.yh}, master_size, orient);
  return {origin.x + std::min(p1.x, p2.x), origin.y + std::min(p1.y, p2.y),
          origin.x + std::max(p1.x, p2.x), origin.y + std::max(p1.y, p2.y)};
}

inline SizeDbu orientedSize(SizeDbu sz, Orient orient) {
  if (isRightAngleOrient(orient)) {
    return {sz.h, sz.w};
  }
  return sz;
}

inline HaloDbu transformHalo(HaloDbu h, Orient orient) {
  switch (orient) {
    case Orient::kN:
    case Orient::kNone: return h;
    case Orient::kS: return {h.right, h.top, h.left, h.bottom};
    case Orient::kFN: return {h.right, h.bottom, h.left, h.top};
    case Orient::kFS: return {h.left, h.top, h.right, h.bottom};
    case Orient::kW: return {h.top, h.left, h.bottom, h.right};
    case Orient::kE: return {h.bottom, h.right, h.top, h.left};
    case Orient::kFW: return {h.bottom, h.left, h.top, h.right};
    case Orient::kFE: return {h.top, h.right, h.bottom, h.left};
  }
  return h;
}

inline void fnv1aHashBytes(uint64_t& h, const void* data, size_t len) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < len; ++i) {
    h ^= static_cast<uint64_t>(bytes[i]);
    h *= 1099511628211ULL;
  }
}

inline void fnv1aHashStr(uint64_t& h, std::string_view sv) {
  const uint64_t sz = sv.size();
  fnv1aHashBytes(h, &sz, sizeof(sz));
  if (!sv.empty()) {
    fnv1aHashBytes(h, sv.data(), sv.size());
  }
}

template <typename T>
inline void fnv1aHashVal(uint64_t& h, const T& val) {
  fnv1aHashBytes(h, &val, sizeof(T));
}

inline bool isPowerOrGroundTerm(idb::IdbTerm* term) {
  if (!term) return false;
  if (term->is_pdn() || term->is_power() || term->is_ground()) return true;
  const auto t = term->get_type();
  return t == idb::IdbConnectType::kPower || t == idb::IdbConnectType::kGround;
}

}  // namespace idb_eco_detail

// ============================================================================
// DesignView::Impl — Compact uint32_t Slot Tables + Tombstone Soft-Delete +
// Nested LIFO Command-Log Undo + Dirty-Tracked O(|dirty|) iDB Flush
// ============================================================================

struct DesignView::Impl {
  struct TermRec {
    std::string name;
    PinDir dir = PinDir::kUnknown;
    PointDbu local_offset;
    bool is_pg = false;
    // Physical metal shapes in master-local coordinates: (routing_layer_index, BoxDbu)
    std::vector<std::pair<int32_t, BoxDbu>> local_shapes;
  };

  struct MasterRec {
    idb::IdbCellMaster* raw = nullptr;
    std::string name;
    std::string site_name;
    SizeDbu size;
    MasterClass master_class = MasterClass::kUnknown;
    bool dont_use = false;
    int8_t lib_sequential = -1;  // -1 uses the LEF fallback, 0/1 override it from Liberty.
    bool lef_sequential = false;
    std::vector<TermRec> terms;
    std::unordered_map<std::string, uint32_t> term_map;
  };

  struct SeqOverrideLayer {
    const void* owner = nullptr;  // Timing backend identity, or nullptr for manual overrides.
    std::vector<int8_t> values;    // Per MasterId: -1 unset, 0 false, 1 true.
  };

  struct InstRec {
    idb::IdbInstance* raw = nullptr;
    std::string name;
    MasterId master_id = kInvalidId;
    PointDbu loc;
    Orient orient = Orient::kN;
    PlacementStatus status = PlacementStatus::kUnplaced;
    HaloDbu raw_halo;
    bool alive = false;
    bool dont_touch = false;
    bool is_sequential = false;
    bool in_idb = false;
    bool dirty_idb = false;
    std::vector<PinId> pins;
  };

  struct NetRec {
    idb::IdbNet* raw = nullptr;
    std::string name;
    bool alive = false;
    bool is_clock = false;
    bool dont_touch = false;
    bool in_idb = false;
    bool dirty_idb = false;
    PinId cached_driver = kInvalidId;
    bool driver_cache_valid = false;
    std::vector<PinId> pins;
  };

  struct PinRec {
    idb::IdbPin* raw = nullptr;
    InstId inst_id = kInvalidId;
    NetId net_id = kInvalidId;
    uint32_t net_pin_idx = kInvalidId;
    std::string pin_name;
    std::string term_name;
    PinDir dir = PinDir::kUnknown;
    PointDbu io_loc;
    std::vector<std::pair<int32_t, BoxDbu>> io_shapes;
    bool is_io = false;
    bool alive = false;
  };

  enum class UndoKind : uint8_t {
    kMoveInst,
    kReplaceMaster,
    kCreateInst,
    kDestroyInst,
    kCreateNet,
    kDestroyNet,
    kConnectPin,
    kDisconnectPin,
    kSetDontTouchInst,
    kSetDontTouchNet,
    kSetDontUseMaster,
    kSetClockNet,
  };

  struct UndoCmd {
    UndoKind kind = UndoKind::kMoveInst;
    uint32_t id = kInvalidId;
    uint32_t aux_id = kInvalidId;
    uint32_t aux_index = 0;
    PointDbu old_loc;
    Orient old_orient = Orient::kNone;
    PlacementStatus old_status = PlacementStatus::kUnplaced;
    bool old_flag = false;
    std::vector<PinId> saved_pins;
    std::vector<std::pair<PinId, PinDir>> saved_pin_dirs;
    struct SavedPinName {
      PinId pid = kInvalidId;
      std::string pin_name;
      std::string term_name;
    };
    std::vector<SavedPinName> saved_pin_names;
  };

  struct TxFrame {
    uint64_t tx_id = 0;
    size_t orig_inst_slots = 0;
    size_t orig_net_slots = 0;
    size_t orig_pin_slots = 0;
    std::vector<UndoCmd> cmds;
    std::unordered_map<NetId, std::vector<PinId>> preserved_pin_orders;
    std::unordered_set<NetId> mutated_nets;
  };

  idb::IdbDesign* idb_design = nullptr;
  idb::IdbLayout* idb_layout = nullptr;
  bool attached = false;
  std::string design_name;

  BoxDbu die_box;
  BoxDbu core_box;
  int32_t dbu_per_micron = 1000;
  int32_t row_height_dbu = 0;
  int32_t site_width_dbu = 0;
  bool has_regions = false;
  std::vector<RowInfo> rows;
  std::vector<RoutingLayerInfo> routing_layers;
  std::unordered_map<std::string, int32_t> routing_layer_name_to_idx;
  std::vector<BoxDbu> placement_blockages;

  std::vector<MasterRec> masters;
  std::vector<SeqOverrideLayer> seq_override_layers;
  std::vector<InstRec> insts;
  std::vector<NetRec> nets;
  std::vector<PinRec> pins;

  std::unordered_map<std::string, MasterId> name_to_master;
  std::unordered_map<std::string, InstId> name_to_inst;
  std::unordered_map<std::string, NetId> name_to_net;

  // O(|dirty|) incremental flush queues
  std::unordered_set<InstId> dirty_flush_insts;
  std::unordered_set<NetId> dirty_flush_nets;
  std::unordered_set<PinId> dirty_floating_pins;

  uint32_t alive_inst_count = 0;
  uint32_t alive_net_count = 0;
  uint64_t next_tx_id = 1;
  uint64_t last_ended_tx_id = 0;
  bool last_ended_tx_committed = false;
  uint64_t committed_tx_count = 0;
  uint64_t rolled_back_tx_count = 0;
  uint64_t last_committed_tx_id = 0;
  uint64_t last_rolled_back_tx_id = 0;
  uint64_t unique_counter = 0;
  uint64_t trial_unique_counter = 0;
  uint64_t trial_domain_gen = 0;
  uint32_t trial_naming_depth = 0;
  std::string trial_naming_tag;
  uint64_t idb_write_epoch = 0;
  uint32_t speculative_no_publish_depth = 0;

  std::vector<TxFrame> tx_stack;
  bool in_rollback = false;

  // Bounded monotonic topology mutation log for O(|tx|) OpenSTA slot reconciliation.
  static constexpr size_t kMaxTopoLogEntries = 65536;
  uint64_t topo_mutation_seq = 0;
  uint64_t topo_log_base_seq = 0;
  std::vector<std::pair<uint64_t, InstId>> topo_inst_log;
  std::vector<std::pair<uint64_t, NetId>> topo_net_log;

  void recordTopoInst(InstId iid) {
    ++topo_mutation_seq;
    if (!topo_inst_log.empty() && topo_inst_log.back().second == iid) {
      topo_inst_log.back().first = topo_mutation_seq;
      return;
    }
    if (topo_inst_log.size() >= kMaxTopoLogEntries) {
      const size_t drop = topo_inst_log.size() / 2;
      topo_log_base_seq = std::max(topo_log_base_seq, topo_inst_log[drop].first);
      topo_inst_log.erase(topo_inst_log.begin(),
                          topo_inst_log.begin() + static_cast<std::ptrdiff_t>(drop));
    }
    topo_inst_log.emplace_back(topo_mutation_seq, iid);
  }
  void recordTopoNet(NetId nid) {
    ++topo_mutation_seq;
    if (!topo_net_log.empty() && topo_net_log.back().second == nid) {
      topo_net_log.back().first = topo_mutation_seq;
      return;
    }
    if (topo_net_log.size() >= kMaxTopoLogEntries) {
      const size_t drop = topo_net_log.size() / 2;
      topo_log_base_seq = std::max(topo_log_base_seq, topo_net_log[drop].first);
      topo_net_log.erase(topo_net_log.begin(),
                         topo_net_log.begin() + static_cast<std::ptrdiff_t>(drop));
    }
    topo_net_log.emplace_back(topo_mutation_seq, nid);
  }

  void clearAll();
  void loadFromIdb();
  SeqOverrideLayer& getOrCreateSeqOverrideLayer(const void* owner);
  void recomputeMasterSequentialOverrides();

  void markInstDirty(InstId iid) {
    if (iid < insts.size()) {
      insts[iid].dirty_idb = true;
      dirty_flush_insts.insert(iid);
    }
  }
  void markNetDirty(NetId nid) {
    if (nid < nets.size()) {
      nets[nid].dirty_idb = true;
      dirty_flush_nets.insert(nid);
    }
  }

  void pushUndo(UndoCmd cmd) {
    if (!in_rollback && !tx_stack.empty()) {
      tx_stack.back().cmds.push_back(std::move(cmd));
    }
  }

  bool isValidInst(InstId id) const { return id < insts.size() && insts[id].alive; }
  bool isValidNet(NetId id) const { return id < nets.size() && nets[id].alive; }
  bool isValidPin(PinId id) const { return id < pins.size() && pins[id].alive; }
  bool isValidMaster(MasterId id) const { return id < masters.size(); }

  PointDbu computePinOffset(const PinRec& p) const;
  PointDbu computePinLocation(const PinRec& p) const;
  std::vector<std::pair<int32_t, BoxDbu>> computePinShapes(const PinRec& p) const;

  static constexpr size_t kSwapPopPinThreshold = 64;
  static constexpr size_t kAutoPreservePinOrderCap = 4096;

  bool rawConnectPin(PinId pid, NetId nid, EventBus& bus, bool record_undo,
                     std::optional<uint32_t> insert_idx = std::nullopt,
                     bool swap_restore = false);
  bool rawDisconnectPin(PinId pid, EventBus& bus, bool record_undo);
  void recomputeNetDriver(NetId nid);

  PinId findBufferSignalInput(MasterId mid) const;
  PinId findBufferSignalOutput(MasterId mid) const;
};

}  // namespace ieco
