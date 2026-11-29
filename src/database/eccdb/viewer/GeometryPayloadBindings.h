// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <pybind11/numpy.h>
#include <pybind11/stl.h>

#include <cstddef>
#include <initializer_list>

#include "bindings.h"
#include "geometry/GeometryPayloadService.h"
#include "numpy_views.h"

namespace eccdb::viewer {
namespace py = pybind11;

struct NumericField
{
  const char* name;
  py::dtype type;
  std::size_t offset;
};

// Numeric payloads deliberately exclude optional route attributes and strings.
struct SegmentPod
{
  uint32_t header_index;
  Point p0, p1;
  int32_t width;
  double begin_cap, end_cap;
  uint32_t begin_flags, end_flags;
  int32_t begin_extension, end_extension;
  uint32_t mask;
  int32_t style;
};

struct RectanglePod
{
  uint32_t header_index;
  uint64_t layer;
  Rect rectangle;
  uint64_t via_layer;
  uint32_t flags, mask;
  int32_t spacing, design_rule_width;
};

struct PolygonPod
{
  uint32_t header_index;
  uint64_t layer;
  uint32_t point_offset, point_count, flags, mask;
  int32_t spacing, design_rule_width;
};

struct PointPod
{
  uint32_t header_index;
  uint64_t layer;
  Point point;
  uint32_t flags;
  int32_t extension;
  uint32_t mask;
  int32_t style;
};

struct ViaPod
{
  uint32_t header_index;
  Point origin;
  uint64_t tech_via, design_via;
  uint8_t orientation;
  uint32_t flags, top_mask, cut_mask, bottom_mask, rows, columns;
  int32_t step_x, step_y;
  uint64_t exit_layer;
};

inline SegmentPod numeric(const GeometryPayloadSegment& r)
{
  return {r.header_index,  r.p0,   r.p1,   r.width, r.begin_cap, r.end_cap, r.begin_flags, r.end_flags, r.begin_extension,
          r.end_extension, r.mask, r.style};
}

inline RectanglePod numeric(const GeometryPayloadRectangle& r)
{
  return {r.header_index, r.layer, r.rectangle, r.via_layer, r.flags, r.mask, r.spacing, r.design_rule_width};
}

inline PolygonPod numeric(const GeometryPayloadPolygon& r)
{
  return {r.header_index, r.layer, r.point_offset, r.point_count, r.flags, r.mask, r.spacing, r.design_rule_width};
}

inline PointPod numeric(const GeometryPayloadPoint& r)
{
  return {r.header_index, r.layer, r.point, r.flags, r.extension, r.mask, r.style};
}

inline ViaPod numeric(const GeometryPayloadVia& r)
{
  return {r.header_index, r.origin,      r.tech_via, r.design_via, r.orientation, r.flags,  r.top_mask,
          r.cut_mask,     r.bottom_mask, r.rows,     r.columns,    r.step_x,      r.step_y, r.exit_layer};
}

template <typename T>
constexpr bool kNumericPod = std::is_standard_layout_v<T> && std::is_trivially_copyable_v<T>;

static_assert(kNumericPod<GeometryShapeRef> && kNumericPod<Point> && kNumericPod<Rect>);
static_assert(kNumericPod<SegmentPod> && kNumericPod<RectanglePod> && kNumericPod<PolygonPod> && kNumericPod<PointPod>
              && kNumericPod<ViaPod>);

template <typename T>
py::array numericView(const std::vector<T>& values, py::object owner, std::initializer_list<NumericField> fields)
{
  static_assert(kNumericPod<T>);
  py::list names, formats, offsets;
  for (const auto& field : fields) {
    names.append(field.name);
    formats.append(field.type);
    offsets.append(field.offset);
  }
  py::dict specification;
  specification["names"] = names;
  specification["formats"] = formats;
  specification["offsets"] = offsets;
  specification["itemsize"] = sizeof(T);
  return python_interface::sdk::readonlyArray(values, owner, py::dtype::from_args(specification));
}

template <typename T>
py::array projectedView(const std::vector<T>& source, std::initializer_list<NumericField> fields)
{
  using namespace python_interface::sdk;
  using Pod = decltype(numeric(std::declval<const T&>()));
  auto output = std::make_unique<std::vector<Pod>>();
  output->reserve(source.size());
  for (const auto& row : source)
    output->push_back(numeric(row));
  const auto& values = *output;
  return numericView(values, arrayOwner(std::move(output)), fields);
}

inline py::array pointView(const std::vector<Point>& points, const py::object& owner)
{
  static_assert(sizeof(Point) == 2 * sizeof(int32_t) && offsetof(Point, y) == sizeof(int32_t));
  static const Point empty{};
  py::array array(py::dtype::of<int32_t>(), {static_cast<py::ssize_t>(points.size()), py::ssize_t{2}},
                  {static_cast<py::ssize_t>(sizeof(Point)), static_cast<py::ssize_t>(sizeof(int32_t))},
                  points.empty() ? &empty : points.data(), owner);
  array.attr("setflags")(false);
  return array;
}

inline void bindGeometryPayload(py::module_& module)
{
  using H = GeometryShapeRef;
  using S = SegmentPod;
  using R = RectanglePod;
  using P = PolygonPod;
  using A = PointPod;
  using V = ViaPod;
#define FIELD(Type, Member)                                                  \
  NumericField                                                               \
  {                                                                          \
    #Member, py::dtype::of<decltype(Type::Member)>(), offsetof(Type, Member) \
  }
#define COORD(Type, Member, Name, Axis)                                            \
  NumericField                                                                     \
  {                                                                                \
    Name, py::dtype::of<int32_t>(), offsetof(Type, Member) + offsetof(Point, Axis) \
  }
#define BOUND(Type, Member, Axis)                                                  \
  NumericField                                                                     \
  {                                                                                \
    #Axis, py::dtype::of<int32_t>(), offsetof(Type, Member) + offsetof(Rect, Axis) \
  }

  py::class_<GeometryPayloadRouteAttributes>(module, "RouteAttributes")
      .def_readonly("width", &GeometryPayloadRouteAttributes::width)
      .def_readonly("mask", &GeometryPayloadRouteAttributes::mask)
      .def_readonly("taper_rule", &GeometryPayloadRouteAttributes::taper_rule)
      .def_readonly("shape", &GeometryPayloadRouteAttributes::shape)
      .def_readonly("style", &GeometryPayloadRouteAttributes::style);

  py::class_<GeometryPayloadBatch, std::shared_ptr<GeometryPayloadBatch>>(module, "GeometryPayloadBatch")
      .def_readonly("geometry_epoch", &GeometryPayloadBatch::geometry_epoch)
      .def_property_readonly("shape_count", [](const GeometryPayloadBatch& batch) { return batch.headers.size(); })
      .def("headers_array",
           [](py::object self) {
             return numericView(self.cast<const GeometryPayloadBatch&>().headers, self,
                                {FIELD(H, id), FIELD(H, kind), FIELD(H, owner_domain), FIELD(H, owner), FIELD(H, net), FIELD(H, wire),
                                 FIELD(H, layer), BOUND(H, bounds, ll_x), BOUND(H, bounds, ll_y), BOUND(H, bounds, ur_x),
                                 BOUND(H, bounds, ur_y), FIELD(H, flags), FIELD(H, source_path)});
           })
      .def("segments_array",
           [](py::object self) {
             return projectedView(
                 self.cast<const GeometryPayloadBatch&>().segments,
                 {FIELD(S, header_index), COORD(S, p0, "x0", x), COORD(S, p0, "y0", y), COORD(S, p1, "x1", x), COORD(S, p1, "y1", y),
                  FIELD(S, width), FIELD(S, begin_cap), FIELD(S, end_cap), FIELD(S, begin_flags), FIELD(S, end_flags),
                  FIELD(S, begin_extension), FIELD(S, end_extension), FIELD(S, mask), FIELD(S, style)});
           })
      .def("rectangles_array",
           [](py::object self) {
             return projectedView(self.cast<const GeometryPayloadBatch&>().rectangles,
                                  {FIELD(R, header_index), FIELD(R, layer), BOUND(R, rectangle, ll_x), BOUND(R, rectangle, ll_y),
                                   BOUND(R, rectangle, ur_x), BOUND(R, rectangle, ur_y), FIELD(R, via_layer), FIELD(R, flags),
                                   FIELD(R, mask), FIELD(R, spacing), FIELD(R, design_rule_width)});
           })
      .def("polygons_array",
           [](py::object self) {
             return projectedView(self.cast<const GeometryPayloadBatch&>().polygons,
                                  {FIELD(P, header_index), FIELD(P, layer), FIELD(P, point_offset), FIELD(P, point_count), FIELD(P, flags),
                                   FIELD(P, mask), FIELD(P, spacing), FIELD(P, design_rule_width)});
           })
      .def("polygon_points_array",
           [](py::object self) {
             const auto& points = self.cast<const GeometryPayloadBatch&>().polygon_points;
             return pointView(points, self);
           })
      .def("points_array",
           [](py::object self) {
             return projectedView(self.cast<const GeometryPayloadBatch&>().points,
                                  {FIELD(A, header_index), FIELD(A, layer), COORD(A, point, "x", x), COORD(A, point, "y", y),
                                   FIELD(A, flags), FIELD(A, extension), FIELD(A, mask), FIELD(A, style)});
           })
      .def("vias_array",
           [](py::object self) {
             return projectedView(
                 self.cast<const GeometryPayloadBatch&>().vias,
                 {FIELD(V, header_index), COORD(V, origin, "x", x), COORD(V, origin, "y", y), FIELD(V, tech_via), FIELD(V, design_via),
                  FIELD(V, orientation), FIELD(V, flags), FIELD(V, top_mask), FIELD(V, cut_mask), FIELD(V, bottom_mask), FIELD(V, rows),
                  FIELD(V, columns), FIELD(V, step_x), FIELD(V, step_y), FIELD(V, exit_layer)});
           })
      .def("route_attributes", [](const GeometryPayloadBatch& batch, uint32_t index) -> std::optional<GeometryPayloadRouteAttributes> {
        for (const auto& value : batch.segments)
          if (value.header_index == index)
            return value.attributes;
        for (const auto& value : batch.rectangles)
          if (value.header_index == index && value.route_attributes)
            return value.route_attributes;
        for (const auto& value : batch.polygons)
          if (value.header_index == index && value.route_attributes)
            return value.route_attributes;
        for (const auto& value : batch.points)
          if (value.header_index == index)
            return value.attributes;
        for (const auto& value : batch.vias)
          if (value.header_index == index)
            return value.route_attributes;
        return std::nullopt;
      });
  using View = python_interface::sdk::ServiceView<GeometryPayloadService>;
  using Database = python_interface::sdk::Database;
  py::class_<View>(module, "GeometryPayloadService")
      .def(py::init([](std::shared_ptr<Database> db) { return View{std::move(db)}; }))
      .def(
          "fetch_shapes",
          [](const View& service, const std::vector<uint64_t>& ids) {
            return std::make_shared<GeometryPayloadBatch>(service.native().fetchShapes(ids));
          },
          py::arg("ids"))
      .def(
          "query_geometry",
          [](const View& service, Rect box, const GeometryQueryFilter& filter) {
            return std::make_shared<GeometryPayloadBatch>(service.native().queryGeometry(box, filter));
          },
          py::arg("box"), py::arg("filter") = GeometryQueryFilter{});
#undef FIELD
#undef COORD
#undef BOUND
}

}  // namespace eccdb::viewer
