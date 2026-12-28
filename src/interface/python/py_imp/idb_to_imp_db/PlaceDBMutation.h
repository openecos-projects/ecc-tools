/**
 * @file   PlaceDBMutation.h
 * @brief  Native sizing and buffer transactions on the iDB design, without Python types
 *
 * The bodies of PyPlaceDB::applySizing, PyPlaceDB::applyBufferActions and
 * PyPlaceDB::applyBufferRemovals: all-or-nothing preflight, master replacement
 * or buffer insertion/removal with journal rollback and targeted connectivity
 * checks. Node ids index the node_names of the PlaceDB snapshot the caller
 * built. PyPlaceDB converts the summaries to Python dicts; native callers use
 * them directly.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace idm {
class DataManager;
}

namespace python_interface {

struct PlaceDB;

/// One rejected action: index into the request and reason.
struct SizingRejection
{
  int index;
  std::string reason;
};

/// The summary dict PyPlaceDB::applySizing returns, field for field.
struct SizingSummary
{
  bool ok = false;
  std::size_t accepted_count = 0;
  std::size_t failed_count = 0;
  std::vector<std::string> committed_instance_names;
  std::vector<SizingRejection> rejected_actions;
  bool requires_refresh = false;
  std::string message;
};

/// Replace the masters of cell_ids (indices into node_names) with
/// target_master_names. If geometry is non-null, its master names, cell sizes
/// and pin offsets for committed cell_ids are refreshed in place from iDB.
SizingSummary applySizing(idm::DataManager* db, const std::vector<std::string>& node_names, const std::vector<int>& cell_ids,
                          const std::vector<std::string>& target_master_names, PlaceDB* geometry = nullptr);

/// One buffer insertion: a buffer of buffer_master_name at (x, y) DBU
/// between the driver of net_name and its load_pin_names partition. The
/// segment fields order ancestors before descendants on one original edge.
struct BufferAction
{
  /// Set by a caller that could not decode the request; reported as the
  /// rejection reason before any other check.
  std::string invalid_reason;
  std::string action_kind = "buffer_insert";
  std::string net_name;
  std::string driver_pin_name;
  std::vector<std::string> load_pin_names;
  /// Set when downstream_pin_names could not be decoded; reported where the
  /// load partition is checked.
  std::string load_pin_names_invalid_reason;
  std::string buffer_master_name;
  /// Empty when the coordinate is not a finite integer DBU value.
  std::optional<int32_t> x;
  std::optional<int32_t> y;
  int32_t segment_tree_depth = -1;
  int32_t segment_parent_node_id = -1;
  int32_t segment_child_node_id = -1;
  double segment_split_ratio = 0.0;
};

/// The summary dict PyPlaceDB::applyBufferActions returns, without the
/// request digest fields.
struct BufferSummary
{
  std::string status = "failed";
  bool ok = false;
  std::size_t accepted_count = 0;
  std::size_t failed_count = 0;
  std::vector<std::string> committed_buffer_instance_names;
  std::vector<std::string> committed_downstream_net_names;
  std::vector<std::string> moved_load_pin_names;
  std::vector<SizingRejection> rejected_actions;
  bool topology_mutated = false;
  bool requires_refresh = false;
  std::string message;
};

/// Insert the buffers of actions as one transaction: all-or-nothing
/// preflight, ancestor-first insertion with journal rollback, dirty-net
/// connectivity check and net-name canonicalization. On success the caller's
/// PlaceDB snapshot must be rebuilt before reuse.
BufferSummary applyBufferActions(idm::DataManager* db, const std::vector<BufferAction>& actions);

/// One non-inverting buffer removal request.
struct BufferRemovalAction
{
  /// Set by a caller that could not decode the request; reported as the
  /// rejection reason before any other check.
  std::string invalid_reason;
  std::string action_kind = "buffer_remove";
  std::string instance_name;
  std::string buffer_master_name;
  std::string net_name;
  std::string downstream_net_name;
};

/// The summary dict PyPlaceDB::applyBufferRemovals returns.
struct BufferRemovalSummary
{
  std::string status = "failed";
  bool ok = false;
  std::size_t accepted_count = 0;
  std::size_t removed_count = 0;
  std::size_t failed_count = 0;
  std::vector<std::string> removed_buffer_instance_names;
  std::vector<std::string> removed_net_names;
  std::vector<std::string> survivor_net_names;
  std::vector<std::string> removed_downstream_net_names;
  std::vector<std::string> merged_load_pin_names;
  std::vector<SizingRejection> rejected_actions;
  bool topology_mutated = false;
  bool requires_refresh = false;
  std::string message;
};

/// Remove the non-inverting buffers of actions as one transaction:
/// all-or-nothing preflight, downstream-first removal with OpenROAD port-net
/// survivor rule, journal rollback, survivor connectivity check and net-name
/// canonicalization.
BufferRemovalSummary applyBufferRemovals(idm::DataManager* db, const std::vector<BufferRemovalAction>& actions);

}  // namespace python_interface
