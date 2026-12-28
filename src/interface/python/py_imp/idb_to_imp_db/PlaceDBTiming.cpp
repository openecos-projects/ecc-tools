#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayout.h"
#include "PlaceDBTiming.h"
#include "TimingData.hpp"
#include "idm.h"

namespace python_interface {
namespace {

using ista::LibertyArcData;
using ista::LibertyCellData;
using ista::LibertyPortData;
using ista::LibertyTableData;
using ista::TimingData;
using ista::TimingGraphArcData;
using ista::TimingNetArcData;
using ista::TimingPinData;

TimingLut toLut(const LibertyTableData& lut)
{
  TimingLut out;
  out.values = lut.values;
  if (!lut.axes.empty())
    out.axis1 = lut.axes[0];
  if (lut.axes.size() > 1)
    out.axis2 = lut.axes[1];
  out.dim = {lut.axes.empty() ? 0 : lut.axes[0].size(), lut.axes.size() > 1 ? lut.axes[1].size() : 0};
  return out;
}

int32_t mapId(const std::unordered_map<std::string, int32_t>& ids, const std::string& name)
{
  const auto it = ids.find(name);
  return it == ids.end() ? -1 : it->second;
}

TimingQualification toQualification(const ista::TimingMaxQualification& qualification)
{
  return {qualification.valid, {static_cast<int32_t>(qualification.reason[0]), static_cast<int32_t>(qualification.reason[1])}};
}

template <typename T>
void appendValues(std::vector<T>& target, const std::vector<T>& values)
{
  target.insert(target.end(), values.begin(), values.end());
}

}  // namespace

PlaceDBTiming PlaceDBTiming::build(const TimingData& snapshot, const PlaceDB& geometry, idm::DataManager* db)
{
  PlaceDBTiming timing;
  timing.init_timing(snapshot, geometry, db);
  timing.init_min_timing(snapshot, geometry);
  timing.init_sparse_timing(snapshot, geometry);
  return timing;
}

void PlaceDBTiming::init_timing(const TimingData& snapshot, const PlaceDB& geometry, idm::DataManager* db)
{
  const auto& pin_names = geometry.pin_names;
  const auto& node_names = geometry.node_names;
  const auto& net_names = geometry.net_names;
  phase_calls = snapshot.phase_calls;
  phase_seconds = snapshot.phase_seconds;
  timing_schema_version = snapshot.schema_version;
  timing_source_time_unit_ps = snapshot.time_unit_ps;
  timing_source_capacitance_unit_pf = snapshot.capacitance_unit_pf;
  timing_source_resistance_unit_ohm = snapshot.resistance_unit_ohm;
  timing_unit_provenance = snapshot.timing_unit_provenance;
  timing_sdc_path = snapshot.sdc_path;
  timing_spef_path = snapshot.spef_path;
  timing_parasitics_initialization = snapshot.parasitics_initialization;
  appendValues(timing_diagnostics, snapshot.diagnostics);
  appendValues(timing_clock_names, snapshot.clock_names);
  clock_source_net_names = snapshot.clock_source_net_names;
  for (const auto& clock : snapshot.clock_metadata) {
    timing_clock_info.push_back({clock.name, clock.period_ps, clock.rise_edge_ps, clock.fall_edge_ps, clock.setup_uncertainty_ps,
                                 clock.hold_uncertainty_ps, clock.waveform_ps});
  }

  // DreamPlace's RC operator consumes physical per-micron units.  Preserve
  // Liberty/SPEF units above and derive those runtime values from LEF.
  c_unit = 0.16e-3;
  r_unit = 2.535;
  std::string rc_provenance = "fallback constants (LEF routing RC unavailable)";
  if (db != nullptr && db->get_idb_layout() != nullptr) {
    idb::IdbLayout* layout = db->get_idb_layout();
    const auto& routing_layers = layout->get_layers()->get_routing_layers();
    const double micron_dbu = layout->get_units()->get_micron_dbu();
    std::string signal_rc_layer = db->get_config().get_routing_layer_1st();
    if (signal_rc_layer.empty() && routing_layers.size() >= 2) {
      signal_rc_layer = routing_layers[1]->get_name();
    }
    for (idb::IdbLayer* layer : routing_layers) {
      if (!signal_rc_layer.empty() && layer->get_name() != signal_rc_layer)
        continue;
      auto* routing_layer = dynamic_cast<idb::IdbLayerRouting*>(layer);
      if (routing_layer == nullptr || micron_dbu <= 0.0 || routing_layer->get_width() <= 0)
        continue;
      const double width_um = static_cast<double>(routing_layer->get_width()) / micron_dbu;
      const double capacitance = routing_layer->get_capacitance();
      const double edge_capacitance = routing_layer->get_edge_capacitance();
      const double resistance = routing_layer->get_resistance();
      if (width_um <= 0.0 || capacitance < 0.0 || resistance < 0.0)
        continue;
      const double candidate_c_unit = capacitance * width_um + std::max(0.0, edge_capacitance) * 2.0;
      const double candidate_r_unit = resistance / width_um;
      if (!std::isfinite(candidate_c_unit) || !std::isfinite(candidate_r_unit) || candidate_c_unit <= 0.0 || candidate_r_unit <= 0.0)
        continue;
      c_unit = candidate_c_unit;
      r_unit = candidate_r_unit;
      rc_provenance = "LEF routing layer " + routing_layer->get_name() + " (pF/um, ohm/um)";
      break;
    }
  }
  timing_diagnostics.push_back("DreamPlace RC units: " + rc_provenance);

  std::unordered_map<std::string, int32_t> pin_ids;
  for (std::size_t index = 0; index < pin_names.size(); ++index) {
    pin_ids.emplace(pin_names[index], static_cast<int32_t>(index));
  }
  std::unordered_map<std::string, int32_t> node_ids;
  for (std::size_t index = 0; index < node_names.size(); ++index) {
    node_ids.emplace(node_names[index], static_cast<int32_t>(index));
  }
  std::unordered_map<std::string, int32_t> net_ids;
  for (std::size_t index = 0; index < net_names.size(); ++index) {
    net_ids.emplace(net_names[index], static_cast<int32_t>(index));
  }

  std::unordered_map<std::string, int32_t> clock_pin_indices;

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
    outcaps.push_back(pin.is_port ? pin.capacitance_pf : 0.0);
    out_rcaps.push_back(pin.is_port ? pin.rise_capacitance_pf : 0.0);
    out_fcaps.push_back(pin.is_port ? pin.fall_capacitance_pf : 0.0);
    endpoints_max.push_back(toQualification(pin.max_qualification));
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
  pin_2_libpin_offset.assign(pin_names.size(), -1);
  inst_main_id.assign(node_names.size(), -1);
  inst_libcell_offset.assign(node_names.size(), 0);

  std::unordered_map<std::string, int32_t> cell_ids;
  auto* physical_masters = db == nullptr || db->get_idb_layout() == nullptr ? nullptr : db->get_idb_layout()->get_cell_master_list();
  for (const LibertyCellData& cell : snapshot.lib_cells) {
    const int32_t id = static_cast<int32_t>(cell_ids.size());
    cell_ids.emplace(cell.name, id);
    flat_libcell_names.push_back(cell.name);
    flat_libcell_info.push_back({cell.name, cell.main_id, cell.size_index, cell.vt_index});
    idb::IdbCellMaster* master = physical_masters == nullptr ? nullptr : physical_masters->find_cell_master(cell.name);
    flat_libcell_width.push_back(master == nullptr ? 0.0 : static_cast<double>(master->get_width()));
    flat_libcell_height.push_back(master == nullptr ? 0.0 : static_cast<double>(master->get_height()));
    flat_libcell_leakage.push_back(cell.leakage);
  }
  main_id_2_cell_id_start.push_back(0);
  for (std::size_t index = 1; index < snapshot.lib_cells.size(); ++index) {
    if (snapshot.lib_cells[index].main_id != snapshot.lib_cells[index - 1].main_id) {
      main_id_2_cell_id_start.push_back(static_cast<int64_t>(index));
    }
  }
  if (!snapshot.lib_cells.empty())
    main_id_2_cell_id_start.push_back(static_cast<int64_t>(snapshot.lib_cells.size()));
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
      buffer_family = buffer_family && cell.is_buffer;
      auto* master = physical_masters == nullptr ? nullptr : physical_masters->find_cell_master(cell.name);
      if (master == nullptr || master->get_width() <= 0 || master->get_height() <= 0
          || (row_height != 0 && master->get_height() != row_height)) {
        physical_family = false;
      }
      if (master != nullptr)
        row_height = master->get_height();
      size_limit = std::max(size_limit, cell.size_index);
      vt_limit = std::max(vt_limit, cell.vt_index + 1);
    }
    const bool sizeable = physical_family && end - begin > 1 && (size_limit > 1 || vt_limit > 1);
    main_id_is_sizeable.push_back(sizeable);
    if (physical_family && buffer_family)
      buffer_main_type_candidate_indices.push_back(static_cast<int64_t>(main_id));
    sizeable_families += sizeable;
    flat_libcell_main_id2size_vt_limit.push_back({snapshot.lib_cells[begin].name, size_limit, vt_limit});
  }
  if (buffer_main_type_candidate_indices.size() == 1) {
    buffer_main_type_index = static_cast<int32_t>(buffer_main_type_candidate_indices[0]);
    buffer_main_type_status = "ok";
  } else {
    buffer_main_type_status
        = buffer_main_type_candidate_indices.empty() ? "unsupported_no_buffer_family" : "unsupported_multiple_buffer_families";
  }
  timing_diagnostics.push_back("Liberty families: " + std::to_string(main_id_is_sizeable.size())
                            + ", physically sizeable: " + std::to_string(sizeable_families));

  std::unordered_map<std::string, int32_t> instance_cells;
  if (db != nullptr && db->get_idb_design() != nullptr) {
    for (idb::IdbInstance* instance : db->get_idb_design()->get_instance_list()->get_instance_list()) {
      if (instance == nullptr || instance->get_cell_master() == nullptr)
        continue;
      const int32_t node_id = mapId(node_ids, instance->get_name());
      const int32_t cell_id = mapId(cell_ids, instance->get_cell_master()->get_name());
      if (node_id < 0 || cell_id < 0)
        continue;
      const int32_t main_id = snapshot.lib_cells[cell_id].main_id;
      inst_main_id[static_cast<std::size_t>(node_id)] = main_id;
      inst_libcell_offset[static_cast<std::size_t>(node_id)] = cell_id - static_cast<int32_t>(main_id_2_cell_id_start[main_id]);
      instance_cells.emplace(instance->get_name(), cell_id);
    }
  }
  for (std::size_t pin_id = 0; pin_id < pin_names.size(); ++pin_id) {
    const std::string name = pin_names[pin_id];
    const auto timing_pin = timing_pins.find(name);
    if (timing_pin == timing_pins.end())
      continue;
    const auto instance = instance_cells.find(timing_pin->second->instance_name);
    if (instance == instance_cells.end())
      continue;
    const auto& ports = snapshot.lib_cells[instance->second].ports;
    const std::string port_name = name.substr(name.rfind(':') + 1);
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
  for (const LibertyCellData& cell : snapshot.lib_cells) {
    auto* master = physical_masters == nullptr ? nullptr : physical_masters->find_cell_master(cell.name);
    for (const LibertyPortData& port : cell.ports) {
      flat_lib_pin_names.push_back(port.name);
      auto* term = master == nullptr ? nullptr : master->findTerm(port.name);
      auto* box = term == nullptr || term->get_port_number() == 0 ? nullptr : term->get_bounding_box();
      flat_lib_pin_offset_x.push_back(box == nullptr ? 0 : (box->get_low_x() + box->get_high_x()) / 2);
      flat_lib_pin_offset_y.push_back(box == nullptr ? 0 : (box->get_low_y() + box->get_high_y()) / 2);
      missing_physical_pin_shapes += box == nullptr;
      flat_lib_pin_cap.push_back(port.capacitance_pf);
      flat_lib_pin_rcap.push_back(port.rise_capacitance_pf);
      flat_lib_pin_fcap.push_back(port.fall_capacitance_pf);
      flat_lib_pin_min_rcap.push_back(port.min_rise_capacitance_pf);
      flat_lib_pin_min_fcap.push_back(port.min_fall_capacitance_pf);
      flat_lib_pin_cap_limit.push_back(port.max_capacitance_pf);
      flat_lib_pin_slew_limit.push_back(port.max_slew_ps);
      ++flat_pin_id;
    }
    int32_t local_arc_id = 0;
    for (const LibertyArcData& arc : cell.arcs) {
      flat_libarc_info.push_back({arc.source_port, arc.sink_port, cell_ids[cell.name], local_arc_id, arc.sense, arc.trigger});
      flat_libarc_check_types.push_back(arc.check_type);
      flat_libarc_is_latch_data.push_back(arc.is_latch_data_arc);
      f_delay_luts.push_back(toLut(arc.fall_delay));
      r_delay_luts.push_back(toLut(arc.rise_delay));
      f_trans_luts.push_back(toLut(arc.fall_slew));
      r_trans_luts.push_back(toLut(arc.rise_slew));
      f_check_luts.push_back(toLut(arc.fall_check));
      r_check_luts.push_back(toLut(arc.rise_check));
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
    endpoints_timing_check_arcs.push_back({mapId(pin_ids, arc.source_pin), mapId(pin_ids, arc.sink_pin), mapId(cell_ids, arc.library_cell),
                                           lutId(mapId(cell_ids, arc.library_cell), arc.library_arc_id), arc.sense, arc.timing_type,
                                           arc.check_type, arc.library_arc_id});
    endpoints_timing_check_max.push_back(toQualification(arc.max_qualification));
  };
  auto appendConstraintArc = [&](const ista::TimingEndpointArcData& arc) {
    const int32_t clock_index = mapId(clock_pin_indices, arc.source_pin);
    const int32_t sink_pin = mapId(pin_ids, arc.sink_pin);
    if (clock_index < 0 || sink_pin < 0) {
      timing_diagnostics.push_back("constraint arc missing clock-local source or sink pin");
      return;
    }
    endpoints_constraint_arcs.push_back({clock_index, sink_pin, mapId(cell_ids, arc.library_cell),
                                         lutId(mapId(cell_ids, arc.library_cell), arc.library_arc_id), arc.sense, arc.timing_type,
                                         arc.check_type, arc.library_arc_id});
    endpoints_constraint_max.push_back(toQualification(arc.max_qualification));
  };
  for (const auto& arc : snapshot.constraint_arcs)
    appendConstraintArc(arc);
  for (const auto& arc : snapshot.timing_check_arcs)
    appendEndpointArc(arc);

  std::unordered_set<std::string> clock_net_name_set(geometry.clock_net_names.begin(), geometry.clock_net_names.end());
  auto recordClockPinNet = [&](const std::string& pin_name) {
    const auto pin_it = timing_pins.find(pin_name);
    if (pin_it == timing_pins.end() || pin_it->second->net_name.empty())
      return;
    if (clock_net_name_set.insert(pin_it->second->net_name).second) {
      extra_clock_net_names.push_back(pin_it->second->net_name);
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
  std::unordered_set<int32_t> clock_net_id_set;
  for (const std::string& net_name : clock_net_name_set) {
    const int32_t net_id = mapId(net_ids, net_name);
    if (net_id >= 0) {
      clock_net_id_set.insert(net_id);
    }
  }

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
  net_flat_arcs_start.push_back(0);
  for (std::size_t net_id = 0; net_id < net_rows.size(); ++net_id) {
    int32_t driver = -1;
    if (!net_rows[net_id].empty())
      driver = net_rows[net_id].front().first;
    net2driver_pin_map.push_back(driver);
    for (const auto& [source, sink] : net_rows[net_id]) {
      net_flat_arcs.push_back({source, sink});
      ++net_arc_count;
    }
    net_flat_arcs_start.push_back(net_arc_count);
  }

  std::vector<std::vector<int32_t>> incoming(pin_names.size());
  std::vector<std::vector<int32_t>> outgoing(pin_names.size());
  std::vector<std::vector<int32_t>> incoming_arc(pin_names.size());
  std::vector<std::vector<int32_t>> outgoing_arc(pin_names.size());
  std::vector<std::vector<int32_t>> inst_arc_ids(node_names.size());
  std::vector<std::vector<TimingGraphArcData>> levels;
  for (const TimingGraphArcData& arc : snapshot.graph_arcs) {
    const int32_t source = mapId(pin_ids, arc.source_pin);
    const int32_t sink = mapId(pin_ids, arc.sink_pin);
    if (source < 0 || sink < 0)
      continue;
    arc_src_pin.push_back(source);
    arc_dst_pin.push_back(sink);
    const int32_t cell_id = cell_ids.contains(arc.library_cell) ? cell_ids.at(arc.library_cell) : -1;
    arc_libcell_id.push_back(cell_id);
    arc_libarc_id.push_back(lutId(cell_id, arc.library_arc_id));
    arc_inst_id.push_back(mapId(node_ids, arc.owner_name));
    arc_sense.push_back(arc.sense);
    arc_type.push_back(arc.timing_type);
    arc_offset.push_back(arc.library_arc_id);
    if (arc.arc_type == 1) {
      const int32_t owner_id = mapId(node_ids, arc.owner_name);
      if (owner_id < 0 || static_cast<std::size_t>(owner_id) >= inst_arc_ids.size()) {
        timing_diagnostics.push_back("cell arc omitted from instance CSR because its owner is not a PyPlaceDB node");
        continue;
      }
      if (static_cast<std::size_t>(arc.level) >= levels.size())
        levels.resize(arc.level + 1);
      levels[arc.level].push_back(arc);
    }
  }
  arc_level_start.push_back(0);
  flat_inst_arcs_by_level_start.push_back(0);
  inst_topo_start.push_back(0);
  for (const auto& level : levels) {
    std::unordered_set<int32_t> level_nodes;
    for (const auto& arc : level) {
      const int32_t source = mapId(pin_ids, arc.source_pin);
      const int32_t sink = mapId(pin_ids, arc.sink_pin);
      const int32_t cell_id = cell_ids.contains(arc.library_cell) ? cell_ids.at(arc.library_cell) : -1;
      const int32_t arc_source = arc.is_clock_arc ? mapId(clock_pin_indices, arc.source_pin) : source;
      const int32_t owner_id = mapId(node_ids, arc.owner_name);
      const int32_t level_arc_id = static_cast<int32_t>(flat_inst_arcs_by_level.size());
      if (!arc.is_clock_arc && source >= 0 && sink >= 0) {
        outgoing[source].push_back(sink);
        outgoing_arc[source].push_back(level_arc_id);
        incoming[sink].push_back(source);
        incoming_arc[sink].push_back(level_arc_id);
      }
      if (owner_id >= 0) {
        inst_arc_ids[owner_id].push_back(level_arc_id);
        if (level_nodes.insert(owner_id).second)
          inst_topo_ids.push_back(owner_id);
      }
      flat_inst_arcs_by_level.push_back(
          {arc_source, sink, cell_id, lutId(cell_id, arc.library_arc_id), arc.sense, arc.timing_type, arc.library_arc_id, owner_id});
    }
    flat_inst_arcs_by_level_start.push_back(static_cast<int64_t>(flat_inst_arcs_by_level.size()));
    arc_level_start.push_back(static_cast<int64_t>(flat_inst_arcs_by_level.size()));
    inst_topo_start.push_back(static_cast<int64_t>(inst_topo_ids.size()));
  }
  inst_flat_arcs_start.push_back(0);
  for (const auto& ids : inst_arc_ids) {
    appendValues(inst_flat_arcs, ids);
    inst_flat_arcs_start.push_back(static_cast<int64_t>(inst_flat_arcs.size()));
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
  for (std::size_t pin_id = 0; pin_id < pin_names.size(); ++pin_id) {
    appendValues(flat_pin_to_graph, outgoing[pin_id]);
    appendValues(flat_pin_to_graph_reverse, incoming[pin_id]);
    appendValues(pin_pred_pin, incoming[pin_id]);
    appendValues(pin_pred_arc_id, incoming_arc[pin_id]);
    appendValues(pin_succ_pin, outgoing[pin_id]);
    appendValues(pin_succ_arc_id, outgoing_arc[pin_id]);
    flat_pin_to_graph_start.push_back(static_cast<int64_t>(flat_pin_to_graph.size()));
    flat_pin_to_graph_start_reverse.push_back(static_cast<int64_t>(flat_pin_to_graph_reverse.size()));
    pin_pred_start.push_back(static_cast<int64_t>(pin_pred_pin.size()));
    pin_succ_start.push_back(static_cast<int64_t>(pin_succ_pin.size()));
    const std::string name = pin_names[pin_id];
    const std::size_t separator = name.find(':');
    const std::string owner = separator == std::string::npos ? name : name.substr(0, separator);
    pin_to_inst_id.push_back(mapId(node_ids, owner));
    pin_to_node_id.push_back(mapId(node_ids, owner));
  }

  for (std::size_t i = 0; i < pin_names.size(); ++i) {
    const auto pin_it = timing_pins.find(pin_names[i]);
    const TimingPinData& pin = pin_it == timing_pins.end() ? empty_pin : *pin_it->second;
    if (pin_it == timing_pins.end())
      timing_diagnostics.push_back("PyPlaceDB pin missing from timing snapshot");
    if (i >= geometry.pin2net_map.size())
      pin2net_map_tail.push_back(mapId(net_ids, pin.net_name));
  }
}

}  // namespace python_interface
