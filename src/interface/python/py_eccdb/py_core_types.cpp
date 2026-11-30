// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "binary/v3/BinaryV3Writer.h"

#include "bindings.h"
#include "common/GeometryTypes.h"

namespace python_interface::sdk {
using namespace eccdb;

ChipSession& Database::session()
{
  checkAccess();
  if (!_session) {
    _session = v3::BinaryV3Archive::load(*partial->reader, partial->dependencies);
    partial.reset();
  }
  return *_session;
}

GeometryEditService& Database::editor()
{
  auto& ctx = context();
  if (!_editor) {
    _editor = std::make_unique<GeometryEditService>(ctx);
  }
  return *_editor;
}

void Database::checkAccess() const
{
  if (_rollback && _transaction_owner != std::this_thread::get_id()) {
    throw std::logic_error("transaction is active on another thread");
  }
}

uint64_t Database::revision() const
{
  checkAccess();
  return _revision + (_session ? _session->context().revision() - 1 : 0);
}

void Database::replace(std::unique_ptr<ChipSession> next)
{
  _revision = revision() + 1;
  _editor.reset();
  _session = std::move(next);
}

void Database::begin()
{
  if (_rollback) {
    throw std::logic_error("transaction already active");
  }
  _rollback = v3::BinaryV3Archive::clone(session());
  _transaction_owner = std::this_thread::get_id();
}

void Database::finish(bool rollback)
{
  checkAccess();
  if (rollback) {
    abandon();
  } else {
    _rollback.reset();
  }
}

void Database::abandon() noexcept
{
  _revision += _session->context().revision();
  _editor.reset();
  _session = std::move(_rollback);
}

namespace {

class Transaction
{
 public:
  explicit Transaction(std::shared_ptr<Database> database) : _database(std::move(database)) {}
  ~Transaction()
  {
    if (_active) {
      _database->abandon();
    }
  }

  Database& enter()
  {
    _database->begin();
    _active = true;
    return *_database;
  }

  void exit(const py::object& type, const py::object&, const py::object&)
  {
    if (!_active) {
      throw std::logic_error("transaction has not been entered");
    }
    _database->finish(!type.is_none());
    _active = false;
  }

 private:
  std::shared_ptr<Database> _database;
  bool _active = false;
};

}  // namespace

void bindCoreTypes(py::module_& module, DatabaseClass& db)
{
  py::class_<Point>(module, "Point")
      .def(py::init<int32_t, int32_t>(), py::arg("x"), py::arg("y"))
      .def_readwrite("x", &Point::x)
      .def_readwrite("y", &Point::y);
  py::class_<Rect>(module, "Rect")
      .def(py::init<int32_t, int32_t, int32_t, int32_t>(), py::arg("ll_x"), py::arg("ll_y"), py::arg("ur_x"), py::arg("ur_y"))
      .def_readwrite("ll_x", &Rect::ll_x)
      .def_readwrite("ll_y", &Rect::ll_y)
      .def_readwrite("ur_x", &Rect::ur_x)
      .def_readwrite("ur_y", &Rect::ur_y);
  using O = DesignOrientation;
  py::enum_<O>(module, "Orientation")
      .value("N", O::kN)
      .value("S", O::kS)
      .value("E", O::kE)
      .value("W", O::kW)
      .value("FN", O::kFN)
      .value("FS", O::kFS)
      .value("FE", O::kFE)
      .value("FW", O::kFW);
  using S = DesignPlacementStatus;
  py::enum_<S>(module, "PlacementStatus")
      .value("UNPLACED", S::kUnplaced)
      .value("PLACED", S::kPlaced)
      .value("FIXED", S::kFixed)
      .value("COVER", S::kCover);
  using M = v3::BinaryLoadMask;
  py::enum_<M>(module, "BinaryLoadMask")
      .value("kGlobalOnly", M::kGlobalOnly)
      .value("kNetlistOnly", M::kNetlistOnly)
      .value("kViewerFirstFrame", M::kViewerFirstFrame)
      .value("kFull", M::kFull);
  using C = v3::BinaryCodec;
  module.def("available_binary_codec", &v3::BinaryV3Writer::availableCodec);
  py::enum_<C>(module, "BinaryCodec").value("kNone", C::kNone).value("kZstd", C::kZstd).value("kZlib", C::kZlib);
  using D = v3::BinaryDomainKind;
  py::enum_<D>(module, "BinaryDomainKind")
      .value("kTech", D::kTech)
      .value("kLib", D::kLib)
      .value("kDesign", D::kDesign)
      .value("kBundle", D::kBundle);
  py::class_<ImportDiagnostic>(module, "ImportDiagnostic")
      .def_readonly("source", &ImportDiagnostic::source)
      .def_readonly("statement", &ImportDiagnostic::statement)
      .def_readonly("occurrence_count", &ImportDiagnostic::occurrence_count)
      .def("__getitem__", [](const ImportDiagnostic& value, const std::string& key) -> py::object {
        if (key == "source")
          return py::str(value.source);
        if (key == "statement")
          return py::str(value.statement);
        if (key == "occurrence_count")
          return py::int_(value.occurrence_count);
        throw py::key_error(key);
      });

  py::class_<Transaction>(module, "Transaction")
      .def("__enter__", &Transaction::enter, py::return_value_policy::reference_internal)
      .def("__exit__", &Transaction::exit);
  db.def("transaction", [](const std::shared_ptr<Database>& database) {
      return std::make_unique<Transaction>(database);
    }).def_property_readonly("revision", &Database::revision);
}

}  // namespace python_interface::sdk
