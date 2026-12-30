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
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>

#include "PatternLibSolverCommon.hpp"

int main(int argc, char** argv)
{
  try {
    if (argc != 3) {
      throw std::runtime_error("usage: ircx_process_dump <itf> <out.dump>");
    }
    const auto ctx = ircx::pattern_lib::loadProcessContext(argv[1]);

    std::ofstream out(argv[2]);
    out << std::setprecision(17) << "IRCX_PROCESS_V1\n";
    out << "H " << ctx.stack.geometry_scale << '\n';
    for (const auto& l : ctx.stack.routing_layers) {
      out << "L " << l.process_name << ' ' << l.wmin << ' ' << l.smin << ' ' << l.z0 << ' ' << l.z1 << '\n';
    }
    for (const auto& l : ctx.stack.routing_layers) {
      const auto it = ctx.etches.find(l.process_name);
      if (it == ctx.etches.end()) continue;
      const auto& le = it->second;
      if (std::abs(le.scalar_etch) > 0.0) {
        out << "S " << l.process_name << ' ' << le.scalar_etch << '\n';
      }
      for (const auto& t : le.vws_tables) {
        const auto& w = t.get_row_list();
        const auto& s = t.get_column_list();
        const auto& vals = t.get_value_list();
        if (vals.size() != w.size() * s.size()) {
          throw std::runtime_error("incomplete etch table on " + l.process_name);
        }
        out << "E " << l.process_name << ' ' << w.size() << ' ' << s.size();
        for (double v : w) out << ' ' << v;
        for (double v : s) out << ' ' << v;
        for (double v : vals) out << ' ' << v;
        out << '\n';
      }
    }
    if (!out) throw std::runtime_error("process export failed");
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
