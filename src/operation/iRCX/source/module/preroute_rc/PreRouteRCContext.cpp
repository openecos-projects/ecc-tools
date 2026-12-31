// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "PreRouteRCContext.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <unordered_map>

#include "IdbDesign.h"
#include "IdbViaMaster.h"

namespace ircx {
namespace {

using Rect = PreRouteRect;
using Spec = PreRouteRCGridSpec;

int32_t cell(const std::vector<int32_t>& edges, int32_t coord)
{
  const auto i = std::upper_bound(edges.begin(), edges.end(), coord) - edges.begin();
  return std::clamp(static_cast<int32_t>(i) - 1, 0, static_cast<int32_t>(edges.size()) - 2);
}

bool valid(Rect r)
{
  return r.xl < r.xh && r.yl < r.yh;
}

double cellArea(const PreRouteRCGrid& g, int32_t x, int32_t y)
{
  return (double(g.x_edges[x + 1]) - g.x_edges[x]) * (double(g.y_edges[y + 1]) - g.y_edges[y]);
}

// Return an increasing, nonempty centerline before extending either endpoint.
std::optional<PreRouteSegment> clip(const PreRouteRCGrid& grid, PreRouteSegment s)
{
  if (s.layer < 0 || size_t(s.layer) >= grid.all_layer_names.size())
    throw std::out_of_range("RC segment layer");
  const bool h = s.y1 == s.y2;
  if (!h && s.x1 != s.x2)
    throw std::invalid_argument("RC requires a Manhattan segment");
  const auto& axis = h ? grid.x_edges : grid.y_edges;
  const auto& perp = h ? grid.y_edges : grid.x_edges;
  const int32_t fixed = h ? s.y1 : s.x1;
  auto& lo = h ? s.x1 : s.y1;
  auto& hi = h ? s.x2 : s.y2;
  if (lo > hi)
    std::swap(lo, hi);
  lo = std::max(axis.front(), lo);
  hi = std::min(axis.back(), hi);
  if (fixed < perp.front() || fixed > perp.back() || lo >= hi)
    return std::nullopt;
  return s;
}

// Sweep the distinct x boundaries. Sorting by y once
// lets each slab merge its covered intervals without a per-slab allocation.
template <typename Area = uint64_t, typename Rectangle, typename Coord>
Area unionArea(std::vector<Rectangle>& rects, std::vector<Coord>& xs)
{
  if (rects.empty()) {
    return 0;
  }
  if (rects.size() == 1) {
    const auto& r = rects.front();
    return static_cast<Area>(int64_t{r.xh} - r.xl) * (int64_t{r.yh} - r.yl);
  }
  xs.clear();
  for (const auto& r : rects) {
    xs.push_back(r.xl);
    xs.push_back(r.xh);
  }
  std::sort(xs.begin(), xs.end());
  xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
  std::sort(rects.begin(), rects.end(), [](const auto& a, const auto& b) { return a.yl < b.yl; });
  Area area = 0;
  for (size_t i = 1; i < xs.size(); ++i) {
    Coord end = std::numeric_limits<Coord>::lowest();
    uint64_t height = 0;
    for (const auto& r : rects) {
      if (r.xl < xs[i] && r.xh > xs[i - 1] && r.yh > end) {
        height += int64_t{r.yh} - std::max(r.yl, end);
        end = r.yh;
      }
    }
    area += static_cast<Area>(height) * (int64_t{xs[i]} - xs[i - 1]);
  }
  return area;
}

// Sort the input in place. Only the current row of clipped rectangles is materialized.
void sweepPdn(const PreRouteRCGrid& g, std::vector<Spec::Metal>& metal, auto emit)
{
  std::erase_if(metal, [&](const auto& m) {
    const Rect& r = m.rect;
    return !valid(r) || r.xl >= g.x_edges.back() || r.xh <= g.x_edges.front() || r.yl >= g.y_edges.back() || r.yh <= g.y_edges.front();
  });
  std::sort(metal.begin(), metal.end(), [](const auto& a, const auto& b) { return a.layer != b.layer ? a.layer < b.layer : a.rect.yl < b.rect.yl; });
  std::vector<std::vector<Rect>> row(g.nx());
  std::vector<int32_t> xs;
  size_t next = 0;
  while (next < metal.size()) {
    const auto layer = metal[next].layer;
    if (layer < 0 || size_t(layer) >= g.all_layer_names.size()) {
      throw std::invalid_argument("PDN layer outside the routing stack");
    }
    size_t first = next;
    for (int32_t y = cell(g.y_edges, metal[first].rect.yl); y < g.ny(); ++y) {
      const auto yl = g.y_edges[y], yh = g.y_edges[y + 1];
      // Evict expired rectangles by swapping in the first still-active entry.
      for (size_t i = first; i < next; ++i) {
        if (metal[i].rect.yh <= yl)
          metal[i] = metal[first++];
      }
      while (next < metal.size() && metal[next].layer == layer && metal[next].rect.yl < yh)
        ++next;
      if (first == next && (next == metal.size() || metal[next].layer != layer))
        break;
      for (size_t i = first; i < next; ++i) {
        const auto& r = metal[i].rect;
        for (int32_t x = cell(g.x_edges, r.xl); x < g.nx() && g.x_edges[x] < r.xh; ++x) {
          row[x].push_back({std::max(r.xl, g.x_edges[x]), std::max(r.yl, yl), std::min(r.xh, g.x_edges[x + 1]), std::min(r.yh, yh)});
        }
      }
      for (int32_t x = 0; x < g.nx(); ++x) {
        if (!row[x].empty()) {
          emit(layer, x, y, unionArea(row[x], xs) / cellArea(g, x, y));
          row[x].clear();
        }
      }
    }
  }
}

void coverCells(const PreRouteRCGrid& g, const Spec& spec, auto emit)
{
  std::vector<double> ratios;
  std::vector<int32_t> xs;
  std::vector<Rect> shapes;
  for (const auto& master : spec.masters) {
    for (int32_t l = 0; l < g.bottom_active_layer; ++l) {
      shapes.clear();
      for (const auto& shape : master.obs_and_signal_pins) {
        if (shape.layer == l && valid(shape.rect))
          shapes.push_back(shape.rect);
      }
      ratios.push_back(master.area_dbu2 > 0 ? std::min(1.0, unionArea(shapes, xs) / master.area_dbu2) : 0.0);
    }
  }
  for (const auto& [master, r] : spec.cells) {
    if (master >= spec.masters.size())
      throw std::invalid_argument("Unknown cell master");
    if (!valid(r) || r.xh <= g.x_edges.front() || r.yh <= g.y_edges.front())
      continue;
    const auto left = cell(g.x_edges, r.xl);
    for (int32_t y = cell(g.y_edges, r.yl); y < g.ny() && g.y_edges[y] < r.yh; ++y) {
      const double h = double(std::min(g.y_edges[y + 1], r.yh)) - std::max(g.y_edges[y], r.yl);
      for (int32_t x = left; x < g.nx() && g.x_edges[x] < r.xh; ++x) {
        const double w = double(std::min(g.x_edges[x + 1], r.xh)) - std::max(g.x_edges[x], r.xl);
        const double share = h * w / cellArea(g, x, y);
        for (int32_t l = 0; l < g.bottom_active_layer; ++l) {
          emit(l, x, y, share * ratios[master * g.bottom_active_layer + l]);
        }
      }
    }
  }
}

std::string clean(std::string name)
{
  std::erase(name, '\\');
  return name;
}

void defaultGrid(Spec& spec, idb::IdbLayout& layout)
{
  auto* die = layout.get_die();
  auto* rows = layout.get_rows();
  if (!die || !rows || rows->get_row_list().empty() || !rows->get_row_list().front() || !rows->get_row_list().front()->get_site()
      || rows->get_row_height() <= 0) {
    throw std::invalid_argument("Automatic RC grid requires die bounds and placement rows");
  }
  auto axis = [step = 2LL * rows->get_row_height()](int32_t lo, int32_t hi) {
    std::vector<int32_t> edges;
    for (int64_t pos = lo; pos < hi; pos += step)
      edges.push_back(static_cast<int32_t>(pos));
    edges.push_back(hi);
    return edges;
  };
  spec.x_edges = axis(die->get_llx(), die->get_urx());
  spec.y_edges = axis(die->get_lly(), die->get_ury());
}

using LayerMap = std::unordered_map<idb::IdbLayer*, int32_t>;

LayerMap readLayers(Spec& spec, idb::IdbLayout& layout)
{
  std::vector<idb::IdbLayerRouting*> layers;
  for (auto* layer : layout.get_layers()->get_layers()) {
    if (layer && layer->is_routing())
      layers.push_back(static_cast<idb::IdbLayerRouting*>(layer));
  }
  std::stable_sort(layers.begin(), layers.end(), [](auto* a, auto* b) { return a->get_order() < b->get_order(); });
  LayerMap ids;
  std::vector<std::string> names;
  for (auto* layer : layers) {
    const auto l = static_cast<uint32_t>(names.size());
    ids[layer] = l;
    names.push_back(layer->get_name());
    const int32_t width = layer->get_width() > 0 ? layer->get_width() : layer->get_min_width();
    int32_t pitch = layer->get_pitch_prefer();
    if (pitch <= 0)
      pitch = layer->is_horizontal() ? layer->get_pitch_x() : layer->get_pitch_y();
    const int32_t spacing = layer->get_spacing(width);
    if (pitch <= 0)
      pitch = width + spacing;
    const double dbu = spec.micron_dbu;
    spec.nominal.push_back({l, width / dbu, std::max(spacing, pitch - width) / dbu, pitch / dbu});
  }
  if (!spec.all_layer_names.empty() && names != spec.all_layer_names)
    throw std::invalid_argument("RC grid/iDB layer mismatch");
  spec.all_layer_names = std::move(names);
  return ids;
}

Rect box(const idb::IdbRect& r)
{
  return {r.get_low_x(), r.get_low_y(), r.get_high_x(), r.get_high_y()};
}

void visitMasterMetal(idb::IdbCellMaster& master, bool power_ground, auto collect)
{
  for (auto* obs : master.get_obs_list()) {
    if (!obs)
      continue;
    for (auto* item : obs->get_obs_layer_list()) {
      if (item && item->get_shape())
        collect(item->get_shape());
    }
  }
  for (auto* term : master.get_term_list()) {
    if (!term || (term->is_pdn() || term->is_power() || term->is_ground()) != power_ground)
      continue;
    for (auto* port : term->get_port_list()) {
      if (!port)
        continue;
      for (auto* shape : port->get_layer_shape()) {
        if (shape)
          collect(shape);
      }
    }
  }
}

void readInstances(Spec& spec, idb::IdbInstanceList& instances, const LayerMap& layers, bool cells, bool macros)
{
  std::unordered_map<idb::IdbCellMaster*, size_t> cache;
  for (auto* inst : instances.get_instance_list()) {
    if (!inst || !(inst->is_placed() || inst->is_fixed() || inst->is_cover()))
      continue;
    auto* master = inst->get_cell_master();
    if (!master)
      continue;
    if (master->is_block()) {
      if (!macros)
        continue;
      // Project master geometry once, independent of pin connectivity and instance geometry caches.
      visitMasterMetal(*master, true, [&](idb::IdbLayerShape* shape) {
        const auto layer = layers.find(shape->get_layer());
        if (layer == layers.end())
          return;
        const idb::IdbPin::PortShape placed{shape, inst->get_coordinate(), inst->get_orient(), static_cast<int32_t>(master->get_width()),
                                            static_cast<int32_t>(master->get_height())};
        for (auto* rect : shape->get_rect_list()) {
          if (rect)
            spec.macro_metal.push_back({layer->second, box(placed.transform(rect))});
        }
      });
      continue;
    }
    if (!cells)
      continue;
    auto [it, inserted] = cache.try_emplace(master, spec.masters.size());
    if (inserted) {
      auto& m = spec.masters.emplace_back();
      m.area_dbu2 = double(master->get_width()) * master->get_height();
      visitMasterMetal(*master, false, [&](idb::IdbLayerShape* shape) {
        auto layer = layers.find(shape->get_layer());
        if (layer == layers.end() || layer->second >= spec.bottom_active_layer)
          return;
        for (auto* rect : shape->get_rect_list()) {
          if (rect)
            m.obs_and_signal_pins.push_back({layer->second, box(*rect)});
        }
      });
    }
    spec.cells.push_back({it->second, box(*inst->get_bounding_box())});
  }
}

struct CompiledRule
{
  std::map<int32_t, size_t> wires;
  std::map<int32_t, int32_t> cuts;
};

std::optional<PreRouteVia> masterCuts(idb::IdbViaMaster& master, const LayerMap& layers)
{
  auto* lower = master.get_bottom_layer_shape()->get_layer();
  auto* upper = master.get_top_layer_shape()->get_layer();
  int64_t count = master.get_cut_layer_shape()->get_rect_list().size();
  if (master.is_fix() && (!lower || !upper || !count)) {
    // A fixed master can still hold only the original per-layer rectangles.
    for (auto* part : master.get_master_fixed_list()) {
      auto* layer = part ? part->get_layer() : nullptr;
      if (!layer)
        continue;
      if (layer->is_cut())
        count = part->get_rect_list().size();
      if (layer->is_routing()) {
        if (!lower || layer->get_order() < lower->get_order())
          lower = layer;
        if (!upper || layer->get_order() > upper->get_order())
          upper = layer;
      }
    }
  }
  if (auto* gen = master.get_master_generate(); master.is_generate() && gen) {
    // Generated masters may not yet have materialized shapes. Prefer physical cuts for sparse patterns.
    if (!lower)
      lower = gen->get_layer_bottom();
    if (!upper)
      upper = gen->get_layer_top();
    if (!count)
      count = gen->get_cut_rect_list().size();
    if (!count) {
      const auto rows = gen->get_cut_rows(), cols = gen->get_cut_cols();
      if (rows > 0 && cols > 0)
        count = int64_t{rows} * cols;
      if (count <= 1 && master.get_cut_rows() > 0 && master.get_cut_cols() > 0)
        count = int64_t{master.get_cut_rows()} * master.get_cut_cols();
    }
  }
  const auto a = layers.find(lower), b = layers.find(upper);
  if (a == layers.end() || b == layers.end() || std::abs(a->second - b->second) != 1 || count <= 1 || count > INT32_MAX)
    return std::nullopt;
  return PreRouteVia{std::min(a->second, b->second), static_cast<int32_t>(count)};
}

void readViaCuts(CompiledRule& out, const idb::IdbNonDefaultRule& rule, idb::IdbDesign& design, const LayerMap& layers)
{
  auto& layout = *design.get_layout();
  auto record = [&](int32_t bottom, int32_t count) {
    auto& cuts = out.cuts[bottom];
    cuts = std::max(cuts, count);
  };
  for (const auto& [name, count] : rule.min_cuts) {
    auto* cut = layout.get_layers()->find_layer(name);
    if (!cut || !cut->is_cut() || count <= 1)
      continue;
    // Cut and routing IDs are independent. Only the physical order spans both kinds.
    int32_t bottom = -1, top = static_cast<int32_t>(layers.size());
    for (const auto& [layer, index] : layers) {
      if (layer->get_order() < cut->get_order())
        bottom = std::max(bottom, index);
      if (layer->get_order() > cut->get_order())
        top = std::min(top, index);
    }
    if (bottom >= 0 && size_t(top) < layers.size() && top == bottom + 1)
      record(bottom, count);
  }
  for (const auto& name : rule.use_vias) {
    auto* via = design.get_via_list() ? design.get_via_list()->find_via(name) : nullptr;
    if (!via && layout.get_via_list())
      via = layout.get_via_list()->find_via(name);
    auto* master = via ? via->peek_instance() : nullptr;
    if (!master)
      continue;
    if (auto via_cuts = masterCuts(*master, layers))
      record(via_cuts->bottom_layer, via_cuts->cut_count);
  }
}

void readNets(Spec& spec, idb::IdbDesign& design, const LayerMap& layers)
{
  auto collect = [&](auto* wires) {
    if (!wires)
      return;
    for (auto* wire : wires->get_wire_list()) {
      if (!wire)
        continue;
      for (auto* seg : wire->get_segment_list()) {
        if (!seg)
          continue;
        const idb::IdbRoutingGeometry geometry(seg);
        for (const auto& [layer, r] : geometry.rectangles()) {
          if (auto it = layers.find(layer); it != layers.end())
            spec.pdn.push_back({it->second, box(r)});
        }
      }
    }
  };
  auto collectSpecial = [&](const idb::IdbSpecialWireList* wires) {
    if (!wires)
      return;
    collect(wires);
    for (auto* wire : wires->get_wire_list()) {
      if (wire && wire->get_wire_state() == idb::IdbWiringStatement::kShield && !wire->get_shiled_name().empty()) {
        spec.shielded.insert(clean(wire->get_shiled_name()));
      }
    }
  };
  if (auto* special = design.get_special_net_list()) {
    for (auto* net : special->get_net_list()) {
      if (net)
        collectSpecial(net->get_wire_list());
    }
  }
  if (!design.get_net_list())
    return;
  std::map<std::string, CompiledRule> compiled;
  for (auto* net : design.get_net_list()->get_net_list()) {
    if (!net)
      continue;
    // The DEF reader also attaches SPECIALNETS paths to regular nets.
    if (net->has_special_wires())
      collectSpecial(net->get_special_wire_list());
    if (net->is_pdn()) {
      collect(net->get_wire_list());
      continue;
    }
    auto* rule = net->get_non_default_rule();
    if (!rule)
      continue;
    auto [it, inserted] = compiled.try_emplace(rule->name);
    if (inserted) {
      readViaCuts(it->second, *rule, design, layers);
      for (const auto& entry : rule->layers) {
        const auto& names = spec.all_layer_names;
        auto layer = std::find(names.begin(), names.end(), entry.layer_name);
        if (layer == names.end())
          continue;
        auto wire = spec.nominal[layer - names.begin()];
        if (entry.width > 0)
          wire.width_um = double(entry.width) / spec.micron_dbu;
        if (entry.spacing.value_or(0) > 0)
          wire.first_gap_um = double(*entry.spacing) / spec.micron_dbu;
        it->second.wires[wire.metal] = spec.extra.size();
        spec.extra.push_back(wire);
      }
    }
    const auto name = clean(net->get_net_name());
    if (!it->second.wires.empty())
      spec.net_rules[name] = it->second.wires;
    if (!it->second.cuts.empty())
      spec.net_via_cuts[name] = it->second.cuts;
  }
}

}  // namespace

PreRouteRCContext PreRouteRCContext::fromSpec(Spec spec, std::istream& captab, double temp_c, PreRouteRCOptions options)
{
  auto rc = PreRouteRCEstimator::load(captab, temp_c, spec.nominal, spec.extra, options.cluster_gamma);
  return PreRouteRCContext(std::move(spec), std::move(rc), options);
}

PreRouteRCContext PreRouteRCContext::fromIdb(idb::IdbDesign* design, const std::string& path, double temp_c, PreRouteRCGrid grid, PreRouteRCOptions options,
                                             std::span<const WireRule> additional)
{
  std::ifstream in(path);
  if (!in)
    throw std::runtime_error("Cannot read RC table: " + path);
  return fromIdb(design, in, temp_c, std::move(grid), options, additional);
}

PreRouteRCContext PreRouteRCContext::fromIdb(idb::IdbDesign* design, std::istream& in, double temp_c, PreRouteRCGrid grid, PreRouteRCOptions options,
                                             std::span<const WireRule> additional)
{
  if (!design || !design->get_layout() || !design->get_layout()->get_layers() || !design->get_units()) {
    throw std::invalid_argument("RC context requires a design with layout, routing layers and units");
  }
  auto& layout = *design->get_layout();
  const int32_t dbu = design->get_units()->get_micron_dbu();
  if (dbu <= 0 || (grid.micron_dbu != 0 && grid.micron_dbu != dbu))
    throw std::invalid_argument("Invalid RC grid/iDB units");
  Spec spec;
  static_cast<PreRouteRCGrid&>(spec) = std::move(grid);
  spec.micron_dbu = dbu;
  if (spec.x_edges.empty() && spec.y_edges.empty())
    defaultGrid(spec, layout);
  const auto layers = readLayers(spec, layout);
  if (spec.bottom_active_layer == -1)
    spec.bottom_active_layer = layers.size() > 1 ? 1 : 0;
  spec.extra.assign(additional.begin(), additional.end());
  readNets(spec, *design, layers);
  const bool cells = options.include_stdcell_metal && spec.bottom_active_layer > 0;
  if ((cells || options.include_macro_metal) && design->get_instance_list()) {
    readInstances(spec, *design->get_instance_list(), layers, cells, options.include_macro_metal);
  }
  return fromSpec(std::move(spec), in, temp_c, options);
}

PreRouteRCContext::PreRouteRCContext(Spec&& spec, PreRouteRCEstimator&& rc, PreRouteRCOptions options)
    : _grid(std::move(spec)),
      _rc(std::move(rc)),
      _rules(std::move(spec.net_rules)),
      _shielded(std::move(spec.shielded)),
      _include_endpoint_extension(options.include_endpoint_extension),
      _include_vertical_switching(options.include_vertical_switching)
{
  const auto layers = _grid.all_layer_names.size();
  if (_grid.bottom_active_layer == -1)
    _grid.bottom_active_layer = layers > 1 ? 1 : 0;
  auto validAxis
      = [](const auto& a) { return a.size() >= 2 && a.size() <= INT32_MAX && std::adjacent_find(a.begin(), a.end(), std::greater_equal<>()) == a.end(); };
  if (_grid.micron_dbu <= 0 || !validAxis(_grid.x_edges) || !validAxis(_grid.y_edges) || layers != _rc.metalCount() || layers != spec.nominal.size()
      || _grid.bottom_active_layer < 0 || size_t(_grid.bottom_active_layer) >= layers) {
    throw std::invalid_argument("Invalid RC grid, routing stack or nominal rules");
  }
  _width_um.resize(_rc.wireCount());
  for (size_t l = 0; l < layers; ++l) {
    const auto& wire = spec.nominal[l];
    if (wire.metal != l || _rc.findMetal(_grid.all_layer_names[l]) != l)
      throw std::invalid_argument("RC layer order mismatch");
    _width_um[static_cast<size_t>(_rc.nominalWire(l))] = wire.width_um;
    _width_pitch.push_back(std::clamp(wire.width_um / wire.pitch_um, 1e-6, 1.0));
  }
  for (size_t i = 0; i < spec.extra.size(); ++i)
    _width_um[static_cast<size_t>(_rc.extraWire(i))] = spec.extra[i].width_um;
  for (const auto& [net, rules] : _rules) {
    for (auto [layer, i] : rules) {
      if (i >= spec.extra.size() || spec.extra[i].metal != static_cast<uint32_t>(layer)) {
        throw std::invalid_argument("Invalid wire rule for " + net);
      }
    }
  }
  for (const auto& [net, cuts] : spec.net_via_cuts) {
    const auto name = clean(net);
    for (auto [layer, count] : cuts) {
      if (layer < 0 || size_t(layer) + 1 >= layers)
        throw std::invalid_argument("Invalid via layer for " + net);
      if (count > 1) {
        auto& stored = _via_cuts[name][layer];
        stored = std::max(stored, count);
      }
    }
  }
  const size_t plane = size_t(_grid.nx()) * _grid.ny();
  _means.resize(layers);
  _static.resize(layers * plane);
  auto store = [&](int32_t l, int32_t x, int32_t y, double f) { _static[index(l, x, y)] = static_cast<float>(std::min(1.0, f)); };
  if (options.include_macro_metal && !spec.macro_metal.empty()) {
    // Preserve both inputs before the sweeps overwrite expired rectangles.
    std::vector<Spec::Metal> combined;
    combined.reserve(spec.pdn.size() + spec.macro_metal.size());
    combined.insert(combined.end(), spec.pdn.begin(), spec.pdn.end());
    combined.insert(combined.end(), spec.macro_metal.begin(), spec.macro_metal.end());
    sweepPdn(_grid, spec.pdn, [&](int32_t l, int32_t, int32_t, double f) { _means[l].pdn += static_cast<float>(f); });
    sweepPdn(_grid, spec.macro_metal, [&](int32_t l, int32_t, int32_t, double f) { _means[l].macro += static_cast<float>(f); });
    sweepPdn(_grid, combined, store);
  } else {
    sweepPdn(_grid, spec.pdn, [&](int32_t l, int32_t x, int32_t y, double f) {
      store(l, x, y, f);
      _means[l].pdn += _static[index(l, x, y)];
    });
  }
  if (options.include_stdcell_metal && _grid.bottom_active_layer > 0) {
    _cells.resize(_grid.bottom_active_layer * plane);
    coverCells(_grid, spec, [&](int32_t l, int32_t x, int32_t y, double f) {
      auto& value = _cells[index(l, x, y)];
      value = static_cast<float>(std::min(1.0, value + f));
    });
  }
  for (size_t l = 0; l < layers; ++l) {
    auto& mean = _means[l];
    for (size_t i = l * plane; i < (l + 1) * plane; ++i) {
      const float f = i < _cells.size() ? _cells[i] : 0;
      mean.cell += f;
      _static[i] = std::min(1.0f, _static[i] + f);
      mean.combined += _static[i];
    }
    mean.pdn /= plane;
    mean.macro /= plane;
    mean.cell /= plane;
    mean.combined /= plane;
  }
}

WireId PreRouteRCContext::wireIdForNet(std::string_view net, int32_t layer) const
{
  if (net.find('\\') != net.npos)
    return wireIdForNet(clean(std::string(net)), layer);
  if (auto it = _rules.find(net); it != _rules.end()) {
    if (auto rule = it->second.find(layer); rule != it->second.end())
      return _rc.extraWire(rule->second);
  }
  return _rc.nominalWire(layer);
}

bool PreRouteRCContext::isNetShielded(std::string_view net) const
{
  return net.find('\\') == net.npos ? _shielded.contains(net) : _shielded.contains(clean(std::string(net)));
}

ViaId PreRouteRCContext::viaIdForLayer(int32_t l) const
{
  if (auto id = _rc.viaForLayer(l))
    return *id;
  throw std::out_of_range("Missing adjacent via for routing layer " + std::to_string(l));
}

int32_t PreRouteRCContext::viaCutCountForNet(std::string_view net, int32_t bottom_layer) const
{
  if (_via_cuts.empty())
    return 1;
  if (net.find('\\') != net.npos)
    return viaCutCountForNet(clean(std::string(net)), bottom_layer);
  if (auto it = _via_cuts.find(net); it != _via_cuts.end()) {
    if (auto cuts = it->second.find(bottom_layer); cuts != it->second.end())
      return cuts->second;
  }
  return 1;
}

ViaRC PreRouteRCContext::viaRCForNet(std::string_view net, int32_t bottom_layer, int32_t cut_count) const
{
  return _rc.viaRC(viaIdForLayer(bottom_layer), cut_count > 0 ? cut_count : viaCutCountForNet(net, bottom_layer));
}

size_t PreRouteRCContext::index(int32_t l, int32_t x, int32_t y) const noexcept
{
  return (size_t(l) * _grid.ny() + y) * _grid.nx() + x;
}

bool PreRouteRCContext::inside(int32_t l, int32_t x, int32_t y) const noexcept
{
  return l >= 0 && size_t(l) < _means.size() && x >= 0 && x < _grid.nx() && y >= 0 && y < _grid.ny();
}

double PreRouteRCContext::cellMetalCoverage(int32_t l, int32_t x, int32_t y) const noexcept
{
  return !_cells.empty() && l < _grid.bottom_active_layer && inside(l, x, y) ? _cells[index(l, x, y)] : 0;
}

double PreRouteRCContext::staticCoverage(int32_t l, int32_t x, int32_t y) const noexcept
{
  return inside(l, x, y) ? std::clamp<double>(_static[index(l, x, y)], 0.0, 1.0) : 0.0;
}

double PreRouteRCContext::staticVerticalEquiv(int32_t l, int32_t x, int32_t y) const noexcept
{
  return inside(l, x, y) ? std::min(1.0, _static[index(l, x, y)] / _width_pitch[l]) : 0;
}

Utilization PreRouteRCContext::combineUtilization(int32_t l, int32_t x, int32_t y, Utilization u, bool shielded) const noexcept
{
  if (!inside(l, x, y))
    return {};
  auto vertical = [&](int32_t layer, double signal) {
    return inside(layer, x, y) ? std::clamp(std::max(signal, 0.0) + staticVerticalEquiv(layer, x, y), 0.0, 1.0) : 0.0;
  };
  return {shielded ? 1.0 : std::clamp(u.same, 0.0, 1.0), vertical(l - 1, u.below), vertical(l + 1, u.above)};
}

std::pair<double, double> PreRouteRCContext::splitCapacitance(int32_t layer, Utilization signal, double static_below, double static_above, const WireRC& rc,
                                                              bool shielded, bool include_vertical_switching, double static_same) noexcept
{
  auto share = [](double metal, double occupancy) {
    const double sum = metal + std::max(0.0, occupancy);
    return sum > 0 ? std::clamp(metal / sum, 0.0, 1.0) : 0.0;
  };
  const double lateral = 2 * rc.c_lateral_ff;
  const double lateral_quiet_share = shielded ? 1.0 : share(std::clamp(static_same, 0.0, 1.0), signal.same);
  const double quiet = lateral_quiet_share * lateral;
  const double switching = (1.0 - lateral_quiet_share) * lateral;
  if (!include_vertical_switching) {
    return {rc.c_ground_ff + rc.c_below_ff + rc.c_above_ff + quiet, switching};
  }
  const double below = layer == 0 ? 1.0 : share(static_below, signal.below);
  const double above = share(static_above, signal.above);
  return {rc.c_ground_ff + below * rc.c_below_ff + above * rc.c_above_ff + quiet, (1 - below) * rc.c_below_ff + (1 - above) * rc.c_above_ff + switching};
}

std::vector<double> PreRouteRCContext::endpointScales(std::span<const PreRouteSegment> wires, std::span<const WireId> rules) const
{
  if (wires.size() != rules.size())
    throw std::invalid_argument("Expected one wire rule per segment");
  std::vector<double> scales(_means.size(), 1.0);
  if (!_include_endpoint_extension || wires.empty())
    return scales;

  struct Rect2
  {
    int64_t xl, yl, xh, yh;
  };
  struct Layer
  {
    std::vector<Rect2> rectangles;
    double center_area = 0;
  };
  std::vector<Layer> layers(scales.size());
  for (size_t i = 0; i < wires.size(); ++i) {
    const auto s = clip(_grid, wires[i]);
    if (!s)
      continue;
    auto& layer = layers[s->layer];
    // In doubled DBU the half-width is the full drawn width in DBU.
    const double width = _width_um.at(static_cast<size_t>(rules[i]));
    const int64_t half = std::max<int64_t>(1, std::llround(width * _grid.micron_dbu));
    const int64_t length = (int64_t{s->x2} - s->x1) + (int64_t{s->y2} - s->y1);
    layer.center_area += (2.0 * length) * (2.0 * half);
    layer.rectangles.push_back({2LL * s->x1 - half, 2LL * s->y1 - half, 2LL * s->x2 + half, 2LL * s->y2 + half});
  }
  std::vector<int64_t> xs;
  for (size_t l = 0; l < layers.size(); ++l) {
    auto& layer = layers[l];
    if (layer.center_area > 0)
      scales[l] = unionArea<double>(layer.rectangles, xs) / layer.center_area;
  }
  return scales;
}

void PreRouteRCContext::traverse(PreRouteSegment s, void* data, void (*visit)(void*, int32_t, int32_t, PreRouteSegment, double)) const
{
  auto clipped = clip(_grid, s);
  if (!clipped)
    return;
  s = *clipped;
  const bool h = s.y1 == s.y2;
  const auto& axis = h ? _grid.x_edges : _grid.y_edges;
  const auto& perp = h ? _grid.y_edges : _grid.x_edges;
  const int32_t fixed = h ? s.y1 : s.x1;
  int32_t lo = h ? s.x1 : s.y1;
  const int32_t hi = h ? s.x2 : s.y2;
  const auto row = cell(perp, fixed);
  for (int32_t i = cell(axis, lo); lo < hi; ++i) {
    const auto end = std::min(hi, axis[i + 1]);
    const double length = (double(end) - lo) / _grid.micron_dbu;
    if (h)
      visit(data, i, row, {s.layer, lo, fixed, end, fixed}, length);
    else
      visit(data, row, i, {s.layer, fixed, lo, fixed, end}, length);
    lo = end;
  }
}

WireRC PreRouteRCContext::estimateSegment(int32_t layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2, WireId wire, bool shielded) const
{
  return estimateSegment(layer, x1, y1, x2, y2, wire, NoSignal{}, shielded);
}

void PreRouteRCContext::accumulate(WireRC& total, const WireRC& part) noexcept
{
  total.r_ohm += part.r_ohm;
  total.c_total_ff += part.c_total_ff;
  total.c_ground_ff += part.c_ground_ff;
  total.c_below_ff += part.c_below_ff;
  total.c_above_ff += part.c_above_ff;
  total.c_lateral_ff += part.c_lateral_ff;
}

void PreRouteNetRC::addVia(ViaRC via, bool pin_access) noexcept
{
  via_r_ohm += via.r_ohm();
  via_c_ff += via.c_ff();
  c_quiet_ff += via.c_ff();
  ++(pin_access ? pin_access_vias : wire_vias);
}

}  // namespace ircx
