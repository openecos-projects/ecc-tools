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
#pragma once

namespace ircx {

#define RCXEB (ircx::EnvBuilder::getInst())

class EnvBuilder
{
 public:
  static void initInst();
  static EnvBuilder& getInst();
  static void destroyInst();

  void build();

 private:
  static EnvBuilder* _eb_instance;

  EnvBuilder() = default;
  EnvBuilder(const EnvBuilder& other) = delete;
  EnvBuilder(EnvBuilder&& other) = delete;
  ~EnvBuilder() = default;
  EnvBuilder& operator=(const EnvBuilder& other) = delete;
  EnvBuilder& operator=(EnvBuilder&& other) = delete;
};

}  // namespace ircx
