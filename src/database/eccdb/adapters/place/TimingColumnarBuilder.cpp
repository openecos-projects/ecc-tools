// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "BufferMaster.h"
#include "TimingColumns.h"
#include "TimingData.hpp"
#include "adapters/common/TimingPinLocation.h"
#include "geometry/PhysicalDesignService.h"
#include "storage/library/LibraryStore.h"

namespace eccdb {
namespace {
using namespace ista;

constexpr std::array<const char*, 6> kLutNames{"f_check_flat_luts", "f_delay_flat_luts", "f_trans_flat_luts",
                                               "r_check_flat_luts", "r_delay_flat_luts", "r_trans_flat_luts"};

struct ResolvedLevelArc
{
  int32_t source, sink, cell_id, lut_id, arc_source, owner_id, sense, timing_type, library_arc_id;
  bool is_clock_arc;
};

int32_t mapId(const std::unordered_map<std::string_view, int32_t>& ids, std::string_view name)
{
  const auto it = ids.find(name);
  return it == ids.end() ? -1 : it->second;
}

void appendQualification(std::vector<int32_t>& valid, std::vector<int32_t>& reasons, const TimingMaxQualification& qualification)
{
  appendTimingRow(valid, qualification.valid[0], qualification.valid[1]);
  appendTimingRow(reasons, qualification.reason[0], qualification.reason[1]);
}

void buildBaseTimingImpl(PlaceTable& table, const PlaceTable& geometry, const PhysicalDesignService& physical, const TimingData& snapshot,
                         const PlaceOptions& options, const BufferMasterResolver& resolver)
{
  const auto& pin_names = geometry.strings.at("pin_names");
  const auto& node_names = geometry.strings.at("node_names");
  const auto& net_names = geometry.strings.at("net_names");
  double r_unit, c_unit;
  int32_t buffer_main_type_index = -1;
  std::string buffer_main_type_status;
  std::array<std::vector<const LibertyTableData*>, kLutNames.size()> luts;
  auto& FF_ids = table.column<int32_t>("FF_ids");
  auto& arc_dst_pin = table.column<int32_t>("arc_dst_pin");
  auto& arc_inst_id = table.column<int32_t>("arc_inst_id");
  auto& arc_level_start = table.column<int32_t>("arc_level_start");
  auto& arc_libarc_id = table.column<int32_t>("arc_libarc_id");
  auto& arc_libcell_id = table.column<int32_t>("arc_libcell_id");
  auto& arc_offset = table.column<int32_t>("arc_offset");
  auto& arc_sense = table.column<int32_t>("arc_sense");
  auto& arc_src_pin = table.column<int32_t>("arc_src_pin");
  auto& arc_type = table.column<int32_t>("arc_type");
  auto& backend_endpoint_fAAT = table.column<float>("backend_endpoint_fAAT");
  auto& backend_endpoint_fRAT = table.column<float>("backend_endpoint_fRAT");
  auto& backend_endpoint_fSlew = table.column<float>("backend_endpoint_fSlew");
  auto& backend_endpoint_min_fAAT = table.column<float>("backend_endpoint_min_fAAT");
  auto& backend_endpoint_min_fRAT = table.column<float>("backend_endpoint_min_fRAT");
  auto& backend_endpoint_min_rAAT = table.column<float>("backend_endpoint_min_rAAT");
  auto& backend_endpoint_min_rRAT = table.column<float>("backend_endpoint_min_rRAT");
  auto& backend_endpoint_rAAT = table.column<float>("backend_endpoint_rAAT");
  auto& backend_endpoint_rRAT = table.column<float>("backend_endpoint_rRAT");
  auto& backend_endpoint_rSlew = table.column<float>("backend_endpoint_rSlew");
  auto& buffer_main_type_candidate_indices = table.column<int32_t>("buffer_main_type_candidate_indices");
  auto& cell_id_2_arc_id_start = table.column<int32_t>("cell_id_2_arc_id_start");
  auto& cell_id_2_libpin_id_start = table.column<int32_t>("cell_id_2_libpin_id_start");
  auto& clk_pin_f_aat = table.column<float>("clk_pin_f_aat");
  auto& clk_pin_ftran = table.column<float>("clk_pin_ftran");
  auto& clk_pin_names = table.strings["clk_pin_names"];
  auto& clk_pin_r_aat = table.column<float>("clk_pin_r_aat");
  auto& clk_pin_rtran = table.column<float>("clk_pin_rtran");
  auto& clock_pins = table.column<int32_t>("clock_pins");
  auto& end_points = table.column<int32_t>("end_points");
  auto& endpoint_pin_ids = table.column<int32_t>("endpoint_pin_ids");
  auto& endpoints_constraint_arcs = table.column<int32_t>("endpoints_constraint_arcs", {8});
  auto& endpoints_constraint_max_reason = table.column<int32_t>("endpoints_constraint_max_reason", {2});
  auto& endpoints_constraint_max_valid = table.column<int32_t>("endpoints_constraint_max_valid", {2});
  auto& endpoints_fRAT = table.column<float>("endpoints_fRAT");
  auto& endpoints_max_reason = table.column<int32_t>("endpoints_max_reason", {2});
  auto& endpoints_max_valid = table.column<int32_t>("endpoints_max_valid", {2});
  auto& endpoints_rRAT = table.column<float>("endpoints_rRAT");
  auto& endpoints_timing_check_arcs = table.column<int32_t>("endpoints_timing_check_arcs", {8});
  auto& endpoints_timing_check_max_reason = table.column<int32_t>("endpoints_timing_check_max_reason", {2});
  auto& endpoints_timing_check_max_valid = table.column<int32_t>("endpoints_timing_check_max_valid", {2});
  auto& flat_inst_arcs_by_level = table.column<int32_t>("flat_inst_arcs_by_level", {8});
  auto& flat_inst_arcs_by_level_start = table.column<int32_t>("flat_inst_arcs_by_level_start");
  // Repair planning consumes Liberty precision before placement casts to its tensor dtype.
  auto& flat_lib_pin_cap = table.column<double>("flat_lib_pin_cap");
  auto& flat_lib_pin_cap_limit = table.column<double>("flat_lib_pin_cap_limit");
  auto& flat_lib_pin_fcap = table.column<double>("flat_lib_pin_fcap");
  auto& flat_lib_pin_min_fcap = table.column<double>("flat_lib_pin_min_fcap");
  auto& flat_lib_pin_min_rcap = table.column<double>("flat_lib_pin_min_rcap");
  auto& flat_lib_pin_names = table.strings["flat_lib_pin_names"];
  auto& flat_lib_pin_offset_x = table.column<float>("flat_lib_pin_offset_x");
  auto& flat_lib_pin_offset_y = table.column<float>("flat_lib_pin_offset_y");
  auto& flat_lib_pin_rcap = table.column<double>("flat_lib_pin_rcap");
  auto& flat_lib_pin_slew_limit = table.column<double>("flat_lib_pin_slew_limit");
  auto& flat_libarc_check_types = table.column<int32_t>("flat_libarc_check_types");
  auto& flat_libarc_info_indices = table.column<int32_t>("flat_libarc_info_indices", {4});
  auto& flat_libarc_is_latch_data = table.column<int32_t>("flat_libarc_is_latch_data");
  auto& flat_libarc_sink_ports = table.strings["flat_libarc_sink_ports"];
  auto& flat_libarc_source_ports = table.strings["flat_libarc_source_ports"];
  auto& flat_libcell_family_limits = table.column<int32_t>("flat_libcell_family_limits", {2});
  auto& flat_libcell_family_names = table.strings["flat_libcell_family_names"];
  auto& flat_libcell_height = table.column<float>("flat_libcell_height");
  auto& flat_libcell_info_indices = table.column<int32_t>("flat_libcell_info_indices", {3});
  auto& flat_libcell_leakage = table.column<double>("flat_libcell_leakage");
  auto& flat_libcell_names = table.strings["flat_libcell_names"];
  auto& flat_libcell_width = table.column<float>("flat_libcell_width");
  auto& flat_pin_to_graph = table.column<int32_t>("flat_pin_to_graph");
  auto& flat_pin_to_graph_reverse = table.column<int32_t>("flat_pin_to_graph_reverse");
  auto& flat_pin_to_graph_start = table.column<int32_t>("flat_pin_to_graph_start");
  auto& flat_pin_to_graph_start_reverse = table.column<int32_t>("flat_pin_to_graph_start_reverse");
  auto& infdelays = table.column<float>("infdelays");
  auto& inftrans = table.column<float>("inftrans");
  auto& inrdelays = table.column<float>("inrdelays");
  auto& inrtrans = table.column<float>("inrtrans");
  auto& inst_flat_arcs = table.column<int32_t>("inst_flat_arcs");
  auto& inst_flat_arcs_start = table.column<int32_t>("inst_flat_arcs_start");
  auto& inst_libcell_offset = table.column<int32_t>("inst_libcell_offset");
  auto& inst_main_id = table.column<int32_t>("inst_main_id");
  auto& inst_topo_ids = table.column<int32_t>("inst_topo_ids");
  auto& inst_topo_start = table.column<int32_t>("inst_topo_start");
  auto& main_id_2_cell_id_start = table.column<int32_t>("main_id_2_cell_id_start");
  auto& main_id_is_sizeable = table.column<int32_t>("main_id_is_sizeable");
  auto& net2driver_pin_map = table.column<int32_t>("net2driver_pin_map");
  auto& net_flat_arcs = table.column<int32_t>("net_flat_arcs", {2});
  auto& net_flat_arcs_start = table.column<int32_t>("net_flat_arcs_start");
  auto& outcaps = table.column<double>("outcaps");
  auto& out_rcaps = table.column<double>("out_rcaps");
  auto& out_fcaps = table.column<double>("out_fcaps");
  auto& pin_2_libpin_offset = table.column<int32_t>("pin_2_libpin_offset");
  auto& pin_pred_arc_id = table.column<int32_t>("pin_pred_arc_id");
  auto& pin_pred_pin = table.column<int32_t>("pin_pred_pin");
  auto& pin_pred_start = table.column<int32_t>("pin_pred_start");
  auto& pin_succ_arc_id = table.column<int32_t>("pin_succ_arc_id");
  auto& pin_succ_pin = table.column<int32_t>("pin_succ_pin");
  auto& pin_succ_start = table.column<int32_t>("pin_succ_start");
  auto& pin_to_inst_id = table.column<int32_t>("pin_to_inst_id");
  auto& pin_to_node_id = table.column<int32_t>("pin_to_node_id");
  auto& start_pin_ids = table.column<int32_t>("start_pin_ids");
  auto& start_points = table.column<int32_t>("start_points");
  auto& timing_clock_names = table.strings["timing_clock_names"];
  auto& timing_diagnostics = table.strings["timing_diagnostics"];
  table.scalars["timing_schema_version"] = snapshot.schema_version;
  table.scalars["timing_source_time_unit_ps"] = snapshot.time_unit_ps;
  table.scalars["timing_source_capacitance_unit_pf"] = snapshot.capacitance_unit_pf;
  table.scalars["timing_source_resistance_unit_ohm"] = snapshot.resistance_unit_ohm;
  table.scalars["timing_unit_provenance"] = snapshot.timing_unit_provenance;
  table.scalars["timing_sdc_path"] = snapshot.sdc_path;
  table.scalars["timing_spef_path"] = snapshot.spef_path;
  table.scalars["timing_parasitics_initialization"] = snapshot.parasitics_initialization;
  timing_diagnostics = snapshot.diagnostics;
  timing_clock_names = snapshot.clock_names;
  r_unit = 2.535;
  c_unit = 0.16e-3;
  // Match the signal routing floor used by placement. M1 is usually reserved for rails.
  std::string rc_source = "fallback constants (LEF routing RC unavailable)";
  physical.forEachRoutingLayer([&](auto, auto, uint32_t level, const TechLayerInfo& info, const TechRoutingLayer& layer) {
    if (options.signal_rc_layer.empty() ? level > 2 : info.name != options.signal_rc_layer)
      return;
    const double width = static_cast<double>(layer.width) / physical.databaseUnitsPerMicron();
    if (width <= 0 || layer.capacitance < 0 || layer.resistance <= 0)
      return;
    const double resistance = layer.resistance / width;
    const double capacitance = layer.capacitance * width + 2 * std::max(0.0, layer.edge_capacitance);
    if (!std::isfinite(resistance) || !std::isfinite(capacitance) || capacitance <= 0)
      return;
    r_unit = resistance;
    c_unit = capacitance;
    rc_source = "LEF routing layer " + info.name + " (pF/um, ohm/um)";
  });
  timing_diagnostics.push_back("DreamPlace RC units: " + rc_source);

  std::unordered_map<std::string_view, int32_t> pin_ids;
  pin_ids.reserve(pin_names.size());
  for (std::size_t index = 0; index < pin_names.size(); ++index) {
    pin_ids.emplace(pin_names[index], static_cast<int32_t>(index));
  }
  std::unordered_map<std::string_view, int32_t> node_ids;
  node_ids.reserve(node_names.size());
  for (std::size_t index = 0; index < node_names.size(); ++index) {
    node_ids.emplace(node_names[index], static_cast<int32_t>(index));
  }
  std::unordered_map<std::string_view, int32_t> net_ids;
  net_ids.reserve(net_names.size());
  for (std::size_t index = 0; index < net_names.size(); ++index) {
    net_ids.emplace(net_names[index], static_cast<int32_t>(index));
  }

  std::unordered_map<std::string_view, int32_t> clock_pin_indices;
  clock_pin_indices.reserve(snapshot.clock_pins.size());

  std::unordered_map<std::string_view, const TimingPinData*> timing_pins;
  timing_pins.reserve(snapshot.pins.size());
  const TimingPinData empty_pin;
  for (const TimingPinData& pin : snapshot.pins)
    timing_pins.emplace(pin.name, &pin);
  for (const std::string& name : snapshot.clock_pins) {
    const int32_t id = mapId(pin_ids, name);
    if (id >= 0) {
      clock_pin_indices.emplace(name, static_cast<int32_t>(clock_pins.size()));
      clock_pins.push_back(id);
      clk_pin_names.push_back(name);
      const auto pin_it = timing_pins.find(name);
      const TimingPinData& pin = pin_it == timing_pins.end() ? empty_pin : *pin_it->second;
      clk_pin_r_aat.push_back(pin.max_rise_aat_ps);
      clk_pin_f_aat.push_back(pin.max_fall_aat_ps);
      clk_pin_rtran.push_back(pin.max_rise_slew_ps);
      clk_pin_ftran.push_back(pin.max_fall_slew_ps);
    }
  }
  for (const std::string& name : snapshot.ff_output_pins) {
    const int32_t id = mapId(pin_ids, name);
    if (id >= 0)
      FF_ids.push_back(id);
  }

  for (const std::string& name : snapshot.start_points) {
    const int32_t id = mapId(pin_ids, name);
    if (id < 0) {
      timing_diagnostics.push_back("Excluded timing start point absent from placement pins: " + name);
      continue;
    }
    start_points.push_back(id);
    const auto pin_it = timing_pins.find(name);
    const TimingPinData& pin = pin_it == timing_pins.end() ? empty_pin : *pin_it->second;
    inrdelays.push_back(pin.max_rise_aat_ps);
    infdelays.push_back(pin.max_fall_aat_ps);
    inrtrans.push_back(pin.max_rise_slew_ps);
    inftrans.push_back(pin.max_fall_slew_ps);
  }
  for (const std::string& name : snapshot.end_points) {
    const int32_t id = mapId(pin_ids, name);
    if (id < 0) {
      timing_diagnostics.push_back("Excluded timing endpoint absent from placement pins: " + name);
      continue;
    }
    end_points.push_back(id);
    const auto pin_it = timing_pins.find(name);
    const TimingPinData& pin = pin_it == timing_pins.end() ? empty_pin : *pin_it->second;
    // DreamPlace adds this external load on top of the Liberty pin capacitance.
    outcaps.push_back(pin.is_port ? pin.capacitance_pf : 0.0);
    out_rcaps.push_back(pin.is_port ? pin.rise_capacitance_pf : 0.0);
    out_fcaps.push_back(pin.is_port ? pin.fall_capacitance_pf : 0.0);
    appendQualification(endpoints_max_valid, endpoints_max_reason, pin.max_qualification);
    // Python subtracts setup at the current data slew. Restore the capture
    // deadline here; retain the native checked RAT in backend_endpoint_* below.
    endpoints_rRAT.push_back(pin.is_unconstrained_output ? 9.0e7 : pin.max_rise_rat_ps + pin.setup_check_time_ps);
    endpoints_fRAT.push_back(pin.is_unconstrained_output ? 9.0e7 : pin.max_fall_rat_ps + pin.setup_check_time_ps);
    backend_endpoint_rAAT.push_back(pin.max_rise_aat_ps);
    backend_endpoint_fAAT.push_back(pin.max_fall_aat_ps);
    backend_endpoint_rRAT.push_back(pin.max_rise_rat_ps);
    backend_endpoint_fRAT.push_back(pin.max_fall_rat_ps);
    backend_endpoint_rSlew.push_back(pin.max_rise_slew_ps);
    backend_endpoint_fSlew.push_back(pin.max_fall_slew_ps);
    backend_endpoint_min_rAAT.push_back(pin.min_rise_aat_ps);
    backend_endpoint_min_fAAT.push_back(pin.min_fall_aat_ps);
    backend_endpoint_min_rRAT.push_back(pin.min_rise_rat_ps);
    backend_endpoint_min_fRAT.push_back(pin.min_fall_rat_ps);
  }
  pin_2_libpin_offset.insert(pin_2_libpin_offset.end(), pin_names.size(), -1);
  inst_main_id.insert(inst_main_id.end(), node_names.size(), -1);
  inst_libcell_offset.insert(inst_libcell_offset.end(), node_names.size(), 0);

  std::unordered_map<std::string_view, int32_t> cell_ids;
  cell_ids.reserve(snapshot.lib_cells.size());

  std::vector<LibraryCellMasterId> cell_masters(snapshot.lib_cells.size());
  for (std::size_t index = 0; index < snapshot.lib_cells.size(); ++index) {
    const auto& cell = snapshot.lib_cells[index];
    const int32_t id = static_cast<int32_t>(cell_ids.size());
    cell_ids.emplace(cell.name, id);
    flat_libcell_names.push_back(cell.name);
    appendTimingRow(flat_libcell_info_indices, cell.main_id, cell.size_index, cell.vt_index);
    const auto master_id = cell_masters[index] = physical.library().cellMasterStorage().findCellMaster(cell.name);
    const auto* master = master_id ? &physical.master(master_id) : nullptr;
    const auto resolved = resolver.resolve(master_id);
    auto& pair = table.buffer_master_pins.emplace_back();
    if (auto* pins = std::get_if<BufferPins>(&resolved))
      pair.emplace(pins->input, pins->output);
    flat_libcell_width.push_back(master == nullptr ? 0.0 : static_cast<double>(master->width));
    flat_libcell_height.push_back(master == nullptr ? 0.0 : static_cast<double>(master->height));
    flat_libcell_leakage.push_back(cell.leakage);
  }
  main_id_2_cell_id_start.push_back(0);
  for (std::size_t index = 1; index < snapshot.lib_cells.size(); ++index) {
    if (snapshot.lib_cells[index].main_id != snapshot.lib_cells[index - 1].main_id) {
      main_id_2_cell_id_start.push_back(index);
    }
  }
  if (!snapshot.lib_cells.empty())
    main_id_2_cell_id_start.push_back(snapshot.lib_cells.size());
  int32_t sizeable_families = 0;
  for (std::size_t main_id = 0; main_id + 1 < main_id_2_cell_id_start.size(); ++main_id) {
    const auto begin = static_cast<std::size_t>(main_id_2_cell_id_start[main_id]);
    const auto end = static_cast<std::size_t>(main_id_2_cell_id_start[main_id + 1]);
    int32_t size_limit = 1;
    int32_t vt_limit = 1;
    uint32_t row_height = 0;
    bool physical_family = true;
    bool buffer_family = true;
    for (std::size_t cell_id = begin; cell_id < end; ++cell_id) {
      const auto& cell = snapshot.lib_cells[cell_id];
      buffer_family = buffer_family && table.buffer_master_pins[cell_id].has_value();
      const auto master_id = cell_masters[cell_id];
      const auto* master = master_id ? &physical.master(master_id) : nullptr;
      if (master == nullptr || master->width <= 0 || master->height <= 0 || (row_height != 0 && master->height != row_height)) {
        physical_family = false;
      }
      if (master != nullptr)
        row_height = master->height;
      size_limit = std::max(size_limit, cell.size_index);
      vt_limit = std::max(vt_limit, cell.vt_index + 1);
    }
    const bool sizeable = physical_family && end - begin > 1 && (size_limit > 1 || vt_limit > 1);
    main_id_is_sizeable.push_back(sizeable);
    if (physical_family && buffer_family)
      buffer_main_type_candidate_indices.push_back(main_id);
    sizeable_families += sizeable;
    flat_libcell_family_names.push_back(snapshot.lib_cells[begin].name);
    appendTimingRow(flat_libcell_family_limits, size_limit, vt_limit);
  }
  if (buffer_main_type_candidate_indices.size() == 1) {
    buffer_main_type_index = buffer_main_type_candidate_indices[0];
    buffer_main_type_status = "ok";
  } else {
    buffer_main_type_status
        = buffer_main_type_candidate_indices.empty() ? "unsupported_no_buffer_family" : "unsupported_multiple_buffer_families";
  }
  timing_diagnostics.push_back("Liberty families: " + std::to_string(main_id_is_sizeable.size())
                               + ", physically sizeable: " + std::to_string(sizeable_families));

  std::unordered_map<std::string_view, int32_t> instance_cells;
  instance_cells.reserve(node_names.size());
  physical.forEachInstance([&](auto, const DesignInstance& instance, auto) {
    const int32_t node_id = mapId(node_ids, instance.name);
    const int32_t cell_id = mapId(cell_ids, physical.master(instance.master).name);
    if (node_id < 0 || cell_id < 0)
      return;
    const int32_t main_id = snapshot.lib_cells[cell_id].main_id;
    inst_main_id[node_id] = main_id;
    inst_libcell_offset[node_id] = cell_id - main_id_2_cell_id_start[main_id];
    instance_cells.emplace(instance.name, cell_id);
  });
  for (std::size_t pin_id = 0; pin_id < pin_names.size(); ++pin_id) {
    const std::string_view name = pin_names[pin_id];
    const auto timing_pin = timing_pins.find(name);
    if (timing_pin == timing_pins.end())
      continue;
    const auto instance = instance_cells.find(timing_pin->second->instance_name);
    if (instance == instance_cells.end())
      continue;
    const auto& ports = snapshot.lib_cells[instance->second].ports;
    const auto port_name = name.substr(name.rfind(':') + 1);
    for (std::size_t offset = 0; offset < ports.size(); ++offset) {
      if (ports[offset].name == port_name) {
        pin_2_libpin_offset[pin_id] = static_cast<int32_t>(offset);
        break;
      }
    }
  }

  cell_id_2_arc_id_start.push_back(0);
  cell_id_2_libpin_id_start.push_back(0);
  int32_t flat_arc_id = 0;
  int32_t flat_pin_id = 0;
  int32_t missing_physical_pin_shapes = 0;
  for (std::size_t index = 0; index < snapshot.lib_cells.size(); ++index) {
    const auto& cell = snapshot.lib_cells[index];
    const auto master_id = cell_masters[index];
    for (const LibertyPortData& port : cell.ports) {
      flat_lib_pin_names.push_back(port.name);
      const auto term = master_id ? physical.library().masterTermStorage().findMasterTerm(master_id, port.name) : LibraryMasterTermId{};
      Rect bounds;
      bool found = false;
      if (term) {
        adapters::forEachMasterPinRectangle(physical, term, [&](Rect rect) {
          bounds = found ? bounds.united(rect) : rect;
          found = true;
        });
      }
      const auto center = bounds.center();
      flat_lib_pin_offset_x.push_back(center.x);
      flat_lib_pin_offset_y.push_back(center.y);
      missing_physical_pin_shapes += !found;
      flat_lib_pin_cap.push_back(port.capacitance_pf);
      flat_lib_pin_rcap.push_back(port.rise_capacitance_pf);
      flat_lib_pin_fcap.push_back(port.fall_capacitance_pf);
      flat_lib_pin_min_rcap.push_back(port.min_rise_capacitance_pf);
      flat_lib_pin_min_fcap.push_back(port.min_fall_capacitance_pf);
      flat_lib_pin_cap_limit.push_back(port.max_capacitance_pf);
      flat_lib_pin_slew_limit.push_back(port.max_slew_ps);
      ++flat_pin_id;
    }
    const int32_t cell_id = mapId(cell_ids, cell.name);
    int32_t local_arc_id = 0;
    for (const LibertyArcData& arc : cell.arcs) {
      flat_libarc_source_ports.push_back(arc.source_port);
      flat_libarc_sink_ports.push_back(arc.sink_port);
      appendTimingRow(flat_libarc_info_indices, cell_id, local_arc_id, arc.sense, arc.trigger);
      flat_libarc_check_types.push_back(arc.check_type);
      flat_libarc_is_latch_data.push_back(arc.is_latch_data_arc);
      const std::array tables{&arc.fall_check, &arc.fall_delay, &arc.fall_slew, &arc.rise_check, &arc.rise_delay, &arc.rise_slew};
      for (std::size_t i = 0; i < tables.size(); ++i)
        luts[i].push_back(tables[i]);
      ++flat_arc_id;
      ++local_arc_id;
    }
    cell_id_2_arc_id_start.push_back(flat_arc_id);
    cell_id_2_libpin_id_start.push_back(flat_pin_id);
  }
  timing_diagnostics.push_back("Liberty pin geometry: LEF term bounding-box centers in DBU; " + std::to_string(missing_physical_pin_shapes)
                               + " ports without physical shapes use (0,0)");
  auto lutId = [&](int32_t cell_id, int32_t local_arc_id) -> int32_t {
    if (cell_id < 0 || local_arc_id < 0)
      return -1;
    return cell_id_2_arc_id_start[cell_id] + local_arc_id;
  };

  auto appendEndpointArc = [&](const ista::TimingEndpointArcData& arc) {
    const int32_t cell_id = mapId(cell_ids, arc.library_cell);
    appendTimingRow(endpoints_timing_check_arcs, mapId(pin_ids, arc.source_pin), mapId(pin_ids, arc.sink_pin), cell_id,
                    lutId(cell_id, arc.library_arc_id), arc.sense, arc.timing_type, arc.check_type, arc.library_arc_id);
    appendQualification(endpoints_timing_check_max_valid, endpoints_timing_check_max_reason, arc.max_qualification);
  };
  auto appendConstraintArc = [&](const ista::TimingEndpointArcData& arc) {
    const int32_t clock_index = mapId(clock_pin_indices, arc.source_pin);
    const int32_t sink_pin = mapId(pin_ids, arc.sink_pin);
    if (clock_index < 0 || sink_pin < 0) {
      timing_diagnostics.push_back("constraint arc missing clock-local source or sink pin");
      return;
    }
    const int32_t cell_id = mapId(cell_ids, arc.library_cell);
    appendTimingRow(endpoints_constraint_arcs, clock_index, sink_pin, cell_id, lutId(cell_id, arc.library_arc_id), arc.sense,
                    arc.timing_type, arc.check_type, arc.library_arc_id);
    appendQualification(endpoints_constraint_max_valid, endpoints_constraint_max_reason, arc.max_qualification);
  };
  endpoints_constraint_arcs.reserve(snapshot.constraint_arcs.size() * 8);
  endpoints_timing_check_arcs.reserve(snapshot.timing_check_arcs.size() * 8);
  for (const auto& arc : snapshot.constraint_arcs)
    appendConstraintArc(arc);
  for (const auto& arc : snapshot.timing_check_arcs)
    appendEndpointArc(arc);

  std::unordered_set<int32_t> clock_net_id_set;
  const auto& initial_clock_net_names = geometry.strings.at("clock_net_names");
  auto clock_net_names = initial_clock_net_names;
  {
    std::unordered_set<std::string_view> clock_net_name_set;
    clock_net_name_set.reserve(initial_clock_net_names.size() + snapshot.clock_pins.size());
    clock_net_name_set.insert(initial_clock_net_names.begin(), initial_clock_net_names.end());
    auto recordClockPinNet = [&](std::string_view pin_name) {
      const auto pin_it = timing_pins.find(pin_name);
      if (pin_it == timing_pins.end() || pin_it->second->net_name.empty())
        return;
      if (clock_net_name_set.insert(pin_it->second->net_name).second) {
        clock_net_names.push_back(pin_it->second->net_name);
      }
    };
    for (const std::string& name : snapshot.clock_pins) {
      recordClockPinNet(name);
    }
    for (const TimingGraphArcData& arc : snapshot.graph_arcs) {
      if (arc.is_clock_arc) {
        recordClockPinNet(arc.source_pin);
      }
    }
    for (const auto& arc : snapshot.constraint_arcs) {
      recordClockPinNet(arc.source_pin);
    }
    clock_net_id_set.reserve(clock_net_name_set.size());
    for (const auto net_name : clock_net_name_set) {
      const int32_t net_id = mapId(net_ids, net_name);
      if (net_id >= 0) {
        clock_net_id_set.insert(net_id);
      }
    }
  }
  table.strings["clock_net_names"] = std::move(clock_net_names);

  std::vector<std::vector<std::pair<int32_t, int32_t>>> net_rows(net_names.size());
  for (const TimingNetArcData& arc : snapshot.net_arcs) {
    const int32_t source = mapId(pin_ids, arc.source_pin);
    const int32_t sink = mapId(pin_ids, arc.sink_pin);
    if (source < 0 || sink < 0)
      continue;
    const auto pin_it = timing_pins.find(arc.source_pin);
    const int32_t net_id = pin_it == timing_pins.end() ? -1 : mapId(net_ids, pin_it->second->net_name);
    if (net_id < 0 || clock_net_id_set.contains(net_id))
      continue;
    if (static_cast<std::size_t>(net_id) < net_rows.size())
      net_rows[net_id].emplace_back(source, sink);
  }
  int32_t net_arc_count = 0;
  net_flat_arcs_start.reserve(net_rows.size() + 1);
  net_flat_arcs_start.push_back(0);
  net2driver_pin_map.clear();
  net2driver_pin_map.reserve(net_rows.size());
  for (std::size_t net_id = 0; net_id < net_rows.size(); ++net_id) {
    int32_t driver = -1;
    auto& rows = net_rows[net_id];
    if (!rows.empty())
      driver = rows.front().first;
    // Keep multi-driver priority intact. A rebuilt single-driver carrier
    // enumerates sinks by physical pin ID, independent of STA traversal.
    if (options.rebuild_timing_carrier && rows.size() > 1
        && std::ranges::all_of(rows, [driver](const auto& row) { return row.first == driver; }))
      std::ranges::sort(rows, {}, &std::pair<int32_t, int32_t>::second);
    net2driver_pin_map.push_back(driver);
    for (const auto& [source, sink] : rows) {
      appendTimingRow(net_flat_arcs, source, sink);
      ++net_arc_count;
    }
    net_flat_arcs_start.push_back(net_arc_count);
  }

  std::vector<std::vector<int32_t>> incoming(pin_names.size());
  std::vector<std::vector<int32_t>> outgoing(pin_names.size());
  std::vector<std::vector<int32_t>> incoming_arc(pin_names.size());
  std::vector<std::vector<int32_t>> outgoing_arc(pin_names.size());
  std::vector<std::vector<int32_t>> inst_arc_ids(node_names.size());
  std::vector<std::vector<ResolvedLevelArc>> levels;
  const auto graph_arc_count = snapshot.graph_arcs.size();
  for (auto* column : {&arc_src_pin, &arc_dst_pin, &arc_libcell_id, &arc_libarc_id, &arc_inst_id, &arc_sense, &arc_type, &arc_offset})
    column->reserve(graph_arc_count);
  std::size_t level_arc_count = 0;
  for (const TimingGraphArcData& arc : snapshot.graph_arcs) {
    const int32_t source = mapId(pin_ids, arc.source_pin);
    const int32_t sink = mapId(pin_ids, arc.sink_pin);
    if (source < 0 || sink < 0)
      continue;
    arc_src_pin.push_back(source);
    arc_dst_pin.push_back(sink);
    const int32_t cell_id = mapId(cell_ids, arc.library_cell);
    const int32_t lut_id = lutId(cell_id, arc.library_arc_id);
    const int32_t owner_id = mapId(node_ids, arc.owner_name);
    arc_libcell_id.push_back(cell_id);
    arc_libarc_id.push_back(lut_id);
    arc_inst_id.push_back(owner_id);
    arc_sense.push_back(arc.sense);
    arc_type.push_back(arc.timing_type);
    arc_offset.push_back(arc.library_arc_id);
    if (arc.arc_type == 1) {
      if (owner_id < 0 || static_cast<std::size_t>(owner_id) >= inst_arc_ids.size()) {
        timing_diagnostics.push_back("cell arc omitted from instance CSR because its owner is not a PyPlaceDB node");
        continue;
      }
      if (static_cast<std::size_t>(arc.level) >= levels.size())
        levels.resize(arc.level + 1);
      const int32_t arc_source = arc.is_clock_arc ? mapId(clock_pin_indices, arc.source_pin) : source;
      levels[arc.level].push_back(
          {source, sink, cell_id, lut_id, arc_source, owner_id, arc.sense, arc.timing_type, arc.library_arc_id, arc.is_clock_arc});
      ++level_arc_count;
    }
  }
  arc_level_start.reserve(levels.size() + 1);
  flat_inst_arcs_by_level_start.reserve(levels.size() + 1);
  inst_topo_start.reserve(levels.size() + 1);
  flat_inst_arcs_by_level.reserve(level_arc_count * 8);
  inst_flat_arcs.reserve(level_arc_count);
  arc_level_start.push_back(0);
  flat_inst_arcs_by_level_start.push_back(0);
  inst_topo_start.push_back(0);
  for (const auto& level : levels) {
    std::unordered_set<int32_t> level_nodes;
    level_nodes.reserve(level.size());
    for (const auto& arc : level) {
      const int32_t level_arc_id = static_cast<int32_t>(flat_inst_arcs_by_level.size() / 8);
      if (!arc.is_clock_arc) {
        outgoing[arc.source].push_back(arc.sink);
        outgoing_arc[arc.source].push_back(level_arc_id);
        incoming[arc.sink].push_back(arc.source);
        incoming_arc[arc.sink].push_back(level_arc_id);
      }
      inst_arc_ids[arc.owner_id].push_back(level_arc_id);
      if (level_nodes.insert(arc.owner_id).second)
        inst_topo_ids.push_back(arc.owner_id);
      appendTimingRow(flat_inst_arcs_by_level, arc.arc_source, arc.sink, arc.cell_id, arc.lut_id, arc.sense, arc.timing_type,
                      arc.library_arc_id, arc.owner_id);
    }
    flat_inst_arcs_by_level_start.push_back((flat_inst_arcs_by_level.size() / 8));
    arc_level_start.push_back((flat_inst_arcs_by_level.size() / 8));
    inst_topo_start.push_back(inst_topo_ids.size());
  }
  if (levels.empty()) {
    flat_inst_arcs_by_level_start.clear();
    flat_inst_arcs_by_level_start.push_back(0);
    arc_level_start.clear();
    arc_level_start.push_back(0);
  }
  inst_flat_arcs_start.push_back(0);
  for (const auto& ids : inst_arc_ids) {
    inst_flat_arcs.insert(inst_flat_arcs.end(), ids.begin(), ids.end());
    inst_flat_arcs_start.push_back(inst_flat_arcs.size());
  }

  for (const auto& rows : net_rows) {
    for (const auto& [source, sink] : rows) {
      outgoing[source].push_back(sink);
      outgoing_arc[source].push_back(-1);
      incoming[sink].push_back(source);
      incoming_arc[sink].push_back(-1);
    }
  }

  flat_pin_to_graph_start.push_back(0);
  flat_pin_to_graph_start_reverse.push_back(0);
  pin_pred_start.push_back(0);
  pin_succ_start.push_back(0);
  pin_to_inst_id.clear();
  pin_to_node_id.clear();
  pin_to_inst_id.reserve(pin_names.size());
  pin_to_node_id.reserve(pin_names.size());
  for (std::size_t pin_id = 0; pin_id < pin_names.size(); ++pin_id) {
    for (int32_t value : outgoing[pin_id])
      flat_pin_to_graph.push_back(value);
    for (int32_t value : incoming[pin_id])
      flat_pin_to_graph_reverse.push_back(value);
    for (int32_t value : incoming[pin_id])
      pin_pred_pin.push_back(value);
    for (int32_t value : incoming_arc[pin_id])
      pin_pred_arc_id.push_back(value);
    for (int32_t value : outgoing[pin_id])
      pin_succ_pin.push_back(value);
    for (int32_t value : outgoing_arc[pin_id])
      pin_succ_arc_id.push_back(value);
    flat_pin_to_graph_start.push_back(flat_pin_to_graph.size());
    flat_pin_to_graph_start_reverse.push_back(flat_pin_to_graph_reverse.size());
    pin_pred_start.push_back(pin_pred_pin.size());
    pin_succ_start.push_back(pin_succ_pin.size());
    const std::string_view name = pin_names[pin_id];
    const std::size_t separator = name.rfind(':');
    const int32_t owner_id = mapId(node_ids, name.substr(0, separator));
    pin_to_inst_id.push_back(owner_id);
    pin_to_node_id.push_back(owner_id);
  }
  endpoint_pin_ids = end_points;
  start_pin_ids = start_points;

  table.scalars["r_unit"] = r_unit;
  table.scalars["c_unit"] = c_unit;
  table.scalars["buffer_main_type_index"] = buffer_main_type_index;
  table.scalars["buffer_main_type_status"] = buffer_main_type_status;
  for (std::size_t i = 0; i < luts.size(); ++i) {
    const auto& tables = luts[i];
    if (tables.empty())
      continue;
    const std::string name = kLutNames[i];
    auto& dims = table.column<int32_t>(name + "_dim", {2});
    auto& complete_2d = table.column<uint8_t>(name + "_complete_2d");
    std::size_t value_width = 1, trans_width = 1, cap_width = 1;
    for (const auto* lut : tables) {
      const auto first = lut->axes.empty() ? 0 : lut->axes[0].size();
      const auto second = lut->axes.size() < 2 ? 0 : lut->axes[1].size();
      appendTimingRow(dims, first, second);
      // Padding makes absent or truncated tables indistinguishable from valid zero-valued tables.
      complete_2d.push_back(lut->axes.size() == 2 && first && second && lut->values.size() == first * second);
      value_width = std::max(value_width, lut->values.size());
      trans_width = std::max(trans_width, first);
      cap_width = std::max(cap_width, second);
    }
    auto& values = table.column<double>(name + "_values", {value_width});
    auto& trans = table.column<double>(name + "_trans_table", {trans_width});
    auto& caps = table.column<double>(name + "_cap_table", {cap_width});
    values.resize(tables.size() * value_width);
    trans.resize(tables.size() * trans_width, std::numeric_limits<double>::infinity());
    caps.resize(tables.size() * cap_width, std::numeric_limits<double>::infinity());
    for (std::size_t i = 0; i < tables.size(); ++i) {
      const auto& lut = *tables[i];
      std::copy(lut.values.begin(), lut.values.end(), values.begin() + i * value_width);
      if (!lut.axes.empty())
        std::copy(lut.axes[0].begin(), lut.axes[0].end(), trans.begin() + i * trans_width);
      if (lut.axes.size() > 1)
        std::copy(lut.axes[1].begin(), lut.axes[1].end(), caps.begin() + i * cap_width);
    }
  }
}

}  // namespace

void buildBaseTiming(PlaceTable& table, const PlaceTable& geometry, const PhysicalDesignService& physical, const ista::TimingData& snapshot,
                     const PlaceOptions& options, const BufferMasterResolver& resolver)
{
  buildBaseTimingImpl(table, geometry, physical, snapshot, options, resolver);
}

}  // namespace eccdb
