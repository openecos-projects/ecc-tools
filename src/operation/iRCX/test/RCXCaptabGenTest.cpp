#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

#include "CaptabCommon.hpp"
#include "FieldStackAdapter.hpp"
#include "PreRouteCaptabGenerator.hpp"
#include "ircx/itf/Reader.hpp"
#include "RCXInterface.hpp"
#include "preroute/OpenCapTab.hpp"
#include "signoff/CapLibraryIO.hpp"

namespace {

void require(bool cond, const std::string& msg)
{
  if (!cond) {
    throw std::runtime_error("RCXCaptabGenTest FAILED: " + msg);
  }
}

bool nearVal(double a, double b, double tol = 1e-6)
{
  return std::abs(a - b) <= tol;
}

template <typename Fn>
void requireThrows(Fn&& fn, const std::string& label)
{
  bool threw = false;
  try {
    fn();
  } catch (const std::exception&) {
    threw = true;
  }
  require(threw, "expected exception for " + label);
}

class TempDir
{
 public:
  TempDir()
  {
    auto pattern = (std::filesystem::temp_directory_path() / "ircx-captab-test-XXXXXX").string();
    require(mkdtemp(pattern.data()) != nullptr, "cannot create temp dir");
    _dir = pattern;
  }

  ~TempDir()
  {
    std::error_code ec;
    std::filesystem::remove_all(_dir, ec);
  }

  const std::filesystem::path& path() const { return _dir; }

  std::string write(const std::string& rel, const std::string& content) const
  {
    const auto p = _dir / rel;
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p);
    require(static_cast<bool>(ofs), "failed to write " + p.string());
    ofs << content;
    return p.string();
  }

 private:
  std::filesystem::path _dir;
};

void testCommonValidationAndHMaxPreservation()
{
  // Explicit h_max > 1.0 must be preserved; default 1.0 is widened to 25.0.
  auto cfg_default = sfs::fdm::FDM2DConfig::balanced();
  cfg_default.grid.h_max = 1.0;
  const auto w_default = ircx::field_solver::captab_common::prepareWorkerFdmConfig(cfg_default);
  require(nearVal(w_default.grid.h_max, 25.0, 1e-9), "default h_max=1.0 should widen to 25.0");
  require(w_default.exec.num_threads == 1, "worker threads must be 1");

  auto cfg_custom = sfs::fdm::FDM2DConfig::balanced();
  cfg_custom.grid.h_max = 5.0;
  const auto w_custom = ircx::field_solver::captab_common::prepareWorkerFdmConfig(cfg_custom);
  require(nearVal(w_custom.grid.h_max, 5.0, 1e-9), "explicit h_max=5.0 must be preserved");

  // Direct C++ ratio validation rejects non-increasing, negative, and NaN entries.
  requireThrows([]() { ircx::field_solver::captab_common::validateSpacingRatios({}, "t"); }, "empty ratios");
  requireThrows([]() { ircx::field_solver::captab_common::validateSpacingRatios({2.0, 1.0}, "t"); },
                "non-increasing ratios");
  requireThrows([]() { ircx::field_solver::captab_common::validateSpacingRatios({-1.0, 2.0}, "t"); }, "negative ratio");
  requireThrows([]() {
    ircx::field_solver::captab_common::validateSpacingRatios({1.0, std::numeric_limits<double>::quiet_NaN()}, "t");
  },
                "NaN ratio");
}

void testPreRouteOpenCapTabGeneratorAndEdgeCases()
{
  TempDir tmp;
  const std::string itf_path = tmp.write("pr_mock.itf", R"(
TECHNOLOGY = DEMO_55_Cworst
GLOBAL_TEMPERATURE = 25.0
HALF_NODE_SCALE_FACTOR = 0.9

DIELECTRIC PASS { THICKNESS = 0.50 ER = 4.0 }
CONDUCTOR  M3   { THICKNESS = 0.22 WMIN = 0.09 SMIN = 0.09 RPSQ = 0.065 CRT1 = 3.1e-3 CRT2 = 2.3e-6 ETCH = -0.0045 CAPACITIVE_ONLY_ETCH = -0.0045 }
DIELECTRIC IMD2 { THICKNESS = 0.29 ER = 3.0 }
CONDUCTOR  M2   { THICKNESS = 0.22 WMIN = 0.09 SMIN = 0.09 RPSQ = 0.065 CRT1 = 3.1e-3 CRT2 = 2.3e-6 CAPACITIVE_ONLY_ETCH = -0.009 RESISTIVE_ONLY_ETCH = 0.018 }
DIELECTRIC IMD1 { THICKNESS = 0.29 ER = 3.0 }
CONDUCTOR  M1   { THICKNESS = 0.18 WMIN = 0.081 SMIN = 0.081 RPSQ = 0.083 CRT1 = 3.2e-3 CRT2 = 6.8e-6 CAPACITIVE_ONLY_ETCH = -0.008 }
DIELECTRIC ILD1 { THICKNESS = 0.45 ER = 4.0 }
CONDUCTOR  NPOLY { LAYER_TYPE = GATE THICKNESS = 0.10 WMIN = 0.06 SMIN = 0.10 RPSQ = 10.0 }
DIELECTRIC FOX  { THICKNESS = 0.28 ER = 4.0 }

VIA V2 { FROM = M2 TO = M3 AREA = 0.006561 RPV = 2.0 }
VIA V1 { FROM = M1 TO = M2 AREA = 0.006561 RPV = 2.0 }
)");

  const std::string map_path = tmp.write("pr.map", R"(
conducting_layers
  MET1 M1
  MET2 M2
  MET3 M3
via_layers
  VIA1 V1
  VIA2 V2
)");

  const std::string out_1t = (tmp.path() / "preroute_1t.captab").string();
  const std::string out_4t = (tmp.path() / "preroute_4t.captab").string();
  RCXI.captabGen({
      {"mode", std::string("preroute")},
      {"itf", itf_path},
      {"map", map_path},
      {"etch_mode", std::string("baked")},
      {"widths_mode", std::string("compact")},
      {"ratios", std::string("1,1.005,3")},  // includes sub-nm spacing delta (0.09 vs 0.09045) to verify lossless serialization!
      {"preset", std::string("fast")},
      {"threads", std::string("1")},
      {"out", out_1t},
  });
  RCXI.captabGen({
      {"mode", std::string("preroute")},
      {"itf", itf_path},
      {"map", map_path},
      {"etch_mode", std::string("baked")},
      {"widths_mode", std::string("compact")},
      {"ratios", std::string("1,1.005,3")},
      {"preset", std::string("fast")},
      {"threads", std::string("4")},
      {"out", out_4t},
  });

  // 1-thread vs 4-thread determinism: byte-identical output
  std::ifstream f1(out_1t), f4(out_4t);
  const std::string s1((std::istreambuf_iterator<char>(f1)), std::istreambuf_iterator<char>());
  const std::string s4((std::istreambuf_iterator<char>(f4)), std::istreambuf_iterator<char>());
  require(s1 == s4, "1-thread and 4-thread PreRoute outputs must be byte-identical");

  const auto tab = opencaptab::OpenCapTab::load(out_1t);
  require(tab.format() == "OPEN_CAPTAB", "expected OPEN_CAPTAB");
  require(tab.process() == "DEMO_55_Cworst", "unexpected process label: " + tab.process());
  require(tab.metals().size() == 3 && tab.vias().size() == 2, "expected 3 metals and 2 routing vias");
  // Verify lossless sub-nm spacing axis round-trip (3 finite knots + inf = 4 inv_spaces)
  require(tab.preroute_tables().at("MET1").inv_spaces.size() == 4, "sub-nm spacing knots must survive round-trip");

  // Verify 4-plate ordering & 5-component conservation on MET2
  const auto e_open = tab.query_plate("MET2", opencaptab::PlateCfg::kOpen, 0.10, 0.10);
  const auto e_below = tab.query_plate("MET2", opencaptab::PlateCfg::kBelow, 0.10, 0.10);
  const auto e_above = tab.query_plate("MET2", opencaptab::PlateCfg::kAbove, 0.10, 0.10);
  const auto e_both = tab.query_plate("MET2", opencaptab::PlateCfg::kBoth, 0.10, 0.10);
  require(e_open.c_total < e_below.c_total && e_open.c_total < e_above.c_total, "expected open < below/above");
  require(e_below.c_total < e_both.c_total && e_above.c_total < e_both.c_total, "expected below/above < both");
  require(e_both.c_below > 0.0 && e_both.c_above > 0.0 && e_both.c_lateral > 0.0, "expected nonzero components");

  const double q_lo = tab.query_3d_congestion("MET2", 0.10, 0.20, 0.1, 0.1, 0.1);
  const double q_hi = tab.query_3d_congestion("MET2", 0.10, 0.20, 0.8, 0.8, 0.8);
  require(q_hi > q_lo && q_lo > 0.05 && q_hi < 0.45, "unexpected 3D congestion capacitance range");

  const auto [rv1, cv1] = tab.via_rc("VIA1", 25.0);
  require(nearVal(rv1, 2.0, 1e-6) && cv1 > 0.005 && cv1 < 0.1, "unexpected VIA1 RC");

  // Verify drawn-scaled r_etch_um round-trip (resistive_etch / hns) and effective resistance calculation
  require(nearVal(tab.metal("MET1").r_etch_um, 0.0, 1e-12), "MET1 r_etch_um must be 0");
  require(nearVal(tab.metal("MET2").r_etch_um, 0.020, 1e-9), "MET2 r_etch_um must be 0.018 / 0.9 = 0.020");
  require(nearVal(tab.metal("MET3").r_etch_um, -0.005, 1e-9), "MET3 r_etch_um must be -0.0045 / 0.9 = -0.005");
  require(nearVal(tab.wire_resistance_per_um("MET2", 0.10, 25.0), 0.065 / (0.10 - 2.0 * 0.020), 1e-9),
          "MET2 resistance must narrow width by 2 * r_etch_um");
  require(nearVal(tab.wire_resistance_per_um("MET3", 0.10, 25.0), 0.065 / (0.10 + 2.0 * 0.005), 1e-9),
          "MET3 resistance must widen width for negative r_etch_um");

  // Verify process_name header validation & missing resistance policy
  const auto parsed = ircx::itf::readFile(itf_path);
  const auto lmap = ircx::field_solver::FieldStackAdapter::readLayerMapFile(map_path);
  const auto stack = ircx::field_solver::FieldStackAdapter::build(*parsed.technology, &lmap);

  // Excessive resistive etch collapsing min_w must be rejected during generation
  auto stack_bad_etch = stack;
  stack_bad_etch.routing_layers[1].resistive_etch = 0.05;  // >= wmin / 2 = 0.045
  requireThrows([&]() { (void)ircx::field_solver::PreRouteCaptabGenerator::generate(stack_bad_etch, {}); },
                "resistive_etch collapsing min_w");

  ircx::field_solver::PreRouteCaptabOptions bad_opts;
  bad_opts.process_name = "BAD\nPROCESS";
  requireThrows([&]() { (void)ircx::field_solver::PreRouteCaptabGenerator::generate(stack, bad_opts); },
                "whitespace/control chars in explicit process_name");

  // Missing resistance must throw when require_resistance=true and succeed when require_resistance=false
  auto stack_no_r = stack;
  stack_no_r.routing_layers[0].r_sheet_ohm.reset();
  ircx::field_solver::PreRouteCaptabOptions r_opts;
  r_opts.full_widths = false;
  r_opts.spacing_ratios = {1.0, 4.0};
  r_opts.fdm_config = sfs::fdm::FDM2DConfig::fast();
  r_opts.num_threads = 2;
  r_opts.require_resistance = true;
  requireThrows([&]() { (void)ircx::field_solver::PreRouteCaptabGenerator::generate(stack_no_r, r_opts); },
                "missing r_sheet with require_resistance=true");
  r_opts.require_resistance = false;
  const auto cap_only = ircx::field_solver::PreRouteCaptabGenerator::generate(stack_no_r, r_opts);
  require(nearVal(cap_only.metals[0].r_sheet_ohm, 0.0, 1e-12), "expected 0.0 r_sheet when require_resistance=false");

  // Verify writeStream preserves caller ostream format flags and precision
  std::ostringstream os;
  os << std::hex << std::setprecision(3);
  const auto flags_before = os.flags();
  const auto prec_before = os.precision();
  ircx::field_solver::PreRouteCaptabGenerator::writeStream(cap_only, os);
  require(os.flags() == flags_before && os.precision() == prec_before, "writeStream must preserve ostream state");

  // Verify missing GATE stack produces valid table where M1 has open+above only
  auto stack_no_gate = stack;
  stack_no_gate.gate_plane.reset();
  ircx::field_solver::PreRouteCaptabOptions ng_opts;
  ng_opts.full_widths = false;
  ng_opts.spacing_ratios = {1.0, 4.0};
  ng_opts.fdm_config = sfs::fdm::FDM2DConfig::fast();
  ng_opts.num_threads = 2;
  const std::string ng_path = (tmp.path() / "preroute_nogate.captab").string();
  (void)ircx::field_solver::PreRouteCaptabGenerator::generateToFile(stack_no_gate, ng_opts, ng_path);
  const auto ng_tab = opencaptab::OpenCapTab::load(ng_path);
  require(ng_tab.preroute_tables().at("MET1").plates.count(opencaptab::PlateCfg::kBelow) == 0,
          "MET1 without GATE must omit below plate");
  const auto ng_comp = ng_tab.query_3d_congestion_components("MET1", 0.09, 0.18, 0.5, 1.0, 0.5);
  require(ng_comp.c_total > 0.0 && std::abs(ng_comp.c_below) < 1e-12, "no-gate M1 query must succeed");
}

void testSignoffCaptabGen()
{
  TempDir tmp;
  const std::string itf_path = tmp.write("signoff_mock.itf", R"(
TECHNOLOGY = SIGNOFF_MOCK
GLOBAL_TEMPERATURE = 25.0
HALF_NODE_SCALE_FACTOR = 0.9

DIELECTRIC PASS { THICKNESS = 0.60 ER = 4.0 }
CONDUCTOR  M1   { THICKNESS = 0.18 WMIN = 0.09 SMIN = 0.09 RPSQ = 0.11 }
DIELECTRIC ILD0 { THICKNESS = 0.40 ER = 4.0 }
)");

  const std::string out_2t = (tmp.path() / "signoff_2t.captab").string();
  const std::string out_8t = (tmp.path() / "signoff_8t.captab").string();

  RCXI.captabGen({{"-itf", itf_path}, {"-out", out_2t}, {"-threads", 2}});
  RCXI.captabGen({{"-mode", std::string("signoff")}, {"-itf", itf_path}, {"-out", out_8t},
                  {"-preset", std::string("compact")}, {"-threads", 8}, {"-compress", 1}});

  // 2-thread vs 8-thread determinism: byte-identical gzip output.
  std::ifstream f1(out_2t, std::ios::binary), f4(out_8t, std::ios::binary);
  const std::string s1((std::istreambuf_iterator<char>(f1)), std::istreambuf_iterator<char>());
  const std::string s4((std::istreambuf_iterator<char>(f4)), std::istreambuf_iterator<char>());
  require(s1 == s4, "2-thread and 8-thread signoff captab_gen outputs must be byte-identical");

  const auto lib = ircx::signoff::readCapLibraryFile(out_2t);
  require(lib.layers.size() == 1, "unexpected signoff layer count");
  require(nearVal(lib.header.half_node_scale, 0.9, 1e-9), "signoff library must preserve HALF_NODE_SCALE_FACTOR");
  require(lib.header.process_model == "physical-post-etch", "wrong process model");
  require(lib.header.sampling_preset == "compact", "wrong default preset");
  require(s1.starts_with("\x1f\x8b"), "default compression must ignore the filename");
  for (std::size_t i = 0; i < lib.axes.size(); ++i)
    for (std::size_t j = 0; j < i; ++j) require(!(lib.axes[i] == lib.axes[j]), "duplicate axis");

  const auto raw_path = (tmp.path() / "raw.captab.gz").string();
  RCXI.captabGen({{"-itf", itf_path}, {"-out", raw_path}, {"-compress", 0}, {"-threads", 8}});
  std::ifstream raw(raw_path, std::ios::binary);
  std::ostringstream expected;
  ircx::signoff::serializeCapLibrary(lib, expected);
  require(std::string(std::istreambuf_iterator<char>(raw), {}) == expected.str(), "explicit raw output mismatch");

  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  for (const std::string mode : {"signoff", "preroute"}) {
    requireThrows([&] { RCXI.captabGen({{"-itf", itf_path}, {"-mode", mode}}); }, "missing -out");
    for (const std::string option : {"-directional", "-width_map", "-width_map_units"}) {
      requireThrows([&] { RCXI.captabGen({{"-itf", itf_path}, {"-out", out_2t}, {"-mode", mode}, {option, 1}}); }, option);
    }
  }
  for (const std::string name : {"-map", "-plane", "-ratios", "-apply_scale", "-process", "-etch_mode",
                                 "-widths_mode", "-via_cap_ff", "-allow_missing_rc"}) {
    requireThrows([&] { RCXI.captabGen({{"-itf", itf_path}, {"-out", out_2t}, {name, std::string("1")}}); }, name);
  }
  requireThrows([&] { RCXI.captabGen({{"-itf", itf_path}, {"-out", out_2t}, {"-mode", std::string("preroute")},
                                      {"--compress", 0}}); }, "compression in preroute mode");
  for (const std::string mode : {"grid", "v2"}) {
    requireThrows([&] { RCXI.captabGen({{"-itf", itf_path}, {"-out", out_2t}, {"-mode", mode}}); }, mode);
  }
  unsetenv("ECC_LOGGER_THROW_ON_ERROR");
}

}  // namespace

int main()
{
  testCommonValidationAndHMaxPreservation();
  testPreRouteOpenCapTabGeneratorAndEdgeCases();
  testSignoffCaptabGen();
  std::cout << "All RCXCaptabGenTest checks passed.\n";
  return EXIT_SUCCESS;
}
