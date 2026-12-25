#include "BufferInsertPlan.h"

#include "IdbDesign.h"
#include "IdbInstance.h"

namespace python_interface {
namespace py = pybind11;

py::dict validateBufferInsert(const py::dict& action, const std::string& instance_name, const std::string& input_net,
                              const std::string& output_net)
{
  auto result = [](bool ok, const std::string& code, const std::string& reason) {
    return py::dict(py::arg("ok") = ok, py::arg("code") = code, py::arg("reason") = reason);
  };
  auto* db = dmInst;
  auto* design = db->get_idb_design();
  if (design == nullptr || design->get_instance_list() == nullptr || design->get_net_list() == nullptr || design->get_layout() == nullptr
      || design->get_layout()->get_cell_master_list() == nullptr) {
    return result(false, "IDB_NOT_INITIALIZED", "IDB connectivity and cell masters must be initialized");
  }
  if (instance_name.empty() || input_net.empty() || output_net.empty() || input_net == output_net) {
    return result(false, "INVALID_DESTINATION", "require an instance name and two distinct destination net names");
  }
  if (design->get_instance_list()->find_instance(instance_name) != nullptr) {
    return result(false, "INSTANCE_EXISTS", "name already exists: " + instance_name);
  }
  // Use the full IDB inventory, including empty nets omitted from placement snapshots.
  if (design->get_net_list()->find_net(input_net) != nullptr) {
    return result(false, "INPUT_NET_EXISTS", "input_net already exists: " + input_net);
  }
  if (design->get_net_list()->find_net(output_net) != nullptr) {
    return result(false, "OUTPUT_NET_EXISTS", "output_net already exists: " + output_net);
  }

  py::list actions;
  actions.append(action);
  py::dict summary;
  summary["rejected_count"] = 0;
  summary["rejected_actions"] = py::list();
  if (!planBufferInserts(*db, actions, summary).empty()) {
    return result(true, "OK", "");
  }
  auto rejected = summary["rejected_actions"].cast<py::list>();
  if (rejected.empty()) {
    return result(false, summary["code"].cast<std::string>(), summary["message"].cast<std::string>());
  }
  const auto item = rejected[0].cast<py::dict>();
  return result(false, item["code"].cast<std::string>(), item["reason"].cast<std::string>());
}

}  // namespace python_interface
