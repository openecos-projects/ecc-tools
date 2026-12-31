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
#pragma once
#include <pybind11/cast.h>
#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>
#include <pybind11/stl_bind.h>

#include <iostream>

#include "py_db.h"
#include "py_db_op.h"
#include "py_replay.h"
namespace python_interface {
namespace py = pybind11;

void register_idb(py::module& m)
{
  m.def("idb_init", initIdb);
  m.def("tech_lef_init", initTechLef);
  m.def("lef_init", initLef, py::arg("lef_paths"));
  m.def("def_init", initDef, py::arg("def_path"));
  m.def("verilog_init", initVerilog, py::arg("verilog_path"), py::arg("top_module"));
  m.def("lvs_verilog_init", initLvsVerilog, py::arg("verilog_path"), py::arg("top_module"));
  m.def("lib_init", initLib, py::arg("lib_paths"), py::arg("thread_number") = py::none());
  m.def("sdc_init", initSdc, py::arg("sdc_path"));
  m.def("spef_init", initSpef, py::arg("spef_path"));
  m.def("vcd_init", initVcd, py::arg("vcd_path"));
  m.def("def_save", saveDef, py::arg("def_name"));
  // TODO:
  m.def("tcl_save", saveMacroTCL, py::arg("tcl_name"));
  m.def("canonicalize_net_names", canonicalizeNetNames);
  m.def("netlist_save", saveNetList, py::arg("netlist_path"), py::arg("exclude_cell_names") = std::set<std::string>{},
        py::arg("is_add_space_for_escape_name") = false, py::kw_only(), py::arg("lec_clean") = false,
        py::arg("liberty_files") = std::vector<std::string>{},
        "LEC mode omits open ports and cell-specific pg_pin connections declared in liberty_files. "
        "Use exclude_cell_names for physical-only cells.");
  m.def("gds_save", saveGDSII, py::arg("gds_name"), py::arg("layer_map_path"));
  m.def("json_save", saveJson, py::arg("path"));
  m.def("replay_geometry", replayGeometry);
  m.def("supports_gzip_spef", [] { return true; });
  m.def("supports_gzip_instance_power", [] { return true; });
  m.def("export_geometry_drc_display", exportGeometryDrcDisplay, py::arg("output_path"));
  m.def("thumbnail_save", saveThumbnail, py::arg("output_path"), py::arg("width") = 1024, py::arg("height") = 1024);
  m.def("geometry_snapshot_save", saveGeometrySnapshot, py::arg("output_dir"), py::arg("include_drc") = false,
        py::arg("thumbnail_path") = py::none(), py::arg("clock_tree_stage") = py::none(), py::arg("clock_tree_graph") = py::none(),
        py::arg("schema_version") = 2);
  m.def("place_instance", placeInstance, py::arg("inst_name"), py::arg("llx"), py::arg("lly"), py::arg("orient"), py::arg("cellmaster"),
        py::arg("source") = "", py::arg("placement_status") = "fixed", py::arg("create_if_missing") = true);
  m.def("layout_edit_inspect", layoutEditInspect);
  m.def("layout_edit_apply", layoutEditApply, py::arg("patch_json"), py::arg("dry_run") = false, py::arg("snap_to_grid") = true,
        py::arg("geometry_schema_version") = 2);
  m.def("sync_net_geometry", syncNetGeometry, py::arg("net_name"));
  m.def("sync_special_net_geometry", syncSpecialNetGeometry, py::arg("net_name"));
  m.def("initialize_geometry_session", initializeGeometrySession);
  m.def("sync_instance_geometry", syncInstanceGeometry, py::arg("inst_name"));
  m.def("geometry_session_snapshot_save", saveGeometrySessionSnapshot, py::arg("output_dir"));
  m.def("reset_geometry_session", resetGeometrySession);
  m.def("save_data", saveData, py::arg("path"));
  m.def("reset_data", resetData);
  m.def("load_data", loadData, py::arg("path"));
  m.def("write_abstract_lef", writeAbstractLef, py::arg("output_lef_path"));
}

void register_idb_op(pybind11::module& m)
{
  m.def("set_net", setNet, py::arg("net_name"), py::arg("net_type"));
  m.def("remove_except_pg_net", removeExceptPgNet);
  m.def("clear_blockage", clearBlockage, py::arg("type"));
  m.def("idb_get", idbGet, py::arg("inst_name") = "", py::arg("net_name") = "", py::arg("file_name") = py::none());
  m.def("delete_inst", idbDeleteInstance, py::arg("inst_name"));
  m.def("delete_net", idbDeleteNet, py::arg("net_name"));
  m.def("create_inst", idbCreateInstance, py::arg("inst_name"), py::arg("cell_master"), py::arg("coord_x") = 0, py::arg("coord_y") = 0,
        py::arg("orient") = "", py::arg("type") = "", py::arg("status") = "");
  m.def("replace_instance_master", idbReplaceInstanceMaster, py::arg("inst_name"), py::arg("new_master"), py::arg("preserve_pins") = true);
  m.def("create_net", idbCreateNet, py::arg("net_name"), py::arg("conn_type") = "");
  m.def("connect_pin_to_net", idbConnectPinToNet, py::arg("inst_name"), py::arg("pin_name"), py::arg("net_name"));
  m.def("disconnect_pin_from_net", idbDisconnectPinFromNet, py::arg("inst_name"), py::arg("pin_name"));
  m.def("net_pin_names", idbNetPinNames, py::arg("net_name"));

  pybind11::class_<idm::DataManager>(m, "DataManager").def(pybind11::init<>());

  m.def("get_dmInst", &getDMInst, "A function which returns a DataManager instance", pybind11::return_value_policy::reference);
  m.def("write_placement_back", &write_placement_back, "Write placement in DBU. Fractional coordinates are truncated toward zero.");
}

}  // namespace python_interface
