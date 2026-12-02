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

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>

#include "gtest/gtest.h"
#include "json.hpp"
#include "tcl_ctsconfig.h"

namespace icts_test {
namespace {

TEST(TclCTSConfigTest, RejectsRetiredOptionsBeforeWritingSupportedUpdates)
{
  const auto path = std::filesystem::temp_directory_path() / ("icts_tcl_config_" + std::to_string(getpid()) + ".json");
  const std::string original = "{ \"skew_bound\": 0.04, \"wire_width\": 0.0 }\n";

  ecc::TclCmds::addTclCmd(std::make_unique<tcl::CmdCTSConfig>("cts_config"));
  auto* engine = ecc::ScriptEngine::getOrCreateInstance();
  Tcl_SetVar(engine->get_interp(), "cts_config_path", path.c_str(), 0);
  const std::string update = "cts_config -config_json_path $cts_config_path -skew_bound 0.1 -wire_width 0.12";

  for (const auto* retired : {
           "-wirelength_unit_um 1.0",
           "-char_buf_redundancy_pct 0.2",
           "-force_branch_buffer true",
           "-htree_topology_tolerance 0.1",
           "-enable_analytical_htree false",
           "-enable_sink_clustering true",
           "-wirelength_iterations 3",
           "-slew_steps 4",
           "-cap_steps 4",
           "-htree_depth_explore_window 2",
           "-max_length 12",
           "-use_netlist true",
           "-net_list {clk1 clk2}",
           "-max_length",
       }) {
    SCOPED_TRACE(retired);
    ASSERT_TRUE(std::ofstream(path, std::ios::binary) << original);
    EXPECT_EQ(engine->evalString((update + " " + retired).c_str()), TCL_ERROR);
    std::ifstream input(path, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), original);
  }

  EXPECT_EQ(engine->evalString(update.c_str()), TCL_OK);
  const nlohmann::json expected = {{"skew_bound", 0.1}, {"wire_width", 0.12}};
  EXPECT_EQ(nlohmann::json::parse(std::ifstream(path)), expected);
  std::filesystem::remove(path);
}

}  // namespace
}  // namespace icts_test
