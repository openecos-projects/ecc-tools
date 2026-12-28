/**
 * @file   PlaceDBTiming.h
 * @brief  Timing export of a placement snapshot, without Python types
 *
 * The timing part of PyPlaceDB (init_timing, init_min_timing,
 * init_sparse_timing) as plain C++ data. PlaceDBTiming::build remaps an
 * ista::TimingData snapshot onto the pin/node/net ids of a PlaceDB geometry
 * snapshot, in the same order and with the same arithmetic PyPlaceDB used;
 * PyPlaceDB converts the result to its Python attributes and native callers
 * use it directly. Field names are the PyPlaceDB attribute names.
 */

#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "PlaceDB.h"

namespace idm {
class DataManager;
}

namespace ista {
struct TimingData;
}

namespace python_interface {

/// (valid[rise], valid[fall]) and (reason[rise], reason[fall]); Python tuples.
struct TimingQualification
{
  std::array<bool, 2> valid{false, false};
  std::array<int32_t, 2> reason{0, 0};
};

/// One LUT of a flat_luts family: values, both axes and (len(axis0), len(axis1)).
struct TimingLut
{
  std::vector<double> values;
  std::vector<double> axis1;
  std::vector<double> axis2;
  std::array<std::size_t, 2> dim{0, 0};
};

struct TimingClockInfo
{
  std::string name;
  double period_ps = 0, rise_edge_ps = 0, fall_edge_ps = 0, setup_uncertainty_ps = 0, hold_uncertainty_ps = 0;
  std::vector<double> waveform_ps;
};

/// (name, main_id, size_index, vt_index)
struct TimingLibcellInfo
{
  std::string name;
  int32_t main_id, size_index, vt_index;
};

/// (name, size_limit, vt_limit)
struct TimingMainTypeLimit
{
  std::string name;
  int32_t size_limit, vt_limit;
};

/// (source_port, sink_port, cell_id, local_arc_id, sense, trigger)
struct TimingLibarcInfo
{
  std::string source_port, sink_port;
  int32_t cell_id, local_arc_id, sense, trigger;
};

/// endpoints_{timing_check,constraint}_arcs row:
/// [source (pin id or clock-pin index), sink pin, cell id, lut id, sense, timing type, check type, library arc id]
using TimingEndpointArcRow = std::array<int32_t, 8>;

/// flat_inst_arcs_by_level row:
/// (source, sink, cell id, lut id, sense, timing type, library arc id, owner node)
using TimingLevelArcRow = std::array<int32_t, 8>;

struct TimingHoldLaunch
{
  int32_t start_pin, launch_pin;
  std::string launch_clock, path_tag;
  int32_t source_type, data_transition, launch_transition;
  double arrival_ps, slew_ps, launch_time_ps, launch_slew_ps;
};

struct TimingHoldContext
{
  int32_t start_pin, native_start_pin, launch_pin, endpoint_pin, capture_pin;
  std::string launch_clock, capture_clock, path_tag;
  int32_t source_type, check_type, data_transition, launch_transition, capture_transition, capture_pin_transition,
      capture_edge_index, selected_check_arc_idx;
  double arrival_ps, required_ps, normal_required_ps, data_slew_ps, launch_time_ps, launch_clock_arrival_ps,
      launch_clock_slew_ps, capture_edge_ps, capture_arrival_ps, capture_slew_ps, check_time_ps, uncertainty_ps, cppr_ps;
};

/// A NumPy array of the sparse export: int64, uint8 or float64 values,
/// one-dimensional (columns == 0) or with that many columns.
struct SparseTimingArray
{
  std::variant<std::vector<int64_t>, std::vector<uint8_t>, std::vector<double>> values;
  int columns = 0;
};

/// timing_sparse / timing_min_sparse: arrays and metadata (the Python
/// digests are computed by the converter from these).
struct SparseTimingExport
{
  bool present = false;
  std::vector<std::pair<std::string, SparseTimingArray>> arrays;  ///< insertion order of the Python dict
  SparseTimingArray model_check_values;                           ///< model_arrays["check_values"]
  // metadata
  bool early = false;
  std::size_t excluded_unconnected_states = 0;
  std::size_t excluded_unconnected_checks = 0;
  std::vector<std::string> domains, tags, launch_tags, unsupported;
  int64_t sequential_instances = 0;
  std::vector<int64_t> clock_reached_pins, clock_reached_sequential_pins;
  std::vector<std::string> clock_pin_sample;

  const SparseTimingArray& array(const std::string& name) const;
};

struct PlaceDBTiming
{
  // init_timing
  std::map<std::string, int64_t> phase_calls;
  std::map<std::string, double> phase_seconds;
  int timing_schema_version = 0;
  double timing_source_time_unit_ps = 1.0;
  double timing_source_capacitance_unit_pf = 1.0;
  double timing_source_resistance_unit_ohm = 1.0;
  std::string timing_unit_provenance, timing_sdc_path, timing_spef_path, timing_parasitics_initialization;
  std::vector<std::string> timing_diagnostics;
  std::vector<std::string> timing_clock_names;
  std::vector<std::string> clock_source_net_names;  ///< effective SDC sources, not just FF clock pins or DEF USE CLOCK
  std::vector<std::string> extra_clock_net_names;   ///< clock nets discovered from STA clock pins / clock arcs / constraint arcs
  std::vector<TimingClockInfo> timing_clock_info;
  double c_unit = 1.0, r_unit = 1.0;

  std::vector<int32_t> clock_pins;
  std::vector<std::string> clk_pin_names;
  std::vector<double> clk_pin_r_aat, clk_pin_f_aat, clk_pin_rtran, clk_pin_ftran;
  std::vector<int32_t> FF_ids;
  std::vector<int32_t> start_points;
  std::vector<double> inrdelays, infdelays, inrtrans, inftrans;
  std::vector<int32_t> end_points;
  std::vector<double> outcaps, out_rcaps, out_fcaps;
  std::vector<TimingQualification> endpoints_max;
  std::vector<double> endpoints_rRAT, endpoints_fRAT;
  std::vector<double> backend_endpoint_rAAT, backend_endpoint_fAAT, backend_endpoint_rRAT, backend_endpoint_fRAT;
  std::vector<double> backend_endpoint_rSlew, backend_endpoint_fSlew;
  std::vector<double> backend_endpoint_min_rAAT, backend_endpoint_min_fAAT, backend_endpoint_min_rRAT, backend_endpoint_min_fRAT;
  std::vector<int32_t> pin_2_libpin_offset;
  std::vector<int32_t> inst_main_id;
  std::vector<int32_t> inst_libcell_offset;

  std::vector<std::string> flat_libcell_names;
  std::vector<TimingLibcellInfo> flat_libcell_info;
  std::vector<double> flat_libcell_width, flat_libcell_height, flat_libcell_leakage;
  std::vector<int64_t> main_id_2_cell_id_start;
  std::vector<bool> main_id_is_sizeable;
  std::vector<int64_t> buffer_main_type_candidate_indices;
  std::vector<TimingMainTypeLimit> flat_libcell_main_id2size_vt_limit;
  int32_t buffer_main_type_index = -1;
  std::string buffer_main_type_status = "unsupported";

  std::vector<int32_t> cell_id_2_arc_id_start, cell_id_2_libpin_id_start;
  std::vector<std::string> flat_lib_pin_names;
  std::vector<int32_t> flat_lib_pin_offset_x, flat_lib_pin_offset_y;
  std::vector<double> flat_lib_pin_cap, flat_lib_pin_rcap, flat_lib_pin_fcap, flat_lib_pin_min_rcap, flat_lib_pin_min_fcap;
  std::vector<double> flat_lib_pin_cap_limit, flat_lib_pin_slew_limit;
  std::vector<TimingLibarcInfo> flat_libarc_info;
  std::vector<int32_t> flat_libarc_check_types;
  std::vector<bool> flat_libarc_is_latch_data;
  std::vector<TimingLut> f_delay_luts, r_delay_luts, f_trans_luts, r_trans_luts, f_check_luts, r_check_luts;

  std::vector<TimingEndpointArcRow> endpoints_constraint_arcs;
  std::vector<TimingQualification> endpoints_constraint_max;
  std::vector<TimingEndpointArcRow> endpoints_timing_check_arcs;
  std::vector<TimingQualification> endpoints_timing_check_max;

  std::vector<int32_t> net2driver_pin_map;
  std::vector<std::array<int32_t, 2>> net_flat_arcs;
  std::vector<int32_t> net_flat_arcs_start;

  std::vector<int32_t> arc_src_pin, arc_dst_pin, arc_libcell_id, arc_libarc_id, arc_inst_id, arc_sense, arc_type, arc_offset;
  std::vector<TimingLevelArcRow> flat_inst_arcs_by_level;
  std::vector<int64_t> flat_inst_arcs_by_level_start, arc_level_start;
  std::vector<int32_t> inst_topo_ids;
  std::vector<int64_t> inst_topo_start;
  std::vector<int32_t> inst_flat_arcs;
  std::vector<int64_t> inst_flat_arcs_start;
  std::vector<int32_t> flat_pin_to_graph, flat_pin_to_graph_reverse, pin_pred_pin, pin_pred_arc_id, pin_succ_pin, pin_succ_arc_id;
  std::vector<int64_t> flat_pin_to_graph_start, flat_pin_to_graph_start_reverse, pin_pred_start, pin_succ_start;
  std::vector<int32_t> pin_to_inst_id, pin_to_node_id;
  /// pin2net_map entries appended for pins past the geometry pin2net_map
  std::vector<int32_t> pin2net_map_tail;

  // init_min_timing
  int hold_schema_version = 0;
  std::vector<TimingQualification> endpoints_min;
  std::vector<double> backend_endpoint_min_rSlew, backend_endpoint_min_fSlew;
  std::vector<double> min_outcaps_rise, min_outcaps_fall;
  std::vector<TimingQualification> endpoints_timing_check_min;
  std::vector<double> min_inrdelays, min_infdelays, min_inrtrans, min_inftrans;
  std::vector<std::array<bool, 2>> startpoints_min_valid;
  std::vector<TimingHoldLaunch> hold_launches;
  std::vector<TimingHoldContext> hold_contexts;

  // init_sparse_timing
  SparseTimingExport timing_sparse, timing_min_sparse;

  /// Remap snapshot onto geometry. db supplies LEF routing RC and the
  /// physical masters; it may be null.
  static PlaceDBTiming build(const ista::TimingData& snapshot, const PlaceDB& geometry, idm::DataManager* db);

 private:
  void init_timing(const ista::TimingData& snapshot, const PlaceDB& geometry, idm::DataManager* db);
  void init_min_timing(const ista::TimingData& snapshot, const PlaceDB& geometry);
  void init_sparse_timing(const ista::TimingData& snapshot, const PlaceDB& geometry);
};

}  // namespace python_interface
