// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "py_irt.h"

#include <pybind11/numpy.h>
#include <pybind11/stl.h>

#include <stdexcept>
#include <string>

#include "ExactEgr.hpp"
#include "FastEgr.hpp"
#include "RTInterface.hpp"
#include "py_path_utils.h"

namespace python_interface {

bool initRTConfigMapByJSON(const std::string& config, std::map<std::string, std::any>& config_map);
void initRTConfigMapByDict(std::map<std::string, std::string>& config_dict, std::map<std::string, std::any>& config_map);
bool initERTConfigMapByJSON(const std::string& config, std::map<std::string, std::any>& config_map);
void initERTConfigMapByDict(std::map<std::string, std::string>& config_dict, std::map<std::string, std::any>& config_map);

bool initRT(const std::optional<std::filesystem::path>& config, std::map<std::string, std::string>& config_dict)
{
  const std::string config_ = path_or_empty(config);
  std::map<std::string, std::any> config_map;

  bool pass = config_.empty() ? true : initRTConfigMapByJSON(config_, config_map);
  if (!pass) {
    return false;
  }
  initRTConfigMapByDict(config_dict, config_map);
  RTI.initRT(config_map);
  return true;
}

bool runERT(const std::optional<std::filesystem::path>& config, const pybind11::dict& config_dict)
{
  const std::string config_ = path_or_empty(config);
  std::map<std::string, std::any> config_map;

  bool pass = config_.empty() ? true : initERTConfigMapByJSON(config_, config_map);
  if (!pass) {
    return false;
  }
  std::map<std::string, std::string> values;
  for (auto [key, value] : config_dict) {
    values[key.cast<std::string>()] = std::string(pybind11::str(value));
  }
  initERTConfigMapByDict(values, config_map);
  RTI.runERT(config_map);
  return true;
}

bool runRT()
{
  if (!RTI.runRT()) {
    throw std::runtime_error("Routing stopped early. See the iRT log for details.");
  }
  return true;
}

std::string checkGlobalRouteRegion(const std::array<int32_t, 4>& bbox)
{
  return RTI.checkGlobalRouteRegion(bbox);
}

std::string checkGlobalRouteRegions(const std::vector<std::array<int32_t, 4>>& bboxes, bool export_overflow_maps)
{
  return RTI.checkGlobalRouteRegions(bboxes, export_overflow_maps);
}

bool destroyRT()
{
  RTI.destroyRT();
  return true;
}

namespace {
namespace py = pybind11;
using namespace irt;

FastEgrOptions parseOptions(const py::dict& dict)
{
  FastEgrOptions opts;
  for (auto [key, value] : dict) {
    opts[key.cast<std::string>()] = std::string(py::str(value));
  }
  return opts;
}

template <class T>
using Array = py::array_t<T, py::array::c_style | py::array::forcecast>;

template <class T>
struct InputArray
{
  Array<T> owner;
  const T* data = nullptr;
  int size = 0;

  explicit InputArray(py::handle obj, int min_index = 0)
  {
    if (obj.is_none()) {
      return;
    }
    if constexpr (std::is_integral_v<T>) {
      auto source = py::array::ensure(obj);
      if (!source || source.ndim() != 1 || source.size() > INT32_MAX) {
        throw py::value_error("Expected a one-dimensional index array");
      }
      if (source.size() > 0 && !source.dtype().is(py::dtype::of<int32_t>())) {
        if (source.dtype().kind() != 'i' && source.dtype().kind() != 'u') {
          throw py::value_error("Expected integer vertex and net indices");
        }
        // Unsigned inputs above INT64_MAX wrap during widening and must still be rejected.
        const int lower_bound = source.dtype().kind() == 'u' ? 0 : min_index;
        Array<int64_t> wide(source);
        for (py::ssize_t idx = 0; idx < wide.size(); ++idx) {
          if (wide.data()[idx] < lower_bound || wide.data()[idx] > INT32_MAX) {
            throw py::value_error("Index out of range");
          }
        }
      }
      owner = Array<T>::ensure(source);
    } else {
      owner = Array<T>::ensure(obj);
    }
    if (!owner || owner.ndim() != 1 || owner.size() > INT32_MAX) {
      throw py::value_error("Expected a one-dimensional numeric array");
    }
    size = owner.size();
    data = size ? owner.data() : nullptr;
  }
};

template <class T>
py::array toNumpyArray(std::vector<T>& values, std::vector<py::ssize_t> shape = {})
{
  if (shape.empty()) {
    shape.push_back(values.size());
  }
  auto storage = std::make_unique<std::vector<T>>(std::move(values));
  auto* ptr = storage->data();
  py::capsule owner(storage.get(), [](void* raw) { delete static_cast<std::vector<T>*>(raw); });
  storage.release();
  return py::array_t<T>(shape, ptr, owner);
}

py::dict refreshFastEgr(FastEgrSession& session, py::object x, py::object y, py::object sx, py::object sy, py::object from, py::object to,
                        py::object net, int real, py::object ignored, py::dict opts, py::object px, py::object py_pos, py::object pins,
                        py::object starts, py::object movable)
{
  InputArray<float> node_x(x);
  InputArray<float> node_y(y);
  InputArray<float> steiner_x(sx);
  InputArray<float> steiner_y(sy);
  InputArray<int32_t> edge_from(from, -1);
  InputArray<int32_t> edge_to(to, -1);
  InputArray<int32_t> edge_net(net, -1);
  InputArray<int32_t> skip(ignored);
  InputArray<float> pin_x(px);
  InputArray<float> pin_y(py_pos);
  InputArray<int32_t> pin_ids(pins);
  InputArray<int32_t> pin_offsets(starts);

  const bool pin_mode = !px.is_none();
  const int real_pins = real == -1 ? steiner_x.size : real;
  std::vector<uint8_t> mobility;
  if (!movable.is_none()) {
    auto mask = Array<bool>::ensure(movable);
    if (!mask || mask.ndim() != 1 || mask.size() != (pin_mode ? pin_x.size : real_pins)) {
      throw py::value_error("Expected one mobility flag per pin");
    }
    mobility.assign(mask.data(), mask.data() + mask.size());
  }
  const bool external = !sx.is_none();
  if (x.is_none() != y.is_none() || node_x.size != node_y.size || sx.is_none() != sy.is_none() || steiner_x.size != steiner_y.size
      || external == from.is_none() || external == to.is_none() || external == net.is_none() || edge_from.size != edge_to.size
      || edge_from.size != edge_net.size || (pin_mode && external) || px.is_none() != py_pos.is_none() || px.is_none() != pins.is_none()
      || px.is_none() != starts.is_none() || pin_x.size != pin_y.size || (pin_mode && pin_offsets.size < 1)
      || (!pin_mode && !external && !movable.is_none())) {
    throw py::value_error("Inconsistent FastEGR input arrays");
  }

  FastEgrExternalSteinerInput topology{steiner_x.data,
                                       steiner_y.data,
                                       steiner_x.size,
                                       edge_from.data,
                                       edge_to.data,
                                       edge_net.data,
                                       edge_from.size,
                                       real_pins,
                                       skip.data,
                                       skip.size,
                                       movable.is_none() ? nullptr : mobility.data()};
  FastEgrExternalPinNetlistInput pin_netlist{
      pin_x.data,       pin_y.data,           pin_x.size, pin_ids.data, pin_ids.size,
      pin_offsets.data, pin_offsets.size - 1, skip.data,  skip.size,    movable.is_none() ? nullptr : mobility.data()};
  auto cfg = fastEgrRefreshOptions(parseOptions(opts));
  const bool internal_only = !external && !pin_mode;
  FastEgrResult result;
  {
    py::gil_scoped_release release;
    result = session.refresh(node_x.data, node_y.data, node_x.size, external ? &topology : nullptr, cfg, pin_mode ? &pin_netlist : nullptr,
                             internal_only ? skip.data : nullptr, internal_only ? skip.size : 0);
  }

  py::dict out;
  py::dict metrics;
  std::vector<py::ssize_t> shape{session.get_grid().nx, session.get_grid().ny};
  if (cfg.compute_inflation_map) {
    out["inflation_overflow"] = toNumpyArray(result.inflation_overflow, shape);
  }
  out["raw_capacity_h"] = toNumpyArray(result.raw_capacity_h, shape);
  out["raw_capacity_v"] = toNumpyArray(result.raw_capacity_v, shape);
  out["fix_usage_h"] = toNumpyArray(result.fix_usage_h, shape);
  out["fix_usage_v"] = toNumpyArray(result.fix_usage_v, shape);
  out["mov_usage_h"] = toNumpyArray(result.mov_usage_h, shape);
  out["mov_usage_v"] = toNumpyArray(result.mov_usage_v, shape);
  out["wire_demand_h"] = toNumpyArray(result.wire_demand_h, shape);
  out["wire_demand_v"] = toNumpyArray(result.wire_demand_v, shape);
  out["via_demand_h"] = toNumpyArray(result.via_demand_h, shape);
  out["via_demand_v"] = toNumpyArray(result.via_demand_v, shape);
  out["overflow_h"] = toNumpyArray(result.overflow_h, shape);
  out["overflow_v"] = toNumpyArray(result.overflow_v, shape);
  out["macro_block_h"] = toNumpyArray(result.macro_block_h, shape);
  out["macro_block_v"] = toNumpyArray(result.macro_block_v, shape);
  if (cfg.return_soft_l_prob) {
    out["soft_l_prob"] = toNumpyArray(result.soft_l_prob);
  }
  if (cfg.return_hard_l_dir) {
    out["hard_l_dir"] = toNumpyArray(result.hard_l_dir);
  }
  if (cfg.return_topology) {
    out["z_edge_indices"] = toNumpyArray(result.z_edge_indices);
    out["z_seg_edge_idx"] = toNumpyArray(result.z_seg_edge_idx);
    out["z_seg_x1"] = toNumpyArray(result.z_seg_x1);
    out["z_seg_y1"] = toNumpyArray(result.z_seg_y1);
    out["z_seg_x2"] = toNumpyArray(result.z_seg_x2);
    out["z_seg_y2"] = toNumpyArray(result.z_seg_y2);
    out["steiner_x"] = toNumpyArray(result.steiner_x);
    out["steiner_y"] = toNumpyArray(result.steiner_y);
    out["edge_from"] = toNumpyArray(result.edge_from);
    out["edge_to"] = toNumpyArray(result.edge_to);
    out["edge_net_id"] = toNumpyArray(result.edge_net_id);
  }
  metrics["est_shorts"] = result.est_shorts;
  metrics["gr_wirelength"] = result.gr_wirelength;
  metrics["expected_bends"] = result.expected_bends;
  metrics["gr_num_vias"] = result.gr_num_vias;
  metrics["outbox_detour_edge_count"] = 0;
  metrics["soft_z_edge_count"] = result.soft_z_edge_count;
  metrics["congestion_z_edge_count"] = result.soft_z_edge_count;
  metrics["inflation_ovfl_max"] = result.inflation_ovfl_max;
  metrics["inflation_ovfl_mean"] = result.inflation_ovfl_mean;
  metrics["inflation_ovfl_bin_ratio"] = result.inflation_ovfl_bin_ratio;
  metrics["num_overflow_nets"] = result.num_overflow_nets;
  metrics["h_util_max"] = result.h_util_max;
  metrics["v_util_max"] = result.v_util_max;
  metrics["h_util_top1pct"] = result.h_util_top1pct;
  metrics["v_util_top1pct"] = result.v_util_top1pct;
  metrics["macro_detour_edge_count"] = result.macro_detour_edge_count;
  metrics["total_diagonal_edges"] = result.total_diagonal_edges;
  metrics["total_straight_edges"] = result.total_straight_edges;
  metrics["moved_ratio"] = result.moved_ratio;
  metrics["history_reset_triggered"] = result.history_reset_triggered;
  metrics["flip_ratio"] = result.flip_ratio;
  metrics["elapsed_ms"] = result.elapsed_ms;
  metrics["prep_ms"] = result.prep_ms;
  metrics["topo_ms"] = result.topo_ms;
  metrics["solver_ms"] = result.solver_ms;
  metrics["output_ms"] = result.output_ms;
  out["metrics"] = metrics;
  return out;
}

}  // namespace

void registerFastEgr(pybind11::module_& module)
{
  namespace py = pybind11;
  using namespace irt;
  py::class_<FastEgrSession>(module, "FastEgrSession")
      .def(py::init([](py::dict dict) {
             auto cfg = fastEgrInitOptions(parseOptions(dict));
             py::gil_scoped_release release;
             return FastEgrSession::initFromIdb(cfg);
           }),
           py::arg("config_dict") = py::dict())
      .def("refresh", refreshFastEgr, py::arg("node_x") = py::none(), py::arg("node_y") = py::none(), py::arg("steiner_x") = py::none(),
           py::arg("steiner_y") = py::none(), py::arg("edge_from") = py::none(), py::arg("edge_to") = py::none(),
           py::arg("edge_net_id") = py::none(), py::arg("num_real_pins") = -1, py::arg("ignored_net_ids") = py::none(),
           py::arg("config_dict") = py::dict(), py::arg("pin_x") = py::none(), py::arg("pin_y") = py::none(),
           py::arg("flat_net2pin") = py::none(), py::arg("flat_net2pin_start") = py::none(), py::arg("pin_movable") = py::none())
      .def("reset_history", &FastEgrSession::resetHistory, py::call_guard<py::gil_scoped_release>())
      .def("get_grid_info", [](const FastEgrSession& session) {
        const auto& grid = session.get_grid();
        py::dict info;
        info["nx"] = grid.nx;
        info["ny"] = grid.ny;
        info["x_edges"] = grid.x_edges;
        info["y_edges"] = grid.y_edges;
        info["xl"] = grid.x_edges.front();
        info["yl"] = grid.y_edges.front();
        info["xh"] = grid.x_edges.back();
        info["yh"] = grid.y_edges.back();
        info["bottom_layer_pitch"] = session.get_bottom_layer_pitch();
        info["bottom_layer_horizontal"] = session.get_bottom_layer_horizontal();
        info["bottom_layer_name"] = session.get_bottom_layer_name();
        info["top_layer_name"] = session.get_top_layer_name();
        info["active_h_layers"] = session.get_active_h_layers();
        info["active_v_layers"] = session.get_active_v_layers();
        return info;
      });
}

namespace {

ExactEgrConfig parseExactEgrConfig(const py::dict& dict)
{
  ExactEgrConfig cfg;
  for (const auto& item : dict) {
    const std::string key = py::cast<std::string>(item.first);
    const py::handle val = item.second;
    auto assign = [&](auto& dst) {
      if (!val.is_none()) {
        using T = std::decay_t<decltype(dst)>;
        dst = py::cast<T>(val);
      }
    };
    if (key == "gcell_row_mult") {
      assign(cfg.gcell_row_mult);
    } else if (key == "bottom_routing_layer") {
      assign(cfg.bottom_routing_layer);
    } else if (key == "top_routing_layer") {
      assign(cfg.top_routing_layer);
    } else if (key == "skip_bottom_layer") {
      assign(cfg.skip_bottom_layer);
    } else if (key == "route_clock_nets") {
      assign(cfg.route_clock_nets);
    } else if (key == "respect_routed_wires") {
      assign(cfg.respect_routed_wires);
    } else if (key == "num_threads") {
      assign(cfg.num_threads);
    } else if (key == "parallel_min_nets") {
      assign(cfg.parallel_min_nets);
    } else if (key == "wave_batch_size") {
      assign(cfg.wave_batch_size);
    } else if (key == "flute_accuracy") {
      assign(cfg.flute_accuracy);
    } else if (key == "giant_net_threshold") {
      assign(cfg.giant_net_threshold);
    } else if (key == "reroute_rounds") {
      assign(cfg.reroute_rounds);
    } else if (key == "max_detour_offset") {
      assign(cfg.max_detour_offset);
    } else if (key == "max_detour_length_ratio") {
      assign(cfg.max_detour_length_ratio);
    } else if (key == "macro_astar_margin") {
      assign(cfg.macro_astar_margin);
    } else if (key == "max_straight_split_gcells") {
      assign(cfg.max_straight_split_gcells);
    } else if (key == "global_supply_scale") {
      assign(cfg.global_supply_scale);
    } else if (key == "enable_pin_access_blockage") {
      assign(cfg.enable_pin_access_blockage);
    } else if (key == "bottom_layer_reserve_ratio") {
      assign(cfg.bottom_layer_reserve_ratio);
    } else if (key == "max_bottom_layer_wrong_way_pitches") {
      assign(cfg.max_bottom_layer_wrong_way_pitches);
    } else if (key == "unit_wire_cost") {
      assign(cfg.unit_wire_cost);
    } else if (key == "cost_weight") {
      assign(cfg.cost_weight);
    } else if (key == "congestion_hotspot_ratio") {
      assign(cfg.congestion_hotspot_ratio);
    } else if (key == "via_base_cost") {
      assign(cfg.via_base_cost);
    } else if (key == "via_demand_units") {
      assign(cfg.via_demand_units);
    } else if (key == "enable_layer_balance") {
      assign(cfg.enable_layer_balance);
    } else if (key == "layer_balance_weight") {
      assign(cfg.layer_balance_weight);
    } else if (key == "layer_balance_start_util") {
      assign(cfg.layer_balance_start_util);
    } else if (key == "layer_balance_full_util") {
      assign(cfg.layer_balance_full_util);
    } else if (key == "clock_layer_balance_weight") {
      assign(cfg.clock_layer_balance_weight);
    } else if (key == "clock_upper_target_util") {
      assign(cfg.clock_upper_target_util);
    } else if (key == "clock_balance_min_gcells") {
      assign(cfg.clock_balance_min_gcells);
    } else if (key == "criticality_upper_layer_bonus") {
      assign(cfg.criticality_upper_layer_bonus);
    } else if (key == "layer_pref") {
      assign(cfg.layer_pref);
    } else {
      throw py::value_error("Unknown ExactEgr config key: '" + key + "'");
    }
  }
  return cfg;
}

template <typename T>
void readOptKey(const py::dict& d, const char* key, T& dst)
{
  if (d.contains(key) && !d[key].is_none()) {
    dst = py::cast<T>(d[key]);
  }
}

ExactEgrNetUpdate parseExactEgrNetUpdate(const py::dict& d)
{
  ExactEgrNetUpdate u;
  readOptKey(d, "net_id", u.net_id);
  readOptKey(d, "name", u.name);
  readOptKey(d, "is_clock", u.is_clock);
  readOptKey(d, "is_excluded", u.is_excluded);
  readOptKey(d, "track_demand_units", u.track_demand_units);
  readOptKey(d, "min_layer", u.min_layer);
  readOptKey(d, "max_layer", u.max_layer);
  readOptKey(d, "criticality", u.criticality);
  if (d.contains("pins") && !d["pins"].is_none()) {
    for (auto item : py::cast<py::sequence>(d["pins"])) {
      auto pd = py::cast<py::dict>(item);
      ExactEgrPinSpec p;
      readOptKey(pd, "name", p.name);
      p.x_dbu = py::cast<int32_t>(pd["x_dbu"]);
      p.y_dbu = py::cast<int32_t>(pd["y_dbu"]);
      readOptKey(pd, "physical_layer", p.physical_layer);
      readOptKey(pd, "is_driver", p.is_driver);
      readOptKey(pd, "is_macro_pin", p.is_macro_pin);
      readOptKey(pd, "is_io_pin", p.is_io_pin);
      u.pins.push_back(std::move(p));
    }
  }
  return u;
}

py::dict exportTimingRoutePackPy(const ExactEgrSession& session, const py::object& net_ids_obj, const py::object& since_epoch_obj)
{
  std::vector<int32_t> target_ids;
  if (!net_ids_obj.is_none()) {
    target_ids = py::cast<std::vector<int32_t>>(net_ids_obj);
  } else if (!since_epoch_obj.is_none()) {
    target_ids = session.dirtyNetIds(py::cast<uint64_t>(since_epoch_obj));
  } else {
    const int32_t n = session.numNets();
    target_ids.resize(static_cast<size_t>(n));
    for (int32_t i = 0; i < n; ++i) {
      target_ids[i] = i;
    }
  }

  std::vector<std::string> net_names;
  std::vector<int32_t> net_ids_out;
  std::vector<int32_t> net_status;
  std::vector<int32_t> net_vertex_start;
  std::vector<int32_t> net_edge_start;
  std::vector<int32_t> vertex_net;
  std::vector<int32_t> vertex_layer;
  std::vector<int32_t> vertex_x_dbu;
  std::vector<int32_t> vertex_y_dbu;
  std::vector<int32_t> edge_from;
  std::vector<int32_t> edge_to;
  std::vector<int32_t> edge_kind;
  std::vector<std::string> pin_names;
  std::vector<int32_t> pin_net;
  std::vector<int32_t> pin_vertex;
  std::vector<int32_t> pin_is_driver;
  std::vector<int32_t> pin_access_layer;
  std::vector<int32_t> pin_physical_layer;
  std::vector<int32_t> pin_x_dbu;
  std::vector<int32_t> pin_y_dbu;

  {
    py::gil_scoped_release release;
    const size_t n_cnt = target_ids.size();
    net_names.reserve(n_cnt);
    net_ids_out.reserve(n_cnt);
    net_status.reserve(n_cnt);
    net_vertex_start.reserve(n_cnt + 1);
    net_edge_start.reserve(n_cnt + 1);
    net_vertex_start.push_back(0);
    net_edge_start.push_back(0);

    for (size_t local_n = 0; local_n < n_cnt; ++local_n) {
      const int32_t nid = target_ids[local_n];
      const ExactEgrNetRouteView view = session.getNetRoute(nid);
      net_ids_out.push_back(nid);
      net_names.push_back(view.name);
      net_status.push_back(static_cast<int32_t>(view.status));

      const int32_t v_base = static_cast<int32_t>(vertex_net.size());
      for (int32_t v = 0; v < view.num_vertices; ++v) {
        vertex_net.push_back(static_cast<int32_t>(local_n));
        vertex_layer.push_back(static_cast<int32_t>(view.vertices[v].layer));
        vertex_x_dbu.push_back(view.vertices[v].x_dbu);
        vertex_y_dbu.push_back(view.vertices[v].y_dbu);
      }
      for (int32_t e = 0; e < view.num_edges; ++e) {
        edge_from.push_back(v_base + view.edges[e].from);
        edge_to.push_back(v_base + view.edges[e].to);
        edge_kind.push_back(static_cast<int32_t>(view.edges[e].kind));
      }
      for (const auto& p : view.pins) {
        pin_names.push_back(p.name);
        pin_net.push_back(static_cast<int32_t>(local_n));
        pin_vertex.push_back(p.vertex_idx >= 0 ? (v_base + p.vertex_idx) : -1);
        pin_is_driver.push_back(p.is_driver ? 1 : 0);
        pin_access_layer.push_back(static_cast<int32_t>(p.access_layer));
        pin_physical_layer.push_back(static_cast<int32_t>(p.physical_layer));
        pin_x_dbu.push_back(p.x_dbu);
        pin_y_dbu.push_back(p.y_dbu);
      }
      net_vertex_start.push_back(static_cast<int32_t>(vertex_net.size()));
      net_edge_start.push_back(static_cast<int32_t>(edge_from.size()));
    }
  }

  const auto& gi = session.gridInfo();
  py::dict pack;
  pack["layer_names"] = gi.all_layer_names;
  pack["dbu_per_micron"] = static_cast<double>(gi.micron_dbu);
  pack["pin_access_model"] = std::string("exact_egr_intra_gcell_fitted");
  pack["epoch"] = session.currentEpoch();
  pack["net_ids"] = toNumpyArray(net_ids_out);
  pack["net_names"] = std::move(net_names);
  pack["net_status"] = toNumpyArray(net_status);
  pack["net_vertex_start"] = toNumpyArray(net_vertex_start);
  pack["net_edge_start"] = toNumpyArray(net_edge_start);
  pack["vertex_net"] = toNumpyArray(vertex_net);
  pack["vertex_layer"] = toNumpyArray(vertex_layer);
  pack["vertex_x_dbu"] = toNumpyArray(vertex_x_dbu);
  pack["vertex_y_dbu"] = toNumpyArray(vertex_y_dbu);
  pack["edge_from"] = toNumpyArray(edge_from);
  pack["edge_to"] = toNumpyArray(edge_to);
  pack["edge_kind"] = toNumpyArray(edge_kind);
  pack["pin_names"] = std::move(pin_names);
  pack["pin_net"] = toNumpyArray(pin_net);
  pack["pin_vertex"] = toNumpyArray(pin_vertex);
  pack["pin_is_driver"] = toNumpyArray(pin_is_driver);
  pack["pin_access_layer"] = toNumpyArray(pin_access_layer);
  pack["pin_physical_layer"] = toNumpyArray(pin_physical_layer);
  pack["pin_x_dbu"] = toNumpyArray(pin_x_dbu);
  pack["pin_y_dbu"] = toNumpyArray(pin_y_dbu);
  return pack;
}

}  // namespace

void registerExactEgr(pybind11::module_& module)
{
  namespace py = pybind11;
  using namespace irt;

  py::class_<ExactEgrSession>(module, "ExactEgrSession")
      .def_static(
          "from_idb",
          [](py::dict config_dict) {
            const ExactEgrConfig cfg = parseExactEgrConfig(config_dict);
            py::gil_scoped_release release;
            return ExactEgrSession::fromIdb(cfg);
          },
          py::arg("config_dict") = py::dict())
      .def(
          "build_initial",
          [](ExactEgrSession& session, py::object excluded_net_ids, py::object excluded_net_names, py::object net_criticality,
             py::object net_track_demand_units, py::object net_min_layer, py::object net_max_layer) {
            ExactEgrBuildOptions opts;
            if (!excluded_net_ids.is_none()) {
              opts.excluded_net_ids = py::cast<std::vector<int32_t>>(excluded_net_ids);
            }
            if (!excluded_net_names.is_none()) {
              opts.excluded_net_names = py::cast<std::vector<std::string>>(excluded_net_names);
            }
            if (!net_criticality.is_none()) {
              opts.net_criticality = py::cast<std::unordered_map<int32_t, float>>(net_criticality);
            }
            if (!net_track_demand_units.is_none()) {
              opts.net_track_demand_units = py::cast<std::unordered_map<int32_t, uint8_t>>(net_track_demand_units);
            }
            if (!net_min_layer.is_none()) {
              opts.net_min_layer = py::cast<std::unordered_map<int32_t, int8_t>>(net_min_layer);
            }
            if (!net_max_layer.is_none()) {
              opts.net_max_layer = py::cast<std::unordered_map<int32_t, int8_t>>(net_max_layer);
            }
            ExactEgrSummary s;
            {
              py::gil_scoped_release release;
              s = session.buildInitial(opts);
            }
            py::dict out;
            out["nx"] = s.nx;
            out["ny"] = s.ny;
            out["num_all_layers"] = s.num_all_layers;
            out["num_active_layers"] = s.num_active_layers;
            out["bottom_active_layer"] = s.bottom_active_layer;
            out["top_active_layer"] = s.top_active_layer;
            out["total_nets"] = s.total_nets;
            out["routed_nets"] = s.routed_nets;
            out["single_gcell_nets"] = s.single_gcell_nets;
            out["clock_nets_routed"] = s.clock_nets_routed;
            out["clock_nets_prerouted"] = s.clock_nets_prerouted;
            out["excluded_nets"] = s.excluded_nets;
            out["complete_preroute_nets"] = s.complete_preroute_nets;
            out["partial_preroute_nets"] = s.partial_preroute_nets;
            out["partial_fixed_tree_wl_um"] = s.partial_fixed_tree_wl_um;
            out["partial_gap_wl_um"] = s.partial_gap_wl_um;
            out["partial_fixed_tree_vias"] = s.partial_fixed_tree_vias;
            out["partial_gap_vias"] = s.partial_gap_vias;
            out["approximate_fixed_geometry_nets"] = s.approximate_fixed_geometry_nets;
            out["unsupported_fixed_geometry_nets"] = s.unsupported_fixed_geometry_nets;
            out["giant_signal_nets"] = s.giant_signal_nets;
            out["high_fanout_warning_nets"] = s.high_fanout_warning_nets;
            out["max_signal_fanout"] = s.max_signal_fanout;
            out["overflow_edges"] = s.overflow_edges;
            out["overflow_nets"] = s.overflow_nets;
            out["total_overflow_tracks"] = s.total_overflow_tracks;
            out["max_edge_util"] = s.max_edge_util;
            out["total_wirelength_um"] = s.total_wirelength_um;
            out["layer_wirelength_um"] = s.layer_wirelength_um;
            out["total_vias"] = s.total_vias;
            out["cut_via_counts"] = s.cut_via_counts;
            out["pin_access_vias"] = s.pin_access_vias;
            out["access_cut_via_counts"] = s.access_cut_via_counts;
            out["init_ms"] = s.init_ms;
            out["build_ms"] = s.build_ms;
            out["route2d_ms"] = s.route2d_ms;
            out["layer3d_ms"] = s.layer3d_ms;
            out["geom_ms"] = s.geom_ms;
            return out;
          },
          py::arg("excluded_net_ids") = py::none(), py::arg("excluded_net_names") = py::none(), py::arg("net_criticality") = py::none(),
          py::arg("net_track_demand_units") = py::none(), py::arg("net_min_layer") = py::none(), py::arg("net_max_layer") = py::none())
      .def(
          "apply_changes",
          [](ExactEgrSession& session, py::object remove_net_ids, py::object upsert_nets, py::object cell_deltas) {
            std::vector<int32_t> rem;
            if (!remove_net_ids.is_none()) {
              rem = py::cast<std::vector<int32_t>>(remove_net_ids);
            }
            std::vector<ExactEgrNetUpdate> ups;
            if (!upsert_nets.is_none()) {
              for (auto item : py::cast<py::sequence>(upsert_nets)) {
                ups.push_back(parseExactEgrNetUpdate(py::cast<py::dict>(item)));
              }
            }
            std::vector<ExactEgrCellDelta> cds;
            if (!cell_deltas.is_none()) {
              for (auto item : py::cast<py::sequence>(cell_deltas)) {
                auto cd = py::cast<py::dict>(item);
                ExactEgrCellDelta d;
                readOptKey(cd, "cell_id", d.cell_id);
                if (cd.contains("old_box") && !cd["old_box"].is_none()) {
                  auto ob = py::cast<std::vector<int32_t>>(cd["old_box"]);
                  if (ob.size() == 4) {
                    d.has_old = true;
                    d.old_box = {ob[0], ob[1], ob[2], ob[3]};
                  }
                }
                readOptKey(cd, "old_blockage_units", d.old_blockage_units);
                if (cd.contains("new_box") && !cd["new_box"].is_none()) {
                  auto nb = py::cast<std::vector<int32_t>>(cd["new_box"]);
                  if (nb.size() == 4) {
                    d.has_new = true;
                    d.new_box = {nb[0], nb[1], nb[2], nb[3]};
                  }
                }
                readOptKey(cd, "new_blockage_units", d.new_blockage_units);
                cds.push_back(d);
              }
            }
            ExactEgrApplyStats st;
            {
              py::gil_scoped_release release;
              st = session.applyChanges(rem, ups, cell_deltas.is_none() ? nullptr : &cds);
            }
            py::dict out;
            out["new_epoch"] = st.new_epoch;
            out["removed_nets"] = st.removed_nets;
            out["upserted_nets"] = st.upserted_nets;
            out["same_gcell_fastpath_hits"] = st.same_gcell_fastpath_hits;
            out["rerouted_nets"] = st.rerouted_nets;
            out["cell_deltas_applied"] = st.cell_deltas_applied;
            out["used_parallel"] = st.used_parallel;
            out["elapsed_ms"] = st.elapsed_ms;
            return out;
          },
          py::arg("remove_net_ids") = py::none(), py::arg("upsert_nets") = py::none(), py::arg("cell_deltas") = py::none())
      .def(
          "trial_route_nets",
          [](const ExactEgrSession& session, py::sequence candidates) {
            std::vector<ExactEgrNetUpdate> cands;
            cands.reserve(py::len(candidates));
            for (auto item : candidates) {
              cands.push_back(parseExactEgrNetUpdate(py::cast<py::dict>(item)));
            }
            std::vector<ExactEgrNetRoute> routes;
            {
              py::gil_scoped_release release;
              routes = session.trialRouteNets(cands);
            }
            const double inv_dbu = 1.0 / static_cast<double>(session.gridInfo().micron_dbu);
            py::list out;
            for (const auto& r : routes) {
              double wl_um = 0.0;
              int32_t vias = 0;
              for (const auto& e : r.edges) {
                if (e.kind == 0) {
                  const auto& a = r.vertices[e.from];
                  const auto& b = r.vertices[e.to];
                  wl_um += (std::abs(static_cast<double>(a.x_dbu) - b.x_dbu) + std::abs(static_cast<double>(a.y_dbu) - b.y_dbu)) * inv_dbu;
                } else if (e.kind == 1) {
                  ++vias;
                }
              }
              py::dict rd;
              rd["net_id"] = r.net_id;
              rd["name"] = r.name;
              rd["status"] = static_cast<int32_t>(r.status);
              rd["num_vertices"] = static_cast<int32_t>(r.vertices.size());
              rd["num_edges"] = static_cast<int32_t>(r.edges.size());
              rd["wirelength_um"] = wl_um;
              rd["num_vias"] = vias;
              out.append(std::move(rd));
            }
            return out;
          },
          py::arg("candidates"))
      .def("export_timing_route_pack", exportTimingRoutePackPy, py::arg("net_ids") = py::none(), py::arg("since_epoch") = py::none())
      .def(
          "query_congestion",
          [](const ExactEgrSession& session, py::object roi_obj) {
            ExactEgrBBox roi;
            bool has_roi = false;
            if (!roi_obj.is_none()) {
              auto v = py::cast<std::vector<int32_t>>(roi_obj);
              if (v.size() != 4) {
                throw py::value_error("roi must be a 4-element [xl, yl, xh, yh] list");
              }
              roi = {v[0], v[1], v[2], v[3]};
              has_roi = true;
            }
            ExactEgrCongestionView cv;
            {
              py::gil_scoped_release release;
              cv = session.queryCongestion(has_roi ? &roi : nullptr);
            }
            py::dict out;
            out["nx"] = cv.nx;
            out["ny"] = cv.ny;
            out["overflow_edges"] = cv.overflow_edges;
            out["total_overflow_tracks"] = cv.total_overflow_tracks;
            out["max_util"] = cv.max_util;
            py::list layers;
            for (auto& lv : cv.layers) {
              py::dict ld;
              ld["full_layer_idx"] = lv.full_layer_idx;
              ld["layer_name"] = lv.layer_name;
              ld["horizontal"] = lv.horizontal;
              std::vector<py::ssize_t> shape{lv.dim_y, lv.dim_x};
              ld["util"] = toNumpyArray(lv.util, shape);
              ld["overflow_tracks"] = toNumpyArray(lv.overflow_tracks, shape);
              ld["usable_tracks"] = toNumpyArray(lv.usable_tracks, shape);
              ld["usage_tracks"] = toNumpyArray(lv.usage_tracks, shape);
              layers.append(std::move(ld));
            }
            out["layers"] = std::move(layers);
            return out;
          },
          py::arg("roi") = py::none())
      .def(
          "repair_local_overflow",
          [](ExactEgrSession& session, const std::vector<int32_t>& roi_vec, int32_t max_nets) {
            if (roi_vec.size() != 4) {
              throw py::value_error("roi must be a 4-element [xl, yl, xh, yh] list");
            }
            const ExactEgrBBox roi{roi_vec[0], roi_vec[1], roi_vec[2], roi_vec[3]};
            ExactEgrRepairStats st;
            {
              py::gil_scoped_release release;
              st = session.repairLocalOverflow(roi, max_nets);
            }
            py::dict out;
            out["new_epoch"] = st.new_epoch;
            out["candidate_nets"] = st.candidate_nets;
            out["rerouted_nets"] = st.rerouted_nets;
            out["overflow_before"] = st.overflow_before;
            out["overflow_after"] = st.overflow_after;
            out["elapsed_ms"] = st.elapsed_ms;
            return out;
          },
          py::arg("roi"), py::arg("max_nets") = 256)
      .def("dirty_net_ids", &ExactEgrSession::dirtyNetIds, py::arg("since_epoch"))
      .def("current_epoch", &ExactEgrSession::currentEpoch)
      .def("num_nets", &ExactEgrSession::numNets)
      .def("verify_usage_zero_drift",
           [](const ExactEgrSession& session) {
             int64_t diff = 0;
             int32_t neg = 0;
             const bool ok = session.verifyUsageZeroDrift(&diff, &neg);
             py::dict out;
             out["ok"] = ok;
             out["max_abs_diff"] = diff;
             out["negative_edges"] = neg;
             return out;
           })
      .def("get_grid_info", [](const ExactEgrSession& session) {
        const auto& gi = session.gridInfo();
        py::dict out;
        out["micron_dbu"] = gi.micron_dbu;
        out["nx"] = gi.nx;
        out["ny"] = gi.ny;
        out["row_height"] = gi.row_height;
        out["gcell_row_mult"] = gi.gcell_row_mult;
        out["bottom_active_layer"] = gi.bottom_active_layer;
        out["top_active_layer"] = gi.top_active_layer;
        out["x_edges"] = gi.x_edges;
        out["y_edges"] = gi.y_edges;
        out["all_layer_names"] = gi.all_layer_names;
        out["all_layer_horizontal"] = gi.all_layer_horizontal;
        return out;
      });
}

}  // namespace python_interface
