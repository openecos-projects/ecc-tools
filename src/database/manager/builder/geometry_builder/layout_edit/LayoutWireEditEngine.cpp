#include "layout_edit/LayoutWireEditEngine.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

#include "GeometryBuilder.h"
#include "IdbDesign.h"
#include "IdbViaMaster.h"
#include "json.hpp"
#include "layout_edit/LayoutEditGeometry.h"
#include "layout_edit/LayoutEditModel.h"
#include "layout_edit/LayoutEditVias.h"

namespace ecc::geometry {
namespace {
using namespace idb;
using Json = nlohmann::json;
using Point = std::array<int, 2>;

void require(bool condition, const char* code)
{
  if (!condition)
    throw std::runtime_error(code);
}

int checked(double x)
{
  require(std::isfinite(x) && x >= std::numeric_limits<int>::min() && x <= std::numeric_limits<int>::max(), "coordinate_overflow");
  return static_cast<int>(x);
}

std::string name(const Json& obj, const char* key)
{
  auto s = obj.at(key).get<std::string>();
  require(!s.empty(), "empty_name");
  return s;
}

IdbWiringStatement wire_status(const std::string& s)
{
  if (s == "fixed")
    return IdbWiringStatement::kFixed;
  if (s == "cover")
    return IdbWiringStatement::kCover;
  if (s == "routed")
    return IdbWiringStatement::kRouted;
  throw std::runtime_error("invalid_status");
}

IdbWireShapeType shape_kind(const std::string& s)
{
  using K = IdbWireShapeType;
  static const std::map<std::string, K> kinds{{"ring", K::kRing},         {"padring", K::kPadRing},     {"blockring", K::kBlockRing},
                                              {"stripe", K::kStripe},     {"followpin", K::kFollowPin}, {"iowire", K::kIoWire},
                                              {"corewire", K::kCoreWire}, {"blockwire", K::kBlockWire}, {"blockagewire", K::kBlockageWire},
                                              {"fillwire", K::kFillWire}};
  auto i = kinds.find(s);
  require(i != kinds.end(), "invalid_shape");
  return i->second;
}

struct Units
{
  bool microns;
  int dbu;
  int grid;
  bool snap;
  int scalar(const Json& x) const
  {
    require(x.is_number() && (microns || x.is_number_integer()), "invalid_coordinate");
    return checked(std::round(x.get<double>() * (microns ? dbu : 1)));
  }
  int snapped(double x) const { return checked(snap ? std::round(x / grid) * grid : x); }
  Point point(const Json& p) const
  {
    require(p.is_array() && p.size() == 2, "invalid_point");
    return {snapped(scalar(p[0])), snapped(scalar(p[1]))};
  }
  void translate(Point& p, const Json& op) const
  {
    p[0] = snapped(double(p[0]) + scalar(op.at("dx")));
    p[1] = snapped(double(p[1]) + scalar(op.at("dy")));
  }
  EditBox box(const Json& b) const
  {
    require(b.is_array() && b.size() == 4, "invalid_bbox");
    EditBox box{scalar(b[0]), scalar(b[1]), scalar(b[2]), scalar(b[3])};
    require(box[0] <= box[2] && box[1] <= box[3], "invalid_bbox");
    return box;
  }
};

int count(const Json& op, const char* key)
{
  if (!op.contains(key))
    return 1;
  const auto& n = op.at(key);
  require(n.is_number_integer() && n.get<double>() >= 1 && n.get<double>() <= INT32_MAX, "invalid_via_array");
  return n.get<int>();
}

struct Patch
{
  IdbDesign& design;
  Units units;
  std::vector<EditShape> shapes;
  IdbVias staged;
  std::map<std::pair<bool, std::string>, IdbConnectType> uses;
  std::set<std::pair<bool, std::string>> modified;
  std::set<size_t> check_geometry;
  Json& report;
  bool strict_ids;

  EditShape addition(const Json& op, bool pdn)
  {
    EditShape s{};
    s.dirty = true;
    s.pdn = pdn;
    s.net = name(op, "net");
    s.status = wire_status(op.value("status", "fixed"));
    auto key = std::make_pair(pdn, s.net);
    auto use = uses.find(key);
    if (use != uses.end())
      s.use = use->second;
    else if (pdn) {
      auto* existing = design.get_special_net_list()->find_net(s.net);
      auto lower = s.net;
      std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
      bool ground = existing ? std::string(special_net_kind(*existing)) == "ground"
                             : lower.find("vss") != std::string::npos || lower.find("gnd") != std::string::npos;
      s.use = ground ? IdbConnectType::kGround : IdbConnectType::kPower;
    } else {
      auto* existing = design.get_net_list()->find_net(s.net);
      s.use = existing ? existing->get_connect_type() : IdbConnectType::kSignal;
    }
    if (op.contains("net_use")) {
      auto u = name(op, "net_use");
      if (pdn && u == "power")
        s.use = IdbConnectType::kPower;
      else if (pdn && u == "ground")
        s.use = IdbConnectType::kGround;
      else if (!pdn && u == "signal")
        s.use = IdbConnectType::kSignal;
      else if (!pdn && u == "clock")
        s.use = IdbConnectType::kClock;
      else
        throw std::runtime_error("invalid_net_use");
    }
    uses[key] = s.use;
    return s;
  }

  size_t resolve(const Json& t, bool pdn, std::optional<bool> via)
  {
    require(t.is_object(), "invalid_target");
    auto net = t.value("net", std::string{});
    auto eligible = [&](const EditShape& s) {
      return !s.removed && s.pdn == pdn && (!via || *via == (s.master != nullptr)) && (net.empty() || net == s.net);
    };
    std::optional<size_t> by_id;
    if (t.contains("shape_id")) {
      require(t["shape_id"].is_number_unsigned(), "invalid_shape_id");
      auto id = t["shape_id"].get<uint64_t>();
      for (size_t i = 0; i < shapes.size(); ++i) {
        const auto& s = shapes[i];
        if (eligible(s) && std::find(s.ids.begin(), s.ids.end(), id) != s.ids.end()) {
          if (!t.contains("bbox"))
            return i;
          by_id = i;
          break;
        }
      }
      // An instance, halo or pin via ID is not a routing selector. Never
      // silently replace an instanced ID miss with a different object on the net.
      require(by_id || !strict_ids, "target_not_found");
    }
    require(by_id || !net.empty(), "target_not_found");
    auto layer = t.value("layer", std::string{});
    std::optional<EditBox> bbox;
    if (t.contains("bbox"))
      bbox = units.box(t["bbox"]);
    auto distance = [&](const EditBox& box) -> int64_t {
      if (!bbox)
        return 0;
      int64_t sum = 0;
      for (size_t j = 0; j < box.size(); ++j) {
        const auto delta = std::abs(int64_t((*bbox)[j]) - box[j]);
        if (delta > units.grid)
          return INT64_MAX;
        sum += delta;
      }
      return sum;
    };
    size_t best = shapes.size();
    int64_t score = INT64_MAX;
    bool ambiguous = false;
    const size_t end = by_id ? *by_id + 1 : shapes.size();
    for (size_t i = by_id.value_or(0); i < end; ++i) {
      if (!eligible(shapes[i]))
        continue;
      int64_t nearest = INT64_MAX;
      bool layer_matched = false;
      std::optional<EditBox> world_bbox;
      for (const auto& [l, b] : shape_boxes(shapes[i])) {
        // A via ID covers all transformed rectangles, even when the selector names just one layer.
        if (by_id && shapes[i].master && b[0] < b[2] && b[1] < b[3]) {
          if (!world_bbox)
            world_bbox = b;
          else {
            auto& box = *world_bbox;
            box[0] = std::min(box[0], b[0]);
            box[1] = std::min(box[1], b[1]);
            box[2] = std::max(box[2], b[2]);
            box[3] = std::max(box[3], b[3]);
          }
        }
        if (!layer.empty() && layer != l)
          continue;
        layer_matched = true;
        nearest = std::min(nearest, distance(b));
      }
      if (layer_matched && world_bbox)
        nearest = std::min(nearest, distance(*world_bbox));
      if (nearest == INT64_MAX)
        continue;
      if (nearest < score) {
        best = i;
        score = nearest;
        ambiguous = false;
      } else if (nearest == score)
        ambiguous = true;
    }
    require(best != shapes.size(), "target_not_found");
    require(!ambiguous, "target_ambiguous");
    return best;
  }

  void width(EditShape& s, int w)
  {
    if (!s.uses_special_wire()) {
      const int expected = s.regular_segment ? s.regular_segment->get_effective_width() : s.layer->get_width();
      require(w == expected, "regular_wire_custom_width_unsupported");
    }
    require(w > 0 && (!s.uses_special_wire() || w >= s.layer->get_min_width()), "width_below_minimum");
    s.width = w;
  }

  void validate_wire(const EditShape& s) { require(s.a != s.b && (s.a[0] == s.b[0] || s.a[1] == s.b[1]), "non_orthogonal_segment"); }

  void resize_box(EditShape& s, const EditBox& b, bool explicit_width)
  {
    int axis = s.a[1] == s.b[1] ? 0 : 1;
    int cross = 1 - axis;
    int w = checked(double(b[cross + 2]) - b[cross]);
    if (explicit_width)
      require(s.width == w, "bbox_width_mismatch");
    width(s, w);
    bool ascending = s.a[axis] < s.b[axis];
    auto& low = ascending ? s.a : s.b;
    auto& high = ascending ? s.b : s.a;
    int ext = s.default_extension();
    low[axis] = units.snapped(double(b[axis]) + (ascending ? s.ext_a : s.ext_b).value_or(ext));
    high[axis] = units.snapped(double(b[axis + 2]) - (ascending ? s.ext_b : s.ext_a).value_or(ext));
    require(low[axis] < high[axis], "invalid_bbox");
    low[cross] = high[cross] = units.snapped(double(b[cross]) + w / 2);
  }

  void run(const Json& op, Json& result)
  {
    auto type = name(op, "op");
    auto domain = name(op, "domain");
    require(domain == "net" || domain == "pdn", "invalid_domain");
    bool pdn = domain == "pdn";
    static const std::map<std::string, std::string> counters{
        {"add_wire", "wires_added"}, {"move_wire", "wires_moved"}, {"resize_wire", "wires_resized"}, {"remove_wire", "wires_removed"},
        {"add_via", "vias_added"},   {"move_via", "vias_moved"},   {"remove_via", "vias_removed"},   {"set_status", "status_changed"}};
    auto counter = counters.find(type);
    require(counter != counters.end(), "invalid_operation");
    std::vector<size_t> changed;
    if (type == "add_wire") {
      auto s = addition(op, pdn);
      s.layer = dynamic_cast<IdbLayerRouting*>(design.get_layout()->get_layers()->find_layer(name(op, "layer")));
      require(s.layer, "invalid_routing_layer");
      width(s, op.contains("width") ? units.scalar(op["width"]) : s.layer->get_width());
      require(pdn || !op.contains("shape"), "invalid_shape");
      s.kind = pdn ? shape_kind(op.value("shape", "stripe")) : IdbWireShapeType::kNone;
      const auto& points = op.at("points");
      require(points.is_array() && points.size() >= 2, "invalid_points");
      s.a = units.point(points[0]);
      for (size_t j = 1; j < points.size(); ++j) {
        s.b = units.point(points[j]);
        validate_wire(s);
        changed.push_back(shapes.size());
        shapes.push_back(s);
        s.a = s.b;
      }
    } else if (type == "add_via") {
      auto s = addition(op, pdn);
      s.a = units.point(op.at("at"));
      auto masters = resolve_edit_vias(design, staged, op.value("via_master", ""), op.value("from_layer", ""), op.value("to_layer", ""),
                                       count(op, "rows"), count(op, "cols"));
      require(!masters.empty(), "via_master_not_found");
      for (auto* master : masters) {
        s.master = master;
        s.layer = dynamic_cast<IdbLayerRouting*>(master->get_instance()->get_bottom_layer_shape()->get_layer());
        require(s.layer, "invalid_routing_layer");
        changed.push_back(shapes.size());
        shapes.push_back(s);
      }
    } else {
      std::optional<bool> via;
      if (type != "set_status")
        via = type.ends_with("_via");
      size_t index = resolve(op.at("target"), pdn, via);
      auto& s = shapes[index];
      s.dirty = true;
      if (type.starts_with("remove"))
        s.removed = true;
      else if (type == "set_status")
        s.status = wire_status(name(op, "status"));
      else if (type == "move_via") {
        if (op.contains("at"))
          s.a = units.point(op["at"]);
        else
          units.translate(s.a, op);
      } else {
        if (op.contains("new_width"))
          width(s, units.scalar(op["new_width"]));
        if (op.contains("new_points")) {
          const auto& p = op["new_points"];
          require(p.is_array() && p.size() == 2, "invalid_points");
          s.a = units.point(p[0]);
          s.b = units.point(p[1]);
        } else if (type == "resize_wire" && op.contains("new_bbox"))
          resize_box(s, units.box(op["new_bbox"]), op.contains("new_width"));
        else if (type == "move_wire") {
          units.translate(s.a, op);
          units.translate(s.b, op);
        } else
          require(op.contains("new_width"), "missing_resize_geometry");
        validate_wire(s);
        width(s, s.width);
      }
      if (!s.removed && type != "set_status")
        s.status = wire_status(op.value("status", "fixed"));
      changed.push_back(index);
    }
    for (size_t i : changed) {
      auto& s = shapes[i];
      modified.emplace(s.pdn, s.net);
      if (s.removed || type == "set_status")
        continue;
      for (auto& [l, b] : shape_boxes(s))
        result["created_bboxes"].push_back(b);
      check_geometry.insert(i);
    }
    auto& n = report["summary"][counter->second];
    n = n.get<size_t>() + changed.size();
  }
};

Json zero_summary()
{
  return {{"wires_added", 0}, {"wires_moved", 0}, {"wires_resized", 0}, {"wires_removed", 0},
          {"vias_added", 0},  {"vias_moved", 0},  {"vias_removed", 0},  {"status_changed", 0}};
}
}  // namespace

std::string layout_edit_apply(idb::IdbDesign& design, const std::string& input, bool dry_run, bool snap_to_grid,
                              int geometry_schema_version)
{
  return layout_edit_apply(design, input, dry_run, snap_to_grid, nullptr, geometry_schema_version);
}

std::string layout_edit_apply(idb::IdbDesign& design, const std::string& input, bool dry_run, bool snap_to_grid, const GeometryStore* store,
                              int geometry_schema_version)
{
  auto arr = Json::array();
  Json out = {{"ok", false},        {"dry_run", dry_run},        {"applied_count", 0},   {"results", arr},
              {"diagnostics", arr}, {"summary", zero_summary()}, {"modified_nets", arr}, {"modified_special_nets", arr}};
  try {
    const Json patch = Json::parse(input);
    require(patch.is_object() && patch.contains("schema_version") && patch["schema_version"].is_number_integer()
                && patch["schema_version"] == 1,
            "invalid_schema_version");
    auto u = patch.value("units", "dbu");
    require(u == "um" || u == "dbu", "invalid_units");
    require(design.get_layout() && design.get_units(), "design_not_loaded");
    int dbu = design.get_units()->get_micron_dbu();
    if (u == "um")
      require(dbu > 0, "invalid_design_units");
    if (u == "dbu" && patch.contains("dbu_per_micron"))
      require(patch["dbu_per_micron"].is_number_integer() && patch["dbu_per_micron"] == dbu, "dbu_mismatch");
    const auto& ops = patch.at("ops");
    require(ops.is_array(), "invalid_ops");
    bool ids
        = std::any_of(ops.begin(), ops.end(), [](const auto& op) { return op.contains("target") && op["target"].contains("shape_id"); });
    Patch plan{design,
               {u == "um", dbu, std::max(1, design.get_layout()->get_munufacture_grid()), snap_to_grid},
               load_edit_shapes(design, ids, store, geometry_schema_version),
               {},
               {},
               {},
               {},
               out,
               geometry_schema_version == 2};
    for (const auto& op : ops) {
      Json r = {{"index", out["results"].size()}, {"op", ""}, {"domain", ""}, {"status", "rejected"}, {"message", "invalid_operation"},
                {"created_bboxes", arr}};
      try {
        r["op"] = op.value("op", "");
        r["domain"] = op.value("domain", "");
        plan.run(op, r);
        r["status"] = dry_run ? "validated" : "applied";
        r["message"] = "ok";
      } catch (const std::exception& e) {
        r["message"] = e.what();
        out["results"].push_back(r);
        throw;
      }
      out["results"].push_back(r);
    }
    if (!plan.check_geometry.empty()) {
      auto pins = edit_pin_metal(design);
      for (size_t index : plan.check_geometry)
        append_edit_diagnostics(plan.shapes, index, out["diagnostics"], pins);
    }
    for (auto& s : plan.shapes) {
      auto use = plan.uses.find({s.pdn, s.net});
      if (s.dirty && use != plan.uses.end())
        s.use = use->second;
    }
    for (const auto& [pdn, net] : plan.modified)
      out[pdn ? "modified_special_nets" : "modified_nets"].push_back(net);
    if (!dry_run) {
      auto& staged = plan.staged.get_via_list();
      design.get_via_list()->get_via_list().reserve(design.get_via_list()->get_via_list().size() + staged.size());
      for (auto* via : staged)
        design.get_via_list()->add_via(via);
      staged.clear();
      commit_edit_shapes(design, plan.shapes);
    }
    out["ok"] = true;
    out["applied_count"] = ops.size();
  } catch (const std::exception& e) {
    const char* code = dynamic_cast<const Json::exception*>(&e) ? "invalid_patch" : e.what();
    out["diagnostics"].push_back(
        {{"severity", "error"}, {"code", code}, {"message", e.what()}, {"layer", ""}, {"net", ""}, {"other_net", ""}, {"bbox", arr}});
    for (auto& r : out["results"])
      if (r["status"] != "rejected")
        r["status"] = "validated";
    out["summary"] = zero_summary();
    out["modified_nets"] = out["modified_special_nets"] = arr;
  }
  return out.dump();
}
}  // namespace ecc::geometry
