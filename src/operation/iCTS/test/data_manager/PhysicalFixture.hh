// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <stdexcept>
#include <utility>

#include "EccdbFixture.hh"
#include "session/ChipSession.h"

namespace icts::test {

// Shared native objects for the placement and clock-wire geometry fixtures.
// Coordinates, pitches, offsets and widths are always in design DBU.
struct PhysicalFixture : EccdbFixture
{
  explicit PhysicalFixture(int dbu) { setDbUnit(dbu); }

  auto layer(const std::string& name, eccdb::TechRoutingLayer data = {}, int spacing = 0) -> eccdb::TechRoutingLayerId
  {
    const auto id = technology().createRoutingLayer({.name = name}, data);
    if (spacing > 0) {
      static_cast<void>(technology().routingLayerStorage().addSpacingRule(id, {.min_spacing = spacing}));
    }
    return id;
  }

  void via(const std::string& name, eccdb::TechRoutingLayerId lower, eccdb::TechCutLayerId cut, eccdb::TechRoutingLayerId upper, eccdb::Rect bottom,
           eccdb::Rect top, double resistance = 1.0, bool preferred = true)
  {
    static_cast<void>(technology().viaMasterStorage().createFixedViaMaster(
        {.name = name, .flags = preferred ? eccdb::TechViaMasterFlag::kDefault : 0U, .resistance = resistance}, {.bottom_layer = lower,
                                                                                                                 .bottom_geometry = {.rects = {bottom}},
                                                                                                                 .cut_layer = cut,
                                                                                                                 .cut_geometry = {.rects = {{-1, -1, 1, 1}}},
                                                                                                                 .top_layer = upper,
                                                                                                                 .top_geometry = {.rects = {top}}}));
  }

  auto master(const std::string& name, uint32_t width, uint32_t height, eccdb::LibraryCellMasterType type = eccdb::LibraryCellMasterType::kCore)
      -> eccdb::LibraryCellMasterId
  {
    return library().cellMasterStorage().createCellMaster({.name = name, .type = type, .width = width, .height = height});
  }

  void obs(eccdb::LibraryCellMasterId cell, eccdb::TechRoutingLayerId layer, std::vector<eccdb::Rect> rects)
  {
    library().cellMasterStorage().appendObs(cell, {.layer_clauses = {{.layer = eccdb::TechLayerId{layer.entity()}, .geometry = {.rects = std::move(rects)}}}});
  }

  auto pin(eccdb::LibraryCellMasterId cell, const std::string& name, eccdb::LibraryMasterTermDirection direction, eccdb::TechRoutingLayerId layer,
           eccdb::Rect rect, eccdb::LibraryMasterTermUse use = eccdb::LibraryMasterTermUse::kSignal) -> eccdb::LibraryMasterTermId
  {
    auto term = library().masterTermStorage().createMasterTerm(cell, {.name = name, .direction = direction, .use = use});
    static_cast<void>(library().masterPortStorage().createMasterPort(
        term, {.layer_clauses = {{.layer = eccdb::TechLayerId{layer.entity()}, .geometry = {.rects = {rect}}}}}));
    return term;
  }

  auto place(const std::string& name, eccdb::LibraryCellMasterId master, int x, int y,
             eccdb::DesignPlacementStatus status = eccdb::DesignPlacementStatus::kPlaced, eccdb::DesignOrientation orientation = eccdb::DesignOrientation::kN)
      -> eccdb::DesignInstanceId
  {
    return nets().createInstance({.name = name, .master = master, .origin = {x, y}, .orientation = orientation, .placement_status = status});
  }

  auto nets() -> eccdb::DesignNetlistStorage& { return design().netlistStorage(); }

  auto io(const std::string& name, eccdb::DesignNetId net, eccdb::Point origin, eccdb::TechRoutingLayerId layer, int half_width,
          eccdb::DesignBlockTermDirection direction = eccdb::DesignBlockTermDirection::kInput) -> eccdb::DesignBlockTermId
  {
    const auto term = nets().createBlockTerm({.name = name, .direction = direction});
    const eccdb::Rect rectangle{-half_width, -half_width, half_width, half_width};
    static_cast<void>(nets().createBlockPin(term, {.flags = eccdb::DesignBlockPinFlag::kHasPlacement,
                                                   .placement_status = eccdb::DesignPlacementStatus::kPlaced,
                                                   .origin = origin,
                                                   .rectangles = {{.layer = eccdb::TechLayerId{layer.entity()}, .rectangle = rectangle}}}));
    nets().connect(term, net);
    if (nets().blockTerm(term).net != net) {
      throw std::runtime_error("Failed to connect the clock port " + name);
    }
    return term;
  }
};

}  // namespace icts::test
