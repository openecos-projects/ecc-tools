// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// ***************************************************************************************
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

struct Tcl_Interp;
namespace ista::sdc {

using AttributeLookup = std::function<std::optional<std::string>(std::string_view)>;

// Pre-parsed SDC -filter expression for repeated evaluation without re-parsing
// or materializing a full attribute map per candidate object.
class CompiledFilter
{
 public:
  CompiledFilter() = default;
  CompiledFilter(Tcl_Interp* interp, const std::string& expression, bool regexp = false, bool nocase = false);
  ~CompiledFilter();
  CompiledFilter(CompiledFilter&&) noexcept;
  CompiledFilter& operator=(CompiledFilter&&) noexcept;
  bool empty() const;
  bool matches(const AttributeLookup& lookup) const;

 private:
  struct Node;
  static std::unique_ptr<Node> parseNode(Tcl_Interp* interp, const std::string& raw_expression, bool regexp, bool nocase);
  static bool evalNode(const Node* node, Tcl_Interp* interp, const AttributeLookup& lookup, bool regexp, bool nocase);
  std::unique_ptr<Node> _root;
  Tcl_Interp* _interp = nullptr;
  bool _regexp = false;
  bool _nocase = false;
};

// Evaluate the SDC -filter expression against attributes collected for one object.
bool matchesFilter(Tcl_Interp* interp, const std::string& expression, const std::map<std::string, std::string>& attributes, bool regexp = false,
                   bool nocase = false);

}  // namespace ista::sdc
