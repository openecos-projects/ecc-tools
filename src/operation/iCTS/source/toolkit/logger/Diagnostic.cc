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
#include "Diagnostic.hh"

#include <algorithm>
#include <cctype>
#include <ranges>

namespace icts {

auto HumanizeFailureCode(std::string_view code) -> std::string
{
  std::string result(code);
  std::ranges::replace(result, '_', ' ');
  if (!result.empty()) {
    result.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(result.front())));
  }
  return result;
}

auto FormatDiagnostic(const Diagnostic& diagnostic) -> std::string
{
  std::string result = diagnostic.message.empty() ? HumanizeFailureCode(diagnostic.code) : diagnostic.message;
  if (!diagnostic.fields.empty()) {
    result += " (";
    for (std::size_t index = 0U; index < diagnostic.fields.size(); ++index) {
      if (index != 0U) {
        result += ", ";
      }
      result += diagnostic.fields.at(index).key + "=" + diagnostic.fields.at(index).value;
    }
    result += ")";
  }
  if (!diagnostic.code.empty()) {
    result += " [code=" + diagnostic.code + "]";
  }
  return result;
}

}  // namespace icts
