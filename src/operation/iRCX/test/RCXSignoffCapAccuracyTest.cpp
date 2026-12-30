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
#include <omp.h>

#include <algorithm>
#include <any>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "FieldStackAdapter.hpp"
#include "ProcessReader.hpp"
#include "RCXInterface.hpp"
#include "signoff/CapLibraryBuilder.hpp"
#include "signoff/CapLibraryIO.hpp"
#include "signoff/CapResponse.hpp"
#include "signoff/CharacterizationScene.hpp"
#include "support/TestSupport.hpp"

namespace {

using namespace ircx;
using namespace ircx::signoff;
using namespace ircx::field_solver;
using namespace ircx::field_solver::signoff;

void require(bool cond, const std::string& msg)
{
  if (!cond) {
    throw std::runtime_error("TEST FAILED: " + msg);
  }
}

double percentile(std::vector<double> values, double p)
{
  if (values.empty()) return 0.0;
  std::sort(values.begin(), values.end());
  const std::size_t idx
      = std::min(values.size() - 1, static_cast<std::size_t>(std::ceil(p * static_cast<double>(values.size())) - 1.0));
  return values[idx];
}

int mainImpl(int argc, char** argv)
{
  SamplingPreset preset = SamplingPreset::kFast;
  std::string preset_str = "fast";
  if (argc > 1) {
    preset_str = argv[1];
    if (preset_str == "compact") preset = SamplingPreset::kCompact;
    if (preset_str == "accurate") preset = SamplingPreset::kAccurate;
  }

  // 3-metal layered dielectric ITF stack for fast full-pipeline CTest validation.
  const std::string itf_3m = R"(
TECHNOLOGY = TEST55_3M
GLOBAL_TEMPERATURE = 25
DIELECTRIC PASS  { THICKNESS=1.00 ER=4.2 }
DIELECTRIC IMD3  { THICKNESS=0.20 ER=3.1 }
CONDUCTOR M3 { THICKNESS=0.22 WMIN=0.09 SMIN=0.09 RPSQ=0.10 }
DIELECTRIC CAP2  { THICKNESS=0.04 ER=5.0 }
DIELECTRIC IMD2  { THICKNESS=0.18 ER=3.1 }
CONDUCTOR M2 { THICKNESS=0.20 WMIN=0.09 SMIN=0.09 RPSQ=0.11 }
DIELECTRIC CAP1  { THICKNESS=0.04 ER=5.0 }
DIELECTRIC IMD1  { THICKNESS=0.18 ER=3.1 }
CONDUCTOR M1 { THICKNESS=0.18 WMIN=0.09 SMIN=0.09 RPSQ=0.12 }
DIELECTRIC ILD0  { THICKNESS=0.55 ER=4.0 }
VIA V1 { FROM=M1 TO=M2 AREA=0.0081 RPV=3.0 }
VIA V2 { FROM=M2 TO=M3 AREA=0.0081 RPV=3.0 }
)";

  const ircx::test::TemporaryDirectory workspace("ircx_signoff_acc_test");
  const auto& tmp_dir = workspace.path();
  const auto itf_path = (tmp_dir / "test55_3m.itf").string();
  const auto gz_path = (tmp_dir / "test55_3m.captab").string();
  {
    std::ofstream out(itf_path);
    out << itf_3m;
  }

  // Build via public RCXI.captabGen(-mode signoff) entrypoint (pure process, zero -map!).
  const int threads = std::min(64, std::max(4, omp_get_max_threads()));
  RCXI.captabGen(std::map<std::string, std::any>{
      {"-mode", std::string("signoff")},
      {"-itf", itf_path},
      {"-out", gz_path},
      {"-preset", preset_str},
      {"-domain", std::string("6.0")},
      {"-threads", std::to_string(threads)},
  });

  const auto gz_bytes = std::filesystem::file_size(gz_path);
  const CapLibrary lib = readCapLibraryFile(gz_path);
  require(lib.layers.size() == 3, "expected 3 layers in signoff library");

  const auto parsed = parseProcess(itf_3m, "test55_3m.itf");
  const FieldStack stack = FieldStackAdapter::build(*parsed.technology, /*layer_map=*/nullptr);
  const sfs::fdm::FDM2DConfig fdm_cfg;

  // --- 1. Base cross-section held-out accuracy ---
  std::vector<BaseSceneSpec> base_cases;
  for (const ContextId ctx : std::vector<ContextId>{
           {0, ContextId::kSubstrate, ContextId::kOpen},
           {1, 0, 2},
           {1, ContextId::kSubstrate, ContextId::kOpen},
           {2, 1, ContextId::kOpen},
       }) {
    for (double w : {0.07, 0.13, 0.55, 2.20}) {
      base_cases.push_back({ctx.master, ctx.lower, ctx.upper, w, std::nullopt, std::nullopt, false});
    }
    base_cases.push_back({ctx.master, ctx.lower, ctx.upper, 0.12, LateralNeighbor{0.18, 0.15}, std::nullopt, false});
    base_cases.push_back(
        {ctx.master, ctx.lower, ctx.upper, 0.10, LateralNeighbor{0.12, 0.11}, LateralNeighbor{0.25, 0.27}, false});
    base_cases.push_back(
        {ctx.master, ctx.lower, ctx.upper, 0.09, LateralNeighbor{0.09, 0.09}, LateralNeighbor{0.09, 0.09}, false});
  }

  std::vector<double> self_errs, row_l1_errs;
  for (const auto& spec : base_cases) {
    const SolvedBaseRow truth = solveBaseScene(stack, spec, fdm_cfg);
    const BaseCapResult pred = evaluateBase(
        lib, {{spec.master_idx, spec.lower_idx, spec.upper_idx}, spec.master_width_um, spec.left, spec.right});
    require(pred.status == QueryStatus::kOk, "signoff base eval failed");
    const double c_self = truth.self();
    self_errs.push_back(std::abs(pred.self() - c_self) / c_self);
    row_l1_errs.push_back((std::abs(pred.c_ref - truth.c_ref) + std::abs(pred.c_below - truth.c_below)
                           + std::abs(pred.c_above - truth.c_above) + std::abs(pred.c_left - truth.c_left)
                           + std::abs(pred.c_right - truth.c_right))
                          / c_self);
  }

  // --- 2. Adjacent finite-conductor pair + lateral shielding held-out accuracy ---
  std::vector<PairSceneSpec> pair_cases;
  for (const ContextId pctx : std::vector<ContextId>{
           {1, ContextId::kSubstrate, ContextId::kOpen, 2},
           {1, 0, ContextId::kOpen, 2},
       }) {
    for (double off : {0.0, 0.09, 0.22}) {
      pair_cases.push_back(
          {{pctx.master, pctx.lower, pctx.upper, 0.09, std::nullopt, std::nullopt, false}, pctx.other, 0.09, off});
      pair_cases.push_back({{pctx.master, pctx.lower, pctx.upper, 0.09, LateralNeighbor{0.09, 0.09}, std::nullopt, false},
                            pctx.other,
                            0.09,
                            off});
      pair_cases.push_back({{pctx.master, pctx.lower, pctx.upper, 0.09, std::nullopt, LateralNeighbor{0.09, 0.09}, false},
                            pctx.other,
                            0.09,
                            off});
      pair_cases.push_back(
          {{pctx.master, pctx.lower, pctx.upper, 0.09, LateralNeighbor{0.09, 0.09}, LateralNeighbor{0.09, 0.09}, false},
           pctx.other,
           0.09,
           off});
    }
  }

  std::vector<double> pair_row_errs;
  for (const auto& ps : pair_cases) {
    const SolvedPairRow truth = solvePairScene(stack, ps, fdm_cfg);
    BaseCapResult pred = evaluateBase(
        lib,
        {{ps.base.master_idx, ps.base.lower_idx, ps.base.upper_idx}, ps.base.master_width_um, ps.base.left, ps.base.right});
    const PairCapResult pres = evaluateLayerPair(lib,
                                                 {{ps.base.master_idx, ps.base.lower_idx, ps.base.upper_idx, ps.other_idx},
                                                  ps.base.master_width_um,
                                                  ps.other_width_um,
                                                  ps.offset_um,
                                                  ps.base.left,
                                                  ps.base.right},
                                                 &pred);
    require(pres.status == QueryStatus::kOk, "signoff pair eval failed");
    const double cf_pred = applyPairRedistribution(pred, pres);
    const double truth_self = truth.with_finite.self() + truth.c_finite;
    const double l1
        = (std::abs(pred.c_ref - truth.with_finite.c_ref) + std::abs(pred.c_below - truth.with_finite.c_below)
           + std::abs(pred.c_above - truth.with_finite.c_above) + std::abs(pred.c_left - truth.with_finite.c_left)
           + std::abs(pred.c_right - truth.with_finite.c_right) + std::abs(cf_pred - truth.c_finite))
          / truth_self;
    pair_row_errs.push_back(l1);
  }

  // Verify that both directions read the characterized screen, including non-default samples.
  auto changed = lib;
  for (auto& tensor : changed.tensors) {
    if (tensor.kind == ResponseKind::kTransmission) std::fill(tensor.payload.begin(), tensor.payload.end(), .375f);
  }
  require(evaluateTransmission(changed, 2, 0, 1, .25, 1.5) == .375, "transmission tensor ignored");
  const double t1_lo = evaluateTransmission(lib, 0, 2, 1, 0.25, 1.5);
  const double t1_hi = evaluateTransmission(lib, 0, 2, 1, 0.75, 1.5);
  require(t1_lo > t1_hi && t1_hi > 0.0 && t1_lo < 1.0, "single-screen transmission not strictly decreasing");

  // --- 4. Two-screen aligned vs staggered transmission physics check on 4-metal stack ---
  const std::string itf_4m = R"(
TECHNOLOGY = TEST55_4M_TRA
GLOBAL_TEMPERATURE = 25
DIELECTRIC PASS { THICKNESS=0.80 ER=4.2 }
CONDUCTOR M4 { THICKNESS=0.22 WMIN=0.09 SMIN=0.09 RPSQ=0.10 }
DIELECTRIC IMD3 { THICKNESS=0.22 ER=3.1 }
CONDUCTOR M3 { THICKNESS=0.22 WMIN=0.09 SMIN=0.09 RPSQ=0.10 }
DIELECTRIC IMD2 { THICKNESS=0.22 ER=3.1 }
CONDUCTOR M2 { THICKNESS=0.20 WMIN=0.09 SMIN=0.09 RPSQ=0.11 }
DIELECTRIC IMD1 { THICKNESS=0.22 ER=3.1 }
CONDUCTOR M1 { THICKNESS=0.18 WMIN=0.09 SMIN=0.09 RPSQ=0.12 }
DIELECTRIC ILD0 { THICKNESS=0.55 ER=4.0 }
)";
  const auto p4 = parseProcess(itf_4m, "test4m.itf");
  const FieldStack s4 = FieldStackAdapter::build(*p4.technology, nullptr);
  const double t2_stag = solveTransmissionFactor(s4, 0, 3, 1, 0.30, 2, 0.30, 0.0, 1.5, fdm_cfg);
  const double t2_align = solveTransmissionFactor(s4, 0, 3, 1, 0.30, 2, 0.30, 1.0, 1.5, fdm_cfg);
  require(t2_stag > 0.0 && t2_align > t2_stag * 1.5, "two-screen aligned transmission must exceed staggered");

  const double p95_self = percentile(self_errs, 0.95);
  const double p95_row = percentile(row_l1_errs, 0.95);
  const double p95_pair = percentile(pair_row_errs, 0.95);

  std::cout << std::fixed << std::setprecision(4) << "signoff full-pipeline validation (" << preset_str << "):\n"
            << "  gzip size=" << gz_bytes << " B\n"
            << "  base held-out (" << base_cases.size() << "): self P95=" << (100.0 * p95_self)
            << "%, row L1 P95=" << (100.0 * p95_row) << "%\n"
            << "  pair+shield held-out (" << pair_cases.size() << "): row L1 P95=" << (100.0 * p95_pair) << "%\n"
            << "  1-screen T(0.25/0.75)=" << t1_lo << "/" << t1_hi << ", 2-screen T(stag/align)=" << t2_stag << "/"
            << t2_align << "\n";

  const double base_gate = (preset == SamplingPreset::kFast) ? 0.025 : 0.015;
  const double pair_gate = (preset == SamplingPreset::kFast) ? 0.025 : 0.020;
  require(p95_self <= base_gate, "base self P95 exceeded gate");
  require(p95_row <= base_gate * 1.25, "base row L1 P95 exceeded gate");
  require(p95_pair <= pair_gate, "pair+shield row L1 P95 exceeded gate");
  return 0;
}

}  // namespace

int main(int argc, char** argv)
{
  try {
    return mainImpl(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
