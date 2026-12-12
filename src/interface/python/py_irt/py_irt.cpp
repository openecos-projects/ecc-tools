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
  std::vector<uint8_t> mobility;
  if (!movable.is_none()) {
    auto mask = Array<bool>::ensure(movable);
    if (!mask || mask.ndim() != 1 || mask.size() != pin_x.size) {
      throw py::value_error("Expected one mobility flag per pin");
    }
    mobility.assign(mask.data(), mask.data() + mask.size());
  }
  const bool external = !sx.is_none();
  if (x.is_none() != y.is_none() || node_x.size != node_y.size || sx.is_none() != sy.is_none() || steiner_x.size != steiner_y.size
      || external == from.is_none() || external == to.is_none() || external == net.is_none() || edge_from.size != edge_to.size
      || edge_from.size != edge_net.size || (pin_mode && external) || px.is_none() != py_pos.is_none() || px.is_none() != pins.is_none()
      || px.is_none() != starts.is_none() || pin_x.size != pin_y.size || (pin_mode && pin_offsets.size < 1)
      || (!pin_mode && !movable.is_none()) || (!external && !pin_mode && !ignored.is_none())) {
    throw py::value_error("Inconsistent FastEGR input arrays");
  }

  FastEgrExternalSteinerInput topology{steiner_x.data, steiner_y.data, steiner_x.size, edge_from.data,
                                       edge_to.data,   edge_net.data,  edge_from.size, real == -1 ? steiner_x.size : real,
                                       skip.data,      skip.size};
  FastEgrExternalPinNetlistInput pin_netlist{
      pin_x.data,       pin_y.data,           pin_x.size, pin_ids.data, pin_ids.size,
      pin_offsets.data, pin_offsets.size - 1, skip.data,  skip.size,    movable.is_none() ? nullptr : mobility.data()};
  auto cfg = fastEgrRefreshOptions(parseOptions(opts));
  FastEgrResult result;
  {
    py::gil_scoped_release release;
    result = session.refresh(node_x.data, node_y.data, node_x.size, external ? &topology : nullptr, cfg, pin_mode ? &pin_netlist : nullptr);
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
  if (cfg.return_net_overflow) {
    out["net_overflow_h"] = toNumpyArray(result.net_overflow_h);
    out["net_overflow_v"] = toNumpyArray(result.net_overflow_v);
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
  metrics["gr_num_vias"] = result.gr_num_vias;
  metrics["outbox_detour_edge_count"] = result.outbox_detour_edge_count;
  metrics["congestion_z_edge_count"] = result.congestion_z_edge_count;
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

}  // namespace python_interface
