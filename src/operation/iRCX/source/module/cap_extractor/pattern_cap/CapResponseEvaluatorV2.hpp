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
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "LayerTable.hpp"
#include "ProcessBinding.hpp"
#include "ProcessEvaluator.hpp"
#include "ProcessTechnology.hpp"
#include "v2/CapLibrary.hpp"
#include "v2/CapResponse.hpp"

namespace ircx::pattern_cap {

// Typed runtime evaluator for IRCX_CAPTAB_V2 libraries.
// Binds design layer indices to V2 process layer indices once per corner, evaluates canonical
// ordered capacitive etch via ProcessEvaluator to obtain post-etch physical coordinates
// (including asymmetric center shifts), and queries V2 tensor tables with zero string keys.
class CapResponseEvaluatorV2
{
 public:
  CapResponseEvaluatorV2(std::shared_ptr<const cap_v2::CapLibrary> lib, const ProcessTechnology* process,
                         LayerTable& layer_table)
      : lib_(std::move(lib))
  {
    if (!lib_) return;

    if (process != nullptr) {
      if (std::abs(lib_->header.half_node_scale - process->geometry_scale) > 1e-6) {
        throw std::runtime_error("CapResponseEvaluatorV2: V2 library half_node_scale (" +
                                 std::to_string(lib_->header.half_node_scale) +
                                 ") does not match corner process HALF_NODE_SCALE_FACTOR (" +
                                 std::to_string(process->geometry_scale) + ")");
      }
    }

    std::unordered_map<std::string, const ProcessConductor*> proc_conds;
    if (process != nullptr) {
      for (const auto& c : process->conductors) {
        proc_conds.emplace(c.get_layer_name(), &c);
      }
    }

    for (const auto& [design_lid, _dname] : layer_table.get_design_idx_to_name_map()) {
      const auto* proc_name = findProcessLayerName(layer_table, design_lid);
      if (!proc_name) continue;
      const auto v2_idx = lib_->layerIndex(*proc_name);
      if (!v2_idx.has_value()) continue;
      design_to_v2_[design_lid] = *v2_idx;
      v2_to_design_[*v2_idx] = design_lid;
      if (const auto cit = proc_conds.find(*proc_name); cit != proc_conds.end()) {
        const ProcessConductor* cond = cit->second;
        const auto& lmeta = lib_->layers[*v2_idx];
        const double lib_thick = lmeta.z1_um - lmeta.z0_um;
        if (cond->get_thickness() > 0.0 && std::abs(lib_thick - cond->get_thickness()) > 1e-3) {
          throw std::runtime_error("CapResponseEvaluatorV2: V2 library thickness mismatch on layer '" + *proc_name +
                                   "' (lib=" + std::to_string(lib_thick) +
                                   ", process=" + std::to_string(cond->get_thickness()) + ")");
        }
        design_to_cond_[design_lid] = cond;
        const bool has_etch = (std::abs(cond->get_etch() + cond->get_capacitive_only_etch()) > 1e-12) ||
                              !cond->get_etch_table_list().empty();
        design_has_etch_[design_lid] = has_etch;
      }
    }
    if (design_to_v2_.empty()) {
      throw std::runtime_error("CapResponseEvaluatorV2: no design routing layers matched the V2 library");
    }
  }

  const cap_v2::CapLibrary& library() const { return *lib_; }
  double lateralWindowUm() const { return lib_ ? lib_->header.lateral_window_um : 8.0; }

  std::optional<std::uint16_t> toV2Layer(int32_t design_lid) const
  {
    const auto it = design_to_v2_.find(design_lid);
    return it == design_to_v2_.end() ? std::nullopt : std::optional<std::uint16_t>(it->second);
  }

  // Return adjacent routing layers (design_layer_idx, vertical_gap_um) strictly between below_lid and above_lid.
  std::vector<std::pair<int32_t, double>> adjacentFiniteLayers(int32_t master_lid, int32_t below_lid,
                                                               int32_t above_lid) const
  {
    std::vector<std::pair<int32_t, double>> out;
    if (!lib_ || (lib_->header.capability_flags & cap_v2::kCapabilityLayerPair) == 0) {
      return out;
    }
    const auto m_opt = toV2Layer(master_lid);
    if (!m_opt) return out;
    const std::uint16_t m = *m_opt;
    const int lo_bound = (below_lid > 0 && toV2Layer(below_lid).has_value()) ? static_cast<int>(*toV2Layer(below_lid)) : -1;
    const int hi_bound = (above_lid > 0 && toV2Layer(above_lid).has_value())
                             ? static_cast<int>(*toV2Layer(above_lid))
                             : static_cast<int>(lib_->layers.size());

    for (int cand : {static_cast<int>(m) - 1, static_cast<int>(m) + 1}) {
      if (cand <= lo_bound || cand >= hi_bound) continue;
      if (cand < 0 || cand >= static_cast<int>(lib_->layers.size())) continue;
      const auto dit = v2_to_design_.find(static_cast<std::uint16_t>(cand));
      if (dit == v2_to_design_.end()) continue;
      const double h = cap_v2::layerVerticalGap(lib_->layers[m], lib_->layers[static_cast<std::size_t>(cand)]);
      out.emplace_back(dit->second, h);
    }
    return out;
  }

  struct PieceGeometry
  {
    int32_t master_lid = 0;
    int32_t below_lid = 0;  // 0 = SUBSTRATE
    int32_t above_lid = 0;  // 0 = OPEN
    double master_width_um = 0.0;
    std::optional<cap_v2::LateralNeighbor> left;
    std::optional<cap_v2::LateralNeighbor> right;
    int32_t finite_lid = 0;  // 0 = none
    double finite_width_um = 0.0;
    double finite_offset_um = 0.0;
  };

  // Evaluate piece capacitance vector matching PatternCapExtractor layout:
  //   [c_ref, c_left (if left), c_right (if right), c_below, c_above, c_finite (if finite)]
  // Returns empty vector only if context is missing or physical geometry becomes degenerate after etch.
  std::vector<double> evaluatePiece(const PieceGeometry& drawn) const
  {
    const auto m_opt = toV2Layer(drawn.master_lid);
    if (!m_opt) return {};
    cap_v2::ContextId ctx;
    ctx.master = *m_opt;
    if (drawn.below_lid > 0) {
      const auto lo_opt = toV2Layer(drawn.below_lid);
      if (!lo_opt) return {};
      ctx.lower = *lo_opt;
    } else {
      ctx.lower = cap_v2::ContextId::kSubstrate;
    }
    if (drawn.above_lid > 0) {
      const auto hi_opt = toV2Layer(drawn.above_lid);
      if (!hi_opt) return {};
      ctx.upper = *hi_opt;
    } else {
      ctx.upper = cap_v2::ContextId::kOpen;
    }

    // Apply canonical ordered capacitive etch (VWS stages -> scalar etch) to obtain silicon geometry.
    double mw = drawn.master_width_um;
    double master_shift = 0.0;
    std::optional<cap_v2::LateralNeighbor> left_phys = drawn.left;
    std::optional<cap_v2::LateralNeighbor> right_phys = drawn.right;

    if (const auto hit = design_has_etch_.find(drawn.master_lid); hit != design_has_etch_.end() && hit->second) {
      const ProcessConductor* cond = design_to_cond_.at(drawn.master_lid);
      std::vector<WireGeometryInput> wires;
      wires.reserve(3);
      std::size_t idx_left = kNoWireNeighbor;
      std::size_t idx_master = 0;
      std::size_t idx_right = kNoWireNeighbor;
      if (drawn.left.has_value()) {
        idx_left = wires.size();
        const double cx = -0.5 * drawn.master_width_um - drawn.left->gap_um - 0.5 * drawn.left->width_um;
        WireGeometryInput wi{};
        wi.conductor = cond;
        wi.center = cx;
        wi.width = drawn.left->width_um;
        wi.spans = {{0.0, 1.0, kNoWireNeighbor, 1}};
        wires.push_back(std::move(wi));
      }
      idx_master = wires.size();
      const std::size_t m_lo_nb = idx_left;
      const std::size_t m_hi_nb = drawn.right.has_value() ? (idx_master + 1) : kNoWireNeighbor;
      {
        WireGeometryInput wi{};
        wi.conductor = cond;
        wi.center = 0.0;
        wi.width = drawn.master_width_um;
        wi.spans = {{0.0, 1.0, m_lo_nb, m_hi_nb}};
        wires.push_back(std::move(wi));
      }
      if (drawn.right.has_value()) {
        idx_right = wires.size();
        const double cx = +0.5 * drawn.master_width_um + drawn.right->gap_um + 0.5 * drawn.right->width_um;
        WireGeometryInput wi{};
        wi.conductor = cond;
        wi.center = cx;
        wi.width = drawn.right->width_um;
        wi.spans = {{0.0, 1.0, idx_master, kNoWireNeighbor}};
        wires.push_back(std::move(wi));
      }
      const auto prof = evaluateWireEtchProfiles(wires, ProcessEffectType::kCapacitance, EtchDimensions::kPlanar);
      if (!prof || prof->size() != wires.size()) {
        return {};
      }
      const auto& mg = (*prof)[idx_master].front().geometry;
      mw = mg.width;
      master_shift = mg.center_shift;
      const double m_xl = master_shift - 0.5 * mw;
      const double m_xr = master_shift + 0.5 * mw;
      if (idx_left != kNoWireNeighbor) {
        const auto& lg = (*prof)[idx_left].front().geometry;
        const double l_xr = wires[idx_left].center + lg.center_shift + 0.5 * lg.width;
        const double g = m_xl - l_xr;
        if (!(lg.width > 0.0 && g > 0.0)) return {};
        left_phys = cap_v2::LateralNeighbor{lg.width, g};
      }
      if (idx_right != kNoWireNeighbor) {
        const auto& rg = (*prof)[idx_right].front().geometry;
        const double r_xl = wires[idx_right].center + rg.center_shift - 0.5 * rg.width;
        const double g = r_xl - m_xr;
        if (!(rg.width > 0.0 && g > 0.0)) return {};
        right_phys = cap_v2::LateralNeighbor{rg.width, g};
      }
    }

    cap_v2::BaseCapResult base = cap_v2::evaluateBase(*lib_, {ctx, mw, left_phys, right_phys});
    if (base.status != cap_v2::QueryStatus::kOk) {
      return {};
    }

    double c_finite = 0.0;
    if (drawn.finite_lid > 0) {
      const auto o_opt = toV2Layer(drawn.finite_lid);
      if (o_opt) {
        double fw = drawn.finite_width_um;
        double f_shift = 0.0;
        if (const auto hit = design_has_etch_.find(drawn.finite_lid); hit != design_has_etch_.end() && hit->second) {
          const ProcessConductor* ocond = design_to_cond_.at(drawn.finite_lid);
          WireGeometryQuery fq{};
          fq.width = fw;
          fq.lower_spacing = -1.0;
          fq.upper_spacing = -1.0;
          const auto fg = evaluateWireGeometry(*ocond, fq, ProcessEffectType::kCapacitance);
          if (!fg || !(fg->width > 0.0)) {
            return {};
          }
          fw = fg->width;
          f_shift = fg->center_shift;
        }
        cap_v2::ContextId pctx = ctx;
        pctx.other = *o_opt;
        const double rel_offset = drawn.finite_offset_um + f_shift - master_shift;
        const auto pres =
            cap_v2::evaluateLayerPair(*lib_, {pctx, mw, fw, rel_offset, left_phys, right_phys}, &base);
        if (pres.status == cap_v2::QueryStatus::kOk) {
          c_finite = cap_v2::applyPairRedistribution(base, pres);
        }
      }
    }

    std::vector<double> out;
    out.reserve(6);
    out.push_back(base.c_ref);
    if (drawn.left.has_value()) out.push_back(base.c_left);
    if (drawn.right.has_value()) out.push_back(base.c_right);
    out.push_back(base.c_below);
    out.push_back(base.c_above);
    if (drawn.finite_lid > 0) out.push_back(c_finite);
    return out;
  }

  // Safe fallback evaluation for overlapping/abutting or degenerate-etch pieces using the
  // continuous V2 base response surface (eliminates the need for a separate fallback grid).
  cap_v2::BaseCapResult evaluateFallback(int32_t master_lid, int32_t below_lid, int32_t above_lid,
                                         double master_width_um, double left_gap_um, double right_gap_um) const
  {
    cap_v2::BaseCapResult res;
    const auto m_opt = toV2Layer(master_lid);
    if (!m_opt) {
      res.status = cap_v2::QueryStatus::kMissingContext;
      return res;
    }
    const auto& meta = lib_->layers[*m_opt];
    cap_v2::ContextId ctx;
    ctx.master = *m_opt;
    ctx.lower = (below_lid > 0 && toV2Layer(below_lid).has_value()) ? *toV2Layer(below_lid)
                                                                    : cap_v2::ContextId::kSubstrate;
    ctx.upper = (above_lid > 0 && toV2Layer(above_lid).has_value()) ? *toV2Layer(above_lid)
                                                                    : cap_v2::ContextId::kOpen;
    const double w = std::max(0.25 * meta.wmin_um, master_width_um);
    std::optional<cap_v2::LateralNeighbor> lnb, rnb;
    if (left_gap_um >= 0.0) {
      lnb = cap_v2::LateralNeighbor{meta.wmin_um, std::max(0.25 * meta.smin_um, left_gap_um)};
    }
    if (right_gap_um >= 0.0) {
      rnb = cap_v2::LateralNeighbor{meta.wmin_um, std::max(0.25 * meta.smin_um, right_gap_um)};
    }
    return cap_v2::evaluateBase(*lib_, {ctx, w, lnb, rnb});
  }

  // Evaluate width- and etch-aware cross-layer lateral coupling (spans 2..4, replaces V2 SECTION XLAYER).
  double evaluateCrossLayerCoupling(int32_t lid_a, int32_t lid_b, double w_a_um, double w_b_um, double gap_um) const
  {
    const auto a_opt = toV2Layer(lid_a);
    const auto b_opt = toV2Layer(lid_b);
    if (!a_opt || !b_opt || *a_opt == *b_opt) return 0.0;

    auto etch_width = [&](int32_t lid, double w) -> double {
      if (const auto hit = design_has_etch_.find(lid); hit != design_has_etch_.end() && hit->second) {
        WireGeometryQuery q{};
        q.width = w;
        q.lower_spacing = -1.0;
        q.upper_spacing = -1.0;
        const auto g = evaluateWireGeometry(*design_to_cond_.at(lid), q, ProcessEffectType::kCapacitance);
        if (!g || !(g->width > 0.0)) return 0.0;
        return g->width;
      }
      return w;
    };
    const double wa = etch_width(lid_a, w_a_um);
    const double wb = etch_width(lid_b, w_b_um);
    if (!(wa > 0.0 && wb > 0.0)) return 0.0;
    const double offset_um = 0.5 * (w_a_um + w_b_um) + std::max(0.0, gap_um);
    cap_v2::ContextId ctx;
    ctx.master = *a_opt;
    ctx.lower = cap_v2::ContextId::kSubstrate;
    ctx.upper = cap_v2::ContextId::kOpen;
    ctx.other = *b_opt;
    const auto res = cap_v2::evaluateLayerPair(*lib_, {ctx, wa, wb, offset_um, std::nullopt, std::nullopt});
    return (res.status == cap_v2::QueryStatus::kOk) ? res.c_finite : 0.0;
  }

  double evaluateExactRetention(int32_t master_lid, int32_t cross_lid, double coverage,
                                double pitch_over_h = -1.0) const
  {
    if (cross_lid <= 0) return 1.0;
    const auto m_opt = toV2Layer(master_lid);
    const auto c_opt = toV2Layer(cross_lid);
    if (!m_opt || !c_opt) return std::clamp(coverage, 0.0, 1.0);
    double poh = pitch_over_h;
    if (poh <= 0.0) {
      const auto& lm = lib_->layers[*m_opt];
      const auto& lc = lib_->layers[*c_opt];
      const double h = std::max(1e-4, cap_v2::layerVerticalGap(lm, lc));
      poh = (lc.wmin_um + lc.smin_um) / h;
    }
    return cap_v2::evaluateRetention(*lib_, *m_opt, *c_opt, coverage, poh);
  }

  double evaluateCorridorTransmission(int32_t lid_a, int32_t lid_b,
                                      const std::vector<std::pair<int32_t, double>>& screen_coverages,
                                      double alignment = 0.5, double pitch_over_h = -1.0) const
  {
    if (screen_coverages.empty()) return 1.0;
    const auto a_opt = toV2Layer(lid_a);
    const auto b_opt = toV2Layer(lid_b);
    if (!a_opt || !b_opt) return 1.0;

    std::vector<std::pair<std::uint16_t, double>> active;
    active.reserve(screen_coverages.size());
    for (const auto& [slid, cov] : screen_coverages) {
      if (cov <= 0.0) continue;
      if (const auto s_opt = toV2Layer(slid)) {
        active.emplace_back(*s_opt, cov);
      }
    }
    if (active.empty()) return 1.0;
    const double h_ab = std::max(1e-4, cap_v2::layerVerticalGap(lib_->layers[*a_opt], lib_->layers[*b_opt]));
    auto screen_poh = [&](std::uint16_t s_idx) {
      if (pitch_over_h > 0.0) return pitch_over_h;
      const auto& ls = lib_->layers[s_idx];
      return (ls.wmin_um + ls.smin_um) / h_ab;
    };
    if (active.size() == 1) {
      return cap_v2::evaluateTransmission(*lib_, *a_opt, *b_opt, active[0].first, active[0].second,
                                          screen_poh(active[0].first));
    }
    const double poh12 = 0.5 * (screen_poh(active[0].first) + screen_poh(active[1].first));
    if (active.size() == 2) {
      return cap_v2::evaluateTwoScreenTransmission(*lib_, *a_opt, *b_opt, active[0].first, active[0].second,
                                                   active[1].first, active[1].second, alignment, poh12);
    }
    // 3+ intermediate screens: combine top two via two-screen interaction and attenuate by remaining screens.
    std::sort(active.begin(), active.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    const double poh_top = 0.5 * (screen_poh(active[0].first) + screen_poh(active[1].first));
    double t = cap_v2::evaluateTwoScreenTransmission(*lib_, *a_opt, *b_opt, active[0].first, active[0].second,
                                                     active[1].first, active[1].second, alignment, poh_top);
    for (std::size_t i = 2; i < active.size(); ++i) {
      t *= cap_v2::evaluateTransmission(*lib_, *a_opt, *b_opt, active[i].first, active[i].second,
                                        screen_poh(active[i].first));
    }
    return std::clamp(t, 0.0, 1.0);
  }

 private:
  std::shared_ptr<const cap_v2::CapLibrary> lib_;
  std::unordered_map<int32_t, std::uint16_t> design_to_v2_;
  std::unordered_map<std::uint16_t, int32_t> v2_to_design_;
  std::unordered_map<int32_t, const ProcessConductor*> design_to_cond_;
  std::unordered_map<int32_t, bool> design_has_etch_;
};

}  // namespace ircx::pattern_cap
