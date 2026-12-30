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
#include "ircx/process/Evaluator.hpp"
#include "ircx/itf/Technology.hpp"
#include "signoff/CapLibrary.hpp"
#include "signoff/CapResponse.hpp"

namespace ircx::pattern_cap {

// Bind design aliases once per corner, then evaluate ordered etch and query post-etch geometry.
class CapResponseEvaluator
{
 public:
  CapResponseEvaluator(std::shared_ptr<const signoff::CapLibrary> lib, const itf::Technology& process,
                       LayerTable& layer_table)
      : lib_(std::move(lib))
  {
    if (auto status = process::validateProcessEvaluation(process, itf::EffectDomain::kCapacitance, itf::EvaluationStage::kExtraction,
                                                         process::CapacitanceScope::kWiresOnly);
        !status)
      throw std::runtime_error("CapResponseEvaluator: " + status.error);
    if (!lib_) throw std::runtime_error("missing signoff capacitance library");

    std::unordered_map<std::string, const itf::Conductor*> proc_conds;
    for (const auto& c : process.conductors) {
      proc_conds.emplace(c.name, &c);
    }

    for (const auto& [design_lid, _dname] : layer_table.get_design_idx_to_name_map()) {
      const auto* proc_name = findProcessLayerName(layer_table, design_lid);
      if (!proc_name) continue;
      const auto layer_idx = lib_->layerIndex(*proc_name);
      if (!layer_idx.has_value()) continue;
      design_to_process_[design_lid] = *layer_idx;
      process_to_design_[*layer_idx] = design_lid;
      if (const auto cit = proc_conds.find(*proc_name); cit != proc_conds.end()) {
        const itf::Conductor* cond = cit->second;
        design_to_cond_[design_lid] = cond;
        const bool has_etch = (std::abs(cond->etch + cond->capacitive_only_etch) > 1e-12)
                              || !cond->etch_tables.empty();
        design_has_etch_[design_lid] = has_etch;
      }
    }
    if (design_to_process_.empty()) {
      throw std::runtime_error("CapResponseEvaluator: no design routing layers matched the signoff library");
    }
  }

  double lateralWindowUm() const { return lib_->header.lateral_window_um; }

  std::optional<std::uint16_t> toProcessLayer(int32_t design_lid) const
  {
    const auto it = design_to_process_.find(design_lid);
    return it == design_to_process_.end() ? std::nullopt : std::optional<std::uint16_t>(it->second);
  }

  // Return adjacent routing layers (design_layer_idx, vertical_gap_um) strictly between below_lid and above_lid.
  std::vector<std::pair<int32_t, double>> adjacentFiniteLayers(int32_t master_lid, int32_t below_lid,
                                                               int32_t above_lid) const
  {
    std::vector<std::pair<int32_t, double>> out;
    const auto m_opt = toProcessLayer(master_lid);
    if (!m_opt) return out;
    const std::uint16_t m = *m_opt;
    const int lo_bound
        = (below_lid > 0 && toProcessLayer(below_lid).has_value()) ? static_cast<int>(*toProcessLayer(below_lid)) : -1;
    const int hi_bound = (above_lid > 0 && toProcessLayer(above_lid).has_value())
                             ? static_cast<int>(*toProcessLayer(above_lid))
                             : static_cast<int>(lib_->layers.size());

    for (int cand : {static_cast<int>(m) - 1, static_cast<int>(m) + 1}) {
      if (cand <= lo_bound || cand >= hi_bound) continue;
      if (cand < 0 || cand >= static_cast<int>(lib_->layers.size())) continue;
      const auto dit = process_to_design_.find(static_cast<std::uint16_t>(cand));
      if (dit == process_to_design_.end()) continue;
      const double h = signoff::layerVerticalGap(lib_->layers[m], lib_->layers[static_cast<std::size_t>(cand)]);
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
    std::optional<signoff::LateralNeighbor> left;
    std::optional<signoff::LateralNeighbor> right;
    int32_t finite_lid = 0;  // 0 = none
    double finite_width_um = 0.0;
    double finite_offset_um = 0.0;
  };

  struct PieceResponse
  {
    signoff::BaseCapResult base;
    double c_finite = 0.0;
  };

  std::optional<PieceResponse> evaluatePiece(const PieceGeometry& drawn) const
  {
    const auto m_opt = toProcessLayer(drawn.master_lid);
    if (!m_opt) return {};
    signoff::ContextId ctx;
    ctx.master = *m_opt;
    if (drawn.below_lid > 0) {
      const auto lo_opt = toProcessLayer(drawn.below_lid);
      if (!lo_opt) return {};
      ctx.lower = *lo_opt;
    } else {
      ctx.lower = signoff::ContextId::kSubstrate;
    }
    if (drawn.above_lid > 0) {
      const auto hi_opt = toProcessLayer(drawn.above_lid);
      if (!hi_opt) return {};
      ctx.upper = *hi_opt;
    } else {
      ctx.upper = signoff::ContextId::kOpen;
    }

    // Apply canonical ordered capacitive etch (VWS stages -> scalar etch) to obtain silicon geometry.
    double mw = drawn.master_width_um;
    double master_shift = 0.0;
    std::optional<signoff::LateralNeighbor> left_phys = drawn.left;
    std::optional<signoff::LateralNeighbor> right_phys = drawn.right;

    if (const auto hit = design_has_etch_.find(drawn.master_lid); hit != design_has_etch_.end() && hit->second) {
      const itf::Conductor* cond = design_to_cond_.at(drawn.master_lid);
      std::vector<process::WireGeometryInput> wires;
      wires.reserve(3);
      std::size_t idx_left = process::kNoWireNeighbor;
      std::size_t idx_master = 0;
      std::size_t idx_right = process::kNoWireNeighbor;
      if (drawn.left.has_value()) {
        idx_left = wires.size();
        const double cx = -0.5 * drawn.master_width_um - drawn.left->gap_um - 0.5 * drawn.left->width_um;
        process::WireGeometryInput wi{};
        wi.conductor = cond;
        wi.center = cx;
        wi.width = drawn.left->width_um;
        wi.spans = {{0.0, 1.0, process::kNoWireNeighbor, 1}};
        wires.push_back(std::move(wi));
      }
      idx_master = wires.size();
      const std::size_t m_lo_nb = idx_left;
      const std::size_t m_hi_nb = drawn.right.has_value() ? (idx_master + 1) : process::kNoWireNeighbor;
      {
        process::WireGeometryInput wi{};
        wi.conductor = cond;
        wi.center = 0.0;
        wi.width = drawn.master_width_um;
        wi.spans = {{0.0, 1.0, m_lo_nb, m_hi_nb}};
        wires.push_back(std::move(wi));
      }
      if (drawn.right.has_value()) {
        idx_right = wires.size();
        const double cx = +0.5 * drawn.master_width_um + drawn.right->gap_um + 0.5 * drawn.right->width_um;
        process::WireGeometryInput wi{};
        wi.conductor = cond;
        wi.center = cx;
        wi.width = drawn.right->width_um;
        wi.spans = {{0.0, 1.0, idx_master, process::kNoWireNeighbor}};
        wires.push_back(std::move(wi));
      }
      const auto prof = process::evaluateWireEtchProfiles(wires, itf::EffectDomain::kCapacitance, process::EtchDimensions::kPlanar);
      if (!prof || prof->size() != wires.size()) {
        return {};
      }
      const auto& mg = (*prof)[idx_master].front().geometry;
      mw = mg.width;
      master_shift = mg.center_shift;
      const double m_xl = master_shift - 0.5 * mw;
      const double m_xr = master_shift + 0.5 * mw;
      if (idx_left != process::kNoWireNeighbor) {
        const auto& lg = (*prof)[idx_left].front().geometry;
        const double l_xr = wires[idx_left].center + lg.center_shift + 0.5 * lg.width;
        const double g = m_xl - l_xr;
        if (!(lg.width > 0.0 && g > 0.0)) return {};
        left_phys = signoff::LateralNeighbor{lg.width, g};
      }
      if (idx_right != process::kNoWireNeighbor) {
        const auto& rg = (*prof)[idx_right].front().geometry;
        const double r_xl = wires[idx_right].center + rg.center_shift - 0.5 * rg.width;
        const double g = r_xl - m_xr;
        if (!(rg.width > 0.0 && g > 0.0)) return {};
        right_phys = signoff::LateralNeighbor{rg.width, g};
      }
    }

    signoff::BaseCapResult base = signoff::evaluateBase(*lib_, {ctx, mw, left_phys, right_phys});
    if (base.status != signoff::QueryStatus::kOk) {
      return {};
    }

    double c_finite = 0.0;
    if (drawn.finite_lid > 0) {
      const auto o_opt = toProcessLayer(drawn.finite_lid);
      if (o_opt) {
        double fw = drawn.finite_width_um;
        double f_shift = 0.0;
        if (const auto hit = design_has_etch_.find(drawn.finite_lid); hit != design_has_etch_.end() && hit->second) {
          const itf::Conductor* ocond = design_to_cond_.at(drawn.finite_lid);
          process::WireGeometryQuery fq{};
          fq.width = fw;
          fq.lower_spacing = -1.0;
          fq.upper_spacing = -1.0;
          const auto fg = process::evaluateWireGeometry(*ocond, fq, itf::EffectDomain::kCapacitance);
          if (!fg || !(fg->width > 0.0)) {
            return {};
          }
          fw = fg->width;
          f_shift = fg->center_shift;
        }
        signoff::ContextId pctx = ctx;
        pctx.other = *o_opt;
        const double rel_offset = drawn.finite_offset_um + f_shift - master_shift;
        const auto pres = signoff::evaluateLayerPair(*lib_, {pctx, mw, fw, rel_offset, left_phys, right_phys}, &base);
        if (pres.status == signoff::QueryStatus::kOk) {
          c_finite = signoff::applyPairRedistribution(base, pres);
        }
      }
    }

    return PieceResponse{base, c_finite};
  }

  // Abutting pieces can have degenerate etched gaps. Query the base surface at a bounded spacing.
  signoff::BaseCapResult evaluateFallback(int32_t master_lid, int32_t below_lid, int32_t above_lid, double master_width_um,
                                          double left_gap_um, double right_gap_um) const
  {
    signoff::BaseCapResult res;
    const auto m_opt = toProcessLayer(master_lid);
    if (!m_opt) {
      res.status = signoff::QueryStatus::kMissingContext;
      return res;
    }
    const auto& meta = lib_->layers[*m_opt];
    signoff::ContextId ctx;
    ctx.master = *m_opt;
    ctx.lower = (below_lid > 0 && toProcessLayer(below_lid).has_value()) ? *toProcessLayer(below_lid)
                                                                         : signoff::ContextId::kSubstrate;
    ctx.upper
        = (above_lid > 0 && toProcessLayer(above_lid).has_value()) ? *toProcessLayer(above_lid) : signoff::ContextId::kOpen;
    const double w = std::max(0.25 * meta.wmin_um, master_width_um);
    std::optional<signoff::LateralNeighbor> lnb, rnb;
    if (left_gap_um >= 0.0) {
      lnb = signoff::LateralNeighbor{meta.wmin_um, std::max(0.25 * meta.smin_um, left_gap_um)};
    }
    if (right_gap_um >= 0.0) {
      rnb = signoff::LateralNeighbor{meta.wmin_um, std::max(0.25 * meta.smin_um, right_gap_um)};
    }
    return signoff::evaluateBase(*lib_, {ctx, w, lnb, rnb});
  }

  // Evaluate width- and etch-aware cross-layer lateral coupling (spans 2..4).
  // Takes true center-to-center offset `abs_offset_um` so direct vertical overlaps (gap == 0) are exact.
  double evaluateCrossLayerCoupling(int32_t lid_a, int32_t lid_b, double w_a_um, double w_b_um, double abs_offset_um) const
  {
    const auto a_opt = toProcessLayer(lid_a);
    const auto b_opt = toProcessLayer(lid_b);
    if (!a_opt || !b_opt || *a_opt == *b_opt) return 0.0;

    auto etch_width = [&](int32_t lid, double w) -> double {
      if (const auto hit = design_has_etch_.find(lid); hit != design_has_etch_.end() && hit->second) {
        process::WireGeometryQuery q{};
        q.width = w;
        q.lower_spacing = -1.0;
        q.upper_spacing = -1.0;
        const auto g = process::evaluateWireGeometry(*design_to_cond_.at(lid), q, itf::EffectDomain::kCapacitance);
        if (!g || !(g->width > 0.0)) return 0.0;
        return g->width;
      }
      return w;
    };
    const double wa = etch_width(lid_a, w_a_um);
    const double wb = etch_width(lid_b, w_b_um);
    if (!(wa > 0.0 && wb > 0.0)) return 0.0;
    const double offset_um = std::max(0.0, abs_offset_um);
    signoff::ContextId ctx;
    ctx.master = *a_opt;
    ctx.lower = signoff::ContextId::kSubstrate;
    ctx.upper = signoff::ContextId::kOpen;
    ctx.other = *b_opt;
    const auto res = signoff::evaluateLayerPair(*lib_, {ctx, wa, wb, offset_um, std::nullopt, std::nullopt});
    return (res.status == signoff::QueryStatus::kOk) ? res.c_finite : 0.0;
  }

  // Isolated vertical flux (c_ref + c_below + c_above, fF/um) for a single wire with no same-layer
  // neighbors, used to compute the exact physical lateral-neighbor vertical shielding factor.
  double evaluateIsolatedVerticalFlux(int32_t master_lid, int32_t below_lid, int32_t above_lid, double master_width_um) const
  {
    const auto m_opt = toProcessLayer(master_lid);
    if (!m_opt) return 0.0;
    double mw = master_width_um;
    if (const auto hit = design_has_etch_.find(master_lid); hit != design_has_etch_.end() && hit->second) {
      process::WireGeometryQuery q{};
      q.width = mw;
      q.lower_spacing = -1.0;
      q.upper_spacing = -1.0;
      const auto g = process::evaluateWireGeometry(*design_to_cond_.at(master_lid), q, itf::EffectDomain::kCapacitance);
      if (!g || !(g->width > 0.0)) return 0.0;
      mw = g->width;
    }
    signoff::ContextId ctx;
    ctx.master = *m_opt;
    ctx.lower = (below_lid > 0 && toProcessLayer(below_lid).has_value()) ? *toProcessLayer(below_lid)
                                                                         : signoff::ContextId::kSubstrate;
    ctx.upper
        = (above_lid > 0 && toProcessLayer(above_lid).has_value()) ? *toProcessLayer(above_lid) : signoff::ContextId::kOpen;
    const auto iso = signoff::evaluateBase(*lib_, {ctx, mw, std::nullopt, std::nullopt});
    if (iso.status != signoff::QueryStatus::kOk) return 0.0;
    return iso.c_ref + iso.c_below + iso.c_above;
  }

  double evaluateCorridorTransmission(int32_t lid_a, int32_t lid_b,
                                      const std::vector<std::pair<int32_t, double>>& screen_coverages,
                                      double alignment = 0.5, double pitch_over_h = -1.0) const
  {
    if (screen_coverages.empty()) return 1.0;
    const auto a_opt = toProcessLayer(lid_a);
    const auto b_opt = toProcessLayer(lid_b);
    if (!a_opt || !b_opt) return 1.0;

    std::vector<std::pair<std::uint16_t, double>> active;
    active.reserve(screen_coverages.size());
    for (const auto& [slid, cov] : screen_coverages) {
      if (cov <= 0.0) continue;
      if (const auto s_opt = toProcessLayer(slid)) {
        active.emplace_back(*s_opt, cov);
      }
    }
    if (active.empty()) return 1.0;
    const double h_ab = std::max(1e-4, signoff::layerVerticalGap(lib_->layers[*a_opt], lib_->layers[*b_opt]));
    auto screen_poh = [&](std::uint16_t s_idx) {
      if (pitch_over_h > 0.0) return pitch_over_h;
      const auto& ls = lib_->layers[s_idx];
      return (ls.wmin_um + ls.smin_um) / h_ab;
    };
    if (active.size() == 1) {
      return signoff::evaluateTransmission(*lib_, *a_opt, *b_opt, active[0].first, active[0].second,
                                           screen_poh(active[0].first));
    }
    const double poh12 = 0.5 * (screen_poh(active[0].first) + screen_poh(active[1].first));
    if (active.size() == 2) {
      return signoff::evaluateTwoScreenTransmission(*lib_, *a_opt, *b_opt, active[0].first, active[0].second,
                                                    active[1].first, active[1].second, alignment, poh12);
    }
    // 3+ intermediate screens: combine top two via two-screen interaction and attenuate by remaining screens.
    std::sort(active.begin(), active.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    const double poh_top = 0.5 * (screen_poh(active[0].first) + screen_poh(active[1].first));
    double t = signoff::evaluateTwoScreenTransmission(*lib_, *a_opt, *b_opt, active[0].first, active[0].second,
                                                      active[1].first, active[1].second, alignment, poh_top);
    for (std::size_t i = 2; i < active.size(); ++i) {
      t *= signoff::evaluateTransmission(*lib_, *a_opt, *b_opt, active[i].first, active[i].second,
                                         screen_poh(active[i].first));
    }
    return std::clamp(t, 0.0, 1.0);
  }

 private:
  std::shared_ptr<const signoff::CapLibrary> lib_;
  std::unordered_map<int32_t, std::uint16_t> design_to_process_;
  std::unordered_map<std::uint16_t, int32_t> process_to_design_;
  std::unordered_map<int32_t, const itf::Conductor*> design_to_cond_;
  std::unordered_map<int32_t, bool> design_has_etch_;
};

}  // namespace ircx::pattern_cap
