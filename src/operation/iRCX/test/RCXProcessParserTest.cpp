#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ircx/itf/Reader.hpp"
#include "support/TestSupport.hpp"

namespace {
using ircx::test::require;
namespace itf = ircx::itf;

void near(double actual, double expected)
{
  require(std::isfinite(actual) && std::abs(actual - expected) < 1e-10, "unexpected normalized value");
}
itf::Technology parse(const std::string& text)
{
  auto result = itf::parse(text, "fixture");
  if (!result) {
    std::string message;
    for (const auto& d : result.diagnostics)
      message += d.code + ": " + d.message + "\n";
    throw std::runtime_error(message);
  }
  return std::move(*result.technology);
}
void rejected(const std::string& text, const std::string& code = {})
{
  auto result = itf::parse(text, "bad.fixture");
  require(!result, "invalid process accepted");
  require(!result.diagnostics.empty(), "missing diagnostic");
  require(result.diagnostics.front().source_name == "bad.fixture", "missing source name");
  if (!code.empty()) {
    bool found = false;
    for (const auto& d : result.diagnostics)
      found |= d.code == code;
    require(found, "expected diagnostic " + code + ", got " + result.diagnostics.front().code);
  }
}
}  // namespace

int main(int argc, char** argv)
{
  if (argc > 1) {
    int failures = 0;
    for (int i = 1; i < argc; ++i) {
      auto result = itf::readFile(argv[i]);
      for (const auto& d : result.diagnostics)
        std::cerr << d.source_name << ':' << d.begin.line << ':' << d.begin.column << ": " << d.code << ": " << d.message << '\n';
      if (!result)
        ++failures;
      else
        std::cout << "loaded " << result.technology->conductors.size() << " conductors, " << result.technology->vias.size() << " vias\n";
    }
    return failures ? 1 : 0;
  }
  using Test = ircx::test::TestCase;
  const std::vector<Test> tests{
      {"abbreviated input resolves explicit defaults without metadata warnings",
       [] {
         const auto result = itf::parse("DIELECTRIC D {ER=4 THICKNESS=.2} CONDUCTOR M {THICKNESS=.1 RPSQ=.2} VIA V {AREA=.1 RPV=1}");
         require(result && result.diagnostics.empty(), "unexpected compatibility diagnostic");
         const auto& tech = *result.technology;
         const auto& globals = tech.globals;
         near(globals.temperature_c, 25);
         near(globals.background_er, 1);
         near(globals.half_node_scale, 1);
         near(globals.drop_lateral_spacing, .5);
         require(!globals.reference_direction && !globals.use_si_density && !globals.process_info, "absent global option was invented");
         const auto& wire = tech.conductors.front();
         require(wire.layer_type == itf::LayerType::kRouting && !wire.is_planar && !wire.explicit_height, "conductor defaults changed");
         for (double x : {wire.wmin, wire.smin, wire.etch, wire.resistive_only_etch, wire.capacitive_only_etch, wire.side_tangent, wire.drop_factor,
                          wire.fill_spacing, wire.temperature.crt1, wire.temperature.crt2})
           near(x, 0);
         const auto& via = tech.vias.front();
         require(!via.wmin && !via.smin && via.layer_type == itf::LayerType::kRouting, "via geometry was invented");
         near(via.side_tangent, 0);
         near(via.temperature.crt1, 0);
         near(via.temperature.crt2, 0);
         near(via.temperature.nominal_c, 25);
         near(wire.temperature.nominal_c, 25);
         require(!wire.temperature.has_explicit_t0 && !via.temperature.has_explicit_t0, "missing T0 marked explicit");
         require(tech.dielectrics.front().mode == itf::DepositionMode::kPlanar, "wrong deposition default");
       }},
      {"global values and ordered process description",
       [] {
         const auto m = parse(R"(TECHNOLOGY = "Fixture 1"
           PROCESS_FOUNDRY = "Example Fab" PROCESS_NODE = 55 PROCESS_TYPE = Bulk PROCESS_VERSION = 1.25 PROCESS_CORNER = Typical
           REFERENCE_DIRECTION = horizontal BACKGROUND_ER = 2.1 DROP_FACTOR_LATERAL_SPACING = 4 HALF_NODE_SCALE_FACTOR = .9
           CONDUCTOR M {THICKNESS=.2 RPSQ=.1})");
         const auto& g = m.globals;
         require(g.technology == "Fixture 1" && g.reference_direction == itf::ReferenceDirection::kHorizontal, "global symbols lost");
         near(g.background_er, 2.1);
         near(g.half_node_scale, .9);
         near(g.drop_lateral_spacing, 4);
         require(g.process_info && g.process_info->foundry == "Example Fab" && g.process_info->type == "Bulk" && g.process_info->corner == "Typical",
                 "process description lost");
         near(g.process_info->node, 55);
         near(g.process_info->version, 1.25);
         const auto gate = parse("REFERENCE_DIRECTION=GATE DROP_FACTOR_LATERAL_SPACING=.5 VIA V {AREA=.2 RPV=.1}");
         require(gate.globals.reference_direction == itf::ReferenceDirection::kGate, "gate direction lost");
         for (const std::string prefix : {"REFERENCE_DIRECTION=DIAGONAL", "BACKGROUND_ER=0", "BACKGROUND_ER=-1", "DROP_FACTOR_LATERAL_SPACING=.4999",
                                          "DROP_FACTOR_LATERAL_SPACING=4.01", "TECHNOLOGY=A TECHNOLOGY=B", "BACKGROUND_ER=1 BACKGROUND_ER=2"})
           rejected(prefix + " VIA V {AREA=1 RPV=2}");
         const std::string group = "PROCESS_FOUNDRY=Fab PROCESS_NODE=7 PROCESS_TYPE=Bulk PROCESS_VERSION=2 PROCESS_CORNER=Slow ";
         for (const auto& prefix : {group, "TECHNOLOGY=A BACKGROUND_ER=1 " + group, "TECHNOLOGY=A " + group + group, "TECHNOLOGY=A PROCESS_NODE=7 " + group})
           rejected(prefix + "VIA V {AREA=1 RPV=2}", "invalid_process_info");
         rejected("TECHNOLOGY=A PROCESS_FOUNDRY=Fab", "invalid_process_info");
         for (const auto& field : {"PROCESS_NODE=", "PROCESS_VERSION="}) {
           auto negative = group;
           negative.insert(negative.find(field) + std::string_view(field).size(), "-");
           rejected("TECHNOLOGY=A " + negative + "VIA V {AREA=1 RPV=2}", "invalid_process_info");
         }
         rejected("TECHNOLOGY=A PROCESS_FOUNDRY=Fab PROCESS_TYPE=B PROCESS_NODE=1 PROCESS_VERSION=1 PROCESS_CORNER=T VIA V {RPV=1}");
       }},
      {"local T0 overrides globals independently of declaration order",
       [] {
         const auto model = parse(R"(CONDUCTOR A {THICKNESS=.1 RPSQ=1 T0=0 CRT1=.01 CRT2=.002}
           CONDUCTOR B {THICKNESS=.1 RPSQ=1} VIA V {AREA=1 RPV=1} VIA W {AREA=1 RPV=1 T0=-5}
           GLOBAL_TEMPERATURE=75)");
         const auto& a = model.conductors[0].temperature;
         const auto& b = model.conductors[1].temperature;
         const auto& v = model.vias[0].temperature;
         const auto& w = model.vias[1].temperature;
         require(a.has_explicit_t0 && !b.has_explicit_t0 && !v.has_explicit_t0 && w.has_explicit_t0, "T0 presence lost");
         near(a.nominal_c, 0);
         near(a.crt1, .01);
         near(a.crt2, .002);
         near(b.nominal_c, 75);
         near(v.nominal_c, 75);
         near(w.nominal_c, -5);
       }},
      {"bare flags have layer scope and preserve explicit zero wall dimensions",
       [] {
         const auto result = itf::parse(R"(DIELECTRIC Cap {THICKNESS=.4 ER=4 MEASURED_FROM=TOP_OF_CHIP SW_T=0}
           DIELECTRIC Liner {MEASURED_FROM=top_of_chip TW_T=0 ER=3 THICKNESS=.3}
           DIELECTRIC Coat {is_conformal ER=5 ASSOCIATED_CONDUCTOR=M BW_T=.01}
           CONDUCTOR M {THICKNESS=.2 is_planar DROP_FACTOR=.05 WMIN=.11 SMIN=.12 RPSQ=1}
           DIELECTRIC Base {ER=3 THICKNESS=.5})");
         require(result && result.diagnostics.empty(), "typed surfaces emitted metadata warnings");
         const auto& m = *result.technology;
         const auto& wire = m.conductors[0];
         require(wire.is_planar, "IS_PLANAR lost");
         near(wire.drop_factor, .05);
         near(wire.wmin, .11);
         near(wire.smin, .12);
         const auto& films = m.dielectrics;
         require(films[0].mode == itf::DepositionMode::kTopOfChip, "TOP_OF_CHIP not classified");
         near(films[0].tw_t, .4);
         near(films[0].sw_t, 0);
         near(films[1].tw_t, 0);
         near(films[1].sw_t, .3);
         require(films[2].mode == itf::DepositionMode::kConformal && films[2].is_conformal && films[2].associated_conductor == "M", "conformal host lost");
         near(films[2].thickness, 0);
         near(films[2].tw_t, 0);
         near(films[2].sw_t, 0);
         near(films[2].bw_t, .01);
         for (const std::string flag : {"IS_PLANAR", "IS_CONFORMAL"}) {
           rejected(flag + " VIA V {RPV=1}");
           rejected("VIA V {" + flag + " RPV=1}");
         }
         rejected("SUBSTRATE {IS_PLANAR} VIA V {RPV=1}");
         rejected("CONDUCTOR M {IS_CONFORMAL THICKNESS=1 RPSQ=.1}");
         rejected("CONDUCTOR M {IS_PLANAR=1 THICKNESS=1 RPSQ=.1}");
         rejected("CONDUCTOR M {IS_PLANAR IS_PLANAR THICKNESS=1 RPSQ=.1}", "duplicate_field");
         rejected("DIELECTRIC D {IS_PLANAR ER=4 THICKNESS=.1} VIA V {RPV=1}");
       }},
      {"dielectric validation rejects incomplete, negative and unresolved inputs",
       [] {
         for (const std::string body :
              {"THICKNESS=.1", "ER=0 THICKNESS=1", "ER=4", "ER=4 THICKNESS=0", "ER=3 THICKNESS=-.1 IS_CONFORMAL", "ER=4 THICKNESS=1 DAMAGE_ER=3",
               "ER=4 THICKNESS=1 DAMAGE_THICKNESS=.01", "ER=4 THICKNESS=1 DAMAGE_ER=-1 DAMAGE_THICKNESS=.1", "ER=4 IS_CONFORMAL TW_T=-.1",
               "ER=4 THICKNESS=.2 ASSOCIATED_CONDUCTOR=M", "ER=3 IS_CONFORMAL MEASURED_FROM=TOP_OF_CHIP", "ER=4 IS_CONFORMAL ASSOCIATED_CONDUCTOR=M HEIGHT=1",
               "ER=4 IS_CONFORMAL ASSOCIATED_CONDUCTOR=missing", "ER=4 THICKNESS=1 MEASURED_FROM=missing", "ER=4 THICKNESS=1 MEASURED_FROM=D",
               "ER=4 THICKNESS=1 HEIGHT=0 MEASURED_FROM=SUBSTRATE"})
           rejected("DIELECTRIC D {" + body + "} CONDUCTOR M {THICKNESS=.1 RPSQ=1}");
         rejected("CONDUCTOR M {THICKNESS=.1 RPSQ=1 MEASURED_FROM=missing}", "unresolved_reference");
         rejected("CONDUCTOR M {THICKNESS=.1 RPSQ=1 MEASURED_FROM=D} DIELECTRIC D {ER=4 IS_CONFORMAL ASSOCIATED_CONDUCTOR=M}", "unresolved_reference");
         rejected("DIELECTRIC D {ER=4 IS_CONFORMAL ASSOCIATED_CONDUCTOR=M TW_T=1e308} CONDUCTOR M {THICKNESS=1e308 RPSQ=1}", "invalid_height");
         rejected("DIELECTRIC D {ER=4 THICKNESS=1} CONDUCTOR D {THICKNESS=.1 RPSQ=1}", "duplicate_layer");
       }},
      {"resolved elevations preserve declaration indices, films, coatings and both via directions",
       [] {
         const auto m = parse(R"(VIA Backwards {FROM=High TO=Low AREA=.02 RPV=1}
           DIELECTRIC Cap {ER=4 THICKNESS=.6 MEASURED_FROM=TOP_OF_CHIP}
           CONDUCTOR High {THICKNESS=.2 RPSQ=.1}
           DIELECTRIC Bulk {THICKNESS=.5 MEASURED_FROM=Base ER=4 DAMAGE_ER=2.7 DAMAGE_THICKNESS=.01}
           DIELECTRIC Spacer {THICKNESS=0 ER=5 SW_T=.03 MEASURED_FROM=TOP_OF_CHIP}
           DIELECTRIC Coat {IS_CONFORMAL ER=2 ASSOCIATED_CONDUCTOR=Low TW_T=.02 SW_T=.01 BW_T=.03}
           CONDUCTOR Low {THICKNESS=.1 RPSQ=.2 MEASURED_FROM=Base}
           DIELECTRIC Base {ER=4 HEIGHT=.1 THICKNESS=.3}
           VIA Contact {FROM=SUBSTRATE TO=Low AREA=.01 RPV=5})");
         using Kind = itf::LayerRef::Kind;
         require(m.declaration_order.size() == 9 && m.declaration_order[0].kind == Kind::kVia && m.declaration_order[1].kind == Kind::kDielectric
                     && m.declaration_order[6].kind == Kind::kConductor && m.declaration_order[6].index == 1,
                 "declarations reordered");
         const auto& stack = m.stack.value();
         require(stack.conductors.size() == 2 && stack.dielectrics.size() == 5 && stack.vias.size() == 2, "resolved layer count");
         require(stack.conductors.front().index == 1 && stack.conductors.back().index == 0, "via direction changed conductor order");
         near(stack.conductors[0].z0, .4);
         near(stack.conductors[0].z1, .5);
         near(stack.conductors[1].z0, .9);
         near(stack.conductors[1].z1, 1.1);
         const auto& bulk = m.dielectrics[1];
         require(bulk.mode == itf::DepositionMode::kMeasuredFrom && bulk.measured_from == "Base", "film reference lost");
         near(bulk.damage_er.value(), 2.7);
         near(bulk.damage_thickness.value(), .01);
         const auto film = [&](std::size_t order) { return stack.dielectrics.at(stack.dielectric_deposition_order.at(order)); };
         near(film(0).z0, .1);
         near(film(1).z0, .37);
         near(film(1).z1, .52);
         near(film(2).z0, .4);
         near(film(2).z1, .4);
         near(film(3).z0, .4);
         near(film(3).z1, .9);
         near(film(4).z0, .9);
         near(film(4).z1, 1.5);
         require(stack.vias[0].index == 1 && stack.vias[1].lower_layer == "Low" && stack.vias[1].upper_layer == "High", "via order");
         near(stack.vias[0].z0, 0);
         near(stack.vias[0].z1, .4);
         near(stack.vias[1].z0, .5);
         near(stack.vias[1].z1, .9);
       }},
      {"overlapping films have independent elevation and deposition order",
       [] {
         const auto m = parse(R"(CONDUCTOR A {THICKNESS=.1 RPSQ=.1}
           DIELECTRIC Bulk {ER=4 THICKNESS=.6 MEASURED_FROM=Base}
           DIELECTRIC Liner {ER=7 THICKNESS=.05 MEASURED_FROM=TOP_OF_CHIP}
           DIELECTRIC Thin {ER=4 THICKNESS=.01}
           DIELECTRIC Base {ER=3 THICKNESS=.3})");
         const auto& stack = m.stack.value();
         near(stack.conductors[0].z0, .9);
         near(stack.dielectrics[2].z0, .3);
         near(stack.dielectrics[3].z0, .31);
         require(stack.dielectrics[2].index == 0 && stack.dielectric_deposition_order.back() == 2, "overlap priority changed");
       }},
      {"layer types preserve the declared device classification",
       [] {
         using Type = itf::LayerType;
         for (const auto& [type, expected] : std::vector<std::pair<std::string, Type>>{{"routing", Type::kRouting},
                                                                                       {"GATE", Type::kGate},
                                                                                       {"FIELD_POLY", Type::kFieldPoly},
                                                                                       {"DIFFUSION", Type::kDiffusion},
                                                                                       {"BUMP", Type::kBump},
                                                                                       {"TRENCH_CONTACT", Type::kTrenchContact},
                                                                                       {"CAPACITOR", Type::kCapacitor},
                                                                                       {"RESISTOR", Type::kResistor}}) {
           auto m = parse("CONDUCTOR M {THICKNESS=.1 RPSQ=.1 LAYER_TYPE=" + type + "}");
           require(m.conductors[0].layer_type == expected, "lost layer type " + type);
         }
         const auto m = parse("VIA V {AREA=.01 RPV=1 LAYER_TYPE=TALL_CONTACT}");
         require(m.vias[0].layer_type == Type::kTallContact, "via classification lost");
         rejected("CONDUCTOR M {THICKNESS=.1 RPSQ=.1 LAYER_TYPE=TALL_CONTACT}", "invalid_value");
       }},
      {"typed via geometry and mutually exclusive resistance declarations",
       [] {
         const auto m = parse("VIA V {WMIN=.2 SMIN=.3 SIDE_TANGENT=-.1 LAYER_TYPE=TRENCH_CONTACT AREA=.04 RHO=.12}");
         const auto& via = m.vias[0];
         near(via.wmin.value(), .2);
         near(via.smin.value(), .3);
         near(via.side_tangent, -.1);
         near(via.resistivity, .12);
         require(via.layer_type == itf::LayerType::kTrenchContact && via.evaluation_issues.size() == 1, "via type or restriction lost");
         for (const std::string other : {"RPV=4", "RPV_VS_AREA {(.01,1)}", "RPV_VS_NUM {(1,2)}"})
           rejected("VIA V {AREA=.01 RHO=.1 " + other + "}", "conflicting_resistance");
         for (const std::string field : {"LAYER_TYPE=TYPO", "SMIN=-1", "WMIN=-1", "SIDE_TANGENT=wrong"}) {
           rejected("VIA V {RPV=1 " + field + "}");
           rejected("CONDUCTOR M {THICKNESS=.1 RPSQ=1 " + field + "}");
         }
       }},
      {"density and width thickness tables are validated and deferred",
       [] {
         const auto result = itf::parse(R"(CONDUCTOR M {THICKNESS=.1 RPSQ=1
           THICKNESS_VS_DENSITY_AND_WIDTH {SI_WIDTHS {.1 .2} SI_DENSITIES {0 .5 1} VALUES {0 .1 0 -.1 0 .1}}})");
         require(result && result.diagnostics.size() == 1 && result.diagnostics.front().code == "unevaluated_model", "missing deferral");
         const auto& issues = result.technology->conductors[0].evaluation_issues;
         require(issues.size() == 1 && issues[0].field == "THICKNESS_VS_DENSITY_AND_WIDTH", "missing evaluation restriction");
         for (const std::string table :
              {"WIDTHS {.1} VALUES {.1}", "WIDTHS {.1} DENSITIES {0 1} VALUES {.1}", "WIDTHS {.2 .1} DENSITIES {0} VALUES {.1 .2}",
               "WIDTHS {.1} DENSITIES {1.1} VALUES {.1}", "WIDTHS {.1} DENSITIES {0} VALUES {-1}", "WIDTHS {.1} SI_WIDTHS {.1} DENSITIES {0} VALUES {.1}"})
           rejected("CONDUCTOR M {THICKNESS=.1 RPSQ=1 THICKNESS_VS_DENSITY_AND_WIDTH {" + table + "}}");
       }},
      {"strict mode enforces complete declarations while compatibility accepts fragments",
       [] {
         const itf::ParseOptions strict{.strict = true};
         const std::string header = "TECHNOLOGY=Demo REFERENCE_DIRECTION=VERTICAL ";
         const std::string metal = "CONDUCTOR M {THICKNESS=.1 WMIN=.1 SMIN=.1 HEIGHT=.4 RPSQ=.2} ";
         const std::string via = "VIA V {FROM=SUBSTRATE TO=M AREA=.01 RPV=.1}";
         const auto result = itf::parse(header + metal + via, strict);
         const auto unknown = itf::parse(header + metal + "VIA V {FROM=M TO=missing AREA=.1 RPV=1}", strict);
         require(!unknown && unknown.diagnostics.back().code == "unresolved_reference", "strict mode accepted an external endpoint");
         require(result && result.diagnostics.empty(), "complete stack rejected in strict mode");
         near(result.technology->stack->conductors[0].z0, .4);
         for (const std::string& input : {"REFERENCE_DIRECTION=GATE " + metal, "TECHNOLOGY=Demo " + metal, header + "CONDUCTOR M {THICKNESS=.1 SMIN=.1 RPSQ=1}",
                                          header + "CONDUCTOR M {THICKNESS=.1 WMIN=.1 RPSQ=1}", header + metal + "VIA V {TO=M AREA=.01 RPV=1}",
                                          header + metal + "VIA V {FROM=M AREA=.01 RPV=1}", header + metal + "VIA V {FROM=SUBSTRATE TO=M WIDTH=.1 RPV=1}"}) {
           require(bool(itf::parse(input)), "abbreviated compatibility input rejected");
           const auto failed = itf::parse(input, "fragment", strict);
           require(!failed && failed.diagnostics.back().code == "missing_field", "missing strict requirement");
         }
       }},
      {"file read errors return diagnostics without exceptions",
       [] {
         const auto directory = std::filesystem::temp_directory_path();
         const auto process = itf::readFile(directory);
         require(!process && !process.diagnostics.empty() && process.diagnostics.front().code == "file_io", "directory did not produce file_io");
       }},
      {"ITF normalized parameters own their data",
       [] {
         auto model = parse("CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 RESISTIVE_ONLY_ETCH=.02 }");
         require(model.conductors.size() == 1, "missing conductor");
         near(model.conductors[0].thickness, .2);
         near(model.conductors[0].sheet_resistance, .12);
         near(model.conductors[0].resistive_only_etch, .02);
       }},
      {"ITF BOM comments and mixed-case keywords parse cleanly",
       [] {
         const auto model = parse(
             "\xef\xbb\xbf$ ignored comment \"unterminated\r\n"
             "cOnDuCtOr \"MiXeD\" { THICKNESS=+2.e-1$ inline comment\n"
             "RPSQ=1.2E-1 } $ trailing garbage {}()\n");
         require(model.conductors[0].name == "MiXeD", "name spelling changed");
         near(model.conductors[0].thickness, .2);
         near(model.conductors[0].sheet_resistance, .12);
       }},
      {"ITF block modifiers retain table effect and order",
       [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {
             WIDTHS {.1 .2} RESISTIVE_ONLY SPACINGS {.1 .2 .3}
             VALUES {( .001, .002, .003 ) { .004 .005 .006 }}
           }
           ETCH_VS_WIDTH_AND_SPACING CAPACITIVE_ONLY {WIDTHS {.1} VALUES {.007}}
         })");
         const auto& tables = model.conductors[0].etch_tables;
         require(tables.size() == 2, "table count changed");
         require(tables[0].effect == itf::EffectDomain::kResistance, "inner modifier lost");
         require(tables[1].effect == itf::EffectDomain::kCapacitance, "prefix modifier lost");
         near(tables[0].table.query(.2, .3).value(), .006);
         near(tables[0].table.query(.15, .15).value(), .003);
       }},
      {"ITF end-of-file diagnostic points past trailing comments",
       [] {
         const std::string text
             = "\xef\xbb\xbf"
               "CONDUCTOR M1 {\r\nTHICKNESS=.2 RPSQ=.12 // missing brace\r\n";
         const auto result = itf::parse(text, "itf-eof.fixture");
         require(!result && result.diagnostics.size() == 1, "missing syntax diagnostic");
         const auto& diagnostic = result.diagnostics.front();
         require(diagnostic.code == "syntax_error", "wrong error classification");
         require(diagnostic.begin.line == 3 && diagnostic.begin.column == 1 && diagnostic.begin.offset == text.size(), "incorrect EOF location");
       }},
      {"ITF nested tables enforce the configured delimiter limit",
       [] {
         itf::ParseOptions options;
         options.max_nesting = 3;
         const std::string text = "CONDUCTOR M1 {THICKNESS=.2 RPSQ_VS_SI_WIDTH {(.1,.12) (.2,.24)}}";
         require(static_cast<bool>(itf::parse(text, "nesting.fixture", options)), "allowed nesting rejected");
         options.max_nesting = 2;
         const auto result = itf::parse(text, "nesting.fixture", options);
         require(!result && result.diagnostics.front().begin.offset == text.find('('), "nesting error is not at opening delimiter");
       }},
      {"ITF numeric tokens are consumed completely",
       [] {
         for (const std::string number : {"+-2", "1e+", "1e999", "1.2.3", ".", "+", "0.12ohm", "0x1p-1"})
           rejected("CONDUCTOR M1 {THICKNESS=.2 RPSQ=" + number + "}", "invalid_number");
         std::string nul = "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12";
         nul.push_back('\0');
         nul += "9}";
         rejected(nul);
       }},
      {"ITF syntax failures retain ranges and publish no partial document",
       [] {
         const std::string text
             = "\xef\xbb\xbf"
               "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12}\r\n"
               "CONDUCTOR M2 {THICKNESS=.2 RPSQ=1e+}";
         const auto result = itf::parse(text, "range.fixture");
         require(!result && result.diagnostics.size() == 1, "failed parse published a document");
         const auto& diagnostic = result.diagnostics.front();
         require(diagnostic.code == "invalid_number" && diagnostic.source_name == "range.fixture", "lost lexical diagnostic");
         require(diagnostic.begin.line == 2 && diagnostic.begin.column == 33 && diagnostic.begin.offset == text.find("1e+")
                     && diagnostic.end.offset == text.find("1e+") + 3,
                 "numeric diagnostic range changed");
         const auto valid = itf::parse("CONDUCTOR \"CAPACITIVE_ONLY\" {THICKNESS=.1 RPSQ=.12}");
         require(static_cast<bool>(valid), "failed parse contaminated the next call");
         require(valid.technology->conductors.front().name == "CAPACITIVE_ONLY", "keyword name changed");
       }},
      {"ITF malformed structure cannot be ignored",
       [] {
         for (const std::string text : {
                  "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 RESISTIVE_ONLY}",
                  "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 VALUES {(RPSQ=.1)}}",
                  "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12}}",
                  "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12} \"unterminated",
              }) {
           rejected(text);
         }
         rejected("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH_VS_WIDTH_AND_SPACING {RESISTIVE_ONLY CAPACITIVE_ONLY WIDTHS {.1} VALUES {.01}}}", "invalid_option");
       }},
      {"ITF syntax retains unsupported table declarations for model diagnostics",
       [] {
         const std::string text
             = "VIA V1 {AREA=.01 RPV=4 ETCH_VS_CONTACT_AND_GATE_SPACINGS CAPACITIVE_ONLY {"
               "NUMBER_OF_TABLES=1 T1 {CONTACT_TO_CONTACT_SPACINGS {.1} GATE_TO_CONTACT_SPACINGS {.1} VALUES {0}}}}";
         const auto result = itf::parse(text);
         require(static_cast<bool>(result), "known via geometry prevented document loading");
         require(!result.diagnostics.empty(), "unavailable evaluation model was not diagnosed");
       }},
      {"legacy non-ITF syntax and aliases are rejected",
       [] {
         for (const std::string input : {
                  "metal M1 { Thickness .2 Resistance .12 }",
                  "units { length 1nm } metal M1 { Thickness 200 Resistance 120 }",
                  "via V1 { Area .01 Resistance 4 }",
                  "CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 } metal M2 { Thickness .2 Resistance .12 }",
                  "CONDUCTOR M1 { THICKNESS=.2 RESISTANCE=.12 }",
                  "CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 TNOM=25 }",
                  "CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 COEFF_RT1=.003 }",
                  "CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 WIDTH_ADJUST=.02 }",
                  "VIA V1 { AREA=.01 RESISTANCE=4 }",
                  "VIA V1 { AREA=.01 RPV=4 LOWERLAYER=M1 UPPERLAYER=M2 }",
                  "DIELECTRIC D1 { THICKNESS=.5 ER=4 ABOVE=SUB } CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 }",
                  "DIELECTRIC D1 { THICKNESS=.5 CONSTANT=4 } CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 }",
                  "DIELECTRIC D1 { THICKNESS=.5 EPSILON=4 } CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 }",
                  "VIAMODEL V1 { AREA=.01 RPV=4 } CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 }",
              }) {
           rejected(input);
         }
         const auto result = itf::parse("metal M1 { Thickness .2 Resistance .12 }", "legacy.fixture");
         require(!result && !result.diagnostics.empty() && result.diagnostics.front().message.find("only ITF process files are supported") != std::string::npos,
                 "non-ITF input did not report ITF-only diagnostic");
       }},
      {"BOM comments and quoted keyword layer names",
       [] {
         auto itf = parse("\xef\xbb\xbf// CONDUCTOR X { RPSQ=5 }\nCONDUCTOR \"CONDUCTOR\" { THICKNESS=.2 RPSQ=.12 }");
         require(itf.conductors[0].name == "CONDUCTOR", "quoted name changed");
         near(itf.conductors[0].sheet_resistance, .12);
       }},
      {"via-only ITF documents",
       [] {
         near(parse("VIA V1 { AREA=.01 RPV=4 }").vias[0].area, .01);
         const auto table = parse("VIA V1 { RPV_VS_AREA {(.01,4) (.03,2)} }");
         require(table.vias.size() == 1 && table.vias[0].name == "V1", "via table lost");
         near(table.vias[0].resistance_by_area.queryReciprocal(.02).value(), 8.0 / 3.0);
       }},
      {"ITF dollar comments before via-only documents",
       [] {
         for (const std::string prefix : {"$ \"unmatched\n", "$ CONDUCTOR fake {THICKNESS=3 RPSQ=4}\n"}) {
           const auto table = parse(prefix + "VIA V1 {RPV_VS_AREA {(.01,4)(.02,8)}}");
           require(table.vias.size() == 1 && table.vias[0].name == "V1", "comment changed via declarations");
           near(table.vias[0].resistance_by_area.queryReciprocal(.02).value(), 8);
           const auto scalar = parse(prefix + "VIA V1 {WIDTH=.1 RPV=4}");
           near(scalar.vias[0].resistance, 4);
           near(scalar.vias[0].area, .01);
         }
       }},
      {"keyword reference names parse cleanly",
       [] {
         auto m = parse("TECHNOLOGY=THICKNESS VIA V1 { FROM=AREA TO=THICKNESS AREA=.01 RPV=4 }");
         require(m.vias[0].from_layer == "AREA", "reference name lost");
         auto c = parse("DIELECTRIC AREA {THICKNESS=1 ER=4} CONDUCTOR M1 {THICKNESS=.2 RPSQ=.1 MEASURED_FROM=AREA}");
         near(c.conductors[0].sheet_resistance, .1);
       }},
      {"dielectric surface fields load in ITF",
       [] {
         const std::string input = "DIELECTRIC D1 { THICKNESS=.1 ER=3.9 SW_T=.01 TW_T=.02 MEASURED_FROM=TOP_OF_CHIP } CONDUCTOR M1 { THICKNESS=.1 RPSQ=.12 }";
         auto m = itf::parse(input, "surface.fixture");
         require(static_cast<bool>(m), "ITF dielectric surface fields rejected");
         near(m.technology->conductors[0].etch, 0);
       }},
      {"deferred polynomial models still validate their fields",
       [] {
         const std::string prefix = "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 POLYNOMIAL_BASED_THICKNESS_VARIATION {";
         for (const std::string body : {
                  "BOGUS=1",
                  "DENSITY_POLYNOMIAL_ORDERS {0} DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1}",
                  "DENSITY_POLYNOMIAL_ORDERS {0 0} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1 .2}",
                  "DENSITY_POLYNOMIAL_ORDERS {1.5} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1}",
                  "DENSITY_POLYNOMIAL_ORDERS {0 1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1}",
                  "DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0} WIDTH_RANGES {.1} POLYNOMIAL_COEFFICIENTS {.1}",
                  "DENSITY_POLYNOMIAL_ORDERS=broken WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1}",
              })
           rejected(prefix + body + "}}");
       }},
      {"deferred tables reject malformed numbers and shapes",
       [] {
         for (const std::string field :
              {"RPV_VS_NUM=broken", "RPV_VS_NUM {1}", "RPV_VS_NUM {BOGUS=1}", "ETCH_VS_CONTACT_AND_GATE_SPACINGS CAPACITIVE_ONLY {BOGUS=1}",
               "ETCH_VS_CONTACT_AND_GATE_SPACINGS CAPACITIVE_ONLY {NUMBER_OF_TABLES=2 T1 {"
               "CONTACT_TO_CONTACT_SPACINGS {.1} GATE_TO_CONTACT_SPACINGS {.1} VALUES {0}}}"})
           rejected("VIA V1 {AREA=.01 RPV=4 " + field + "}");
         for (const std::string field : {"THICKNESS_VS_DENSITY=broken", "THICKNESS_VS_DENSITY {(.1,.2,.3)}", "BOTTOM_THICKNESS_VS_SI_WIDTH {BOGUS=1}",
                                         "DENSITY_BOX_WEIGHTING_FACTOR {1}", "WIDTH_SI_VS_WIDTH_AND_SPACING {WIDTHS {.1} VALUES {broken=1}}"})
           rejected("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 " + field + "}");
       }},
      {"top etch declarations load with explicit evaluation restrictions",
       [] {
         const auto model = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH_VS_WIDTH_AND_SPACING ETCH_FROM_TOP {WIDTHS {.1} VALUES {.01}}}");
         require(model.conductors[0].evaluation_issues.size() == 1, "top etch lost its evaluation restriction");
         rejected("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH_VS_WIDTH_AND_SPACING ETCH_FROM_TOP {WIDTHS {.1 .2} VALUES {.01}}}");
         rejected("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH_VS_WIDTH_AND_SPACING ETCH_FROM_TOP CAPACITIVE_ONLY {WIDTHS {.1} VALUES {.01}}}", "invalid_option");
       }},
      {"valid deferred tables retain optional fields and repeated records",
       [] {
         parse(
             "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 POLYNOMIAL_BASED_THICKNESS_VARIATION {"
             "SI_DENSITY_POLYNOMIAL_ORDERS {1 0} SI_WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1 .2} "
             "DENSITY_BOUNDS_VS_WIDTH {(.1 .2 .8)} THICKNESS_BOUNDS {.1 .3}}}");
         const auto via = parse("VIA V1 {RPV_VS_NUM {(1,4) (2,2)}}");
         require(via.vias[0].evaluation_issues.size() == 1, "via count model restriction lost");
       }},
      {"ITF layer metadata and density settings do not prevent loading",
       [] {
         auto model = parse(
             "USE_SI_DENSITY=YES CONDUCTOR G1 {LAYER_TYPE=GATE THICKNESS=.1 RPSQ=4 GATE_TO_CONTACT_SMIN=.05 SMIN=.06}"
             "CONDUCTOR D1 {LAYER_TYPE=DIFFUSION THICKNESS=.2 RPSQ=5}");
         require(model.conductors.size() == 2, "device conductor lost");
         require(model.globals.use_si_density == true, "density setting lost");
         require(model.conductors[0].layer_type == itf::LayerType::kGate && model.conductors[1].layer_type == itf::LayerType::kDiffusion, "layer types lost");
         near(model.conductors[0].sheet_resistance, 4);
         near(model.conductors[0].smin, .06);
         near(model.conductors[1].smin, 0);
         rejected("USE_SI_DENSITY=MAYBE CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12}", "invalid_value");
         rejected("USE_SI_DENSITY=YES USE_SI_DENSITY=NO CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12}", "duplicate_field");
       }},
      {"ITF optional via reference area survives loading",
       [] {
         const auto model = parse("VIA contact {FROM=SUBSTRATE TO=M1 RPV=.001}");
         require(model.vias.size() == 1 && model.vias[0].area < 0, "absent area was invented");
         near(model.vias[0].resistance, .001);
         rejected("VIA contact {AREA=0 RPV=.001}", "invalid_value");
         rejected("VIA contact {AREA=-1 RPV=.001}", "invalid_value");
       }},
      {"polynomial declarations retain coefficients and geometry without a blanket rejection",
       [] {
         const auto result = itf::parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 SIDE_TANGENT=.1
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {0 1} WIDTH_POLYNOMIAL_ORDERS {0}
             WIDTH_RANGES {.1} POLYNOMIAL_COEFFICIENTS {0 .1} POLYNOMIAL_COEFFICIENTS {0 .2}
           }
         })");
         require(static_cast<bool>(result), "known physical records rejected while reading");
         std::size_t limitations = 0;
         for (const auto& diagnostic : result.diagnostics)
           limitations += diagnostic.code == "unevaluated_model" && diagnostic.severity == itf::Severity::kWarning;
         require(limitations == 0, "implemented geometry was marked unevaluated");
         require(result.technology->conductors[0].thickness_polynomial.has_value(), "normalized polynomial missing");
         near(result.technology->conductors[0].side_tangent, .1);
         const auto& coefficients = result.technology->conductors[0].thickness_polynomial->coefficients;
         require(coefficients.size() == 2, "repeated coefficient records lost");
         near(coefficients[0].back(), .1);
         near(coefficients[1].back(), .2);
       }},
      {"implicit density bounds collect positive extrema across all unqualified etch tables",
       [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} VALUES {0 0}}
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.2 .4} VALUES {0 0}}
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2 .5} SPACINGS {.05 .3} VALUES {0 0 0 0}}
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {1}
           }})");
         const auto& polynomial = model.conductors[0].thickness_polynomial;
         require(polynomial && polynomial->bounds_source == itf::DensityBoundsSource::kEtchTable && polynomial->etch_density_bounds,
                 "missing implicit etch bounds");
         const auto& bounds = *polynomial->etch_density_bounds;
         near(bounds.minimum_width, .1);
         near(bounds.maximum_width, .5);
         near(bounds.minimum_spacing, .05);
         near(bounds.maximum_spacing, .4);
       }},
      {"global density basis is resolved after every conductor declaration",
       [] {
         const std::string body
             = "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 POLYNOMIAL_BASED_THICKNESS_VARIATION {"
               "DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1}}}";
         for (const std::string& input : {"USE_SI_DENSITY=YES " + body, body + " USE_SI_DENSITY=YES"}) {
           const auto model = parse(input);
           const auto& polynomial = *model.conductors[0].thickness_polynomial;
           require(polynomial.density_basis == itf::GeometryBasis::kFabricated && polynomial.width_basis == itf::GeometryBasis::kDrawn,
                   "global density switch also changed width or depended on declaration order");
         }
         for (const std::string prefix :
              {"SI_DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0}", "DENSITY_POLYNOMIAL_ORDERS {1} SI_WIDTH_POLYNOMIAL_ORDERS {0}"}) {
           const auto local = "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 POLYNOMIAL_BASED_THICKNESS_VARIATION {" + prefix + " POLYNOMIAL_COEFFICIENTS {.1}}}";
           parse(local);
           parse(local + " USE_SI_DENSITY=NO");
           rejected(local + " USE_SI_DENSITY=YES", "conflicting_geometry_basis");
         }
       }},
      {"polynomial constraints reject invalid bounds orders and competing thickness models",
       [] {
         const std::string base
             = "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 POLYNOMIAL_BASED_THICKNESS_VARIATION {"
               "DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1} ";
         for (const std::string bound : {"DENSITY_BOUNDS_VS_WIDTH {(.1,-.1,.9)}", "DENSITY_BOUNDS_VS_WIDTH {(.1,0,1.1)}", "THICKNESS_BOUNDS {-.1 .3}",
                                         "THICKNESS_BOUNDS {.2 .3}", "THICKNESS_BOUNDS {.1 .2}"})
           rejected(base + bound + "}}");
         for (const std::string field : {"THICKNESS_VS_DENSITY {(.1,.2)}", "THICKNESS_VS_WIDTH_AND_SPACING {WIDTHS {.1} VALUES {.1}}"})
           rejected(base + "} " + field + "}", "conflicting_thickness");
         rejected(
             "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 POLYNOMIAL_BASED_THICKNESS_VARIATION {"
             "DENSITY_POLYNOMIAL_ORDERS {1e20} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1}}}");
       }},
      {"polynomial density accepts one physical window with unit weight",
       [] {
         const std::string polynomial = R"(POLYNOMIAL_BASED_THICKNESS_VARIATION {
           DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {1}
           DENSITY_BOUNDS_VS_WIDTH {(.1,0,1)}})";
         for (const std::string& fields : {"DENSITY_BOX_WEIGHTING_FACTOR {(20,1)} " + polynomial, polynomial + " DENSITY_BOX_WEIGHTING_FACTOR {(20,1)}"}) {
           const auto model = parse("HALF_NODE_SCALE_FACTOR=.9 CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12 " + fields + "}");
           const auto& conductor = model.conductors[0];
           near(conductor.thickness_polynomial->density_window, 20);
           require(conductor.evaluation_issues.empty(), "supported density window is still deferred");
         }
         const auto nominal = parse("CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12 " + polynomial + "}");
         near(nominal.conductors[0].thickness_polynomial->density_window, 50);
         for (const std::string rows : {"(20,.5)", "(20,1) (30,1)", "(0,1)", "(-1,1)", "(501,1)"})
           rejected("CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12 " + polynomial + " DENSITY_BOX_WEIGHTING_FACTOR {" + rows + "}}");
       }},
      {"loaded technologies own their names and values",
       [] {
         std::string input = "DIELECTRIC D1 {THICKNESS=.1 ER=4 SW_T=.01 TW_T=.02} CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12}";
         const auto result = itf::parse(input);
         require(static_cast<bool>(result), "source document rejected");
         input.assign(input.size(), 'x');
         const auto& dielectric = result.technology->dielectrics[0];
         require(dielectric.name == "D1", "dielectric name lost");
         near(dielectric.sw_t, .01);
         near(dielectric.tw_t, .02);
         near(result.technology->conductors[0].thickness, .1);
       }},
      {"non-square matrix preserves row direction",
       [] {
         auto model = parse(R"(CONDUCTOR M1 { THICKNESS=.2 RHO_VS_SI_WIDTH_AND_THICKNESS {
           WIDTH {.1 .2 .3} THICKNESS {.1 .2} VALUES {(1,2,3) (4,5,6)} } })");
         near(model.conductors[0].resistivity_by_width_thickness.query(.2, .3).value(), 6.0);
         near(model.conductors[0].resistivity_by_width_thickness.query(.15, .15).value(), 3.0);
       }},
      {"single-axis tables remain usable",
       [] {
         auto model = parse(R"(CONDUCTOR M1 { THICKNESS=.2 RPSQ_VS_WIDTH_AND_SPACING {
           SPACINGS {.1 .3} VALUES {.1 .3} } })");
         near(model.conductors[0].sheet_resistance_by_width_spacing.query(200, .2).value(), .2);
       }},
      {"fractional thickness values load cleanly",
       [] {
         auto model = parse(R"(CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12
           THICKNESS_VS_WIDTH_AND_SPACING {WIDTHS {.1} VALUES {.1}} })");
         near(model.conductors[0].thickness_change_tables[0].table.query(.1, 0).value(), .1);
       }},
      {"file extension does not block valid ITF content",
       [] {
         const ircx::test::TemporaryDirectory directory("ircx-parser");
         for (const auto& filename : {"process.itf", "process.txt", "process"}) {
           const auto path = directory.path() / filename;
           {
             std::ofstream stream(path);
             stream << "CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 }";
           }
           const auto result = itf::readFile(path);
           require(static_cast<bool>(result), "ITF content failed for neutral extension");
         }
       }},
      {"diagnostics retain source positions after BOM",
       [] {
         const std::string text
             = "\xef\xbb\xbf"
               "CONDUCTOR M1 {\n  THICKNESS=2.0ohm\n  RPSQ=.12\n}";
         const auto result = itf::parse(text, "position.fixture");
         require(!result && result.diagnostics.back().code == "invalid_number", "missing numeric diagnostic");
         const auto& begin = result.diagnostics.back().begin;
         require(begin.line == 2 && begin.column == 13 && begin.offset == text.find("2.0ohm"), "incorrect source position");
       }},
      {"concurrent parsers have independent state",
       [] {
         std::vector<std::future<void>> tasks;
         for (int i = 0; i < 12; ++i)
           tasks.push_back(std::async(std::launch::async, [i] {
             for (int n = 0; n < 20; ++n) {
               rejected(i % 2 ? "CONDUCTOR M1 { THICKNESS=.1 RPSQ=broken }" : "CONDUCTOR M1 { THICKNESS=.1 RPSQ=1e+ }");
               const auto m = parse("CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12}");
               near(m.conductors[0].sheet_resistance, .12);
             }
           }));
         for (auto& task : tasks)
           task.get();
       }},
      {"empty comment-only and irrelevant documents rejected",
       [] {
         rejected("");
         rejected("# technology\n");
         rejected("DIELECTRIC D0 { THICKNESS=.1 ER=3.9 }");
       }},
      {"broken ITF syntax fails cleanly",
       [] {
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12");
         rejected("CONDUCTOR M1 { THICKNESS=broken RPSQ=.12 }");
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 } trailing_garbage");
       }},
      {"duplicate declarations and invalid tables rejected",
       [] {
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 } CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 }");
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ=.1 RPSQ=.2 }");
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ_VS_WIDTH_AND_SPACING { WIDTHS {.1 .2} SPACINGS {.1 .2} VALUES {1 2 3} } }");
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ_VS_SI_WIDTH { (.2,.1) (.1,.2) } }");
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ_VS_SI_WIDTH { (.1,.1) (.1,.2) } }");
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ_VS_WIDTH_AND_SPACING { WIDTHS {} VALUES {} } }");
       }},
      {"finite and positive value validation",
       [] {
         rejected("CONDUCTOR M1 { THICKNESS=2ohm RPSQ=.12 }");
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ=1e999 }");
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ=NaN }");
         rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ=-1 }");
       }},
      {"invalid resistance declarations remain read errors",
       [] {
         rejected("CONDUCTOR M1 {THICKNESS=.2}", "missing_resistance");
         rejected("CONDUCTOR M1 {THICKNESS=.2 RHO=.02 RPSQ=.1}", "conflicting_resistance");
         rejected("VIA V1 {AREA=.01 RPV=4 RPV_VS_AREA {(.01,4)}}", "conflicting_resistance");
         rejected("VIA V1 {AREA=.01 RPV=4 FROM=M1 M2 TO=M3}");
       }},
      {"unknown properties cannot silently disappear", [] { rejected("CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 TYPO_ETCH=.02 }"); }},
      {"valid parse after rejected input",
       [] {
         rejected("CONDUCTOR M1 {");
         near(parse("CONDUCTOR M1 { THICKNESS=.2 RPSQ=.12 }").conductors[0].sheet_resistance, .12);
       }},
  };
  return ircx::test::runTests(tests);
}
