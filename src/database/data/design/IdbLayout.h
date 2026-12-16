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
/**
 * @project		iDB
 * @file		IdbDesign.h
 * @date		25/05/2021
 * @version		0.1
 * @description


        Describe lef .
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include <cmath>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "db_design/IdbTrackGrid.h"
#include "db_design/IdbVias.h"
#include "db_layout/IdbCellMaster.h"
#include "db_layout/IdbCore.h"
#include "db_layout/IdbDie.h"
#include "db_layout/IdbGCellGrid.h"
#include "db_layout/IdbLayer.h"
#include "db_layout/IdbMaxViaStack.h"
#include "db_layout/IdbRow.h"
#include "db_layout/IdbSite.h"
#include "db_layout/IdbTerm.h"
#include "db_layout/IdbUnits.h"
#include "db_layout/IdbViaMaster.h"
#include "IdbNonDefaultRule.h"
#include "db_layout/IdbViaRule.h"

namespace idb {

enum class IdbClearanceMeasure
{
  kEuclidean,
  kMaxXY
};

class IdbLayout
{
 public:
  IdbLayout();
  ~IdbLayout();
  IdbNonDefaultRules& get_non_default_rules() { return _non_default_rules; }

  // getter
  int32_t get_munufacture_grid() { return _manufacture_grid; }
  IdbClearanceMeasure get_clearance_measure() const { return _clearance_measure; }
  IdbDie* get_die() { return _die; }
  IdbCore* get_core();
  IdbUnits* get_units() { return _units; }
  IdbLayers* get_layers() { return _layers; }
  IdbSites* get_sites() { return _sites; }
  IdbRows* get_rows() { return _rows; }
  IdbGCellGridList* get_gcell_grid_list() { return _gcell_grid_list; }
  IdbTrackGridList* get_track_grid_list() { return _track_grid_list; }
  // IdbMacros* get_macros(){return _macros;}
  IdbCellMasterList* get_cell_master_list() { return _cell_master_list; }
  IdbVias* get_via_list() { return _via_list; }
  IdbViaRuleList* get_via_rule_list() { return _via_rule_list; }
  IdbMaxViaStack* get_max_via_stack() { return _max_via_stack; }

  // setter
  void set_manufacture_grid(int32_t value) { _manufacture_grid = value; }
  void set_clearance_measure(IdbClearanceMeasure value) { _clearance_measure = value; }
  void set_die(IdbDie* die)
  {
    if (_die != die) {
      delete _die;
      _die = die;
    }
  }
  void set_units(IdbUnits* units)
  {
    if (_units != units) {
      delete _units;
    }
    _units = units == nullptr ? new IdbUnits() : units;
  }
  void set_layer(IdbLayers* layers)
  {
    if (_layers != layers) {
      delete _layers;
      _layers = layers;
    }
  }
  void set_sites(IdbSites* sites)
  {
    if (_sites != sites) {
      delete _sites;
      _sites = sites;
    }
  }
  void set_rows(IdbRows* rows)
  {
    if (_rows != rows) {
      delete _rows;
      _rows = rows;
    }
  }
  void set_gcell_grid_list(IdbGCellGridList* gcell_grid_list)
  {
    if (_gcell_grid_list != gcell_grid_list) {
      delete _gcell_grid_list;
      _gcell_grid_list = gcell_grid_list;
    }
  }
  void set_track_grid_list(IdbTrackGridList* track_grid_list)
  {
    if (_track_grid_list != track_grid_list) {
      delete _track_grid_list;
      _track_grid_list = track_grid_list;
    }
  }
  // void set_macros(IdbMacros* macros){_macros = macros;}
  void set_cell_master_list(IdbCellMasterList* master_list)
  {
    if (_cell_master_list != master_list) {
      delete _cell_master_list;
      _cell_master_list = master_list;
    }
  }
  void set_via_list(IdbVias* via_list)
  {
    if (_via_list != via_list) {
      delete _via_list;
      _via_list = via_list;
    }
  }
  void set_via_rule_list(IdbViaRuleList* via_rule_list)
  {
    if (_via_rule_list != via_rule_list) {
      delete _via_rule_list;
      _via_rule_list = via_rule_list;
    }
  }
  void set_max_via_stack(IdbMaxViaStack* max_via_stack)
  {
    if (_max_via_stack != max_via_stack) {
      delete _max_via_stack;
      _max_via_stack = max_via_stack;
    }
  }
  // operator
  int32_t transAreaDB(double value)
  {
    const double area = std::round(std::pow(_units->get_micron_dbu(), 2) * value);
    if (!std::isfinite(area)) {
      return area < 0 ? std::numeric_limits<int32_t>::min() : std::numeric_limits<int32_t>::max();
    }
    if (area > std::numeric_limits<int32_t>::max()) {
      return std::numeric_limits<int32_t>::max();
    }
    if (area < std::numeric_limits<int32_t>::min()) {
      return std::numeric_limits<int32_t>::min();
    }
    return static_cast<int32_t>(area);
  }
  int32_t transUnitDB(double value) { return std::round(_units->get_micron_dbu() * value); }      // get (class IdbUnits -> (int32) _micron_dbu) * value
  void resetDefData();
  void initDie(int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y);
  IdbRow* createRow(std::string row_name, std::string site_name, int32_t orig_x, int32_t orig_y, IdbOrient site_orient, int32_t num_x,
                    int32_t num_y, int32_t step_x, int32_t step_y);

 private:
  IdbNonDefaultRules _non_default_rules;
  // LEF's documented default when CLEARANCEMEASURE is absent.
  IdbClearanceMeasure _clearance_measure = IdbClearanceMeasure::kEuclidean;
  int32_t _manufacture_grid;  //<---------tbd---------------
  IdbUnits* _units;
  IdbDie* _die;
  IdbCore* _core;
  IdbLayers* _layers;
  IdbSites* _sites;
  IdbRows* _rows;
  IdbGCellGridList* _gcell_grid_list;
  IdbTrackGridList* _track_grid_list;
  IdbCellMasterList* _cell_master_list;
  IdbVias* _via_list;
  IdbViaRuleList* _via_rule_list;
  IdbMaxViaStack* _max_via_stack;
};

}  // namespace idb
