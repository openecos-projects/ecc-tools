// SPDX-License-Identifier: MulanPSL-2.0
#include "py_buffer_actions.h"

#include <cmath>
#include <limits>

#include "adapters/place/BufferMaster.h"

namespace python_interface::sdk {
namespace {

using eccdb::BufferValidationError;

bool present(const py::dict& action, const char* key)
{
  return action.contains(key) && !action[key].is_none();
}

std::string field(const py::dict& action, const char* key, bool required = true)
{
  if (!present(action, key)) {
    if (required)
      throw BufferValidationError{"MISSING_REQUIRED_FIELD", std::string(key) + " is required"};
    return {};
  }
  if (!py::isinstance<py::str>(action[key]))
    throw BufferValidationError{"INVALID_STRING_FIELD", std::string(key) + " must be a string"};
  if (action[key].attr("strip")().cast<std::string>().empty())
    throw BufferValidationError{"EMPTY_STRING_FIELD", std::string(key) + " must not be blank"};
  return action[key].cast<std::string>();
}

double number(const py::dict& action, const char* key, const char* code, bool integer = true)
{
  if (present(action, key) && !py::isinstance<py::bool_>(action[key])
      && (py::isinstance<py::float_>(action[key]) || py::isinstance<py::int_>(action[key]))) {
    const auto value = PyFloat_AsDouble(action[key].ptr());
    if (PyErr_Occurred())
      PyErr_Clear();
    else if (std::isfinite(value)
             && (!integer
                 || (std::trunc(value) == value && value >= std::numeric_limits<int32_t>::min()
                     && value <= std::numeric_limits<int32_t>::max())))
      return value;
  }
  throw BufferValidationError{code, std::string("invalid numeric value for ") + key};
}

eccdb::BufferPins declarations(const py::dict& action, const char* kind)
{
  if (action.contains("action_kind") && field(action, "action_kind") != kind)
    throw BufferValidationError{"INVALID_ACTION_KIND", std::string("action_kind must be ") + kind};
  for (const auto* key : {"segment_tree_depth", "segment_parent_node_id", "segment_child_node_id"})
    if (present(action, key))
      number(action, key, "INVALID_SEGMENT_FIELD");
  if (present(action, "segment_split_ratio"))
    number(action, "segment_split_ratio", "INVALID_SEGMENT_FIELD", false);

  auto pair = [&](const char* in, const char* out) {
    eccdb::BufferPins pins{field(action, in, false), field(action, out, false)};
    if (pins.input.empty() != pins.output.empty())
      throw BufferValidationError{"INCOMPLETE_BUFFER_PIN_DECLARATION", "declare buffer input and output pins together"};
    return pins;
  };
  auto pins = pair("buffer_input_pin_name", "buffer_output_pin_name");
  auto native = pair("input_pin", "output_pin");
  if (pins.input.empty())
    return native;
  if (!native.input.empty() && (native.input != pins.input || native.output != pins.output))
    throw BufferValidationError{"BUFFER_MASTER_PIN_MISMATCH", "conflicting buffer pin declarations"};
  return pins;
}

void checkJson(const py::dict& action)
{
  try {
    py::module_::import("json").attr("dumps")(action, py::arg("allow_nan") = false, py::arg("sort_keys") = true);
  } catch (const py::error_already_set&) {
    throw BufferValidationError{"INVALID_ACTION", "buffer action must be JSON serializable"};
  }
}

eccdb::PlaceBufferAction parseInsert(const py::dict& action, bool eco)
{
  if (eco && !action.contains("action_kind"))
    throw BufferValidationError{"MISSING_REQUIRED_FIELD", "action_kind is required"};
  const auto pins = declarations(action, "buffer_insert");
  eccdb::PlaceBufferAction result;
  result.input_pin = pins.input;
  result.output_pin = pins.output;
  result.master = field(action, eco ? "buffer_master_name" : "master");
  result.source_net = field(action, eco ? "net_name" : "source_net");
  result.driver_pin = field(action, "driver_pin_name", eco);
  result.position.x = number(action, eco ? "candidate_location_x_dbu" : "x", "INVALID_COORDINATE");
  result.position.y = number(action, eco ? "candidate_location_y_dbu" : "y", "INVALID_COORDINATE");
  const char* loads = eco ? "downstream_pin_names" : "sink_pins";
  if (present(action, loads)) {
    if (!py::isinstance<py::list>(action[loads]) && (eco || !py::isinstance<py::tuple>(action[loads])))
      throw BufferValidationError{"INVALID_LOAD_LIST", "downstream pin names must be a list"};
    for (auto pin : action[loads]) {
      if (!py::isinstance<py::str>(pin) || pin.attr("strip")().cast<std::string>().empty())
        throw BufferValidationError{"INVALID_LOAD_NAME", "load pins must be non-empty strings"};
      result.sink_pins.push_back(pin.cast<std::string>());
    }
  }
  if (eco) {
    if (result.sink_pins.empty() && present(action, "load_pin_name"))
      result.sink_pins.push_back(field(action, "load_pin_name"));
  } else {
    result.action_id = field(action, "action_id");
    result.instance_name = field(action, "instance_name");
    result.net_name = field(action, "net_name");
    if (present(action, "parent_action_id")
        && !(py::isinstance<py::str>(action["parent_action_id"]) && py::len(action["parent_action_id"]) == 0))
      result.parent_action_id = field(action, "parent_action_id");
  }
  checkJson(action);
  return result;
}

}  // namespace

std::vector<eccdb::PlaceBufferAction> parseActions(const std::vector<py::dict>& actions)
{
  std::vector<eccdb::PlaceBufferAction> result;
  result.reserve(actions.size());
  for (const auto& action : actions)
    result.push_back(parseInsert(action, false));
  return result;
}

std::vector<eccdb::PlaceBufferRemoval> parseRemovals(const py::sequence& actions)
{
  if (py::isinstance<py::str>(actions) || py::isinstance<py::bytes>(actions))
    throw py::value_error("expected a sequence of buffer removals");
  std::vector<eccdb::PlaceBufferRemoval> result;
  for (auto item : actions) {
    if (py::isinstance<py::str>(item)) {
      result.push_back({.instance_name = item.cast<std::string>()});
      continue;
    }
    if (!py::isinstance<py::dict>(item))
      throw py::value_error("buffer removal requires an instance name or action");
    const auto action = py::reinterpret_borrow<py::dict>(item);
    auto pins = declarations(action, "buffer_remove");
    checkJson(action);
    result.push_back({field(action, "instance_name"), field(action, "buffer_master_name", false), pins.input, pins.output,
                      field(action, "net_name", false), field(action, "downstream_net_name", false)});
  }
  return result;
}

py::dict validateInsert(eccdb::PlaceSession& session, const py::dict& action, const std::string& instance, const std::string& input,
                        const std::string& output)
{
  using namespace py::literals;
  try {
    auto parsed = parseInsert(action, true);
    parsed.instance_name = instance;
    parsed.net_name = output;
    session.validateBufferInsert(parsed, input);
    return py::dict("ok"_a = true, "code"_a = "OK", "reason"_a = "");
  } catch (const BufferValidationError& error) {
    return py::dict("ok"_a = false, "code"_a = error.code, "reason"_a = error.what());
  }
}

}  // namespace python_interface::sdk
