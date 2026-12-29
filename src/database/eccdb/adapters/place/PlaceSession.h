// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "common/GeometryTypes.h"
#include "context/DatabaseContext.h"
#include "design/Orientation.h"

namespace eccdb {

class ChipSession;
class BufferMasterResolver;
enum class LibraryCellMasterType : uint8_t;

struct PlaceOptions
{
  bool include_m2_pg_rail_blockage = false;
  bool include_m2_pg_rail_density = false;
  bool with_routability = false;
  bool timing_model_only = false;
  // Pre-CTS repair may reuse structural timing checks only for ideal clocks.
  bool ideal_clock_model_only = false;
  // Rebuilt timing carriers group pins in connectivity order. Native placement
  // visits each instance in LEF terminal order. Neither changes pin IDs.
  bool rebuild_timing_carrier = false;
  // Persist the connection order at global writeback for downstream GR.
  bool publish_pin_order = false;
  int grid_x = 512;
  int grid_y = 512;
  int threads = 1;
  std::vector<std::string> liberty_paths;
  std::string sdc_path;
  std::string spef_path;
  std::string hierarchy_verilog;
  std::string work_dir;
  std::string signal_rc_layer;
};

using PlaceColumnData
    = std::variant<std::vector<float>, std::vector<double>, std::vector<int32_t>, std::vector<int64_t>, std::vector<uint8_t>>;
struct PlaceColumn
{
  PlaceColumnData data;
  std::vector<std::size_t> dimensions;
};

using PlaceScalar = std::variant<int32_t, double, std::string>;
struct PlaceTable
{
  std::vector<std::optional<std::pair<std::string, std::string>>> buffer_master_pins;
  std::map<std::string, PlaceScalar> scalars;
  std::map<std::string, std::vector<std::string>> strings;
  std::map<std::string, PlaceColumn> columns;
  std::map<std::string, std::shared_ptr<PlaceTable>> tables;

  template <class T>
  std::vector<T>& column(const std::string& name, std::vector<std::size_t> dimensions = {})
  {
    auto [it, created] = columns.try_emplace(name, PlaceColumn{std::vector<T>{}, std::move(dimensions)});
    return std::get<std::vector<T>>(it->second.data);
  }
};

struct PlaceBufferAction
{
  std::string action_id;
  std::string parent_action_id;
  std::string source_net;
  std::string instance_name;
  std::string net_name;
  std::string master;
  std::string input_pin;
  std::string output_pin;
  std::vector<std::string> sink_pins;
  Point position;
  std::string driver_pin;
};

struct PlaceBufferRemoval
{
  std::string instance_name, master, input_pin, output_pin, upstream, downstream;
};

class PlaceSession final : private DatabaseObserver
{
 public:
  explicit PlaceSession(std::shared_ptr<ChipSession> db, PlaceOptions options = {});
  ~PlaceSession() override;

  std::shared_ptr<PlaceTable> physicalTable(bool fresh = false);
  std::shared_ptr<PlaceTable> refreshTiming(const std::string& mode);
  std::shared_ptr<PlaceTable> computeEgrCongestion(int grid_x, int grid_y, const std::string& method, const std::string& stage,
                                                   const std::string& resolve_congestion);
  // "global" truncates continuous placement to DBU and uses the next row's
  // orientation for standard cells. "row" rounds and matches only exact rows.
  std::size_t applyPlacement(std::span<const double> x, std::span<const double> y, const std::string& orient_mode,
                             std::span<const uint8_t> target_mask = {});
  std::size_t applySizing(std::span<const int32_t> nodes, std::span<const std::string> masters);
  std::size_t applyBufferActions(std::span<const PlaceBufferAction> actions, const std::string& digest);
  std::size_t removeBufferActions(std::span<const std::string> instance_names);
  std::size_t removeBufferActions(std::span<const PlaceBufferRemoval> actions);
  void validateBufferInsert(const PlaceBufferAction& action, const std::string& input_net);
  static std::string bufferActionDigest(std::span<const PlaceBufferAction> actions);

 private:
  static bool macro(LibraryCellMasterType type);
  static bool pad(LibraryCellMasterType type);
  struct LibertyInputs;
  BufferMasterResolver bufferResolver();
  void afterChange(const DatabaseChange& change) noexcept override;
  std::shared_ptr<PlaceTable> physicalTableLocked();
  std::shared_ptr<PlaceTable> buildPhysical();
  void buildRoutability(PlaceTable& table);
  std::shared_ptr<PlaceTable> refreshTimingLocked(const std::string& mode);

  std::shared_ptr<ChipSession> _db;
  PlaceOptions _options;
  std::mutex _mutex;
  std::atomic<bool> _physical_dirty{true};
  std::atomic<bool> _topology_dirty{true};
  // A block or pad initially unplaced in this session stays movable across
  // snapshots. A new session treats already placed blocks and pads as obstacles.
  std::unordered_set<uint64_t> _movable_blocks_and_pads;
  std::vector<DesignInstanceId> _node_to_instance;
  std::vector<std::pair<int32_t, DesignOrientation>> _rows;
  std::shared_ptr<PlaceTable> _physical;
  std::shared_ptr<LibertyInputs> _liberty;
  std::shared_ptr<PlaceTable> _timing;
  uint64_t _timing_revision = 0;
  uint64_t _sizing_base_revision = 0;
  uint64_t _sizing_revision = 0;
  std::vector<DesignInstanceId> _sizing_instances;

  // Track connection order privately until a full global writeback. The
  // netlist's reverse index can swap the last pin into a vacated slot.
  struct NetPinOrder
  {
    NetPinOrder() = default;
    NetPinOrder(std::span<const DesignInstanceTermId> pins, const NetPinOrder* previous);

    std::unordered_map<uint64_t, std::size_t> rank;
    std::size_t next = 0;

    std::size_t operator()(DesignInstanceTermId pin) const
    {
      const auto it = rank.find(pin.packed());
      return it == rank.end() ? next : it->second;
    }
  };
  using PinOrders = std::map<DesignEntity, NetPinOrder>;
  NetPinOrder& stagePinOrder(PinOrders& staged, DesignNetId net) const;
  void publishPinOrders(PinOrders& staged, std::span<const DesignEntity> retired = {}) noexcept;
  PinOrders _carrier_pin_order;

  // Reconnecting a detached sink appends it, losing its original pin ID in
  // the placement table. Keep the source order until its inventory returns.
  struct SplitOrder
  {
    std::vector<DesignInstanceTermId> pins;
    std::vector<DesignBlockTermId> ports;
    NetPinOrder carrier;
  };
  std::map<DesignEntity, SplitOrder> _split_orders;
};

}  // namespace eccdb
