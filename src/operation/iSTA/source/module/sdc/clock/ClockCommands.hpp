// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// ***************************************************************************************
#pragma once

#include <map>
#include <string>
#include <vector>

#include "SdcTclCmd.hpp"
#include "sdc/TimingClock.hpp"

namespace ista::sdc {

class TclSetClockTransition : public SdcTclCmd
{
 public:
  TclSetClockTransition(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return true; }
};

class TclSetClockLatency : public SdcTclCmd
{
 public:
  TclSetClockLatency(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return hasOnlyObjects("objects", {SdcObjectType::kPort, SdcObjectType::kClock}); }
};

class TclSetClockGroups : public SdcTclCmd
{
 public:
  TclSetClockGroups(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return true; }
};

class TclCreateGeneratedClock : public SdcTclCmd
{
 public:
  TclCreateGeneratedClock(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclSetClockUncertainty : public SdcTclCmd
{
 public:
  TclSetClockUncertainty(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return hasOnlyObjects("clocks", {SdcObjectType::kPort, SdcObjectType::kClock}); }
};

class TclCreateClock : public SdcTclCmd
{
 public:
  TclCreateClock(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return hasOnlyPortObjects("objects"); }
};

class TclSetPropagatedClock : public SdcTclCmd
{
 public:
  TclSetPropagatedClock(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return hasOnlyObjects("clocks", {SdcObjectType::kPort, SdcObjectType::kClock}); }
};

}  // namespace ista::sdc
