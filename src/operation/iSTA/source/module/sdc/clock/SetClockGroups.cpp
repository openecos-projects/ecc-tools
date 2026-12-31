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
#include <exception>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "clock/ClockCommands.hpp"
#include "query/ObjectQuery.hpp"

namespace ista::sdc {

namespace {

TimingClockGroupType getClockGroupType(SdcTclCmd& command)
{
  if (command.getOptionOrArg("-logically_exclusive")->is_set_val()) {
    return TimingClockGroupType::kLogicallyExclusive;
  }
  if (command.getOptionOrArg("-physically_exclusive")->is_set_val()) {
    return TimingClockGroupType::kPhysicallyExclusive;
  }
  return TimingClockGroupType::kAsynchronous;
}

}  // namespace

TclSetClockGroups::TclSetClockGroups(const char* cmd_name, ClientData client_data) : SdcTclCmd(cmd_name, client_data)
{
  addOption(new ecc::TclStringListListOption("-group", 0));
  addOption(new ecc::TclStringOption("-name", 0));
  addOption(new ecc::TclStringOption("-comment", 0));
  for (const char* option : {"-asynchronous", "-logically_exclusive", "-physically_exclusive", "-allow_paths"}) {
    addOption(new ecc::TclSwitchOption(option));
  }
}

unsigned TclSetClockGroups::exec()
{
  int mode_count = 0;
  for (const char* option : {"-asynchronous", "-logically_exclusive", "-physically_exclusive"}) {
    mode_count += getOptionOrArg(option)->is_set_val();
  }
  if (mode_count != 1 || !getOptionOrArg("-group")->is_set_val()) {
    setTclError("set_clock_groups requires one relationship mode and at least one -group");
    return 0;
  }
  const bool allow_paths = getOptionOrArg("-allow_paths")->is_set_val();
  if (allow_paths && !getOptionOrArg("-asynchronous")->is_set_val()) {
    setTclError("-allow_paths requires -asynchronous");
    return 0;
  }
  std::vector<std::set<std::string>> groups;
  std::set<std::string> seen;
  Database& database = STADM.getDatabase();
  for (const auto& [option, value] : getOptionObjectValueList()) {
    if (option != "-group")
      continue;
    const auto names = SdcObject::collection(value);
    if (names.empty())
      throw EmptySelection("empty clock group");
    auto group = findClocks(interpreter(), database, names);
    for (const std::string& name : group) {
      if (seen.contains(name)) {
        setTclError("clock belongs to multiple groups: " + name);
        return 0;
      }
    }
    seen.insert(group.begin(), group.end());
    groups.push_back(std::move(group));
  }
  TimingClockGroup relation;
  relation.set_groups(groups);
  relation.set_allow_paths(allow_paths);
  relation.set_type(getClockGroupType(*this));
  if (getOptionOrArg("-name")->is_set_val()) {
    relation.set_name(getOptionOrArg("-name")->getStringVal());
  }
  if (getOptionOrArg("-comment")->is_set_val()) {
    relation.set_comment(getOptionOrArg("-comment")->getStringVal());
  }
  STADM.getDatabase().sdc().setClockGroups(std::move(relation));
  for (const std::set<std::string>& group : groups)
    for (const std::string& clock : group)
      addAppliedTo("clock", clock, "group_member", "CLOCK_RELATION");
  return 1;
}

}  // namespace ista::sdc
