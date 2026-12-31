// placedb_dump --config db.json --tech tech.lef --lef a.lef [--lef b.lef ...]
//              --def design.def[.gz] [--with-sta] [--timing inputs.json] --out snapshot.json
//
// Loads a design like ECC's load_design (init_config, tech LEF, LEFs, DEF) and
// writes the PlaceDB geometry snapshot as JSON, with PyPlaceDB field names.
// --timing (implies --with-sta) starts the placement timing session with the
// inputs of ECCToolsModule.prepare_place_timing (lib_paths, sdc_path,
// spef_path, config, work_dir, thread_number, max_paths, timing_mode) and adds
// the PlaceDBTiming export under "timing", in PyPlaceDB attribute layout.
// --sizing requests.json [--sizing-def-prefix <p>] runs each request
// ([{name, cell_ids, targets}]) on a freshly loaded design through
// applySizing, adds the summaries under "sizing" and saves <p><name>.def.
// --buffers actions.json [--buffers-def <path>] applies the buffer actions
// (PyPlaceDB.apply_buffer_actions dicts) through applyBufferActions, adds the
// summary under "buffers" and saves the DEF.

#include <cmath>
#include <cstdio>
#include <limits>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "PlaceoptSession.h"
#include "json.hpp"

using python_interface::PlaceDB;
using python_interface::PlaceDBTiming;

namespace {

nlohmann::json rects(const std::vector<PlaceDB::Rect>& values)
{
  nlohmann::json out = nlohmann::json::array();
  for (const auto& r : values) {
    out.push_back({r[0], r[1], r[2], r[3]});
  }
  return out;
}

nlohmann::json to_json(const PlaceDB& g)
{
  nlohmann::json out;
  out["num_nodes"] = g.num_nodes;
  out["num_terminals"] = g.num_terminals;
  out["num_terminal_NIs"] = g.num_terminal_NIs;
  out["num_movable_pins"] = g.num_movable_pins;
  out["node_names"] = g.node_names;
  out["node_x"] = g.node_x;
  out["node_y"] = g.node_y;
  out["node_orient"] = g.node_orient;
  out["node_size_x"] = g.node_size_x;
  out["node_size_y"] = g.node_size_y;
  out["node2orig_node_map"] = g.node2orig_node_map;
  out["node_is_hard_macro"] = g.node_is_hard_macro;
  out["macro_writeback_candidate"] = g.macro_writeback_candidate;
  out["pin_names"] = g.pin_names;
  out["pin_direct"] = g.pin_direct;
  out["pin_offset_x"] = g.pin_offset_x;
  out["pin_offset_y"] = g.pin_offset_y;
  out["pin2node_map"] = g.pin2node_map;
  out["pin2net_map"] = g.pin2net_map;
  out["net_names"] = g.net_names;
  out["clock_net_names"] = g.clock_net_names;
  out["net_weights"] = g.net_weights;
  out["net2pin_map"] = g.net2pin_map;
  out["flat_net2pin_map"] = g.flat_net2pin_map;
  out["flat_net2pin_start_map"] = g.flat_net2pin_start_map;
  out["node2pin_map"] = g.node2pin_map;
  out["flat_node2pin_map"] = g.flat_node2pin_map;
  out["flat_node2pin_start_map"] = g.flat_node2pin_start_map;
  out["rows"] = rects(g.rows);
  nlohmann::json regions = nlohmann::json::array();
  for (const auto& region : g.regions) {
    regions.push_back(rects(region));
  }
  out["regions"] = regions;
  out["flat_region_boxes"] = rects(g.flat_region_boxes);
  out["flat_region_boxes_start"] = g.flat_region_boxes_start;
  out["node2fence_region_map"] = g.node2fence_region_map;
  out["m2_pg_rail_blockage_rects"] = g.m2_pg_rail_blockage_rects;
  out["m2_pg_rail_boxes"] = rects(g.m2_pg_rail_boxes);
  out["m2_pg_rail_density_boxes"] = rects(g.m2_pg_rail_density_boxes);
  out["xl"] = g.xl;
  out["yl"] = g.yl;
  out["xh"] = g.xh;
  out["yh"] = g.yh;
  out["row_height"] = g.row_height;
  out["site_width"] = g.site_width;
  out["dbu"] = g.dbu;
  out["total_fixed_node_area"] = g.total_fixed_node_area;
  out["total_space_area"] = g.total_space_area;
  return out;
}

void put_qualifications(nlohmann::json& out, const std::string& prefix, const std::vector<python_interface::TimingQualification>& values)
{
  nlohmann::json valid = nlohmann::json::array();
  nlohmann::json reason = nlohmann::json::array();
  for (const auto& value : values) {
    valid.push_back(value.valid);
    reason.push_back(value.reason);
  }
  out[prefix + "_valid"] = valid;
  out[prefix + "_reason"] = reason;
}

void put_luts(nlohmann::json& out, const std::string& prefix, const std::vector<python_interface::TimingLut>& luts)
{
  nlohmann::json values = nlohmann::json::array(), axis1 = nlohmann::json::array(), axis2 = nlohmann::json::array(),
                 dims = nlohmann::json::array();
  for (const auto& lut : luts) {
    values.push_back(lut.values);
    axis1.push_back(lut.axis1);
    axis2.push_back(lut.axis2);
    dims.push_back(lut.dim);
  }
  out[prefix + "_flat_luts_values"] = values;
  out[prefix + "_flat_luts_trans_table"] = axis1;
  out[prefix + "_flat_luts_cap_table"] = axis2;
  out[prefix + "_flat_luts_dim"] = dims;
}

nlohmann::json sparse_json(const python_interface::SparseTimingExport& view)
{
  nlohmann::json out = nlohmann::json::object();
  if (!view.present) {
    return out;
  }
  auto array = [](const python_interface::SparseTimingArray& a) {
    nlohmann::json values;
    std::size_t size = 0;
    std::visit(
        [&](const auto& v) {
          values = v;
          size = v.size();
        },
        a.values);
    // NumPy dtype kind of the converted array: int64 'i', uint8 'u', float64 'f'.
    const char* kind = a.values.index() == 0 ? "i" : (a.values.index() == 1 ? "u" : "f");
    nlohmann::json shape = a.columns == 0 ? nlohmann::json::array({size}) : nlohmann::json::array({size / a.columns, a.columns});
    return nlohmann::json{{"values", values}, {"shape", shape}, {"kind", kind}};
  };
  nlohmann::json arrays = nlohmann::json::object();
  for (const auto& [name, values] : view.arrays) {
    arrays[name] = array(values);
  }
  out["arrays"] = arrays;
  out["model_check_values"] = array(view.model_check_values);
  out["metadata"] = {{"format_version", 3},
                     {"analysis", view.early ? "min" : "max"},
                     {"excluded_unconnected_states", view.excluded_unconnected_states},
                     {"domains", view.domains},
                     {"tags", view.tags},
                     {"launch_tags", view.launch_tags},
                     {"unsupported", view.unsupported},
                     {"sequential_instances", view.sequential_instances},
                     {"clock_reached_pins", view.clock_reached_pins},
                     {"clock_reached_sequential_pins", view.clock_reached_sequential_pins},
                     {"clock_pin_sample", view.clock_pin_sample}};
  if (view.excluded_unconnected_checks > 0) {
    out["metadata"]["excluded_unconnected_checks"] = view.excluded_unconnected_checks;
  }
  return out;
}

nlohmann::json to_json(const PlaceDBTiming& t, const PlaceDB& g)
{
  nlohmann::json out;
  out["timing_preparation"] = {{"phase_calls", t.phase_calls}, {"phase_seconds", t.phase_seconds}};
  out["timing_schema_version"] = t.timing_schema_version;
  out["timing_source_time_unit_ps"] = t.timing_source_time_unit_ps;
  out["timing_source_capacitance_unit_pf"] = t.timing_source_capacitance_unit_pf;
  out["timing_source_resistance_unit_ohm"] = t.timing_source_resistance_unit_ohm;
  out["timing_unit_provenance"] = t.timing_unit_provenance;
  out["timing_sdc_path"] = t.timing_sdc_path;
  out["timing_spef_path"] = t.timing_spef_path;
  out["timing_parasitics_initialization"] = t.timing_parasitics_initialization;
  out["timing_diagnostics"] = t.timing_diagnostics;
  out["timing_clock_names"] = t.timing_clock_names;
  out["clock_source_net_names"] = t.clock_source_net_names;
  nlohmann::json clocks = nlohmann::json::array();
  for (const auto& c : t.timing_clock_info) {
    clocks.push_back({c.name, c.period_ps, c.rise_edge_ps, c.fall_edge_ps, c.setup_uncertainty_ps, c.hold_uncertainty_ps, c.waveform_ps});
  }
  out["timing_clock_info"] = clocks;
  out["c_unit"] = t.c_unit;
  out["r_unit"] = t.r_unit;
#define PUT(name) out[#name] = t.name
  PUT(clock_pins);
  PUT(clk_pin_names);
  PUT(clk_pin_r_aat);
  PUT(clk_pin_f_aat);
  PUT(clk_pin_rtran);
  PUT(clk_pin_ftran);
  PUT(FF_ids);
  PUT(start_points);
  PUT(inrdelays);
  PUT(infdelays);
  PUT(inrtrans);
  PUT(inftrans);
  PUT(end_points);
  PUT(outcaps);
  put_qualifications(out, "endpoints_max", t.endpoints_max);
  PUT(endpoints_rRAT);
  PUT(endpoints_fRAT);
  PUT(backend_endpoint_rAAT);
  PUT(backend_endpoint_fAAT);
  PUT(backend_endpoint_rRAT);
  PUT(backend_endpoint_fRAT);
  PUT(backend_endpoint_rSlew);
  PUT(backend_endpoint_fSlew);
  PUT(backend_endpoint_min_rAAT);
  PUT(backend_endpoint_min_fAAT);
  PUT(backend_endpoint_min_rRAT);
  PUT(backend_endpoint_min_fRAT);
  PUT(pin_2_libpin_offset);
  PUT(inst_main_id);
  PUT(inst_libcell_offset);
  PUT(flat_libcell_names);
  nlohmann::json cells = nlohmann::json::array();
  for (const auto& c : t.flat_libcell_info) {
    cells.push_back({c.name, c.main_id, c.size_index, c.vt_index});
  }
  out["flat_libcell_info"] = cells;
  PUT(flat_libcell_width);
  PUT(flat_libcell_height);
  PUT(flat_libcell_leakage);
  PUT(main_id_2_cell_id_start);
  PUT(main_id_is_sizeable);
  PUT(buffer_main_type_candidate_indices);
  nlohmann::json limits = nlohmann::json::array();
  for (const auto& l : t.flat_libcell_main_id2size_vt_limit) {
    limits.push_back({l.name, l.size_limit, l.vt_limit});
  }
  out["flat_libcell_main_id2size_vt_limit"] = limits;
  PUT(buffer_main_type_index);
  PUT(buffer_main_type_status);
  PUT(cell_id_2_arc_id_start);
  PUT(cell_id_2_libpin_id_start);
  PUT(flat_lib_pin_names);
  PUT(flat_lib_pin_offset_x);
  PUT(flat_lib_pin_offset_y);
  PUT(flat_lib_pin_cap);
  PUT(flat_lib_pin_rcap);
  PUT(flat_lib_pin_fcap);
  PUT(flat_lib_pin_min_rcap);
  PUT(flat_lib_pin_min_fcap);
  PUT(flat_lib_pin_cap_limit);
  PUT(flat_lib_pin_slew_limit);
  nlohmann::json arcs = nlohmann::json::array();
  for (const auto& a : t.flat_libarc_info) {
    arcs.push_back({a.source_port, a.sink_port, a.cell_id, a.local_arc_id, a.sense, a.trigger});
  }
  out["flat_libarc_info"] = arcs;
  PUT(flat_libarc_check_types);
  PUT(flat_libarc_is_latch_data);
  put_luts(out, "f_delay", t.f_delay_luts);
  put_luts(out, "r_delay", t.r_delay_luts);
  put_luts(out, "f_trans", t.f_trans_luts);
  put_luts(out, "r_trans", t.r_trans_luts);
  put_luts(out, "f_check", t.f_check_luts);
  put_luts(out, "r_check", t.r_check_luts);
  PUT(endpoints_constraint_arcs);
  put_qualifications(out, "endpoints_constraint_max", t.endpoints_constraint_max);
  PUT(endpoints_timing_check_arcs);
  put_qualifications(out, "endpoints_timing_check_max", t.endpoints_timing_check_max);
  PUT(net2driver_pin_map);
  PUT(net_flat_arcs);
  PUT(net_flat_arcs_start);
  PUT(arc_src_pin);
  PUT(arc_dst_pin);
  PUT(arc_libcell_id);
  PUT(arc_libarc_id);
  PUT(arc_inst_id);
  PUT(arc_sense);
  PUT(arc_type);
  PUT(arc_offset);
  PUT(flat_inst_arcs_by_level);
  PUT(flat_inst_arcs_by_level_start);
  PUT(arc_level_start);
  PUT(inst_topo_ids);
  PUT(inst_topo_start);
  PUT(inst_flat_arcs);
  PUT(inst_flat_arcs_start);
  PUT(flat_pin_to_graph);
  PUT(flat_pin_to_graph_reverse);
  PUT(pin_pred_pin);
  PUT(pin_pred_arc_id);
  PUT(pin_succ_pin);
  PUT(pin_succ_arc_id);
  PUT(flat_pin_to_graph_start);
  PUT(flat_pin_to_graph_start_reverse);
  PUT(pin_pred_start);
  PUT(pin_succ_start);
  PUT(pin_to_inst_id);
  PUT(pin_to_node_id);
  out["endpoint_pin_ids"] = t.end_points;
  out["start_pin_ids"] = t.start_points;
  std::vector<int32_t> pin2net_map = g.pin2net_map;
  pin2net_map.insert(pin2net_map.end(), t.pin2net_map_tail.begin(), t.pin2net_map_tail.end());
  out["pin2net_map"] = pin2net_map;
  PUT(hold_schema_version);
  put_qualifications(out, "endpoints_min", t.endpoints_min);
  PUT(backend_endpoint_min_rSlew);
  PUT(backend_endpoint_min_fSlew);
  PUT(min_outcaps_rise);
  PUT(min_outcaps_fall);
  put_qualifications(out, "endpoints_timing_check_min", t.endpoints_timing_check_min);
  PUT(min_inrdelays);
  PUT(min_infdelays);
  PUT(min_inrtrans);
  PUT(min_inftrans);
  PUT(startpoints_min_valid);
#undef PUT
  nlohmann::json launches = nlohmann::json::array();
  for (const auto& l : t.hold_launches) {
    launches.push_back({{"start_pin", l.start_pin},
                        {"launch_pin", l.launch_pin},
                        {"launch_clock", l.launch_clock},
                        {"path_tag", l.path_tag},
                        {"source_type", l.source_type},
                        {"data_transition", l.data_transition},
                        {"launch_transition", l.launch_transition},
                        {"arrival_ps", l.arrival_ps},
                        {"slew_ps", l.slew_ps},
                        {"launch_time_ps", l.launch_time_ps},
                        {"launch_slew_ps", l.launch_slew_ps}});
  }
  out["hold_launches"] = launches;
  nlohmann::json contexts = nlohmann::json::array();
  for (const auto& c : t.hold_contexts) {
    contexts.push_back({{"start_pin", c.start_pin},
                        {"native_start_pin", c.native_start_pin},
                        {"launch_pin", c.launch_pin},
                        {"endpoint_pin", c.endpoint_pin},
                        {"capture_pin", c.capture_pin},
                        {"launch_clock", c.launch_clock},
                        {"capture_clock", c.capture_clock},
                        {"path_tag", c.path_tag},
                        {"source_type", c.source_type},
                        {"check_type", c.check_type},
                        {"data_transition", c.data_transition},
                        {"launch_transition", c.launch_transition},
                        {"capture_transition", c.capture_transition},
                        {"capture_pin_transition", c.capture_pin_transition},
                        {"capture_edge_index", c.capture_edge_index},
                        {"selected_check_arc_idx", c.selected_check_arc_idx},
                        {"arrival_ps", c.arrival_ps},
                        {"required_ps", c.required_ps},
                        {"normal_required_ps", c.normal_required_ps},
                        {"data_slew_ps", c.data_slew_ps},
                        {"launch_time_ps", c.launch_time_ps},
                        {"launch_clock_arrival_ps", c.launch_clock_arrival_ps},
                        {"launch_clock_slew_ps", c.launch_clock_slew_ps},
                        {"capture_edge_ps", c.capture_edge_ps},
                        {"capture_arrival_ps", c.capture_arrival_ps},
                        {"capture_slew_ps", c.capture_slew_ps},
                        {"check_time_ps", c.check_time_ps},
                        {"uncertainty_ps", c.uncertainty_ps},
                        {"cppr_ps", c.cppr_ps}});
  }
  out["hold_contexts"] = contexts;
  out["timing_sparse"] = sparse_json(t.timing_sparse);
  out["timing_min_sparse"] = sparse_json(t.timing_min_sparse);
  return out;
}

ecc_placeopt_native::PlaceTimingInputs timing_inputs(const std::string& path)
{
  const auto json = nlohmann::json::parse(std::ifstream(path));
  ecc_placeopt_native::PlaceTimingInputs inputs;
  for (const auto& lib : json.value("lib_paths", nlohmann::json::array())) {
    inputs.lib_paths.emplace_back(lib.get<std::string>());
  }
  inputs.sdc_path = json.value("sdc_path", "");
  inputs.spef_path = json.value("spef_path", "");
  inputs.rcx_config = json.value("rcx_config", "");
  inputs.config = json.value("config", "");
  inputs.work_dir = json.value("work_dir", "");
  inputs.thread_number = json.value("thread_number", 2);
  inputs.max_paths = json.value("max_paths", 20);
  inputs.timing_mode = json.value("timing_mode", "model_only");
  return inputs;
}

nlohmann::json to_json(const python_interface::SizingSummary& s)
{
  nlohmann::json rejected = nlohmann::json::array();
  for (const auto& r : s.rejected_actions) {
    rejected.push_back({{"index", r.index}, {"reason", r.reason}});
  }
  return {{"ok", s.ok},
          {"accepted_count", s.accepted_count},
          {"rejected_count", s.rejected_actions.size()},
          {"failed_count", s.failed_count},
          {"committed_instance_names", s.committed_instance_names},
          {"rejected_actions", rejected},
          {"requires_refresh", s.requires_refresh},
          {"message", s.message}};
}

nlohmann::json to_json(const python_interface::BufferSummary& s)
{
  nlohmann::json rejected = nlohmann::json::array();
  for (const auto& r : s.rejected_actions) {
    rejected.push_back({{"index", r.index}, {"reason", r.reason}});
  }
  return {{"status", s.status},
          {"ok", s.ok},
          {"accepted_count", s.accepted_count},
          {"rejected_count", s.rejected_actions.size()},
          {"failed_count", s.failed_count},
          {"committed_buffer_instance_names", s.committed_buffer_instance_names},
          {"committed_downstream_net_names", s.committed_downstream_net_names},
          {"moved_load_pin_names", s.moved_load_pin_names},
          {"rejected_actions", rejected},
          {"topology_mutated", s.topology_mutated},
          {"requires_refresh", s.requires_refresh},
          {"message", s.message}};
}

python_interface::BufferAction buffer_action_from_json(const nlohmann::json& a)
{
  python_interface::BufferAction action;
  auto text = [&](const char* key) { return a.contains(key) && a[key].is_string() ? a[key].get<std::string>() : std::string{}; };
  auto integer = [&](const char* key, int32_t fallback) { return a.contains(key) ? a[key].get<int32_t>() : fallback; };
  action.action_kind = text("action_kind");
  action.net_name = text("net_name");
  action.driver_pin_name = text("driver_pin_name");
  if (a.contains("downstream_pin_names") && a["downstream_pin_names"].is_array()) {
    action.load_pin_names = a["downstream_pin_names"].get<std::vector<std::string>>();
  }
  if (action.load_pin_names.empty() && !text("load_pin_name").empty()) {
    action.load_pin_names.push_back(text("load_pin_name"));
  }
  action.buffer_master_name = text("buffer_master_name");
  // action_coordinate: a finite number with an integer value in int32 range.
  auto coordinate = [&](const char* key) -> std::optional<int32_t> {
    if (!a.contains(key) || !a[key].is_number()) {
      return std::nullopt;
    }
    const double value = a[key].get<double>();
    if (!std::isfinite(value) || std::round(value) != value || value < std::numeric_limits<int32_t>::min()
        || value > std::numeric_limits<int32_t>::max()) {
      return std::nullopt;
    }
    return static_cast<int32_t>(value);
  };
  const auto x = coordinate("candidate_location_x_dbu");
  const auto y = coordinate("candidate_location_y_dbu");
  if (x && y) {
    action.x = x;
    action.y = y;
  }
  action.segment_tree_depth = integer("segment_tree_depth", -1);
  action.segment_parent_node_id = integer("segment_parent_node_id", -1);
  action.segment_child_node_id = integer("segment_child_node_id", -1);
  action.segment_split_ratio = a.contains("segment_split_ratio") ? a["segment_split_ratio"].get<double>() : 0.0;
  return action;
}

int usage()
{
  std::cerr << "usage: placedb_dump --config db.json --tech tech.lef --lef a.lef [--lef ...] --def design.def [--with-sta] [--timing inputs.json] [--routability <x> <y>] [--sizing requests.json [--sizing-def-prefix p]] [--buffers actions.json [--buffers-def out.def]] --out out.json\n";
  return 2;
}

}  // namespace

int main(int argc, char** argv)
{
  ecc_placeopt_native::DbPaths paths;
  std::string tech;
  std::vector<std::filesystem::path> lefs;
  std::string def;
  std::string out_path;
  std::string timing_path;
  std::string sizing_path;
  std::string sizing_def_prefix;
  std::string buffers_path;
  std::string buffers_def;
  int route_x = 0, route_y = 0;
  python_interface::PlaceDBOptions options;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (arg == "--config") {
      paths.config = value();
    } else if (arg == "--tech") {
      tech = value();
    } else if (arg == "--lef") {
      lefs.emplace_back(value());
    } else if (arg == "--def") {
      def = value();
    } else if (arg == "--with-sta") {
      options.with_sta = true;
    } else if (arg == "--timing") {
      timing_path = value();
      options.with_sta = true;
    } else if (arg == "--routability") {
      // --routability <grids x> <grids y>
      route_x = std::stoi(value());
      route_y = std::stoi(value());
    } else if (arg == "--sizing") {
      sizing_path = value();
    } else if (arg == "--sizing-def-prefix") {
      sizing_def_prefix = value();
    } else if (arg == "--buffers") {
      buffers_path = value();
    } else if (arg == "--buffers-def") {
      buffers_def = value();
    } else if (arg == "--out") {
      out_path = value();
    } else {
      return usage();
    }
  }
  if (tech.empty() || lefs.empty() || def.empty() || out_path.empty()) {
    return usage();
  }

  if (!ecc_placeopt_native::initConfig(paths) || !ecc_placeopt_native::initTechLef(tech) || !ecc_placeopt_native::initLef(lefs)
      || !ecc_placeopt_native::readDef(def)) {
    std::cerr << "placedb_dump: failed to load the design\n";
    return 1;
  }
  std::optional<ecc_placeopt_native::PlaceTimingInputs> inputs;
  if (!timing_path.empty()) {
    inputs = timing_inputs(timing_path);
    ecc_placeopt_native::preparePlaceTiming(*inputs);
  }
  const PlaceDB geometry = ecc_placeopt_native::buildPlaceDB(options);
  nlohmann::json out = to_json(geometry);
  if (inputs) {
    out["timing"] = to_json(ecc_placeopt_native::buildPlaceDBTiming(geometry, inputs->timing_mode == "model_only"), geometry);
  }
  if (route_x > 0) {
    const auto r = ecc_placeopt_native::buildPlaceDBRoutability(geometry, route_x, route_y);
    out["routability"] = {{"num_routing_grids_x", r.num_routing_grids_x}, {"num_routing_grids_y", r.num_routing_grids_y},
                          {"routing_grid_xl", r.routing_grid_xl}, {"routing_grid_yl", r.routing_grid_yl},
                          {"routing_grid_xh", r.routing_grid_xh}, {"routing_grid_yh", r.routing_grid_yh},
                          {"routing_grids_size_x", r.routing_grids_size_x}, {"routing_grids_size_y", r.routing_grids_size_y},
                          {"unit_horizontal_capacities", r.unit_horizontal_capacities},
                          {"unit_vertical_capacities", r.unit_vertical_capacities},
                          {"initial_horizontal_demand_map", r.initial_horizontal_demand_map},
                          {"initial_vertical_demand_map", r.initial_vertical_demand_map},
                          {"min_wire_widths", r.min_wire_widths}, {"min_wire_spacings", r.min_wire_spacings}};
  }
  if (!sizing_path.empty()) {
    nlohmann::json results = nlohmann::json::object();
    for (const auto& request : nlohmann::json::parse(std::ifstream(sizing_path))) {
      // Each request runs on a freshly loaded design, as the comparison does in Python.
      ecc_placeopt_native::resetData();
      if (!ecc_placeopt_native::initConfig(paths) || !ecc_placeopt_native::initTechLef(tech) || !ecc_placeopt_native::initLef(lefs)
          || !ecc_placeopt_native::readDef(def)) {
        std::cerr << "placedb_dump: failed to reload the design\n";
        return 1;
      }
      const PlaceDB snapshot = ecc_placeopt_native::buildPlaceDB({});
      const auto summary = ecc_placeopt_native::applySizing(snapshot, request.at("cell_ids").get<std::vector<int>>(),
                                                            request.at("targets").get<std::vector<std::string>>());
      const auto name = request.at("name").get<std::string>();
      results[name] = to_json(summary);
      if (!sizing_def_prefix.empty()) {
        ecc_placeopt_native::saveDef(sizing_def_prefix + name + ".def");
      }
    }
    out["sizing"] = results;
  }
  if (!buffers_path.empty()) {
    std::vector<python_interface::BufferAction> actions;
    for (const auto& a : nlohmann::json::parse(std::ifstream(buffers_path))) {
      actions.push_back(buffer_action_from_json(a));
    }
    out["buffers"] = to_json(ecc_placeopt_native::applyBufferActions(actions));
    if (!buffers_def.empty()) {
      ecc_placeopt_native::saveDef(buffers_def);
    }
  }
  // Non-finite doubles are written as null by nlohmann::json.
  std::ofstream(out_path) << out.dump() << "\n";
  ecc_placeopt_native::resetData();
  return 0;
}
