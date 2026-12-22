// SPDX-License-Identifier: MulanPSL-2.0
#include <pybind11/stl.h>

#include <cctype>
#include <map>

#include "bindings.h"
#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"
#include "routing/RouteEditService.h"
#include "tech/TechStore.h"

namespace python_interface::sdk {
namespace {
using namespace eccdb;
using namespace py::literals;

bool special(const std::string& domain)
{
  if (domain == "net")
    return false;
  if (domain == "pdn")
    return true;
  throw std::invalid_argument("Invalid route domain");
}

const char* statusName(DesignWireStatus status)
{
  switch (status) {
    case DesignWireStatus::kRouted:
      return "routed";
    case DesignWireStatus::kFixed:
      return "fixed";
    case DesignWireStatus::kCover:
      return "cover";
    case DesignWireStatus::kShield:
      return "shield";
    case DesignWireStatus::kNoShield:
      return "no_shield";
  }
  throw std::invalid_argument("Unknown wire status");
}

py::list shapes(Database& database, const std::string& domain, const std::string& net)
{
  auto& context = database.context();
  const auto guard = context.freezeReads();
  const PhysicalDesignService physical(context);
  const auto& storage = physical.design().routingStorage();
  const auto& masters = physical.tech().viaMasterStorage();
  const bool incomplete = static_cast<bool>(physical.design().netlistStorage().findUnmodeledRouting());
  py::list result;
  for (auto id : RouteEditService(context).shapes(special(domain), net)) {
    const auto shape = storage.shape(id);
    const auto status = storage.wire(shape.wire).status;
    const auto box = storage.shapeBoundingBox(id);
    py::dict record("shape_id"_a = id.packed(), "domain"_a = domain, "net"_a = net,
                    "layer"_a = physical.layerInfo(TechLayerId{shape.layer.entity()}).name,
                    "bbox"_a = std::array{box.ll_x, box.ll_y, box.ur_x, box.ur_y}, "status"_a = statusName(status),
                    "protected"_a = (incomplete || status != DesignWireStatus::kRouted));
    if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry)) {
      const auto a = segment->begin.position, b = segment->end.position;
      record["kind"] = "wire";
      record["points"] = std::array{std::array{a.x, a.y}, std::array{b.x, b.y}};
      const auto* attrs = storage.shapeAttributes(id);
      record["width"] = storage.segmentWidth(shape, attrs);
      if (attrs && !attrs->shape.empty()) {
        auto name = attrs->shape;
        std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
        record["shape"] = name;
      }
    } else {
      const auto& route = std::get<DesignRouteVia>(shape.geometry);
      const auto& via = route.via;
      record["kind"] = "via";
      record["at"] = std::array{route.origin.position.x, route.origin.position.y};
      record["via_master"] = physical.viaName(via.tech_via, via.design_via);
      // rows and cols describe cuts inside one via, never DO/BY repetitions.
      record["rows"] = 1;
      record["cols"] = 1;
      if (via.flags & DesignWireViaFlag::kHasArray) {
        record["placement_rows"] = via.rows;
        record["placement_cols"] = via.columns;
        record["placement_step"] = std::array{via.step_x, via.step_y};
      }
      auto generated = [&](const auto& formula) {
        record["rows"] = formula.row_count;
        record["cols"] = formula.column_count;
      };
      if (via.tech_via && masters.hasGeneratedViaMaster(via.tech_via))
        generated(masters.generatedViaMaster(via.tech_via));
      if (via.design_via && (storage.via(via.design_via).flags & DesignViaFlag::kGenerated))
        generated(storage.via(via.design_via).generated);
    }
    result.append(record);
  }
  return result;
}

template <typename T>
T integer(py::handle value)
{
  if (!PyLong_CheckExact(value.ptr()))
    throw std::invalid_argument("Expected integer DBU value or identifier");
  try {
    return py::cast<T>(value);
  } catch (const py::cast_error&) {
    throw std::invalid_argument("Integer outside supported range");
  }
}

template <size_t N>
std::array<int32_t, N> coordinates(py::handle value)
{
  const auto items = py::cast<py::sequence>(value);
  if (items.size() != N)
    throw std::invalid_argument("Invalid coordinate count");
  std::array<int32_t, N> result;
  for (size_t i = 0; i < N; ++i)
    result[i] = integer<int32_t>(items[i]);
  return result;
}

Point point(py::handle value)
{
  const auto [x, y] = coordinates<2>(value);
  return {x, y};
}

Rect rectangle(py::handle value)
{
  const auto [x, y, u, v] = coordinates<4>(value);
  return {x, y, u, v};
}

RouteEditOperation parse(py::dict op)
{
  using Kind = RouteEditKind;
  static const std::map<std::string, Kind> kinds{
      {"add_wire", Kind::kAddWire}, {"move_wire", Kind::kMoveWire}, {"resize_wire", Kind::kResizeWire}, {"remove_wire", Kind::kRemoveWire},
      {"add_via", Kind::kAddVia},   {"move_via", Kind::kMoveVia},   {"remove_via", Kind::kRemoveVia},   {"set_status", Kind::kSetStatus}};
  auto found = kinds.find(py::cast<std::string>(op["op"]));
  if (found == kinds.end())
    throw std::invalid_argument("Invalid operation");
  RouteEditOperation result{.kind = found->second, .special = special(py::cast<std::string>(op["domain"]))};
  const bool add = result.kind == Kind::kAddWire || result.kind == Kind::kAddVia;
  auto target = add ? op : op["target"].cast<py::dict>();
  if (target.contains("net"))
    result.net = target["net"].cast<std::string>();
  if (target.contains("layer"))
    result.layer = target["layer"].cast<std::string>();
  if (target.contains("shape_id"))
    result.shape_id = ShapeHandle{integer<uint64_t>(target["shape_id"])};
  if (target.contains("bbox"))
    result.bbox = rectangle(target["bbox"]);
  if (op.contains("status")) {
    auto name = op["status"].cast<std::string>();
    for (auto status : {DesignWireStatus::kRouted, DesignWireStatus::kFixed, DesignWireStatus::kCover})
      if (name == statusName(status))
        result.status = status;
    if (!result.status)
      throw std::invalid_argument("Invalid status");
  }
  if (op.contains("net_use")) {
    auto name = op["net_use"].cast<std::string>();
    if (name == "power")
      result.net_use = DesignSignalUse::kPower;
    else if (name == "ground")
      result.net_use = DesignSignalUse::kGround;
    else if (!result.special && name == "signal")
      result.net_use = DesignSignalUse::kSignal;
    else if (!result.special && name == "clock")
      result.net_use = DesignSignalUse::kClock;
    else
      throw std::invalid_argument("Invalid net_use");
  }
  if (op.contains("shape")) {
    result.shape = op["shape"].cast<std::string>();
    std::ranges::transform(result.shape, result.shape.begin(), [](unsigned char c) { return std::toupper(c); });
    static const std::set<std::string> allowed{"STRIPE", "RING",    "FOLLOWPIN", "BLOCKWIRE", "COREWIRE",
                                               "IOWIRE", "PADRING", "BLOCKRING", "FILLWIRE"};
    if (!result.special || !allowed.contains(result.shape))
      throw std::invalid_argument("Invalid PDN shape");
  }
  const auto width = add ? "width" : "new_width";
  const auto points = add ? "points" : "new_points";
  if (op.contains(width))
    result.width = integer<int32_t>(op[width]);
  if (op.contains(points))
    for (py::handle p : op[points])
      result.points.push_back(point(p));
  if (op.contains("new_bbox"))
    result.new_bbox = rectangle(op["new_bbox"]);
  if (op.contains("dx") || op.contains("dy"))
    result.delta = Point{integer<int32_t>(op["dx"]), integer<int32_t>(op["dy"])};
  if (op.contains("at"))
    result.at = point(op["at"]);
  if (op.contains("via_master"))
    result.via_master = op["via_master"].cast<std::string>();
  if (op.contains("from_layer"))
    result.from_layer = op["from_layer"].cast<std::string>();
  if (op.contains("to_layer"))
    result.to_layer = op["to_layer"].cast<std::string>();
  if (op.contains("rows"))
    result.rows = integer<uint32_t>(op["rows"]);
  if (op.contains("cols"))
    result.cols = integer<uint32_t>(op["cols"]);
  return result;
}

py::dict apply(Database& database, const py::list& operations)
{
  std::vector<RouteEditOperation> parsed;
  for (auto op : operations)
    parsed.push_back(parse(py::cast<py::dict>(op)));
  auto session = database.sessionHandle();
  RouteEditResult result;
  {
    py::gil_scoped_release release;
    result = RouteEditService(session->context()).apply(parsed);
  }
  const auto names = [](const auto& set) { return std::vector<std::string>(set.begin(), set.end()); };
  return py::dict("applied_count"_a = result.applied_count, "modified_nets"_a = names(result.modified_nets),
                  "modified_special_nets"_a = names(result.modified_special_nets));
}
}  // namespace

void bindRouteEdit(DatabaseClass& db)
{
  db.def("route_shapes", shapes, "domain"_a, "net"_a, "Query wire and via handles in the current snapshot.")
      .def("apply_route_patch", apply, "ops"_a, "Apply validated DBU operations in order. Discard this private database on failure.");
}
}  // namespace python_interface::sdk
