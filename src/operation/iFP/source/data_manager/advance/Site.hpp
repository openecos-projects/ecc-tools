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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "FPHeader.hpp"

namespace ifp {

enum class SiteClass
{
  kNone,
  kCore,
  kPad,
  kCorner
};

class Site
{
 public:
  Site() = default;
  ~Site() = default;
  // getter
  std::string& get_name() { return _name; }
  int32_t get_width() const { return _width; }
  int32_t get_height() const { return _height; }

  SiteClass get_site_class() const { return _site_class; }
  bool get_symmetry_x() const { return _symmetry_x; }
  bool get_symmetry_y() const { return _symmetry_y; }
  bool get_symmetry_r90() const { return _symmetry_r90; }

  // const getter
  const std::string& get_name() const { return _name; }

  // setter
  void set_name(std::string name) { _name = name; }
  void set_width(int32_t width) { _width = width; }
  void set_height(int32_t height) { _height = height; }

  void set_site_class(SiteClass value) { _site_class = value; }
  void set_symmetry(bool x, bool y, bool r90)
  {
    _symmetry_x = x;
    _symmetry_y = y;
    _symmetry_r90 = r90;
  }

 private:
  std::string _name;
  int32_t _width = -1;
  int32_t _height = -1;
  SiteClass _site_class = SiteClass::kNone;
  bool _symmetry_x = false;
  bool _symmetry_y = false;
  bool _symmetry_r90 = false;
};

}  // namespace ifp
