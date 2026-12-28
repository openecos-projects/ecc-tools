#include "GeometrySnapshotV2.h"

#include <algorithm>
#include <array>
#include <map>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "GeometryBuildDetail.h"
#include "GeometrySnapshotExporter.h"
#include "GeometryTransform.h"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbObs.h"
#include "IdbPins.h"
#include "IdbTerm.h"
#include "IdbThumbnail.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"

namespace ecc::geometry {
namespace {

using namespace build_detail;

void mark_layer(LayerId layer, uint64_t& low, uint64_t& high)
{
  if (layer < 64) {
    low |= uint64_t{1} << layer;
  } else if (layer < 128) {
    high |= uint64_t{1} << (layer - 64);
  }
}

uint8_t master_kind(idb::IdbCellMaster& master)
{
  if (master.is_block())
    return 1;
  if (master.is_core_filler() || master.is_pad_filler() || master.is_endcap() || master.is_cover())
    return 3;
  return master.is_pad() ? 2 : 0;
}

struct ViaEntry
{
  uint32_t id = 0;
  std::string name;
  std::unordered_map<std::string, NameId> overrides;
};

struct OverflowRect
{
  LayerId layer;
  Rect32 local;
  OwnerRef owner;
};

struct PinTemplate
{
  idb::IdbTerm* term = nullptr;
  std::vector<idb::IdbLayerShape*> layers;
};

struct MasterEntry
{
  uint32_t id = 0;
  NameId local_name = 0;
  std::vector<PinTemplate> pins;
  std::vector<OverflowRect> overflow;
};

// Maps are lookup-only. Table order comes exclusively from IDB lists, never from pointer values.
class InstancedBuilder
{
 public:
  InstancedBuilder(GeometryStore& store, InstancedSnapshotData& data) : _store(store), _data(data) {}

  void build(idb::IdbDesign& design, idb::IdbLayout& layout)
  {
    if (auto* nets = design.get_net_list()) {
      const auto count = nets->get_net_list().size();
      _data.via_instances.reserve(4 * count);
      _data.wires.reserve(8 * count);
    }
    const auto wire = [&](LayerId layer, Rect32 rect, const OwnerRef& owner, uint16_t flags) {
      if (owner.path2 > UINT16_MAX || owner.path3 || owner.name_id || owner.mask < 0 || owner.mask > UINT8_MAX)
        return false;
      _data.wires.push_back({owner.owner_id, owner.path0, owner.path1, static_cast<uint16_t>(owner.path2), layer, flags,
                             static_cast<uint8_t>(owner.type == OwnerType::kSpecialWireSegment), static_cast<uint8_t>(owner.mask),
                             normalize(rect)});
      return true;
    };
    rebuild_geometry(
        design, layout, _store, [&](idb::IdbVia* via, const OwnerRef& owner, uint16_t flags) { add_via(via, owner, flags); }, wire);

    // Include unused LEF masters too: adding the first filler of a type must not renumber templates.
    if (auto* masters = layout.get_cell_master_list()) {
      for (auto* master : masters->get_cell_master()) {
        if (master)
          intern_master(master);
      }
    }
    if (auto* list = design.get_instance_list()) {
      const auto& instances = list->get_instance_list();
      _data.instances.reserve(instances.size());
      for (uint32_t i = 0; i < instances.size(); ++i) {
        auto* instance = instances[i];
        if (!instance || !(instance->is_placed() || instance->is_fixed() || instance->is_cover()))
          continue;
        add_instance(*instance, i);
      }
    }

    // The last exception rectangle is now in the flat store. Allocate in final file order,
    // not traversal order, so new fillers cannot shift the IDs of routed metal or vias.
    const auto reserve_ids = [&](size_t count) -> ShapeId {
      if (!count)
        return 0;
      const auto base = _store.next_shape_id();
      _store.reserve_instanced_shape_ids(base + count - 1);
      return base;
    };
    _data.wire_base_shape_id = reserve_ids(_data.wires.size());
    _data.via_base_shape_id = reserve_ids(_data.via_instances.size());
    for (auto& instance : _data.instances) {
      instance.shape_id = _store.allocate_instanced_shape_id();
      if (instance.has_halo) {
        _store.allocate_instanced_shape_id();
        instance.halo_shape_id_off = 1;
      }
      instance.name_id = _store.add_local_name(design.get_instance_list()->get_instance_list()[instance.path0]->get_name());
    }
  }

 private:
  void add_via_master(idb::IdbVia& via, ViaEntry& entry)
  {
    auto* master = via.peek_instance();
    entry.name = master->get_name();
    entry.id = static_cast<uint32_t>(_data.via_geometries.size());
    ViaMasterGeomRecord record{};
    record.via_master_id = entry.id;
    record.local_name_id = _store.add_local_name(via_local_name(&via, true));
    record.rect_first = static_cast<uint32_t>(_data.via_rects.size());
    const auto append = [&](idb::IdbLayerShape* shape, uint8_t part) {
      if (!shape || !shape->get_layer())
        return;
      const LayerId layer = layer_id_from_idb(shape->get_layer());
      for (auto* rect : shape->get_rect_list()) {
        const Rect32 local = normalize(rect_from_idb(rect));
        if (!is_non_empty(local))
          continue;
        _data.via_rects.push_back({layer, part, 0, local});
        if (layer >= 128) {
          record.layer_mask_low = record.layer_mask_high = UINT64_MAX;
        } else {
          mark_layer(layer, record.layer_mask_low, record.layer_mask_high);
        }
        auto& box = record.local_bbox;
        if (record.rect_count++ == 0) {
          box = local;
        } else {
          box.lx = std::min(box.lx, local.lx);
          box.ly = std::min(box.ly, local.ly);
          box.hx = std::max(box.hx, local.hx);
          box.hy = std::max(box.hy, local.hy);
        }
      }
    };
    append(master->get_bottom_layer_shape(), 0);
    append(master->get_cut_layer_shape(), 1);
    append(master->get_top_layer_shape(), 2);
    _data.via_geometries.push_back(record);
  }

  void add_via(idb::IdbVia* via, const OwnerRef& owner, uint16_t flags)
  {
    if (!via || !via->peek_instance() || !via->get_coordinate())
      return;
    auto [it, inserted] = _vias.try_emplace(via->peek_instance());
    auto& entry = it->second;
    if (inserted)
      add_via_master(*via, entry);
    auto& record = _data.via_instances.emplace_back();
    record.owner_id = owner.owner_id;
    record.path0 = owner.path0;
    record.path1 = owner.path1;
    record.path2 = owner.path2;
    record.via_master_id = entry.id;
    const auto& name = via->get_name();
    if (!name.empty() && name != entry.name) {
      auto [custom, is_new] = entry.overrides.try_emplace(name);
      if (is_new)
        custom->second = _store.add_local_name(via_local_name(via));
      record.local_name_id = custom->second;
    }
    // Pin via coordinates have already been transformed by IDB. Apply only the via's own orientation.
    record.x = via->get_coordinate()->get_x();
    record.y = via->get_coordinate()->get_y();
    record.orient = v2_orient_from_idb(via->get_orient());
    const auto mask = via->get_mask();
    record.mask_bottom = static_cast<uint8_t>(mask.bottom);
    record.mask_cut = static_cast<uint8_t>(mask.cut);
    record.mask_top = static_cast<uint8_t>(mask.top);
    record.flags = flags;
  }

  void add_master_layer(MasterEntry& entry, MasterGeomRecord& record, idb::IdbLayerShape* shape, bool obs, NameId pin_name, uint32_t path1,
                        uint32_t layer_index)
  {
    if (!shape)
      return;
    const LayerId layer = layer_id_from_idb(shape->get_layer());
    const auto& rects = shape->get_rect_list();
    for (uint32_t i = 0; i < rects.size(); ++i) {
      const Rect32 local = normalize(rect_from_idb(rects[i]));
      if (!is_non_empty(local))
        continue;
      const uint32_t path2 = obs ? i : layer_index;
      const uint32_t path3 = obs ? 0 : i;
      if (layer >= 128)
        record.has_high_layers = 1;
      if (path1 > UINT16_MAX || path2 > UINT16_MAX || path3 > UINT16_MAX) {
        OwnerRef owner;
        owner.type = obs ? OwnerType::kObs : OwnerType::kInstancePinPortShape;
        owner.path1 = path1;
        owner.path2 = path2;
        owner.path3 = path3;
        owner.name_id = entry.local_name;
        entry.overflow.push_back({layer, local, owner});
        continue;
      }
      mark_layer(layer, record.layer_mask_low, record.layer_mask_high);
      _data.master_rects.push_back({layer, static_cast<uint8_t>(obs), 0, pin_name, local, static_cast<uint16_t>(path1),
                                    static_cast<uint16_t>(path2), static_cast<uint16_t>(path3), 0});
      ++record.rect_count;
    }
  }

  const MasterEntry& intern_master(idb::IdbCellMaster* master)
  {
    auto [it, inserted] = _masters.try_emplace(master);
    auto& entry = it->second;
    if (!inserted)
      return entry;
    entry.id = static_cast<uint32_t>(_data.master_geometries.size());
    entry.local_name = _store.add_local_name(master_local_name(master));
    auto& record = _data.master_geometries.emplace_back();
    record.master_id = entry.id;
    record.rect_first = static_cast<uint32_t>(_data.master_rects.size());
    if (!master)
      return entry;  // Keep placed, masterless objects addressable with an empty template.
    record.name_id = _store.add_local_name(master->get_name());
    record.origin_x = static_cast<int32_t>(master->get_origin_x());
    record.origin_y = static_cast<int32_t>(master->get_origin_y());
    record.width = static_cast<int32_t>(master->get_width());
    record.height = static_cast<int32_t>(master->get_height());
    record.master_kind = master_kind(*master);

    // Term rectangles are already master-local. The PORT boundary does not reset the layer-shape index.
    for (auto* term : master->get_term_list()) {
      const uint32_t pin_index = static_cast<uint32_t>(entry.pins.size());
      auto& pin = entry.pins.emplace_back();
      pin.term = term;
      if (!term)
        continue;
      const auto name = _store.add_local_name(term->get_name());
      for (auto* port : term->get_port_list()) {
        if (!port)
          continue;
        for (auto* shape : port->get_layer_shape()) {
          add_master_layer(entry, record, shape, false, name, pin_index, static_cast<uint32_t>(pin.layers.size()));
          pin.layers.push_back(shape);
        }
      }
    }
    record.pin_rect_count = record.rect_count;
    uint32_t obs_layer_index = 0;
    for (auto* obs : master->get_obs_list()) {
      if (!obs)
        continue;
      for (auto* layer : obs->get_obs_layer_list()) {
        add_master_layer(entry, record, layer ? layer->get_shape() : nullptr, true, 0, obs_layer_index++, 0);
      }
    }
    return entry;
  }

  Rect32 place(Rect32 local, const InstanceRecord& instance) const
  {
    const auto& master = _data.master_geometries[instance.master_id];
    return transform_instance_rect(local, instance.x, instance.y, master.width, master.height, instance.orient);
  }

  void emit_overflow(idb::IdbInstance& source, const InstanceRecord& instance, const MasterEntry& entry)
  {
    for (const auto& rect : entry.overflow) {
      auto owner = rect.owner;
      owner.path0 = instance.path0;
      if (owner.type == OwnerType::kObs) {
        owner.owner_id = instance.owner_id;
        _store.add_owner_name(owner.type, owner.owner_id, source.get_name());
      } else {
        auto* pins = source.get_pin_list();
        auto* pin = pins && owner.path1 < pins->get_pin_list().size() ? pins->get_pin_list()[owner.path1] : nullptr;
        owner.owner_id = pin ? pin_owner_id_from_path(pin, owner.path0, owner.path1) : (OwnerId{owner.path0} << 32U) | owner.path1;
        _store.add_owner_name(owner.type, owner.owner_id, entry.pins[owner.path1].term->get_name());
      }
      _store.add_rect(rect.layer, place(rect.local, instance), owner);
    }
  }

  bool matches_layer(idb::IdbLayerShape* world, idb::IdbLayerShape* local, const InstanceRecord& instance) const
  {
    if (!world || !local || world->get_layer() != local->get_layer())
      return false;
    const auto& boxes = world->get_rect_list();
    const auto& rects = local->get_rect_list();
    if (boxes.size() != rects.size())
      return false;
    // Equal counts alone do not rule out a dynamically replaced rectangle.
    for (size_t i = 0; i < boxes.size(); ++i) {
      if (!rects[i] || !boxes[i])
        return false;
      const auto expected = place(rect_from_idb(rects[i]), instance);
      const auto actual = normalize(rect_from_idb(boxes[i]));
      if (actual.lx != expected.lx || actual.ly != expected.ly || actual.hx != expected.hx || actual.hy != expected.hy)
        return false;
    }
    return true;
  }

  void emit_extra_boxes(idb::IdbPin& pin, uint32_t pin_index, const InstanceRecord& instance, const MasterEntry& entry)
  {
    // Only exception detection reads the placed boxes. Never feed them into the local template.
    const auto& boxes = pin.get_port_box_list();
    if (boxes.empty())
      return;
    const PinTemplate* expected = pin_index < entry.pins.size() ? &entry.pins[pin_index] : nullptr;
    if (!expected || !pin.get_term() || expected->term != pin.get_term()) {
      const auto it = std::find_if(entry.pins.begin(), entry.pins.end(), [&](const auto& p) {
        return p.term && (p.term == pin.get_term() || p.term->get_name() == pin.get_pin_name());
      });
      expected = it == entry.pins.end() ? nullptr : &*it;
    }
    if (expected && boxes.size() == expected->layers.size()
        && std::equal(boxes.begin(), boxes.end(), expected->layers.begin(),
                      [&](auto* world, auto* local) { return matches_layer(world, local, instance); })) {
      return;
    }

    // A dynamic PORT can be inserted anywhere. Subtract the term as a multiset, including
    // overflow paths, to retain only the additional world rectangles with their original paths.
    const auto key = [](LayerId layer, Rect32 r) { return std::array<int32_t, 5>{layer, r.lx, r.ly, r.hx, r.hy}; };
    std::map<std::array<int32_t, 5>, size_t> remaining;
    if (expected) {
      for (auto* shape : expected->layers) {
        if (!shape)
          continue;
        const auto layer = layer_id_from_idb(shape->get_layer());
        for (auto* rect : shape->get_rect_list()) {
          if (rect)
            ++remaining[key(layer, place(rect_from_idb(rect), instance))];
        }
      }
    }
    OwnerRef owner;
    owner.type = OwnerType::kInstancePinPortShape;
    owner.owner_id = pin_owner_id_from_path(&pin, instance.path0, pin_index);
    owner.path0 = instance.path0;
    owner.path1 = pin_index;
    owner.name_id = instance.local_name_id;
    for (owner.path2 = 0; owner.path2 < boxes.size(); ++owner.path2) {
      auto* box = boxes[owner.path2];
      if (!box)
        continue;
      const auto layer = layer_id_from_idb(box->get_layer());
      const auto& rects = box->get_rect_list();
      for (owner.path3 = 0; owner.path3 < rects.size(); ++owner.path3) {
        const Rect32 world = normalize(rect_from_idb(rects[owner.path3]));
        if (!is_non_empty(world))
          continue;
        auto found = remaining.find(key(layer, world));
        if (found != remaining.end() && found->second) {
          --found->second;
          continue;
        }
        _store.add_owner_name(owner.type, owner.owner_id, pin.get_pin_name());
        _store.add_rect(layer, world, owner);
      }
    }
  }

  void add_instance(idb::IdbInstance& source, uint32_t index)
  {
    auto* master = source.get_cell_master();
    const auto& entry = intern_master(master);
    auto& record = _data.instances.emplace_back();
    record.owner_id = source.get_id() ? source.get_id() : index;
    record.path0 = index;
    record.master_id = entry.id;
    record.local_name_id = entry.local_name;
    if (auto* position = source.get_coordinate()) {
      record.x = position->get_x();
      record.y = position->get_y();
    }
    record.orient = v2_orient_from_idb(source.get_orient());
    record.flags = static_cast<uint16_t>(source.get_status());
    record.bbox = normalize(rect_from_idb(source.get_bounding_box()));
    if (auto* halo = source.get_halo()) {
      record.has_halo = 1;
      auto box = rect_from_idb(halo->get_bounding_box());
      if (master && master->is_block()) {
        box = record.bbox;
        box.lx -= halo->get_extend_lef();
        box.ly -= halo->get_extend_bottom();
        box.hx += halo->get_extend_right();
        box.hy += halo->get_extend_top();
      }
      record.halo_bbox = normalize(box);
    }
    emit_overflow(source, record, entry);
    if (!source.get_pin_list())
      return;
    const auto& pins = source.get_pin_list()->get_pin_list();
    for (uint32_t i = 0; i < pins.size(); ++i) {
      auto* pin = pins[i];
      if (!pin)
        continue;
      emit_extra_boxes(*pin, i, record, entry);
      if (pin->get_via_list().empty())
        continue;
      OwnerRef owner;
      owner.type = OwnerType::kVia;
      owner.owner_id = make_derived_owner_id(OwnerType::kInstancePinPortShape, pin_owner_id_from_path(pin, index, i));
      owner.path0 = index;
      owner.path1 = i;
      _store.add_owner_name(owner.type, owner.owner_id, pin->get_pin_name());
      for (auto* via : pin->get_via_list()) {
        add_via(via, owner, 0);
        ++owner.path2;
      }
    }
  }

  GeometryStore& _store;
  InstancedSnapshotData& _data;
  std::unordered_map<idb::IdbViaMaster*, ViaEntry> _vias;
  std::unordered_map<idb::IdbCellMaster*, MasterEntry> _masters;
};

}  // namespace

InstancedSnapshotData build_geometry_snapshot_v2(idb::IdbDesign& design, idb::IdbLayout& layout, GeometryStore& store)
{
  InstancedSnapshotData data;
  InstancedBuilder(store, data).build(design, layout);
  return data;
}

SnapshotWriteResult export_geometry_snapshot_v2(idb::IdbDesign& design, idb::IdbLayout& layout, const std::filesystem::path& output_dir,
                                                std::optional<GeometryDrcDistribution> drc, const std::filesystem::path& thumbnail_path,
                                                std::optional<ClockTreeCollectOptions> clock_tree_options,
                                                std::optional<ClockTreeSnapshot> clock_tree_snapshot)
{
  if (output_dir.empty())
    return {};
  GeometryStore store(GeometryStoreOptions{.bulk_export = true});
  auto options = collect_snapshot_options(design, layout, output_dir);
  options.instanced = build_geometry_snapshot_v2(design, layout, store);
  options.drc = std::move(drc);
  if (clock_tree_snapshot) {
    options.clock_tree = std::move(clock_tree_snapshot);
  } else if (clock_tree_options) {
    options.clock_tree = collect_clock_tree_snapshot(design, layout, store, *clock_tree_options,
                                                     std::span<const InstanceRecord>{options.instanced->instances});
  }
  auto result = GeometrySnapshotWriter{}.write(store, options);
  if (result.ok && !thumbnail_path.empty())
    render_idb_thumbnail_png(design, layout, thumbnail_path);
  return result;
}

}  // namespace ecc::geometry
