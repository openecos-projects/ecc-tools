// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>

#include <array>
#include <cstring>
#include <unordered_set>

#include "bindings.h"
#include "bindings/c/include/eccdb_c/eccdb_batch.h"
#include "instance/InstanceService.h"
#include "numpy_views.h"

namespace python_interface::sdk {
using namespace eccdb;

namespace {

struct Placement
{
  std::vector<uint64_t> instance_ids;
  std::vector<int32_t> x, y, width, height;
  std::vector<uint8_t> orient, status;
};

struct Column
{
  const char* name;
  const char* format;
};

constexpr std::array kColumns{Column{"instance_ids", "L"}, Column{"x", "i"},      Column{"y", "i"},     Column{"width", "i"},
                              Column{"height", "i"},       Column{"orient", "C"}, Column{"status", "C"}};

std::shared_ptr<Placement> exportPlacement(Database& db)
{
  const auto& session = db.session();
  const auto& store = session.design().netlistStorage();
  const auto& masters = session.library().cellMasterStorage();
  const auto count = store.instanceCount();
  auto output = std::make_shared<Placement>();
  output->instance_ids.reserve(count);
  output->x.reserve(count);
  output->y.reserve(count);
  output->width.reserve(count);
  output->height.reserve(count);
  output->orient.reserve(count);
  output->status.reserve(count);
  store.forEachInstance([&](DesignInstanceId id, const DesignInstance& instance, auto) {
    const auto& master = masters.cellMaster(instance.master);
    const bool turned = isQuarterTurnOrientation(instance.orientation);
    const auto width = turned ? master.height : master.width;
    const auto height = turned ? master.width : master.height;
    if (width > INT32_MAX || height > INT32_MAX) {
      throw std::overflow_error("master size exceeds placement column range");
    }
    output->instance_ids.push_back(id.packed());
    output->x.push_back(instance.origin.x);
    output->y.push_back(instance.origin.y);
    output->width.push_back(static_cast<int32_t>(width));
    output->height.push_back(static_cast<int32_t>(height));
    output->orient.push_back(static_cast<uint8_t>(instance.orientation));
    output->status.push_back(static_cast<uint8_t>(instance.placement_status));
  });
  return output;
}

template <typename T>
T element(const py::array_t<T>& array, py::ssize_t index)
{
  T value;
  std::memcpy(&value, array.data(index), sizeof(value));
  return value;
}

void applyPlacement(Database& db, const py::array_t<uint64_t>& ids, const py::array_t<int32_t>& x, const py::array_t<int32_t>& y,
                    const std::optional<py::array_t<uint8_t>>& orient)
{
  if (ids.ndim() != 1 || x.ndim() != 1 || y.ndim() != 1 || (orient && orient->ndim() != 1)) {
    throw py::value_error("placement arrays must be one dimensional");
  }
  const auto count = ids.size();
  if (count != x.size() || count != y.size() || (orient && orient->size() != count)) {
    throw py::value_error("placement arrays must have the same length");
  }
  auto& session = db.session();
  const auto& netlist = std::as_const(session).design().netlistStorage();
  std::vector<InstancePlacement> placements;
  std::unordered_set<uint64_t> unique;
  placements.reserve(count);
  unique.reserve(count);
  for (py::ssize_t i = 0; i < count; ++i) {
    if (!unique.insert(element(ids, i)).second)
      throw py::value_error("duplicate placement instance ID");
    const auto id = checkedId<DesignInstanceId>(netlist, element(ids, i));
    const auto& instance = netlist.instance(id);
    const auto orientation = orient ? static_cast<DesignOrientation>(element(*orient, i)) : instance.orientation;
    if (!isValidDesignOrientation(orientation))
      throw py::value_error("invalid orientation");
    placements.push_back({id, {element(x, i), element(y, i)}, orientation, instance.placement_status});
  }
  InstanceService(session.context()).placeBatch(placements);
}

template <typename Abi>
struct ArrowChildren
{
  std::array<Abi, kColumns.size()> children{};
  std::array<Abi*, kColumns.size()> pointers{};

  ArrowChildren()
  {
    for (std::size_t i = 0; i < children.size(); ++i)
      pointers[i] = &children[i];
  }

  ~ArrowChildren()
  {
    for (auto& child : children) {
      if (child.release)
        child.release(&child);
    }
  }

  static void release(Abi* self)
  {
    delete static_cast<ArrowChildren*>(self->private_data);
    self->release = nullptr;
  }
};

struct ArrowValues
{
  std::shared_ptr<const Placement> owner;
  std::array<const void*, 2> buffers;

  static void release(ArrowArray* self)
  {
    delete static_cast<ArrowValues*>(self->private_data);
    self->release = nullptr;
  }
};

template <typename Abi>
struct ArrowDeleter
{
  void operator()(Abi* value) const
  {
    if (value->release)
      value->release(value);
    delete value;
  }
};

template <typename Abi>
auto arrowCapsule(std::unique_ptr<Abi, ArrowDeleter<Abi>> value, const char* name)
{
  py::capsule capsule(value.get(), name, [](PyObject* capsule) {
    const auto* current_name = PyCapsule_GetName(capsule);
    auto* value = static_cast<Abi*>(PyCapsule_GetPointer(capsule, current_name));
    if (value)
      ArrowDeleter<Abi>{}(value);
    else
      PyErr_Clear();
  });
  value.release();
  return capsule;
}

template <typename T>
const void* arrowData(const std::vector<T>& data)
{
  static constexpr T empty{};
  return data.empty() ? &empty : data.data();
}

py::tuple exportArrow(const std::shared_ptr<const Placement>& data, const py::object& requested)
{
  if (!requested.is_none()) {
    const auto* schema = static_cast<const ArrowSchema*>(PyCapsule_GetPointer(requested.ptr(), "arrow_schema"));
    if (!schema)
      throw py::error_already_set();
    if (!schema->release || std::string_view(schema->format) != "+s" || schema->n_children != kColumns.size()) {
      throw py::value_error("expected a placement struct schema with seven fields");
    }
  }
  const std::array buffers{arrowData(data->instance_ids), arrowData(data->x),      arrowData(data->y),     arrowData(data->width),
                           arrowData(data->height),       arrowData(data->orient), arrowData(data->status)};
  auto arrays = std::make_unique<ArrowChildren<ArrowArray>>();
  auto schemas = std::make_unique<ArrowChildren<ArrowSchema>>();
  const auto size = static_cast<int64_t>(data->instance_ids.size());
  for (std::size_t i = 0; i < kColumns.size(); ++i) {
    auto values = std::make_unique<ArrowValues>(ArrowValues{data, {nullptr, buffers[i]}});
    arrays->children[i] = {size, 0, 0, 2, 0, values->buffers.data(), nullptr, nullptr, ArrowValues::release, values.get()};
    values.release();
    schemas->children[i] = {
        kColumns[i].format, kColumns[i].name, nullptr, 0, 0, nullptr, nullptr, [](ArrowSchema* self) { self->release = nullptr; }, nullptr};
  }
  static const void* validity[] = {nullptr};
  const auto columns = static_cast<int64_t>(kColumns.size());
  std::unique_ptr<ArrowArray, ArrowDeleter<ArrowArray>> array(
      new ArrowArray{size, 0, 0, 1, columns, validity, arrays->pointers.data(), nullptr, ArrowChildren<ArrowArray>::release, arrays.get()});
  arrays.release();
  std::unique_ptr<ArrowSchema, ArrowDeleter<ArrowSchema>> schema(new ArrowSchema{
      "+s", nullptr, nullptr, 0, columns, schemas->pointers.data(), nullptr, ArrowChildren<ArrowSchema>::release, schemas.get()});
  schemas.release();
  return py::make_tuple(arrowCapsule(std::move(schema), "arrow_schema"), arrowCapsule(std::move(array), "arrow_array"));
}

py::list columnNames()
{
  py::list keys;
  for (const auto& item : kColumns)
    keys.append(item.name);
  return keys;
}

py::array numpyColumn(const std::shared_ptr<Placement>& data, const std::string& name)
{
  const auto owner = arrayOwner(std::make_unique<std::shared_ptr<Placement>>(data));
  if (name == "instance_ids")
    return readonlyArray(data->instance_ids, owner);
  if (name == "x")
    return readonlyArray(data->x, owner);
  if (name == "y")
    return readonlyArray(data->y, owner);
  if (name == "width")
    return readonlyArray(data->width, owner);
  if (name == "height")
    return readonlyArray(data->height, owner);
  if (name == "orient")
    return readonlyArray(data->orient, owner);
  if (name == "status")
    return readonlyArray(data->status, owner);
  throw py::key_error(name);
}

}  // namespace

void bindColumnar(py::module_& module, DatabaseClass& db)
{
  using namespace py::literals;
  py::class_<Placement, std::shared_ptr<Placement>>(module, "PlacementArrays")
      .def("__getitem__", numpyColumn)
      .def("keys", [](const Placement&) { return columnNames(); })
      .def("__iter__", [](const Placement&) { return py::iter(columnNames()); })
      .def("__len__", [](const Placement&) { return kColumns.size(); })
      .def("__arrow_c_array__", exportArrow, "requested_schema"_a = py::none());
  db.def("export_placement_arrays", exportPlacement)
      .def("apply_placement_arrays", applyPlacement, "instance_ids"_a.noconvert(), "x"_a.noconvert(), "y"_a.noconvert(),
           "orient"_a.noconvert() = py::none())
      .def(
          "__arrow_c_array__",
          [](Database& database, const py::object& requested) { return exportArrow(exportPlacement(database), requested); },
          "requested_schema"_a = py::none());
}

}  // namespace python_interface::sdk
