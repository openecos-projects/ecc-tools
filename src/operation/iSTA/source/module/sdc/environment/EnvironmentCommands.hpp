// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// ***************************************************************************************
#pragma once

#include "SdcTclCmd.hpp"

namespace ista::sdc {

class TclSetElectricalLimit : public SdcTclCmd
{
 public:
  TclSetElectricalLimit(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return hasOnlyObjects("objects", {SdcObjectType::kDesign, SdcObjectType::kPort, SdcObjectType::kClock}); }
  bool _transition;
};

class TclSetTimingDerate : public SdcTclCmd
{
 public:
  TclSetTimingDerate(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return getOptionObject("objects") == nullptr; }
};

class TclSetInputDelay : public SdcTclCmd
{
 public:
  TclSetInputDelay(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return hasOnlyPortObjects("-reference_pin"); }
};

class TclSetOutputDelay : public SdcTclCmd
{
 public:
  TclSetOutputDelay(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return hasOnlyPortObjects("-reference_pin"); }
};

class TclSetInputTransition : public SdcTclCmd
{
 public:
  TclSetInputTransition(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return true; }
};

class TclSetDrivingCell : public SdcTclCmd
{
 public:
  TclSetDrivingCell(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclSetLoad : public SdcTclCmd
{
 public:
  TclSetLoad(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return hasOnlyPortObjects("objects"); }
};

class TclSetMaxArea : public SdcTclCmd
{
 public:
  TclSetMaxArea(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclSetMaxFanout : public SdcTclCmd
{
 public:
  TclSetMaxFanout(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return true; }
};

class TclSetCaseAnalysis : public SdcTclCmd
{
 public:
  TclSetCaseAnalysis(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclSetDontTouch : public SdcTclCmd
{
 public:
  TclSetDontTouch(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclSetDontTouchNetwork : public SdcTclCmd
{
 public:
  TclSetDontTouchNetwork(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclSetSizeOnly : public SdcTclCmd
{
 public:
  TclSetSizeOnly(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

}  // namespace ista::sdc
