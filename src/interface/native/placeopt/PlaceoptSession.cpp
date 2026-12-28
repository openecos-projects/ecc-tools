#include "PlaceoptSession.h"

#include <any>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>

#include "CTSAPI.hh"
#include "RTInterface.hpp"
#include "STAInterface.hpp"
#include "StaConfigMap.h"
#include "idm.h"
#include "json_parser.h"

namespace ecc_placeopt_native {

namespace {

bool place_timing_active = false;
std::optional<PlaceTimingInputs> last_timing_inputs;

std::vector<std::string> to_strings(const std::vector<std::filesystem::path>& paths)
{
  std::vector<std::string> out;
  out.reserve(paths.size());
  for (const auto& path : paths) {
    if (!path.empty()) {
      out.push_back(path.string());
    }
  }
  return out;
}

}  // namespace

// Same order and conditions as python_interface::db_init (py_config.cpp).
bool initConfig(const DbPaths& paths)
{
  idm::DataConfig& config = dmInst->get_config();
  if (!paths.config.empty() && !config.initConfig(paths.config.string())) {
    return false;
  }
  if (!paths.output.empty()) {
    config.set_output_path(paths.output.string());
  }
  if (!paths.feature.empty()) {
    config.set_feature_path(paths.feature.string());
  }
  return true;
}

// The readers below match initTechLef/initLef/initDef/initVerilog in py_db.cpp.
bool initTechLef(const std::filesystem::path& tech_lef)
{
  const std::string path = tech_lef.string();
  dmInst->get_config().set_tech_lef_path(path);
  return dmInst->readLef(std::vector<std::string>{path}, true);
}

bool initLef(const std::vector<std::filesystem::path>& lefs)
{
  const std::vector<std::string> paths = to_strings(lefs);
  dmInst->get_config().set_lef_paths(paths);
  return dmInst->readLef(paths);
}

bool readDef(const std::filesystem::path& def)
{
  const std::string path = def.string();
  dmInst->get_config().set_def_path(path);
  return dmInst->readDef(path);
}

bool readVerilog(const std::filesystem::path& verilog, const std::string& top_module)
{
  const std::string path = verilog.string();
  dmInst->get_config().set_verilog_path(path);
  return dmInst->readVerilog(path, top_module);
}

python_interface::PlaceDB buildPlaceDB(const python_interface::PlaceDBOptions& options)
{
  return python_interface::PlaceDB::build(dmInst, options);
}

// ECCToolsModule._start_place_timing with ecc_py's lib_init, sdc_init,
// spef_init, init_sta, run_sta / prepare_timing_model and destroy_sta.
PlaceTimingSummary preparePlaceTiming(const PlaceTimingInputs& inputs)
{
  destroyPlaceTiming();
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  const std::vector<std::string> libs = to_strings(inputs.lib_paths);
  const std::string sdc = inputs.sdc_path.string();
  const std::string spef = inputs.spef_path.string();
  if (libs.empty()) {
    throw std::invalid_argument("ECC placement timing requires at least one Liberty");
  }
  if (sdc.empty()) {
    throw std::invalid_argument("ECC placement timing requires an SDC path");
  }
  // lib_init(lib_paths=...) leaves thread_number unset.
  dmInst->get_config().set_lib_paths(libs);
  if (!dmInst->readLib(libs)) {
    throw std::runtime_error("ECC placement timing Liberty initialization failed");
  }
  dmInst->get_config().set_sdc_path(sdc);
  if (!inputs.rcx_config.empty()) {
    throw std::runtime_error("ecc-placeopt: placement timing RCX extraction is not migrated yet");
  }
  if (!spef.empty()) {
    dmInst->get_config().set_spef_path(spef);
    if (!dmInst->readSpef(spef)) {
      throw std::runtime_error("ECC placement timing SPEF initialization failed");
    }
  }
  if (inputs.thread_number <= 0) {
    throw std::invalid_argument("placement timing thread_number must be positive");
  }
  if (inputs.max_paths <= 0) {
    throw std::invalid_argument("placement timing max_paths must be positive");
  }
  std::map<std::string, std::string> config_dict{
      {"-output_timing_reports", "0"},
      {"-output_timing_features", "0"},
      {"-timing_path_limit", std::to_string(inputs.max_paths)},
      {"-max_paths", std::to_string(inputs.max_paths)},
      {"-thread_number", std::to_string(inputs.thread_number)},
  };
  if (!inputs.work_dir.empty()) {
    config_dict["-temp_directory_path"] = inputs.work_dir.string();
  }
  std::map<std::string, std::any> config_map;
  if (!inputs.config.empty() && !python_interface::initStaConfigMapByJSON(inputs.config.string(), config_map)) {
    throw std::runtime_error("ECC placement timing STA initialization failed");
  }
  python_interface::initStaConfigMapByDict(config_dict, config_map);
  STAI.initSTA(config_map);
  if (inputs.timing_mode != "complete" && inputs.timing_mode != "model_only") {
    throw std::invalid_argument("timing_mode must be complete or model_only");
  }
  try {
    if (inputs.timing_mode == "complete") {
      STAI.runSTA();
    } else {
      STAI.prepareTimingModel();
    }
  } catch (...) {
    STAI.destroySTA();
    throw;
  }
  place_timing_active = true;
  last_timing_inputs = inputs;
  return {inputs.timing_mode, libs.size(), sdc, spef, spef.empty() ? "none" : "spef"};
}

void destroyPlaceTiming()
{
  if (!place_timing_active) {
    return;
  }
  place_timing_active = false;
  STAI.destroySTA();
}

bool placeTimingActive()
{
  return place_timing_active;
}

python_interface::PlaceDBTiming buildPlaceDBTiming(const python_interface::PlaceDB& geometry, bool model_only)
{
  if (!place_timing_active) {
    throw std::runtime_error("placement timing export requires an active timing session");
  }
  const auto snapshot = model_only ? STAI.exportTimingModel() : STAI.exportTimingData();
  return python_interface::PlaceDBTiming::build(snapshot, geometry, dmInst);
}

python_interface::PlaceDBRoutability buildPlaceDBRoutability(const python_interface::PlaceDB& geometry, int num_routing_grids_x,
                                                             int num_routing_grids_y)
{
  return python_interface::PlaceDBRoutability::build(dmInst, geometry, num_routing_grids_x, num_routing_grids_y);
}

void writePlacementBack(const std::vector<float>& x, const std::vector<float>& y)
{
  // As ecc_py.write_placement_back: movable nodes precede fixed ones.
  const auto len = std::min(x.size(), y.size());
  std::vector<double> xd(len);
  std::vector<double> yd(len);
  for (std::size_t i = 0; i < len; ++i) {
    xd[i] = static_cast<double>(x[i]);
    yd[i] = static_cast<double>(y[i]);
  }
  dmInst->write_placement_back(xd.data(), yd.data(), len);
}

void syncPlacementFromIdb(python_interface::PlaceDB& geometry)
{
  geometry.syncPlacementFromIdb(dmInst);
}

// Same checks and conversion as PyPlaceDB::writeMacroPlacementBack.
std::size_t writeMacroPlacementBack(const python_interface::PlaceDB& geometry, const std::vector<float>& movable_x,
                                    const std::vector<float>& movable_y)
{
  const auto num_movable_nodes = static_cast<std::ptrdiff_t>(geometry.num_nodes - geometry.num_terminals - geometry.num_terminal_NIs);
  if (movable_x.size() != movable_y.size() || static_cast<std::ptrdiff_t>(movable_x.size()) != num_movable_nodes) {
    throw std::invalid_argument("Macro placement writeback requires equal one-dimensional arrays for every movable node");
  }
  std::vector<idm::InstancePlacementUpdate> updates;
  updates.reserve(geometry.macro_writeback_candidates.size());
  for (const auto& candidate : geometry.macro_writeback_candidates) {
    if (candidate.node_id < 0 || candidate.node_id >= num_movable_nodes) {
      throw std::runtime_error("Frozen macro candidate is outside the movable node range");
    }
    const float candidate_x = movable_x[candidate.node_id];
    const float candidate_y = movable_y[candidate.node_id];
    const double checked_x = static_cast<double>(candidate_x);
    const double checked_y = static_cast<double>(candidate_y);
    if (!std::isfinite(candidate_x) || !std::isfinite(candidate_y)
        || checked_x < static_cast<double>(std::numeric_limits<int32_t>::lowest())
        || checked_x > static_cast<double>(std::numeric_limits<int32_t>::max())
        || checked_y < static_cast<double>(std::numeric_limits<int32_t>::lowest())
        || checked_y > static_cast<double>(std::numeric_limits<int32_t>::max())) {
      throw std::invalid_argument("Macro placement writeback coordinates must be finite int32-compatible values");
    }
    updates.push_back({candidate.instance_name, candidate.instance_id, static_cast<int32_t>(candidate_x), static_cast<int32_t>(candidate_y),
                       candidate.orient});
  }
  return dmInst->write_selected_placement_back(updates);
}

python_interface::SizingSummary applySizing(const python_interface::PlaceDB& geometry, const std::vector<int>& cell_ids,
                                            const std::vector<std::string>& target_master_names)
{
  return python_interface::applySizing(dmInst, geometry.node_names, cell_ids, target_master_names, nullptr);
}

python_interface::SizingSummary applySizing(python_interface::PlaceDB& geometry, const std::vector<int>& cell_ids,
                                            const std::vector<std::string>& target_master_names)
{
  return python_interface::applySizing(dmInst, geometry.node_names, cell_ids, target_master_names, &geometry);
}

python_interface::BufferSummary applyBufferActions(const std::vector<python_interface::BufferAction>& actions)
{
  return python_interface::applyBufferActions(dmInst, actions);
}

python_interface::BufferRemovalSummary applyBufferRemovals(const std::vector<python_interface::BufferRemovalAction>& actions)
{
  return python_interface::applyBufferRemovals(dmInst, actions);
}

bool saveDef(const std::filesystem::path& def)
{
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  return dmInst->saveDef(def.string());
}

bool saveNetlist(const std::filesystem::path& verilog, std::set<std::string> exclude_cell_names)
{
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  // ECCToolsModule.verilog_save -> saveNetList(..., is_add_space_for_escape_name=false)
  dmInst->saveVerilog(verilog.string(), std::move(exclude_cell_names), false);
  return true;
}

bool saveMacroTcl(const std::filesystem::path& tcl)
{
  return dmInst->saveMacroTCL(tcl.string());
}

NativeCtsResult runNativeCts(const std::filesystem::path& config_file, const std::filesystem::path& work_dir)
{
  NativeCtsResult res;
  const bool had_sta = place_timing_active;
  const auto saved_inputs = last_timing_inputs;
  // iCTS runs native_sta_import internally and rejects an active iSTA singleton
  // (`ista_session_in_use`). Destroy iSTA before iCTS and rebuild it on the post-CTS
  // netlist afterwards so iECO TimingView re-attaches with all new CTS clock cells.
  if (had_sta) {
    destroyPlaceTiming();
  }
  try {
    const auto status = icts::CTSAPI::runCTS(config_file.string(), work_dir.string());
    res.ok = status.ok();
    res.message = status.message;
    icts::CTSAPI::destroyCTS();
  } catch (const std::exception& ex) {
    res.ok = false;
    res.message = ex.what();
    try {
      icts::CTSAPI::destroyCTS();
    } catch (...) {
    }
  }
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  if (had_sta && saved_inputs.has_value()) {
    try {
      PlaceTimingInputs rebuild_inputs = *saved_inputs;
      rebuild_inputs.timing_mode = "complete";
      preparePlaceTiming(rebuild_inputs);
    } catch (const std::exception& ex) {
      if (res.ok) {
        res.ok = false;
        res.message = std::string("post-CTS iSTA rebuild failed: ") + ex.what();
      }
    }
  }
  return res;
}

namespace {

bool buildRtConfigMap(const std::filesystem::path& config_file,
                      const std::map<std::string, std::string>& overrides,
                      std::map<std::string, std::any>& out)
{
  if (!config_file.empty()) {
    std::ifstream ifs(config_file);
    if (!ifs.is_open()) {
      return false;
    }
    nlohmann::json j;
    ifs >> j;
    for (const char* k : {"-temp_directory_path", "-bottom_routing_layer", "-top_routing_layer"}) {
      const std::string v = ecc::getJsonData(j, {"RT", k});
      if (!v.empty()) out[k] = v;
    }
    for (const char* k : {"-thread_number", "-output_inter_result", "-enable_timing", "-output_csv"}) {
      const std::string v = ecc::getJsonData(j, {"RT", k});
      if (!v.empty()) out[k] = std::stoi(v);
    }
  }
  for (const auto& [k, v] : overrides) {
    if (v.empty()) continue;
    if (k == "-thread_number" || k == "-output_inter_result" || k == "-enable_timing" || k == "-output_csv") {
      out[k] = std::stoi(v);
    } else {
      out[k] = v;
    }
  }
  return true;
}

}  // namespace

NativeRtResult runNativeRouting(const std::filesystem::path& config_file,
                                const std::map<std::string, std::string>& overrides)
{
  NativeRtResult res;
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  try {
    std::map<std::string, std::any> cfg_map;
    if (!buildRtConfigMap(config_file, overrides, cfg_map)) {
      res.ok = false;
      res.message = "cannot open RT config: " + config_file.string();
      return res;
    }
    RTI.initRT(cfg_map);
    const bool ok = RTI.runRT();
    RTI.destroyRT();
    res.ok = ok;
    res.message = ok ? "ok" : "iRT runRT returned false";
  } catch (const std::exception& ex) {
    res.ok = false;
    res.message = ex.what();
    try {
      RTI.destroyRT();
    } catch (...) {
    }
  }
  return res;
}

NativeRtResult runNativeErt(const std::filesystem::path& config_file,
                            const std::map<std::string, std::string>& rt_overrides,
                            const std::map<std::string, std::string>& ert_overrides)
{
  NativeRtResult res;
  try {
    std::map<std::string, std::any> rt_map;
    if (!buildRtConfigMap(config_file, rt_overrides, rt_map)) {
      res.ok = false;
      res.message = "cannot open RT config: " + config_file.string();
      return res;
    }
    std::map<std::string, std::any> ert_map;
    for (const auto& [k, v] : ert_overrides) {
      if (!v.empty()) ert_map[k] = v;
    }
    if (ert_map.empty()) {
      ert_map["-stage"] = std::string("egr3D");
      ert_map["-resolve_congestion"] = std::string("high");
    }
    RTI.initRT(rt_map);
    RTI.runERT(ert_map);
    RTI.destroyRT();
    res.ok = true;
    res.message = "ok";
  } catch (const std::exception& ex) {
    res.ok = false;
    res.message = ex.what();
    try {
      RTI.destroyRT();
    } catch (...) {
    }
  }
  return res;
}

void resetData()
{
  // ecc_py's resetData also clears its geometry edit session; the native
  // process never opens one, so only the design is released.
  destroyPlaceTiming();
  last_timing_inputs.reset();
  dmInst->resetData();
}

}  // namespace ecc_placeopt_native
