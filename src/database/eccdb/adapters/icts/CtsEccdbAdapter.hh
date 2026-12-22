// SPDX-License-Identifier: MulanPSL-2.0
//
// iCTS' native EccDB boundary.  This adapter deliberately keeps iCTS' local
// clock-tree model intact: it only projects physical EccDB objects in and
// commits the completed tree through EccDB services.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "CtsDesignSource.hh"

namespace eccdb {
class DatabaseContext;
}

namespace idb {
class LibCell;
class LibLibrary;
}

namespace icts {
class Clock;
class Design;
class Pin;
}

namespace eccdb::adapter::icts {

using CtsLibertyCellLookup = std::function<idb::LibCell*(const std::string&)>;

class CtsEccdbAdapter final : public ::icts::CtsDesignSource
{
 public:
  explicit CtsEccdbAdapter(DatabaseContext& context, CtsLibertyCellLookup liberty_cell_lookup = {}, std::string sdc_path = {},
                           std::vector<idb::LibLibrary*> liberty_libraries = {}, std::optional<std::string> routing_anchor_name = std::string{}, int thread_number = 4);

  CtsEccdbAdapter(const CtsEccdbAdapter&) = delete;
  CtsEccdbAdapter(CtsEccdbAdapter&&) = delete;
  auto operator=(const CtsEccdbAdapter&) -> CtsEccdbAdapter& = delete;
  auto operator=(CtsEccdbAdapter&&) -> CtsEccdbAdapter& = delete;
  ~CtsEccdbAdapter() = default;

  [[nodiscard]] auto clockMaster(const std::string& name) const -> std::optional<::icts::ClockMaster> override;
  [[nodiscard]] auto clockMasterNames() const -> std::vector<std::string> override;
  [[nodiscard]] auto workerCount() const noexcept -> int override { return _thread_number; }
  [[nodiscard]] auto isDesignReady() const noexcept -> bool override;
  [[nodiscard]] auto isLayoutReady() const noexcept -> bool override;
  [[nodiscard]] auto readClockData(const std::string& work_dir) const -> ::icts::SdcClockData override;
  [[nodiscard]] auto findLibertyCell(const std::string& cell_master) const -> idb::LibCell* override;
  [[nodiscard]] auto clockInstanceConnections(const std::string& instance) const -> std::optional<::icts::ClockInstanceConnections> override;
  [[nodiscard]] auto clockInputConnections(const std::string& instance, const std::string& port) const
      -> std::optional<::icts::ClockInputConnections> override;
  [[nodiscard]] auto clockNetPinNames(const std::string& name) const -> std::optional<std::vector<std::string>> override;
  [[nodiscard]] auto countClockNetDrivers(const std::string& name) const -> std::size_t override;
  [[nodiscard]] auto hasPreexistingNetRouting(const std::string& name) const -> bool override;
  [[nodiscard]] auto hasPreexistingClockEditName(const std::string& instance, const std::string& net) const -> bool override;
  [[nodiscard]] auto hasSignalTrunk(const std::string& name) const -> bool override;
  [[nodiscard]] auto isPreexistingRoutedNet(const std::string& name) const -> bool override;
  [[nodiscard]] auto queryDbUnit() const -> std::optional<int32_t> override;
  [[nodiscard]] auto withinCore(int32_t point_x, int32_t point_y) const -> std::optional<bool> override;
  [[nodiscard]] auto queryInstGeometry(const std::string& inst_name) const -> std::optional<::icts::WrapperCellGeometry> override;
  [[nodiscard]] auto collectLogicCellGeometries() const -> std::vector<::icts::WrapperCellGeometry> override;
  [[nodiscard]] auto queryCellHeightUm(const std::string& cell_master) const -> std::optional<double> override;
  [[nodiscard]] auto queryCellAreaUm2(const std::string& cell_master) const -> std::optional<double> override;
  [[nodiscard]] std::optional<double> querySupplyVoltage() const;
  [[nodiscard]] auto queryWireResistance(int routing_layer, double length_um, std::optional<double> wire_width_um) const
      -> std::optional<double> override;
  [[nodiscard]] auto queryWireCapacitanceProfile(int routing_layer, double length_um, std::optional<double> wire_width_um) const
      -> std::optional<::icts::Wrapper::WireCapacitanceProfile> override;

  [[nodiscard]] auto traceSdcClocks(const ::icts::SdcClockTraceInput& input) const -> ::icts::ClockTraceBuild override;
  [[nodiscard]] auto timingSnapshot(std::string& diagnostic) const -> std::shared_ptr<const ::icts::CtsTimingSnapshot> override;
  [[nodiscard]] auto signalRoutingAnchor() const -> std::string_view override { return _routing_anchor_name; }
  [[nodiscard]] auto signalRoutingAuthority(std::string_view anchor_name, std::optional<unsigned> anchor_level = {}) const
      -> ::icts::WrapperSignalRoutingAuthority override;
  auto readTraceClockTargets(::icts::Design& design, const std::vector<::icts::ClockTraceClockTarget>& clock_targets) -> bool override;
  [[nodiscard]] auto writeClocks(::icts::Design& design, const std::vector<::icts::Clock*>& clocks,
                                 const ::icts::ClockWireTechnology* technology = nullptr, std::span<const ::icts::FastStaParasiticNetFact> routes = {},
                                 ::icts::Wrapper* wrapper = nullptr) -> ::icts::WrapperWriteSummary override;

  // Geometry hooks
  [[nodiscard]] auto queryInstOrientation(const std::string& name) const -> std::optional<::icts::CellOrientation> override;
  [[nodiscard]] auto queryClockPlacementEnvironment(bool footprints_only) const -> std::optional<::icts::CellPlacementEnvironment> override;
  [[nodiscard]] auto queryFenceRegions() const -> std::optional<std::vector<::icts::PlacementFenceRegion>> override;
  [[nodiscard]] auto queryCellMasterGeometry(const std::string& master_name) const -> std::optional<::icts::WrapperCellMasterGeometry> override;
  [[nodiscard]] auto queryClockBufferGeometry(const std::string& master, const std::string& input, const std::string& output) const -> std::optional<::icts::WrapperClockBufferGeometry> override;
  [[nodiscard]] auto queryPinRoutingLayers(const std::string& master, const std::string& pin) const -> std::vector<int32_t> override;
  [[nodiscard]] auto queryDieBounds() const -> std::optional<::icts::ClockWireRect> override;
  [[nodiscard]] auto querySignalNetNames() const -> std::vector<std::string> override;
  [[nodiscard]] auto querySignalBounds(const std::string& name) const -> std::optional<::icts::CtsSignalBounds> override;
  [[nodiscard]] auto queryRoutingStack() const -> ::icts::CtsRoutingStack override;
  [[nodiscard]] auto queryRoutingLayer(int index) const -> std::optional<::icts::ClockWireLayer> override;
  [[nodiscard]] auto queryMacroObstructions(bool fixed_only) const -> std::vector<::icts::ClockWirePinMetal> override;
  [[nodiscard]] auto queryMacroShapes() const -> std::vector<::icts::CtsMacroShapes> override;
  [[nodiscard]] auto querySpecialNetMetal() const -> std::vector<::icts::ClockWirePinMetal> override;
  [[nodiscard]] auto queryPlacedMetal(std::unordered_set<std::string>* movable, const std::unordered_set<std::string_view>* relevant) const -> std::optional<std::vector<::icts::ClockWireFixedMetal>> override;
  [[nodiscard]] auto queryPinShapes(const std::string& instance, const std::string& master, const std::string& pin, bool local) const -> std::optional<::icts::CtsPinShapes> override;
 private:
  DatabaseContext* _context = nullptr;
  CtsLibertyCellLookup _liberty_cell_lookup;
  std::string _sdc_path;
  std::string _routing_anchor_name;
  int _thread_number;
  std::vector<idb::LibLibrary*> _liberty_libraries;
};

}  // namespace eccdb::adapter::icts
