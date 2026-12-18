// SPDX-License-Identifier: MulanPSL-2.0

#include "CtsEccdbAdapter.hh"

#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <optional>
#include <span>
#include <utility>

#include "IstaConstraintReader.hh"
#include "STAInterfaceEccdb.h"
#include "context/DatabaseContext.h"
#include "data_manager/DataManager.hpp"
#include "design/DesignStore.h"
#include "design/routing/storage/DesignRoutingStorage.h"
#include "geometry/PhysicalDesignService.h"
#include "liberty/Lib.hh"
#include "library/LibraryStore.h"

namespace eccdb::adapter::icts {

namespace {

constexpr double kOppositeSwitchingCouplingFactor = 2.0;

auto isLogicMaster(LibraryCellMasterType type) -> bool
{
  return type == LibraryCellMasterType::kCore || type == LibraryCellMasterType::kCoreFeedThru || type == LibraryCellMasterType::kCoreTieHigh
         || type == LibraryCellMasterType::kCoreTieLow;
}

auto findRoutingLayer(const PhysicalDesignService& physical, int routing_layer) -> const TechRoutingLayer*
{
  if (routing_layer <= 0) {
    return nullptr;
  }
  const TechRoutingLayer* matching_level = nullptr;
  const TechRoutingLayer* matching_sequence = nullptr;
  physical.forEachRoutingLayer(
      [&](TechRoutingLayerId, uint32_t sequence_index, uint32_t routing_level, const TechLayerInfo&, const TechRoutingLayer& layer) {
        if (routing_level == static_cast<uint32_t>(routing_layer)) {
          matching_level = &layer;
        }
        if (sequence_index + 1U == static_cast<uint32_t>(routing_layer)) {
          matching_sequence = &layer;
        }
      });
  return matching_level != nullptr ? matching_level : matching_sequence;
}

auto wireWidthUm(const PhysicalDesignService& physical, const TechRoutingLayer& layer, std::optional<double> requested_width)
    -> std::optional<double>
{
  if (requested_width.has_value()) {
    return std::isfinite(*requested_width) && *requested_width > 0.0 ? requested_width : std::nullopt;
  }
  const auto dbu_per_um = physical.databaseUnitsPerMicron();
  if (dbu_per_um <= 0 || layer.width <= 0) {
    return std::nullopt;
  }
  return static_cast<double>(layer.width) / static_cast<double>(dbu_per_um);
}

}  // namespace

CtsEccdbAdapter::CtsEccdbAdapter(DatabaseContext& context, CtsLibertyCellLookup liberty_cell_lookup, std::string sdc_path,
                                 std::vector<idb::LibLibrary*> liberty_libraries)
    : _context(&context),
      _liberty_cell_lookup(std::move(liberty_cell_lookup)),
      _sdc_path(std::move(sdc_path)),
      _liberty_libraries(std::move(liberty_libraries))
{
}

void CtsEccdbAdapter::setLibertyCellLookup(CtsLibertyCellLookup liberty_cell_lookup)
{
  _liberty_cell_lookup = std::move(liberty_cell_lookup);
}

::icts::SdcClockData CtsEccdbAdapter::readClockData(const std::string& work_dir) const
{
  if (_sdc_path.empty()) {
    return {};
  }

  const auto rejected = [](::icts::SdcConstraintStatusCode status, const std::string& detail) {
    ::icts::SdcClockData data;
    data.status = status;
    data.issues.push_back({status, "native_sta_import", detail});
    data.diagnostics.push_back("native_sta_import:" + detail);
    return data;
  };
  auto& sta = ista::STAInterface::getInst();
  if (ista::DataManager::isInitialized() || sta.isInitialized()) {
    return rejected(::icts::SdcConstraintStatusCode::kFileError, "ista_session_in_use");
  }
  std::error_code error;
  if (!std::filesystem::is_regular_file(_sdc_path, error)) {
    return rejected(::icts::SdcConstraintStatusCode::kFileError, "missing_sdc_file:" + _sdc_path);
  }

  struct StaSession
  {
    ista::STAInterface& interface;
    ~StaSession()
    {
      interface.abortSTA();
      adapters::bindStaSource(interface, nullptr);
    }
  };
  const StaSession session{sta};
  adapters::bindStaSource(sta, _context, {.liberty_libraries = _liberty_libraries, .sdc_path = _sdc_path});
  std::string diagnostic;
  if (!sta.tryInitConstraints({{"-temp_directory_path", (std::filesystem::path(work_dir) / "native_sta_constraints").string()},
                               {"-output_timing_reports", int32_t{0}},
                               {"-output_timing_features", int32_t{0}}},
                              diagnostic)) {
    return rejected(::icts::SdcConstraintStatusCode::kUnsupported, diagnostic);
  }
  return ::icts::IstaConstraintReader::snapshot(ista::DataManager::getInst().getDatabase());
}

bool CtsEccdbAdapter::isPreexistingRoutedNet(const std::string& name) const
{
  if (!isDesignReady() || name.empty()) {
    return true;
  }
  const auto& design = _context->design();
  const auto& nets = design.netlistStorage();
  const auto& routing = design.routingStorage();
  const auto net = nets.findRegularNet(name);
  // A wire records a route even if only its first via is present. DEF can
  // also attach geometry directly to the net, outside any wire.
  const auto routed = [&](DesignNetId id) { return !routing.wireIds(id).empty() || !routing.netShapes(id).empty(); };
  const auto special = nets.findSpecialNet(name);
  return !net || routed(net) || (special && routed(special));
}

idb::LibCell* CtsEccdbAdapter::findLibertyCell(const std::string& cell_master) const
{
  return _liberty_cell_lookup ? _liberty_cell_lookup(cell_master) : nullptr;
}

bool CtsEccdbAdapter::isDesignReady() const noexcept
{
  return _context != nullptr && _context->technology() != nullptr && _context->library() != nullptr;
}

bool CtsEccdbAdapter::isLayoutReady() const noexcept
{
  return isDesignReady();
}

std::optional<int32_t> CtsEccdbAdapter::queryDbUnit() const
{
  if (!isDesignReady()) {
    return std::nullopt;
  }
  try {
    const auto dbu = PhysicalDesignService{*_context}.databaseUnitsPerMicron();
    return dbu > 0 ? std::optional<int32_t>{dbu} : std::nullopt;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<bool> CtsEccdbAdapter::withinCore(int32_t point_x, int32_t point_y) const
{
  if (_context == nullptr) {
    return std::nullopt;
  }
  const auto& floorplan = _context->design().floorplanStorage();
  if (!floorplan.hasCoreArea()) {
    return std::nullopt;
  }
  try {
    return floorplan.coreBounds().contains(Point{point_x, point_y});
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<::icts::WrapperCellGeometry> CtsEccdbAdapter::queryInstGeometry(const std::string& inst_name) const
{
  if (!isDesignReady() || inst_name.empty()) {
    return std::nullopt;
  }
  try {
    const auto& netlist = _context->design().netlistStorage();
    const auto id = netlist.findInstance(inst_name);
    if (!id) {
      return std::nullopt;
    }
    const auto& instance = netlist.instance(id);
    const auto& master = _context->library()->cellMasterStorage().cellMaster(instance.master);
    return ::icts::WrapperCellGeometry{
        .name = instance.name,
        .cell_master = master.name,
        .origin = ::icts::Point<int>{instance.origin.x, instance.origin.y},
        .width_dbu = static_cast<int32_t>(isQuarterTurnOrientation(instance.orientation) ? master.height : master.width),
        .height_dbu = static_cast<int32_t>(isQuarterTurnOrientation(instance.orientation) ? master.width : master.height)};
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::vector<::icts::WrapperCellGeometry> CtsEccdbAdapter::collectLogicCellGeometries() const
{
  std::vector<::icts::WrapperCellGeometry> geometries;
  if (!isDesignReady()) {
    return geometries;
  }
  const auto& library = *_context->library();
  _context->design().netlistStorage().forEachInstance(
      [&](DesignInstanceId, const DesignInstance& instance, std::span<const DesignInstanceTermId>) {
        const auto& master = library.cellMasterStorage().cellMaster(instance.master);
        if (!isLogicMaster(master.type) || instance.source == DesignInstanceSource::kTiming) {
          return;
        }
        geometries.push_back(::icts::WrapperCellGeometry{
            .name = instance.name,
            .cell_master = master.name,
            .origin = ::icts::Point<int>{instance.origin.x, instance.origin.y},
            .width_dbu = static_cast<int32_t>(isQuarterTurnOrientation(instance.orientation) ? master.height : master.width),
            .height_dbu = static_cast<int32_t>(isQuarterTurnOrientation(instance.orientation) ? master.width : master.height)});
      });
  return geometries;
}

std::optional<double> CtsEccdbAdapter::queryCellHeightUm(const std::string& cell_master) const
{
  if (!isDesignReady() || cell_master.empty()) {
    return std::nullopt;
  }
  const auto dbu = queryDbUnit();
  if (!dbu.has_value() || *dbu <= 0) {
    return std::nullopt;
  }
  const auto id = _context->library()->cellMasterStorage().findCellMaster(cell_master);
  if (!id) {
    return std::nullopt;
  }
  const auto height = _context->library()->cellMasterStorage().cellMaster(id).height;
  const auto value = static_cast<double>(height) / static_cast<double>(*dbu);
  return std::isfinite(value) && value > 0.0 ? std::optional<double>{value} : std::nullopt;
}

std::optional<double> CtsEccdbAdapter::queryCellAreaUm2(const std::string& cell_master) const
{
  if (!isDesignReady() || cell_master.empty()) {
    return std::nullopt;
  }
  const auto dbu = queryDbUnit();
  if (!dbu.has_value() || *dbu <= 0) {
    return std::nullopt;
  }
  const auto id = _context->library()->cellMasterStorage().findCellMaster(cell_master);
  if (!id) {
    return std::nullopt;
  }
  const auto& master = _context->library()->cellMasterStorage().cellMaster(id);
  const auto scale = static_cast<double>(*dbu);
  const auto value = (static_cast<double>(master.width) * static_cast<double>(master.height)) / (scale * scale);
  return std::isfinite(value) && value > 0.0 ? std::optional<double>{value} : std::nullopt;
}

std::optional<double> CtsEccdbAdapter::querySupplyVoltage() const
{
  if (!isDesignReady() || !_liberty_cell_lookup) {
    return std::nullopt;
  }
  const PhysicalDesignService physical{*_context};
  std::optional<double> voltage;
  std::size_t found_cells = 0U;
  bool invalid = false;
  physical.forEachMaster([&](LibraryCellMasterId, const LibraryCellMaster& master) {
    if (!isLogicMaster(master.type)) {
      return;
    }
    auto* cell = _liberty_cell_lookup(master.name);
    if (cell == nullptr || cell->get_owner_lib() == nullptr) {
      return;
    }
    const auto candidate = cell->get_owner_lib()->get_nom_voltage();
    if (!std::isfinite(candidate) || candidate <= 0.0) {
      invalid = true;
      return;
    }
    ++found_cells;
    if (voltage.has_value() && *voltage != candidate) {
      invalid = true;
      return;
    }
    voltage = candidate;
  });
  return !invalid && found_cells > 0U ? voltage : std::nullopt;
}

std::optional<double> CtsEccdbAdapter::queryWireResistance(int routing_layer, double length_um, std::optional<double> wire_width_um) const
{
  if (!isDesignReady() || routing_layer <= 0 || !std::isfinite(length_um) || length_um < 0.0) {
    return std::nullopt;
  }
  if (length_um == 0.0) {
    return 0.0;
  }
  try {
    const PhysicalDesignService physical{*_context};
    const auto* layer = findRoutingLayer(physical, routing_layer);
    if (layer == nullptr) {
      return std::nullopt;
    }
    const auto width_um = wireWidthUm(physical, *layer, wire_width_um);
    if (!width_um.has_value()) {
      return std::nullopt;
    }
    const auto value = layer->resistance * length_um / *width_um;
    return std::isfinite(value) && value >= 0.0 ? std::optional<double>{value} : std::nullopt;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<::icts::Wrapper::WireCapacitanceProfile> CtsEccdbAdapter::queryWireCapacitanceProfile(
    int routing_layer, double length_um, std::optional<double> wire_width_um) const
{
  if (!isDesignReady() || routing_layer <= 0 || !std::isfinite(length_um) || length_um < 0.0) {
    return std::nullopt;
  }
  if (length_um == 0.0) {
    return ::icts::Wrapper::WireCapacitanceProfile{.timing_coupling_factor = kOppositeSwitchingCouplingFactor};
  }
  try {
    const PhysicalDesignService physical{*_context};
    const auto* layer = findRoutingLayer(physical, routing_layer);
    if (layer == nullptr) {
      return std::nullopt;
    }
    const auto width_um = wireWidthUm(physical, *layer, wire_width_um);
    if (!width_um.has_value()) {
      return std::nullopt;
    }
    const auto area_cap_pf = layer->capacitance * length_um * *width_um;
    const auto edge_cap_pf = layer->edge_capacitance * 2.0 * (length_um + *width_um);
    const auto profile
        = ::icts::Wrapper::WireCapacitanceProfile{.area_cap_pf = area_cap_pf,
                                                  .edge_cap_pf = edge_cap_pf,
                                                  .ground_cap_pf = area_cap_pf,
                                                  .coupling_cap_pf = edge_cap_pf,
                                                  .timing_coupling_factor = kOppositeSwitchingCouplingFactor,
                                                  .total_cap_pf = area_cap_pf + edge_cap_pf,
                                                  .timing_effective_cap_pf = area_cap_pf + kOppositeSwitchingCouplingFactor * edge_cap_pf};
    const auto finite_non_negative = [](double value) { return std::isfinite(value) && value >= 0.0; };
    return finite_non_negative(profile.area_cap_pf) && finite_non_negative(profile.edge_cap_pf) && finite_non_negative(profile.total_cap_pf)
                   && finite_non_negative(profile.timing_effective_cap_pf)
               ? std::optional<::icts::Wrapper::WireCapacitanceProfile>{profile}
               : std::nullopt;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace eccdb::adapter::icts
