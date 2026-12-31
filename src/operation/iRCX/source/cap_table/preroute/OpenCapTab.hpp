#pragma once
// OpenCapTab - Zero-dependency single-header C++17/20 reader & 3D PreRoute RC query library.
// Clean-room open format: multi-plate 4-component conserved capacitance + minimal process RC.
// No external dependencies (C++ standard library only).

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <istream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace opencaptab {

enum class PlateCfg : int {
  kOpen = 0,
  kBelow = 1,
  kAbove = 2,
  kBoth = 3,
};

inline constexpr std::array<PlateCfg, 4> kAllPlateCfgs = {
    PlateCfg::kOpen,
    PlateCfg::kBelow,
    PlateCfg::kAbove,
    PlateCfg::kBoth,
};

struct CapEntry {
  double c_total = 0.0;
  double c_ground = 0.0;
  double c_below = 0.0;
  double c_above = 0.0;
  double c_lateral = 0.0;
};

struct MetalLayer {
  std::string name;
  double min_w_um = 0.0;
  double min_s_um = 0.0;
  double gap_below_um = 0.0;
  double gap_above_um = -1.0;  // < 0 denotes open top
  double r_sheet_ohm = 0.0;
  double crt1 = 0.0;
  double crt2 = 0.0;
  double r_etch_um = 0.0;      // Per-sidewall resistive etch in drawn um (positive narrows width)
};

struct ViaLayer {
  std::string name;
  std::string from_layer;
  std::string to_layer;
  double r_via_ohm = 0.0;
  double c_via_ff = 0.0;
  double crt1 = 0.0;
  double crt2 = 0.0;
};

struct LayerCapGrid {
  std::vector<double> widths_um;
  // Sorted ascending in inverse spacing xi = 1/s (xi = 0.0 corresponds to s = inf).
  std::vector<double> inv_spaces;
  // Indexed by PlateCfg -> [width_idx][inv_space_idx]
  std::map<PlateCfg, std::vector<std::vector<CapEntry>>> plates;
};

class OpenCapTab {
 public:
  static OpenCapTab load(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("OpenCapTab: cannot open file: " + path);
    return load(in);
  }

  static OpenCapTab load(std::istream& in) {
    OpenCapTab tab;
    bool has_temp = false;
    std::string section;
    std::string cur_layer;
    // layer -> plate -> width -> (inv_s -> CapEntry)
    std::map<std::string, std::map<PlateCfg, std::map<double, std::map<double, CapEntry>>>> raw;

    std::string line;
    while (std::getline(in, line)) {
      const auto pos = line.find('#');
      if (pos != std::string::npos) line.resize(pos);
      std::istringstream ss(line);
      std::string tok;
      if (!(ss >> tok)) continue;

      if (tok == "BEGIN") {
        if (!section.empty()) throw std::runtime_error("OpenCapTab: nested BEGIN section");
        if (!(ss >> section)) throw std::runtime_error("OpenCapTab: missing section name after BEGIN");
        rejectTrailingTokens(ss, "BEGIN " + section);
        continue;
      }
      if (tok == "END") {
        std::string what;
        if (!(ss >> what)) throw std::runtime_error("OpenCapTab: missing token after END");
        rejectTrailingTokens(ss, "END " + what);
        if (what == "LAYER") {
          if (cur_layer.empty()) throw std::runtime_error("OpenCapTab: unexpected END LAYER");
          cur_layer.clear();
        } else {
          if (what != section) throw std::runtime_error("OpenCapTab: mismatched END " + what);
          section.clear();
        }
        continue;
      }

      if (section.empty()) {
        if (tok == "FORMAT") {
          std::string name;
          if (!(ss >> name) || name != "OPEN_CAPTAB") {
            throw std::runtime_error("OpenCapTab: unsupported format header");
          }
          rejectTrailingTokens(ss, "FORMAT");
          tab._format = name;
        } else if (tok == "PROCESS") {
          if (!(ss >> tab._process)) throw std::runtime_error("OpenCapTab: missing PROCESS value");
          rejectTrailingTokens(ss, "PROCESS");
        } else if (tok == "TEMP_C") {
          std::string t_tok;
          if (!(ss >> t_tok)) throw std::runtime_error("OpenCapTab: missing TEMP_C value");
          rejectTrailingTokens(ss, "TEMP_C");
          tab._corner_temp_c = parseStrictFiniteDouble(t_tok, "TEMP_C");
          has_temp = true;
        } else {
          throw std::runtime_error("OpenCapTab: unknown header keyword: " + tok);
        }
      } else if (section == "LAYER_RC") {
        if (tok == "METAL") {
          MetalLayer ml;
          std::string mw, ms, gb, ga, rs, c1, c2, re;
          if (!(ss >> ml.name >> mw >> ms >> gb >> ga >> rs >> c1 >> c2 >> re)) {
            throw std::runtime_error("OpenCapTab: malformed METAL row (expected 9 columns including r_etch)");
          }
          rejectTrailingTokens(ss, "METAL " + ml.name);
          ml.min_w_um = parseStrictFiniteDouble(mw, "METAL min_w");
          ml.min_s_um = parseStrictFiniteDouble(ms, "METAL min_s");
          ml.gap_below_um = parseStrictFiniteDouble(gb, "METAL gap_below");
          ml.gap_above_um = (ga == "open") ? -1.0 : parseStrictFiniteDouble(ga, "METAL gap_above");
          ml.r_sheet_ohm = parseStrictFiniteDouble(rs, "METAL r_sheet");
          ml.crt1 = parseStrictFiniteDouble(c1, "METAL crt1");
          ml.crt2 = parseStrictFiniteDouble(c2, "METAL crt2");
          ml.r_etch_um = parseStrictFiniteDouble(re, "METAL r_etch");
          if (ml.min_w_um <= 0.0 || ml.min_s_um <= 0.0 || ml.gap_below_um < 0.0 ||
              (ga != "open" && ml.gap_above_um < 0.0) || ml.r_sheet_ohm < 0.0 ||
              ml.min_w_um - 2.0 * ml.r_etch_um <= 0.0) {
            throw std::runtime_error("OpenCapTab: out-of-range METAL values on " + ml.name);
          }
          if (!tab._metal_index.emplace(ml.name, tab._metals.size()).second) {
            throw std::runtime_error("OpenCapTab: duplicate METAL layer " + ml.name);
          }
          tab._metals.push_back(std::move(ml));
        } else if (tok == "VIA") {
          ViaLayer vl;
          std::string rv, cv, c1, c2;
          if (!(ss >> vl.name >> vl.from_layer >> vl.to_layer >> rv >> cv >> c1 >> c2)) {
            throw std::runtime_error("OpenCapTab: malformed VIA row");
          }
          rejectTrailingTokens(ss, "VIA " + vl.name);
          vl.r_via_ohm = parseStrictFiniteDouble(rv, "VIA r_via");
          vl.c_via_ff = parseStrictFiniteDouble(cv, "VIA c_via");
          vl.crt1 = parseStrictFiniteDouble(c1, "VIA crt1");
          vl.crt2 = parseStrictFiniteDouble(c2, "VIA crt2");
          if (vl.r_via_ohm < 0.0 || vl.c_via_ff < 0.0) {
            throw std::runtime_error("OpenCapTab: negative VIA values on " + vl.name);
          }
          if (!tab._via_index.emplace(vl.name, tab._vias.size()).second) {
            throw std::runtime_error("OpenCapTab: duplicate VIA layer " + vl.name);
          }
          tab._vias.push_back(std::move(vl));
        } else {
          throw std::runtime_error("OpenCapTab: unknown LAYER_RC entry: " + tok);
        }
      } else if (section == "PREROUTE_CAP_TABLE") {
        if (tok == "LAYER") {
          if (!cur_layer.empty()) throw std::runtime_error("OpenCapTab: nested LAYER block");
          if (!(ss >> cur_layer)) throw std::runtime_error("OpenCapTab: missing layer name after LAYER");
          rejectTrailingTokens(ss, "LAYER " + cur_layer);
        } else if (!cur_layer.empty()) {
          const PlateCfg pc = parsePlateCfg(tok);
          std::string w_tok, sp_tok, cg_tok, cb_tok, ca_tok, cl_tok;
          if (!(ss >> w_tok >> sp_tok >> cg_tok >> cb_tok >> ca_tok >> cl_tok)) {
            throw std::runtime_error("OpenCapTab: malformed table row in layer " + cur_layer);
          }
          rejectTrailingTokens(ss, "table row in " + cur_layer);
          const double w = parseStrictFiniteDouble(w_tok, "width");
          CapEntry e;
          e.c_ground = parseStrictFiniteDouble(cg_tok, "c_ground");
          e.c_below = parseStrictFiniteDouble(cb_tok, "c_below");
          e.c_above = parseStrictFiniteDouble(ca_tok, "c_above");
          e.c_lateral = parseStrictFiniteDouble(cl_tok, "c_lateral");
          if (w <= 0.0 || e.c_ground < 0.0 || e.c_below < 0.0 || e.c_above < 0.0 || e.c_lateral < 0.0) {
            throw std::runtime_error("OpenCapTab: out-of-range table value in layer " + cur_layer);
          }
          double inv_s = 0.0;
          if (sp_tok != "inf" && sp_tok != "INF") {
            const double sp = parseStrictFiniteDouble(sp_tok, "space");
            if (sp <= 0.0) {
              throw std::runtime_error("OpenCapTab: non-positive spacing '" + sp_tok + "' in layer " + cur_layer);
            }
            inv_s = 1.0 / sp;
          }
          e.c_total = e.c_ground + e.c_below + e.c_above + 2.0 * e.c_lateral;
          if (!raw[cur_layer][pc][w].emplace(inv_s, e).second) {
            throw std::runtime_error("OpenCapTab: duplicate (plate, width, space) entry in layer " + cur_layer);
          }
        } else {
          throw std::runtime_error("OpenCapTab: unexpected token outside LAYER block: " + tok);
        }
      } else {
        throw std::runtime_error("OpenCapTab: unknown section: " + section);
      }
    }

    if (!section.empty() || !cur_layer.empty()) {
      throw std::runtime_error("OpenCapTab: unterminated section or LAYER block");
    }
    if (tab._format != "OPEN_CAPTAB") {
      throw std::runtime_error("OpenCapTab: missing or unsupported FORMAT header");
    }
    if (tab._process.empty()) {
      throw std::runtime_error("OpenCapTab: missing PROCESS header");
    }
    if (!has_temp) {
      throw std::runtime_error("OpenCapTab: missing TEMP_C header");
    }
    if (tab._metals.empty() || raw.empty()) {
      throw std::runtime_error("OpenCapTab: missing LAYER_RC metals or PREROUTE_CAP_TABLE");
    }

    // Cross-validate via endpoints and table layer names against declared LAYER_RC metals.
    for (const auto& vl : tab._vias) {
      if (tab._metal_index.count(vl.from_layer) == 0 || tab._metal_index.count(vl.to_layer) == 0) {
        throw std::runtime_error("OpenCapTab: VIA '" + vl.name + "' references undeclared metal layer");
      }
    }
    for (const auto& [lname, _] : raw) {
      if (tab._metal_index.count(lname) == 0) {
        throw std::runtime_error("OpenCapTab: PREROUTE_CAP_TABLE references undeclared metal layer '" + lname + "'");
      }
    }
    for (const auto& ml : tab._metals) {
      if (raw.count(ml.name) == 0) {
        throw std::runtime_error("OpenCapTab: declared metal layer '" + ml.name + "' missing PREROUTE_CAP_TABLE");
      }
    }

    // Finalize structured lookup grids and verify complete rectangular axes with explicit inf knot.
    for (const auto& [lname, pmap] : raw) {
      if (pmap.empty() || pmap.count(PlateCfg::kOpen) == 0) {
        throw std::runtime_error("OpenCapTab: layer " + lname + " must include 'open' plate configuration");
      }
      LayerCapGrid grid;
      const auto& ref_wmap = pmap.at(PlateCfg::kOpen);
      for (const auto& [w, _] : ref_wmap) grid.widths_um.push_back(w);
      const auto& ref_smap = ref_wmap.begin()->second;
      for (const auto& [inv_s, _] : ref_smap) grid.inv_spaces.push_back(inv_s);

      if (grid.widths_um.empty() || grid.inv_spaces.size() < 2 || grid.inv_spaces.front() != 0.0) {
        throw std::runtime_error("OpenCapTab: layer " + lname +
                                 " must include explicit 'inf' and at least one finite spacing knot");
      }

      for (const auto& [pc, wmap] : pmap) {
        if (wmap.size() != grid.widths_um.size()) {
          throw std::runtime_error("OpenCapTab: incomplete width grid in layer " + lname);
        }
        std::vector<std::vector<CapEntry>> mat;
        mat.reserve(grid.widths_um.size());
        for (double w : grid.widths_um) {
          auto wit = wmap.find(w);
          if (wit == wmap.end() || wit->second.size() != grid.inv_spaces.size()) {
            throw std::runtime_error("OpenCapTab: incomplete spacing grid in layer " + lname);
          }
          std::vector<CapEntry> row;
          row.reserve(grid.inv_spaces.size());
          for (double inv_s : grid.inv_spaces) {
            auto sit = wit->second.find(inv_s);
            if (sit == wit->second.end()) {
              throw std::runtime_error("OpenCapTab: mismatched spacing axis in layer " + lname);
            }
            row.push_back(sit->second);
          }
          mat.push_back(std::move(row));
        }
        grid.plates[pc] = std::move(mat);
      }
      tab._preroute_tables[lname] = std::move(grid);
    }
    return tab;
  }

  // Immutable validated accessors
  const std::string& format() const noexcept { return _format; }
  const std::string& process() const noexcept { return _process; }
  double corner_temp_c() const noexcept { return _corner_temp_c; }
  const std::vector<MetalLayer>& metals() const noexcept { return _metals; }
  const std::vector<ViaLayer>& vias() const noexcept { return _vias; }
  const std::map<std::string, LayerCapGrid>& preroute_tables() const noexcept { return _preroute_tables; }

  bool has_metal(const std::string& name) const noexcept { return _metal_index.count(name) > 0; }
  const MetalLayer& metal(const std::string& name) const { return _metals.at(_metal_index.at(name)); }
  bool has_via(const std::string& name) const noexcept { return _via_index.count(name) > 0; }
  const ViaLayer& via(const std::string& name) const { return _vias.at(_via_index.at(name)); }

  // Query 5-component capacitance (fF/um_drawn) at exact (plate_cfg, width_um, space_um).
  // Pass +inf for isolated wire (no lateral neighbors); NaN or non-positive values throw std::invalid_argument.
  CapEntry query_plate(const std::string& layer, PlateCfg plate, double width_um, double space_um) const {
    if (!std::isfinite(width_um) || width_um <= 0.0) {
      throw std::invalid_argument("OpenCapTab::query_plate: width_um must be finite and > 0");
    }
    if (std::isnan(space_um) || space_um <= 0.0) {
      throw std::invalid_argument("OpenCapTab::query_plate: space_um must be > 0 or +inf");
    }

    const auto& grid = _preroute_tables.at(layer);
    const auto& mat = grid.plates.at(plate);
    const double q_inv_s = std::isinf(space_um) ? 0.0 : (1.0 / space_um);

    auto interp_row = [&](const std::vector<CapEntry>& row) -> CapEntry {
      const auto& xs = grid.inv_spaces;
      if (q_inv_s <= xs.front()) return row.front();
      if (q_inv_s >= xs.back()) return row.back();
      auto it = std::upper_bound(xs.begin(), xs.end(), q_inv_s);
      const std::size_t hi = static_cast<std::size_t>(it - xs.begin());
      const std::size_t lo = hi - 1;
      const double t = (q_inv_s - xs[lo]) / (xs[hi] - xs[lo]);
      return lerpEntry(row[lo], row[hi], t);
    };

    const auto& ws = grid.widths_um;
    if (ws.size() == 1 || width_um <= ws.front()) return interp_row(mat.front());
    if (width_um >= ws.back()) return interp_row(mat.back());
    auto it = std::upper_bound(ws.begin(), ws.end(), width_um);
    const std::size_t hi = static_cast<std::size_t>(it - ws.begin());
    const std::size_t lo = hi - 1;
    const double t = (width_um - ws[lo]) / (ws[hi] - ws[lo]);
    return lerpEntry(interp_row(mat[lo]), interp_row(mat[hi]), t);
  }

  // Electrostatic grating shielding factor S in [0, 1] for an orthogonal neighbor layer.
  static double grating_shield(double u_neighbor, double w_neighbor, double p_neighbor, double h_gap) {
    if (!std::isfinite(u_neighbor) || !std::isfinite(w_neighbor) || !std::isfinite(p_neighbor) ||
        !std::isfinite(h_gap) || w_neighbor <= 0.0 || p_neighbor <= 0.0 || h_gap < 0.0) {
      throw std::invalid_argument("OpenCapTab::grating_shield: invalid geometric or utilization parameter");
    }
    const double u = std::clamp(u_neighbor, 0.0, 1.0);
    const double d = std::clamp((w_neighbor / p_neighbor) * u, 0.0, 1.0);
    const double alpha = h_gap / (w_neighbor + h_gap);
    return d / std::max(1e-9, d + (1.0 - d) * alpha);
  }

  // Zero-magic-number 3D congestion-driven 5-component capacitance lookup (fF/um_drawn).
  // Conserves c_total = c_ground + c_below + c_above + 2 * c_lateral (c_lateral is per-side).
  CapEntry query_3d_congestion_components(const std::string& layer, double width_um, double pitch_um, double u_same,
                                          double s_below, double s_above, double cluster_gamma = 0.90) const {
    if (!std::isfinite(width_um) || width_um <= 0.0 || !std::isfinite(pitch_um) || pitch_um <= 0.0 ||
        !std::isfinite(u_same) || !std::isfinite(s_below) || !std::isfinite(s_above) ||
        !std::isfinite(cluster_gamma) || cluster_gamma <= 0.0) {
      throw std::invalid_argument("OpenCapTab::query_3d_congestion_components: invalid non-finite or non-positive arg");
    }

    const auto& grid = _preroute_tables.at(layer);
    const double u_raw = std::clamp(u_same, 0.0, 1.0);
    const double u_eff = std::pow(u_raw, cluster_gamma);
    const double om = 1.0 - u_eff;
    const double weights[5] = {u_eff, u_eff * om, u_eff * om * om, u_eff * om * om * om, om * om * om * om};
    const double inf = std::numeric_limits<double>::infinity();
    const double spaces[5] = {
        std::max(1e-4, 1.0 * pitch_um - width_um),
        std::max(1e-4, 2.0 * pitch_um - width_um),
        std::max(1e-4, 3.0 * pitch_um - width_um),
        std::max(1e-4, 4.0 * pitch_um - width_um),
        inf,
    };

    auto exp_plate = [&](PlateCfg pc) -> CapEntry {
      CapEntry acc;
      for (int k = 0; k < 5; ++k) {
        const auto e = query_plate(layer, pc, width_um, spaces[k]);
        acc.c_total += weights[k] * e.c_total;
        acc.c_ground += weights[k] * e.c_ground;
        acc.c_below += weights[k] * e.c_below;
        acc.c_above += weights[k] * e.c_above;
        acc.c_lateral += weights[k] * e.c_lateral;
      }
      return acc;
    };

    const bool has_below = grid.plates.count(PlateCfg::kBelow) > 0;
    const bool has_above = grid.plates.count(PlateCfg::kAbove) > 0;
    const bool has_both = has_below && has_above && grid.plates.count(PlateCfg::kBoth) > 0;
    const double sb = has_below ? std::clamp(s_below, 0.0, 1.0) : 0.0;
    const double st = has_above ? std::clamp(s_above, 0.0, 1.0) : 0.0;

    const auto e_open = exp_plate(PlateCfg::kOpen);
    if (!has_below && !has_above) {
      return e_open;
    }
    if (has_below && !has_above) {
      return lerpEntry(e_open, exp_plate(PlateCfg::kBelow), sb);
    }
    if (!has_below && has_above) {
      return lerpEntry(e_open, exp_plate(PlateCfg::kAbove), st);
    }
    const auto e_below = exp_plate(PlateCfg::kBelow);
    const auto e_above = exp_plate(PlateCfg::kAbove);
    if (!has_both) {
      return lerpEntry(lerpEntry(e_open, e_below, sb), e_above, st);
    }
    const auto e_both = exp_plate(PlateCfg::kBoth);
    return lerpEntry(lerpEntry(e_open, e_below, sb), lerpEntry(e_above, e_both, sb), st);
  }

  // Zero-magic-number 3D congestion-driven unit total capacitance lookup (fF/um_drawn).
  double query_3d_congestion(const std::string& layer, double width_um, double pitch_um, double u_same, double s_below,
                             double s_above, double cluster_gamma = 0.90) const {
    return query_3d_congestion_components(layer, width_um, pitch_um, u_same, s_below, s_above, cluster_gamma).c_total;
  }

  // Temperature-adjusted metal resistance per drawn um (ohm/um), honoring per-sidewall r_etch_um.
  double wire_resistance_per_um(const std::string& layer, double width_um, double temp_c) const {
    if (!std::isfinite(width_um) || width_um <= 0.0 || !std::isfinite(temp_c)) {
      throw std::invalid_argument("OpenCapTab::wire_resistance_per_um: invalid width_um or temp_c");
    }
    const auto& ml = metal(layer);
    const double w_eff_um = width_um - 2.0 * ml.r_etch_um;
    if (!std::isfinite(w_eff_um) || w_eff_um <= 0.0) {
      throw std::invalid_argument(
          "OpenCapTab::wire_resistance_per_um: effective width (width_um - 2 * r_etch_um) must be > 0");
    }
    const double dt = temp_c - _corner_temp_c;
    const double r_sq = ml.r_sheet_ohm * (1.0 + ml.crt1 * dt + ml.crt2 * dt * dt);
    return r_sq / w_eff_um;
  }

  // Temperature-adjusted via (r_ohm, c_ff) pair.
  std::pair<double, double> via_rc(const std::string& via_name, double temp_c) const {
    if (!std::isfinite(temp_c)) {
      throw std::invalid_argument("OpenCapTab::via_rc: temp_c must be finite");
    }
    const auto& vl = via(via_name);
    const double dt = temp_c - _corner_temp_c;
    const double r = vl.r_via_ohm * (1.0 + vl.crt1 * dt + vl.crt2 * dt * dt);
    return {r, vl.c_via_ff};
  }

 private:
  std::string _format;
  std::string _process;
  double _corner_temp_c = 25.0;
  std::vector<MetalLayer> _metals;
  std::vector<ViaLayer> _vias;
  std::map<std::string, std::size_t> _metal_index;
  std::map<std::string, std::size_t> _via_index;
  std::map<std::string, LayerCapGrid> _preroute_tables;

  static void rejectTrailingTokens(std::istringstream& ss, const std::string& ctx) {
    std::string extra;
    if (ss >> extra) {
      throw std::runtime_error("OpenCapTab: unexpected trailing token '" + extra + "' in " + ctx);
    }
  }

  static double parseStrictFiniteDouble(const std::string& tok, const std::string& field) {
    std::size_t pos = 0;
    double val = 0.0;
    try {
      val = std::stod(tok, &pos);
    } catch (const std::exception&) {
      throw std::runtime_error("OpenCapTab: invalid numeric token '" + tok + "' for " + field);
    }
    if (pos != tok.size() || !std::isfinite(val)) {
      throw std::runtime_error("OpenCapTab: malformed or non-finite numeric token '" + tok + "' for " + field);
    }
    return val;
  }

  static PlateCfg parsePlateCfg(const std::string& s) {
    if (s == "open") return PlateCfg::kOpen;
    if (s == "below") return PlateCfg::kBelow;
    if (s == "above") return PlateCfg::kAbove;
    if (s == "both") return PlateCfg::kBoth;
    throw std::runtime_error("OpenCapTab: unknown plate_cfg: " + s);
  }

  static CapEntry lerpEntry(const CapEntry& a, const CapEntry& b, double t) {
    return {
        a.c_total + t * (b.c_total - a.c_total),
        a.c_ground + t * (b.c_ground - a.c_ground),
        a.c_below + t * (b.c_below - a.c_below),
        a.c_above + t * (b.c_above - a.c_above),
        a.c_lateral + t * (b.c_lateral - a.c_lateral),
    };
  }
};

}  // namespace opencaptab
