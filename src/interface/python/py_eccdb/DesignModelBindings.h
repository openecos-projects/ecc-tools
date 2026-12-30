// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <utility>

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include "DesignModelAdapter.h"
#include "bindings.h"

namespace eccdb::viewer {
namespace py = pybind11;

inline void bindDesignModel(py::module_& module)
{
  py::class_<ModelObjectRef>(module, "ModelObjectRef")
      .def(py::init([](std::string kind, uint64_t id, std::optional<uint64_t> owner) {
        return ModelObjectRef{.kind = std::move(kind), .id = id, .owner = owner.value_or(kInvalidModelObjectId)};
      }), py::arg("kind"), py::arg("id"), py::arg("owner") = std::nullopt)
      .def_readonly("kind", &ModelObjectRef::kind)
      .def_readonly("id", &ModelObjectRef::id)
      .def_property_readonly("owner", [](const ModelObjectRef& value) -> std::optional<uint64_t> {
        return value.owner == kInvalidModelObjectId ? std::nullopt : std::optional{value.owner};
      });
  py::class_<ModelEntity>(module, "ModelEntity")
      .def_readonly("object", &ModelEntity::object)
      .def_property_readonly("kind", [](const ModelEntity& value) { return value.object.kind; })
      .def_property_readonly("id", [](const ModelEntity& value) { return value.object.id; })
      .def_property_readonly("owner", [](const ModelEntity& value) -> std::optional<uint64_t> {
        return value.object.owner == kInvalidModelObjectId ? std::nullopt : std::optional{value.object.owner};
      })
      .def_readonly("name", &ModelEntity::name)
      .def_readonly("parent", &ModelEntity::parent)
      .def_readonly("master", &ModelEntity::master)
      .def_readonly("net", &ModelEntity::net)
      .def_readonly("bounds", &ModelEntity::bounds)
      .def_readonly("relations", &ModelEntity::relations)
      .def_readonly("layer", &ModelEntity::layer)
      .def_readonly("status", &ModelEntity::status)
      .def_readonly("orientation", &ModelEntity::orientation)
      .def_readonly("geometry_kind", &ModelEntity::geometry_kind)
      .def_readonly("has_origin", &ModelEntity::has_origin)
      .def_readonly("origin", &ModelEntity::origin)
      .def_readonly("flags", &ModelEntity::flags)
      .def_property_readonly("source_geometry", [](const ModelEntity& value) -> py::object {
        if (!value.block_pin_geometry) return py::none();
        const auto& geometry = *value.block_pin_geometry;
        py::list rectangles;
        for (const auto& rectangle : geometry.rectangles) {
          py::dict item;
          item["layer_id"] = rectangle.layer.packed();
          item["rectangle"] = rectangle.rectangle;
          item["flags"] = rectangle.flags;
          item["mask"] = rectangle.mask;
          item["spacing"] = rectangle.spacing;
          item["design_rule_width"] = rectangle.design_rule_width;
          rectangles.append(std::move(item));
        }
        py::list polygons;
        for (const auto& polygon : geometry.polygons) {
          py::dict item;
          item["layer_id"] = polygon.layer.packed();
          item["points"] = polygon.points;
          item["flags"] = polygon.flags;
          item["mask"] = polygon.mask;
          item["spacing"] = polygon.spacing;
          item["design_rule_width"] = polygon.design_rule_width;
          polygons.append(std::move(item));
        }
        py::list vias;
        for (const auto& via : geometry.vias) {
          py::dict item;
          item["tech_via_id"] = via.tech_via ? py::cast(via.tech_via.packed()) : py::none();
          item["design_via_id"] = via.design_via ? py::cast(via.design_via.packed()) : py::none();
          item["origin"] = via.origin;
          item["flags"] = via.flags;
          item["top_mask"] = via.top_mask;
          item["cut_mask"] = via.cut_mask;
          item["bottom_mask"] = via.bottom_mask;
          vias.append(std::move(item));
        }
        py::dict result;
        result["rectangles"] = std::move(rectangles);
        result["polygons"] = std::move(polygons);
        result["vias"] = std::move(vias);
        return result;
      });
  py::class_<ModelEntityPage>(module, "ModelEntityPage")
      .def_readonly("records", &ModelEntityPage::records)
      .def_readonly("has_more", &ModelEntityPage::has_more)
      .def_property_readonly("next_offset", [](const ModelEntityPage& value) -> std::optional<uint64_t> {
        return value.has_more ? std::optional<uint64_t>{value.next_offset} : std::nullopt;
      });
  py::class_<ModelLayerRecord>(module, "ModelLayerRecord")
      .def_readonly("id", &ModelLayerRecord::id)
      .def_readonly("name", &ModelLayerRecord::name)
      .def_readonly("sequence_index", &ModelLayerRecord::sequence_index)
      .def_readonly("routing_level", &ModelLayerRecord::routing_level)
      .def_readonly("mask_count", &ModelLayerRecord::mask_count)
      .def_readonly("kind", &ModelLayerRecord::kind)
      .def_readonly("direction", &ModelLayerRecord::direction)
      .def_readonly("flags", &ModelLayerRecord::flags)
      .def_readonly("width", &ModelLayerRecord::width)
      .def_readonly("pitch_x", &ModelLayerRecord::pitch_x)
      .def_readonly("pitch_y", &ModelLayerRecord::pitch_y)
      .def_readonly("offset_x", &ModelLayerRecord::offset_x)
      .def_readonly("offset_y", &ModelLayerRecord::offset_y);
  py::class_<ModelTrackGridRecord>(module, "ModelTrackGridRecord")
      .def_readonly("source_id", &ModelTrackGridRecord::source_id)
      .def_readonly("layer", &ModelTrackGridRecord::layer)
      .def_readonly("axis", &ModelTrackGridRecord::axis)
      .def_readonly("start", &ModelTrackGridRecord::start)
      .def_readonly("track_count", &ModelTrackGridRecord::track_count)
      .def_readonly("step", &ModelTrackGridRecord::step)
      .def_readonly("flags", &ModelTrackGridRecord::flags)
      .def_readonly("mask", &ModelTrackGridRecord::mask);
  using namespace python_interface::sdk;
  using View = ServiceView<DesignModelAdapter>;
  py::class_<View>(module, "DesignModelService")
      .def(py::init([](std::shared_ptr<python_interface::sdk::Database> db) { return View{std::move(db)}; }))
      .def("list", serviceMethod(&DesignModelAdapter::list), py::arg("kind"), py::arg("offset") = 0, py::arg("limit") = 256,
           py::arg("parent") = std::nullopt)
      .def("list_ids", serviceMethod(&DesignModelAdapter::listIds), py::arg("kind"), py::arg("offset") = 0, py::arg("limit") = 256,
           py::arg("parent") = std::nullopt)
      .def("describe", serviceMethod(&DesignModelAdapter::describe), py::arg("kind"), py::arg("id"),
           py::arg("owner") = std::nullopt)
      .def("find", serviceMethod(&DesignModelAdapter::find), py::arg("kind"), py::arg("name"), py::arg("parent") = std::nullopt)
      .def("layers", serviceMethod(&DesignModelAdapter::layers))
      .def("track_grids", serviceMethod(&DesignModelAdapter::trackGrids), py::arg("layer") = std::nullopt)
      .def("list_placed_instances", serviceMethod(&DesignModelAdapter::listPlacedInstances), py::arg("viewport"), py::arg("offset") = 0,
           py::arg("limit") = 256);
}
}  // namespace eccdb::viewer
