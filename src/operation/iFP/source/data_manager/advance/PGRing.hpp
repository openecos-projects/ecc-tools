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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <array>

#include "FPHeader.hpp"

namespace ifp {

enum class PGRingOffsetMode
{
  kCore,
  kPad
};

struct PGRingLayer
{
  std::string routing_layer_name;
  double width_micron = -1.0;
  double spacing_micron = -1.0;
  bool has_spacing = false;
};

class PGRing
{
 public:
  PGRing() = default;
  ~PGRing() = default;

  std::string& get_name() { return _name; }
  const std::string& get_name() const { return _name; }
  bool has_explicit_name() const { return _name_explicit; }
  std::vector<PGRingLayer>& get_layers() { return _layers; }
  const std::vector<PGRingLayer>& get_layers() const { return _layers; }
  PGRingOffsetMode get_offset_mode() const { return _offset_mode; }
  const std::array<double, 4>& get_offsets_micron() const { return _offsets_micron; }
  std::vector<std::string>& get_nets() { return _nets; }
  const std::vector<std::string>& get_nets() const { return _nets; }
  bool get_extend_to_boundary() const { return _extend_to_boundary; }

  void set_name(std::string name, bool is_explicit = true)
  {
    _name = std::move(name);
    _name_explicit = is_explicit;
  }
  void set_layers(std::vector<PGRingLayer> layers) { _layers = std::move(layers); }
  void set_offset_mode(PGRingOffsetMode mode) { _offset_mode = mode; }
  void set_offsets_micron(const std::array<double, 4>& offsets) { _offsets_micron = offsets; }
  void set_nets(std::vector<std::string> nets) { _nets = std::move(nets); }
  void set_extend_to_boundary(bool value) { _extend_to_boundary = value; }

 private:
  std::string _name;
  bool _name_explicit = false;
  std::vector<PGRingLayer> _layers;
  PGRingOffsetMode _offset_mode = PGRingOffsetMode::kCore;
  std::array<double, 4> _offsets_micron = {0.0, 0.0, 0.0, 0.0};  // [L, B, R, T]
  std::vector<std::string> _nets;
  bool _extend_to_boundary = false;
};

}  // namespace ifp
