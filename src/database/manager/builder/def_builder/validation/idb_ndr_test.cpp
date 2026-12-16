// Licensed under Mulan PSL v2.
#include "def_read.h"
#include "def_write.h"
#include "header.h"
#include "lef_read.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <unistd.h>

namespace {
void require(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void verify(idb::IdbDesign* design)
{
  auto* net = design->get_net_list()->find_net("clk");
  require(net && net->get_wire_list()->get_num() == 1, "missing routed clock");
  auto& paths = net->get_wire_list()->find_wire(0)->get_segment_list();
  require(design->get_non_default_rules().size() == 1 && design->get_layout()->get_non_default_rules().size() == 2, "rule provenance");
  const auto* rule = net->get_non_default_rule();
  const auto* lef = paths.at(2)->get_effective_rule();
  require(rule && rule->name == "WIDE" && lef && lef->name == "LEF_WIDE" && paths.at(1)->is_taper(), "net/path rule lookup");
  for (auto* entry : {rule, lef}) {
    require(entry->hard_spacing && entry->layers.size() == 1 && entry->use_vias == std::vector<std::string>{"V12"}
                && entry->use_via_rules == std::vector<std::string>{"GEN12"} && entry->min_cuts.size() == 1
                && entry->min_cuts.front().first == "V1" && entry->min_cuts.front().second == (entry == rule ? 3 : 2),
            "lost HARDSPACING, VIA, VIARULE, MINCUTS");
    const auto& layer = entry->layers.front();
    require(layer.layer_name == "M1" && layer.diag_width == (entry == rule ? 220 : 320) && layer.spacing == (entry == rule ? 180 : 250),
            "lost layer rules");
  }
  require(design->get_layout()->get_non_default_rules().at("WIDE").layers.at(0).width == 400, "DEF modified shared LEF");
  auto rect = paths.at(0)->get_wire_rect();
  require(rect.get_low_x() == 850 && rect.get_high_x() == 2000 && rect.get_height() == 200, "NDR width/WIREEXT/flush precedence");
  rect = paths.at(1)->get_wire_rect();
  require(rect.get_low_x() == 950 && rect.get_high_x() == 2050 && rect.get_height() == 100, "TAPER did not restore LEF defaults");
  rect = paths.at(2)->get_wire_rect();
  require(rect.get_low_x() == 1000 && rect.get_high_x() == 2000 && rect.get_height() == 300, "LEF TAPERRULE / zero extension");
  rect = paths.at(3)->get_wire_rect();
  require(rect.get_low_y() == 950 && rect.get_width() == 100, "missing rule layer should use routing defaults");
  require(paths.size() == 7 && paths[4]->is_via() && paths[4]->get_effective_width() == 300 && paths[5]->get_layer()->get_name() == "M2"
              && paths[5]->get_taper_rule_name() == "LEF_WIDE" && paths[5]->get_wire_rect().get_width() == 100
              && paths[5]->get_wire_rect().get_low_y() == 3000,
          "layer or modifier lost across inline via");
  require(
      paths[6]->is_taper() && paths[6]->is_virtual(paths[6]->get_point_second()) && idb::IdbRoutingGeometry(paths[6]).rectangles().empty(),
      "virtual taper created metal");
  auto* sub = design->get_net_list()->find_net("branch");
  require(sub && sub->get_wire_list()->get_num() == 1
              && sub->get_wire_list()->find_wire(0)->get_segment_list().front()->get_wire_rect().get_height() == 200,
          "SUBNET must use the parent net rule");
}

// Emit the historical nets section independently of the current writer. The other
// sections of this minimal design have no vias, cells, special nets or rules.
void verify_legacy_archive(const std::filesystem::path& dir, uint32_t version)
{
  namespace fs = std::filesystem;
  idb::IdbLayout layout;
  auto* metal = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("M1", "ROUTING"));
  metal->set_width(100);
  idb::IdbDesign design(&layout);
  require(idb::data_binary::write_layout(dir, &layout, false) && idb::data_binary::write_design(dir, &design, false), "legacy fixture");
  for (const auto& file : fs::recursive_directory_iterator(dir)) {
    if (file.path().extension() != ".idb") {
      continue;
    }
    if (version < 4 && file.path().filename() == "metadata.idb") {
      fs::resize_file(file.path(), file.file_size() - sizeof(uint64_t));  // no NDR count
    }
    std::fstream section(file.path(), std::ios::in | std::ios::out | std::ios::binary);
    section.seekp(8);
    section.write(reinterpret_cast<const char*>(&version), sizeof(version));
  }
  std::ofstream out(dir / "design" / "nets.idb", std::ios::binary);
  auto put = [&](auto value) { out.write(reinterpret_cast<const char*>(&value), sizeof(value)); };
  auto str = [&](const std::string& text) {
    put(uint64_t(text.size()));
    out << text;
  };
  out.write("IDBDATA", 8);
  put(version);
  put(idb::data_binary::ArchiveSection::kDesignNets);
  put(uint64_t{1});
  str("old");
  if (version >= 4)
    str("");  // no NDR
  put(idb::IdbConnectType::kSignal);
  put(idb::IdbInstanceType::kNone);
  put(int32_t{0});  // weight
  str("");
  put(int32_t{0});  // xtalk
  put(uint8_t{0});  // fix bump
  put(double{0});
  put(uint8_t{0});   // no average coordinate
  put(uint64_t{0});  // IO pins
  put(uint64_t{0});  // instance pins
  put(uint64_t{1});  // one wire
  put(uint8_t{1});
  put(idb::IdbWiringStatement::kRouted);
  str("");
  put(uint64_t{1});  // one segment
  put(uint8_t{1});
  put(uint8_t{0});  // new layer
  if (version >= 4) {
    put(uint8_t{0});  // no taper
    str("");
  }
  put(uint8_t{0});  // via
  put(uint8_t{0});  // rect
  str("M1");
  put(uint8_t{0});  // no delta rect
  put(uint64_t{2});
  for (int32_t x : {1000, 2000}) {
    put(uint8_t{1});
    put(x);
    put(int32_t{1000});
    if (version >= 3) {
      put(uint8_t{1});
      put(int32_t{0});  // explicit flush
    }
  }
  put(uint64_t{0});  // vias
  if (version >= 3) {
    put(uint8_t{1});   // regular section
    put(uint8_t(version >= 4));  // special section
    put(uint8_t{0});   // unmodeled routing
    put(uint64_t{0});  // special pin patterns
    put(uint64_t(version >= 4));  // special wires
    if (version >= 4) {
      put(uint8_t{1});
      put(idb::IdbWiringStatement::kFixed);
      str("");
      put(uint64_t{1});  // one special segment
      put(uint8_t{1});
      put(uint8_t{0});  // new layer
      put(uint8_t{0});  // via
      put(uint8_t{0});  // rect
      str("M1");
      put(int32_t{80});
      put(idb::IdbWireShapeType::kStripe);
      put(int32_t{-1});
      put(uint8_t{0});  // no delta rect
      put(uint8_t{0});  // no via object
      put(uint64_t{2});
      for (int32_t x : {1000, 2000}) {
        put(uint8_t{1});
        put(x);
        put(int32_t{3000});
        put(uint8_t{0});  // normal point
      }
    }
  }
  out.close();
  require(out.good(), "legacy section write");
  auto tech = idb::data_binary::read_layout(dir, false);
  auto restored = idb::data_binary::read_design(dir, tech.get(), false);
  require(restored && tech->get_non_default_rules().empty() && restored->get_non_default_rules().empty(), "legacy archive metadata");
  auto* net = restored->get_net_list()->find_net("old");
  require(net && net->get_non_default_rule_name().empty() && net->get_wire_list()->get_num() == 1, "legacy net");
  auto* path = net->get_wire_list()->find_wire(0)->get_segment_list().at(0);
  const auto rect = path->get_wire_rect();
  require(!path->is_taper() && path->get_taper_rule_name().empty() && rect.get_height() == 100
              && rect.get_low_x() == (version >= 3 ? 1000 : 950),
          "legacy width/flush");
  require(path->get_mask() == 0, "legacy regular color");
  if (version >= 4) {
    auto* segment = net->get_special_wire_list()->get_wire_list().at(0)->get_segment(0);
    require(segment->get_mask() == 0 && !segment->is_polygon() && segment->get_via_array() == idb::IdbViaArray{}
                && segment->get_metal_rects().at(0).get_height() == 80,
            "legacy special routing");
  }
}
}  // namespace

int main()
{
  auto dir = std::filesystem::temp_directory_path() / ("idb_ndr_" + std::to_string(getpid()));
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
NONDEFAULTRULE LEF_WIDE
  HARDSPACING ;
  LAYER M1 WIDTH 0.3 ; DIAGWIDTH 0.32 ; SPACING 0.25 ; WIREEXTENSION 0 ; END M1
  USEVIA V12 ;
  USEVIARULE GEN12 ;
  MINCUTS V1 2 ;
END LEF_WIDE
NONDEFAULTRULE WIDE
  LAYER M1 WIDTH 0.4 ; END M1
END WIDE
END LIBRARY
)";
  std::ofstream(def) << R"(VERSION 5.8 ;
DESIGN ndr ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 5000 5000 ) ;
NONDEFAULTRULES 1 ;
- WIDE + HARDSPACING + LAYER M1 WIDTH 200 DIAGWIDTH 220 SPACING 180 WIREEXT 150
  + VIA V12 + VIARULE GEN12 + MINCUTS V1 3 ;
END NONDEFAULTRULES
NETS 2 ;
- clk + NONDEFAULTRULE WIDE
  + ROUTED M1 ( 2000 1000 0 ) ( 1000 * )
    NEW M1 TAPER ( 1000 2000 ) ( 2000 * )
    NEW M1 TAPERRULE LEF_WIDE ( 1000 3000 ) ( 2000 * )
    NEW M2 ( 1000 1000 ) ( * 2000 )
    NEW M1 TAPERRULE LEF_WIDE ( 3100 3000 ) ( 3500 * 0 ) V12 ( * 4000 )
    NEW M1 TAPER ( 3200 4000 ) VIRTUAL ( 3400 4000 ) ;
- branch + NONDEFAULTRULE WIDE + SUBNET sub NONDEFAULTRULE LEF_WIDE ROUTED M1 ( 1000 4000 ) ( 2000 * ) ;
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
  require(text.find("NONDEFAULTRULES 1 ;") < text.find("NETS ") && text.find("- LEF_WIDE") == std::string::npos,
          "DEF rule provenance or order");
  idb::IdbDefService reread(tech.get_layout());
  require(idb::DefRead(&reread).createDb(output.c_str()), "reread DEF");
  verify(reread.get_design());
  require(idb::data_binary::write_layout(dir, tech.get_layout(), false) && idb::data_binary::write_design(dir, service.get_design(), false),
          "archive write");
  auto layout = idb::data_binary::read_layout(dir, false);
  auto restored = idb::data_binary::read_design(dir, layout.get(), false);
  require(layout && restored, "archive load");
  verify(restored.get());
  verify_legacy_archive(dir / "v2", 2);
  verify_legacy_archive(dir / "v3", 3);
  verify_legacy_archive(dir / "v4", 4);
  std::filesystem::remove_all(dir);
}
