#include "layout_edit/LayoutEditModel.h"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>
#include <type_traits>
#include <unordered_set>

#include "GeometryBuilder.h"
#include "IdbDesign.h"
#include "IdbViaMaster.h"
#include "layout_edit/LayoutEditGeometry.h"

namespace ecc::geometry {
namespace {
using namespace idb;
using Point = std::array<int, 2>;
using Box = std::array<int, 4>;
using OwnerPath = std::tuple<OwnerType, OwnerId, size_t, size_t, size_t>;
struct IdMap
{
  std::map<OwnerPath, std::vector<uint64_t>> paths;
  const GeometryStore* live = nullptr;
  std::map<LayerId, std::string> layers;
  std::map<std::pair<OwnerType, OwnerId>, std::string> nets;
};

Point point(IdbCoordinate<int32_t>* p)
{
  return {p->get_x(), p->get_y()};
}

Box box(const IdbRect& rect)
{
  return {rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y()};
}

IdMap load_ids(IdbDesign& design, const GeometryStore* live)
{
  IdMap ids;
  GeometryStore snapshot;
  if (!live) {
    GeometryBuilder{}.rebuild_from_design(design, *design.get_layout(), snapshot);
  } else {
    ids.live = live;
    for (const auto& layer : GeometryBuilder{}.collect_layer_metadata(*design.get_layout())) {
      ids.layers.emplace(layer.layer_id, layer.name);
    }
    for (const auto& name : live->name_records()) {
      if (name.owner_type == OwnerType::kNetWireSegment || name.owner_type == OwnerType::kSpecialWireSegment
          || name.owner_type == OwnerType::kVia) {
        auto bytes = live->name_payloads().subspan(name.name_offset, name.name_size);
        ids.nets[{name.owner_type, name.owner_id}] = std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      }
    }
  }
  const auto& store = live ? *live : snapshot;
  for (const auto& record : store.records()) {
    if (record.state != ShapeState::kAlive)
      continue;
    const auto& o = store.owners()[record.owner_index];
    if (o.type == OwnerType::kNetWireSegment || o.type == OwnerType::kSpecialWireSegment || o.type == OwnerType::kVia) {
      ids.paths[{o.type, o.owner_id, o.path0, o.path1, o.path2}].push_back(record.id);
    }
  }
  return ids;
}

void set_ids(EditShape& shape, const IdMap& ids, OwnerPath path)
{
  auto it = ids.paths.find(path);
  if (it == ids.paths.end())
    return;
  if (!ids.live) {
    shape.ids = it->second;
    return;
  }
  // Session snapshots can outlive a mutation. Positional paths are safe
  // only while their owner name, layer and physical footprint still agree.
  auto net = ids.nets.find({std::get<0>(path), std::get<1>(path)});
  if (net == ids.nets.end() || net->second != shape.net)
    return;
  auto boxes = shape_boxes(shape);
  std::sort(boxes.begin(), boxes.end());
  for (auto id : it->second) {
    const auto* record = ids.live->find_shape(id);
    auto layer = ids.layers.find(record->layer_id);
    if (layer == ids.layers.end())
      continue;
    const auto& b = record->bbox;
    if (std::binary_search(boxes.begin(), boxes.end(), std::make_pair(layer->second, Box{b.lx, b.ly, b.hx, b.hy})))
      shape.ids.push_back(id);
  }
}

void load_rect(EditShape& shape, Box r)
{
  // Legacy rectangular metal becomes an equivalent flush-ended centerline.
  const auto dx = int64_t(r[2]) - r[0];
  const auto dy = int64_t(r[3]) - r[1];
  const bool horizontal = dx >= dy;
  shape.width = static_cast<int>(horizontal ? dy : dx);
  shape.a = {r[0], r[1]};
  shape.b = {r[2], r[3]};
  const int axis = horizontal ? 1 : 0;
  shape.a[axis] += shape.width / 2;
  shape.b[axis] = shape.a[axis];
  shape.ext_a = shape.ext_b = 0;
  shape.original_bbox = r;
}

template <class Net>
void load_net(Net& net, OwnerId owner, std::vector<EditShape>& shapes, const IdMap& ids)
{
  constexpr bool pdn = std::is_same_v<Net, IdbSpecialNet>;
  constexpr auto type = pdn ? OwnerType::kSpecialWireSegment : OwnerType::kNetWireSegment;
  const OwnerId via_owner = (static_cast<OwnerId>(type) << 56U) | (owner & 0x00ffffffffffffffULL);
  const auto& wires = net.get_wire_list()->get_wire_list();
  for (size_t wi = 0; wi < wires.size(); ++wi) {
    auto* wire = wires[wi];
    if (!wire)
      continue;
    const auto& segments = wire->get_segment_list();
    for (size_t si = 0; si < segments.size(); ++si) {
      auto* seg = segments[si];
      if (!seg)
        continue;
      EditShape base;
      base.net = net.get_net_name();
      base.pdn = pdn;
      base.use = net.get_connect_type();
      base.layer = dynamic_cast<IdbLayerRouting*>(seg->get_layer());
      base.width = base.layer ? base.layer->get_width() : 0;
      if constexpr (pdn) {
        base.use = std::string_view(special_net_kind(net)) == "ground" ? IdbConnectType::kGround : IdbConnectType::kPower;
        base.special_wire = wire;
        base.special_segment = seg;
        base.kind = seg->get_shape_type();
        base.status = wire->get_wire_state();
        if (seg->get_route_width() > 0)
          base.width = seg->get_route_width();
      } else {
        base.regular_wire = wire;
        base.regular_segment = seg;
        base.status = wire->get_wire_statement();
      }

      if (base.layer && seg->is_rect() && seg->get_delta_rect()) {
        EditShape metal = base;
        if constexpr (pdn) {
          load_rect(metal, box(*seg->get_delta_rect()));
        } else {
          load_rect(metal, box(seg->get_segment_rect()));
        }
        set_ids(metal, ids, {type, owner, wi, si, 0});
        shapes.push_back(std::move(metal));
      } else if (base.layer) {
        const auto& pts = seg->get_point_list();
        for (size_t i = 1; i < pts.size(); ++i) {
          if (!pts[i - 1] || !pts[i])
            continue;
          EditShape metal = base;
          metal.a = point(pts[i - 1]);
          metal.b = point(pts[i]);
          metal.ext_a = seg->get_point_ext(pts[i - 1]);
          metal.ext_b = seg->get_point_ext(pts[i]);
          if constexpr (!pdn) {
            metal.virtual_a = seg->is_virtual(pts[i - 1]);
            metal.virtual_b = seg->is_virtual(pts[i]);
          }
          if (i == 1) {
            if constexpr (pdn) {
              if (auto* bounds = seg->get_bounding_box(); !seg->is_via() && bounds && bounds->get_width() > 0 && bounds->get_height() > 0)
                metal.original_bbox = box(*bounds);
            } else {
              metal.original_bbox = box(seg->get_wire_rect());
            }
            set_ids(metal, ids, {type, owner, wi, si, 0});
          }
          shapes.push_back(std::move(metal));
        }
      }

      auto load_via = [&](IdbVia* via, size_t vi) {
        if (!via || !via->peek_instance())
          return;
        EditShape cut = base;
        cut.master = via;
        cut.a = point(via->get_coordinate());
        if (!cut.layer) {
          auto* bottom = via->peek_instance()->get_bottom_layer_shape();
          cut.layer = bottom ? dynamic_cast<IdbLayerRouting*>(bottom->get_layer()) : nullptr;
        }
        if (!cut.layer)
          return;
        set_ids(cut, ids, {OwnerType::kVia, via_owner, wi, si, vi});
        shapes.push_back(std::move(cut));
      };
      if constexpr (pdn) {
        load_via(seg->get_via(), 0);
      } else {
        auto& vias = seg->get_via_list();
        for (size_t i = 0; i < vias.size(); ++i)
          load_via(vias[i], i);
      }
    }
  }
}

template <class Segment>
void add_point(Segment* seg, Point p, std::optional<int> ext, bool is_virtual)
{
  if (ext) {
    seg->add_flush_point(p[0], p[1], *ext);
    return;
  }
  if constexpr (std::is_same_v<Segment, IdbRegularWireSegment>) {
    if (is_virtual) {
      seg->add_virtual_point(p[0], p[1]);
      return;
    }
  }
  seg->add_point(p[0], p[1]);
}

// Reuse the existing via object when an original segment is being split. An
// instance can own its master, so cloning it then deleting it could dangle.
IdbVia* take_via(EditShape& shape)
{
  auto* via = shape.master;
  if (shape.special_segment) {
    via = shape.special_segment->release_via();
  } else if (shape.regular_segment) {
    std::erase(shape.regular_segment->get_via_list(), via);
  } else {
    via = via->clone();
  }
  via->set_coordinate(shape.a[0], shape.a[1]);
  return via;
}

template <class Wire>
void materialize(EditShape& shape, Wire* wire)
{
  constexpr bool pdn = std::is_same_v<Wire, IdbSpecialWire>;
  wire->set_wire_state(shape.status);
  auto* seg = wire->add_segment();
  seg->set_layer(shape.layer);
  bool manual = shape.dirty;
  if constexpr (pdn) {
    if (shape.special_segment) {
      seg->set_style(shape.special_segment->get_style());
      manual |= shape.special_segment->is_manual_edit();
      wire->set_shield_name(shape.special_wire->get_shiled_name());
    }
    seg->set_route_width(shape.master ? 0 : shape.width);
    seg->set_shape_type(shape.dirty && !shape.master && shape.kind == IdbWireShapeType::kNone ? IdbWireShapeType::kStripe : shape.kind);
  } else {
    if (shape.regular_segment) {
      manual |= shape.regular_segment->is_manual_edit();
      wire->set_shield_name(shape.regular_wire->get_shiled_name());
    }
    seg->set_layer_name(shape.layer->get_name());
  }
  seg->set_manual_edit(manual);
  if (shape.master) {
    seg->set_is_via(true);
    seg->set_via(take_via(shape));
    seg->add_point(shape.a[0], shape.a[1]);
  } else if constexpr (!pdn) {
    if (shape.regular_segment && shape.regular_segment->is_rect()) {
      const bool horizontal = shape.a[1] == shape.b[1];
      const int low = shape.width / 2;
      const int high = shape.width - low;
      const int x = std::min(shape.a[0], shape.b[0]);
      const int y = std::min(shape.a[1], shape.b[1]);
      seg->add_point(x, y);
      seg->set_is_rect(true);
      seg->set_delta_rect(horizontal ? 0 : -low, horizontal ? -low : 0, horizontal ? std::max(shape.a[0], shape.b[0]) - x : high,
                          horizontal ? high : std::max(shape.a[1], shape.b[1]) - y);
    } else {
      add_point(seg, shape.a, shape.ext_a, shape.virtual_a);
      add_point(seg, shape.b, shape.ext_b, shape.virtual_b);
    }
  } else {
    add_point(seg, shape.a, shape.ext_a, false);
    add_point(seg, shape.b, shape.ext_b, false);
  }
  if constexpr (pdn)
    seg->set_bounding_box();
}

template <class Wire, class Segment>
void retire_segment(Wire* wire, Segment* seg)
{
  auto& segments = wire->get_segment_list();
  std::erase(segments, seg);
  delete seg;
  if (!segments.empty())
    segments.front()->set_layer_status(false);
}
}  // namespace

std::vector<EditShape> load_edit_shapes(idb::IdbDesign& design, bool include_shape_ids, const GeometryStore* live_store)
{
  auto ids = include_shape_ids ? load_ids(design, live_store) : IdMap{};
  std::vector<EditShape> shapes;
  auto& nets = design.get_net_list()->get_net_list();
  for (size_t i = 0; i < nets.size(); ++i) {
    if (nets[i])
      load_net(*nets[i], nets[i]->get_id() ? nets[i]->get_id() : i, shapes, ids);
  }
  auto& special = design.get_special_net_list()->get_net_list();
  for (size_t i = 0; i < special.size(); ++i) {
    if (special[i])
      load_net(*special[i], i, shapes, ids);
  }
  return shapes;
}

void commit_edit_shapes(idb::IdbDesign& design, std::vector<EditShape>& shapes)
{
  std::unordered_set<void*> changed;
  bool edit_pdn = false;
  for (const auto& shape : shapes) {
    if (!shape.dirty && !shape.removed)
      continue;
    if (shape.regular_segment)
      changed.insert(shape.regular_segment);
    if (shape.special_segment)
      changed.insert(shape.special_segment);
    edit_pdn |= shape.pdn;
  }

  // A newly separated component can have its own routing statement. Only
  // replace originals after all surviving components have been materialized.
  std::set<std::pair<IdbRegularWire*, IdbRegularWireSegment*>> regular_segments;
  std::set<std::pair<IdbSpecialWire*, IdbSpecialWireSegment*>> special_segments;
  std::set<std::pair<IdbNet*, IdbRegularWire*>> regular_wires;
  std::set<std::pair<IdbSpecialNet*, IdbSpecialWire*>> special_wires;
  for (auto& shape : shapes) {
    if (!shape.dirty && !shape.removed && !changed.contains(shape.regular_segment) && !changed.contains(shape.special_segment))
      continue;
    if (shape.pdn) {
      auto* net = design.createOrFindSpecialNet(shape.net, shape.dirty ? shape.use : IdbConnectType::kNone);
      if (!shape.removed)
        materialize(shape, net->get_wire_list()->add_wire());
      if (shape.special_segment) {
        special_segments.emplace(shape.special_wire, shape.special_segment);
        special_wires.emplace(net, shape.special_wire);
      }
    } else {
      auto* net = design.createOrFindNet(shape.net, shape.dirty ? shape.use : IdbConnectType::kNone);
      if (!shape.removed)
        materialize(shape, net->get_wire_list()->add_wire());
      if (shape.regular_segment) {
        regular_segments.emplace(shape.regular_wire, shape.regular_segment);
        regular_wires.emplace(net, shape.regular_wire);
      }
    }
  }
  for (auto [wire, seg] : regular_segments)
    retire_segment(wire, seg);
  for (auto [wire, seg] : special_segments)
    retire_segment(wire, seg);
  auto retire_empty = [](const auto& wires) {
    for (auto [net, wire] : wires) {
      if (!wire->get_segment_list().empty())
        continue;
      std::erase(net->get_wire_list()->get_wire_list(), wire);
      delete wire;
    }
  };
  retire_empty(regular_wires);
  retire_empty(special_wires);
  auto* pdn = design.get_special_net_list();
  if (edit_pdn && pdn->get_segment_array_num() != 0)
    pdn->initEdge(design.get_layout()->get_layers());
}
}  // namespace ecc::geometry
