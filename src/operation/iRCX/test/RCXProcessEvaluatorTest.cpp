#include "support/TestSupport.hpp"

#include <cmath>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>

#include "ircx/process/Evaluator.hpp"
#include "ircx/itf/Reader.hpp"
#include "ircx/process/SpatialEvaluator.hpp"
#include "ircx/process/ThicknessEvaluator.hpp"

using namespace ircx;
using namespace ircx::process;
namespace {
void near(double actual, double expected)
{
  ircx::test::requireNear(actual, expected);
}
template <class T>
const T& checked(const Result<T>& result)
{
  if (!result)
    throw std::runtime_error(result.error);
  return *result;
}
void near(const Result<double>& result, double expected)
{
  near(checked(result), expected);
}
itf::Technology parse(const std::string& text)
{
  auto result = itf::parse(text);
  if (!result) throw std::runtime_error(result.diagnostics.back().message);
  return std::move(*result.technology);
}
template <class Operation>
void rejects(Operation operation)
{
  auto result = operation();
  if constexpr (requires {
                  result.error;
                  static_cast<bool>(result);
                }) {
    if (result || result.error.empty())
      throw std::runtime_error("invalid evaluation accepted or diagnostic missing");
  } else {
    throw std::runtime_error("evaluation must return a checked result");
  }
}
}
int main()
{
  using Test = ircx::test::TestCase;
  const std::vector<Test> tests{
      {"coverage resistance uses drawn cut orientation, centered enclosures and area fallback",
       [] {
         const auto model = parse(R"(VIA V {AREA=.02 RPV_VS_AREA {(.01 8)(.04 2)}
             RPV_VS_COVERAGE {VIA_SIZE {.1 .2} COV_X {.2 .4} COV_Y {.3 .5} VALUES {1 3 5 7}}})");
         const auto& via = model.vias[0];
         near(queryViaCoverageResistance(via, {.1, .2, CoverageBox{.4, .4}, CoverageBox{.3, .6}}), 4);
         near(queryViaCoverageResistance(via, {.2, .1, CoverageBox{.5, .2}, CoverageBox{.6, .2}}), 3);
         near(queryViaCoverageResistance(via, {.1, .2, CoverageBox{1, 1}, CoverageBox{1, 1}}), 7);
         near(queryViaCoverageResistance(via, {.2, .2}), 2);
         rejects([&] { return queryViaCoverageResistance(via, {.1, .2, CoverageBox{.4, .3}}); });
         rejects([&] { return queryViaCoverageResistance(via, {.1, .2, CoverageBox{NAN, .3}, CoverageBox{.4, .3}}); });
         rejects([&] { return queryViaResistance(via, .02); });
         rejects([&] { return evaluateViaResistance(via, .1, .2, 25, 25); });
         rejects([&] { return validateProcessEvaluation(model, itf::EffectDomain::kResistance); });
         rejects(
             [&] { return validateProcessEvaluation(model, itf::EffectDomain::kResistance, itf::EvaluationStage::kExtraction, CapacitanceScope::kWiresOnly); });
         test::require(bool(validateProcessEvaluation(model, itf::EffectDomain::kCapacitance)), "coverage blocked capacitance");
       }},
      {"paired coverage tables use the smaller resistance in the requested geometry basis",
       [] {
         const auto model = parse(R"(VIA V {AREA=.01 RPV=10
            RPV_VS_SI_COVERAGE UPPER_LAYER_ONLY {VIA_SIZE {.1 .1} COV_X {.2 .4} COV_Y {.2} VALUES {8 4}}
            RPV_VS_SI_COVERAGE LOWER_LAYER_ONLY {VIA_SIZE {.1 .1} COV_X {.2 .4} COV_Y {.2} VALUES {7 2}}})");
         const auto& via = model.vias[0];
         ViaCoverageQuery query{.1, .1, CoverageBox{.3, .2}, CoverageBox{.2, .2}, true};
         near(queryViaCoverageResistance(via, query), 6);
         query.lower->x = .4;
         near(queryViaCoverageResistance(via, query), 2);
         query.post_etch = false;
         rejects([&] { return queryViaCoverageResistance(via, query); });
         rejects([&] { return evaluateViaResistance(via, .1, .1, 25, 25); });
         rejects([&] { return validateProcessEvaluation(model, itf::EffectDomain::kResistance); });
       }},
      {"classified via resistance requires a known mode and both classes",
       [] {
         const auto model = parse(R"(VIA V {AREA=.01 RPV=10 VIA_COVERAGE {VIA_SIZE {.1 .2 .1 .2} {
            MODE {LANDING (1 2 3 4 5 6) COVERAGE (1 2 3 4 5 6) RPV (1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16)}
            MODE COVERAGE HORIZONTAL {LANDING (1 2 3 4 5 6) COVERAGE (1 2 3 4 5 6)}
         }}})");
         const auto& via = model.vias[0];
         const auto& modes = via.coverage[0].modes;
         near(queryClassifiedViaResistance(modes[0], CoverageClass::kQuarter, CoverageClass::kSemi), 7);
         rejects([&] { return queryClassifiedViaResistance(modes[1], CoverageClass::kFull, CoverageClass::kFull); });
         rejects([&] { return evaluateViaResistance(via, .1, .1, 25, 25); });
         rejects([&] { return validateProcessEvaluation(model, itf::EffectDomain::kResistance); });
       }},
      {"ILD elevation variation leaves wire thickness and resistance unchanged",
       [] {
         const std::string input = R"(TECHNOLOGY=Stack REFERENCE_DIRECTION=VERTICAL
           CONDUCTOR M {THICKNESS=.2 WMIN=.1 SMIN=.1 RHO=.02
             POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {0}}
             ILD_VS_WIDTH_AND_SPACING {DIELECTRIC=D WIDTHS {.1} SPACINGS {.1} THICKNESS_CHANGES {.1}}}
           DIELECTRIC D {ER=4 THICKNESS=.5})";
         for (bool strict : {false, true}) {
           const auto parsed = itf::parse(input, {.strict = strict});
           test::require(bool(parsed), "invalid ILD fixture");
           const auto& model = *parsed.technology;
           const auto& wire = model.conductors.front();
           const WireGeometryQuery drawn{.1, .1, .1};
           test::require(bool(validateProcessEvaluation(model, itf::EffectDomain::kCapacitance, itf::EvaluationStage::kNominalStack)), "ILD blocked stack");
           test::require(bool(validateProcessEvaluation(model, itf::EffectDomain::kResistance)), "ILD blocked resistance");
           near(evaluateWireResistance(wire, drawn, 1, 25, 25), 1);
           const auto cap = validateProcessEvaluation(model, itf::EffectDomain::kCapacitance);
           const auto geometry = evaluateWireGeometry(wire, drawn, itf::EffectDomain::kCapacitance);
           if (strict) {
             test::require(!cap && !geometry && cap.error.find("ILD_VS_WIDTH_AND_SPACING") != std::string::npos, "strict ILD guard lost");
           } else {
             test::require(bool(cap), "compatible ILD blocked capacitance");
             near(checked(geometry).thickness, .2);
           }
         }
       }},
      {"directional and color-dependent etch never enter ordinary wire evaluation",
       [] {
         const auto model = parse(R"(REFERENCE_DIRECTION=VERTICAL CONDUCTOR R {THICKNESS=.2 RPSQ=1
           ETCH_VS_WIDTH_AND_SPACING RESISTIVE_ONLY PARALLEL_TO_REFERENCE {WIDTHS {.1} SPACINGS {.1} VALUES {.01}}
           ETCH_VS_WIDTH_AND_SPACING {RESISTIVE_ONLY PERPENDICULAR_TO_REFERENCE WIDTHS {.1} SPACINGS {.1} VALUES {.02}}}
           CONDUCTOR C {THICKNESS=.2 RPSQ=1 ETCH_VS_WIDTH_AND_SPACING CAPACITIVE_ONLY {
             NUMBER_OF_MASKS=2 MASKS(1,1)(1,2)(2,1)(2,2) {WIDTHS {.1} SPACINGS {.1} VALUES {.02}}}})");
         const auto& r = model.conductors[0];
         const auto& c = model.conductors[1];
         test::require(r.etch_tables[0].orientation == itf::Orientation::kVertical, "reference not resolved");
         near(checked(evaluateWireGeometry(r, {.2}, itf::EffectDomain::kCapacitance)).width, .2);
         near(evaluateWireResistance(c, {.2}, 1, 25, 25), 5);
         rejects([&] { return evaluateWireResistance(r, {.2}, 1, 25, 25); });
         rejects([&] { return evaluateWireGeometry(c, {.2}, itf::EffectDomain::kCapacitance); });
         const std::vector<WireGeometryInput> wires{{&r, 0, .2, {{0, 1}}}};
         rejects([&] { return evaluateResistanceEtchProfiles(wires); });
       }},
      {"local sidewalls and film physics are isolated to capacitance",
       [] {
         const auto model = parse(R"(DIELECTRIC D {ER=5 THICKNESS=.4 ER_VS_SI_SPACING {(.1 3)(.2 4)}}
            CONDUCTOR M {THICKNESS=.2 RPSQ=1 SIDE_TANGENT_VS_SI_WIDTH_AND_SPACING {WIDTHS {.1} SPACINGS {.1} VALUES {-.1}}})");
         const auto& wire = model.conductors[0];
         near(evaluateWireResistance(wire, {.2}, 1, 25, 25), 5);
         rejects([&] { return evaluateWireGeometry(wire, {.2}, itf::EffectDomain::kCapacitance); });
         const auto& film = model.dielectrics.front();
         near(queryDielectricPermittivity(film, .1), 3);
         near(queryDielectricPermittivity(film, .15), 4);
         near(queryDielectricPermittivity(film, .5), film.er);
         rejects([&] { return queryDielectricPermittivity(film, -1); });
         const auto status = validateProcessEvaluation(model, itf::EffectDomain::kCapacitance);
         test::require(!status && status.error.find("ER_VS_SI_SPACING") != std::string::npos, "lost dielectric restriction");
         test::require(bool(validateProcessEvaluation(model, itf::EffectDomain::kResistance)), "film blocked resistance");
       }},
      {"stack evaluation guards both through-substrate domains",
       [] {
         auto model = parse(R"(CONDUCTOR A {THICKNESS=.1 RPSQ=1}
           TSV T {FROM=A TO=B AREA=1 RHO=.1 THICKNESS=10 INSULATION_ER=4 INSULATION_THICKNESS=.2 T0=40 CRT1=.01}
           CONDUCTOR B {THICKNESS=.1 RPSQ=1})");
         near(queryTsvResistance(model.tsvs.front(), 60), 1.2);
         rejects([&] { return queryTsvResistance(model.tsvs.front(), NAN); });
         for (auto domain : {itf::EffectDomain::kCapacitance, itf::EffectDomain::kResistance}) {
           const auto status = validateProcessEvaluation(model, domain);
           test::require(!status && status.error.find("TSV") != std::string::npos, "missing TSV guard");
         }
         model.tsvs.clear();
         rejects([&] { return validateProcessEvaluation(model, itf::EffectDomain::kResistance, itf::EvaluationStage::kNominalStack); });
       }},
      {"interval etch advances each side through ordered tables before the scalar", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.1 RHO=.012 ETCH=.01
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.1 .3} VALUES {.01 .03}}
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.14 .18} VALUES {.005 .015}}})");
         const auto* conductor = &model.conductors[0];
         // The outer neighbors set the widths seen by the second table.
         const std::vector<WireGeometryInput> wires{
             {conductor, -.3, .2, {{0,1,kNoWireNeighbor,1}}}, {conductor, 0, .2, {{0,1,0,2}}},
             {conductor, .5, .2, {{0,1,1,3}}}, {conductor, .8, .2, {{0,1,2,kNoWireNeighbor}}}};
         const auto profiles = evaluateWireEtchProfiles(wires, itf::EffectDomain::kResistance);
         const auto& master = checked(profiles)[1][0];
         near(master.geometry.width, .12);
         near(master.lower_spacing, .16);
         near(master.upper_spacing, .40);
         near(master.geometry.center_shift, -.01);
         const auto geometry = evaluateWireGeometry(model.conductors[0], {.2,.1,.3}, itf::EffectDomain::kResistance);
         near(checked(geometry).width, .12);
         near(checked(geometry).thickness, .1);
       }},
      {"interval geometry requires the requested density basis and positive thickness", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.1 RHO=.012
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             SI_DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0}
             POLYNOMIAL_COEFFICIENTS {-2} DENSITY_BOUNDS_VS_WIDTH {(.2 0 1)}}})");
         const auto& conductor = model.conductors[0];
         rejects([&] { return evaluateWireGeometry(conductor, {.2,-1,-1,.25}, itf::EffectDomain::kResistance); });
         rejects([&] { return evaluateWireGeometry(conductor, {.2,-1,-1,0,.75}, itf::EffectDomain::kResistance); });
         const auto valid = evaluateWireGeometry(conductor, {.2,-1,-1,.75,.25}, itf::EffectDomain::kResistance);
         near(checked(valid).thickness, .05);
       }},
      {"interval sidewalls must fit occupied gaps after thickness finalization", [] {
         for (const std::string tangent : {".1", "-.1"}) {
           const auto model = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 SIDE_TANGENT=" + tangent + "}");
           const auto& conductor = model.conductors[0];
           rejects([&] { return evaluateWireGeometry(conductor, {.2,.005,.005}, itf::EffectDomain::kResistance); });
           checked(evaluateWireGeometry(conductor, {.2,.01,.01}, itf::EffectDomain::kResistance));
           checked(evaluateWireGeometry(conductor, {.2}, itf::EffectDomain::kResistance));
           const std::vector<WireGeometryInput> touching{{&conductor, 0, .2, {{0,1,kNoWireNeighbor,1}}},
                                                       {&conductor, .2, .2, {{0,1,0,kNoWireNeighbor}}}};
           checked(evaluateWireGeometryProfiles(touching, itf::EffectDomain::kResistance));
         }
       }},
      {"side tangent preserves wire resistance and center width", [] {
         for (const std::string input : {
                "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 SIDE_TANGENT=.1}",
                "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 SIDE_TANGENT=-.1}"}) {
           const auto model = parse(input);
           near(evaluateWireResistance(model.conductors[0], {.2}, 1, 25, 25), .6);
           const auto geometry = evaluateWireGeometry(model.conductors[0], {.2}, itf::EffectDomain::kCapacitance);
           near(checked(geometry).width, .2);
           near(checked(geometry).thickness, .2);
         }
       }},
      {"constant polynomial changes thickness and includes the width threshold on its left", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0}
             WIDTH_RANGES {.1} POLYNOMIAL_COEFFICIENTS {.1} POLYNOMIAL_COEFFICIENTS {.2}
           }})");
         const auto& conductor = model.conductors[0];
         near(checked(evaluateWireGeometry(conductor, {.1}, itf::EffectDomain::kResistance)).thickness, .22);
         near(checked(evaluateWireGeometry(conductor, {.100001}, itf::EffectDomain::kCapacitance)).thickness, .24);
         near(evaluateWireResistance(conductor, {.2}, 1, 25, 25), .5);
       }},
      {"ordered profiles update both walls and are independent of wire order", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2} VALUES {.01}}
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.1 .12} VALUES {0 .01}}})");
         const auto* conductor = &model.conductors[0];
         std::vector<WireGeometryInput> wires{{conductor, 0, .2, {{0, 1, kNoWireNeighbor, 1}}},
                                              {conductor, .3, .2, {{0, 1, 0, kNoWireNeighbor}}}};
         for (bool reverse : {false, true}) {
           if (reverse) {
             std::swap(wires[0], wires[1]);
             wires[0].spans[0].lower_neighbor = 1;
             wires[1].spans[0].upper_neighbor = 0;
           }
           const auto result = evaluateWireGeometryProfiles(wires, itf::EffectDomain::kResistance);
           const auto& profiles = checked(result);
           for (const auto& profile : profiles) near(profile[0].geometry.width, .16);
           near(profiles[reverse ? 1 : 0][0].upper_spacing, .14);
           near(profiles[reverse ? 0 : 1][0].lower_spacing, .14);
         }
       }},
      {"non-square polynomial uses declared density rows width columns and fabricated density", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH=.02 SIDE_TANGENT=.01
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {2 0} WIDTH_POLYNOMIAL_ORDERS {3 1 0}
             POLYNOMIAL_COEFFICIENTS {1 2 3 4 5 6} DENSITY_BOUNDS_VS_WIDTH {(.2,0,1)}
           }} USE_SI_DENSITY=YES)");
         const auto geometry = evaluateWireGeometry(model.conductors[0], {.2, -1, -1, .8, .5}, itf::EffectDomain::kCapacitance);
         // r=.25*(.008+.4+3)+(.032+1+6)=7.884, with drawn W=.2.
         near(checked(geometry).thickness, 1.7768);
         near(checked(geometry).width, .16);
       }},
      {"fabricated width controls both coefficient selection and powers", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH=.025
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {0} SI_WIDTH_POLYNOMIAL_ORDERS {1}
             WIDTH_RANGES {.16} POLYNOMIAL_COEFFICIENTS {1} POLYNOMIAL_COEFFICIENTS {2}
           }})");
         near(checked(evaluateWireGeometry(model.conductors[0], {.2}, itf::EffectDomain::kResistance)).thickness, .23);
       }},
      {"computed fabricated width stays in the lower interval at a threshold", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH=.025
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {0} SI_WIDTH_POLYNOMIAL_ORDERS {0}
             WIDTH_RANGES {.15} POLYNOMIAL_COEFFICIENTS {.1} POLYNOMIAL_COEFFICIENTS {.2}
           }})");
         for (double width : {.2-1e-12, .2})
           near(checked(evaluateWireGeometry(model.conductors[0], {width}, itf::EffectDomain::kResistance)).thickness, .22);
         near(checked(evaluateWireGeometry(model.conductors[0], {.2+1e-12}, itf::EffectDomain::kResistance)).thickness, .24);
       }},
      {"exact width threshold takes precedence over nearby roundoff snapping", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0}
             WIDTH_RANGES {1 1.0000000000000002} POLYNOMIAL_COEFFICIENTS {.1}
             POLYNOMIAL_COEFFICIENTS {.2} POLYNOMIAL_COEFFICIENTS {.3}
           }})");
         near(checked(evaluateWireGeometry(model.conductors[0], {1.0000000000000002}, itf::EffectDomain::kResistance)).thickness, .24);
       }},
      {"planar capacitance detects etch overlap and preserves open gaps", [] {
         const auto model = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH=-.009}");
         const auto* c = &model.conductors[0];
         std::vector<WireGeometryInput> wires{{c, 0, .09, {{0, 1, kNoWireNeighbor, 1}, {1, 2}}},
                                              {c, .0945, .09, {{0, 1, 0, kNoWireNeighbor}}}};
         auto planar = [&] { return evaluateWireEtchProfiles(wires, itf::EffectDomain::kCapacitance, EtchDimensions::kPlanar); };
         rejects(planar);
         rejects([&] { return evaluateWireEtchProfiles(wires, itf::EffectDomain::kResistance); });
         rejects([&] { return evaluateWireEtchProfiles(wires, itf::EffectDomain::kCapacitance); });
         wires[1].center = .108;
         near(checked(planar())[0][0].upper_spacing, 0);
         near(checked(planar())[0][0].geometry.width, .108);
         wires[1].center = .11;
         near(checked(planar())[0][0].upper_spacing, .002);
         near(checked(planar())[0][0].geometry.width, .108);
         wires[0].center = -std::numeric_limits<double>::max();
         wires[1].center = std::numeric_limits<double>::max();
         rejects(planar);
       }},
      {"a gap closed by a table is independent of unrelated layer stages", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING CAPACITIVE_ONLY {WIDTHS {.1} VALUES {-.009}}}
           CONDUCTOR M2 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1} VALUES {.001}}
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.1} VALUES {.001}}})");
         const auto* c = &model.conductors[0];
         std::vector<WireGeometryInput> wires{{c, 0, .1, {{0, 1, kNoWireNeighbor, 1}}},
                                              {c, .105, .1, {{0, 1, 0, kNoWireNeighbor}}}, {&model.conductors[1], 0, .1, {{0, 1}}}};
         auto planar = [&] { return evaluateWireEtchProfiles(wires, itf::EffectDomain::kCapacitance, EtchDimensions::kPlanar); };
         rejects(planar);
         wires.pop_back();
         rejects(planar);
       }},
      {"finalized trapezoids cannot introduce overlap between separated wires", [] {
         const auto model = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 SIDE_TANGENT=.1}");
         const auto* c = &model.conductors[0];
         std::vector<WireGeometryInput> wires{{c, 0, .2, {{0,1,kNoWireNeighbor,1}}}, {c, .21, .2, {{0,1,0,kNoWireNeighbor}}}};
         rejects([&] { return evaluateWireGeometryProfiles(wires, itf::EffectDomain::kCapacitance); });
         wires[1].center = .22;
         const auto touching = evaluateWireGeometryProfiles(wires, itf::EffectDomain::kCapacitance);
         near(checked(touching)[0][0].geometry.top_width(), .22);
         wires[1].center = .19;  // Existing drawn overlap retains the contact convention.
         checked(evaluateWireGeometryProfiles(wires, itf::EffectDomain::kCapacitance));
       }},
      {"standalone trapezoids respect fixed neighboring sidewalls", [] {
         for (const std::string tangent : {".1", "-.1"}) {
           const auto model = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 SIDE_TANGENT=" + tangent + "}");
           rejects([&] { return evaluateWireGeometry(model.conductors[0], {.2,.005,.005}, itf::EffectDomain::kCapacitance); });
           checked(evaluateWireGeometry(model.conductors[0], {.2,.01,.01}, itf::EffectDomain::kCapacitance));
           checked(evaluateWireGeometry(model.conductors[0], {.2}, itf::EffectDomain::kCapacitance));
         }
       }},
      {"density bounds interpolate by width before clipping input density", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {1}
             DENSITY_BOUNDS_VS_WIDTH {(.1,.05,1) (.2,.07,.5)}
           }})");
         for (const auto& [width, density, thickness] : std::vector<std::tuple<double, double, double>>{
                  {.15, 0, .212}, {.15, 1, .35}, {.05, 0, .21}, {.3, 1, .3}})
           near(checked(evaluateWireGeometry(model.conductors[0], {width, -1, -1, density}, itf::EffectDomain::kResistance)).thickness, thickness);
         rejects([&] { return evaluateWireGeometry(model.conductors[0], {.15}, itf::EffectDomain::kResistance); });
         rejects([&] { return evaluateWireGeometry(model.conductors[0], {.15,-1,-1,1.1}, itf::EffectDomain::kResistance); });
       }},
      {"implicit density bounds use opposite etch axis extrema at query width .2", [] {
         const std::string polynomial = R"(POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {1}})";
         const std::string table = "ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} SPACINGS {.1 .4} VALUES {0 0 0 0}}";
         const auto one = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 " + polynomial + table + "}");
         // Dmin = .1 / (.1 + .4) = .20, Dmax = .3 / (.3 + .1) = .75.
         near(checked(evaluateWireGeometry(one.conductors[0], {.2,-1,-1,0}, itf::EffectDomain::kResistance)).thickness, .2 * (1 + .20));
         near(checked(evaluateWireGeometry(one.conductors[0], {.2,-1,-1,1}, itf::EffectDomain::kResistance)).thickness, .2 * (1 + .75));
         const auto repeated = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 " + polynomial + table + table + "}");
         near(checked(evaluateWireGeometry(repeated.conductors[0], {.2,-1,-1,.5}, itf::EffectDomain::kResistance)).thickness, .3);
       }},
      {"default density bounds combine source axes independently of table order", [] {
         const std::string polynomial = R"(POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {1}})";
         const std::string first = "ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} SPACINGS {.1 .4} VALUES {0 0 0 0}}";
         const std::string second = "ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.05 .2} SPACINGS {.2 .8} VALUES {0 0 0 0}}";
         for (const auto& tables : {first + second, second + first}) {
           const auto model = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 " + polynomial + tables + "}");
           for (double width : {.025, .2, 2.0}) {
             near(checked(evaluateWireGeometry(model.conductors[0], {width,-1,-1,0}, itf::EffectDomain::kResistance)).thickness, .2 * (1 + 1.0 / 17));
             near(checked(evaluateWireGeometry(model.conductors[0], {width,-1,-1,.5}, itf::EffectDomain::kResistance)).thickness, .3);
             near(checked(evaluateWireGeometry(model.conductors[0], {width,-1,-1,1}, itf::EffectDomain::kResistance)).thickness, .35);
           }
         }
       }},
      {"implicit density bounds preserve the query width in polynomial terms", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.05 .3} SPACINGS {.1 .8} VALUES {0 0 0 0}}
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {1 0} WIDTH_POLYNOMIAL_ORDERS {0 1}
             POLYNOMIAL_COEFFICIENTS {1 0 0 1}}})");
         near(checked(evaluateWireGeometry(model.conductors[0], {.025,-1,-1,1}, itf::EffectDomain::kResistance)).thickness, .2 * (1 + .75 + .025));
       }},
      {"implicit bounds use original etch axes for both drawn and fabricated widths", [] {
         const std::string body = R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} SPACINGS {.1 .4} VALUES {.01 .01 .01 .01}}
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2 .4} SPACINGS {.2 .3} VALUES {.01 .01 .01 .01}}
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {1} )";
         for (bool fabricated_width : {false, true}) {
           const auto model = parse(body + (fabricated_width ? "SI_WIDTH_POLYNOMIAL_ORDERS" : "WIDTH_POLYNOMIAL_ORDERS")
                                    + " {0} POLYNOMIAL_COEFFICIENTS {1}}}");
           const auto geometry = evaluateWireGeometry(model.conductors[0], {.2,-1,-1,1}, itf::EffectDomain::kResistance);
           near(checked(geometry).width, .16);
           near(checked(geometry).thickness, .36);
         }
         const auto model = parse(body + "WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {1}}} USE_SI_DENSITY=YES");
         near(checked(evaluateWireGeometry(model.conductors[0], {.2,-1,-1,.1,1}, itf::EffectDomain::kResistance)).thickness, .36);
       }},
      {"explicit bounds override defaults and incomplete or qualified defaults remain checked", [] {
         const std::string start = "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ";
         const std::string polynomial = R"(POLYNOMIAL_BASED_THICKNESS_VARIATION {
           DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {1} )";
         for (const std::string table : {"", "ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} VALUES {0 0}}",
                  "ETCH_VS_WIDTH_AND_SPACING RESISTIVE_ONLY {WIDTHS {.1 .3} SPACINGS {.1 .4} VALUES {0 0 0 0}}",
                  "ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} SPACINGS {.1 .4} VALUES {0 0 0 0}}"}) {
           const auto explicit_model = parse(start + table + polynomial + "DENSITY_BOUNDS_VS_WIDTH {(.1,.1,.2)}}}");
           near(checked(evaluateWireGeometry(explicit_model.conductors[0], {.2,-1,-1,1}, itf::EffectDomain::kResistance)).thickness, .24);
         }
         for (const std::string table : {"", "ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} VALUES {0 0}}",
                  "ETCH_VS_WIDTH_AND_SPACING RESISTIVE_ONLY {WIDTHS {.1 .3} SPACINGS {.1 .4} VALUES {0 0 0 0}}"}) {
           const auto model = parse(start + table + polynomial + "}}");
           rejects([&] { return evaluateWireGeometry(model.conductors[0], {.2,-1,-1,.5}, itf::EffectDomain::kResistance); });
         }
       }},
      {"implicit density bounds require ordered positive finite etch extrema", [] {
         auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1} SPACINGS {.3} VALUES {0}}
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0}
             POLYNOMIAL_COEFFICIENTS {1}}})");
         auto& polynomial = *model.conductors[0].thickness_polynomial;
         auto evaluate = [&] { return evaluatePolynomialThickness(polynomial, .2, {.2,-1,-1,.5}, {.2,.2}); };
         near(evaluate(), .25);
         const double infinity = std::numeric_limits<double>::infinity();
         const double nan = std::numeric_limits<double>::quiet_NaN();
         for (const auto& bounds : std::vector<itf::EtchDensityBounds>{
                  {.3, .1, .1, .4}, {.1, .3, .4, .1}, {0, .3, .1, .4}, {.1, .3, -.1, .4},
                  {nan, .3, .1, .4}, {.1, infinity, .1, .4}, {.1, .3, nan, .4}, {.1, .3, .1, infinity}}) {
           polynomial.etch_density_bounds = bounds;
           rejects(evaluate);
         }
       }},
      {"etch table defaults resolve density bounds in physical microns", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} SPACINGS {.1 .4} VALUES {0 0 0 0}}
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0}
             WIDTH_RANGES {.2} POLYNOMIAL_COEFFICIENTS {1} POLYNOMIAL_COEFFICIENTS {1}}})");
         near(checked(evaluateWireGeometry(model.conductors[0], {.2,-1,-1,1}, itf::EffectDomain::kResistance)).thickness, .35);
       }},
      {"spatial resistance clips density at etch extrema in both directions", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=2 RHO=2
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .5} SPACINGS {.5 1} VALUES {0 0 0 0}}
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0}
             POLYNOMIAL_COEFFICIENTS {1}}})");
         EffectiveWireSegment segment{0, 0, 1, {1, 2}};
         for (const auto& endpoints : {std::pair{0.0, 1.0}, std::pair{1.0, 0.0}}) {
           segment.drawn_density = endpoints;
           // Integrate 1 / (1 + D) with D clipped to [1/11, 1/2].
           near(integrateWireResistance(model.conductors[0], {1}, segment, 0, 1, 25, 25), 1.0 / 12 + std::log(11.0 / 8) + 1.0 / 3);
         }
       }},
      {"absolute thickness bounds apply after polynomial and side tangent uses final thickness", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 SIDE_TANGENT=-.1
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0}
             WIDTH_RANGES {.1} POLYNOMIAL_COEFFICIENTS {-2} POLYNOMIAL_COEFFICIENTS {3} THICKNESS_BOUNDS {.1 .3}}})");
         near(checked(evaluateWireGeometry(model.conductors[0], {.1}, itf::EffectDomain::kCapacitance)).thickness, .1);
         const auto geometry = evaluateWireGeometry(model.conductors[0], {.2}, itf::EffectDomain::kCapacitance);
         near(checked(geometry).thickness, .3);
         near(checked(geometry).top_width(), .17);
         near(checked(geometry).bottom_width(), .23);
         near(evaluateWireResistance(model.conductors[0], {.2}, 1, 25, 25), .12 / .2 * .2 / .3);
       }},
      {"polynomial arithmetic preserves finite values before physical geometry validation", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0}
             POLYNOMIAL_COEFFICIENTS {-2} DENSITY_BOUNDS_VS_WIDTH {(.1,0,1)}}})");
         const auto& conductor = model.conductors[0];
         const WireGeometryQuery query{.2,-1,-1,.75};
         near(evaluatePolynomialThickness(*conductor.thickness_polynomial, .1, query, {.2,.1}), -.05);
         rejects([&] { return finalizeWireGeometry(conductor, query, {.2,.1}, itf::EffectDomain::kResistance); });
         rejects([&] { return evaluateWireResistance(conductor, query, 1, 25, 25); });
         rejects([&] { return thicknessDensityBreakpoints(*conductor.thickness_polynomial, .1, query, {.2,.1}, .75, .9); });
       }},
      {"resistivity axis clipping does not clamp the geometric thickness", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.1
           RHO_VS_SI_WIDTH_AND_THICKNESS {WIDTH {.2} THICKNESS {.08 .12} VALUES {2 3}}
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0}
             WIDTH_RANGES {.2} POLYNOMIAL_COEFFICIENTS {1} POLYNOMIAL_COEFFICIENTS {-.5}}})");
         near(checked(evaluateWireGeometry(model.conductors[0], {.2}, itf::EffectDomain::kResistance)).thickness, .2);
         near(evaluateWireResistance(model.conductors[0], {.2}, 1, 25, 25), 75);
         near(checked(evaluateWireGeometry(model.conductors[0], {.4}, itf::EffectDomain::kResistance)).thickness, .05);
         near(evaluateWireResistance(model.conductors[0], {.4}, 1, 25, 25), 100);
       }},
      {"polynomial width powers evaluate directly in microns", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {2 0}
             WIDTH_RANGES {.2} POLYNOMIAL_COEFFICIENTS {10 .1} POLYNOMIAL_COEFFICIENTS {10 .1}}})");
         near(checked(evaluateWireGeometry(model.conductors[0], {.2}, itf::EffectDomain::kResistance)).thickness, .3);
       }},
      {"etch snapshot defers density dependent thickness until density is supplied", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH=.01 SIDE_TANGENT=.1
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0}
             POLYNOMIAL_COEFFICIENTS {1} DENSITY_BOUNDS_VS_WIDTH {(.1,0,1)}}})");
         const std::vector<WireGeometryInput> wires{{&model.conductors[0], 0, .2, {{0,1}}}};
         const auto snapshot = evaluateWireEtchProfiles(wires, itf::EffectDomain::kResistance);
         near(checked(snapshot)[0][0].geometry.width, .18);
         const auto geometry = finalizeWireGeometry(model.conductors[0], {.2,-1,-1,.5}, checked(snapshot)[0][0].geometry, itf::EffectDomain::kResistance);
         near(checked(geometry).thickness, .3);
         near(checked(geometry).top_width(), .21);
         rejects([&] { return evaluateWireGeometryProfiles(wires, itf::EffectDomain::kResistance); });
       }},
      {"successive etch stages finalize polynomial thickness from the final width", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .2} SPACINGS {.1} VALUES {.005 .01}}
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.18 .2} SPACINGS {.1} VALUES {.01 .02}}
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {0} SI_WIDTH_POLYNOMIAL_ORDERS {1}
             POLYNOMIAL_COEFFICIENTS {1}}})");
         const auto geometry = evaluateWireGeometry(model.conductors[0], {.2,.1,.1}, itf::EffectDomain::kResistance);
         near(checked(geometry).width, .16);
         near(checked(geometry).thickness, .232);
       }},
      {"ITF polynomial coefficient rows follow density-major ordering", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} SPACINGS {.1 .4} VALUES {0 0 0 0}}
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {1 0} WIDTH_POLYNOMIAL_ORDERS {2 1 0}
             WIDTH_RANGES {.3} POLYNOMIAL_COEFFICIENTS {1 2 3 4 5 6} POLYNOMIAL_COEFFICIENTS {1 2 3 4 5 6}}})");
         // r=.5*(.04+.4+3)+(.16+1+6)=8.88.
         near(checked(evaluateWireGeometry(model.conductors[0], {.2,-1,-1,.5}, itf::EffectDomain::kResistance)).thickness, 1.976);
       }},
      {"top etch overrides tangent without changing the resistance cross section", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 SIDE_TANGENT=10
           ETCH_VS_WIDTH_AND_SPACING ETCH_FROM_TOP {WIDTHS {.1} VALUES {.01}}})");
         near(evaluateWireResistance(model.conductors[0], {.2}, 1, 25, 25), .6);
         rejects([&] { return evaluateWireGeometry(model.conductors[0], {.2}, itf::EffectDomain::kCapacitance); });
       }},
      {"negative polynomial powers check singular inputs", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12
           POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {-1} WIDTH_POLYNOMIAL_ORDERS {-2}
             POLYNOMIAL_COEFFICIENTS {.02} DENSITY_BOUNDS_VS_WIDTH {(.1,0,1)}}})");
         near(checked(evaluateWireGeometry(model.conductors[0], {.2,-1,-1,.5}, itf::EffectDomain::kResistance)).thickness, .4);
         rejects([&] { return evaluateWireGeometry(model.conductors[0], {.2,-1,-1,0}, itf::EffectDomain::kResistance); });
       }},
      {"finalization rejects deferred domains and invalid sidewall dimensions", [] {
         const auto model = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 SIDE_TANGENT=.2}");
         rejects([&] { return evaluateWireGeometry(model.conductors[0], {.03}, itf::EffectDomain::kCapacitance); });
         rejects([&] { return finalizeWireGeometry(model.conductors[0], {.2}, {.2,.2}, itf::EffectDomain::kBoth); });
         const auto deferred = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 THICKNESS_VS_DENSITY CAPACITIVE_ONLY {(.1,.2)}}");
         rejects([&] { return finalizeWireGeometry(deferred.conductors[0], {.2}, {.2,.2}, itf::EffectDomain::kCapacitance); });
         near(checked(finalizeWireGeometry(deferred.conductors[0], {.2}, {.2,.2}, itf::EffectDomain::kResistance)).thickness, .2);
       }},
      {"neighbor span boundaries propagate through successive etch stages", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.1 .3} VALUES {.01 .03}}
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.16 .18} VALUES {.01 .02}}
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.15 .16} VALUES {0 .01}}})");
         const auto* c = &model.conductors[0];
         const std::vector<WireGeometryInput> wires{
             {c, 0, .2, {{0, 1, 1, 2}}},
             {c, -.3, .2, {{0, .5, kNoWireNeighbor, 0}, {.5, 1, 3, 0}}},
             {c, .3, .2, {{0, 1, 0, kNoWireNeighbor}}},
             {c, -.6, .2, {{.5, 1, kNoWireNeighbor, 1}}}};
         const auto result = evaluateWireGeometryProfiles(wires, itf::EffectDomain::kResistance);
         const auto& master = checked(result)[0];
         if (master.size() != 2 || master[0].source_span != 0 || master[1].source_span != 0)
           throw std::runtime_error("effective spans lost their original environment ownership");
         near(master[0].start, 0); near(master[0].end, .5);
         near(master[1].start, .5); near(master[1].end, 1);
         near(master[0].geometry.width, .14); near(master[1].geometry.width, .13);
         near(master[1].geometry.center_shift, .005);
       }},
      {"invalid neighboring geometry cannot be treated as an absent neighbor", [] {
         const auto model = parse("CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12 ETCH=-.06}");
         const auto* c = &model.conductors[0];
         std::vector<WireGeometryInput> wires{{c, 0, .2, {{0, 1, kNoWireNeighbor, 1}}},
                                              {c, .3, .2, {{0, 1, 0, kNoWireNeighbor}}}};
         rejects([&] { return evaluateWireGeometryProfiles(wires, itf::EffectDomain::kResistance); });
         wires[0].spans[0].upper_neighbor = 2;
         rejects([&] { return evaluateWireGeometryProfiles(wires, itf::EffectDomain::kResistance); });
       }},
      {"existing overlapping rectangles use the contact table boundary", [] {
         const auto model = parse(R"(CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.01 1} VALUES {0 .01}}})");
         const auto* c = &model.conductors[0];
         const std::vector<WireGeometryInput> wires{{c, 0, .2, {{0, 1, kNoWireNeighbor, 1}}},
                                                    {c, .05, .2, {{0, 1, 0, kNoWireNeighbor}}}};
         const auto result = evaluateWireGeometryProfiles(wires, itf::EffectDomain::kResistance);
         near(checked(result)[0][0].geometry.width, .19);
         near(checked(result)[0][0].upper_spacing, 0);
       }},
      {"existing touching rectangles retain a contact boundary during expansion", [] {
         const auto model = parse("CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12 ETCH=-.02}");
         const auto* c = &model.conductors[0];
         const std::vector<WireGeometryInput> wires{{c, 0, .2, {{0, 1, kNoWireNeighbor, 1}}},
                                                    {c, .2, .2, {{0, 1, 0, kNoWireNeighbor}}}};
         const auto result = evaluateWireGeometryProfiles(wires, itf::EffectDomain::kResistance);
         near(checked(result)[0][0].geometry.width, .24);
         near(checked(result)[0][0].upper_spacing, 0);
       }},
      {"empty etch and thickness tables cannot silently become zero variation", [] {
         for (bool thickness : {false, true}) {
           auto model = parse("CONDUCTOR M1 { THICKNESS=.1 RPSQ=.12 }");
           auto& conductor = model.conductors[0];
           itf::EtchTable table;
           table.effect = itf::EffectDomain::kBoth;
           (thickness ? conductor.thickness_change_tables : conductor.etch_tables).push_back(table);
           rejects([&] { return evaluateWireGeometry(conductor, {.2, .1, .1}, itf::EffectDomain::kResistance); });
         }
       }},
      {"readable physical models cannot silently use nominal geometry",
       [] {
         for (const auto& input : {"CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 THICKNESS_VS_DENSITY {(.1,.2)}}",
                                   "CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {1} "
                                   "WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {.1}}}"}) {
           const auto model = parse(input);
           rejects([&] { return evaluateWireResistance(model.conductors[0], {.2}, 1, 25, 25); });
           rejects([&] { return evaluateWireGeometry(model.conductors[0], {.2}, itf::EffectDomain::kCapacitance); });
         }
       }},
      {"via capacitance etch queries cannot bypass deferred model checks",
       [] {
         for (const std::string field : {"CAPACITIVE_ONLY_ETCH=.002",
                                         "ETCH_VS_WIDTH_AND_LENGTH CAPACITIVE_ONLY {WIDTHS {.1} LENGTHS {.1} VALUES {(.001 .002)}}",
                                         "ETCH_VS_CONTACT_AND_GATE_SPACINGS CAPACITIVE_ONLY {"
                                         "CONTACT_TO_CONTACT_SPACINGS {.1} GATE_TO_CONTACT_SPACINGS {.1} VALUES {0}}"}) {
           const auto model = parse("VIA V1 {AREA=.01 RPV=4 " + field + "}");
           rejects([&] { return validateProcessEvaluation(model, itf::EffectDomain::kCapacitance); });
           const auto wires
               = validateProcessEvaluation(model, itf::EffectDomain::kCapacitance, itf::EvaluationStage::kExtraction, CapacitanceScope::kWiresOnly);
           test::require(bool(wires), "via etch blocked wire characterization");
           rejects([&] { return queryViaEtch(model.vias[0], itf::EffectDomain::kCapacitance, .1, .1); });
           near(checked(queryViaEtch(model.vias[0], itf::EffectDomain::kResistance, .1, .1)).width, 0);
           near(evaluateViaResistance(model.vias[0], .1, .1, 25, 25), 4);
         }
       }},
      {"top etch restricts capacitance without changing resistance geometry",
       [] {
         const auto model = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 ETCH_VS_WIDTH_AND_SPACING ETCH_FROM_TOP {WIDTHS {.1} VALUES {.01}}}");
         near(evaluateWireResistance(model.conductors[0], {.2}, 1, 25, 25), .6);
         rejects([&] { return evaluateWireGeometry(model.conductors[0], {.2}, itf::EffectDomain::kCapacitance); });
       }},
      {"missing optional reference area is checked when evaluated",
       [] {
         auto model = parse("VIA V1 {RPV=4}");
         rejects([&] { return evaluateViaResistance(model.vias[0], .1, .1, 25, 25); });
         rejects([&] { return queryViaResistance(model.vias[0], .01); });
         model.vias[0].area = .01;
         near(evaluateViaResistance(model.vias[0], .1, .1, 25, 25), 4);
       }},
      {"unsupported capacitance models do not block resistance",
       [] {
         const auto model = parse(R"(VIA V1 {AREA=.01 RPV=4 CAPACITIVE_ONLY_ETCH=.002
        ETCH_VS_CONTACT_AND_GATE_SPACINGS CAPACITIVE_ONLY {NUMBER_OF_TABLES=1
          T1 {CONTACT_TO_CONTACT_SPACINGS {.1} GATE_TO_CONTACT_SPACINGS {.1} VALUES {.002}}}
      })");
         near(evaluateViaResistance(model.vias[0], .1, .1, 25, 25), 4);
         const auto wire = parse("CONDUCTOR M1 {THICKNESS=.2 RPSQ=.12 THICKNESS_VS_DENSITY CAPACITIVE_ONLY {(.1,.2)}}");
         near(evaluateWireResistance(wire.conductors[0], {.2}, 1, 25, 25), .6);
         rejects([&] { return evaluateWireGeometry(wire.conductors[0], {.2}, itf::EffectDomain::kCapacitance); });
       }},
      {"thickness-width resistivity table evaluates directly",
       [] {
         auto m = parse(R"(CONDUCTOR M1 {THICKNESS=.2
        RHO_VS_SI_WIDTH_AND_THICKNESS {WIDTH {.2} THICKNESS {.2} VALUES {.04}} })");
         near(evaluateWireResistance(m.conductors[0], {.2, .1, .3}, 1, 25, 25), 1);
       }},
      {"nominal resistivity and ten-percent thickness change",
       [] {
         auto a = parse("CONDUCTOR M1 {THICKNESS=.2 RHO=.02}");
         auto b = parse(R"(CONDUCTOR M1 {THICKNESS=.2 RHO=.02
        THICKNESS_VS_WIDTH_AND_SPACING {WIDTHS {.2} VALUES {.1}} })");
         near(evaluateWireResistance(a.conductors[0], {.2}, 1, 25, 25), .5);
         near(evaluateWireResistance(b.conductors[0], {.2}, 1, 25, 25), .02 / (.2 * .22));
       }},
      {"ITF etch table shrinks both sidewalls",
       [] {
         auto m = parse("CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12 ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2} VALUES {.02}}}");
         near(evaluateWireResistance(m.conductors[0], {.2}, 1, 25, 25), .75);
       }},
      {"domain-specific scalar etch applies independently to resistance and capacitance",
       [] {
         auto m = parse("CONDUCTOR M1 { THICKNESS=.1 RPSQ=.12 RESISTIVE_ONLY_ETCH=.02 CAPACITIVE_ONLY_ETCH=.01 }");
         near(evaluateWireResistance(m.conductors[0], {.2, .1, .3}, 1, 25, 25), .75);
         near(checked(evaluateWireGeometry(m.conductors[0], {.2, .1, .3}, itf::EffectDomain::kCapacitance)).width, .18);
       }},
      {"ITF etch accumulates domain table and scalar etch separately",
       [] {
         auto m = parse(R"(CONDUCTOR M1 { THICKNESS=.1 RPSQ=.12 RESISTIVE_ONLY_ETCH=.01 CAPACITIVE_ONLY_ETCH=.005
        ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2} VALUES {.01}} })");
         near(checked(evaluateWireGeometry(m.conductors[0], {.2, .1, .3}, itf::EffectDomain::kResistance)).width, .16);
         near(checked(evaluateWireGeometry(m.conductors[0], {.2, .1, .3}, itf::EffectDomain::kCapacitance)).width, .17);
       }},
      {"fractional thickness affects only the selected domain",
       [] {
         auto m = parse(R"(CONDUCTOR M1 { THICKNESS=.1 RHO=.012
        THICKNESS_VS_WIDTH_AND_SPACING RESISTIVE_ONLY {WIDTHS {.2} VALUES {1}} })");
         near(evaluateWireResistance(m.conductors[0], {.2, .1, .3}, 1, 25, 25), .3);
         near(checked(evaluateWireGeometry(m.conductors[0], {.2, .1, .3}, itf::EffectDomain::kCapacitance)).thickness, .1);
       }},
      {"width-spacing resistance and asymmetric etch",
       [] {
         auto m = parse(R"(CONDUCTOR M1 { THICKNESS=.1 RHO_VS_WIDTH_AND_SPACING { WIDTHS {.1 .3} SPACINGS {.1 .3}
        VALUES {(.01,.02) (.03,.04)} }
        ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.1 .3} VALUES {.01 .03}} })");
         const auto g = evaluateWireGeometry(m.conductors[0], {.2, .1, .3}, itf::EffectDomain::kResistance);
         near(checked(g).width, .16);
         near(checked(g).center_shift, -.01);
         near(evaluateWireResistance(m.conductors[0], {.2, .1, .3}, 1, 25, 25), 1.0);
       }},
      {"temperature coefficient interpolation",
       [] {
         auto m = parse(R"(CONDUCTOR M1 { THICKNESS=.1 RPSQ=.12 T0=25
        CRT_VS_SI_WIDTH {(.1,.002,0) (.3,.004,0)} })");
         near(evaluateWireResistance(m.conductors[0], {.2, .1, .3}, 1, 125, 25), .78);
       }},
      {"temperature and etch queries operate on typed table coordinates",
       [] {
         const auto m = parse(R"(CONDUCTOR M {THICKNESS=.1 RPSQ=1 CRT1=.005 CRT2=.0001}
           VIA V {AREA=.02 RPV=1 CRT_VS_AREA {(.01,.001,0) (.03,.003,.0002)}
             ETCH_VS_WIDTH_AND_LENGTH RESISTIVE_ONLY {WIDTHS {.1 .3} LENGTHS {.4 .6}
               VALUES {(.001,.002) (.003,.004) (.005,.006) (.007,.008)}}})");
         double first = 0, second = 0;
         queryConductorTmprCoeff(m.conductors[0], .2, first, second);
         near(first, .005);
         near(second, .0001);
         queryViaTmprCoeff(m.vias[0], .02, first, second);
         near(first, .002);
         near(second, .0001);
         const auto cut = queryViaEtch(m.vias[0], itf::EffectDomain::kResistance, .2, .5);
         near(checked(cut).length, .004);
         near(checked(cut).width, .005);
         near(checked(queryViaEtch(m.vias[0], itf::EffectDomain::kCapacitance, .2, .5)).length, 0);
         const auto deferred = parse("VIA V {AREA=.1 RHO=.2}");
         rejects([&] { return queryViaResistance(deferred.vias.front(), .1); });
       }},
      {"RPV_VS_AREA interpolates conductance and clamps at both endpoints",
       [] {
         const auto table = parse("VIA V1 { RPV_VS_AREA {(.01,4) (.03,2)} }");
         const auto& via = table.vias[0];
         near(queryViaResistance(via, .005), 4);
         near(queryViaResistance(via, .01), 4);
         near(queryViaResistance(via, .015), 3.2);
         near(evaluateViaResistance(via, .1, .2, 25, 25), 8.0 / 3.0);
         near(queryViaResistance(via, .03), 2);
         near(evaluateViaResistance(via, .1, .4, 25, 25), 2);

         double previous = 4;
         for (double area : {.015, .02, .025, .03}) {
           const double resistance = checked(queryViaResistance(via, area));
           ircx::test::require(resistance < previous, "via resistance must decrease across this interval");
           previous = resistance;
         }
       }},
      {"single-entry RPV_VS_AREA gives constant resistance",
       [] {
         const auto table = parse("VIA V1 { RPV_VS_AREA {(.02,5)} }");
         for (double area : {.01, .02, .03})
           near(queryViaResistance(table.vias[0], area), 5);
       }},
      {"scalar RPV scales with cut area",
       [] {
         auto scalar = parse("VIA V1 { AREA=.01 RPV=4 }");
         near(evaluateViaResistance(scalar.vias[0], .1, .1, 25, 25), 4);
         near(evaluateViaResistance(scalar.vias[0], .1, .2, 25, 25), 2);
       }},
      {"invalid resulting geometry and temperature are errors",
       [] {
         auto m = parse("CONDUCTOR M1 { THICKNESS=.1 RPSQ=.12 RESISTIVE_ONLY_ETCH=.1 CRT1=-.02 }");
         rejects([&] { return evaluateWireResistance(m.conductors[0], {.2, .1, .3}, 1, 25, 25); });
         rejects([&] { return evaluateWireResistance(m.conductors[0], {.4, .1, .3}, 1, 125, 25); });
         const auto expansion = parse("CONDUCTOR M1 {THICKNESS=.1 RPSQ=.12 ETCH=-.02}");
         rejects([&] { return evaluateWireGeometry(expansion.conductors[0], {.2, .01, .01}, itf::EffectDomain::kResistance); });
       }},
      {"negative capacitive etch clamps same-net jog contact while rejecting different-net overlap",
       [] {
         const auto model = parse("CONDUCTOR MET2 { THICKNESS=.21 RPSQ=.0653 CAPACITIVE_ONLY_ETCH=-.0045 }");
         const auto* conductor = &model.conductors[0];
         // 5nm drawn gap between two 100nm wires closes under -0.0045um per-side capacitive etch (width -> 109nm).
         const std::vector<WireGeometryInput> different_nets{{conductor, 0.0, .1, {{0, 1, kNoWireNeighbor, 1}}, std::size_t{1}},
                                                             {conductor, .105, .1, {{0, 1, 0, kNoWireNeighbor}}, std::size_t{2}}};
         rejects([&] { return evaluateWireEtchProfiles(different_nets, itf::EffectDomain::kCapacitance, EtchDimensions::kPlanar); });
         const std::vector<WireGeometryInput> same_net{{conductor, 0.0, .1, {{0, 1, kNoWireNeighbor, 1}}, std::size_t{42}},
                                                       {conductor, .105, .1, {{0, 1, 0, kNoWireNeighbor}}, std::size_t{42}}};
         const auto profiles = checked(evaluateWireEtchProfiles(same_net, itf::EffectDomain::kCapacitance, EtchDimensions::kPlanar));
         near(profiles[0][0].geometry.width, .109);
         near(profiles[0][0].upper_spacing, 0.0);
         near(profiles[1][0].lower_spacing, 0.0);
         if (const auto valid = validateWireGeometryProfiles(same_net, profiles, itf::EffectDomain::kCapacitance); !valid)
           throw std::runtime_error(valid.error);
       }},
  };
  return ircx::test::runTests(tests);
}
