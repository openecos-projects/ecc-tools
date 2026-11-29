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
/**
 * @project		iDB
 * @file		def_read.cpp
 * @author		Yell
 * @date		25/05/2021
 * @version		0.1
* @description


        There is a def builder to build data structure from def.
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include "def_read.h"

#include <cstdio>
#include <cstdlib>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "utility/logger/Logger.hpp"

#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "../../../data/design/IdbDesign.h"
#include "../def/defzlib/defzlib.hpp"
#include "defiPath.hpp"
#include "defrReader.hpp"

namespace idb {

namespace {

auto hasUnescapedDefWildcard(std::string_view pattern) -> bool
{
  for (std::size_t i = 0; i < pattern.size(); ++i) {
    if (pattern[i] == '\\') {
      if (i + 1 < pattern.size()) {
        ++i;
      }
      continue;
    }
    if (pattern[i] == '*' || pattern[i] == '?') {
      return true;
    }
  }
  return false;
}

auto unescapeDefName(std::string_view text) -> std::string
{
  std::string out(text);
  std::erase(out, '\\');
  return out;
}

auto matchDefGroupPattern(std::string_view pattern, std::string_view inst_name) -> bool
{
  std::size_t p = 0;
  std::size_t s = 0;
  std::size_t star_p = std::string_view::npos;
  std::size_t star_s = 0;
  while (s < inst_name.size()) {
    if (p < pattern.size() && pattern[p] == '\\') {
      if (p + 1 < pattern.size()) {
        if (pattern[p + 1] == inst_name[s]) {
          p += 2;
          ++s;
          continue;
        }
      } else {
        ++p;
        continue;
      }
    } else if (p < pattern.size() && pattern[p] == '*') {
      star_p = p++;
      star_s = s;
      continue;
    } else if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == inst_name[s])) {
      ++p;
      ++s;
      continue;
    }
    if (star_p != std::string_view::npos) {
      p = star_p + 1;
      s = ++star_s;
      continue;
    }
    return false;
  }
  while (p < pattern.size()) {
    if (pattern[p] == '*') {
      ++p;
    } else if (pattern[p] == '\\' && p + 1 == pattern.size()) {
      ++p;
    } else {
      break;
    }
  }
  return p == pattern.size();
}

void finalizeDefNets(IdbDesign* design)
{
  // A SPECIAL port can declare its net in PINS while SPECIALNETS lists
  // only the pad. Wait for explicit connections from both sections before
  // resolving these declarations, and do so before port-name collisions
  // cause the net to be renamed.
  for (auto* pin : design->get_io_pin_list()->get_pin_list()) {
    auto* term = pin->get_term();
    if (pin->get_net() || pin->get_special_net() || !term || !term->is_special_net()
        || (term->get_type() != IdbConnectType::kSignal && term->get_type() != IdbConnectType::kClock))
      continue;
    auto* net = design->get_net_list()->find_net(pin->get_net_name());
    if (!net || !net->has_special_def_section() || (!net->is_signal() && !net->is_clock()))
      continue;
    // An omitted USE defaults to SIGNAL but can still denote a physical supply.
    if (!net->has_explicit_non_pg_special_use()) {
      auto* rail = design->get_special_net_list()->find_net(net->get_net_name());
      if (rail && (rail->is_vdd() || rail->is_vss()))
        continue;
    }

    // Physical-only stripes and untyped supplies have no signal endpoint.
    const auto& endpoints = net->get_instance_pin_list()->get_pin_list();
    if (std::any_of(endpoints.begin(), endpoints.end(), [](IdbPin* endpoint) {
          auto* terminal = endpoint->get_term();
          return terminal && !terminal->is_power() && !terminal->is_ground();
        })) {
      design->connectPinToNet(pin, net);
    }
  }
  design->canonicalizeNetNames();
}

}  // namespace

constexpr auto kParseProgressInterval = 100000;

DefRead::DefRead(IdbDefService* def_service)
{
  _def_service = def_service;
  _cur_cell_master = nullptr;
}

DefRead::~DefRead()
{
}

bool DefRead::check_type(defrCallbackType_e type)
{
  if (type >= 0 && type <= defrDesignEndCbkType) {
    return true;
  } else {
    ECCLOG.warn(ecc::Loc::current(), "Error defrCallbackType_e = ", type);
    return false;
  }
}

void DefRead::parserErrorCallback(defiUserData data, const char* message)
{
  auto* def_reader = static_cast<DefRead*>(data);
  if (def_reader != nullptr) {
    def_reader->recordError("parser", message, kDbFail, defrLongLineNumber());
  }
}

int32_t DefRead::recordCallbackResult(std::string_view stage, int32_t status)
{
  if (status != kDbSuccess) {
    recordError(stage, "DEF callback returned a failure status.", status, defrLongLineNumber());
  }

  return status;
}

void DefRead::resetError(const char* file)
{
  _last_error.reset();
  reset_special_paths();
  _seen_def_nets.clear();
  _file_path = file;
}

void DefRead::recordError(std::string_view stage, const char* message, int32_t status, int64_t line_number)
{
  if (_last_error) {
    return;
  }

  _last_error = DefReadError{_file_path, line_number, std::string(stage), message == nullptr ? "Unknown DEF read error." : message, status};
}

void DefRead::logError() const
{
  if (const auto* error = get_last_error()) {
    ECCLOG.warn(ecc::Loc::current(), "DEF read failed: file=", error->file_path, ", line=", error->line_number, ", stage=", error->stage,
                ", status=", error->status, ", message=", error->message);
  }
}

bool DefRead::createDb(const char* file)
{
  if (std::string_view(file).find(".gz") != std::string_view::npos) {
    return createDbGzip(file);
  } else {
    resetError(file);
    FILE* f = fopen(file, "r");

    if (f == NULL) {
      recordError("file", "Open DEF file failed.", kDbFail, 0);
      logError();
      return false;
    }

    defrInit();
    defrReset();

    defrInitSession();
    defrSetContextLogFunction(parserErrorCallback);
    defrSetVersionStrCbk(versionCallback);
    defrSetDesignCbk(designCallback);
    defrSetBusBitCbk(busBitCharsCallBack);
    //   defrSetPropCbk(propCallback);
    //   defrSetPropDefEndCbk(propEndCallback);
    //   defrSetPropDefStartCbk(propStartCallback);
    //  defrSetBlockageStartCbk(blockageBeginCallback);
    defrSetBlockageCbk(blockageCallback);
    //  defrSetBlockageEndCbk(blockageEndCallback);
    defrSetComponentCbk(componentsCallback);
    defrSetComponentStartCbk(componentNumberCallback);
    defrSetComponentEndCbk(componentEndCallback);
    //   defrSetComponentMaskShiftLayerCbk(componentMaskShiftCallback);
    //   defrSetExtensionCbk(extensionCallback);
    defrSetFillStartCbk(fillsCallback);
    defrSetFillCbk(fillCallback);
    defrSetGcellGridCbk(gcellGridCallback);
    _pending_group_members.clear();
    defrSetGroupCbk(groupCallback);
    defrSetGroupMemberCbk(groupMemberCallback);
    defrSetGroupNameCbk(groupNameCallback);
    //   defrSetHistoryCbk(historyCallback);
    defrSetNetStartCbk(netBeginCallback);
    defrSetNetCbk(netCallback);
    defrSetNetEndCbk(netEndCallback);
    defrSetNonDefaultCbk(nonDefaultRuleCallback);
    defrSetPinCbk(pinCallback);
    defrSetPinEndCbk(pinsEndCallback);
    defrSetStartPinsCbk(pinsBeginCallback);
    //   defrSetPinPropCbk(pinPropCallback);
    defrSetRegionCbk(regionCallback);
    defrSetRowCbk(rowCallback);
    //   defrSetScanchainsStartCbk(scanchainsCallback);
    defrSetSlotCbk(slotsCallback);
    defrSetSNetStartCbk(specialNetBeginCallback);
    defrSetSNetCbk(specialNetCallback);
    defrSetSNetPartialPathCbk(specialNetPathCallback);
    defrSetSNetWireCbk(specialNetPathCallback);
    defrSetSNetEndCbk(specialNetEndCallback);
    // defrSetStartPinsCbk(pinsStartCallback);
    //   defrSetStylesStartCbk(stylesCallback);
    //   defrSetTechnologyCbk(technologyCallback);
    defrSetUnitsCbk(unitsCallback);
    defrSetViaCbk(viaCallback);
    defrSetViaStartCbk(viaBeginCallback);

    defrSetAddPathToNet();
    defrSetDieAreaCbk(dieAreaCallback);
    defrSetTrackCbk(trackGridCallback);
    // void* userData = (void*) 0x01020304;

    int res = defrRead(f, file, (defiUserData) this, /* case sensitive */ 1);
    decltype(_seen_def_nets){}.swap(_seen_def_nets);
    if (res != 0 && get_last_error() == nullptr) {
      recordError("parser", "DEF parser returned a failure status.", res, defrLongLineNumber());
    }

    (void) defrUnsetCallbacks();

    // Unset all the callbacks
    defrUnsetArrayNameCbk();
    defrUnsetAssertionCbk();
    defrUnsetAssertionsStartCbk();
    defrUnsetAssertionsEndCbk();
    defrUnsetBlockageCbk();
    defrUnsetBlockageStartCbk();
    defrUnsetBlockageEndCbk();
    defrUnsetBusBitCbk();
    defrUnsetCannotOccupyCbk();
    defrUnsetCanplaceCbk();
    defrUnsetCaseSensitiveCbk();
    defrUnsetComponentCbk();
    defrUnsetComponentExtCbk();
    defrUnsetComponentStartCbk();
    defrUnsetComponentEndCbk();
    defrUnsetConstraintCbk();
    defrUnsetConstraintsStartCbk();
    defrUnsetConstraintsEndCbk();
    defrUnsetDefaultCapCbk();
    defrUnsetDesignCbk();
    defrUnsetDesignEndCbk();
    defrUnsetDieAreaCbk();
    defrUnsetDividerCbk();
    defrUnsetExtensionCbk();
    defrUnsetFillCbk();
    defrUnsetFillStartCbk();
    defrUnsetFillEndCbk();
    defrUnsetFPCCbk();
    defrUnsetFPCStartCbk();
    defrUnsetFPCEndCbk();
    defrUnsetFloorPlanNameCbk();
    defrUnsetGcellGridCbk();
    defrUnsetGroupCbk();
    defrUnsetGroupExtCbk();
    defrUnsetGroupMemberCbk();
    defrUnsetComponentMaskShiftLayerCbk();
    defrUnsetGroupNameCbk();
    defrUnsetGroupsStartCbk();
    defrUnsetGroupsEndCbk();
    defrUnsetHistoryCbk();
    defrUnsetIOTimingCbk();
    defrUnsetIOTimingsStartCbk();
    defrUnsetIOTimingsEndCbk();
    defrUnsetIOTimingsExtCbk();
    defrUnsetNetCbk();
    defrUnsetNetNameCbk();
    defrUnsetNetNonDefaultRuleCbk();
    defrUnsetNetConnectionExtCbk();
    defrUnsetNetExtCbk();
    defrUnsetNetPartialPathCbk();
    defrUnsetNetSubnetNameCbk();
    defrUnsetNetStartCbk();
    defrUnsetNetEndCbk();
    defrUnsetNonDefaultCbk();
    defrUnsetNonDefaultStartCbk();
    defrUnsetNonDefaultEndCbk();
    defrUnsetPartitionCbk();
    defrUnsetPartitionsExtCbk();
    defrUnsetPartitionsStartCbk();
    defrUnsetPartitionsEndCbk();
    defrUnsetPathCbk();
    defrUnsetPinCapCbk();
    defrUnsetPinCbk();
    defrUnsetPinEndCbk();
    defrUnsetPinExtCbk();
    defrUnsetPinPropCbk();
    defrUnsetPinPropStartCbk();
    defrUnsetPinPropEndCbk();
    defrUnsetPropCbk();
    defrUnsetPropDefEndCbk();
    defrUnsetPropDefStartCbk();
    defrUnsetRegionCbk();
    defrUnsetRegionStartCbk();
    defrUnsetRegionEndCbk();
    defrUnsetRowCbk();
    defrUnsetScanChainExtCbk();
    defrUnsetScanchainCbk();
    defrUnsetScanchainsStartCbk();
    defrUnsetScanchainsEndCbk();
    defrUnsetSiteCbk();
    defrUnsetSlotCbk();
    defrUnsetSlotStartCbk();
    defrUnsetSlotEndCbk();
    defrUnsetSNetWireCbk();
    defrUnsetSNetCbk();
    defrUnsetSNetStartCbk();
    defrUnsetSNetEndCbk();
    defrUnsetSNetPartialPathCbk();
    defrUnsetStartPinsCbk();
    defrUnsetStylesCbk();
    defrUnsetStylesStartCbk();
    defrUnsetStylesEndCbk();
    defrUnsetTechnologyCbk();
    defrUnsetTimingDisableCbk();
    defrUnsetTimingDisablesStartCbk();
    defrUnsetTimingDisablesEndCbk();
    defrUnsetTrackCbk();
    defrUnsetUnitsCbk();
    defrUnsetVersionCbk();
    defrUnsetVersionStrCbk();
    defrUnsetViaCbk();
    defrUnsetViaExtCbk();
    defrUnsetViaStartCbk();
    defrUnsetViaEndCbk();
    defrSetContextLogFunction(nullptr);

    defrClear();

    fclose(f);
    reset_special_paths();
#ifdef __GLIBC__
    ::malloc_trim(0);
#endif

    if (res != 0 || get_last_error() != nullptr) {
      logError();
      return false;
    }

    finalizeDefNets(_def_service->get_design());
    return true;
  }
}

bool DefRead::createDbGzip(const char* gzip_file)
{
  resetError(gzip_file);
  defGZFile f = defrGZipOpen(gzip_file, "r");

  if (f == NULL) {
    recordError("file", "Open gzip DEF file failed.", kDbFail, 0);
    logError();
    return false;
  }

  defrInit();
  defrReset();

  defrInitSession();
  defrSetContextLogFunction(parserErrorCallback);
  defrSetGZipReadFunction();
  defrSetVersionStrCbk(versionCallback);
  defrSetDesignCbk(designCallback);
  defrSetBusBitCbk(busBitCharsCallBack);
  //   defrSetPropCbk(propCallback);
  //   defrSetPropDefEndCbk(propEndCallback);
  //   defrSetPropDefStartCbk(propStartCallback);
  //  defrSetBlockageStartCbk(blockageBeginCallback);
  defrSetBlockageCbk(blockageCallback);
  //  defrSetBlockageEndCbk(blockageEndCallback);
  defrSetComponentCbk(componentsCallback);
  defrSetComponentStartCbk(componentNumberCallback);
  defrSetComponentEndCbk(componentEndCallback);
  //   defrSetComponentMaskShiftLayerCbk(componentMaskShiftCallback);
  //   defrSetExtensionCbk(extensionCallback);
  defrSetFillStartCbk(fillsCallback);
  defrSetFillCbk(fillCallback);
  defrSetGcellGridCbk(gcellGridCallback);
  _pending_group_members.clear();
  defrSetGroupCbk(groupCallback);
  defrSetGroupMemberCbk(groupMemberCallback);
  defrSetGroupNameCbk(groupNameCallback);
  //   defrSetHistoryCbk(historyCallback);
  defrSetNetStartCbk(netBeginCallback);
  defrSetNetCbk(netCallback);
  defrSetNetEndCbk(netEndCallback);
  defrSetNonDefaultCbk(nonDefaultRuleCallback);
  defrSetPinCbk(pinCallback);
  defrSetPinEndCbk(pinsEndCallback);
  defrSetStartPinsCbk(pinsBeginCallback);
  //   defrSetPinPropCbk(pinPropCallback);
  defrSetRegionCbk(regionCallback);
  defrSetRowCbk(rowCallback);
  //   defrSetScanchainsStartCbk(scanchainsCallback);
  defrSetSlotCbk(slotsCallback);
  defrSetSNetStartCbk(specialNetBeginCallback);
  defrSetSNetCbk(specialNetCallback);
  defrSetSNetPartialPathCbk(specialNetPathCallback);
  defrSetSNetWireCbk(specialNetPathCallback);
  defrSetSNetEndCbk(specialNetEndCallback);
  // defrSetStartPinsCbk(pinsStartCallback);
  //   defrSetStylesStartCbk(stylesCallback);
  //   defrSetTechnologyCbk(technologyCallback);
  defrSetUnitsCbk(unitsCallback);
  defrSetViaCbk(viaCallback);
  defrSetViaStartCbk(viaBeginCallback);

  defrSetAddPathToNet();
  defrSetDieAreaCbk(dieAreaCallback);
  defrSetTrackCbk(trackGridCallback);
  // void* userData = (void*) 0x01020304;

  int res = defrReadGZip(f, gzip_file, (defiUserData) this);
  decltype(_seen_def_nets){}.swap(_seen_def_nets);
  if (res != 0 && get_last_error() == nullptr) {
    recordError("parser", "DEF parser returned a failure status.", res, defrLongLineNumber());
  }

  (void) defrUnsetCallbacks();

  // Unset all the callbacks
  defrUnsetArrayNameCbk();
  defrUnsetAssertionCbk();
  defrUnsetAssertionsStartCbk();
  defrUnsetAssertionsEndCbk();
  defrUnsetBlockageCbk();
  defrUnsetBlockageStartCbk();
  defrUnsetBlockageEndCbk();
  defrUnsetBusBitCbk();
  defrUnsetCannotOccupyCbk();
  defrUnsetCanplaceCbk();
  defrUnsetCaseSensitiveCbk();
  defrUnsetComponentCbk();
  defrUnsetComponentExtCbk();
  defrUnsetComponentStartCbk();
  defrUnsetComponentEndCbk();
  defrUnsetConstraintCbk();
  defrUnsetConstraintsStartCbk();
  defrUnsetConstraintsEndCbk();
  defrUnsetDefaultCapCbk();
  defrUnsetDesignCbk();
  defrUnsetDesignEndCbk();
  defrUnsetDieAreaCbk();
  defrUnsetDividerCbk();
  defrUnsetExtensionCbk();
  defrUnsetFillCbk();
  defrUnsetFillStartCbk();
  defrUnsetFillEndCbk();
  defrUnsetFPCCbk();
  defrUnsetFPCStartCbk();
  defrUnsetFPCEndCbk();
  defrUnsetFloorPlanNameCbk();
  defrUnsetGcellGridCbk();
  defrUnsetGroupCbk();
  defrUnsetGroupExtCbk();
  defrUnsetGroupMemberCbk();
  defrUnsetComponentMaskShiftLayerCbk();
  defrUnsetGroupNameCbk();
  defrUnsetGroupsStartCbk();
  defrUnsetGroupsEndCbk();
  defrUnsetHistoryCbk();
  defrUnsetIOTimingCbk();
  defrUnsetIOTimingsStartCbk();
  defrUnsetIOTimingsEndCbk();
  defrUnsetIOTimingsExtCbk();
  defrUnsetNetCbk();
  defrUnsetNetNameCbk();
  defrUnsetNetNonDefaultRuleCbk();
  defrUnsetNetConnectionExtCbk();
  defrUnsetNetExtCbk();
  defrUnsetNetPartialPathCbk();
  defrUnsetNetSubnetNameCbk();
  defrUnsetNetStartCbk();
  defrUnsetNetEndCbk();
  defrUnsetNonDefaultCbk();
  defrUnsetNonDefaultStartCbk();
  defrUnsetNonDefaultEndCbk();
  defrUnsetPartitionCbk();
  defrUnsetPartitionsExtCbk();
  defrUnsetPartitionsStartCbk();
  defrUnsetPartitionsEndCbk();
  defrUnsetPathCbk();
  defrUnsetPinCapCbk();
  defrUnsetPinCbk();
  defrUnsetPinEndCbk();
  defrUnsetPinExtCbk();
  defrUnsetPinPropCbk();
  defrUnsetPinPropStartCbk();
  defrUnsetPinPropEndCbk();
  defrUnsetPropCbk();
  defrUnsetPropDefEndCbk();
  defrUnsetPropDefStartCbk();
  defrUnsetRegionCbk();
  defrUnsetRegionStartCbk();
  defrUnsetRegionEndCbk();
  defrUnsetRowCbk();
  defrUnsetScanChainExtCbk();
  defrUnsetScanchainCbk();
  defrUnsetScanchainsStartCbk();
  defrUnsetScanchainsEndCbk();
  defrUnsetSiteCbk();
  defrUnsetSlotCbk();
  defrUnsetSlotStartCbk();
  defrUnsetSlotEndCbk();
  defrUnsetSNetWireCbk();
  defrUnsetSNetCbk();
  defrUnsetSNetStartCbk();
  defrUnsetSNetEndCbk();
  defrUnsetSNetPartialPathCbk();
  defrUnsetStartPinsCbk();
  defrUnsetStylesCbk();
  defrUnsetStylesStartCbk();
  defrUnsetStylesEndCbk();
  defrUnsetTechnologyCbk();
  defrUnsetTimingDisableCbk();
  defrUnsetTimingDisablesStartCbk();
  defrUnsetTimingDisablesEndCbk();
  defrUnsetTrackCbk();
  defrUnsetUnitsCbk();
  defrUnsetVersionCbk();
  defrUnsetVersionStrCbk();
  defrUnsetViaCbk();
  defrUnsetViaExtCbk();
  defrUnsetViaStartCbk();
  defrUnsetViaEndCbk();
  defrSetContextLogFunction(nullptr);

  defrClear();

  defrGZipClose(f);
  reset_special_paths();
#ifdef __GLIBC__
  ::malloc_trim(0);
#endif

  if (res != 0 || get_last_error() != nullptr) {
    logError();
    return false;
  }

  finalizeDefNets(_def_service->get_design());
  return true;
}

bool DefRead::createFloorplanDb(const char* file)
{
  return createDb(file);

  FILE* f = fopen(file, "r");
  if (f == NULL) {
    ECCLOG.warn(ecc::Loc::current(), "Open def file failed...");
    return false;
  }

  defrInit();
  defrReset();

  defrInitSession();
  defrSetVersionStrCbk(versionCallback);
  defrSetDesignCbk(designCallback);
  //   defrSetPropCbk(propCallback);
  //   defrSetPropDefEndCbk(propEndCallback);
  //   defrSetPropDefStartCbk(propStartCallback);
  //  defrSetBlockageStartCbk(blockageBeginCallback);
  defrSetBlockageCbk(blockageCallback);
  //  defrSetBlockageEndCbk(blockageEndCallback);
  defrSetComponentCbk(componentsCallback);
  defrSetComponentStartCbk(componentNumberCallback);
  defrSetComponentEndCbk(componentEndCallback);
  //   defrSetComponentMaskShiftLayerCbk(componentMaskShiftCallback);
  //   defrSetExtensionCbk(extensionCallback);
  defrSetFillStartCbk(fillsCallback);
  defrSetFillCbk(fillCallback);
  defrSetGcellGridCbk(gcellGridCallback);
  defrSetGroupCbk(groupCallback);
  defrSetGroupNameCbk(groupNameCallback);
  //   defrSetHistoryCbk(historyCallback);
  defrSetNetStartCbk(netBeginCallback);
  defrSetNetCbk(netCallback);
  defrSetNetEndCbk(netEndCallback);
  defrSetNonDefaultCbk(nonDefaultRuleCallback);
  defrSetPinCbk(pinCallback);
  defrSetPinEndCbk(pinsEndCallback);
  defrSetStartPinsCbk(pinsBeginCallback);
  //   defrSetPinPropCbk(pinPropCallback);
  defrSetRegionCbk(regionCallback);
  defrSetRowCbk(rowCallback);
  //   defrSetScanchainsStartCbk(scanchainsCallback);
  defrSetSlotCbk(slotsCallback);
  defrSetSNetStartCbk(specialNetBeginCallback);
  defrSetSNetCbk(specialNetCallback);
  defrSetSNetEndCbk(specialNetEndCallback);
  // defrSetStartPinsCbk(pinsStartCallback);
  //   defrSetStylesStartCbk(stylesCallback);
  //   defrSetTechnologyCbk(technologyCallback);
  defrSetUnitsCbk(unitsCallback);
  defrSetViaCbk(viaCallback);
  defrSetViaStartCbk(viaBeginCallback);

  defrSetAddPathToNet();
  defrSetDieAreaCbk(dieAreaCallback);
  defrSetTrackCbk(trackGridCallback);
  // void* userData = (void*) 0x01020304;
  int res = defrRead(f, file, (defiUserData) this, /* case sensitive */ 1);
  if (res != 0) {
    return false;
  }

  (void) defrUnsetCallbacks();

  // Unset all the callbacks
  defrUnsetArrayNameCbk();
  defrUnsetAssertionCbk();
  defrUnsetAssertionsStartCbk();
  defrUnsetAssertionsEndCbk();
  defrUnsetBlockageCbk();
  defrUnsetBlockageStartCbk();
  defrUnsetBlockageEndCbk();
  defrUnsetBusBitCbk();
  defrUnsetCannotOccupyCbk();
  defrUnsetCanplaceCbk();
  defrUnsetCaseSensitiveCbk();
  defrUnsetComponentCbk();
  defrUnsetComponentExtCbk();
  defrUnsetComponentStartCbk();
  defrUnsetComponentEndCbk();
  defrUnsetConstraintCbk();
  defrUnsetConstraintsStartCbk();
  defrUnsetConstraintsEndCbk();
  defrUnsetDefaultCapCbk();
  defrUnsetDesignCbk();
  defrUnsetDesignEndCbk();
  defrUnsetDieAreaCbk();
  defrUnsetDividerCbk();
  defrUnsetExtensionCbk();
  defrUnsetFillCbk();
  defrUnsetFillStartCbk();
  defrUnsetFillEndCbk();
  defrUnsetFPCCbk();
  defrUnsetFPCStartCbk();
  defrUnsetFPCEndCbk();
  defrUnsetFloorPlanNameCbk();
  defrUnsetGcellGridCbk();
  defrUnsetGroupCbk();
  defrUnsetGroupExtCbk();
  defrUnsetGroupMemberCbk();
  defrUnsetComponentMaskShiftLayerCbk();
  defrUnsetGroupNameCbk();
  defrUnsetGroupsStartCbk();
  defrUnsetGroupsEndCbk();
  defrUnsetHistoryCbk();
  defrUnsetIOTimingCbk();
  defrUnsetIOTimingsStartCbk();
  defrUnsetIOTimingsEndCbk();
  defrUnsetIOTimingsExtCbk();
  defrUnsetNetCbk();
  defrUnsetNetNameCbk();
  defrUnsetNetNonDefaultRuleCbk();
  defrUnsetNetConnectionExtCbk();
  defrUnsetNetExtCbk();
  defrUnsetNetPartialPathCbk();
  defrUnsetNetSubnetNameCbk();
  defrUnsetNetStartCbk();
  defrUnsetNetEndCbk();
  defrUnsetNonDefaultCbk();
  defrUnsetNonDefaultStartCbk();
  defrUnsetNonDefaultEndCbk();
  defrUnsetPartitionCbk();
  defrUnsetPartitionsExtCbk();
  defrUnsetPartitionsStartCbk();
  defrUnsetPartitionsEndCbk();
  defrUnsetPathCbk();
  defrUnsetPinCapCbk();
  defrUnsetPinCbk();
  defrUnsetPinEndCbk();
  defrUnsetPinExtCbk();
  defrUnsetPinPropCbk();
  defrUnsetPinPropStartCbk();
  defrUnsetPinPropEndCbk();
  defrUnsetPropCbk();
  defrUnsetPropDefEndCbk();
  defrUnsetPropDefStartCbk();
  defrUnsetRegionCbk();
  defrUnsetRegionStartCbk();
  defrUnsetRegionEndCbk();
  defrUnsetRowCbk();
  defrUnsetScanChainExtCbk();
  defrUnsetScanchainCbk();
  defrUnsetScanchainsStartCbk();
  defrUnsetScanchainsEndCbk();
  defrUnsetSiteCbk();
  defrUnsetSlotCbk();
  defrUnsetSlotStartCbk();
  defrUnsetSlotEndCbk();
  defrUnsetSNetWireCbk();
  defrUnsetSNetCbk();
  defrUnsetSNetStartCbk();
  defrUnsetSNetEndCbk();
  defrUnsetSNetPartialPathCbk();
  defrUnsetStartPinsCbk();
  defrUnsetStylesCbk();
  defrUnsetStylesStartCbk();
  defrUnsetStylesEndCbk();
  defrUnsetTechnologyCbk();
  defrUnsetTimingDisableCbk();
  defrUnsetTimingDisablesStartCbk();
  defrUnsetTimingDisablesEndCbk();
  defrUnsetTrackCbk();
  defrUnsetUnitsCbk();
  defrUnsetVersionCbk();
  defrUnsetVersionStrCbk();
  defrUnsetViaCbk();
  defrUnsetViaExtCbk();
  defrUnsetViaStartCbk();
  defrUnsetViaEndCbk();

  defrClear();

  fclose(f);

  return true;
}

int32_t DefRead::versionCallback(defrCallbackType_e type, const char* version, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Version] ...");
    return kDbFail;
  }

  def_reader->parse_version(version);

  return kDbSuccess;
}

int32_t DefRead::parse_version(const char* version)
{
  IdbDesign* design = _def_service->get_design();
  design->set_version(version);

  return kDbSuccess;
}

int32_t DefRead::designCallback(defrCallbackType_e type, const char* name, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Design name] ...");
    return kDbFail;
  }

  def_reader->parse_design(name);

  return kDbSuccess;
}

int32_t DefRead::parse_design(const char* name)
{
  IdbDesign* design = _def_service->get_design();
  design->set_design_name(name);

  return kDbSuccess;
}

int32_t DefRead::unitsCallback(defrCallbackType_e type, double d, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Units] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("units", def_reader->parse_units(d));
}

int32_t DefRead::parse_units(double microns)
{
  IdbDesign* design = _def_service->get_design();
  IdbLayout* layout = _def_service->get_layout();

  uint32_t lef_microns = layout->get_units()->get_micron_dbu();
  if (microns != lef_microns) {
    ECCLOG.warn(ecc::Loc::current(), "Warning : Def DBU dismatch LEF DBU");
    //   return kDbFail;
  }

  IdbUnits* units = design->get_units();
  units->set_microns_dbu(microns);

  return kDbSuccess;
}

int32_t DefRead::dieAreaCallback(defrCallbackType_e type, defiBox* def_box, defiUserData data)
{
  if (def_box == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Die Area is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Die Area] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("die area", def_reader->parse_die(def_box));
}

int32_t DefRead::parse_die(defiBox* def_box)
{
  if (def_box == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Parse die error...");

    return kDbFail;
  }

  // IdbDesign* design = _def_service->get_design();
  IdbLayout* layout = _def_service->get_layout();
  IdbDie* die = layout->get_die();
  defiPoints points = def_box->getPoint();
  for (int i = 0; i < points.numPoints; ++i) {
    die->add_point(points.x[i], points.y[i]);
  }

  die->set_bounding_box();

  return kDbSuccess;
}

int32_t DefRead::trackGridCallback(defrCallbackType_e type, defiTrack* def_track, defiUserData data)
{
  if (def_track == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Track Grid is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Track Grid] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("track grid", def_reader->parse_track_grid(def_track));
}

int32_t DefRead::parse_track_grid(defiTrack* def_track)
{
  if (def_track == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Track Grid is nullPtr...");
    return kDbFail;
  }

  // IdbDesign* design = _def_service->get_design(); // Def
  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbTrackGridList* track_grid_list = layout->get_track_grid_list();
  IdbTrackGrid* track_grid = track_grid_list->add_track_grid(nullptr);
  IdbTrack* track = track_grid->get_track();

  IdbTrackDirection direction = def_track->macro()[0] == 'X' ? IdbTrackDirection::kDirectionX : IdbTrackDirection::kDirectionY;
  track->set_direction(direction);
  track->set_start(def_track->x());
  track->set_pitch(def_track->xStep());
  // <<---tbd--->>
  // db_track->set_width();
  // db_track->set_layer();
  track_grid->set_track_number(def_track->xNum());
  // <<---tbd--->>
  IdbLayers* layers = layout->get_layers();
  for (int i = 0; i < def_track->numLayers(); ++i) {
    const char* layer_name = def_track->layer(i);
    IdbLayer* layer = layers->find_layer(layer_name);
    if (layer != nullptr) {
      track_grid->add_layer_list(layer);
      if (layer->is_routing()) {
        IdbLayerRouting* routing_layer = dynamic_cast<IdbLayerRouting*>(layer);
        routing_layer->add_track_grid(track_grid);
      }
    } else {
      ECCLOG.warn(ecc::Loc::current(), "Track Grid Error : no layer exist...");
    }
  }

  return kDbSuccess;
}

int32_t DefRead::rowCallback(defrCallbackType_e type, defiRow* def_row, defiUserData data)
{
  if (def_row == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Row is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Row] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("row", def_reader->parse_row(def_row));
}

int32_t DefRead::parse_row(defiRow* def_row)
{
  if (def_row == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Row is nullPtr...");
    return kDbFail;
  }

  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbRows* rows = layout->get_rows();
  IdbRow* row = rows->add_row_list(nullptr);

  row->set_name(def_row->name());
  row->set_original_coordinate(def_row->x(), def_row->y());

  IdbSites* sites = layout->get_sites();
  IdbSite* lef_site = sites->add_site_list(def_row->macro());
  IdbSite* row_site = lef_site->clone();
  row_site->set_orient_by_enum(def_row->orient());
  row->set_site(row_site);
  row->set_orient(row_site->get_orient());

  if (def_row->hasDo()) {
    row->set_row_num_x(def_row->xNum());
    row->set_row_num_y(def_row->yNum());
    if (def_row->hasDoStep()) {
      row->set_step_x(def_row->xStep());
      row->set_step_y(def_row->yStep());
    }
  }

  row->set_bounding_box();

  // ECCLOG.info(ecc::Loc::current(), "Parse row success.");
  return kDbSuccess;
}

int32_t DefRead::componentNumberCallback(defrCallbackType_e type, int def_num, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Component] ...");
    return kDbFail;
  }

  def_reader->parse_component_number(def_num);
  def_reader->set_start_time(clock());

  return kDbSuccess;
}

int32_t DefRead::parse_component_number(int32_t def_component_num)
{
  IdbDesign* design = _def_service->get_design();  // Def
  IdbInstanceList* instance_list = design->get_instance_list();
  instance_list->init(def_component_num);

  return kDbSuccess;
}

int32_t DefRead::componentsCallback(defrCallbackType_e type, defiComponent* def_component, defiUserData data)
{
  if (def_component == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Component is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Component] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("component", def_reader->parse_component(def_component));
}

int32_t DefRead::parse_component(defiComponent* def_component)
{
  if (def_component == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Component is nullPtr...");
    return kDbFail;
  }

  IdbDesign* design = _def_service->get_design();  // Def
  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbLayers* layer_list = layout->get_layers();
  IdbRegionList* region_list = design->get_region_list();
  IdbCellMasterList* master_list = layout->get_cell_master_list();

  std::string inst_name = def_component->id();
  if (nullptr == _cur_cell_master || _cur_cell_master->get_name() != def_component->name()) {
    _cur_cell_master = master_list->find_cell_master(def_component->name());
  }
  if (_cur_cell_master == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "PDK master not found: input=", _file_path, ", instance=", inst_name,
                ", master=", def_component->name());
    return kDbFail;
  }

  std::string new_inst_name = inst_name;
  std::erase(new_inst_name, '\\');

  IdbInstance* instance = design->createInstance(new_inst_name, _cur_cell_master);
  if (instance == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Create Instance Error...");
    return kDbFail;
  }
  instance->set_status_by_def_enum(def_component->placementStatus());
  instance->set_orient_by_enum(def_component->placementOrient());
  // ECCLOG.info(ecc::Loc::current(), "def_component ", def_component, ", instance name ", instance->get_name(),
  //              ", placement orient ", def_component->placementOrient());
  if (def_component->hasSource()) {
    instance->set_type(def_component->source());
  }

  if (def_component->hasWeight()) {
    instance->set_weight(def_component->weight());
  }

  if (def_component->hasRegionName()) {
    IdbRegion* region = region_list->find_region(def_component->regionName());
    if (region != nullptr) {
      instance->set_region(region);
      region->add_instance(instance);
    }
  }

  if (def_component->hasHalo()) {
    IdbHalo* halo = instance->set_halo();
    halo->set_soft(def_component->hasHaloSoft());
    int32_t extend_left, extend_right, extend_top, extend_bottom;
    def_component->haloEdges(&extend_left, &extend_bottom, &extend_right, &extend_top);

    halo->set_extend_lef(extend_left);
    halo->set_extend_right(extend_right);
    halo->set_extend_bottom(extend_bottom);
    halo->set_extend_top(extend_top);
  }

  // Si2's hasRouteHalo() returns the distance itself, so it reports false
  // for the valid `ROUTEHALO 0 <min-layer> <max-layer>` form.  The grammar
  // requires both layer names when the clause is present; use those parser
  // fields as the presence signal instead.
  const char* route_halo_min_layer = def_component->minLayer();
  const char* route_halo_max_layer = def_component->maxLayer();
  if (route_halo_min_layer != nullptr && *route_halo_min_layer != '\0' && route_halo_max_layer != nullptr
      && *route_halo_max_layer != '\0') {
    IdbRouteHalo* route_halo = instance->set_route_halo();
    route_halo->set_route_distance(def_component->haloDist());
    route_halo->set_layer_bottom(layer_list->find_layer(route_halo_min_layer));
    route_halo->set_layer_top(layer_list->find_layer(route_halo_max_layer));
  }

  instance->set_coodinate(def_component->placementX(), def_component->placementY());

  const auto instance_num = design->get_instance_list()->get_num();
  if (instance_num > 0 && instance_num % kParseProgressInterval == 0) {
    ECCLOG.info(ecc::Loc::current(), "Parsed ", instance_num, " components.");
  }

  /// clear def_component
  def_component->clear();
  def_component->setPlacementLocation(0, 0, 0);

  return kDbSuccess;
}

int32_t DefRead::componentEndCallback(defrCallbackType_e type, void*, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Component] ...");
    return kDbFail;
  }

  def_reader->set_end_time(clock());

  return kDbSuccess;
}

int32_t DefRead::netBeginCallback(defrCallbackType_e type, int def_num, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Net] ...");
    return kDbFail;
  }

  def_reader->parse_net_number(def_num);
  def_reader->set_start_time(clock());

  return kDbSuccess;
}

int32_t DefRead::parse_net_number(int32_t def_net_num)
{
  IdbDesign* design = _def_service->get_design();  // Def
  IdbNetList* net_list = design->get_net_list();
  net_list->init(def_net_num);

  return kDbSuccess;
}

int32_t DefRead::checkDefNetName(const char* raw_name, NetSection section)
{
  if (raw_name == nullptr || *raw_name == '\0' || std::string_view(raw_name) == "MUSTJOIN") {
    return kDbSuccess;
  }

  // A net can span multiple sections. Keep its first spelling and location for the entire input.
  const int64_t line = defrLongLineNumber();
  const auto [it, inserted] = _seen_def_nets.try_emplace(unescapeDefName(raw_name), raw_name, section, line);
  const auto& first = it->second;
  if (inserted || first.raw_name == raw_name) {
    return kDbSuccess;
  }

  const auto sectionName = [](NetSection value) { return value == NetSection::kNets ? "NETS" : "SPECIALNETS"; };
  const std::string message = "DEF net collision for linked name '" + it->first + "', first '" + first.raw_name + "' ("
                              + sectionName(first.section) + " line " + std::to_string(first.line) + "), conflicting '" + raw_name
                              + "' (" + sectionName(section) + " line " + std::to_string(line) + ")";
  recordError("net", message.c_str(), kDbFail, line);
  return kDbFail;
}

int32_t DefRead::nonDefaultRuleCallback(defrCallbackType_e type, defiNonDefault* source, defiUserData data)
{
  auto* reader = static_cast<DefRead*>(data);
  if (!source || !reader->check_type(type)) {
    return kDbFail;
  }
  auto* design = reader->get_service()->get_design();
  IdbNonDefaultRule rule;
  rule.name = source->name();
  rule.hard_spacing = source->hasHardspacing();
  for (int i = 0; i < source->numLayers(); ++i) {
    auto& layer = rule.layers.emplace_back();
    layer.layer_name = source->layerName(i);
    layer.width = source->layerWidthVal(i);
    if (source->hasLayerDiagWidth(i)) {
      layer.diag_width = source->layerDiagWidthVal(i);
    }
    if (source->hasLayerSpacing(i)) {
      layer.spacing = source->layerSpacingVal(i);
    }
    if (source->hasLayerWireExt(i)) {
      // The DEF parser exposes both integer DBU and legacy fractional micron values.
      double value = source->layerWireExt(i);
      layer.wire_ext
          = value == source->layerWireExtVal(i) ? source->layerWireExtVal(i) : std::lround(value * design->get_units()->get_micron_dbu());
    }
  }
  for (int i = 0; i < source->numVias(); ++i) {
    rule.use_vias.emplace_back(source->viaName(i));
  }
  for (int i = 0; i < source->numViaRules(); ++i) {
    rule.use_via_rules.emplace_back(source->viaRuleName(i));
  }
  for (int i = 0; i < source->numMinCuts(); ++i) {
    rule.min_cuts.emplace_back(source->cutLayerName(i), source->numCuts(i));
  }
  design->get_non_default_rules()[rule.name] = std::move(rule);
  return kDbSuccess;
}

int32_t DefRead::netCallback(defrCallbackType_e type, defiNet* def_net, defiUserData data)
{
  if (def_net == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Net is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Net] ...");
    return kDbFail;
  }

  if (def_reader->checkDefNetName(def_net->name(), NetSection::kNets) != kDbSuccess) {
    return kDbFail;
  }
  return def_reader->recordCallbackResult("net", def_reader->parse_net(def_net));
}

int32_t DefRead::parse_net(defiNet* def_net)
{
  return parse_net(def_net, NetSection::kNets);
}

int32_t DefRead::parse_net(defiNet* def_net, NetSection section)
{
  if (def_net == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Net is nullPtr...");
    return kDbFail;
  }

  IdbDesign* design = _def_service->get_design();  // Def
  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbLayers* layer_list = layout->get_layers();

  IdbPins* io_pin_list = design->get_io_pin_list();
  IdbInstanceList* instance_list = design->get_instance_list();

  const char* raw_name = def_net->name() == nullptr ? "" : def_net->name();
  const auto new_net_name = unescapeDefName(raw_name);
  IdbNet* net = design->createOrFindNet(new_net_name);
  if (net == nullptr) {
    const std::string message = "Cannot create DEF net '" + std::string(raw_name) + "' with linked name '" + new_net_name + "'";
    recordError("net", message.c_str(), kDbFail, defrLongLineNumber());
    return kDbFail;
  }

  const bool special = section == NetSection::kSpecialNets;
  if (special) {
    net->set_has_special_def_section();
  } else {
    net->set_has_regular_def_section();
    if (def_net->hasNonDefaultRule()) {
      net->set_non_default_rule_name(def_net->nonDefaultRule());
    }
  }

  if (def_net->hasUse()) {
    net->set_connect_type(def_net->use());
  }

  if (def_net->hasSource()) {
    net->set_source_type(def_net->source());
  }

  if (def_net->hasWeight()) {
    net->set_weight(def_net->weight());
  }

  if (def_net->hasXTalk()) {
    net->set_xtalk(def_net->XTalk());
  }

  if (def_net->hasFrequency()) {
    net->set_frequency(def_net->frequency());
  }

  if (def_net->hasOriginal()) {
    net->set_original_net_name(def_net->original());
  }
  bool has_unmodeled_routing = (special && _special_has_unmodeled_routing) || def_net->numPaths() > 0 || def_net->isRouted() != 0 || def_net->isFixed() != 0 || def_net->isCover() != 0
                               || def_net->numShields() > 0 || def_net->numNoShields() > 0
                               || (!special && (def_net->numPolygons() > 0 || def_net->numRectangles() > 0 || def_net->numViaSpecs() > 0));
  // Standalone POLYGON is a SPECIALNETS production. Never drop the protection
  // for an unresolved layer or for unsupported standalone geometry in NETS.
  if (special) {
    for (int i = 0; i < def_net->numPolygons(); ++i) {
      has_unmodeled_routing |= !layer_list->find_layer(def_net->polygonName(i));
    }
  }
  std::vector<defiWire*> regular_wires;
  if (!special) {
    for (int i = 0; i < def_net->numWires(); ++i) {
      regular_wires.push_back(def_net->wire(i));
    }
    // Route SUBNET wires with the parent NET rule when no subnet rule is set.
    // Keep unresolvable paths protected when reading a DEF without a technology (e.g. a floorplan).
    for (int i = 0; i < def_net->numSubnets(); ++i) {
      auto* subnet = def_net->subnet(i);
      if (!subnet) {
        continue;
      }
      has_unmodeled_routing |= subnet->numPaths() > 0 || subnet->isRouted() || subnet->isFixed() || subnet->isCover();
      for (int j = 0; j < subnet->numWires(); ++j) {
        auto* wire = subnet->wire(j);
        bool resolved = wire->numPaths() > 0;
        for (int k = 0; resolved && k < wire->numPaths(); ++k) {
          auto* path = wire->path(k);
          path->initTraverse();
          resolved = path->next() == DEFIPATH_LAYER && layer_list->find_layer(path->getLayer());
          // A diagonal cannot be represented by an orthogonal metal rectangle.
          int prev_x = 0, prev_y = 0;
          bool have_point = false;
          for (int token = path->next(); resolved && token != DEFIPATH_DONE; token = path->next()) {
            int x, y, ext;
            if (token == DEFIPATH_POINT) {
              path->getPoint(&x, &y);
            } else if (token == DEFIPATH_FLUSHPOINT) {
              path->getFlushPoint(&x, &y, &ext);
            } else if (token == DEFIPATH_VIRTUALPOINT) {
              path->getVirtualPoint(&x, &y);
              have_point = false;
            } else {
              continue;
            }
            resolved = !have_point || prev_x == x || prev_y == y;
            prev_x = x;
            prev_y = y;
            have_point = true;
          }
        }
        if (resolved) {
          regular_wires.push_back(wire);
        } else {
          has_unmodeled_routing = true;
        }
      }
    }
  }
  if (has_unmodeled_routing) {
    net->set_has_unmodeled_def_routing(true);
  }

  int num_connections = def_net->numConnections();
  auto connectPin = [design, net, num_connections](IdbPin* pin) {
    if (num_connections < 2) {
      if (pin->get_net() == nullptr) {
        design->connectPinToNet(pin, net);
      }
    } else {
      design->connectPinToNet(pin, net);
    }
    // Logical PG ports may be listed only in NETS (as in native Innovus DEF).
    // Retain their association with the physical supply without requiring a
    // duplicate PIN connection or a SPECIAL marker in the exported netlist.
    if (pin->is_io_pin() && pin->get_net() == net && net->is_pdn() && (pin->get_term()->is_power() || pin->get_term()->is_ground())) {
      auto* special = design->get_special_net_list()->find_net(net->get_net_name());
      if (special != nullptr && special->get_connect_type() == net->get_connect_type()) {
        design->connectPinToSpecialNet(pin, special);
      }
    }
  };

  for (int i = 0; i < num_connections; i++) {
    std::string io_name = def_net->instance(i);
    std::erase(io_name, '\\');

    IdbPin* pin = nullptr;
    if (special && io_name == "*") {
      net->add_special_pin_pattern(def_net->pin(i));
    } else if (io_name.compare("PIN") == 0) {
      std::string pin_name = def_net->pin(i);
      std::erase(pin_name, '\\');
      pin = io_pin_list->find_pin(pin_name);
      if (pin == nullptr) {
        ECCLOG.warn(ecc::Loc::current(), "Can not find Pin in Pin list ... pin name = ", def_net->pin(i));
      } else {
        connectPin(pin);
      }
    } else {
      IdbInstance* instance = instance_list->find_instance(io_name);
      if (instance != nullptr) {
        std::string pin_name = def_net->pin(i);
        std::erase(pin_name, '\\');
        pin = instance->get_pin_by_term(pin_name);
        if (pin == nullptr) {
          ECCLOG.warn(ecc::Loc::current(), "Can not find Pin in Pin list ... pin name = ", def_net->pin(i));
        } else {
          connectPin(pin);
        }
      } else {
        ECCLOG.warn(ecc::Loc::current(), "Can not find instance in instance list ... instance name = ", io_name);
      }
    }
  }

  if (special) {
    return finish_special_paths(def_net, net->get_special_wire_list());
  }

  for (auto* def_wire : regular_wires) {
    IdbRegularWire* wire = net->get_wire_list()->add_wire(nullptr);
    wire->set_wire_state(def_wire->wireType());
    if (wire->get_wire_statement() == IdbWiringStatement::kShield) {
      wire->set_shield_name(def_wire->wireShieldNetName());
    }

    int32_t path_num = def_wire->numPaths();
    wire->init(path_num);
    for (int j = 0; j < path_num; ++j) {
      IdbRegularWireSegment* segment = wire->add_segment(nullptr);
      defiPath* def_path = def_wire->path(j);
      def_path->initTraverse();

      // A MASK is consumed by the next shape, potentially after a segment split.
      int32_t pending_mask = 0;
      IdbViaMask pending_via_mask;
      int32_t path_id = 0;
      while ((path_id = def_path->next()) != DEFIPATH_DONE) {
        const bool next_point = path_id == DEFIPATH_POINT || path_id == DEFIPATH_FLUSHPOINT || path_id == DEFIPATH_VIRTUALPOINT;
        const bool new_shape = (next_point || path_id == DEFIPATH_RECT) && segment->is_wire();
        const bool after_terminal
            = (segment->is_via() || segment->is_rect()) && (next_point || path_id == DEFIPATH_RECT || path_id == DEFIPATH_VIA);
        if ((new_shape || after_terminal) && segment->get_point_end()) {
          auto* previous = segment;
          auto* anchor = previous->get_point_end();
          auto* layer = previous->get_layer();
          // After an inline via the same path modifier applies on the opposite metal layer.
          for (auto* via : previous->get_via_list()) {
            auto* bottom = via->get_bottom_layer_shape().get_layer();
            auto* top = via->get_top_layer_shape().get_layer();
            if (bottom && top && (layer == bottom || layer == top)) {
              layer = layer == bottom ? top : bottom;
            }
          }
          segment = wire->add_segment(layer ? layer->get_name() : previous->get_layer_name());
          segment->set_layer(layer);
          segment->set_taper_rule_name(previous->get_taper_rule_name());
          segment->set_taper(previous->is_taper());
          if (auto ext = previous->get_point_ext(anchor)) {
            segment->add_flush_point(anchor->get_x(), anchor->get_y(), *ext);
          } else {
            segment->add_point(anchor->get_x(), anchor->get_y());
          }
        }
        if (next_point || path_id == DEFIPATH_RECT) {
          segment->set_mask(pending_mask);
          pending_mask = 0;
        }
        switch (path_id) {
          case DEFIPATH_LAYER: {
            segment->set_layer_name(def_path->getLayer());
            segment->set_layer(layer_list->find_layer(def_path->getLayer()));
            break;
          }
          case DEFIPATH_VIA: {
            segment->set_is_via(true);

            IdbVias* via_list_def = design->get_via_list();
            IdbVias* via_list_lef = layout->get_via_list();
            IdbVia* via = via_list_def->find_via(def_path->getVia());
            if (via == nullptr) {
              via = via_list_lef->find_via(def_path->getVia());
            }

            if (via == nullptr) {
              ECCLOG.warn(ecc::Loc::current(), "Error : can not find the via = ", def_path->getVia());
              break;
            }

            IdbCoordinate<int32_t>* coordinate = segment->get_point_end();
            IdbVia* via_new = segment->copy_via(via);
            if (via_new != nullptr) {
              via_new->set_coordinate(coordinate);
              via_new->set_mask(pending_via_mask);
              pending_via_mask = {};
            }

            break;
          }
          case DEFIPATH_VIAROTATION:
            if (!segment->get_via_list().empty()) {
              segment->get_via_list().back()->set_orient(
                  IdbEnum::GetInstance()->get_site_property()->get_orient_idb_value(def_path->getViaRotation()));
            }
            break;
          case DEFIPATH_WIDTH:
            break;
          case DEFIPATH_POINT: {
            int x;
            int y;
            def_path->getPoint(&x, &y);
            segment->add_point(x, y);
            break;
          }

          case DEFIPATH_FLUSHPOINT: {
            int x;
            int y;
            int ext;
            def_path->getFlushPoint(&x, &y, &ext);
            segment->add_flush_point(x, y, ext);

            break;
          }
          case DEFIPATH_VIRTUALPOINT: {
            int x, y;
            def_path->getVirtualPoint(&x, &y);
            segment->add_virtual_point(x, y);
            break;
          }
          case DEFIPATH_SHAPE:
            break;
          case DEFIPATH_STYLE:
            break;
          case DEFIPATH_TAPER:
            segment->set_taper();
            break;
          case DEFIPATH_TAPERRULE:
            segment->set_taper_rule_name(def_path->getTaperRule());
            break;
          case DEFIPATH_VIADATA:
            break;
          case DEFIPATH_RECT: {
            int ll_x;
            int ll_y;
            int ur_x;
            int ur_y;
            def_path->getViaRect(&ll_x, &ll_y, &ur_x, &ur_y);
            segment->set_is_rect(true);
            segment->set_delta_rect(ll_x, ll_y, ur_x, ur_y);
            break;
          }
          case DEFIPATH_MASK:
            pending_mask = def_path->getMask();
            break;
          case DEFIPATH_VIAMASK:
            pending_via_mask = {def_path->getViaTopMask(), def_path->getViaCutMask(), def_path->getViaBottomMask()};
            break;
          default:
            break;
        }
      }
    }
  }

  const auto net_num = design->get_net_list()->get_num();
  if (net_num > 0 && net_num % kParseProgressInterval == 0) {
    ECCLOG.info(ecc::Loc::current(), "Parsed ", net_num, " nets.");
  }

  //   ECCLOG.info(ecc::Loc::current(), "Parse net success, net name = ", net->get_net_name());

  return kDbSuccess;
}

int32_t DefRead::netEndCallback(defrCallbackType_e type, void*, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Net] ...");
    return kDbFail;
  }


  return kDbSuccess;
}

int32_t DefRead::specialNetBeginCallback(defrCallbackType_e type, int def_num, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Special Net Number] ...");
    return kDbFail;
  }

  ECCLOG.info(ecc::Loc::current(), "Begin parse Specialnet.");

  return kDbSuccess;
}

bool DefRead::append_simple_via(defiPath* path, IdbSpecialWire& wire)
{
  const char* layer_name = nullptr;
  const char* via_name = nullptr;
  auto shape = IdbWireShapeType::kNone;
  int32_t width = -1;
  int32_t style = -1;
  int32_t x = 0;
  int32_t y = 0;
  bool saw_point = false;

  path->initTraverse();
  for (auto token = path->next(); token != DEFIPATH_DONE; token = path->next()) {
    switch (token) {
      case DEFIPATH_LAYER:
        layer_name = path->getLayer();
        break;
      case DEFIPATH_WIDTH:
        width = path->getWidth();
        break;
      case DEFIPATH_SHAPE:
        shape = IdbEnum::GetInstance()->get_connect_property()->get_wire_shape(path->getShape());
        break;
      case DEFIPATH_STYLE:
        style = path->getStyle();
        break;
      case DEFIPATH_POINT:
        if (saw_point || via_name != nullptr) {
          return false;
        }
        path->getPoint(&x, &y);
        saw_point = true;
        break;
      case DEFIPATH_VIA:
        if (!saw_point || via_name != nullptr) {
          return false;
        }
        via_name = path->getVia();
        break;
      default:
        return false;
    }
  }
  if (layer_name == nullptr || via_name == nullptr) {
    return false;
  }

  auto* layout = _def_service->get_layout();
  auto* layer = layout->get_layers()->find_layer(layer_name);
  auto* via = _def_service->get_design()->get_via_list()->find_via(via_name);
  if (via == nullptr) {
    via = layout->get_via_list()->find_via(via_name);
  }
  if (via == nullptr || layer == nullptr) {
    return false;
  }
  wire.add_simple_via(via, layer, width, shape, style, x, y, wire.get_num() != 0);
  return true;
}

void DefRead::reset_special_paths()
{
  _special_path_wires.reset();
  _special_rects.reset();
  _continue_special_wire = false;
  _special_has_unmodeled_routing = false;
}

int32_t DefRead::specialNetPathCallback(defrCallbackType_e type, defiNet* def_net, defiUserData data)
{
  auto* reader = static_cast<DefRead*>(data);
  if (reader->parse_pdn_wire(def_net, &reader->_special_path_wires) != kDbSuccess) {
    return reader->recordCallbackResult("special net path", kDbFail);
  }
  // Si2 frees standalone shapes with the wire, except for a pre-5.4 SHIELD.
  if (type == defrSNetPartialPathCbkType || def_net->numWires() != 0) {
    auto* layers = reader->_def_service->get_layout()->get_layers();
    for (int i = 0; i < def_net->numPolygons(); ++i) {
      reader->_special_has_unmodeled_routing |= !layers->find_layer(def_net->polygonName(i));
    }
    if (reader->parse_pdn_rects(def_net, &reader->_special_rects) != kDbSuccess) {
      return reader->recordCallbackResult("special net shapes", kDbFail);
    }
  }
  reader->_continue_special_wire = type == defrSNetPartialPathCbkType && def_net->numWires() != 0;
  return kDbSuccess;
}

// USE can follow the routing. Attach both streamed and remaining shapes only
// after the final callback determines whether this is a supply or a signal.
int32_t DefRead::finish_special_paths(defiNet* def_net, IdbSpecialWireList* wire_list)
{
  if (parse_pdn_wire(def_net, &_special_path_wires) != kDbSuccess || parse_pdn_rects(def_net, &_special_rects) != kDbSuccess) {
    return kDbFail;
  }
  for (auto* paths : {&_special_path_wires, &_special_rects}) {
    for (auto*& wire : paths->get_wire_list()) {
      wire_list->add_wire(std::exchange(wire, nullptr));
    }
  }
  return kDbSuccess;
}

int32_t DefRead::specialNetCallback(defrCallbackType_e type, defiNet* def_net, defiUserData data)
{
  if (def_net == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Special Net is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Special Net] ...");
    return kDbFail;
  }

  if (def_reader->checkDefNetName(def_net->name(), NetSection::kSpecialNets) != kDbSuccess) {
    return kDbFail;
  }
  const auto status = def_reader->parse_special_net(def_net);
  def_reader->reset_special_paths();
  return def_reader->recordCallbackResult("special net", status);
}

int32_t DefRead::parse_special_net(defiNet* def_net)
{
  if (def_net == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Special Net is nullPtr...");
    return kDbFail;
  }

  if (def_net->hasUse()) {
    auto* enum_property = IdbEnum::GetInstance()->get_connect_property();
    if (enum_property->is_pdn(def_net->use())) {
      return parse_pdn(def_net);
    }

    if (enum_property->get_type(def_net->use()) == IdbConnectType::kNone) {
      return kDbSuccess;
    }
  }
  return parse_net(def_net, NetSection::kSpecialNets);
}

int32_t DefRead::parse_pdn(defiNet* def_net)
{
  IdbDesign* design = _def_service->get_design();  // Def
  // IdbLayout* layout = _def_service->get_layout();  // Lef
  // IdbLayers* layer_list = layout->get_layers();
  IdbPins* io_pin_list = design->get_io_pin_list();
  IdbInstanceList* instance_list = design->get_instance_list();

  IdbSpecialNet* net = design->createOrFindSpecialNet(def_net->name());

  if (net == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Create Net Error...");
    return kDbFail;
  }

  if (def_net->hasUse()) {
    net->set_connect_type(def_net->use());
  }

  if (def_net->hasSource()) {
    net->set_source_type(def_net->source());
  }

  if (def_net->hasWeight()) {
    net->set_weight(def_net->weight());
  }

  if (def_net->hasOriginal()) {
    net->set_original_net_name(def_net->original());
  }

  std::vector<IdbPin*> connected_pins;
  connected_pins.reserve(def_net->numConnections());
  for (int i = 0; i < def_net->numConnections(); i++) {
    string io_name = def_net->instance(i);
    std::erase(io_name, '\\');
    IdbPin* pin = nullptr;
    if (io_name.compare("*") == 0) {
      std::string pin_name = def_net->pin(i);
      std::erase(pin_name, '\\');
      net->add_pin_string(pin_name);
    } else if (io_name.compare("PIN") == 0) {
      std::string pin_name = def_net->pin(i);
      std::erase(pin_name, '\\');
      pin = io_pin_list->find_pin(pin_name);
      if (pin == nullptr) {
        ECCLOG.warn(ecc::Loc::current(), "Can not find Pin in Pin list ... pin name = ", def_net->pin(i));
      } else {
        connected_pins.emplace_back(pin);
      }
    } else {
      IdbInstance* instance = instance_list->find_instance(io_name);
      if (instance != nullptr) {
        std::string pin_name = def_net->pin(i);
        std::erase(pin_name, '\\');
        pin = instance->get_pin_by_term(pin_name);
        if (pin == nullptr) {
          ECCLOG.warn(ecc::Loc::current(), "Can not find Pin in Pin list ... pin name = ", def_net->pin(i));
        } else {
          connected_pins.emplace_back(pin);
        }
      } else {
        ECCLOG.warn(ecc::Loc::current(), "Can not find instance in instance list ... instance name = ", io_name);
      }
    }
  }

  if (!design->connectPinsToSpecialNet(connected_pins, net)) {
    ECCLOG.warn(ecc::Loc::current(), "Connect Special Net pins failed ... net name = ", def_net->name());
    return kDbFail;
  }

  if (net->has_wildcard_instance_pins() && std::getenv("IDB_MATERIALIZE_SPECIALNET_WILDCARD_PINS") != nullptr) {
    design->materializeSpecialNetWildcardPins(net);
  }

  IdbSpecialWireList* wire_list = net->get_wire_list();
  if (finish_special_paths(def_net, wire_list) != kDbSuccess) {
    return kDbFail;
  }

  const auto special_net_num = design->get_special_net_list()->get_num();
  if (special_net_num > 0 && special_net_num % kParseProgressInterval == 0) {
    ECCLOG.info(ecc::Loc::current(), "Parsed ", special_net_num, " special nets.");
  }

  return kDbSuccess;
}

int32_t DefRead::parse_pdn_wire(defiNet* def_net, IdbSpecialWireList* wire_list)
{
  IdbDesign* design = _def_service->get_design();  // Def
  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbLayers* layer_list = layout->get_layers();
  int32_t status = kDbSuccess;

  for (int i = 0; i < def_net->numWires(); ++i) {
    defiWire* def_wire = def_net->wire(i);
    const bool continuation = _continue_special_wire && i == 0 && wire_list->get_num() > 0;
    IdbSpecialWire* wire = continuation ? wire_list->get_wire_list().back() : wire_list->add_wire();
    wire->set_wire_state(def_wire->wireType());
    if (wire->get_wire_state() == IdbWiringStatement::kShield) {
      wire->set_shield_name(def_wire->wireShieldNetName());
    }

    int32_t path_num = def_wire->numPaths();
    wire->init(path_num);
    for (int j = 0; j < path_num; ++j) {
      defiPath* def_path = def_wire->path(j);
      if (append_simple_via(def_path, *wire)) {
        continue;
      }
      IdbSpecialWireSegment* segment = wire->add_segment(nullptr);
      def_path->initTraverse();

      // A MASK is consumed by the next shape, potentially after a segment split.
      int32_t pending_mask = 0;
      IdbViaMask pending_via_mask;
      int32_t path_id = 0;
      while ((path_id = def_path->next()) != DEFIPATH_DONE) {
        // A special segment has one terminal VIA and one anchored RECT. Start a NEW
        // path at the same point if more routing follows, so neither anchor moves.
        if ((segment->is_via() || segment->is_rect())
            && (path_id == DEFIPATH_POINT || path_id == DEFIPATH_FLUSHPOINT || path_id == DEFIPATH_VIA || path_id == DEFIPATH_RECT)) {
          segment->set_bounding_box();
          auto* previous = segment;
          auto* layer = previous->get_layer();
          if (auto* via = previous->get_via()) {
            auto* master = via->get_instance();
            auto* bottom = master->get_bottom_layer_shape()->get_layer();
            auto* top = master->get_top_layer_shape()->get_layer();
            layer = layer == bottom ? top : bottom;
          }
          segment = wire->add_segment();
          segment->set_layer(layer);
          segment->set_route_width(previous->get_route_width());
          segment->set_shape_type(previous->get_shape_type());
          segment->set_style(previous->get_style());
          auto* anchor = previous->get_point_list().back();
          if (auto ext = previous->get_point_ext(anchor)) {
            segment->add_flush_point(anchor->get_x(), anchor->get_y(), *ext);
          } else {
            segment->add_point(anchor->get_x(), anchor->get_y());
          }
        }
        if (path_id == DEFIPATH_POINT || path_id == DEFIPATH_FLUSHPOINT || path_id == DEFIPATH_RECT) {
          if (segment->get_point_num() > 0) {
            segment->set_mask(pending_mask, segment->get_point_num() - 1);
          }
          pending_mask = 0;
        }
        switch (path_id) {
          case DEFIPATH_LAYER: {
            segment->set_layer(layer_list->find_layer(def_path->getLayer()));
            break;
          }
          case DEFIPATH_VIA: {
            auto* via = design->get_via_list()->find_via(def_path->getVia());
            if (!via) {
              via = layout->get_via_list()->find_via(def_path->getVia());
            }
            if (!via || segment->get_point_list().empty()) {
              ECCLOG.warn(ecc::Loc::current(), "Cannot resolve SPECIALNETS path via ", def_path->getVia());
              status = kDbFail;
              break;
            }
            segment->set_is_via(true);
            auto* placed = segment->copy_via(via);
            placed->set_coordinate(segment->get_point_list().back());
            placed->set_mask(pending_via_mask);
            pending_via_mask = {};
            break;
          }
          case DEFIPATH_VIAROTATION:
            if (auto* via = segment->get_via()) {
              via->set_orient(IdbEnum::GetInstance()->get_site_property()->get_orient_idb_value(def_path->getViaRotation()));
            }
            break;
          case DEFIPATH_WIDTH: {
            segment->set_route_width(def_path->getWidth());
            break;
          }
          case DEFIPATH_POINT: {
            int32_t x;
            int32_t y;
            def_path->getPoint(&x, &y);
            segment->add_point(x, y);
            break;
          }

          case DEFIPATH_FLUSHPOINT: {
            int32_t x;
            int32_t y;
            int32_t ext;
            def_path->getFlushPoint(&x, &y, &ext);
            segment->add_flush_point(x, y, ext);
            break;
          }
          case DEFIPATH_SHAPE: {
            segment->set_shape_type(def_path->getShape());
            break;
          }
          case DEFIPATH_STYLE: {
            segment->set_style(def_path->getStyle());
            break;
          }
          case DEFIPATH_TAPERRULE:
            break;
          case DEFIPATH_VIADATA: {
            IdbViaArray array;
            def_path->getViaData(&array.num_x, &array.num_y, &array.step_x, &array.step_y);
            if (!segment->set_via_array(array)) {
              ECCLOG.warn(ecc::Loc::current(), "Invalid SPECIALNETS via array on ", def_net->name());
              return kDbFail;
            }
            break;
          }
          case DEFIPATH_RECT: {
            int32_t ll_x;
            int32_t ll_y;
            int32_t ur_x;
            int32_t ur_y;
            def_path->getViaRect(&ll_x, &ll_y, &ur_x, &ur_y);
            segment->set_is_rect(true);
            IdbCoordinate<int32_t>* point_end = segment->get_point(segment->get_point_num() - 1);
            if (point_end != nullptr) {
              /// path RECT coordinates are offsets from the preceding path point,
              /// while a special wire segment stores its rect in absolute coordinates
              segment->set_delta_rect(point_end->get_x() + ll_x, point_end->get_y() + ll_y, point_end->get_x() + ur_x,
                                      point_end->get_y() + ur_y);
            } else {
              segment->set_delta_rect(ll_x, ll_y, ur_x, ur_y);
            }
            break;
          }
          case DEFIPATH_VIRTUALPOINT:
            break;
          case DEFIPATH_MASK:
            pending_mask = def_path->getMask();
            break;
          case DEFIPATH_VIAMASK:
            pending_via_mask = {def_path->getViaTopMask(), def_path->getViaCutMask(), def_path->getViaBottomMask()};
            break;
          default:
            break;
        }
      }

      segment->set_bounding_box();
    }
  }
  return status;
}

int32_t DefRead::parse_pdn_rects(defiNet* def_net, IdbSpecialWireList* wire_list)
{
  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbLayers* layer_list = layout->get_layers();
  int32_t status = kDbSuccess;

  for (int i = 0; i < def_net->numRectangles(); ++i) {
    IdbSpecialWire* wire = wire_list->add_wire(nullptr);
    IdbSpecialWireSegment* segment = wire->add_segment(nullptr);
    wire->set_wire_state(def_net->rectRouteStatus(i));
    if (wire->get_wire_state() == IdbWiringStatement::kShield) {
      wire->set_shield_name(def_net->rectRouteStatusShieldName(i));
    }

    /// set as rect to idb
    /// layer
    std::string layer = def_net->rectName(i);
    /// coordinate
    int llx = def_net->xl(i);
    int lly = def_net->yl(i);
    int urx = def_net->xh(i);
    int ury = def_net->yh(i);

    segment->set_mask(def_net->rectMask(i));
    segment->set_shape_type(def_net->rectShapeType(i));
    segment->set_layer(layer_list->find_layer(layer));
    segment->set_is_rect(true);
    segment->set_delta_rect(llx, lly, urx, ury);

    segment->set_bounding_box();
  }

  for (int i = 0; i < def_net->numPolygons(); ++i) {
    auto* wire = wire_list->add_wire();
    wire->set_wire_state(def_net->polyRouteStatus(i));
    if (wire->get_wire_state() == IdbWiringStatement::kShield) {
      wire->set_shield_name(def_net->polyRouteStatusShieldName(i));
    }
    auto* segment = wire->add_segment();
    segment->set_layer(layer_list->find_layer(def_net->polygonName(i)));
    segment->set_shape_type(def_net->polyShapeType(i));
    segment->set_mask(def_net->polyMask(i));
    const auto points = def_net->getPolygon(i);
    IdbSpecialWireSegment::Polygon vertices;
    for (int j = 0; j < points.numPoints; ++j) {
      vertices.emplace_back(points.x[j], points.y[j]);
    }
    segment->set_polygon(std::move(vertices));
    segment->set_bounding_box();
  }

  // A standalone DEF 5.8 VIA can have several origins, unlike a path via.
  for (int i = 0; i < def_net->numViaSpecs(); ++i) {
    auto* via = _def_service->get_design()->get_via_list()->find_via(def_net->viaName(i));
    if (!via) {
      via = layout->get_via_list()->find_via(def_net->viaName(i));
    }
    if (!via) {
      ECCLOG.warn(ecc::Loc::current(), "Cannot find SPECIALNETS via ", def_net->viaName(i));
      status = kDbFail;
      continue;
    }
    const auto points = def_net->getViaPts(i);
    for (int j = 0; j < points.numPoints; ++j) {
      auto* wire = wire_list->add_wire();
      wire->set_wire_state(def_net->viaRouteStatus(i));
      if (wire->get_wire_state() == IdbWiringStatement::kShield) {
        wire->set_shield_name(def_net->viaRouteStatusShieldName(i));
      }
      auto* segment = wire->add_segment();
      segment->set_shape_type(def_net->viaShapeType(i));
      segment->set_is_via(true);
      auto* placed = segment->copy_via(via);
      placed->set_mask({def_net->topMaskNum(i), def_net->cutMaskNum(i), def_net->bottomMaskNum(i)});
      placed->set_orient(IdbEnum::GetInstance()->get_site_property()->get_orient_idb_value(def_net->viaOrient(i)));
      placed->set_coordinate(segment->add_point(points.x[j], points.y[j]));
      segment->set_bounding_box();
    }
  }
  return status;
}

int32_t DefRead::specialNetEndCallback(defrCallbackType_e type, void*, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Special Net] ...");
    return kDbFail;
  }


  ECCLOG.info(ecc::Loc::current(), "End parse Specialnet.");

  return kDbSuccess;
}

int32_t DefRead::pinsBeginCallback(defrCallbackType_e type, int def_num, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Pin] ...");
    return kDbFail;
  }

  def_reader->parse_pin_number(def_num);
  def_reader->set_start_time(clock());

  return kDbSuccess;
}

int32_t DefRead::parse_pin_number(int32_t def_pin_num)
{
  IdbDesign* design = _def_service->get_design();  // Def
  IdbPins* pin_list = design->get_io_pin_list();
  pin_list->init(def_pin_num);

  return kDbSuccess;
}

int32_t DefRead::pinCallback(defrCallbackType_e type, defiPin* def_pin, defiUserData data)
{
  if (def_pin == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Pin is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Pin] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("pin", def_reader->parse_pin(def_pin));
}
/**
 * @brief Parse IO pins, create each IO Term in IdbPin
 *
 */
int32_t DefRead::parse_pin(defiPin* def_pin)
{
  if (def_pin == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Pin is nullPtr...");
    return kDbFail;
  }

  IdbDesign* design = _def_service->get_design();  // Def
  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbLayers* layer_list = layout->get_layers();
  // IdbNetList* net_list = design->get_net_list();

  std::string pin_name = def_pin->pinName();
  std::string new_pin_name = pin_name;
  std::erase(new_pin_name, '\\');

  IdbPin* pin = design->createOrFindIoPin(new_pin_name, IdbCreatePolicy::kErrorIfExists);
  if (pin == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Create Pin Error...");
    return kDbFail;
  }

  std::string net_name = def_pin->netName();
  std::string new_net_name = net_name;
  std::erase(new_net_name, '\\');
  pin->set_net_name(new_net_name);
  // pin->set_net(net_list->find_net(pin->get_net_name()));
  pin->set_orient_by_enum(def_pin->orient());
  // net ptr ----tbd---------

  IdbTerm* io_term = pin->set_term(nullptr);
  io_term->set_name(pin->get_pin_name());
  if (def_pin->hasDirection()) {
    io_term->set_direction(def_pin->direction());
  }

  if (def_pin->hasUse()) {
    io_term->set_type(def_pin->use());
  }

  if (def_pin->hasSpecial()) {
    io_term->set_special(true);
  }

  if (def_pin->numPorts() > 0) {
    io_term->set_has_port(true);
    for (int i = 0; i < def_pin->numPorts(); ++i) {
      IdbPort* port = io_term->add_port(nullptr);
      defiPinPort* def_port = def_pin->pinPort(i);
      port->set_orient_by_enum(def_port->orient());

      for (int i = 0; i < def_port->numLayer(); i++) {
        IdbLayerShape* shape = port->add_layer_shape();
        shape->set_type_rect();
        IdbLayer* layer = layer_list->find_layer(def_port->layer(i));
        shape->set_layer(layer);
        int32_t ll_x, ll_y, ur_x, ur_y;
        def_port->bounds(i, &ll_x, &ll_y, &ur_x, &ur_y);
        shape->add_rect(ll_x, ll_y, ur_x, ur_y);
      }

      if (def_port->hasPlacement()) {
        if (def_pin->use() != nullptr) {
          io_term->set_type(def_pin->use());
        }
        if (def_port->isPlaced()) {
          port->set_placement_status_place();
        } else if (def_port->isCover()) {
          port->set_placement_status_cover();
        } else if (def_port->isFixed()) {
          port->set_placement_status_fix();
        } else if (!def_port->hasPlacement()) {
          port->set_placement_status_unplace();
        } else {
        }

        port->set_coordinate(def_port->placementX(), def_port->placementY());

        if (i == 0) {
          if (def_pin->use() != nullptr) {
            io_term->set_type(def_pin->use());
          }
          if (def_port->isPlaced()) {
            io_term->set_placement_status_place();
          } else if (def_port->isCover()) {
            io_term->set_placement_status_cover();
          } else if (def_port->isFixed()) {
            io_term->set_placement_status_fix();
          } else if (!def_port->hasPlacement()) {
            io_term->set_placement_status_unplace();
          } else {
          }
        }
      }
    }
    auto port_0 = io_term->get_port_list().at(0);
    auto port_0_coordinate = port_0->get_io_average_coordinate();
    pin->set_port_layer_shape();
    pin->set_location(port_0_coordinate->get_x(), port_0_coordinate->get_y());
    pin->set_average_coordinate(port_0_coordinate->get_x(), port_0_coordinate->get_y());
    // pin->set_bounding_box();

  } else {
    int32_t bounding_box_ll_x = INT_MAX;
    int32_t bounding_box_ll_y = INT_MAX;
    int32_t bounding_box_ur_x = INT_MIN;
    int32_t bounding_box_ur_y = INT_MIN;

    io_term->set_has_port(false);

    // Support Layer
    if (def_pin->hasLayer()) {
      IdbPort* port = io_term->add_port(nullptr);

      int32_t layer_num = def_pin->numLayer();
      int32_t coordinate_x = 0;
      int32_t coordinate_y = 0;
      for (int i = 0; i < layer_num; i++) {
        IdbLayerShape* shape = port->add_layer_shape();
        shape->set_type_rect();
        IdbLayer* layer = layer_list->find_layer(def_pin->layer(i));
        shape->set_layer(layer);
        int32_t ll_x, ll_y, ur_x, ur_y;
        def_pin->bounds(i, &ll_x, &ll_y, &ur_x, &ur_y);
        shape->add_rect(ll_x, ll_y, ur_x, ur_y);

        bounding_box_ll_x = std::min(bounding_box_ll_x, ll_x);
        bounding_box_ll_y = std::min(bounding_box_ll_y, ll_y);
        bounding_box_ur_x = std::max(bounding_box_ur_x, ur_x);
        bounding_box_ur_y = std::max(bounding_box_ur_y, ur_y);

        // calculate average coodinate of all the ports
        int32_t mid_x = (ll_x + ur_x);
        int32_t mid_y = (ll_y + ur_y);

        coordinate_x = coordinate_x + mid_x;
        coordinate_y = coordinate_y + mid_y;
      }

      if (layer_num > 0) {
        io_term->set_average_position(coordinate_x / (layer_num * 2), coordinate_y / (layer_num * 2));
        io_term->set_bounding_box(bounding_box_ll_x, bounding_box_ll_y, bounding_box_ur_x, bounding_box_ur_y);
      } else {
        return kDbSuccess;
      }

      if (def_pin->hasPlacement()) {
        if (def_pin->use() != nullptr) {
          io_term->set_type(def_pin->use());
        }
        if (def_pin->isPlaced()) {
          io_term->set_placement_status_place();
        } else if (def_pin->isCover()) {
          io_term->set_placement_status_cover();
        } else if (def_pin->isFixed()) {
          io_term->set_placement_status_fix();
        } else if (def_pin->isUnplaced()) {
          io_term->set_placement_status_unplace();
        } else {
        }

        pin->set_location(def_pin->placementX(), def_pin->placementY());
        pin->set_average_coordinate(def_pin->placementX() + io_term->get_average_position().get_x(),
                                    def_pin->placementY() + io_term->get_average_position().get_y());
        pin->set_bounding_box();
      }
    }
  }

  // do not support polygon in v0.1
  //!<--------------tbd----------------
  // Polygon

  //   cout << "Parse Pin success... pin name = " << def_pin->pinName() << endl;

  return kDbSuccess;
}

int32_t DefRead::pinsEndCallback(defrCallbackType_e type, void*, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Pin] ...");
    return kDbFail;
  }

  return kDbSuccess;
}

int32_t DefRead::viaBeginCallback(defrCallbackType_e type, int def_num, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Via] ...");
    return kDbFail;
  }

  def_reader->parse_via_num(def_num);

  return kDbSuccess;
}

int32_t DefRead::parse_via_num(int32_t via_num)
{
  IdbDesign* design = _def_service->get_design();  // Def

  IdbVias* via_list = design->get_via_list();
  via_list->init_via_list(via_num);

  return kDbSuccess;
}

int32_t DefRead::viaCallback(defrCallbackType_e type, defiVia* def_via, defiUserData data)
{
  if (def_via == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Via is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Via] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("via", def_reader->parse_via(def_via));
}

int32_t DefRead::parse_via(defiVia* def_via)
{
  if (def_via == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Via is nullPtr...");
    return kDbFail;
  }
  IdbDesign* design = _def_service->get_design();  // Def
  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbViaRuleList* _rule_list = layout->get_via_rule_list();
  IdbLayers* layer_list = layout->get_layers();

  IdbVias* via_list = design->get_via_list();
  IdbVia* via_instance = via_list->add_via(def_via->name());
  IdbViaMaster* master_instance = via_instance->get_instance();

  if (def_via->hasViaRule()) {
    IdbViaMasterGenerate* master_generate = master_instance->get_master_generate();
    master_instance->set_type_generate();

    char* rule_name;
    int32_t cutsize_x, cutsize_y;
    char *layer_bottom_name, *layer_cut_name, *layer_top_name;
    int32_t cut_spacing_x, cut_spacing_y;
    int32_t enclosure_bottom_x, enclosure_bottom_y, enclosure_top_x, enclosure_top_y;

    def_via->viaRule(&rule_name, &cutsize_x, &cutsize_y, &layer_bottom_name, &layer_cut_name, &layer_top_name, &cut_spacing_x,
                     &cut_spacing_y, &enclosure_bottom_x, &enclosure_bottom_y, &enclosure_top_x, &enclosure_top_y);

    IdbViaRuleGenerate* via_rule = _rule_list->find_via_rule_generate(rule_name);
    master_generate->set_rule_name(rule_name);
    master_generate->set_rule_generate(via_rule);
    master_generate->set_cut_size(cutsize_x, cutsize_y);
    IdbLayer* layer_bottom = layer_list->find_layer(layer_bottom_name);
    master_generate->set_layer_bottom(dynamic_cast<IdbLayerRouting*>(layer_bottom));
    IdbLayerCut* layer_cut = dynamic_cast<IdbLayerCut*>(layer_list->find_layer(layer_cut_name));
    if (layer_cut != nullptr) {
      layer_cut->set_via_rule(via_rule);
    }
    master_generate->set_layer_cut(layer_cut);
    IdbLayer* layer_top = layer_list->find_layer(layer_top_name);
    master_generate->set_layer_top(dynamic_cast<IdbLayerRouting*>(layer_top));
    master_generate->set_cut_spacing(cut_spacing_x, cut_spacing_y);
    master_generate->set_enclosure_bottom(enclosure_bottom_x, enclosure_bottom_y);
    master_generate->set_enclosure_top(enclosure_top_x, enclosure_top_y);

    int32_t original_offset_x = 0;
    int32_t original_offset_y = 0;
    if (def_via->hasOrigin()) {
      def_via->origin(&original_offset_x, &original_offset_y);
      master_generate->set_original(original_offset_x, original_offset_y);
    }

    if (def_via->hasOffset()) {
      int32_t offset_bottom_x, offset_bottom_y, offset_top_x, offset_top_y;
      def_via->offset(&offset_bottom_x, &offset_bottom_y, &offset_top_x, &offset_top_y);
      master_generate->set_offset_bottom(offset_bottom_x, offset_bottom_y);
      master_generate->set_offset_top(offset_top_x, offset_top_y);
    }

    // ROWCOL numCutRows numCutCols
    // Specifies the number of cut rows and columns that make up the cut array.
    // Default: 1, for both values
    // Type: Positive integer, for both values
    // --lefdef_reference_5.8 p817
    {
      int32_t num_rows = 1;
      int32_t num_cols = 1;
      if (def_via->hasRowCol()) {
        def_via->rowCol(&num_rows, &num_cols);
      }
      master_generate->set_cut_row_col(num_rows, num_cols);
      master_instance->set_cut_row_col(num_rows, num_cols);

      /// if pattern exist, cut array must follow the pattern rule
      if (def_via->hasCutPattern()) {
        master_generate->set_patttern(def_via->cutPattern());
      }

      // build core cut shape
      vector<IdbRect*> cut_rect_list = master_generate->get_cut_rect_list();

      int32_t cut_width_total = num_cols * cutsize_x + (num_cols - 1) * cut_spacing_x;
      int32_t cut_height_total = num_rows * cutsize_y + (num_rows - 1) * cut_spacing_y;

      int32_t ll_x_min = (-cut_width_total / 2) + original_offset_x;
      int32_t ll_y_min = (-cut_height_total / 2) + original_offset_y;
      for (int32_t i = 0; i < num_rows; ++i) {
        for (int32_t j = 0; j < num_cols; j++) {
          /// if pattern exist, cut shape must o
          if (nullptr != master_generate->get_patttern() && !master_generate->is_pattern_cut_exist(i, j)) {
            continue;
          }
          int32_t ll_x = ll_x_min + j * (cutsize_x + cut_spacing_x);
          int32_t ll_y = ll_y_min + i * (cutsize_y + cut_spacing_y);
          int32_t ur_x = ll_x + cutsize_x;
          int32_t ur_y = ll_y + cutsize_y;
          master_generate->add_cut_rect(ll_x, ll_y, ur_x, ur_y);
        }
      }

      master_generate->set_cut_bouding_rect(ll_x_min, ll_y_min, ll_x_min + cut_width_total, ll_y_min + cut_height_total);

      master_instance->set_via_shape();
    }
  } else {
    master_instance->set_type_fixed();
    // Fixed via
    int32_t min_x = INT_MAX;
    int32_t min_y = INT_MAX;
    int32_t max_x = INT_MIN;
    int32_t max_y = INT_MIN;
    for (int i = 0; i < def_via->numLayers(); ++i) {
      char* layer_name;
      int32_t ll_x, ll_y, ur_x, ur_y;
      def_via->layer(i, &layer_name, &ll_x, &ll_y, &ur_x, &ur_y);
      IdbViaMasterFixed* master_fixed = master_instance->add_fixed(layer_name);
      IdbLayer* layer = layer_list->find_layer(layer_name);
      if (layer == nullptr) {
        return kDbFail;
      }

      master_fixed->set_layer(layer);
      master_fixed->add_rect(ll_x, ll_y, ur_x, ur_y);

      // record the core area of cut
      if (layer->get_type() == IdbLayerType::kLayerCut) {
        min_x = std::min(min_x, ll_x);
        min_y = std::min(min_y, ll_y);
        max_x = std::max(max_x, ur_x);
        max_y = std::max(max_y, ur_y);
      }
    }

    {
      int32_t num_rows = 1;
      int32_t num_cols = 1;
      if (def_via->hasRowCol()) {
        def_via->rowCol(&num_rows, &num_cols);
      }
      master_instance->set_cut_row_col(num_rows, num_cols);
    }

    master_instance->set_cut_rect(min_x, min_y, max_x, max_y);
    master_instance->set_via_shape();
  }

  return kDbSuccess;
}

int32_t DefRead::blockageCallback(defrCallbackType_e type, defiBlockage* def_blockage, defiUserData data)
{
  if (def_blockage == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Blockage is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Blockage] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("blockage", def_reader->parse_blockage(def_blockage));
}

int32_t DefRead::parse_blockage(defiBlockage* def_blockage)
{
  if (def_blockage == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Blockage is nullPtr...");
    return kDbFail;
  }
  IdbDesign* design = _def_service->get_design();  // Def
  IdbBlockageList* blockage_list = design->get_blockage_list();
  IdbInstanceList* instance_list = design->get_instance_list();
  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbLayers* layer_list = layout->get_layers();

  if (def_blockage->hasLayer()) {
    // routing blockage
    IdbRoutingBlockage* routing_blockage = blockage_list->add_blockage_routing(def_blockage->layerName());
    routing_blockage->set_layer(layer_list->find_layer(def_blockage->layerName()));

    if (def_blockage->hasSlots()) {
      routing_blockage->set_slots(true);
    }

    if (def_blockage->hasFills()) {
      routing_blockage->set_fills(true);
    }

    if (def_blockage->hasPushdown()) {
      routing_blockage->set_pushdown(true);
    }

    if (def_blockage->hasExceptpgnet()) {
      routing_blockage->set_except_pgnet(true);
    }

    if (def_blockage->hasComponent()) {
      routing_blockage->set_instance_name(def_blockage->layerComponentName());
      IdbInstance* instance = instance_list->find_instance(def_blockage->layerComponentName());
      routing_blockage->set_instance(instance);
    }

    if (def_blockage->hasSpacing()) {
      routing_blockage->set_min_spacing(def_blockage->minSpacing());
    }

    if (def_blockage->hasDesignRuleWidth()) {
      routing_blockage->set_effective_width(def_blockage->designRuleWidth());
    }

    for (int i = 0; i < def_blockage->numRectangles(); ++i) {
      routing_blockage->add_rect(def_blockage->xl(i), def_blockage->yl(i), def_blockage->xh(i), def_blockage->yh(i));
    }

    // do not support polygon
    //-----------------tbd----------------------
  } else {
    // placement blockage
    IdbPlacementBlockage* placement_blockage = blockage_list->add_blockage_placement();

    if (def_blockage->hasSoft()) {
      placement_blockage->set_soft(true);
    }

    if (def_blockage->hasPartial()) {
      placement_blockage->set_fills(true);  // Placement blockages use this setter for PARTIAL.
      placement_blockage->set_max_density(def_blockage->placementMaxDensity());
    }

    if (def_blockage->hasComponent()) {
      placement_blockage->set_instance_name(def_blockage->layerComponentName());
      IdbInstance* instance = instance_list->find_instance(def_blockage->layerComponentName());
      placement_blockage->set_instance(instance);
    }

    for (int i = 0; i < def_blockage->numRectangles(); ++i) {
      placement_blockage->add_rect(def_blockage->xl(i), def_blockage->yl(i), def_blockage->xh(i), def_blockage->yh(i));
    }
  }

  return kDbSuccess;
}

int32_t DefRead::gcellGridCallback(defrCallbackType_e type, defiGcellGrid* def_grid, defiUserData data)
{
  if (def_grid == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "GCell Grid is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : GCell Grid] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("gcell grid", def_reader->parse_gcell_grid(def_grid));
}

int32_t DefRead::parse_gcell_grid(defiGcellGrid* def_grid)
{
  if (def_grid == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "GCell Grid is nullPtr...");
    return kDbFail;
  }

  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbGCellGridList* gcell_grid_list = layout->get_gcell_grid_list();
  IdbGCellGrid* gcell_grid = gcell_grid_list->add_gcell_grid(nullptr);
  if (def_grid->macro()[0] == 'X') {
    gcell_grid->set_direction(IdbTrackDirection::kDirectionX);
  } else {
    gcell_grid->set_direction(IdbTrackDirection::kDirectionY);
  }

  gcell_grid->set_num(def_grid->xNum());
  gcell_grid->set_start(def_grid->x());
  gcell_grid->set_space(def_grid->xStep());

  return kDbSuccess;
}

int32_t DefRead::regionCallback(defrCallbackType_e type, defiRegion* def_region, defiUserData data)
{
  if (def_region == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Region is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Region] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("region", def_reader->parse_region(def_region));
}

int32_t DefRead::parse_region(defiRegion* def_region)
{
  if (def_region == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Region is nullPtr...");
    return kDbFail;
  }
  IdbDesign* design = _def_service->get_design();  // def
  IdbRegionList* region_list = design->get_region_list();
  IdbRegion* region = region_list->add_region(def_region->name());

  if (def_region->hasType()) {
    region->set_type(def_region->type());
  }

  for (int i = 0; i < def_region->numRectangles(); ++i) {
    region->add_boundary(def_region->xl(i), def_region->yl(i), def_region->xh(i), def_region->yh(i));
  }

  // Property
  //---------------tbd-------------------------

  return kDbSuccess;
}

int32_t DefRead::slotsCallback(defrCallbackType_e type, defiSlot* def_slot, defiUserData data)
{
  if (def_slot == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Slot is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Slot] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("slot", def_reader->parse_slot(def_slot));
}

int32_t DefRead::parse_slot(defiSlot* def_slot)
{
  if (def_slot == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Slot is nullPtr...");
    return kDbFail;
  }
  IdbDesign* design = _def_service->get_design();  // def
  IdbSlotList* slot_list = design->get_slot_list();
  IdbSlot* slot = slot_list->add_slot();

  if (def_slot->hasLayer()) {
    slot->set_layer_name(def_slot->layerName());
    for (int i = 0; i < def_slot->numRectangles(); ++i) {
      slot->add_rect(def_slot->xl(i), def_slot->yl(i), def_slot->xh(i), def_slot->yh(i));
    }
  }

  // Polygon
  //---------------tbd-------------------------

  return kDbSuccess;
}

int32_t DefRead::groupCallback(defrCallbackType_e type, defiGroup* def_group, defiUserData data)
{
  if (def_group == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Group is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Group] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("group", def_reader->parse_group(def_group));
}

int32_t DefRead::groupNameCallback(defrCallbackType_e type, const char* name, defiUserData data)
{
  auto* def_reader = static_cast<DefRead*>(data);
  if (def_reader == nullptr || !def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : GroupName] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("group name", def_reader->parse_group_name(name));
}

int32_t DefRead::parse_group_name(const char* name)
{
  static_cast<void>(name);
  _pending_group_members.clear();
  return kDbSuccess;
}

int32_t DefRead::groupMemberCallback(defrCallbackType_e type, const char* member, defiUserData data)
{
  auto* def_reader = static_cast<DefRead*>(data);
  if (def_reader == nullptr || !def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : GroupMember] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("group member", def_reader->parse_group_member(member));
}

int32_t DefRead::parse_group_member(const char* member)
{
  if (member != nullptr && member[0] != '\0') {
    _pending_group_members.emplace_back(member);
  }
  return kDbSuccess;
}

int32_t DefRead::parse_group(defiGroup* def_group)
{
  if (def_group == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Group is nullPtr...");
    return kDbFail;
  }
  IdbDesign* design = _def_service->get_design();  // def
  IdbRegionList* region_list = design->get_region_list();
  IdbInstanceList* instance_list = design->get_instance_list();
  IdbGroupList* group_list = design->get_group_list();

  auto member_patterns = std::exchange(_pending_group_members, {});
  IdbGroup* group = group_list->add_group(def_group->name());
  group->set_region(def_group->hasRegionName() ? region_list->find_region(def_group->regionName()) : nullptr);

  if (instance_list != nullptr && !member_patterns.empty()) {
    std::unordered_set<IdbInstance*> seen;
    const auto add_unique = [&](IdbInstance* instance) -> void {
      if (instance != nullptr && seen.insert(instance).second) {
        group->add_instance(instance);
      }
    };
    for (const auto& pattern : member_patterns) {
      if (!hasUnescapedDefWildcard(pattern)) {
        add_unique(instance_list->find_instance(unescapeDefName(pattern)));
        continue;
      }
      for (IdbInstance* instance : instance_list->get_instance_list()) {
        if (instance != nullptr && matchDefGroupPattern(pattern, instance->get_name())) {
          add_unique(instance);
        }
      }
    }
  }

  // Property
  //---------------tbd------------------

  return kDbSuccess;
}

int32_t DefRead::fillsCallback(defrCallbackType_e type, int32_t def_num, defiUserData data)
{
  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Fill] ...");
    return kDbFail;
  }

  def_reader->parse_fill_number(def_num);
  def_reader->set_start_time(clock());

  return kDbSuccess;
}

int32_t DefRead::parse_fill_number(int32_t def_fill_num)
{
  // IdbDesign* design = _def_service->get_design();  // Def

  return kDbSuccess;
}

int32_t DefRead::fillCallback(defrCallbackType_e type, defiFill* def_fill, defiUserData data)
{
  if (def_fill == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Fill is nullPtr...");
    return kDbFail;
  }

  DefRead* def_reader = (DefRead*) data;
  if (!def_reader->check_type(type)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Def : Fill] ...");
    return kDbFail;
  }

  return def_reader->recordCallbackResult("fill", def_reader->parse_fill(def_fill));
}

int32_t DefRead::parse_fill(defiFill* def_fill)
{
  if (def_fill == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "Fill is nullPtr...");
    return kDbFail;
  }
  IdbDesign* design = _def_service->get_design();  // def
  IdbLayout* layout = _def_service->get_layout();  // lef
  IdbLayers* layer_list = layout->get_layers();
  IdbFillList* fill_list = design->get_fill_list();

  if (def_fill->hasLayer()) {
    IdbLayer* layer = layer_list->find_layer(def_fill->layerName());
    IdbFillLayer* fill_layer = fill_list->add_fill_layer(layer);
    if (fill_layer) {
      for (int i = 0; i < def_fill->numRectangles(); ++i) {
        fill_layer->add_rect(def_fill->xl(i), def_fill->yl(i), def_fill->xh(i), def_fill->yh(i));
      }

      // Polygon
      //------------------tbd----------------------------
    }
  }

  if (def_fill->hasVia()) {
    IdbVias* via_list_def = design->get_via_list();
    IdbVias* via_list_lef = layout->get_via_list();
    IdbVia* via = via_list_def->find_via(def_fill->viaName());
    if (via == nullptr) {
      via = via_list_lef->find_via(def_fill->viaName());
    }
    if (via == nullptr) {
      ECCLOG.warn(ecc::Loc::current(), "Error : can not find the fill via = ", def_fill->viaName());
      return kDbFail;
    }
    IdbVia* via_new = via->clone();
    IdbFillVia* fill_via = fill_list->add_fill_via(via_new);
    if (via_new != nullptr) {
      for (int i = 0; i < def_fill->numViaPts(); ++i) {
        defiPoints def_point_list = def_fill->getViaPts(i);
        for (int j = 0; j < def_point_list.numPoints; ++j) {
          fill_via->add_coordinate(def_point_list.x[j], def_point_list.y[j]);
        }
      }
    }
  }

  return kDbSuccess;
}

int32_t DefRead::busBitCharsCallBack(defrCallbackType_e c, const char* bus_bit_chars_str, defiUserData data)
{
  if (c != defrBusBitCbkType) {
    ECCLOG.info(ecc::Loc::current(), "busBitCharsCB callback type unmatch!");
    return kDbFail;
  }
  if (bus_bit_chars_str == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "BusBitChars is nullptr...");
    return kDbFail;
  }
  if (strlen(bus_bit_chars_str) != 2) {
    ECCLOG.warn(ecc::Loc::current(), "Unsupported Bus Bit Chars...");
    return kDbFail;
  }

  auto* def_reader = static_cast<DefRead*>(data);
  if (!def_reader->check_type(c)) {
    ECCLOG.warn(ecc::Loc::current(), "Check Type Error [Lef : BusBitChars] ...");
    return kDbFail;
  }
  return def_reader->recordCallbackResult("bus bit characters", def_reader->parse_bus_bit_chars(bus_bit_chars_str));
}

int32_t DefRead::parse_bus_bit_chars(const char* bus_bit_chars_str)
{
  IdbDesign* design = this->get_service()->get_design();
  IdbBusBitChars* bus_bit_chars = new IdbBusBitChars();
  bus_bit_chars->setLeftDelimiter(bus_bit_chars_str[0]);
  bus_bit_chars->setRightDelimter(bus_bit_chars_str[1]);

  design->set_bus_bit_chars(bus_bit_chars);
  return kDbSuccess;
}

}  // namespace idb
