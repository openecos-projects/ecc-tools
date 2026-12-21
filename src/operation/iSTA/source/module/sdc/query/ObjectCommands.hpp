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

class TclCurrentDesign : public SdcTclCmd
{
 public:
  TclCurrentDesign(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return true; }
};

class TclGetPins : public SdcTclCmd
{
 public:
  TclGetPins(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclGetCells : public SdcTclCmd
{
 public:
  TclGetCells(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclGetNets : public SdcTclCmd
{
 public:
  TclGetNets(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclAllInputs : public SdcTclCmd
{
 public:
  TclAllInputs(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return true; }
};

class TclAllOutputs : public SdcTclCmd
{
 public:
  TclAllOutputs(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return true; }
};

class TclAllClocks : public SdcTclCmd
{
 public:
  TclAllClocks(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return true; }
};

class TclGetPorts : public SdcTclCmd
{
 public:
  TclGetPorts(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return getOptionObject("-of_objects") == nullptr && getOptionObject("-filter") == nullptr; }
};

class TclGetClocks : public SdcTclCmd
{
 public:
  TclGetClocks(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;

 private:
  bool acceptsPortView() override { return getOptionObject("-of_objects") == nullptr; }
};

class TclGetLibs : public SdcTclCmd
{
 public:
  TclGetLibs(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclGetLibCells : public SdcTclCmd
{
 public:
  TclGetLibCells(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

class TclGetLibPins : public SdcTclCmd
{
 public:
  TclGetLibPins(const char* cmd_name, ClientData client_data);
  unsigned check() override { return 1; }
  unsigned exec() override;
};

}  // namespace ista::sdc
