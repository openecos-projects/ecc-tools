// SPDX-License-Identifier: MulanPSL-2.0
#include "CtsEccdbAdapter.hh"

#include <utility>

#include "context/DatabaseContext.h"
#include "geometry/PhysicalDesignService.h"
#include "library/LibraryStore.h"

namespace eccdb::adapter::icts {

auto CtsEccdbAdapter::clockMasterNames() const -> std::vector<std::string>
{
  std::vector<std::string> names;
  if (isLayoutReady()) {
    PhysicalDesignService{*_context}.forEachMaster([&](LibraryCellMasterId, const LibraryCellMaster& master) { names.push_back(master.name); });
  }
  return names;
}

auto CtsEccdbAdapter::clockMaster(const std::string& name) const -> std::optional<::icts::ClockMaster>
{
  if (!isLayoutReady()) {
    return std::nullopt;
  }
  const PhysicalDesignService physical{*_context};
  const auto id = physical.library().cellMasterStorage().findCellMaster(name);
  if (!id) {
    return std::nullopt;
  }
  const auto& master = physical.master(id);
  if (master.width == 0 || master.height == 0 || !std::in_range<int>(master.width) || !std::in_range<int>(master.height)) {
    return std::nullopt;
  }
  ::icts::ClockMaster result{
      .width = static_cast<int>(master.width),
      .height = static_cast<int>(master.height),
      .core = master.type >= LibraryCellMasterType::kCore && master.type <= LibraryCellMasterType::kEndcapBottomRight,
      .pins = {},
  };
  for (const auto term_id : master.terms) {
    const auto& term = physical.masterTerm(term_id);
    ::icts::ClockMasterPin pin{
        .direction = static_cast<int>(term.direction),
        .use = static_cast<int>(term.use),
        .signal = term.use != LibraryMasterTermUse::kPower && term.use != LibraryMasterTermUse::kGround,
        .shapes = {},
    };
    auto& shapes = pin.shapes.emplace();
    bool valid = true;
    const PhysicalGeometryVisitor visitor{
        .rectangle = [&](const PhysicalLayerRect& shape) {
          const auto& rect = shape.rectangle;
          if (rect.ll_x >= rect.ur_x || rect.ll_y >= rect.ur_y) {
            valid = false;
            return;
          }
          shapes.emplace(physical.layerInfo(shape.layer).name, rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y);
        },
        .polygon = [&](const PhysicalLayerPolygon&) { valid = false; },
        .via = [&](const PhysicalViaPlacement&) { valid = false; },
    };
    for (const auto port : term.ports) {
      physical.forEachMasterPinGeometry(port, visitor);
    }
    if (!valid || shapes.empty()) {
      pin.shapes.reset();
    }
    if (!result.pins.emplace(term.name, std::move(pin)).second) {
      return std::nullopt;
    }
  }
  return result;
}

}  // namespace eccdb::adapter::icts
