// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "ieco/types.hpp"

namespace ieco {

class DesignView;

/// Nested LIFO transaction over iECO's tombstone/command-log journal.
/// Uncommitted transactions roll back automatically on destruction.
class EcoTransaction {
 public:
  explicit EcoTransaction(DesignView& design);
  ~EcoTransaction();

  EcoTransaction(const EcoTransaction&) = delete;
  EcoTransaction& operator=(const EcoTransaction&) = delete;
  EcoTransaction(EcoTransaction&&) = delete;
  EcoTransaction& operator=(EcoTransaction&&) = delete;

  bool active() const { return active_; }

  /// Snapshot a net's exact pin order before structural edits; restored identically
  /// on rollback() while pausing external GR callbacks so FLUTE/Steiner tie-breaking
  /// stays deterministic.
  void preserveNetPinOrder(NetId net);

  /// Sorted unique nets affected by this active transaction, including committed
  /// children. For clients that pause callbacks, read immediately before commit.
  std::vector<NetId> affectedNets() const;

  /// Nets touched by moves or structural edits, even if also touched by a master swap.
  std::vector<NetId> nonReplaceAffectedNets() const;
  /// Sorted unique instances with master replacements in the active frame.
  std::vector<InstId> replacedInsts() const;

  void commit();
  void rollback();

 private:
  DesignView& design_;
  uint64_t tx_id_ = 0;
  bool active_ = false;
};

struct BufferInsertionOptions {
  std::optional<PointDbu> location;
  std::string buffer_name_prefix = "eco_buf";
  std::string net_name_prefix = "eco_net";
};

enum class BufferInsertionStatus : uint8_t {
  kSuccess = 0,
  kInvalidNet,
  kInvalidBufferMaster,
  kMissingDriver,
  kInvalidLoad,
  kInsertionFailed,
};

struct BufferInsertionResult {
  BufferInsertionStatus status = BufferInsertionStatus::kInsertionFailed;
  std::string message;
  InstId buffer = kInvalidId;
  PinId input_pin = kInvalidId;
  PinId output_pin = kInvalidId;
  NetId input_net = kInvalidId;
  NetId output_net = kInvalidId;
  std::vector<NetId> affected_nets;

  bool ok() const { return status == BufferInsertionStatus::kSuccess; }
  explicit operator bool() const { return ok(); }
};

struct BufferTreeNode {
  MasterId master = kInvalidId;
  PointDbu location;
  std::vector<PinId> loads;
  std::vector<std::size_t> children;
};

struct BufferTreePlan {
  NetId net = kInvalidId;
  std::vector<BufferTreeNode> nodes;
  std::optional<MasterId> driver_replacement;
};

struct BufferTreeEdits {
  std::vector<BufferInsertionResult> insertions;
  std::vector<std::size_t> roots;
  bool driver_replaced = false;
  bool ok = false;
};

/// Mapped combinational cone produced by AbcConeBridge and spliced into iDB via iECO.
struct MappedConeNode {
  MasterId master = kInvalidId;
  PointDbu location;
  std::string name_hint;
  /// Pairs of (port_name, signal_index) where signal_index < num_inputs indexes
  /// MappedCone::input_nets and signal_index >= num_inputs indexes internal/output nodes.
  std::vector<std::pair<std::string, uint32_t>> input_connections;
  std::string output_port_name;
};

struct MappedCone {
  std::vector<NetId> input_nets;
  std::vector<NetId> output_nets;
  std::vector<uint32_t> output_driver_signals;
  std::vector<MappedConeNode> nodes;
  std::string name_prefix = "resyn";
};

struct ConeEdit {
  bool ok = false;
  std::string message;
  std::vector<InstId> created_insts;
  std::vector<NetId> created_nets;
  std::vector<InstId> removed_insts;
  std::vector<NetId> removed_nets;
};

}  // namespace ieco
