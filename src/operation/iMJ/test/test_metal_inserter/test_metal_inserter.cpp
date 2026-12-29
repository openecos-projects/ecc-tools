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
#include "MIComParam.hpp"
#include "MIDensityWindow.hpp"
#include "MILayer.hpp"
#include "MIModel.hpp"
#include "MIRect.hpp"
#include "MetalInserter.hpp"

#include <chrono>
#include <cmath>
#include <iostream>
#include <vector>

int main()
{
  imj::MIRect rect(0, 0, 10, 4);
  if (!rect.is_valid() || !rect.is_intersect(imj::MIRect(9, 0, 11, 4)) || rect.is_intersect(imj::MIRect(10, 0, 12, 4)) || rect.get_area() != 40.0) {
    return 1;
  }

  imj::MIComParam mi_com_param(100.0, 50.0, 0.10, 0.80);
  mi_com_param.set_min_fill_layer("MET1");
  mi_com_param.set_max_fill_layer("MET5");
  if (mi_com_param.get_density_window_size_micron() != 100.0 || mi_com_param.get_density_window_step_micron() != 50.0 || mi_com_param.get_min_density() != 0.10
      || mi_com_param.get_max_density() != 0.80 || mi_com_param.get_min_fill_layer() != "MET1" || mi_com_param.get_max_fill_layer() != "MET5") {
    return 1;
  }

  imj::MIDensityWindow density_window(imj::MIRect(0, 0, 10, 10), 20.0);
  density_window.add_metal_area(5.0);
  if (density_window.get_density() != 0.25) {
    return 1;
  }

  imj::MILayer mi_layer;
  mi_layer.set_layer_name("M1");
  mi_layer.set_density_window_x_num(2);
  mi_layer.set_density_window_y_num(3);
  mi_layer.set_density_window_list({density_window});
  if (mi_layer.get_layer_name() != "M1" || mi_layer.get_density_window_idx(1, 2) != 5 || mi_layer.get_density_window_list().size() != 1) {
    return 1;
  }

  imj::MIModel mi_model;
  mi_model.set_mi_com_param(mi_com_param);
  mi_model.set_die(rect);
  mi_model.set_mi_layer_list({mi_layer});
  if (mi_model.get_inserted_metal_num() != 0) {
    return 1;
  }
  mi_model.set_inserted_metal_num(2);
  mi_model.add_inserted_metal_num();
  if (mi_model.get_inserted_metal_num() != 3) {
    return 1;
  }

  imj::MetalInserter::initInst();
  imj::MetalInserter* mi_instance = &MJMI;
  imj::MetalInserter::initInst();
  if (mi_instance != &MJMI) {
    return 1;
  }

  // Exact union area on overlapping & nested rectangles (IMJ-03).
  {
    const std::vector<imj::MIRect> rects = {
        imj::MIRect(0, 0, 10, 10),   // 100
        imj::MIRect(5, 5, 15, 15),   // +100 - 25 = 175
        imj::MIRect(2, 2, 8, 8),     // nested -> +0 = 175
        imj::MIRect(15, 0, 20, 10),  // abutting -> +50 = 225
    };
    const double area = MJMI.getUnionArea(rects);
    if (std::abs(area - 225.0) > 1e-6) {
      return 1;
    }
  }

  // O(K log K) sweep-line performance check on 20,000 overlapping rectangles.
  {
    std::vector<imj::MIRect> large_rects;
    large_rects.reserve(20000);
    for (int32_t i = 0; i < 20000; ++i) {
      const int32_t x0 = (i * 37) % 5000;
      const int32_t y0 = (i * 53) % 5000;
      large_rects.emplace_back(x0, y0, x0 + 100, y0 + 80);
    }
    const auto t0 = std::chrono::steady_clock::now();
    const double area = MJMI.getUnionArea(large_rects);
    const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!(area > 0.0 && area <= 5100.0 * 5080.0) || elapsed_s > 2.0) {
      return 1;
    }
    std::cout << "PASS: MetalInserter::getUnionArea 20k rects area=" << area << " in " << elapsed_s << "s\n";
  }

  imj::MetalInserter::destroyInst();
  return 0;
}
