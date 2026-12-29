// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "Database.hpp"
namespace ista::sdc {
enum class QueryObjectType
{
  kDesign,
  kPort,
  kPin,
  kCell,
  kNet,
  kClock,
  kLibrary,
  kLibCell,
  kLibPin,
  kAny
};
struct ObjectMatch
{
  std::string object_name;
  std::vector<std::string> names;
  std::vector<std::string> path;  // Elaborated components; literal slashes remain inside a component.
  std::map<std::string, std::string> attributes;
};
// Lightweight cached catalog entry. Attributes are evaluated lazily from the
// live Database only when a query uses -filter or materializes ObjectMatch.
struct CatalogEntry
{
  std::string object_name;
  std::string display_name;
  std::string leaf_name;
  std::vector<std::string> extra_names;
  std::vector<std::string> match_path;  // Pre-merged cell/pin tail for pin hierarchy globbing.
  QueryObjectType kind = QueryObjectType::kAny;
  bool is_hierarchy = false;
  bool pin_merged = false;
  std::uint32_t aux_pos = 0;
};
std::string_view objectClassName(QueryObjectType type);
std::optional<std::string> objectAttribute(const Database& database, const CatalogEntry& entry, std::string_view attribute);
std::map<std::string, std::string> objectAttributes(const Database& database, const CatalogEntry& entry);
void forEachCatalogEntry(Database& database, QueryObjectType type, const std::function<bool(const CatalogEntry&)>& visitor);
bool hasHierarchyCell(Database& database, const std::string& name);
std::uint64_t catalogBuildCount(const Database& database);

std::vector<ObjectMatch> collectObjectMatches(Database& database, QueryObjectType type);
QueryObjectType getObjectType(Database& database, const std::string& name);
// Input names are already resolved; this layer does not interpret Tcl patterns.
std::set<std::string> collectRelatedObjects(Database& database, const std::vector<std::string>& object_names, QueryObjectType target,
                                            QueryObjectType source_type = QueryObjectType::kAny, bool leaf = false);
}  // namespace ista::sdc
