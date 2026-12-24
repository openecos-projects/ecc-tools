// SPDX-License-Identifier: MulanPSL-2.0
#include "EMIRSession.hpp"

#include <omp.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <vector>

#include "Analysis.hpp"
#include "Design.hpp"
#include "GdsMasterReader.hpp"
#include "GridBuilder.hpp"
#include "IdbAdapter.hpp"
#include "InstancePowerReader.hpp"
#include "MasterNetwork.hpp"
#include "PowerSources.hpp"
#include "Reports.hpp"
#include "RunOutput.hpp"
#include "SupplyBinding.hpp"
#include "Technology.hpp"
#include "utility/ecos_diag/NativeToolError.hpp"

namespace iemir {
namespace {

struct OmpThreadGuard
{
  int previous = 1;
  explicit OmpThreadGuard(int threads) : previous(omp_get_max_threads())
  {
    omp_set_num_threads(std::max(1, threads));
  }
  ~OmpThreadGuard() { omp_set_num_threads(std::max(1, previous)); }
};

std::filesystem::path normalizeOutputDirectory(const std::filesystem::path& raw)
{
  namespace fs = std::filesystem;
  const fs::path base = raw.empty() ? fs::path("./emir_temp_directory") : raw;
  fs::path resolved = fs::weakly_canonical(fs::absolute(base)).lexically_normal();
  if (resolved.filename().empty()) {
    resolved = resolved.parent_path();
  }
  return resolved;
}

void validateInputPathOutsideOutput(const std::filesystem::path& input_path, const std::filesystem::path& output_dir, const char* label,
                                    const char* missing_code)
{
  namespace fs = std::filesystem;
  if (input_path.empty()) {
    throw ecos::diag::NativeArgumentError(missing_code, "init_emir", std::string("empty ") + label + " input path");
  }
  const fs::path resolved_target = fs::weakly_canonical(fs::absolute(input_path));
  for (fs::path entry = fs::absolute(input_path); !entry.empty();) {
    const fs::path resolved = fs::weakly_canonical(entry);
    const auto mismatch = std::mismatch(output_dir.begin(), output_dir.end(), resolved.begin(), resolved.end());
    if (mismatch.first == output_dir.end()) {
      throw std::invalid_argument("input is inside the analysis output directory: " + input_path.string());
    }
    const fs::path parent = entry.parent_path();
    if (parent == entry) {
      break;
    }
    entry = parent;
  }
  if (!fs::is_regular_file(resolved_target)) {
    throw ecos::diag::NativeArgumentError(missing_code, "init_emir", std::string("cannot read ") + label + " input file: " + input_path.string());
  }
}

void validateConfig(Config& config)
{
  if (config.power.empty()) {
    throw ecos::diag::NativeArgumentError("artifact.missing", "init_emir", "power is required");
  }
  if (config.technology_file.empty()) {
    throw ecos::diag::NativeArgumentError("pdk.tech_file_missing", "init_emir",
                                          "technology_file_path is required for internal power-grid resistance extraction!");
  }
  if (config.ploc_files.empty()) {
    throw ecos::diag::NativeArgumentError("artifact.missing", "init_emir", "ploc_files is required and must contain at least one supply input file");
  }
  if (!std::isfinite(config.temperature_c)) {
    throw std::invalid_argument("temperature_c must be finite");
  }
  if (!std::isfinite(config.em_violation_threshold_percent) || config.em_violation_threshold_percent <= 0.0) {
    throw std::invalid_argument("em_violation_threshold_percent must be positive and finite");
  }
  if (config.thread_number < 1) {
    throw std::invalid_argument("thread_number must be >= 1");
  }
  validateSupplyGroundNets(config.supply_ground_nets);
  validateIRSolverConfig(config.solver);

  const auto output_dir = normalizeOutputDirectory(config.output_directory);
  validateInputPathOutsideOutput(config.power, output_dir, "power", "artifact.missing");
  validateInputPathOutsideOutput(config.technology_file, output_dir, "technology", "pdk.tech_file_missing");
  for (const auto& path : config.ploc_files) {
    validateInputPathOutsideOutput(path, output_dir, "PLOC", "artifact.missing");
  }
  if (!config.gds_files.empty() && config.gds_layer_map.empty()) {
    throw std::invalid_argument("gds_layer_map is required when gds_files is provided");
  }
  if (!config.gds_layer_map.empty()) {
    validateInputPathOutsideOutput(config.gds_layer_map, output_dir, "GDS layer map", "pdk.tech_file_missing");
  }
  for (const auto& path : config.gds_files) {
    if (path.empty()) {
      throw ecos::diag::NativeArgumentError("artifact.missing", "init_emir", "empty GDS input path");
    }
    validateInputPathOutsideOutput(path, output_dir, "GDS", "artifact.missing");
  }

  config.output_directory = output_dir;
  config.power = std::filesystem::absolute(config.power);
  config.technology_file = std::filesystem::absolute(config.technology_file);
  for (auto& path : config.ploc_files) {
    path = std::filesystem::absolute(path);
  }
  for (auto& path : config.gds_files) {
    path = std::filesystem::absolute(path);
  }
  if (!config.gds_layer_map.empty()) {
    config.gds_layer_map = std::filesystem::absolute(config.gds_layer_map);
  }
}

// Only attribute parser failures to an input artifact. Database extraction,
// solver and output errors have different causes.
template <typename Read>
auto readInput(Read read)
{
  try {
    return read();
  } catch (const ecos::diag::NativeToolError&) {
    throw;
  } catch (const std::runtime_error& e) {
    throw ecos::diag::NativeToolError("artifact.corrupt_or_stale", "init_emir", e.what());
  }
}

}  // namespace

struct Session::Impl
{
  Config config;
  std::vector<InstancePowerWindow> windows;
  Design design;
  Technology technology;
  std::vector<PowerSource> sources;
  std::map<std::string, RawMasterGeometry> master_geometries;
  std::optional<PowerGrid> grid;
  std::optional<PreparedIR> prepared_ir;
  RunOutput output;

  explicit Impl(Config validated_config, std::vector<InstancePowerWindow> power_windows, Design extracted_design,
                Technology parsed_tech, std::vector<PowerSource> parsed_sources,
                std::map<std::string, RawMasterGeometry> extracted_masters)
      : config(std::move(validated_config)),
        windows(std::move(power_windows)),
        design(std::move(extracted_design)),
        technology(std::move(parsed_tech)),
        sources(std::move(parsed_sources)),
        master_geometries(std::move(extracted_masters)),
        output(config.output_directory)
  {
    output.prepare();
    output.info("Initialized EMIR session for design '", design.name, "', power_nets=", design.nets.size(),
                ", power_windows=", windows.size(), ", ploc_sources=", sources.size(),
                ", io_instances=", design.io_instances.size(), ", io_gds_masters=", master_geometries.size(),
                ", tech_metals=", technology.metalRuleCount(), ", tech_vias=", technology.viaRuleCount());
    if (!master_geometries.empty()) {
      output.info("IO-ring internal loads use a terminal-level load model on validated non-source GDS pin contacts "
                  "(source electrodes excluded).");
    }
    if (!technology.hasAnyEmRule()) {
      output.warn("No EM rule was parsed from ", technology.sourcePath().string(), "; EM_Ratio will be reported as N/A.");
    }
  }
};

Session::Session(Config config)
{
  validateConfig(config);
  auto windows = readInput([&] { return InstancePowerReader::readWindowIndex(config.power.string()); });
  Design design = extractDesignFromIdb();
  Technology technology = readInput([&] { return Technology::parseFile(config.technology_file); });
  auto sources = readInput([&] {
    auto parsed = readPlocFiles(config.ploc_files, design.micron_dbu);
    validatePowerSources(parsed, design);
    return parsed;
  });
  validateSupplyGroundNetsAgainstDesign(config.supply_ground_nets, buildPGConnectivityIndex(design));
  auto master_geometries = extractMasterGeometries(design, technology, config.gds_files, config.gds_layer_map);

  _impl = std::make_unique<Impl>(std::move(config), std::move(windows), std::move(design), std::move(technology),
                                 std::move(sources), std::move(master_geometries));
}

Session::~Session() = default;

const Config& Session::config() const
{
  return _impl->config;
}

void Session::run()
{
  auto& s = *_impl;
  OmpThreadGuard omp_guard(s.config.thread_number);
  ScopedTimer total_timer;

  s.output.info("Starting EMIR analysis...");
  s.output.cleanStaleOwnedArtifacts();

  if (!s.grid) {
    ScopedTimer grid_timer;
    s.grid = buildPowerGrid(s.design, s.technology, s.sources, s.config.temperature_c, s.master_geometries);
    s.output.info("Built power grid: nets=", s.grid->nets.size(), ", source_contacts=", s.grid->source_contacts.size(),
                  ", elapsed=", grid_timer.elapsedSeconds(), " s");
  }

  ScopedTimer ir_timer;
  if (!std::filesystem::is_regular_file(s.config.power)) {
    throw ecos::diag::NativeToolError("artifact.missing", "run_emir", "cannot read power input file: " + s.config.power.string());
  }
  auto stream = InstancePowerReader::openStream(s.config.power.string(), s.windows);
  const WindowAnalysisResult ir_result
      = analyzeIRFrames(s.design, *s.grid, s.prepared_ir, s.config.solver, stream, s.config.power,
                        s.config.supply_ground_nets, s.config.allow_unmapped_pg_pins);
  s.output.info("Solved IR frames=", s.windows.size(), ", selected_window=", ir_result.selected_snapshot.window.index,
                ", max_drop=", ir_result.selected_snapshot.maxDrop(), " V, solver=",
                solverMethodName(s.config.solver.method), ", elapsed=", ir_timer.elapsedSeconds(), " s");

  if (ir_result.selected_snapshot.coverage.supplies_without_both_contacts > 0) {
    const auto& cov = ir_result.selected_snapshot.coverage;
    s.output.warn("Incomplete supply coverage: ", cov.incomplete_supply_power_w, " W; omitted power/ground current=",
                  cov.unmapped_power_current_a, "/", cov.unmapped_ground_current_a,
                  " A; rails without both contacts=", cov.supplies_without_both_contacts);
  }

  ScopedTimer em_timer;
  const EMResult em_result = evaluateEM(s.design, *s.grid, s.technology, ir_result.selected_snapshot,
                                        s.config.em_violation_threshold_percent);
  s.output.info("Evaluated EM: applicable=", em_result.summary.applicable, ", evaluated=", em_result.summary.evaluated,
                ", violations=", em_result.summary.violations, ", elapsed=", em_timer.elapsedSeconds(), " s");

  ScopedTimer report_timer;
  publishAllOutputs(s.output, s.design, *s.grid, ir_result, em_result);
  s.output.info("Published canonical reports and binary displays in ", report_timer.elapsedSeconds(),
                " s; total=", total_timer.elapsedSeconds(), " s");
}

}  // namespace iemir
