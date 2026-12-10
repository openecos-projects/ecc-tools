#include "layout_edit/LayoutEditVias.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

#include "IdbDesign.h"
#include "IdbViaMaster.h"

namespace ecc::geometry {
namespace {
using namespace idb;

IdbVia* find_named(IdbDesign& design, IdbVias& staged, const std::string& name)
{
  for (auto* list : {&staged, design.get_via_list(), design.get_layout()->get_via_list()}) {
    if (auto* via = list->find_via(name)) {
      return via;
    }
  }
  return nullptr;
}

bool connects(IdbViaMaster& master, IdbLayer* bottom, IdbLayer* top)
{
  return master.get_bottom_layer_shape()->get_layer() == bottom && master.get_top_layer_shape()->get_layer() == top;
}

void check_dimensions(IdbViaRuleGenerate& rule, int rows, int cols)
{
  auto* cut = rule.get_cut_rect();
  if (!rule.get_layer_cut() || !cut || !rule.get_enclosure_bottom() || !rule.get_enclosure_top()) {
    throw std::runtime_error("invalid_via_rule");
  }
  const int64_t w = cut->get_width();
  const int64_t h = cut->get_height();
  int64_t pitch_x = rule.get_spacing_x();
  int64_t pitch_y = rule.get_spacing_y();
  const auto& spacings = rule.get_layer_cut()->get_spacings();
  if (!spacings.empty()) {
    pitch_x = std::max(pitch_x, w + spacings.front()->get_spacing());
    pitch_y = std::max(pitch_y, h + spacings.front()->get_spacing());
  }
  if (w <= 0 || h <= 0 || pitch_x < w || pitch_y < h) {
    throw std::runtime_error("invalid_via_rule");
  }
  constexpr auto limit = std::numeric_limits<int32_t>::max();
  const int64_t array_w = w + (cols - 1) * pitch_x;
  const int64_t array_h = h + (rows - 1) * pitch_y;
  const int enclosure = std::max({0, rule.get_enclosure_bottom()->get_overhang_1(), rule.get_enclosure_bottom()->get_overhang_2(),
                                  rule.get_enclosure_top()->get_overhang_1(), rule.get_enclosure_top()->get_overhang_2()});
  if (std::max(array_w, array_h) + 2LL * enclosure > limit || std::max(pitch_x, pitch_y) > limit || int64_t(rows) * cols > limit) {
    throw std::runtime_error("via_array_too_large");
  }
}

IdbVia* resolve_pair(IdbDesign& design, IdbVias& staged, IdbLayer* bottom, IdbLayer* top, int rows, int cols)
{
  auto& layout = *design.get_layout();
  if (rows == 1 && cols == 1) {
    IdbVia* preferred = nullptr;
    for (auto* list : {design.get_via_list(), layout.get_via_list(), &staged}) {
      for (auto* via : list->get_via_list()) {
        auto* master = via->peek_instance();
        if (!master || !connects(*master, bottom, top) || master->get_cut_layer_shape()->get_rect_list().size() != 1) {
          continue;
        }
        if (!preferred || (master->is_default() && !preferred->peek_instance()->is_default())) {
          preferred = via;
        }
      }
    }
    if (preferred) {
      return preferred;
    }
  }

  for (auto* rule : layout.get_via_rule_list()->get_rule_list()) {
    if (!rule || rule->get_layer_bottom() != bottom || rule->get_layer_top() != top) {
      continue;
    }
    const auto name = rule->get_name() + "_" + std::to_string(rows) + "x" + std::to_string(cols);
    if (auto* existing = find_named(design, staged, name)) {
      auto* master = existing->peek_instance();
      if (!master || !master->is_generate() || !connects(*master, bottom, top) || master->get_cut_rows() != rows
          || master->get_cut_cols() != cols || master->get_master_generate()->get_rule_name() != rule->get_name()) {
        throw std::runtime_error("via_name_conflict");
      }
      return existing;
    }
    check_dimensions(*rule, rows, cols);
    return staged.createViaArray(name, *rule, rows, cols);
  }
  throw std::runtime_error("via_rule_not_found");
}
}  // namespace

std::vector<idb::IdbVia*> resolve_edit_vias(idb::IdbDesign& design, idb::IdbVias& staged, const std::string& master_name,
                                            const std::string& from, const std::string& to, int rows, int cols)
{
  if (rows < 1 || cols < 1) {
    throw std::runtime_error("invalid_via_array");
  }
  if (!design.get_layout()) {
    throw std::runtime_error("layout_unavailable");
  }
  if (!master_name.empty()) {
    auto* via = find_named(design, staged, master_name);
    if (!via) {
      throw std::runtime_error("via_master_not_found");
    }
    auto* master = via->peek_instance();
    if (!master) {
      throw std::runtime_error("invalid_via_master");
    }
    auto* bottom = master->get_bottom_layer_shape()->get_layer();
    auto* top = master->get_top_layer_shape()->get_layer();
    if (!bottom || !top || !master->get_cut_layer_shape()->get_layer() || master->get_cut_layer_shape()->get_rect_list().empty()) {
      throw std::runtime_error("invalid_via_master");
    }
    return {rows == 1 && cols == 1 ? via : resolve_pair(design, staged, bottom, top, rows, cols)};
  }

  std::vector<idb::IdbLayer*> routing;
  auto& layers = *design.get_layout()->get_layers();
  for (auto* layer : layers.get_layers()) {
    if (dynamic_cast<idb::IdbLayerRouting*>(layer)) {
      routing.push_back(layer);
    }
  }
  std::stable_sort(routing.begin(), routing.end(), [](auto* a, auto* b) { return a->get_order() < b->get_order(); });
  auto first = std::find(routing.begin(), routing.end(), layers.find_layer(from));
  auto last = std::find(routing.begin(), routing.end(), layers.find_layer(to));
  if (first == routing.end() || last == routing.end() || first == last) {
    throw std::runtime_error("invalid_via_layers");
  }
  const bool descending = first > last;
  if (descending) {
    std::swap(first, last);
  }
  std::vector<idb::IdbVia*> result;
  for (auto it = first; it < last; ++it) {
    result.push_back(resolve_pair(design, staged, *it, *(it + 1), rows, cols));
  }
  if (descending) {
    std::reverse(result.begin(), result.end());
  }
  return result;
}
}  // namespace ecc::geometry
