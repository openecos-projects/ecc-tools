/**
 * @file   PlaceoptSession.h
 * @brief  Python-free design I/O for ecc-placeopt
 *
 * The same idm::DataManager calls that ecc_py's db_init, tech_lef_init,
 * lef_init, def_init, verilog_init, def_save, netlist_save, tcl_save and
 * write_placement_back make, without pybind11, and the placement timing
 * session of ECCToolsModule (prepare/refresh/destroy_place_timing).
 */

#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "PlaceDB.h"
#include "PlaceDBMutation.h"
#include "PlaceDBRoutability.h"
#include "PlaceDBTiming.h"

namespace ecc_placeopt_native {

struct DbPaths
{
  std::filesystem::path config;  ///< db_ecc.json; empty keeps the current config
  std::filesystem::path output;
  std::filesystem::path feature;
};

/// ECCToolsModule.init_config (db_init with config/output/feature paths).
bool initConfig(const DbPaths& paths);
bool initTechLef(const std::filesystem::path& tech_lef);
bool initLef(const std::vector<std::filesystem::path>& lefs);
bool readDef(const std::filesystem::path& def);
bool readVerilog(const std::filesystem::path& verilog, const std::string& top_module);

/// Geometry snapshot of the loaded design (PyPlaceDB without timing/routability).
python_interface::PlaceDB buildPlaceDB(const python_interface::PlaceDBOptions& options);

/// Inputs of ECCToolsModule._start_place_timing (after _place_timing_kwargs).
struct PlaceTimingInputs
{
  std::vector<std::filesystem::path> lib_paths;
  std::filesystem::path sdc_path;
  std::filesystem::path spef_path;
  std::filesystem::path rcx_config;  ///< RCX extraction is not migrated; must be empty
  std::filesystem::path config;      ///< STA JSON config; empty for none
  std::filesystem::path work_dir;    ///< -temp_directory_path; empty for none
  int thread_number = 2;
  int max_paths = 20;
  std::string timing_mode = "model_only";  ///< "model_only" or "complete"
};

/// The summary dict _start_place_timing returns (rcx is always skipped here).
struct PlaceTimingSummary
{
  std::string mode;
  std::size_t lib_count = 0;
  std::string sdc_path;
  std::string spef_path;
  std::string parasitics_initialization;  ///< "spef" or "none"
};

/// ECCToolsModule.prepare_place_timing / refresh_place_timing: destroys an
/// active session, then reads Liberty, SDC and SPEF and initializes iSTA,
/// running STA (complete) or preparing the timing model (model_only).
/// Throws std::invalid_argument / std::runtime_error as the Python raises.
PlaceTimingSummary preparePlaceTiming(const PlaceTimingInputs& inputs);
/// ECCToolsModule.destroy_place_timing; no-op without an active session.
void destroyPlaceTiming();
bool placeTimingActive();

/// Timing export of the active session for geometry (PyPlaceDB with
/// with_sta). model_only selects exportTimingModel over exportTimingData.
python_interface::PlaceDBTiming buildPlaceDBTiming(const python_interface::PlaceDB& geometry, bool model_only);

/// Routability export (PyPlaceDB with with_routability) over geometry's die
/// box for a num_routing_grids_x by num_routing_grids_y grid.
python_interface::PlaceDBRoutability buildPlaceDBRoutability(const python_interface::PlaceDB& geometry, int num_routing_grids_x,
                                                             int num_routing_grids_y);

/// DataManager::write_placement_back: x/y for the first len iDB instances.
void writePlacementBack(const std::vector<float>& x, const std::vector<float>& y);

/// PyPlaceDB::syncPlacementFromIdb: refresh movable coordinates, orientations
/// and pin offsets in geometry from the active iDB design.
void syncPlacementFromIdb(python_interface::PlaceDB& geometry);

/// PyPlaceDB::writeMacroPlacementBack: commit the frozen macro candidates of
/// geometry using movable-node coordinates. Returns the number of updates.
std::size_t writeMacroPlacementBack(const python_interface::PlaceDB& geometry, const std::vector<float>& movable_x,
                                    const std::vector<float>& movable_y);

/// PyPlaceDB::applySizing on the loaded design: node ids index
/// geometry.node_names. The mutable overload also refreshes master names, cell
/// sizes and pin offsets in geometry for committed cell_ids.
python_interface::SizingSummary applySizing(const python_interface::PlaceDB& geometry, const std::vector<int>& cell_ids,
                                            const std::vector<std::string>& target_master_names);
python_interface::SizingSummary applySizing(python_interface::PlaceDB& geometry, const std::vector<int>& cell_ids,
                                            const std::vector<std::string>& target_master_names);

/// PyPlaceDB::applyBufferActions on the loaded design without the request
/// digest. Rebuild geometry (and timing) after an accepted commit.
python_interface::BufferSummary applyBufferActions(const std::vector<python_interface::BufferAction>& actions);

/// PyPlaceDB::applyBufferRemovals on the loaded design. Rebuild geometry (and
/// timing) after an accepted commit.
python_interface::BufferRemovalSummary applyBufferRemovals(const std::vector<python_interface::BufferRemovalAction>& actions);

bool saveDef(const std::filesystem::path& def);
bool saveNetlist(const std::filesystem::path& verilog, std::set<std::string> exclude_cell_names = {});
bool saveMacroTcl(const std::filesystem::path& tcl);

struct NativeCtsResult
{
  bool ok = false;
  std::string message;
};

/// Thin C++ wrapper invoking iCTS on the live iDB design (no iCTS algorithm changes).
/// Callers MUST follow the Exclusive Writer Protocol: flushAndDetach() iECO before calling,
/// then re-attach / resyncFromIdb() afterward.
NativeCtsResult runNativeCts(const std::filesystem::path& config_file, const std::filesystem::path& work_dir = {});

struct NativeRtResult
{
  bool ok = false;
  std::string message;
};

/// Thin C++ wrapper invoking iRT detailed routing (initRT -> runRT -> destroyRT) on the live iDB design.
/// Callers MUST flushAndDetach() iECO before calling!
NativeRtResult runNativeRouting(const std::filesystem::path& config_file,
                                const std::map<std::string, std::string>& overrides = {});

/// Thin C++ wrapper invoking iRT early 3D global routing (initRT -> runERT -> destroyRT).
NativeRtResult runNativeErt(const std::filesystem::path& config_file,
                            const std::map<std::string, std::string>& rt_overrides = {},
                            const std::map<std::string, std::string>& ert_overrides = {});

/// ECCToolsModule.close: destroy the timing session and release the design (reset_data).
void resetData();

}  // namespace ecc_placeopt_native
