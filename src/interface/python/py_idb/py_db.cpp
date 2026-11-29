// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "py_db.h"

#include <idm.h>

#include <bit>
#include <optional>
#include <unordered_map>
#include <utility>

#include "def/DefDesignImporter.h"
#include "io/idb/IdbLibraryImporter.h"
#include "io/idb/IdbTechImporter.h"
#include "legacy_view/EccdbLegacyViewExporter.h"
#include "py_eccdb/file_utils.h"
#include "session/ChipSession.h"
#include "session/ClockTreePack.h"
#include "session/SignoffDrcPack.h"
#include "IdbDesign.h"
#include "IdbNet.h"
#include "IdbSpecialNet.h"
#include "feature_manager.h"
#include "layout_edit/LayoutWireEditEngine.h"
#include "py_clock_tree.h"
#include "utility/logger/Logger.hpp"

namespace python_interface {
namespace {

// Legacy editing clients can reload a fresh snapshot after a placement
// change. The EccDB exporter writes a complete snapshot for that reload.
const idb::IdbDesign* geometry_session_design = nullptr;

template <class To, class From>
void copyClockRecords(std::vector<To>& result, const std::vector<From>& records)
{
  result.reserve(records.size());
  for (const auto& record : records) result.push_back(std::bit_cast<To>(record));
}

}  // namespace

bool initIdb(const std::filesystem::path& config_path)
{
  return dmInst->init(config_path.string());
}

bool initTechLef(const std::filesystem::path& techlef_path)
{
  const std::string techlef_path_ = techlef_path.string();
  dmInst->get_config().set_tech_lef_path(techlef_path_);
  return dmInst->readLef(vector<string>{techlef_path_}, true);
}

bool initLef(const std::vector<std::filesystem::path>& lef_paths)
{
  std::vector<std::string> lef_paths_;
  lef_paths_.reserve(lef_paths.size());
  for (const auto& lef_path : lef_paths) {
    lef_paths_.push_back(lef_path.string());
  }
  dmInst->get_config().set_lef_paths(lef_paths_);
  return dmInst->readLef(lef_paths_);
}

bool initDef(const std::filesystem::path& def_path)
{
  const std::string def_path_ = def_path.string();
  dmInst->get_config().set_def_path(def_path_);
  return dmInst->readDef(def_path_);
}

bool initVerilog(const std::filesystem::path& verilog_path, const std::string& top_module)
{
  const std::string verilog_path_ = verilog_path.string();
  dmInst->get_config().set_verilog_path(verilog_path_);
  return dmInst->readVerilog(verilog_path_, top_module);
}

bool initLvsVerilog(const std::filesystem::path& verilog_path, const std::string& top_module)
{
  const std::string verilog_path_ = verilog_path.string();
  dmInst->get_config().set_verilog_path(verilog_path_);
  return dmInst->addVerilog(verilog_path_, top_module);
}

bool initLib(const std::vector<std::filesystem::path>& lib_paths, std::optional<int32_t> thread_number)
{
  std::vector<std::string> lib_paths_;
  lib_paths_.reserve(lib_paths.size());
  for (const auto& lib_path : lib_paths) {
    lib_paths_.push_back(lib_path.string());
  }
  dmInst->get_config().set_lib_paths(lib_paths_);
  if (thread_number.has_value()) {
    dmInst->get_config().set_thread_number(*thread_number);
  }
  return dmInst->readLib(lib_paths_);
}

bool initSdc(const std::filesystem::path& sdc_path)
{
  dmInst->get_config().set_sdc_path(sdc_path.string());
  return true;
}

bool initSpef(const std::filesystem::path& spef_path)
{
  const std::string spef_path_ = spef_path.string();
  dmInst->get_config().set_spef_path(spef_path_);
  return dmInst->readSpef(spef_path_);
}

bool initVcd(const std::filesystem::path& vcd_path)
{
  const std::string vcd_path_ = vcd_path.string();
  dmInst->get_config().set_vcd_path(vcd_path_);
  return dmInst->readVcd(vcd_path_);
}

bool saveDef(const std::filesystem::path& def_name)
{
  return dmInst->saveDef(def_name.string());
}

bool saveMacroTCL(const std::filesystem::path& tcl_name)
{
  return dmInst->saveMacroTCL(tcl_name.string());
}

std::size_t canonicalizeNetNames()
{
  auto* design = dmInst->get_idb_design();
  return design == nullptr ? 0 : design->canonicalizeNetNames();
}

bool saveNetList(const std::filesystem::path& netlist_path, std::set<std::string> exclude_cell_names /* = {} */,
                 bool is_add_space_for_escape_name /* = false*/)
{
  dmInst->saveVerilog(netlist_path.string(), std::move(exclude_cell_names), is_add_space_for_escape_name);
  return true;
}

bool saveGDSII(const std::filesystem::path& gds_name, const std::filesystem::path& layer_map_path)
{
  return dmInst->saveGDSII(gds_name.string(), layer_map_path.string());
}

bool saveJson(const std::filesystem::path& path)
{
  std::string options = "";

  return dmInst->saveJSON(path.string(), options);
}

bool saveGeometrySnapshot(const std::filesystem::path& output_dir, bool include_drc,
                          const std::optional<std::filesystem::path>& thumbnail_path, const std::optional<std::string>& clock_tree_stage,
                          const pybind11::object& clock_tree_graph)
{
  idb::IdbDesign* design = dmInst->get_idb_design();
  idb::IdbLayout* layout = dmInst->get_idb_layout();
  if (design == nullptr || layout == nullptr) {
    return false;
  }

  if (output_dir.empty()) return false;
  eccdb::ChipSession session;
  try {
    // The legacy manager owns the current design, including unsaved edits.
    // Reuse its DEF writer and the native parser for the design bridge.
    const sdk::ScratchDirectory scratch;
    const auto def = scratch.path / "current.def";
    if (!dmInst->saveDef(def.string())) return false;
    eccdb::IdbTechImporter tech(session.technology());
    tech.import(*layout);
    eccdb::IdbLibraryImporter(session.library(), tech).import(*layout);
    eccdb::DefDesignImporter(session.design()).import(def);
    if (layout->get_rows() && layout->get_rows()->get_row_num() > 0) {
      const auto* core = layout->get_core()->get_bounding_box();
      session.design().floorplanStorage().setCoreArea(
          {{{core->get_low_x(), core->get_low_y()}, {core->get_high_x(), core->get_high_y()}}});
    }

    if (include_drc) {
      auto drc = std::make_unique<eccdb::SignoffDrcPack>();
      const auto& netlist = session.design().netlistStorage();
      std::unordered_map<std::string_view, int32_t> snapshot_indices;
      int32_t index = 0;
      for (const auto net : netlist.regularNets()) snapshot_indices.emplace(netlist.net(net).name, index++);
      for (const auto net : netlist.specialNets()) snapshot_indices.emplace(netlist.net(net).name, index++);
      std::vector<int32_t> legacy_indices;
      const auto map_indices = [&](const auto& nets) {
        for (auto* net : nets) {
          const auto entry = snapshot_indices.find(net->get_net_name());
          legacy_indices.push_back(entry == snapshot_indices.end() ? -1 : entry->second);
        }
      };
      map_indices(design->get_net_list()->get_net_list());
      map_indices(design->get_special_net_list()->get_net_list());
      for (const auto& [type, layers] : featureInst->get_type_layer_violation_map()) {
        const auto type_id = session.symbols().intern(type);
        for (const auto& [layer, violations] : layers) {
          const auto layer_id = session.symbols().intern(layer);
          for (const auto& violation : violations) {
            auto& result = drc->violations.emplace_back(eccdb::SignoffDrcViolation{
                {violation.ll_x, violation.ll_y, violation.ur_x, violation.ur_y}, type_id, layer_id, {}, violation.required_size});
            for (const int32_t net : violation.violation_net_set) {
              result.net_indices.push_back(net >= 0 && static_cast<size_t>(net) < legacy_indices.size() ? legacy_indices[net] : -1);
            }
          }
        }
      }
      session.attachPack(std::move(drc));
    }
    if (clock_tree_stage) {
      auto clock = std::make_unique<eccdb::ClockTreePack>();
      const auto units = session.design().globalStorage().info().database_units_per_micron;
      clock->meta.dbu_per_micron = units;
      if (*clock_tree_stage == "post_floorplan" || *clock_tree_stage == "postFloorplan") {
        clock->meta.stage = static_cast<uint16_t>(eccdb::ClockTreeStage::kPostFloorplan);
      } else if (*clock_tree_stage == "cts" || *clock_tree_stage == "CTS") {
        clock->meta.stage = static_cast<uint16_t>(eccdb::ClockTreeStage::kCts);
        clock->meta.analysis_source = static_cast<uint16_t>(eccdb::ClockTreeAnalysisSource::kCtsFastSta);
      } else if (*clock_tree_stage == "filler") {
        clock->meta.stage = static_cast<uint16_t>(eccdb::ClockTreeStage::kFiller);
        clock->meta.analysis_source = static_cast<uint16_t>(eccdb::ClockTreeAnalysisSource::kIstaTypical);
        clock->meta.temperature_c = 25.0;
      } else {
        return false;
      }
      if (!clock_tree_graph.is_none()) {
        if (const auto graph = clockTreeSnapshotFromPython(clock_tree_graph, units)) {
          clock->meta = std::bit_cast<eccdb::ClockTreeMetaRecord>(graph->meta);
          copyClockRecords(clock->clocks, graph->clocks);
          copyClockRecords(clock->nodes, graph->nodes);
          copyClockRecords(clock->edges, graph->edges);
          copyClockRecords(clock->timing, graph->timing);
          clock->roots = graph->roots;
          clock->strings = graph->strings;
        }
      }
      session.attachPack(std::move(clock));
    }
    eccdb::EccdbLegacyViewExporter::write(session, output_dir,
                                       {.include_drc = include_drc, .include_clock_tree = clock_tree_stage.has_value(),
                                        .render_thumbnail = thumbnail_path.has_value(),
                                        .thumbnail_path = thumbnail_path.value_or(std::filesystem::path{})});
    return true;
  } catch (const std::exception& error) {
    ECCLOG.warn(ecc::Loc::current(), "Geometry snapshot export failed: ", error.what());
    return false;
  }
}

bool placeInstance(const std::string& inst_name, int llx, int lly, const std::string& orient, const std::string& cellmaster,
                   const std::string& source, const std::string& placement_status, bool create_if_missing)
{
  return dmInst->placeInst(inst_name, llx, lly, orient, cellmaster, source, placement_status, create_if_missing);
}

std::string layoutEditInspect()
{
  auto* design = dmInst->get_idb_design();
  if (!design) {
    throw std::runtime_error("design_not_loaded");
  }
  return ecc::geometry::layout_edit_inspect(*design);
}

std::string layoutEditApply(const std::string& patch_json, bool dry_run, bool snap_to_grid)
{
  auto* design = dmInst->get_idb_design();
  if (!design) {
    throw std::runtime_error("design_not_loaded");
  }
  auto& session = geometry_edit_session();
  const auto* store = session.initialized_for(*design) ? &session.store() : nullptr;
  return ecc::geometry::layout_edit_apply(*design, patch_json, dry_run, snap_to_grid, store);
}

bool syncNetGeometry(const std::string& net_name)
{
  auto* design = dmInst->get_idb_design();
  auto& session = geometry_edit_session();
  if (!design || !session.initialized_for(*design)) {
    return false;
  }
  auto* net = design->get_net_list()->find_net(net_name);
  return net && ecc::geometry::GeometryBuilder{}.sync_net(*design, *net, session.store()).ok;
}

bool syncSpecialNetGeometry(const std::string& net_name)
{
  auto* design = dmInst->get_idb_design();
  auto& session = geometry_edit_session();
  if (!design || !session.initialized_for(*design)) {
    return false;
  }
  auto* net = design->get_special_net_list()->find_net(net_name);
  return net && ecc::geometry::GeometryBuilder{}.sync_special_net(*design, *net, session.store()).ok;
}

bool initializeGeometrySession()
{
  idb::IdbDesign* design = dmInst->get_idb_design();
  idb::IdbLayout* layout = dmInst->get_idb_layout();
  if (design == nullptr || layout == nullptr) {
    return false;
  }

  geometry_session_design = design;
  return true;
}

pybind11::dict syncInstanceGeometry(const std::string& inst_name)
{
  pybind11::dict result;
  result["ok"] = false;
  result["snapshotRequired"] = true;
  result["updatedShapeCount"] = 0;
  result["insertedShapeCount"] = 0;
  result["deletedShapeCount"] = 0;
  result["missingShapeCount"] = 0;
  result["events"] = pybind11::list();

  auto* design = dmInst->get_idb_design();
  if (!design || design != geometry_session_design || !design->get_instance_list()) return result;
  if (!design->get_instance_list()->find_instance(inst_name)) {
    result["missingShapeCount"] = 1;
    return result;
  }
  result["ok"] = true;
  return result;
}

bool saveGeometrySessionSnapshot(const std::filesystem::path& output_dir)
{
  const auto* design = dmInst->get_idb_design();
  return design && design == geometry_session_design
         && saveGeometrySnapshot(output_dir, false, std::nullopt, std::nullopt, pybind11::none());
}

bool resetGeometrySession()
{
  geometry_session_design = nullptr;
  return true;
}

bool saveData(const std::filesystem::path& path)
{
  return dmInst->saveData(path.string());
}

bool resetData()
{
  // resetData destroys the IDB objects retained by the process-wide geometry
  // edit session. Drop those raw pointers before releasing the database.
  geometry_session_design = nullptr;
  dmInst->resetData();
  return true;
}

bool loadData(const std::filesystem::path& path)
{
  // DataManager::loadData begins by resetting its current IdbBuilder, so the
  // session must be cleared before it can invalidate its design/layout
  // pointers. Callers initialize a new geometry session after a successful
  // load.
  geometry_session_design = nullptr;
  return dmInst->loadData(path.string());
}

bool writeAbstractLef(const std::filesystem::path& output_lef_path)
{
  namespace fs = std::filesystem;

  return dmInst->saveLef(output_lef_path.string());
}

}  // namespace python_interface
