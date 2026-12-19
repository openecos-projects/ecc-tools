// Licensed under Mulan PSL v2.
#include <unistd.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <gdstk/gdstk.hpp>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "def_read.h"
#include "def_write.h"
#include "gds_write.h"
#include "header.h"
#include "json.hpp"
#include "json_write.h"
#include "lef_read.h"

namespace {
void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}

void verify_sparse_attributes()
{
  idb::IdbNet net;
  const idb::IdbNet unset;
  const idb::IdbNet& view = net;
  net.set_non_default_rule_name("");
  net.clear_special_pin_patterns();
  net.clear_special_wire_list();
  const auto read_empty = [&]() {
    return view.get_special_wire_list() == unset.get_special_wire_list() && view.special_wires().empty()
           && view.get_special_pin_patterns().empty() && view.get_non_default_rule_name().empty() && !view.get_non_default_rule()
           && !view.has_special_wires() && view.get_segment_num() == 0 && view.get_via_num() == 0;
  };
  auto worker = std::async(std::launch::async, read_empty);
  require(read_empty() && worker.get(), "concurrent reads must leave ordinary nets sparse");
  net.set_non_default_rule_name("ndr");
  net.add_special_pin_pattern("P");
  net.add_special_pin_pattern("P");
  auto* wires = net.get_special_wire_list();
  wires->add_wire();
  require(view.has_special_wires() && view.get_special_pin_patterns().size() == 1 && !unset.has_special_wires(),
          "independent special data");
  net.clear_special_wire_list();
  require(!view.has_special_wires() && view.get_special_pin_patterns().front() == "P" && view.get_non_default_rule_name() == "ndr",
          "clearing wires preserves rule and patterns");
  net.clear_special_pin_patterns();
  net.set_non_default_rule_name("");
  require(view.get_special_wire_list() == wires && view.get_special_pin_patterns().empty() && view.get_non_default_rule_name().empty(),
          "reset attributes preserve list identity");
}

void verify_tiles()
{
  using Polygon = idb::IdbSpecialWireSegment::Polygon;
  auto check = [](const Polygon& vertices, int expected) {
    idb::IdbSpecialWireSegment segment;
    segment.set_polygon(vertices);
    require(segment.get_polygon() == vertices, "polygon sequence changed");
    int area = 0;
    for (const auto& tile : segment.get_metal_rects()) {
      area += tile.get_width() * tile.get_height();
    }
    require(area == expected, "polygon decomposition");
  };
  // T with redundant collinear vertices, U with a repeated closing point.
  check({{0, 0}, {2, 0}, {6, 0}, {6, 2}, {4, 2}, {4, 6}, {2, 6}, {2, 2}, {0, 2}}, 20);
  check({{0, 0}, {0, 6}, {2, 6}, {2, 2}, {4, 2}, {4, 6}, {6, 6}, {6, 0}, {0, 0}}, 28);
  check({{0, 0}, {3, 4}, {3, 0}}, 12);  // diagonal fallback
}

void verify_supply(idb::IdbDesign* design)
{
  auto* supply = design->get_special_net_list()->find_net("VDD");
  require(supply, "missing power net");
  auto& segments = supply->get_wire_list()->get_wire_list().at(0)->get_segment_list();
  auto* initial = segments.at(0);
  auto* next = segments.at(1);
  require(initial->get_mask() == 2 && initial->get_mask(1) == 0 && initial->get_via_list().size() == 2
              && initial->get_via()->get_mask() == idb::IdbViaMask{},
          "one-shot masks");
  require(next->get_layer()->get_name() == "M2" && next->get_point_start()->get_x() == 1500 && next->get_mask() == 1
              && next->get_mask(1) == 3 && next->is_rect(),
          "post-array path split");
}

void verify(idb::IdbDesign* design)
{
  auto* net = design->get_net_list()->find_net("clk");
  require(net && net->get_via_num() == 7, "expected six array vias and a regular via");
  auto& wires = net->get_special_wire_list()->get_wire_list();
  require(wires.size() == 3 && !net->has_unmodeled_def_routing(), "lost polygon or left modeled metal protected");
  auto* path = wires.at(0)->get_segment(0);
  require(path->get_mask(0) == 2 && path->get_mask(1) == 1 && path->get_via_array() == idb::IdbViaArray{3, 2, 200, 300},
          "array or edge masks");
  require(!path->set_via_array({2, 2, INT32_MIN, 300}) && !path->set_via_array({0, 2, 1, 1}) && !path->set_via_array({3, 2, INT32_MAX, 300})
              && path->get_via_list().size() == 6,
          "invalid array guard");
  auto& regular = net->get_wire_list()->find_wire(0)->get_segment_list();
  require(regular.at(0)->get_mask() == 0 && regular.at(1)->get_mask() == 1 && regular.at(2)->get_mask() == 3
              && regular.at(1)->get_via_list().at(0)->get_mask() == idb::IdbViaMask{0, 3, 2},
          "NETS color at split");
  require(wires.at(1)->get_wire_state() == idb::IdbWiringStatement::kCover && wires.at(1)->get_segment(0)->get_mask() == 3,
          "RECT attributes");
  std::set<std::pair<int, int>> locations;
  for (auto* via : path->get_via_list()) {
    auto* point = via->get_coordinate();
    require(via->get_mask() == idb::IdbViaMask{0, 3, 1}, "array via mask");
    locations.emplace(point->get_x(), point->get_y());
    require(via->get_top_bounding_box().get_height() == 240, "via rotation");
  }
  require(locations == std::set<std::pair<int, int>>{{1000, 1000}, {1200, 1000}, {1400, 1000}, {1000, 1300}, {1200, 1300}, {1400, 1300}},
          "array placements");
  require(idb::IdbRoutingGeometry(path).rectangles().size() == 14, "two legs and twelve enclosures");
  auto* poly = wires.back()->get_segment(0);
  require(
      wires.back()->get_wire_state() == idb::IdbWiringStatement::kFixed && poly->get_mask() == 2 && poly->get_layer()->get_name() == "M2"
          && poly->get_shape_type() == idb::IdbWireShapeType::kRing
          && poly->get_polygon()
                 == idb::IdbSpecialWireSegment::Polygon{{3000, 2000}, {4000, 2000}, {4000, 2200}, {3200, 2200}, {3200, 3000}, {3000, 3000}},
      "original polygon and attributes");
  int64_t area = 0;
  for (const auto& rect : poly->get_metal_rects()) {
    area += rect.get_width() * rect.get_height();
    require(rect.get_high_x() <= 3200 || rect.get_high_y() <= 2200, "L notch filled");
  }
  require(area == 360000, "polygon area or overlapping tiles");
}
void verify_exports(idb::IdbDefService& service, const std::filesystem::path& dir)
{
  using Point = std::array<int, 2>;
  const std::vector<Point> boundary{{3000, 2000}, {4000, 2000}, {4000, 2200}, {3200, 2200}, {3200, 3000}, {3000, 3000}, {3000, 2000}};
  const std::set<Point> cuts{{980, 970}, {1180, 970}, {1380, 970}, {980, 1270}, {1180, 1270}, {1380, 1270}, {970, 1680}};
  std::ofstream(dir / "gds.map")
      << "DIEAREA ALL 100 0\nM1 SPNET 1 1\nM2 SPNET 3 1\nM1 NET 1 2\nM1 VIA 1 4\nV1 VIA 2 4\nM2 VIA 3 4\n"
      << "M1 NET,SPNET,PIN:MASK:1 1 11\nM1 SPNET:MASK:2 1 12\nM2 SPNET:MASK:2 3 12\nV1 VIA:MASK:3 2 13\nM1 VIA:MASK:1 1 14\n";
  auto gds = dir / "shape.gds";
  require(idb::Def2GdsWrite(&service).writeDb(gds.c_str(), (dir / "gds.map").c_str()), "write GDS");
  gdstk::ErrorCode error{};
  auto library = gdstk::read_gds(gds.c_str(), 1e-9, 0, nullptr, &error);
  std::vector<Point> contour;
  std::set<Point> origins;
  int colored_legs = 0, colored_bottoms = 0;
  for (auto* cell : std::span(library.cell_array.items, library.cell_array.count)) {
    for (auto* polygon : std::span(cell->polygon_array.items, cell->polygon_array.count)) {
      colored_legs += gdstk::get_type(polygon->tag) == 11;
      colored_bottoms += gdstk::get_type(polygon->tag) == 14;
      if (gdstk::get_layer(polygon->tag) == 2) {
        require(gdstk::get_type(polygon->tag) == 13, "GDS via cut mask");
        gdstk::Vec2 lo, hi;
        polygon->bounding_box(lo, hi);
        origins.insert({int(std::lround(lo.x)), int(std::lround(lo.y))});
      }
      if (gdstk::get_layer(polygon->tag) == 3 && gdstk::get_type(polygon->tag) == 12) {
        for (auto point : std::span(polygon->point_array.items, polygon->point_array.count))
          contour.push_back({int(std::lround(point.x)), int(std::lround(point.y))});
      }
    }
  }
  library.free_all();
  require(colored_legs == 2 && colored_bottoms == 6, "GDS net or via bottom masks");
  if (!contour.empty() && contour.front() != contour.back())
    contour.push_back(contour.front());
  require(error == gdstk::ErrorCode::NoError && contour == boundary && origins == cuts, "GDS polygon boundary or cut placements");
  auto path = dir / "shape.json";
  require(idb::Gds2JsonWrite(&service).writeDb(path.c_str(), ""), "write JSON");
  auto json = nlohmann::json::parse(std::ifstream(path));
  origins.clear();
  colored_legs = 0;
  contour.clear();
  for (const auto& group : json.at("data")) {
    for (const auto& child : group.at("children")) {
      const auto& points = child.at("path");
      if (child.at("layer") == 1) {
        require(child.value("mask", 0) == 3, "JSON via cut mask");
        origins.insert(points.front().get<Point>());
      }
      if (child.at("layer") == 2 && points.size() > 5) {
        require(child.value("mask", 0) == 2, "JSON polygon mask");
        contour = points.get<std::vector<Point>>();
      }
      if (child.at("layer") == 0 && child.value("mask", 0) == 1)
        ++colored_legs;
    }
  }
  require(colored_legs == 8, "JSON colored wire edges and bottom faces");
  require(contour == boundary && origins == cuts, "JSON polygon boundary or cut placements");
}
}  // namespace

int main()
{
  verify_sparse_attributes();
  auto dir = std::filesystem::temp_directory_path() / ("idb_special_" + std::to_string(getpid()));
  std::filesystem::create_directories(dir);
  auto lef = dir / "tech.lef";
  auto def = dir / "design.def";
  auto output = dir / "output.def";
  std::ofstream(lef) << R"(VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ; END M1
LAYER V1 TYPE CUT ; WIDTH 0.04 ; END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.2 ; WIDTH 0.1 ; END M2
VIA V12 DEFAULT
  LAYER M1 ; RECT -0.06 -0.05 0.06 0.05 ;
  LAYER V1 ; RECT -0.03 -0.02 0.03 0.02 ;
  LAYER M2 ; RECT -0.12 -0.05 0.12 0.05 ;
END V12
END LIBRARY
)";
  std::ofstream(def) << R"(VERSION 5.8 ;
DESIGN colors ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 5000 5000 ) ;
SPECIALNETS 1 ;
- clk + USE CLOCK
  + ROUTED M1 100 ( 500 500 ) MASK 2 ( 1000 500 ) MASK 1 ( 1000 1000 ) MASK 031 V12 W DO 3 BY 2 STEP 200 300
  + COVER + SHAPE STRIPE + MASK 3 + RECT M1 ( 2500 2500 ) ( 2600 2600 )
  + FIXED + SHAPE RING + MASK 2 + POLYGON M2 ( 3000 2000 ) ( 4000 2000 ) ( 4000 2200 ) ( 3200 2200 ) ( 3200 3000 ) ( 3000 3000 ) ;
END SPECIALNETS
NETS 1 ;
- clk + ROUTED M1 ( 500 1500 ) ( 1000 1500 ) MASK 1 ( 1000 1700 ) MASK 032 V12 FS
  NEW M1 ( 2000 2000 ) MASK 3 RECT ( -25 -50 25 50 ) ;
END NETS
END DESIGN
)";
  idb::IdbLefService tech;
  require(idb::LefRead(&tech).createDb(lef.c_str()), "read LEF");
  idb::IdbDefService service(tech.get_layout());
  require(idb::DefRead(&service).createDb(def.c_str()), "read DEF");
  verify(service.get_design());
  require(idb::DefWrite(&service, idb::DefWriteType::kChip).writeDb(output.c_str()), "write DEF");
  std::ifstream file(output);
  std::string text((std::istreambuf_iterator<char>(file)), {});
  for (const auto* token :
       {"MASK 031 V12 W DO 3 BY 2 STEP 200 300", "MASK 032 V12 FS", "MASK 3 RECT", "+ MASK 3 + RECT M1", "+ MASK 2 + POLYGON M2"}) {
    require(text.find(token) != std::string::npos, token);
  }
  idb::IdbDefService reread(tech.get_layout());
  require(idb::DefRead(&reread).createDb(output.c_str()), "reread DEF");
  verify(reread.get_design());
  verify_exports(reread, dir);
  require(idb::data_binary::write_layout(dir, tech.get_layout(), false) && idb::data_binary::write_design(dir, service.get_design(), false),
          "archive write");
  auto layout = idb::data_binary::read_layout(dir, false);
  auto restored = idb::data_binary::read_design(dir, layout.get(), false);
  require(layout && restored, "archive load");
  verify(restored.get());
  std::ofstream(def) << R"(VERSION 5.8 ;
DESIGN power ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 5000 5000 ) ;
SPECIALNETS 1 ;
- VDD + USE POWER
  + ROUTED M1 100 ( 500 500 ) MASK 2 ( 1500 500 ) ( 1500 1000 ) MASK 000 V12 DO 2 BY 1 STEP 200 0
    MASK 1 ( 1500 1800 ) MASK 3 RECT ( -25 -50 25 50 ) ;
END SPECIALNETS
END DESIGN
)";
  idb::IdbDefService pg(tech.get_layout());
  require(idb::DefRead(&pg).createDb(def.c_str()), "read PG");
  verify_supply(pg.get_design());
  require(idb::DefWrite(&pg, idb::DefWriteType::kChip).writeDb(output.c_str()), "write PG");
  std::ifstream pg_file(output);
  std::string pg_text((std::istreambuf_iterator<char>(pg_file)), {});
  require(pg_text.find("MASK 000") == std::string::npos, "all-zero VIAMASK");
  idb::IdbDefService pg_roundtrip(tech.get_layout());
  require(idb::DefRead(&pg_roundtrip).createDb(output.c_str()), "reread PG");
  verify_supply(pg_roundtrip.get_design());
  verify_tiles();
  std::filesystem::remove_all(dir);
}
