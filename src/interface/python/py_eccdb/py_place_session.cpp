// SPDX-License-Identifier: MulanPSL-2.0
#include <pybind11/numpy.h>
#include <pybind11/stl.h>

#include "adapters/place/PlaceSession.h"
#include "bindings.h"

namespace python_interface::sdk {
namespace {

using namespace py::literals;
using eccdb::PlaceBufferAction;
using eccdb::PlaceTable;

template <class T>
T option(const py::dict& options, const char* key, T fallback)
{
  return options.contains(key) ? options[key].cast<T>() : std::move(fallback);
}

struct BoundSession
{
  BoundSession(std::shared_ptr<Database> db, const py::dict& options)
      : database(std::move(db)),
        owner(database->sessionHandle()),
        session(owner, {.include_m2_pg_rail_blockage = option(options, "include_m2_pg_rail_blockage", false),
                        .include_m2_pg_rail_density = option(options, "include_m2_pg_rail_density", false),
                        .with_routability = option(options, "with_routability", false),
                        .timing_model_only = option(options, "timing_model_only", false),
                        .ideal_clock_model_only = option(options, "ideal_clock_model_only", false),
                        .rebuild_timing_carrier = option(options, "rebuild_timing_carrier", false),
                        .publish_pin_order = option(options, "publish_pin_order", false),
                        .grid_x = option(options, "grid_x", 512),
                        .grid_y = option(options, "grid_y", 512),
                        .threads = option(options, "threads", 1),
                        .liberty_paths = option(options, "liberty_paths", std::vector<std::string>{}),
                        .sdc_path = option(options, "sdc_path", std::string{}),
                        .spef_path = option(options, "spef_path", std::string{}),
                        .hierarchy_verilog = option(options, "hierarchy_verilog", std::string{}),
                        .work_dir = option(options, "work_dir", std::string{}),
                        .signal_rc_layer = option(options, "signal_rc_layer", std::string{})})
  {
  }

  eccdb::PlaceSession& checked()
  {
    if (owner != database->sessionHandle())
      throw std::runtime_error("PlaceSession database was replaced");
    return session;
  }

  std::shared_ptr<Database> database;
  std::shared_ptr<eccdb::ChipSession> owner;
  eccdb::PlaceSession session;
};

py::dict exportTable(const std::shared_ptr<PlaceTable>& table)
{
  py::dict result;
  py::capsule owner(new std::shared_ptr<PlaceTable>(table), [](void* ptr) { delete static_cast<std::shared_ptr<PlaceTable>*>(ptr); });
  for (const auto& [key, value] : table->scalars)
    result[py::str(key)] = py::cast(value);
  for (const auto& [key, value] : table->strings)
    result[py::str(key)] = py::cast(value);
  for (const auto& [key, column] : table->columns) {
    const auto array = std::visit(
        [&](auto& values) -> py::array {
          using T = typename std::decay_t<decltype(values)>::value_type;
          std::vector<py::ssize_t> shape{0};
          std::size_t stride = 1;
          for (auto dimension : column.dimensions) {
            shape.push_back(dimension);
            stride *= dimension;
          }
          shape.front() = values.size() / stride;
          // NumPy treats a null pointer as an allocation request, even when the
          // array is empty. Keep the same capsule-based ownership in that case.
          static const T empty{};
          auto array = py::array_t<T>(shape, values.empty() ? &empty : values.data(), owner);
          array.attr("flags").attr("writeable") = false;
          return array;
        },
        column.data);
    result[py::str(key)] = array;
  }
  for (const auto& [key, child] : table->tables)
    result[py::str(key)] = exportTable(child);
  return result;
}

py::object tableNamespace(const std::shared_ptr<PlaceTable>& table)
{
  return py::module_::import("types").attr("SimpleNamespace")(**exportTable(table));
}

std::vector<PlaceBufferAction> parseActions(const std::vector<py::dict>& actions)
{
  std::vector<PlaceBufferAction> result;
  result.reserve(actions.size());
  for (const auto& a : actions)
    result.push_back({.action_id = a["action_id"].cast<std::string>(),
                      .parent_action_id = option(a, "parent_action_id", std::string{}),
                      .source_net = a["source_net"].cast<std::string>(),
                      .instance_name = a["instance_name"].cast<std::string>(),
                      .net_name = a["net_name"].cast<std::string>(),
                      .master = a["master"].cast<std::string>(),
                      .input_pin = a["input_pin"].cast<std::string>(),
                      .output_pin = a["output_pin"].cast<std::string>(),
                      .sink_pins = a["sink_pins"].cast<std::vector<std::string>>(),
                      .position = {a["x"].cast<int32_t>(), a["y"].cast<int32_t>()}});
  return result;
}

template <class T>
using InputArray = py::array_t<T, py::array::c_style | py::array::forcecast>;

template <class T>
std::span<const T> inputSpan(const InputArray<T>& array)
{
  if (array.ndim() != 1)
    throw py::value_error("placement input must be a one-dimensional array");
  return {array.data(), static_cast<std::size_t>(array.size())};
}

}  // namespace

void bindPlaceSession(py::module_& module)
{
  py::class_<BoundSession, std::shared_ptr<BoundSession>>(module, "PlaceSession")
      .def(py::init<std::shared_ptr<Database>, const py::dict&>(), "db"_a.none(false), "options"_a = py::dict())
      .def("capsule",
           [](std::shared_ptr<BoundSession> binding) {
             auto* capsule = PyCapsule_New(&binding->checked(), "eccdb.place_session.v1", [](PyObject* object) {
               delete static_cast<std::shared_ptr<BoundSession>*>(PyCapsule_GetContext(object));
             });
             if (!capsule)
               throw py::error_already_set();
             auto result = py::reinterpret_steal<py::capsule>(capsule);
             auto keeper = std::make_unique<std::shared_ptr<BoundSession>>(std::move(binding));
             if (PyCapsule_SetContext(capsule, keeper.get()) != 0)
               throw py::error_already_set();
             keeper.release();
             return result;
           })
      .def(
          "physical_table",
          [](BoundSession& binding, bool fresh) {
            auto& session = binding.checked();
            std::shared_ptr<PlaceTable> table;
            {
              py::gil_scoped_release unlock;
              table = session.physicalTable(fresh);
            }
            return tableNamespace(table);
          },
          "fresh"_a = false)
      .def(
          "refresh_timing",
          [](BoundSession& binding, const std::string& mode) {
            auto& session = binding.checked();
            std::shared_ptr<PlaceTable> table;
            {
              py::gil_scoped_release unlock;
              table = session.refreshTiming(mode);
            }
            return tableNamespace(table);
          },
          "mode"_a = "full_rebuild")
      .def(
          "compute_egr_congestion",
          [](BoundSession& binding, int x, int y, const std::string& method, const std::string& stage, const std::string& resolve) {
            auto& session = binding.checked();
            std::shared_ptr<PlaceTable> table;
            {
              py::gil_scoped_release unlock;
              table = session.computeEgrCongestion(x, y, method, stage, resolve);
            }
            return exportTable(table)["congestion"].cast<py::array>();
          },
          "grid_x"_a, "grid_y"_a, "method"_a = "max", "stage"_a = "egr2D", "resolve_congestion"_a = "low")
      .def(
          "apply_placement",
          [](BoundSession& binding, const InputArray<double>& x, const InputArray<double>& y, const std::string& mode,
             const std::optional<InputArray<uint8_t>>& mask) {
            auto& session = binding.checked();
            const auto x_values = inputSpan(x);
            const auto y_values = inputSpan(y);
            const auto targets = mask ? inputSpan(*mask) : std::span<const uint8_t>{};
            py::gil_scoped_release unlock;
            return session.applyPlacement(x_values, y_values, mode, targets);
          },
          "x"_a, "y"_a, "orient_mode"_a = "row", "target_mask"_a = py::none())
      .def(
          "apply_sizing",
          [](BoundSession& binding, const std::vector<int32_t>& nodes, const std::vector<std::string>& names) {
            auto& session = binding.checked();
            py::gil_scoped_release unlock;
            return session.applySizing(nodes, names);
          },
          "node_ids"_a, "target_master_names"_a)
      .def_static(
          "buffer_action_digest",
          [](const std::vector<py::dict>& actions) {
            const auto parsed = parseActions(actions);
            py::gil_scoped_release unlock;
            return eccdb::PlaceSession::bufferActionDigest(parsed);
          },
          "actions"_a)
      .def(
          "apply_buffer_actions",
          [](BoundSession& binding, const std::vector<py::dict>& actions, const std::string& digest) {
            auto& session = binding.checked();
            const auto parsed = parseActions(actions);
            py::gil_scoped_release unlock;
            return session.applyBufferActions(parsed, digest);
          },
          "actions"_a, "action_digest"_a)
      .def(
          "remove_buffer_actions",
          [](BoundSession& binding, const std::vector<std::string>& names) {
            auto& session = binding.checked();
            py::gil_scoped_release unlock;
            return session.removeBufferActions(names);
          },
          "instance_names"_a);
}

}  // namespace python_interface::sdk
