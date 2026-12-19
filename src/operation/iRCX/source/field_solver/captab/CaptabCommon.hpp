#pragma once

#include <string>
#include <vector>

#include "sfs/core/Result.hpp"
#include "sfs/fdm/FDMConfig.hpp"

namespace ircx::field_solver::captab_common {

// Validate that spacing ratios are non-empty, finite, positive, and strictly increasing.
void validateSpacingRatios(const std::vector<double>& ratios, const char* context);

// Parse strictly increasing positive comma-separated spacing ratios (e.g. "1,1.5,2,4").
std::vector<double> parseSpacingRatios(const std::string& csv_text);

// Prepare a validated single-threaded worker FDM2DConfig.
// Preserves any explicit h_max > 1.0; expands the default 1.0 cap to 25.0 for wide reference planes.
sfs::fdm::FDM2DConfig prepareWorkerFdmConfig(const sfs::fdm::FDM2DConfig& base_config);

// Enforce FDM2D convergence, linear residual (<= 1e-8), and charge closure (<= 1e-6).
void verifyFdmSolveResult(const sfs::SolveResult& res, const std::string& layer_name, const char* context);

// Atomically publish pre-validated content via a unique sibling temp file + rename.
void writeFileAtomically(const std::string& output_path, const std::string& content, const char* context);

}  // namespace ircx::field_solver::captab_common
