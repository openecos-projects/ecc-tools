#include "sfs/core/Config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

#include "sfs/fdm/FDMConfig.hpp"
#include "sfs/frw/FRWConfig.hpp"

namespace sfs {

namespace {

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv);
  for (char& ch : out) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  return out;
}

std::size_t edit_distance(std::string_view a, std::string_view b) {
  const std::size_t m = a.size();
  const std::size_t n = b.size();
  std::vector<std::size_t> dp(n + 1, 0);
  for (std::size_t j = 0; j <= n; ++j) {
    dp[j] = j;
  }
  for (std::size_t i = 1; i <= m; ++i) {
    std::size_t prev_diag = dp[0];
    dp[0] = i;
    for (std::size_t j = 1; j <= n; ++j) {
      const std::size_t saved = dp[j];
      const std::size_t cost = (a[i - 1] == b[j - 1]) ? 0u : 1u;
      dp[j] = std::min({dp[j] + 1u, dp[j - 1] + 1u, prev_diag + cost});
      prev_diag = saved;
    }
  }
  return dp[n];
}

template <typename Cfg>
struct FieldDescriptor {
  std::string_view key;
  std::string_view alias;
  Status (*set_fn)(Cfg& cfg, std::string_view key, const ParamValue& val) noexcept;
  ParamValue (*get_fn)(const Cfg& cfg);
};

template <typename Cfg, std::size_t Extent>
std::string format_unknown_key_error(std::string_view cfg_name,
                                     std::string_view bad_key,
                                     std::span<const FieldDescriptor<Cfg>, Extent> fields) {
  std::string_view best_match;
  std::size_t best_dist = std::numeric_limits<std::size_t>::max();
  for (const auto& f : fields) {
    const std::size_t d1 = edit_distance(bad_key, f.key);
    if (d1 < best_dist) {
      best_dist = d1;
      best_match = f.key;
    }
    if (!f.alias.empty()) {
      const std::size_t d2 = edit_distance(bad_key, f.alias);
      if (d2 < best_dist) {
        best_dist = d2;
        best_match = f.alias;
      }
    }
  }
  const std::size_t d_preset = edit_distance(bad_key, "preset");
  if (d_preset < best_dist) {
    best_dist = d_preset;
    best_match = "preset";
  }

  std::string msg = std::string(cfg_name) + ": unknown config key '" + std::string(bad_key) + "'";
  if (!best_match.empty() && best_dist <= 4u) {
    msg += " (did you mean '" + std::string(best_match) + "'?)";
  }
  return msg;
}

template <typename Cfg, std::size_t Extent>
Status apply_with_descriptors(Cfg& self,
                              std::string_view cfg_name,
                              std::span<const FieldDescriptor<Cfg>, Extent> fields,
                              const ParamTable& table) noexcept {
  Cfg working = self;

  bool seen_preset = false;
  for (const auto& [k, v] : table) {
    if (k == "preset") {
      if (seen_preset) {
        return Status::error(ErrorCode::InvalidConfig,
                             std::string(cfg_name) + ": duplicate 'preset' entry in ParamTable");
      }
      seen_preset = true;
      std::string preset_str;
      if (Status st = v.try_as_string("preset", preset_str); !st.ok()) {
        return st;
      }
      AccuracyPreset preset = AccuracyPreset::Balanced;
      if (Status st = parse_accuracy_preset(preset_str, preset); !st.ok()) {
        return st;
      }
      working = Cfg::from_preset(preset);
    }
  }

  for (const auto& [k, v] : table) {
    if (k == "preset") {
      continue;
    }
    const FieldDescriptor<Cfg>* matched = nullptr;
    for (const auto& f : fields) {
      if (k == f.key || (!f.alias.empty() && k == f.alias)) {
        matched = &f;
        break;
      }
    }
    if (matched == nullptr) {
      return Status::error(ErrorCode::InvalidConfig,
                           format_unknown_key_error(cfg_name, k, fields));
    }
    if (Status st = matched->set_fn(working, k, v); !st.ok()) {
      return st;
    }
  }

  if (Status st = working.check(); !st.ok()) {
    return st;
  }
  self = working;
  return Status::success();
}

template <typename Cfg, std::size_t Extent>
ParamTable export_with_descriptors(const Cfg& self,
                                   std::span<const FieldDescriptor<Cfg>, Extent> fields) {
  ParamTable out;
  out.reserve(fields.size());
  for (const auto& f : fields) {
    out.emplace_back(std::string(f.key), f.get_fn(self));
  }
  return out;
}

}  // namespace

Status parse_accuracy_preset(std::string_view text, AccuracyPreset& out) noexcept {
  const std::string low = to_lower_ascii(text);
  if (low == "fast") {
    out = AccuracyPreset::Fast;
    return Status::success();
  }
  if (low == "balanced" || low == "default" || low == "normal") {
    out = AccuracyPreset::Balanced;
    return Status::success();
  }
  if (low == "signoff" || low == "high" || low == "accurate") {
    out = AccuracyPreset::Signoff;
    return Status::success();
  }
  return Status::error(
      ErrorCode::InvalidConfig,
      "sfs: invalid preset '" + std::string(text) + "' (expected: fast | balanced | signoff)");
}

std::string_view accuracy_preset_name(AccuracyPreset preset) noexcept {
  switch (preset) {
    case AccuracyPreset::Fast:
      return "fast";
    case AccuracyPreset::Balanced:
      return "balanced";
    case AccuracyPreset::Signoff:
      return "signoff";
  }
  return "balanced";
}

std::string_view ParamValue::type_name() const noexcept {
  if (std::holds_alternative<bool>(_storage)) return "bool";
  if (std::holds_alternative<std::int64_t>(_storage)) return "int64";
  if (std::holds_alternative<std::uint64_t>(_storage)) return "uint64";
  if (std::holds_alternative<double>(_storage)) return "double";
  return "string";
}

std::string ParamValue::format() const {
  std::ostringstream oss;
  if (const auto* b = std::get_if<bool>(&_storage)) {
    oss << (*b ? "true" : "false");
  } else if (const auto* i = std::get_if<std::int64_t>(&_storage)) {
    oss << *i;
  } else if (const auto* u = std::get_if<std::uint64_t>(&_storage)) {
    oss << *u;
  } else if (const auto* d = std::get_if<double>(&_storage)) {
    oss << *d;
  } else if (const auto* s = std::get_if<std::string>(&_storage)) {
    oss << "'" << *s << "'";
  }
  return oss.str();
}

Status ParamValue::try_as_bool(std::string_view key, bool& out) const noexcept {
  if (const auto* b = std::get_if<bool>(&_storage)) {
    out = *b;
    return Status::success();
  }
  return Status::error(ErrorCode::InvalidConfig,
                       "sfs config key '" + std::string(key) + "' expects bool, got " +
                           std::string(type_name()));
}

Status ParamValue::try_as_int64(std::string_view key, std::int64_t& out) const noexcept {
  if (const auto* i = std::get_if<std::int64_t>(&_storage)) {
    out = *i;
    return Status::success();
  }
  if (const auto* u = std::get_if<std::uint64_t>(&_storage)) {
    if (*u <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      out = static_cast<std::int64_t>(*u);
      return Status::success();
    }
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs config key '" + std::string(key) + "' integer overflow");
  }
  return Status::error(ErrorCode::InvalidConfig,
                       "sfs config key '" + std::string(key) + "' expects integer, got " +
                           std::string(type_name()));
}

Status ParamValue::try_as_int(std::string_view key, int& out) const noexcept {
  std::int64_t v = 0;
  if (Status st = try_as_int64(key, v); !st.ok()) {
    return st;
  }
  if (v < static_cast<std::int64_t>(std::numeric_limits<int>::min()) ||
      v > static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs config key '" + std::string(key) + "' int value out of range");
  }
  out = static_cast<int>(v);
  return Status::success();
}

Status ParamValue::try_as_uint64(std::string_view key, std::uint64_t& out) const noexcept {
  if (const auto* u = std::get_if<std::uint64_t>(&_storage)) {
    out = *u;
    return Status::success();
  }
  if (const auto* i = std::get_if<std::int64_t>(&_storage)) {
    if (*i < 0) {
      return Status::error(ErrorCode::InvalidConfig,
                           "sfs config key '" + std::string(key) +
                               "' expects non-negative integer, got " + std::to_string(*i));
    }
    out = static_cast<std::uint64_t>(*i);
    return Status::success();
  }
  return Status::error(ErrorCode::InvalidConfig,
                       "sfs config key '" + std::string(key) +
                           "' expects unsigned integer, got " + std::string(type_name()));
}

Status ParamValue::try_as_size_t(std::string_view key, std::size_t& out) const noexcept {
  std::uint64_t v = 0;
  if (Status st = try_as_uint64(key, v); !st.ok()) {
    return st;
  }
  if (v > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs config key '" + std::string(key) + "' size_t overflow");
  }
  out = static_cast<std::size_t>(v);
  return Status::success();
}

Status ParamValue::try_as_double(std::string_view key, double& out) const noexcept {
  double val = 0.0;
  if (const auto* d = std::get_if<double>(&_storage)) {
    val = *d;
  } else if (const auto* i = std::get_if<std::int64_t>(&_storage)) {
    val = static_cast<double>(*i);
  } else if (const auto* u = std::get_if<std::uint64_t>(&_storage)) {
    val = static_cast<double>(*u);
  } else {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs config key '" + std::string(key) +
                             "' expects floating-point/numeric value, got " +
                             std::string(type_name()));
  }
  if (!std::isfinite(val)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs config key '" + std::string(key) + "' must be finite (not NaN/Inf)");
  }
  out = val;
  return Status::success();
}

Status ParamValue::try_as_string(std::string_view key, std::string& out) const noexcept {
  if (const auto* s = std::get_if<std::string>(&_storage)) {
    out = *s;
    return Status::success();
  }
  return Status::error(ErrorCode::InvalidConfig,
                       "sfs config key '" + std::string(key) + "' expects string, got " +
                           std::string(type_name()));
}

int ExecutionConfig::resolve_threads() const noexcept {
  if (num_threads > 0) {
    return num_threads;
  }
#ifdef _OPENMP
  return std::max(1, omp_get_max_threads());
#else
  return 1;
#endif
}

Status ExecutionConfig::check() const noexcept {
  if (num_threads < 0) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::ExecutionConfig: num_threads must be >= 0 (1 = single-thread, 0 = auto)");
  }
  return Status::success();
}

namespace fdm {

Status parse_linear_solver_3d(std::string_view text, LinearSolver3D& out) noexcept {
  const std::string low = to_lower_ascii(text);
  if (low == "auto") {
    out = LinearSolver3D::AUTO;
    return Status::success();
  }
  if (low == "hypre_amg_pcg" || low == "hypre") {
    out = LinearSolver3D::HYPRE_AMG_PCG;
    return Status::success();
  }
  if (low == "eigen_iccg" || low == "iccg") {
    out = LinearSolver3D::EIGEN_ICCG;
    return Status::success();
  }
  if (low == "eigen_ldlt" || low == "ldlt") {
    out = LinearSolver3D::EIGEN_LDLT;
    return Status::success();
  }
  return Status::error(
      ErrorCode::InvalidConfig,
      "sfs::fdm: invalid linear_solver '" + std::string(text) +
          "' (expected: auto | hypre_amg_pcg | eigen_iccg | eigen_ldlt)");
}

std::string_view linear_solver_3d_name(LinearSolver3D solver) noexcept {
  switch (solver) {
    case LinearSolver3D::AUTO:
      return "auto";
    case LinearSolver3D::HYPRE_AMG_PCG:
      return "hypre_amg_pcg";
    case LinearSolver3D::EIGEN_ICCG:
      return "eigen_iccg";
    case LinearSolver3D::EIGEN_LDLT:
      return "eigen_ldlt";
  }
  return "auto";
}

Status GridConfig::check() const noexcept {
  if (!(std::isfinite(h_min) && h_min > 0.0)) {
    return Status::error(ErrorCode::InvalidConfig, "sfs::fdm::GridConfig: h_min must be > 0");
  }
  if (!(std::isfinite(stretch_ratio) && stretch_ratio >= 1.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::fdm::GridConfig: stretch_ratio must be >= 1.0");
  }
  if (!(std::isfinite(h_max) && h_max >= h_min)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::fdm::GridConfig: h_max must be >= h_min");
  }
  if (!(std::isfinite(open_padding_xy) && open_padding_xy >= 0.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::fdm::GridConfig: open_padding_xy must be >= 0");
  }
  if (!(std::isfinite(open_padding_z) && open_padding_z >= 0.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::fdm::GridConfig: open_padding_z must be >= 0");
  }
  if (!(std::isfinite(coord_eps) && coord_eps > 0.0 && coord_eps < h_min)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::fdm::GridConfig: coord_eps must be in (0, h_min)");
  }
  return Status::success();
}

namespace {

const FieldDescriptor<FDM2DConfig> kFDM2DFields[] = {
    {"use_uniform_grid",
     "",
     [](FDM2DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_bool(k, c.grid.use_uniform_grid);
     },
     [](const FDM2DConfig& c) { return ParamValue(c.grid.use_uniform_grid); }},
    {"h_min",
     "",
     [](FDM2DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.h_min);
     },
     [](const FDM2DConfig& c) { return ParamValue(c.grid.h_min); }},
    {"stretch_ratio",
     "",
     [](FDM2DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.stretch_ratio);
     },
     [](const FDM2DConfig& c) { return ParamValue(c.grid.stretch_ratio); }},
    {"h_max",
     "",
     [](FDM2DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.h_max);
     },
     [](const FDM2DConfig& c) { return ParamValue(c.grid.h_max); }},
    {"open_padding_xy",
     "padding_xy",
     [](FDM2DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.open_padding_xy);
     },
     [](const FDM2DConfig& c) { return ParamValue(c.grid.open_padding_xy); }},
    {"open_padding_z",
     "padding_z_top",
     [](FDM2DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.open_padding_z);
     },
     [](const FDM2DConfig& c) { return ParamValue(c.grid.open_padding_z); }},
    {"coord_eps",
     "",
     [](FDM2DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.coord_eps);
     },
     [](const FDM2DConfig& c) { return ParamValue(c.grid.coord_eps); }},
    {"num_threads",
     "",
     [](FDM2DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.exec.num_threads);
     },
     [](const FDM2DConfig& c) { return ParamValue(c.exec.num_threads); }},
};

const FieldDescriptor<FDM3DConfig> kFDM3DFields[] = {
    {"use_uniform_grid",
     "",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_bool(k, c.grid.use_uniform_grid);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.grid.use_uniform_grid); }},
    {"h_min",
     "",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.h_min);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.grid.h_min); }},
    {"stretch_ratio",
     "",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.stretch_ratio);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.grid.stretch_ratio); }},
    {"h_max",
     "",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.h_max);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.grid.h_max); }},
    {"open_padding_xy",
     "padding_xy",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.open_padding_xy);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.grid.open_padding_xy); }},
    {"open_padding_z",
     "padding_z_top",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.open_padding_z);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.grid.open_padding_z); }},
    {"coord_eps",
     "",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.grid.coord_eps);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.grid.coord_eps); }},
    {"linear_solver",
     "solver_3d",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       std::string s;
       if (Status st = v.try_as_string(k, s); !st.ok()) return st;
       return parse_linear_solver_3d(s, c.linear_solver);
     },
     [](const FDM3DConfig& c) { return ParamValue(linear_solver_3d_name(c.linear_solver)); }},
    {"rtol",
     "",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.rtol);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.rtol); }},
    {"max_iters",
     "",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.max_iters);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.max_iters); }},
    {"num_threads",
     "",
     [](FDM3DConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.exec.num_threads);
     },
     [](const FDM3DConfig& c) { return ParamValue(c.exec.num_threads); }},
};

}  // namespace

FDM2DConfig FDM2DConfig::from_preset(AccuracyPreset preset) noexcept {
  FDM2DConfig cfg;
  switch (preset) {
    case AccuracyPreset::Fast:
      cfg.grid.h_min = 0.01;
      cfg.grid.stretch_ratio = 1.4;
      cfg.grid.open_padding_xy = 3.0;
      cfg.grid.open_padding_z = 3.0;
      break;
    case AccuracyPreset::Balanced:
      break;
    case AccuracyPreset::Signoff:
      cfg.grid.h_min = 0.0025;
      cfg.grid.stretch_ratio = 1.2;
      cfg.grid.open_padding_xy = 10.0;
      cfg.grid.open_padding_z = 10.0;
      break;
  }
  return cfg;
}

Status FDM2DConfig::apply(const ParamTable& table) noexcept {
  return apply_with_descriptors(*this, "sfs::fdm::FDM2DConfig", std::span(kFDM2DFields), table);
}

ParamTable FDM2DConfig::to_table() const {
  return export_with_descriptors(*this, std::span(kFDM2DFields));
}

Status FDM2DConfig::check() const noexcept {
  if (Status st = grid.check(); !st.ok()) return st;
  return exec.check();
}

FDM3DConfig FDM3DConfig::from_preset(AccuracyPreset preset) noexcept {
  FDM3DConfig cfg;
  switch (preset) {
    case AccuracyPreset::Fast:
      cfg.grid.h_min = 0.03;
      cfg.grid.stretch_ratio = 1.45;
      cfg.grid.open_padding_xy = 3.0;
      cfg.grid.open_padding_z = 3.0;
      cfg.rtol = 1e-6;
      break;
    case AccuracyPreset::Balanced:
      break;
    case AccuracyPreset::Signoff:
      cfg.grid.h_min = 0.008;
      cfg.grid.stretch_ratio = 1.22;
      cfg.grid.open_padding_xy = 8.0;
      cfg.grid.open_padding_z = 8.0;
      cfg.rtol = 1e-10;
      cfg.max_iters = 1000;
      break;
  }
  return cfg;
}

Status FDM3DConfig::apply(const ParamTable& table) noexcept {
  return apply_with_descriptors(*this, "sfs::fdm::FDM3DConfig", std::span(kFDM3DFields), table);
}

ParamTable FDM3DConfig::to_table() const {
  return export_with_descriptors(*this, std::span(kFDM3DFields));
}

Status FDM3DConfig::check() const noexcept {
  if (Status st = grid.check(); !st.ok()) return st;
  if (!(std::isfinite(rtol) && rtol > 0.0 && rtol < 1.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::fdm::FDM3DConfig: rtol must be in (0, 1)");
  }
  if (max_iters < 1) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::fdm::FDM3DConfig: max_iters must be >= 1");
  }
  return exec.check();
}

}  // namespace fdm

namespace frw {

namespace {

const FieldDescriptor<FRWCompileConfig> kFRWCompileFields[] = {
    {"enable_layered_diel",
     "",
     [](FRWCompileConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_bool(k, c.enable_layered_diel);
     },
     [](const FRWCompileConfig& c) { return ParamValue(c.enable_layered_diel); }},
    {"unit_cube_panels",
     "",
     [](FRWCompileConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.unit_cube_panels);
     },
     [](const FRWCompileConfig& c) { return ParamValue(c.unit_cube_panels); }},
    {"diel_z_slots",
     "",
     [](FRWCompileConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.diel_z_slots);
     },
     [](const FRWCompileConfig& c) { return ParamValue(c.diel_z_slots); }},
    {"open_kill_radius_factor",
     "kill_radius_factor",
     [](FRWCompileConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.open_kill_radius_factor);
     },
     [](const FRWCompileConfig& c) { return ParamValue(c.open_kill_radius_factor); }},
    {"octree_max_depth",
     "",
     [](FRWCompileConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.octree_max_depth);
     },
     [](const FRWCompileConfig& c) { return ParamValue(c.octree_max_depth); }},
    {"octree_leaf_max_cands",
     "",
     [](FRWCompileConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.octree_leaf_max_cands);
     },
     [](const FRWCompileConfig& c) { return ParamValue(c.octree_leaf_max_cands); }},
    {"num_threads",
     "",
     [](FRWCompileConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.exec.num_threads);
     },
     [](const FRWCompileConfig& c) { return ParamValue(c.exec.num_threads); }},
};

const FieldDescriptor<FRWSolveConfig> kFRWSolveFields[] = {
    {"target_rel_error",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.target_rel_error);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.target_rel_error); }},
    {"target_coupling_rel_error",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.target_coupling_rel_error);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.target_coupling_rel_error); }},
    {"coupling_min_ratio",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.coupling_min_ratio);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.coupling_min_ratio); }},
    {"min_walks",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_size_t(k, c.min_walks);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.min_walks); }},
    {"max_walks",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_size_t(k, c.max_walks);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.max_walks); }},
    {"batch_size",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_size_t(k, c.batch_size);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.batch_size); }},
    {"seed",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_uint64(k, c.seed);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.seed); }},
    {"use_antithetic",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_bool(k, c.use_antithetic);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.use_antithetic); }},
    {"report_subnode_couplings",
     "enable_tag_attribution",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_bool(k, c.report_subnode_couplings);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.report_subnode_couplings); }},
    {"absorb_eps",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.absorb_eps);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.absorb_eps); }},
    {"default_inflate",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.default_inflate);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.default_inflate); }},
    {"max_hops_per_walk",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.max_hops_per_walk);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.max_hops_per_walk); }},
    {"halo_margin",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.halo_margin);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.halo_margin); }},
    {"open_kill_radius_factor",
     "kill_radius_factor",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_double(k, c.open_kill_radius_factor);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.open_kill_radius_factor); }},
    {"num_threads",
     "",
     [](FRWSolveConfig& c, std::string_view k, const ParamValue& v) noexcept {
       return v.try_as_int(k, c.exec.num_threads);
     },
     [](const FRWSolveConfig& c) { return ParamValue(c.exec.num_threads); }},
};

}  // namespace

FRWCompileConfig FRWCompileConfig::from_preset(AccuracyPreset preset) noexcept {
  FRWCompileConfig cfg;
  switch (preset) {
    case AccuracyPreset::Fast:
      cfg.unit_cube_panels = 32;
      cfg.diel_z_slots = 16;
      cfg.open_kill_radius_factor = 15.0;
      cfg.octree_max_depth = 7;
      break;
    case AccuracyPreset::Balanced:
      break;
    case AccuracyPreset::Signoff:
      cfg.unit_cube_panels = 32;
      cfg.diel_z_slots = 16;
      cfg.open_kill_radius_factor = 25.0;
      cfg.octree_max_depth = 9;
      cfg.octree_leaf_max_cands = 10;
      break;
  }
  return cfg;
}

Status FRWCompileConfig::apply(const ParamTable& table) noexcept {
  return apply_with_descriptors(
      *this, "sfs::frw::FRWCompileConfig", std::span(kFRWCompileFields), table);
}

ParamTable FRWCompileConfig::to_table() const {
  return export_with_descriptors(*this, std::span(kFRWCompileFields));
}

Status FRWCompileConfig::check() const noexcept {
  if (unit_cube_panels < 4 || (unit_cube_panels % 2) != 0) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWCompileConfig: unit_cube_panels must be even and >= 4");
  }
  if (diel_z_slots < 4 || (diel_z_slots % 2) != 0 || (unit_cube_panels % diel_z_slots) != 0) {
    return Status::error(
        ErrorCode::InvalidConfig,
        "sfs::frw::FRWCompileConfig: diel_z_slots must be even, >= 4, and divide unit_cube_panels");
  }
  if (!(std::isfinite(open_kill_radius_factor) && open_kill_radius_factor > 1.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWCompileConfig: open_kill_radius_factor must be > 1.0");
  }
  if (octree_max_depth < 1 || octree_max_depth > 16) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWCompileConfig: octree_max_depth must be in [1, 16]");
  }
  if (octree_leaf_max_cands < 1) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWCompileConfig: octree_leaf_max_cands must be >= 1");
  }
  return exec.check();
}

FRWSolveConfig FRWSolveConfig::from_preset(AccuracyPreset preset) noexcept {
  FRWSolveConfig cfg;
  switch (preset) {
    case AccuracyPreset::Fast:
      cfg.target_rel_error = 0.025;
      cfg.target_coupling_rel_error = 0.08;
      cfg.coupling_min_ratio = 0.10;
      cfg.min_walks = 1024;
      cfg.max_walks = 100000;
      cfg.batch_size = 2048;
      break;
    case AccuracyPreset::Balanced:
      cfg.target_rel_error = 0.01;
      cfg.target_coupling_rel_error = 0.045;
      cfg.coupling_min_ratio = 0.10;
      cfg.min_walks = 4096;
      cfg.max_walks = 300000;
      cfg.batch_size = 4096;
      break;
    case AccuracyPreset::Signoff:
      cfg.target_rel_error = 0.005;
      cfg.target_coupling_rel_error = 0.02;
      cfg.coupling_min_ratio = 0.05;
      cfg.min_walks = 8192;
      cfg.max_walks = 5000000;
      cfg.batch_size = 8192;
      break;
  }
  return cfg;
}

Status FRWSolveConfig::apply(const ParamTable& table) noexcept {
  return apply_with_descriptors(
      *this, "sfs::frw::FRWSolveConfig", std::span(kFRWSolveFields), table);
}

ParamTable FRWSolveConfig::to_table() const {
  return export_with_descriptors(*this, std::span(kFRWSolveFields));
}

Status FRWSolveConfig::check() const noexcept {
  if (!(std::isfinite(target_rel_error) && target_rel_error >= 0.0 && target_rel_error < 1.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: target_rel_error must be in [0.0, 1.0)");
  }
  if (!(std::isfinite(target_coupling_rel_error) && target_coupling_rel_error >= 0.0 &&
        target_coupling_rel_error < 1.0)) {
    return Status::error(
        ErrorCode::InvalidConfig,
        "sfs::frw::FRWSolveConfig: target_coupling_rel_error must be in [0.0, 1.0)");
  }
  if (!(std::isfinite(coupling_min_ratio) && coupling_min_ratio > 0.0 &&
        coupling_min_ratio < 1.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: coupling_min_ratio must be in (0.0, 1.0)");
  }
  if (min_walks < 1) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: min_walks must be >= 1");
  }
  if (max_walks < min_walks) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: max_walks must be >= min_walks");
  }
  if (batch_size < 1) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: batch_size must be >= 1");
  }
  if (!(std::isfinite(absorb_eps) && absorb_eps > 0.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: absorb_eps must be > 0");
  }
  if (!(std::isfinite(default_inflate) && default_inflate > 0.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: default_inflate must be > 0");
  }
  if (max_hops_per_walk < 4) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: max_hops_per_walk must be >= 4");
  }
  if (!(std::isfinite(halo_margin) && halo_margin >= 0.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: halo_margin must be >= 0");
  }
  if (!(std::isfinite(open_kill_radius_factor) && open_kill_radius_factor > 1.0)) {
    return Status::error(ErrorCode::InvalidConfig,
                         "sfs::frw::FRWSolveConfig: open_kill_radius_factor must be > 1.0");
  }
  return exec.check();
}

}  // namespace frw

Status ConfigBuilder::try_fdm2d(const ParamTable& table, fdm::FDM2DConfig& out) noexcept {
  fdm::FDM2DConfig cfg = fdm::FDM2DConfig::balanced();
  if (Status st = cfg.apply(table); !st.ok()) {
    return st;
  }
  out = cfg;
  return Status::success();
}

Status ConfigBuilder::try_fdm3d(const ParamTable& table, fdm::FDM3DConfig& out) noexcept {
  fdm::FDM3DConfig cfg = fdm::FDM3DConfig::balanced();
  if (Status st = cfg.apply(table); !st.ok()) {
    return st;
  }
  out = cfg;
  return Status::success();
}

Status ConfigBuilder::try_frw_compile(const ParamTable& table,
                                      frw::FRWCompileConfig& out) noexcept {
  frw::FRWCompileConfig cfg = frw::FRWCompileConfig::balanced();
  if (Status st = cfg.apply(table); !st.ok()) {
    return st;
  }
  out = cfg;
  return Status::success();
}

Status ConfigBuilder::try_frw_solve(const ParamTable& table, frw::FRWSolveConfig& out) noexcept {
  frw::FRWSolveConfig cfg = frw::FRWSolveConfig::balanced();
  if (Status st = cfg.apply(table); !st.ok()) {
    return st;
  }
  out = cfg;
  return Status::success();
}

fdm::FDM2DConfig ConfigBuilder::fdm2d(const ParamTable& table) {
  fdm::FDM2DConfig cfg;
  ensure_ok(try_fdm2d(table, cfg));
  return cfg;
}

fdm::FDM3DConfig ConfigBuilder::fdm3d(const ParamTable& table) {
  fdm::FDM3DConfig cfg;
  ensure_ok(try_fdm3d(table, cfg));
  return cfg;
}

frw::FRWCompileConfig ConfigBuilder::frw_compile(const ParamTable& table) {
  frw::FRWCompileConfig cfg;
  ensure_ok(try_frw_compile(table, cfg));
  return cfg;
}

frw::FRWSolveConfig ConfigBuilder::frw_solve(const ParamTable& table) {
  frw::FRWSolveConfig cfg;
  ensure_ok(try_frw_solve(table, cfg));
  return cfg;
}

}  // namespace sfs
