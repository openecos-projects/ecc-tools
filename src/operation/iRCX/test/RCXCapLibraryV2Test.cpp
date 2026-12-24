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
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "v2/CapLibrary.hpp"
#include "v2/CapLibraryIO.hpp"
#include "v2/CapResponse.hpp"
#include "v2/TensorInterpolation.hpp"

namespace {

using namespace ircx::cap_v2;

void require(bool cond, const std::string& msg)
{
  if (!cond) {
    throw std::runtime_error("TEST FAILED: " + msg);
  }
}

void near(double actual, double expected, double tol, const std::string& msg)
{
  if (!std::isfinite(actual) || std::abs(actual - expected) > tol) {
    std::ostringstream ss;
    ss << msg << " (actual=" << actual << ", expected=" << expected << ", diff=" << std::abs(actual - expected)
       << ", tol=" << tol << ")";
    throw std::runtime_error(ss.str());
  }
}

CapLibrary makeSyntheticLibrary()
{
  CapLibrary lib;
  lib.header.capability_flags = kCapabilityBase | kCapabilityJointInteraction;
  lib.header.max_lateral_rank = 1;
  lib.header.lateral_window_um = 8.0;
  lib.header.half_node_scale = 0.9;
  lib.header.background_er = 1.0;
  lib.header.process_fingerprint = "synthetic-test-sha256";
  lib.header.solver_info = "unit-test";

  lib.layers.push_back({"M1", 0.09, 0.09, 0.09, 0.60, 0.80, 0.0});
  lib.layers.push_back({"M2", 0.09, 0.09, 0.09, 1.00, 1.22, 0.0});

  ContextId ctx_m2_open{1, ContextId::kSubstrate, ContextId::kOpen};
  lib.area_coeffs.push_back({ctx_m2_open, 0.035, 0.0, 0.0});

  // Axis 0: master width (log, PCHIP)
  AxisDef w_ax{AxisTransform::kLog, AxisInterp::kPchip, 1.0, {0.09, 0.18, 0.36, 0.72, 1.44}};
  // Axis 1: master width (log, linear) for multi-dim tensors where gap is PCHIP
  AxisDef w_lin{AxisTransform::kLog, AxisInterp::kLinear, 1.0, {0.09, 0.36, 1.44}};
  // Axis 2: gap (log, PCHIP)
  AxisDef g_pchip{AxisTransform::kLog, AxisInterp::kPchip, 1.0, {0.09, 0.18, 0.36, 0.72, 1.44, 2.88, 5.76}};
  // Axis 3: neighbor width (log, linear)
  AxisDef wn_ax{AxisTransform::kLog, AxisInterp::kLinear, 1.0, {0.09, 0.36, 1.44}};
  // Axis 4: coarse gap (log, linear) for joint interaction
  AxisDef g_joint{AxisTransform::kLog, AxisInterp::kLinear, 1.0, {0.09, 0.36, 1.44, 5.76}};

  lib.axes = {w_ax, w_lin, g_pchip, wn_ax, g_joint};

  // Isolated M2 fringe: F_ref(W) = 0.05 + 0.01 * log(W/0.09), F_below = 0, F_above = 0
  TensorTable iso;
  iso.kind = ResponseKind::kIsolated;
  iso.context = ctx_m2_open;
  iso.axis_ids = {0};
  iso.channel_transforms = {ValueTransform::kLinear, ValueTransform::kLinear, ValueTransform::kLinear};
  for (double w : w_ax.knots) {
    iso.payload.push_back(static_cast<float>(0.05 + 0.01 * std::log(w / 0.09)));
    iso.payload.push_back(0.0f);
    iso.payload.push_back(0.0f);
  }
  lib.tensors.push_back(std::move(iso));

  // LateralSide(W, g, w_n) -> [dC_ref, dC_below, dC_above, C_lat]
  TensorTable side;
  side.kind = ResponseKind::kLateralSide;
  side.context = ctx_m2_open;
  side.axis_ids = {1, 2, 3};
  side.channel_transforms = {ValueTransform::kLinear, ValueTransform::kLinear, ValueTransform::kLinear,
                             ValueTransform::kLogPositive};
  for (double w : w_lin.knots) {
    for (double g : g_pchip.knots) {
      for (double wn : wn_ax.knots) {
        const double clat = 0.012 * std::pow(0.09 / g, 0.75) * (1.0 + 0.04 * std::log(wn / 0.09)) *
                            (1.0 + 0.02 * std::log(w / 0.09));
        const double dref = -0.35 * clat;
        side.payload.push_back(static_cast<float>(dref));
        side.payload.push_back(0.0f);
        side.payload.push_back(0.0f);
        side.payload.push_back(static_cast<float>(clat));
      }
    }
  }
  lib.tensors.push_back(std::move(side));

  // JointInteraction 3D(W, g_L, g_R) -> [J_ref, J_below, J_above, J_lat_L, J_lat_R]
  TensorTable joint;
  joint.kind = ResponseKind::kLateralInteraction;
  joint.context = ctx_m2_open;
  joint.axis_ids = {1, 4, 4};
  joint.channel_transforms = {ValueTransform::kLinear, ValueTransform::kLinear, ValueTransform::kLinear,
                              ValueTransform::kLinear, ValueTransform::kLinear};
  for (double w : w_lin.knots) {
    const double wf = 0.09 / (w + 0.09);
    for (double gl : g_joint.knots) {
      for (double gr : g_joint.knots) {
        const double decay = std::exp(-(gl + gr) / 0.36) * wf;
        const double jref = +0.004 * decay;
        const double jlat_l = -0.003 * decay * (gr / (gl + gr));
        const double jlat_r = -0.003 * decay * (gl / (gl + gr));
        joint.payload.push_back(static_cast<float>(jref));
        joint.payload.push_back(0.0f);
        joint.payload.push_back(0.0f);
        joint.payload.push_back(static_cast<float>(jlat_l));
        joint.payload.push_back(static_cast<float>(jlat_r));
      }
    }
  }
  lib.tensors.push_back(std::move(joint));
  lib.validate();
  lib.buildIndices();
  return lib;
}

void testRoundTripAndIntegrity()
{
  const CapLibrary orig = makeSyntheticLibrary();
  const auto tmp_dir = std::filesystem::temp_directory_path() / "ircx_v2_test";
  std::filesystem::create_directories(tmp_dir);
  const auto raw_path = (tmp_dir / "lib.captab").string();
  const auto gz_path = (tmp_dir / "lib.captab.gz").string();
  const auto text_path = (tmp_dir / "legacy.captab").string();

  writeCapLibraryFile(raw_path, orig, /*compress=*/false);
  writeCapLibraryFile(gz_path, orig, /*compress=*/true);
  {
    std::ofstream out(text_path);
    out << "IRCX_CAP_TABLE_V2\n";
  }

  require(isCapLibraryV2File(raw_path), "raw V2 file not detected");
  require(isCapLibraryV2File(gz_path), "gzipped V2 file not detected");
  require(!isCapLibraryV2File(text_path), "V2 text file falsely detected as V3");

  const CapLibrary loaded_raw = readCapLibraryFile(raw_path);
  const CapLibrary loaded_gz = readCapLibraryFile(gz_path);
  require(loaded_raw.layers.size() == orig.layers.size(), "layer count mismatch");
  require(loaded_gz.tensors.size() == orig.tensors.size(), "tensor count mismatch after gzip");
  require(loaded_gz.header.process_fingerprint == orig.header.process_fingerprint, "fingerprint mismatch");
  for (std::size_t t = 0; t < orig.tensors.size(); ++t) {
    require(loaded_raw.tensors[t].payload == orig.tensors[t].payload, "raw payload mismatch");
    require(loaded_gz.tensors[t].payload == orig.tensors[t].payload, "gzip payload mismatch");
  }

  // Corrupt one byte and verify CRC32 rejection.
  std::ostringstream ss;
  serializeCapLibrary(orig, ss);
  std::string bytes = ss.str();
  bytes[bytes.size() / 2] ^= 0x55;
  bool threw = false;
  try {
    std::istringstream bad(bytes);
    (void)deserializeCapLibrary(bad);
  } catch (const std::runtime_error& e) {
    threw = std::string(e.what()).find("CRC32") != std::string::npos;
  }
  require(threw, "corrupted byte did not trigger CRC32 failure");

  // Truncated buffer rejected.
  threw = false;
  try {
    std::istringstream trunc(bytes.substr(0, 20));
    (void)deserializeCapLibrary(trunc);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  require(threw, "truncated V2 buffer was accepted");

  std::filesystem::remove_all(tmp_dir);
}

void testPchipAccuracyAndMonotonicity()
{
  CapLibrary lib;
  lib.layers.push_back({"M1", 0.1, 0.1, 0.1, 0.5, 0.7, 0.0});
  AxisDef g_log_pchip{AxisTransform::kLog, AxisInterp::kPchip, 1.0, {0.1, 0.2, 0.4, 0.8, 1.6, 3.2}};
  AxisDef g_log_lin{AxisTransform::kLog, AxisInterp::kLinear, 1.0, {0.1, 0.2, 0.4, 0.8, 1.6, 3.2}};
  AxisDef step_ax{AxisTransform::kLinear, AxisInterp::kPchip, 1.0, {0.0, 1.0, 2.0, 3.0, 4.0}};
  lib.axes = {g_log_pchip, g_log_lin, step_ax};

  auto f_curve = [](double g) { return 0.05 / std::pow(g + 0.03, 0.85); };
  TensorTable t_pchip, t_lin;
  t_pchip.kind = ResponseKind::kIsolated;
  t_pchip.context = {0, ContextId::kSubstrate, ContextId::kOpen};
  t_pchip.axis_ids = {0};
  t_pchip.channel_transforms = {ValueTransform::kLogPositive};

  t_lin.kind = ResponseKind::kRetention;
  t_lin.context = {0, ContextId::kSubstrate, ContextId::kOpen};
  t_lin.axis_ids = {1};
  t_lin.channel_transforms = {ValueTransform::kLogPositive};

  for (double g : g_log_pchip.knots) {
    t_pchip.payload.push_back(static_cast<float>(f_curve(g)));
    t_lin.payload.push_back(static_cast<float>(f_curve(g)));
  }

  // Monotone step function: must never overshoot [0, 1]
  TensorTable t_step;
  t_step.kind = ResponseKind::kTransmission;
  t_step.context = {0, ContextId::kSubstrate, ContextId::kOpen};
  t_step.axis_ids = {2};
  t_step.channel_transforms = {ValueTransform::kLinear};
  t_step.payload = {0.0f, 0.0f, 1.0f, 1.0f, 1.0f};

  lib.tensors = {t_pchip, t_lin, t_step};
  for (const auto& t : lib.tensors) {
    t.validate(lib.axes);
  }

  // Exact knot recovery + log-log PCHIP beats log-log linear on midpoints.
  double max_err_pchip = 0.0;
  double max_err_lin = 0.0;
  for (std::size_t i = 0; i + 1 < g_log_pchip.knots.size(); ++i) {
    const double gm = std::sqrt(g_log_pchip.knots[i] * g_log_pchip.knots[i + 1]);
    double vp = 0.0, vl = 0.0;
    const double x[1] = {gm};
    evaluateTensor(lib, lib.tensors[0], x, {&vp, 1});
    evaluateTensor(lib, lib.tensors[1], x, {&vl, 1});
    const double truth = f_curve(gm);
    max_err_pchip = std::max(max_err_pchip, std::abs(vp - truth) / truth);
    max_err_lin = std::max(max_err_lin, std::abs(vl - truth) / truth);
  }
  require(max_err_pchip < 0.002, "log-log PCHIP relative error exceeded 0.2%");
  require(max_err_pchip < max_err_lin * 0.25, "PCHIP did not significantly outperform linear interpolation");

  // Monotonicity on step curve (no overshoot/undershoot)
  double prev = -1.0;
  for (int i = 0; i <= 40; ++i) {
    const double x[1] = {0.1 * i};
    double v = 0.0;
    evaluateTensor(lib, lib.tensors[2], x, {&v, 1});
    require(v >= -1e-12 && v <= 1.0 + 1e-12, "PCHIP overshot monotone step bounds");
    require(v >= prev - 1e-12, "PCHIP violated monotonicity");
    prev = v;
  }
}

void testBaseResponseReconstruction()
{
  const CapLibrary lib = makeSyntheticLibrary();
  const ContextId ctx{1, ContextId::kSubstrate, ContextId::kOpen};

  // 1. Isolated wide wire: exact linear area scaling beyond last width knot (W = 10 um >> 1.44 um).
  const auto r_wide = evaluateBase(lib, {ctx, 10.0, std::nullopt, std::nullopt});
  require(r_wide.status == QueryStatus::kOk, "wide isolated query failed");
  const double expected_fringe_clamped = 0.05 + 0.01 * std::log(1.44 / 0.09);
  near(r_wide.c_ref, 0.035 * 10.0 + expected_fringe_clamped, 1e-6, "wide wire analytical area term mismatch");
  require(r_wide.c_below == 0.0 && r_wide.c_above == 0.0 && r_wide.c_left == 0.0 && r_wide.c_right == 0.0,
          "structural zeros violated on isolated open wire");

  // 2. Mirror symmetry: swapping left and right swaps c_left/c_right identically.
  const LateralNeighbor n1{0.18, 0.25};
  const LateralNeighbor n2{0.50, 0.80};
  const auto r_lr = evaluateBase(lib, {ctx, 0.20, n1, n2});
  const auto r_rl = evaluateBase(lib, {ctx, 0.20, n2, n1});
  require(r_lr.status == QueryStatus::kOk && r_rl.status == QueryStatus::kOk, "asymmetric queries failed");
  near(r_lr.c_ref, r_rl.c_ref, 1e-9, "mirror c_ref mismatch");
  near(r_lr.c_left, r_rl.c_right, 1e-9, "mirror c_left/c_right mismatch");
  near(r_lr.c_right, r_rl.c_left, 1e-9, "mirror c_right/c_left mismatch");

  // 3. Out-of-window neighbor (> 8.0 um) treated as absent.
  const auto r_far = evaluateBase(lib, {ctx, 0.36, LateralNeighbor{0.09, 12.0}, std::nullopt});
  const auto r_iso = evaluateBase(lib, {ctx, 0.36, std::nullopt, std::nullopt});
  near(r_far.c_ref, r_iso.c_ref, 1e-12, "out-of-window neighbor altered c_ref");
  require(r_far.c_left == 0.0, "out-of-window neighbor produced nonzero coupling");

  // 4. Invalid geometry & missing context report explicit status.
  require(evaluateBase(lib, {ctx, -0.1, std::nullopt, std::nullopt}).status == QueryStatus::kInvalidGeometry,
          "negative width not rejected");
  const ContextId missing_ctx{0, ContextId::kSubstrate, 1};
  require(evaluateBase(lib, {missing_ctx, 0.1, std::nullopt, std::nullopt}).status == QueryStatus::kMissingContext,
          "missing context not reported");
}

void testSchemaAndPairPhysics()
{
  // 1. Strict schema validation rejects malformed kLayerPair (2 axes instead of 3).
  {
    CapLibrary bad = makeSyntheticLibrary();
    TensorTable t;
    t.kind = ResponseKind::kLayerPair;
    t.context = {0, ContextId::kSubstrate, ContextId::kOpen, 1};
    t.axis_ids = {0, 0};
    t.channel_transforms = {ValueTransform::kLinear, ValueTransform::kLinear, ValueTransform::kLinear,
                            ValueTransform::kLinear};
    t.payload.assign(bad.axes[0].knots.size() * bad.axes[0].knots.size() * 4, 0.01f);
    bad.tensors.push_back(std::move(t));
    bool threw = false;
    try {
      bad.validate();
    } catch (const std::runtime_error&) {
      threw = true;
    }
    require(threw, "malformed kLayerPair with 2 axes was accepted");
  }

  // 2. Wide-wire overlap area extension & far-field tail decay beyond xi_max.
  {
    CapLibrary lib;
    lib.header.capability_flags = kCapabilityBase | kCapabilityLayerPair;
    lib.layers.push_back({"M1", 0.09, 0.09, 0.09, 0.60, 0.80, 0.0});
    lib.layers.push_back({"M2", 0.09, 0.09, 0.09, 0.92, 1.12, 0.0});
    const double a_m1_m2 = 0.25;  // fF/um^2 parallel-plate capacitance between M1 and M2
    lib.area_coeffs.push_back({{0, ContextId::kSubstrate, ContextId::kOpen}, 0.05, 0.0, 0.0});
    lib.area_coeffs.push_back({{0, ContextId::kSubstrate, 1}, 0.05, 0.0, a_m1_m2});
    lib.axes.push_back({AxisTransform::kLog, AxisInterp::kLinear, 1.0, {0.09, 0.36, 1.00}});
    lib.axes.push_back({AxisTransform::kPiecewiseOffset, AxisInterp::kPchip, 1.0, {0.0, 1.0, 2.5, 4.0}});

    TensorTable pt;
    pt.kind = ResponseKind::kLayerPair;
    pt.context = {0, ContextId::kSubstrate, ContextId::kOpen, 1};
    pt.axis_ids = {0, 0, 1};
    pt.channel_transforms = {ValueTransform::kLogPositive, ValueTransform::kLinear, ValueTransform::kLinear,
                             ValueTransform::kLinear};
    for (double w : lib.axes[0].knots) {
      for (double v : lib.axes[0].knots) {
        for (double xi : lib.axes[1].knots) {
          const double ov = (xi <= 1.0) ? std::min(w, v) * (1.0 - 0.5 * xi) : 0.0;
          const double cf = std::max(1e-4, a_m1_m2 * ov + 0.02 * std::exp(-0.8 * xi));
          pt.payload.push_back(static_cast<float>(cf));
          pt.payload.push_back(static_cast<float>(0.3 * cf));
          pt.payload.push_back(0.0f);
          pt.payload.push_back(0.0f);
        }
      }
    }
    lib.tensors.push_back(std::move(pt));
    lib.validate();
    lib.buildIndices();

    // Wide-wire overlap: centered 2 um vs 4 um wires must grow by exact a_m1_m2 * 2.0 (not saturate at 1.0 um!).
    const ContextId pctx{0, ContextId::kSubstrate, ContextId::kOpen, 1};
    const auto p2 = evaluateLayerPair(lib, {pctx, 2.0, 2.0, 0.0, std::nullopt, std::nullopt});
    const auto p4 = evaluateLayerPair(lib, {pctx, 4.0, 4.0, 0.0, std::nullopt, std::nullopt});
    require(p2.status == QueryStatus::kOk && p4.status == QueryStatus::kOk, "wide-wire pair evaluation failed");
    near(p4.c_finite - p2.c_finite, a_m1_m2 * 2.0, 1e-4, "wide-wire pair overlap did not scale with parallel-plate area");

    // Far-field decay beyond xi_max (xi=4.0 -> edge_gap ~ 1.2 um vs edge_gap = 5.0 um).
    const auto p_edge = evaluateLayerPair(lib, {pctx, 0.09, 0.09, 1.30, std::nullopt, std::nullopt});
    const auto p_far = evaluateLayerPair(lib, {pctx, 0.09, 0.09, 5.10, std::nullopt, std::nullopt});
    require(p_edge.status == QueryStatus::kOk && p_far.status == QueryStatus::kOk, "far-field pair query failed");
    require(p_far.c_finite < p_edge.c_finite * 0.25, "far-field pair coupling failed to decay beyond xi_max");
  }
}

}  // namespace

int main()
{
  try {
    testRoundTripAndIntegrity();
    testPchipAccuracyAndMonotonicity();
    testBaseResponseReconstruction();
    testSchemaAndPairPhysics();
    std::cout << "RCXCapLibraryV2Test: all tests passed.\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
