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
 * @file		IdbVias.h
 * @date		25/05/2021
 * @version		0.1
 * @description


        Describe Vias information,.
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include <iostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// #include "IdbViaMaster.h"
#include "../../../basic/geometry/IdbGeometry.h"
#include "../../../basic/geometry/IdbLayerShape.h"
#include "../IdbEnum.h"
#include "../IdbObject.h"

namespace idb {

using std::string;
using std::vector;

class IdbViaRuleGenerate;
class IdbViaMaster;
class IdbVias;
class IdbLayerCut;
class IdbLayerCutArraySpacing;

// Instance colors in DEF order. A zero digit leaves that layer uncolored.
struct IdbViaMask
{
  int32_t top = 0;
  int32_t cut = 0;
  int32_t bottom = 0;
  bool operator==(const IdbViaMask&) const = default;
};

class IdbVia : public IdbObject
{
 public:
  IdbVia();
  ~IdbVia();

  // getter
  const string& get_name() const { return _name; }
  IdbViaMaster* get_instance();
  IdbViaMaster* peek_instance() const { return _master_instance; }
  bool owns_instance() const { return _master_instance && !_b_master_clone; }
  IdbViaMask get_mask() const { return _mask; }
  void set_mask(IdbViaMask mask) { _mask = mask; }
  IdbOrient get_orient() const { return _orient; }
  IdbCoordinate<int32_t>* get_coordinate() { return &_coordinate; }

  IdbLayerShape get_bottom_layer_shape();
  IdbRect get_bottom_bounding_box();
  IdbLayerShape get_top_layer_shape();
  IdbRect get_top_bounding_box();
  IdbLayerShape get_cut_layer_shape();
  IdbRect get_cut_bounding_box();

  // setter
  void set_name(string name);
  void set_orient(IdbOrient orient) { _orient = orient; }
  void set_instance(IdbViaMaster* instance);
  void set_instance_reference(IdbViaMaster* instance);
  void reset_instance(IdbViaMaster* instance);
  void set_coordinate(IdbCoordinate<int32_t>* point);
  void set_coordinate(int32_t x, int32_t y) { _coordinate.set_xy(x, y); }

  // operator
  IdbVia* clone();
  void clear();

  bool isIntersection(IdbRect rect, IdbLayer* layer);

 private:
  void place_shape(IdbLayerShape& shape) const;

  friend class IdbVias;

  IdbVias* _owner = nullptr;
  string _name;
  IdbViaMask _mask;
  IdbOrient _orient = IdbOrient::kNone;
  IdbViaMaster* _master_instance;
  bool _b_master_clone = false;
  IdbCoordinate<int32_t> _coordinate;
};

class IdbVias
{
 public:
  IdbVias();
  ~IdbVias();

  // getter
  vector<IdbVia*>& get_via_list() { return _via_list; }
  const size_t get_num_via() const { return _num_vias; }
  IdbVia* find_via(std::string_view name);
  IdbVia* find_via(size_t index);
  IdbVia* find_via_generate(IdbLayerCut* layer_cut, int32_t width = 0, int32_t height = 0, string via_name = "");

  // setter

  void set_num_via(size_t number) { _num_vias = number; }
  IdbVia* add_via(IdbVia* via = nullptr);
  IdbVia* add_via(string name);

  void reset();
  void swap(IdbVias& other);
  void init_via_list(int32_t size)
  {
    _via_list.reserve(size);
    _via_index.reserve(size);
  }

  // operator
  IdbVia* createVia(string via_name, IdbLayerCut* layer_cut, int32_t width_design = 0, int32_t height_design = 0,
                    IdbLayerDirection direction = IdbLayerDirection::kNone);
  IdbVia* createViaArray(const string& via_name, IdbViaRuleGenerate& rule, int rows, int cols, int32_t width_design = 0,
                         int32_t height_design = 0, IdbLayerDirection direction = IdbLayerDirection::kNone);
  //   IdbVia* createViaDefault(string via_name, IdbLayerCut* layer_cut);
  std::pair<int32_t, int32_t> calculateRowsCols(IdbLayerCut* layer_cut, int32_t width = 0, int32_t height = 0);
  string createViaPatternString(int row_num, int col_num, IdbLayerCutArraySpacing* _array_spacing);
  string constructRowPattern(int col_num, int array_cut_num);
  string transIntToHexBy4Bits(uint8_t value);
  string transInt8ToHex(uint8_t value);

 private:
  friend class IdbVia;
  void invalidate_index()
  {
    _via_index.clear();
    _index_dirty = true;
  }

  constexpr static size_t kMinRowColNum = 1;
  size_t _num_vias;
  vector<IdbVia*> _via_list;
  std::unordered_map<std::string_view, IdbVia*> _via_index;
  bool _index_dirty = false;
};

}  // namespace idb
