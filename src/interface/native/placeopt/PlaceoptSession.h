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
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "PlaceDB.h"
#include "PlaceDBMutation.h"
#include "PlaceDBRoutability.h"
#include "PlaceDBTiming.h"

#define ECC_TOOLS_PLACEOPT_API_VERSION 2

namespace ecc_placeopt_native {

constexpr int placeoptApiVersion() noexcept { return ECC_TOOLS_PLACEOPT_API_VERSION; }
bool hasActiveDesign();
std::size_t pruneEmptyPowerGroundStubNets();

struct RectDbu
{
  int32_t lx = 0;
  int32_t ly = 0;
  int32_t hx = 0;
  int32_t hy = 0;
};

struct LayerFixedMetalRects
{
  std::string layer_name;
  std::vector<RectDbu> rects;
};

std::vector<LayerFixedMetalRects> queryFixedMetalRectsByLayer();

enum class PlacementStatus : uint8_t
{
  kUnplaced = 0,
  kPlaced = 1,
  kFixed = 2,
  kCover = 3,
};

struct RoutingLayerSnapshot
{
  std::string name;
  bool is_horizontal = true;
  bool has_explicit_direction = false;
  int32_t pitch_x_dbu = 0;
  int32_t pitch_y_dbu = 0;
  int32_t width_dbu = 0;
  int32_t min_width_dbu = 0;
  int32_t default_spacing_dbu = 0;
  int32_t eol_spacing_dbu = 0;
  int32_t eol_width_dbu = 0;
  std::vector<int32_t> prl_widths_dbu;
  std::vector<std::vector<int32_t>> prl_table_dbu;
};

struct RowSnapshot
{
  std::string name;
  std::string site_name;
  int32_t orig_x = 0;
  int32_t orig_y = 0;
  int32_t num_x = 0;
  int32_t num_y = 0;
  int orient_def = -1;  // 0=N,1=W,2=S,3=E,4=FN,5=FW,6=FS,7=FE,-1=unknown
  int32_t step_x = 0;
  int32_t step_y = 0;
};

struct TrackGridSnapshot
{
  char direction = 'x';  // 'v' = kDirectionX, 'h' = kDirectionY, 'x' = other
  int32_t start = 0;
  int32_t count = 0;
  int32_t step = 0;
  std::vector<std::string> layer_names;
};

struct GCellGridSnapshot
{
  bool is_x = true;
  int32_t start = 0;
  int32_t num = 0;
  int32_t step = 0;
};

struct LayerRectSnapshot
{
  std::string layer_name;
  RectDbu rect;
};

struct ViaDefSnapshot
{
  std::string name;
  bool is_generate = false;
  std::string rule_name;
  int32_t cut_size_x = 0;
  int32_t cut_size_y = 0;
  int32_t cut_spacing_x = 0;
  int32_t cut_spacing_y = 0;
  int32_t bot_enclosure_x = 0;
  int32_t bot_enclosure_y = 0;
  int32_t top_enclosure_x = 0;
  int32_t top_enclosure_y = 0;
  std::string bot_layer;
  std::string cut_layer;
  std::string top_layer;
  int32_t cut_rows = 1;
  int32_t cut_cols = 1;
  std::vector<LayerRectSnapshot> fixed_rects;
};

struct RegionSnapshot
{
  std::string name;
  bool is_guide = false;
  std::vector<RectDbu> rects;
};

struct MasterObsSnapshot
{
  std::string name;
  int32_t width = 0;
  int32_t height = 0;
  int32_t origin_x = 0;
  int32_t origin_y = 0;
  bool is_core_or_block = false;
  std::vector<LayerRectSnapshot> obs_and_pin_rects;
};

struct InstanceSnapshot
{
  std::string name;
  std::string master_name;
  int32_t master_index = -1;
  int32_t x = 0;
  int32_t y = 0;
  int orient_def = 0;
  PlacementStatus status = PlacementStatus::kUnplaced;
  bool has_coordinate = false;
  std::string region_name;
};

struct IoPortSnapshot
{
  bool placed = false;
  PlacementStatus status = PlacementStatus::kUnplaced;
  bool has_coordinate = false;
  int32_t x = 0;
  int32_t y = 0;
  int orient_def = 0;
  std::vector<LayerRectSnapshot> shapes;
};

struct IoPinSnapshot
{
  std::string pin_name;
  std::string net_name;
  char xplace_direction = 'x';  // 'o' for kInput, 'i' for kOutput, 'x' otherwise
  bool is_special_or_pg = false;
  bool is_port_exist = false;
  PlacementStatus term_status = PlacementStatus::kUnplaced;
  bool term_placed = false;
  bool has_location = false;
  int32_t loc_x = 0;
  int32_t loc_y = 0;
  int orient_def = 0;
  std::vector<IoPortSnapshot> ports;
};

struct SpecialNetRectSnapshot
{
  std::string layer_name;
  RectDbu rect;
  bool is_horizontal_rail = false;
  int32_t rail_y = 0;
};

struct SpecialNetViaSnapshot
{
  std::string via_name;
  int32_t x = 0;
  int32_t y = 0;
};

struct SpecialNetSnapshot
{
  std::string name;
  char type = 'x';  // 'p' = VDD, 'g' = VSS, 'x' = other
  std::vector<SpecialNetRectSnapshot> rects;
  std::vector<SpecialNetViaSnapshot> vias;
};

struct RegularWireSegmentSnapshot
{
  std::string layer_name;
  int32_t fx = 0, fy = 0, fz = 0;
  int32_t tx = 0, ty = 0, tz = -1;
};

struct RegularNetSnapshot
{
  std::string name;
  char connect_type = 's';  // 'p','g','s','c','x'
  std::vector<std::string> io_pin_names;
  std::vector<std::pair<std::string, std::string>> inst_pins;  // (inst_name, pin_name), non-PG
  std::vector<RegularWireSegmentSnapshot> wires;
};

struct RoutingResourceSnapshot
{
  bool valid = false;
  uint32_t dbu_per_micron = 0;
  std::string design_name;
  bool has_die = false;
  RectDbu die;
  std::vector<RoutingLayerSnapshot> routing_layers;
  std::vector<RowSnapshot> rows;
  std::vector<TrackGridSnapshot> track_grids;
  std::vector<GCellGridSnapshot> gcell_grids;
  std::vector<ViaDefSnapshot> vias;
  std::vector<RegionSnapshot> regions;
  std::vector<MasterObsSnapshot> masters;
  std::vector<InstanceSnapshot> instances;
  std::vector<IoPinSnapshot> io_pins;
  std::vector<LayerRectSnapshot> routing_blockages;
  std::vector<RectDbu> placement_blockages;
  std::vector<SpecialNetSnapshot> special_nets;
  std::vector<RegularNetSnapshot> regular_nets;
};

/// Owned data in iDB order. Names are unchanged, including DEF escapes.
RoutingResourceSnapshot queryRoutingResourceSnapshot();
/// Copy original slots simultaneously. Only single-port, PLACED signal pins are eligible.
std::size_t permutePlacedIoPinSlots(const std::vector<std::pair<std::string, std::string>>& target_to_source_pin_names);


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
/// with_sta). model_only selects exportTimingModel over exportTimingData;
/// include_min controls whether min-context & sparse_min are exported in model_only mode.
python_interface::PlaceDBTiming buildPlaceDBTiming(const python_interface::PlaceDB& geometry, bool model_only, bool include_min = true);

/// Routability export (PyPlaceDB with with_routability) over geometry's die
/// box for a num_routing_grids_x by num_routing_grids_y grid.
python_interface::PlaceDBRoutability buildPlaceDBRoutability(const python_interface::PlaceDB& geometry, int num_routing_grids_x,
                                                             int num_routing_grids_y);

/// DataManager::write_placement_back: x/y for the first len iDB instances.
void writePlacementBack(const std::vector<double>& x, const std::vector<double>& y);
void writePlacementBack(const std::vector<float>& x, const std::vector<float>& y);

/// PyPlaceDB::syncPlacementFromIdb: refresh movable coordinates, orientations
/// and pin offsets in geometry from the active iDB design.
void syncPlacementFromIdb(python_interface::PlaceDB& geometry);

/// PyPlaceDB::writeMacroPlacementBack: commit the frozen macro candidates of
/// geometry using movable-node coordinates. Returns the number of updates.
std::size_t writeMacroPlacementBack(const python_interface::PlaceDB& geometry, const std::vector<double>& movable_x,
                                    const std::vector<double>& movable_y);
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

struct ClockTreeTimingState
{
  std::string analysis;
  std::string source_edge;
  std::string local_edge;
  uint64_t predecessor = UINT64_MAX;
  double arrival_ns = 0.0;
  double slew_ns = 0.0;
  bool arrival_valid = false;
  bool slew_valid = false;
};

struct ClockTreeNode
{
  uint64_t id = 0;
  std::string name;
  std::string instance_name;
  std::string pin_name;
  std::string master;
  std::string kind;
  std::string cell_role;
  int32_t x_dbu = 0;
  int32_t y_dbu = 0;
  bool position_valid = false;
  bool sink = false;
  bool inactive = false;
  bool arrival_valid = false;
  bool slew_valid = false;
  double arrival_ns = 0.0;
  double slew_ns = 0.0;
  std::vector<ClockTreeTimingState> timing_states;
};

struct ClockTreeEdge
{
  uint64_t from = 0;
  uint64_t to = 0;
  bool cell_arc = false;
  bool negative_unate = false;
  std::string net_name;
  std::string cell_master;
};

struct ClockTreeNetwork
{
  std::string name;
  std::string net_name;
  std::vector<uint64_t> roots;
  std::vector<ClockTreeNode> nodes;
  std::vector<ClockTreeEdge> edges;
  bool timing_available = false;
  std::string diagnostic;
};

struct CapturedClockTree
{
  std::string timing_source = "cts_fast_sta";
  std::string arrival_reference = "source_rise_late_physical_insertion";
  std::vector<ClockTreeNetwork> clocks;
  bool valid() const { return !clocks.empty(); }
};

struct NativeCtsResult
{
  bool ok = false;
  std::string message;
  bool has_clock_tree = false;
  CapturedClockTree clock_tree;
};

std::optional<CapturedClockTree> lastCapturedClockTree();
void clearCapturedClockTree();
bool reconcileClockTreeWithIdb(CapturedClockTree& tree);

struct GeometrySnapshotOptions
{
  std::filesystem::path output_dir;
  std::filesystem::path thumbnail_path;
  std::string clock_tree_stage;  // "", "post_floorplan", "cts", "filler"
  bool use_last_captured_clock_tree = true;
  bool reconcile_clock_tree_with_idb = true;
  int schema_version = 2;
};

struct GeometrySnapshotResult
{
  bool ok = false;
  std::filesystem::path manifest_path;
  uint64_t clock_tree_clock_count = 0;
  uint64_t clock_tree_node_count = 0;
  uint64_t clock_tree_edge_count = 0;
  uint64_t clock_tree_timing_count = 0;
  std::string message;
};

GeometrySnapshotResult saveGeometrySnapshot(const GeometrySnapshotOptions& options,
                                            const CapturedClockTree* explicit_clock_tree = nullptr);

GeometrySnapshotResult saveClockTreeBinary(const std::filesystem::path& output_dir,
                                           const std::string& stage = "cts",
                                           const CapturedClockTree* explicit_clock_tree = nullptr,
                                           bool reconcile_with_idb = true);

/// Thin C++ wrapper invoking iCTS on the live iDB design (no iCTS algorithm changes).
/// Callers MUST follow the Exclusive Writer Protocol: flushAndDetach() iECO before calling,
/// then re-attach / resyncFromIdb() afterward.
NativeCtsResult runNativeCts(const std::filesystem::path& config_file, const std::filesystem::path& work_dir = {});

struct NativeRtResult
{
  bool ok = false;
  std::string message;
  bool has_dr_summary = false;
  uint64_t within_net_violations = 0;
  uint64_t among_net_violations = 0;
  uint64_t total_violations = 0;
  uint64_t total_vias = 0;
  uint64_t total_patches = 0;
  double total_wirelength_um = 0.0;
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
