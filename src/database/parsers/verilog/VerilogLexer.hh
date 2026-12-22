// iEDA is licensed under Mulan PSL v2. See LICENSE for details.
#pragma once

#include <string>
#include <string_view>

#include "VerilogTypes.hh"

namespace eccdb::verilog {
bool isKeyword(std::string_view name, LanguageMode language = LanguageMode::verilog2005);
bool isSimpleIdentifier(std::string_view name);
// Accepts a canonical name (no lexical delimiter). Escaped output includes its
// mandatory trailing whitespace, and preserves all internal backslashes.
std::string encodeIdentifier(std::string_view name);
}  // namespace eccdb::verilog
