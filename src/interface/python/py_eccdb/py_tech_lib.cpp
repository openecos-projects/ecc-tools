// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>

#include "binary/v3/ChunkData.h"
#include "bindings.h"
#include "DesignModelAdapter.h"

namespace python_interface::sdk {
using namespace eccdb;
using namespace py::literals;

namespace {

struct TechView
{
  std::shared_ptr<Database> db;
};
struct LibraryView
{
  std::shared_ptr<Database> db;
};

py::list layers(const TechView& view, const std::optional<std::string>& name = std::nullopt)
{
  py::list result;
  view.db->checkAccess();
  if (const auto* chunk = findChunk(*view.db, v3::BinaryV3ChunkType::kTechLayersPod)) {
    const auto stride = chunk->entry.record_stride;
    if (stride < sizeof(v3::TechLayerPod) || chunk->bytes.size() % stride) {
      throw std::runtime_error("invalid Binary v3 technology layer table");
    }
    const auto count = v3::detail::count32(chunk->bytes.size() / stride);
    for (const auto& layer : v3::detail::ChunkView(chunk->bytes).table<v3::TechLayerPod>({0, count, stride})) {
      const auto label = archiveSymbol(*view.db, layer.name_sym);
      if (!name || *name == label) {
        result.append(py::dict("id"_a = layer.id, "name"_a = label, "sequence_index"_a = layer.order, "kind"_a = layer.type,
                               "direction"_a = layer.dir, "width"_a = layer.width, "pitch_x"_a = layer.pitch_x, "pitch_y"_a = layer.pitch_y,
                               "flags"_a = layer.flags));
      }
    }
    return result;
  }
  for (const auto& layer : DesignModelAdapter(view.db->context()).layers()) {
    if (!name || *name == layer.name) {
      result.append(py::dict("id"_a = layer.id, "name"_a = layer.name, "sequence_index"_a = layer.sequence_index, "kind"_a = layer.kind,
                             "direction"_a = layer.direction, "width"_a = layer.width, "pitch_x"_a = layer.pitch_x,
                             "pitch_y"_a = layer.pitch_y, "flags"_a = layer.flags));
    }
  }
  return result;
}

py::dict masterInfo(const LibraryCellMasterStorage& storage, LibraryCellMasterId id)
{
  const auto& item = storage.cellMaster(id);
  return py::dict("id"_a = id.packed(), "name"_a = item.name, "width"_a = item.width, "height"_a = item.height,
                  "origin"_a = py::make_tuple(item.origin_x, item.origin_y), "type"_a = static_cast<uint8_t>(item.type));
}

void appendGeometry(py::list& result, const auto& layers)
{
  for (const auto& layer : layers) {
    for (const auto rect : layer.geometry.rects) {
      result.append(py::dict("layer"_a = layer.layer.packed(),
                             "kind"_a = static_cast<uint8_t>(GeometryShapeKind::kRectangle), "bounds"_a = rect));
    }
    for (const auto& polygon : layer.geometry.polygons) {
      result.append(py::dict("layer"_a = layer.layer.packed(),
                             "kind"_a = static_cast<uint8_t>(GeometryShapeKind::kPolygon),
                             "bounds"_a = polygon.bounds(), "points"_a = polygon.points));
    }
  }
}

}  // namespace

void bindTechLib(py::module_& module, DatabaseClass& db)
{
  py::class_<TechView>(module, "Technology")
      .def("layers", [](const TechView& view) { return layers(view); })
      .def(
          "find_layer",
          [](const TechView& view, const std::string& name) -> py::object {
            const auto matches = layers(view, name);
            if (matches.empty())
              return py::none();
            return matches[0];
          },
          "name"_a)
      .def("via_masters",
           [](const TechView& view) {
             const auto& storage = view.db->session().technology().viaMasterStorage();
             py::list result;
             for (const auto id : storage.viaMasters()) {
               const auto& via = storage.viaMaster(id);
               result.append(py::dict("id"_a = id.packed(), "name"_a = via.name, "bounds"_a = storage.geometry(id).bounding_box,
                                      "resistance"_a = via.resistance, "flags"_a = via.flags,
                                      "generated"_a = storage.hasGeneratedViaMaster(id)));
             }
             return result;
           })
      .def("rules_count", [](const TechView& view) {
        const auto& tech = view.db->session().technology();
        return tech.viaRuleStorage().viaRules().size() + tech.viaRuleGenerateStorage().viaRuleGenerates().size()
               + tech.nonDefaultRuleStorage().nonDefaultRules().size();
      });

  py::class_<LibraryView>(module, "Library")
      .def("sites",
           [](const LibraryView& view) {
             const auto& storage = view.db->session().library().siteStorage();
             py::list result;
             for (const auto id : storage.sites()) {
               const auto& site = storage.site(id);
               result.append(py::dict("id"_a = id.packed(), "name"_a = site.name, "width"_a = site.width, "height"_a = site.height,
                                      "site_class"_a = static_cast<uint8_t>(site.site_class)));
             }
             return result;
           })
      .def("cell_masters",
           [](const LibraryView& view) {
             const auto& storage = view.db->session().library().cellMasterStorage();
             py::list result;
             for (const auto id : storage.cellMasters())
               result.append(masterInfo(storage, id));
             return result;
           })
      .def(
          "find_cell_master",
          [](const LibraryView& view, const std::string& name) -> py::object {
            const auto& storage = view.db->session().library().cellMasterStorage();
            const auto id = storage.findCellMaster(name);
            if (!id)
              return py::none();
            return masterInfo(storage, id);
          },
          "name"_a)
      .def(
          "master_terms",
          [](const LibraryView& view, uint64_t master) {
            const auto& lib = view.db->session().library();
            const auto& storage = lib.cellMasterStorage();
            py::list result;
            for (const auto id : storage.cellMaster(checkedId<LibraryCellMasterId>(storage, master)).terms) {
              const auto& term = lib.masterTermStorage().masterTerm(id);
              py::list ports;
              for (const auto port : term.ports)
                ports.append(port.packed());
              result.append(py::dict("id"_a = id.packed(), "name"_a = term.name, "ports"_a = ports,
                                     "direction"_a = static_cast<uint8_t>(term.direction), "use"_a = static_cast<uint8_t>(term.use),
                                     "shape"_a = static_cast<uint8_t>(term.shape)));
            }
            return result;
          },
          "master_id"_a)
      .def(
          "pin_geometry",
          [](const LibraryView& view, uint64_t term) {
            const auto& lib = view.db->session().library();
            const auto& storage = lib.masterTermStorage();
            py::list result;
            for (const auto port : storage.masterTerm(checkedId<LibraryMasterTermId>(storage, term)).ports) {
              appendGeometry(result, lib.masterPortStorage().masterPort(port).layer_clauses);
            }
            return result;
          },
          "term_id"_a)
      .def(
          "obs_geometry",
          [](const LibraryView& view, uint64_t master) {
            const auto& lib = view.db->session().library();
            const auto& storage = lib.cellMasterStorage();
            const auto id = checkedId<LibraryCellMasterId>(storage, master);
            py::list result;
            if (storage.hasObs(id))
              appendGeometry(result, storage.obs(id).layer_clauses);
            return result;
          },
          "master_id"_a);

  db.def_property_readonly("tech", [](std::shared_ptr<Database> database) {
      return TechView{std::move(database)};
    }).def_property_readonly("library", [](std::shared_ptr<Database> database) { return LibraryView{std::move(database)}; });
}

}  // namespace python_interface::sdk
