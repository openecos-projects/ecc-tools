// SPDX-License-Identifier: MulanPSL-2.0
#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>

#include "connectivity/ConnectivityService.h"
#include "instance/InstanceService.h"
#include "py_buffer_actions.h"

namespace python_interface::sdk {
namespace {
using namespace eccdb;

py::list netPinNames(Database& db, const std::string& name, bool formatted)
{
  const auto guard = db.context().freezeReads();
  const auto& storage = std::as_const(db.session()).design().netlistStorage();
  py::list result;
  const auto net = storage.findRegularNet(name);
  if (!net)
    return result;
  auto append = [&](const std::string& instance, const std::string& pin) {
    if (formatted)
      result.append((instance.empty() ? "PIN" : instance) + "/" + pin);
    else
      result.append(py::make_tuple(instance, pin));
  };
  for (auto id : storage.instanceTerms(net)) {
    const auto& term = storage.instanceTerm(id);
    append(storage.instance(term.instance).name, db.session().library().masterTermStorage().masterTerm(term.master_term).name);
  }
  for (auto id : storage.blockTerms(net))
    append("", storage.blockTerm(id).name);
  return result;
}

bool createNet(Database& db, const std::string& name, const std::string& type)
{
  using Use = DesignSignalUse;
  static const std::map<std::string, Use> uses{{"", Use::kNone},         {"SIGNAL", Use::kSignal}, {"CLOCK", Use::kClock},
                                               {"POWER", Use::kPower},   {"GROUND", Use::kGround}, {"ANALOG", Use::kAnalog},
                                               {"TIEOFF", Use::kTieOff}, {"SCAN", Use::kScan},     {"RESET", Use::kReset}};
  const auto guard = db.context().writeGuard();
  if (name.empty() || !uses.contains(type) || db.session().design().netlistStorage().findNet(name))
    return false;
  return bool(ConnectivityService(db.context()).createNet({.name = name, .use = uses.at(type)}));
}

bool createInstance(Database& db, const std::string& name, const std::string& cell, int32_t x, int32_t y, const std::string& orient,
                    const std::string& type, const std::string& status)
{
  using O = DesignOrientation;
  using S = DesignPlacementStatus;
  using Source = DesignInstanceSource;
  static const std::map<std::string, O> orientations{{"", O::kN},    {"N", O::kN},   {"E", O::kE},   {"S", O::kS},  {"W", O::kW},
                                                     {"FN", O::kFN}, {"FE", O::kFE}, {"FS", O::kFS}, {"FW", O::kFW}};
  static const std::map<std::string, S> statuses{
      {"", S::kUnplaced}, {"UNPLACED", S::kUnplaced}, {"PLACED", S::kPlaced}, {"FIXED", S::kFixed}, {"COVER", S::kCover}};
  static const std::map<std::string, Source> sources{
      {"", Source::kNone}, {"NETLIST", Source::kNetlist}, {"DIST", Source::kDist}, {"USER", Source::kUser}, {"TIMING", Source::kTiming}};
  const auto guard = db.context().writeGuard();
  const auto master = db.session().library().cellMasterStorage().findCellMaster(cell);
  if (name.empty() || !master || db.session().design().netlistStorage().findInstance(name) || !orientations.contains(orient)
      || !statuses.contains(status) || !sources.contains(type))
    return false;
  return bool(InstanceService(db.context())
                  .create({.name = name,
                           .master = master,
                           .origin = {x, y},
                           .orientation = orientations.at(orient),
                           .placement_status = statuses.at(status),
                           .source = sources.at(type)}));
}

bool connectPin(Database& db, const std::string& instance, const std::string& pin, const std::string& name)
{
  const auto guard = db.context().writeGuard();
  const auto& storage = db.session().design().netlistStorage();
  const auto net = storage.findRegularNet(name);
  if (!net)
    return false;
  ConnectivityService service(db.context());
  if (instance.empty() || instance == "PIN") {
    const auto port = storage.findBlockTerm(pin);
    if (!port)
      return false;
    service.reconnect(port, net);
  } else {
    const auto id = storage.findInstance(instance);
    const auto term = id ? storage.findInstanceTerm(id, pin) : DesignInstanceTermId{};
    if (!term)
      return false;
    service.reconnect(term, net);
  }
  return true;
}

}  // namespace

void bindEco(DatabaseClass& db)
{
  using namespace py::literals;
  db.def("net_pin_names", netPinNames, "net_name"_a, py::kw_only(), "formatted"_a = false)
      .def("create_net", createNet, "net_name"_a, "conn_type"_a = "")
      .def("create_inst", createInstance, "inst_name"_a, "cell_master"_a, "coord_x"_a = 0, "coord_y"_a = 0, "orient"_a = "", "type"_a = "",
           "status"_a = "")
      .def("connect_pin_to_net", connectPin, "inst_name"_a, "pin_name"_a, "net_name"_a)
      .def(
          "delete_inst",
          [](Database& database, const std::string& name) {
            const auto guard = database.context().writeGuard();
            const auto id = database.session().design().netlistStorage().findInstance(name);
            return id && InstanceService(database.context()).destroy(id);
          },
          "inst_name"_a)
      .def(
          "delete_net",
          [](Database& database, const std::string& name) {
            const auto guard = database.context().writeGuard();
            const auto net = database.session().design().netlistStorage().findRegularNet(name);
            return net && ConnectivityService(database.context()).deleteNet(net);
          },
          "net_name"_a)
      .def(
          "validate_buffer_insert",
          [](Database& database, const py::dict& action, const std::string& instance, const std::string& input, const std::string& output,
             const std::vector<std::filesystem::path>& files) {
            PlaceOptions options;
            for (const auto& path : files)
              options.liberty_paths.push_back(path.string());
            PlaceSession session(database.sessionHandle(), std::move(options));
            return validateInsert(session, action, instance, input, output);
          },
          "action"_a, "instance_name"_a, "input_net"_a, "output_net"_a, "liberty_files"_a = py::list());
}

}  // namespace python_interface::sdk
