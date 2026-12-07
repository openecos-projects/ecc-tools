// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2. This file is a regression test.
// ***************************************************************************************

#include "def_read.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <zlib.h>

namespace {

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

const std::string kMissingMasterDef = "VERSION 5.8 ;\n"
                                      "DESIGN def_reader_error_test ;\n"
                                      "UNITS DISTANCE MICRONS 1000 ;\n"
                                      "COMPONENTS 1 ;\n"
                                      "- missing_instance MISSING_MASTER ;\n"
                                      "END COMPONENTS\n"
                                      "END DESIGN\n";

void requireMissingMasterFailure(const std::filesystem::path& def_path)
{
  idb::IdbLayout layout;
  idb::IdbDefService service(&layout);
  idb::DefRead reader(&service);
  const bool parsed = reader.createDb(def_path.c_str());

  require(!parsed, "DEF reader must fail when a component master is missing");
  const auto* error = reader.get_last_error();
  require(error != nullptr, "DEF reader failure must provide structured error data");
  require(error->file_path == def_path.string(), "error report must identify the input file");
  require(error->line_number > 0, "error report must identify the source line");
  require(error->stage == "component", "error report must identify the failing callback");
  require(error->status == kDbFail, "error report must preserve the callback failure status");
  require(!error->message.empty(), "error report must include a failure message");
}

void testComponentFailureIsReported()
{
  const auto def_path = std::filesystem::temp_directory_path() / "def_reader_error_test.def";
  {
    std::ofstream def_file(def_path);
    def_file << kMissingMasterDef;
  }

  requireMissingMasterFailure(def_path);
  std::filesystem::remove(def_path);
}

void testGzipComponentFailureIsReported()
{
  const auto def_path = std::filesystem::temp_directory_path() / "def_reader_error_test.def.gz";
  gzFile def_file = gzopen(def_path.c_str(), "wb");
  require(def_file != nullptr, "failed to create gzip DEF input");
  require(gzwrite(def_file, kMissingMasterDef.data(), kMissingMasterDef.size()) == static_cast<int>(kMissingMasterDef.size()),
          "failed to write gzip DEF input");
  require(gzclose(def_file) == Z_OK, "failed to close gzip DEF input");

  requireMissingMasterFailure(def_path);
  std::filesystem::remove(def_path);
}

void testGroupMembersPopulateExactEscapedAndWildcardInstances()
{
  const auto def_path = std::filesystem::temp_directory_path() / "def_group_members_test.def";
  {
    std::ofstream def_file(def_path);
    def_file << "VERSION 5.8 ;\n"
                "DESIGN def_group_members_test ;\n"
                "UNITS DISTANCE MICRONS 1000 ;\n"
                "DIEAREA ( 0 0 ) ( 2000 2000 ) ;\n"
                "REGIONS 1 ;\n"
                "- R ( 100 100 ) ( 900 900 ) + TYPE FENCE ;\n"
                "END REGIONS\n"
                "COMPONENTS 4 ;\n"
                "- U_MUX BUF + PLACED ( 200 200 ) N ;\n"
                "- blk/u0 BUF + PLACED ( 400 200 ) N ;\n"
                "- blk\\/u\\[1\\] BUF + PLACED ( 600 200 ) N ;\n"
                "- other BUF + PLACED ( 1200 1200 ) N ;\n"
                "END COMPONENTS\n"
                "GROUPS 2 ;\n"
                "- g U_MUX U_MUX blk\\/u\\[1\\] + REGION R ;\n"
                "- g_wild blk/* + REGION R ;\n"
                "END GROUPS\n"
                "END DESIGN\n";
  }

  idb::IdbLayout layout;
  auto* master = layout.get_cell_master_list()->set_cell_master("BUF");
  master->set_type(idb::CellMasterType::kCore);
  master->set_width(100);
  master->set_height(100);
  idb::IdbDefService service(&layout);
  idb::DefRead reader(&service);
  const bool parsed = reader.createFloorplanDb(def_path.c_str());
  std::filesystem::remove(def_path);
  require(parsed, "DEF reader must parse GROUPS members and REGION references");

  auto* design = service.get_design();
  require(design != nullptr && design->get_group_list() != nullptr, "design group list missing");
  const auto& groups = design->get_group_list()->get_group_list();
  require(groups.size() == 2U, "expected two parsed DEF groups");

  auto* u_mux = design->get_instance_list()->find_instance("U_MUX");
  require(u_mux != nullptr && u_mux->get_region() == nullptr, "group membership must not overwrite component region");

  const auto& g_insts = groups[0]->get_instance_list()->get_instance_list();
  require(groups[0]->get_group_name() == "g", "unexpected first group name");
  require(groups[0]->get_region() != nullptr && groups[0]->get_region()->get_name() == "R", "missing group region R");
  require(g_insts.size() == 2U, "expected deduplicated exact and escaped members in group g");
  require(g_insts[0]->get_name() == "U_MUX" && g_insts[1]->get_name() == "blk/u[1]", "unexpected members in group g");

  const auto& wild_insts = groups[1]->get_instance_list()->get_instance_list();
  require(groups[1]->get_group_name() == "g_wild", "unexpected second group name");
  require(wild_insts.size() == 2U, "expected two wildcard-matched members in group g_wild");
  require(wild_insts[0]->get_name() == "blk/u0" && wild_insts[1]->get_name() == "blk/u[1]", "unexpected members in group g_wild");
}

void testSubnetRoutingIsRecordedOnParentNet()
{
  const auto def_path = std::filesystem::temp_directory_path() / "def_subnet_routing_test.def";
  {
    std::ofstream def_file(def_path);
    def_file << "VERSION 5.8 ;\n"
                "DESIGN def_subnet_routing_test ;\n"
                "UNITS DISTANCE MICRONS 1000 ;\n"
                "DIEAREA ( 0 0 ) ( 5000 5000 ) ;\n"
                "NETS 3 ;\n"
                "- unrouted_subnet + SUBNET s0 NONDEFAULTRULE wide ;\n"
                "- routed_subnet + SUBNET s1 ROUTED M1 ( 10 10 ) ( 100 10 ) ;\n"
                "- fixed_subnet + SUBNET s2 FIXED M1 ( 10 20 ) ( 100 20 ) ;\n"
                "END NETS\n"
                "END DESIGN\n";
  }
  idb::IdbLayout layout;
  idb::IdbDefService service(&layout);
  idb::DefRead reader(&service);
  const bool parsed = reader.createDb(def_path.c_str());
  std::filesystem::remove(def_path);
  require(parsed, "DEF reader must parse nets with SUBNET declarations");
  auto* nets = service.get_design()->get_net_list();
  auto* unrouted = nets->find_net("unrouted_subnet");
  require(unrouted != nullptr && !unrouted->has_unmodeled_def_routing(), "unrouted SUBNET metadata must not mark net as routed");
  auto* routed = nets->find_net("routed_subnet");
  require(routed != nullptr && routed->get_wire_list()->get_wire_list().empty() && routed->has_unmodeled_def_routing(),
          "ROUTED SUBNET must mark parent net as having unmodeled routing");
  auto* fixed = nets->find_net("fixed_subnet");
  require(fixed != nullptr && fixed->get_wire_list()->get_wire_list().empty() && fixed->has_unmodeled_def_routing(),
          "FIXED SUBNET must mark parent net as having unmodeled routing");
}

}  // namespace

int main()
{
  try {
    testComponentFailureIsReported();
    testGzipComponentFailureIsReported();
    testGroupMembersPopulateExactEscapedAndWildcardInstances();
    testSubnetRoutingIsRecordedOnParentNet();
  } catch (const std::exception& error) {
    std::cout << error.what() << '\n';
    return 1;
  }
  return 0;
}
