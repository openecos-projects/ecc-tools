#include "CaptabCommon.hpp"

#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace ircx::field_solver::captab_common {

namespace {

std::atomic<std::uint64_t> g_tmp_seq{0};

struct TempFileCleanupGuard
{
  std::filesystem::path path;
  bool active = true;

  ~TempFileCleanupGuard()
  {
    if (active) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  }
};

}  // namespace

void validateSpacingRatios(const std::vector<double>& ratios, const char* context)
{
  if (ratios.empty()) {
    throw std::runtime_error(std::string(context) + ": spacing ratios must not be empty");
  }
  for (std::size_t i = 0; i < ratios.size(); ++i) {
    const double v = ratios[i];
    if (!std::isfinite(v) || v <= 0.0) {
      throw std::runtime_error(std::string(context) + ": spacing ratios must be finite and > 0");
    }
    if (i > 0 && v <= ratios[i - 1]) {
      throw std::runtime_error(std::string(context) + ": spacing ratios must strictly increase");
    }
  }
}

std::vector<double> parseSpacingRatios(const std::string& csv_text)
{
  std::vector<double> out;
  std::istringstream ss(csv_text);
  for (std::string tok; std::getline(ss, tok, ',');) {
    const auto first = tok.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
      continue;
    }
    const auto last = tok.find_last_not_of(" \t\r\n");
    const std::string clean = tok.substr(first, last - first + 1);
    std::size_t pos = 0;
    const double val = std::stod(clean, &pos);
    if (pos != clean.size() || !std::isfinite(val) || val <= 0.0) {
      throw std::runtime_error("CaptabCommon: invalid spacing ratio '" + clean + "'");
    }
    out.push_back(val);
  }
  validateSpacingRatios(out, "CaptabCommon");
  return out;
}

sfs::fdm::FDM2DConfig prepareWorkerFdmConfig(const sfs::fdm::FDM2DConfig& base_config)
{
  sfs::fdm::FDM2DConfig cfg = base_config;
  cfg.exec.num_threads = 1;
  // Preserve explicit user h_max > 1.0; only widen the default 1.0 cap for wide reference planes.
  if (cfg.grid.h_max <= 1.0 + 1e-12) {
    cfg.grid.h_max = 25.0;
  }
  cfg.validate();
  return cfg;
}

void verifyFdmSolveResult(const sfs::SolveResult& res, const std::string& layer_name, const char* context)
{
  if (!res.stats.converged || !std::isfinite(res.stats.achieved_error) ||
      !std::isfinite(res.stats.charge_closure_error) || res.stats.achieved_error > 1e-8 ||
      res.stats.charge_closure_error > 1e-6) {
    std::ostringstream oss;
    oss << context << ": 2D FDM convergence/closure check failed on layer '" << layer_name
        << "' (res=" << res.stats.achieved_error << ", closure=" << res.stats.charge_closure_error << ")";
    throw std::runtime_error(oss.str());
  }
}

void writeFileAtomically(const std::string& output_path, const std::string& content, const char* context)
{
  const std::filesystem::path target(output_path);
  if (target.has_parent_path()) {
    std::filesystem::create_directories(target.parent_path());
  }
  const std::uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
  const std::filesystem::path tmp_path =
      target.string() + ".tmp." + std::to_string(static_cast<long>(::getpid())) + "." + std::to_string(seq);
  TempFileCleanupGuard guard{tmp_path, true};
  {
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out) {
      throw std::runtime_error(std::string(context) + ": failed to open temp output file '" + tmp_path.string() + "'");
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) {
      throw std::runtime_error(std::string(context) + ": failed while writing '" + tmp_path.string() + "'");
    }
  }
  std::filesystem::rename(tmp_path, target);
  guard.active = false;
}

}  // namespace ircx::field_solver::captab_common
