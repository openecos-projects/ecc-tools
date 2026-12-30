// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace icts {

struct DiagnosticField
{
  std::string key;
  std::string value;
};

struct Diagnostic
{
  std::string code;
  std::string message;
  std::vector<DiagnosticField> fields;

  Diagnostic() = default;
  Diagnostic(std::string diagnostic_code, std::string diagnostic_message) : code(std::move(diagnostic_code)), message(std::move(diagnostic_message)) {}
};

auto FormatDiagnostic(const Diagnostic& diagnostic) -> std::string;
auto HumanizeFailureCode(std::string_view code) -> std::string;

}  // namespace icts
