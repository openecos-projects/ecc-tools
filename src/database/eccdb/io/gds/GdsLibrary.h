// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace eccdb::gds_detail {

inline uint32_t bigEndian(std::string_view bytes)
{
  uint32_t value = 0;
  for (unsigned char byte : bytes)
    value = (value << 8) | byte;
  return value;
}

// Ignore only the BGNSTR timestamps. Compare every scaled record from STRNAME through ENDSTR.
inline std::string_view structureBody(std::string_view structure)
{
  const auto header_size = bigEndian(structure.substr(0, 2));
  if (header_size < 4 || header_size > structure.size() || bigEndian(structure.substr(2, 2)) != 0x0502)
    throw std::runtime_error("invalid GDSII BGNSTR record");
  return structure.substr(header_size);
}

inline int32_t coordinate(double value)
{
  value = std::round(value);
  if (!std::isfinite(value) || value < INT32_MIN || value > INT32_MAX) {
    throw std::overflow_error("GDSII coordinate out of range");
  }
  return static_cast<int32_t>(value);
}

inline double real8(std::string_view bytes)
{
  double mantissa = 0;
  for (unsigned char byte : bytes.substr(1))
    mantissa = mantissa * 256 + byte;
  const auto exponent = static_cast<unsigned char>(bytes.front());
  return std::ldexp((exponent & 128) ? -mantissa : mantissa, 4 * ((exponent & 127) - 64) - 56);
}

// Stream records are retained so library elements, including properties and
// hierarchy, survive merging. Only DBU-valued fields are rewritten.
struct Library
{
  std::map<std::string, std::string> structures;
  std::map<std::string, std::set<std::string>> structure_references;

  void load(const std::filesystem::path& path, double meters_per_dbu)
  {
    std::ifstream input(path, std::ios::binary);
    auto fail = [&] { throw std::runtime_error("invalid GDSII library: " + path.string()); };
    decltype(structures) file_structures;
    decltype(structure_references) file_references;
    double scale = 0;
    std::string structure;
    std::string name;
    std::set<std::string> references;
    char header[4];
    while (input.read(header, sizeof(header))) {
      const auto size = bigEndian({header, 2});
      const auto type = bigEndian({header + 2, 2});
      if (size < 4 || (size & 1) != 0)
        fail();
      std::string data(size - 4, '\0');
      if (!input.read(data.data(), data.size()))
        fail();
      if (type == 0x0305) {
        if (data.size() != 16 || scale != 0)
          fail();
        scale = real8(std::string_view(data).substr(8)) / meters_per_dbu;
        if (!(scale > 0) || !std::isfinite(scale))
          fail();
      }
      if (type == 0x0400) {
        if (!structure.empty() || scale == 0)
          fail();
        // Hardened macros may embed the same library cells. Validate the entire file before publishing any of it.
        for (const auto& [cell_name, cell_bytes] : file_structures) {
          const auto existing = structures.find(cell_name);
          if (existing != structures.end() && structureBody(existing->second) != structureBody(cell_bytes)) {
            throw std::runtime_error("conflicting duplicate GDSII structure name: " + cell_name);
          }
        }
        structures.merge(file_structures);
        structure_references.merge(file_references);
        return;
      }
      if (type == 0x0502) {
        if (scale == 0 || !structure.empty())
          fail();
        structure.assign(header, sizeof(header));
        structure += data;
        name.clear();
        continue;
      }
      if (structure.empty())
        continue;
      if (type == 0x0606 || type == 0x1206) {
        auto cell = data;
        if (!cell.empty() && cell.back() == '\0')
          cell.pop_back();
        if (cell.empty())
          fail();
        if (type == 0x0606)
          name = std::move(cell);
        else
          references.insert(std::move(cell));
      }
      if (type == 0x1003 || type == 0x0f03 || type == 0x3003 || type == 0x3103) {
        if (data.size() % 4 != 0)
          fail();
        for (std::size_t i = 0; i < data.size(); i += 4) {
          const auto original = std::bit_cast<int32_t>(bigEndian(std::string_view(data).substr(i, 4)));
          const auto value = static_cast<uint32_t>(coordinate(original * scale));
          for (unsigned byte = 0; byte < 4; ++byte)
            data[i + byte] = static_cast<char>(value >> (24 - 8 * byte));
        }
      }
      structure.append(header, sizeof(header));
      structure += data;
      if (type == 0x0700) {
        if (name.empty() || !file_structures.try_emplace(name, std::move(structure)).second) {
          throw std::runtime_error("missing or duplicate GDSII structure name: " + name);
        }
        structure.clear();
        file_references.emplace(std::move(name), std::move(references));
        references.clear();
      }
    }
    fail();
  }

  // Every loaded structure has a reference entry, including leaf structures.
  [[nodiscard]] std::set<std::string> reachableStructures(std::set<std::string> roots) const
  {
    struct Frame
    {
      decltype(structure_references)::const_iterator structure;
      std::set<std::string>::const_iterator next_reference;
    };
    std::vector<Frame> pending;
    std::set<std::string> visiting;
    std::set<std::string> visited;
    const auto visit = [&](const std::string& name) {
      if (visited.contains(name))
        return;
      const auto outgoing = structure_references.find(name);
      if (outgoing == structure_references.end())
        throw std::runtime_error("unresolved GDSII library reference: " + name);
      if (!visiting.insert(name).second)
        throw std::runtime_error("cyclic GDSII library reference: " + name);
      pending.push_back({outgoing, outgoing->second.begin()});
    };
    for (const auto& root : roots) {
      visit(root);
      while (!pending.empty()) {
        auto& [structure, next_reference] = pending.back();
        if (next_reference != structure->second.end()) {
          visit(*next_reference++);
        } else {
          visited.insert(visiting.extract(structure->first));
          pending.pop_back();
        }
      }
    }
    return visited;
  }
};

}  // namespace eccdb::gds_detail
