// SPDX-License-Identifier: MulanPSL-2.0
#include "PowerSources.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>

namespace iemir {
namespace {

int32_t parseCoordinateDbu(const std::string& token, int32_t micron_dbu, const std::string& context)
{
  double value = 0.0;
  std::size_t end = 0;
  try {
    value = std::stod(token, &end);
  } catch (const std::exception&) {
    throw std::runtime_error(context + ": invalid coordinate: " + token);
  }
  const double dbu = std::round(value * static_cast<double>(micron_dbu));
  if (end != token.size() || !std::isfinite(value) || !std::isfinite(dbu)
      || dbu < std::numeric_limits<int32_t>::min() || dbu > std::numeric_limits<int32_t>::max()) {
    throw std::runtime_error(context + ": coordinate outside finite DBU range: " + token);
  }
  return static_cast<int32_t>(dbu);
}

PowerSource parsePlocRecord(const std::vector<std::string>& fields, int32_t micron_dbu, const std::string& context)
{
  if (fields.size() != 5) {
    throw std::runtime_error(context + ": expected five columns 'name x_um y_um layer net'");
  }
  PowerSource source;
  source.name = fields[0];
  source.location = {
      parseCoordinateDbu(fields[1], micron_dbu, context),
      parseCoordinateDbu(fields[2], micron_dbu, context),
  };
  source.layer_name = fields[3];
  source.net_name = fields[4];
  return source;
}

}  // namespace

std::vector<PowerSource> readPlocFiles(const std::vector<std::filesystem::path>& paths, int32_t micron_dbu)
{
  if (micron_dbu <= 0) {
    throw std::runtime_error("Invalid design units for supply contacts");
  }
  if (paths.empty()) {
    throw std::runtime_error("No supply contact files");
  }
  std::vector<PowerSource> sources;
  std::set<std::string> names;

  for (const auto& path : paths) {
    std::string suffix = path.extension().string();
    std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (suffix == ".pad" || suffix == ".pcell") {
      throw std::runtime_error(path.string() + ": local pad definitions are unsupported; provide pre-generated PLOC with absolute coordinates");
    }
    std::ifstream input(path);
    if (!input) {
      throw std::runtime_error("Cannot read supply contacts: " + path.string());
    }
    const std::size_t before = sources.size();
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(input, line)) {
      ++line_number;
      if (const auto comment = line.find('#'); comment != std::string::npos) {
        line.erase(comment);
      }
      std::istringstream stream(line);
      std::vector<std::string> fields;
      for (std::string field; stream >> field;) {
        fields.push_back(std::move(field));
      }
      if (fields.empty()) {
        continue;
      }
      const std::string context = path.string() + ": line " + std::to_string(line_number);
      if (fields.size() == 1 && fields[0] == "*PLOC") {
        continue;
      }
      if (fields[0][0] == '*') {
        throw std::runtime_error(context + ": unsupported source section; provide pre-generated PLOC with absolute coordinates");
      }
      PowerSource source = parsePlocRecord(fields, micron_dbu, context);
      if (!names.insert(source.name).second) {
        throw std::runtime_error(context + ": duplicate supply source name: " + source.name);
      }
      sources.push_back(std::move(source));
    }
    if (input.bad()) {
      throw std::runtime_error("Failed while reading supply contacts: " + path.string());
    }
    if (sources.size() == before) {
      throw std::runtime_error(path.string() + ": no supply contacts");
    }
  }
  return sources;
}

void validatePowerSources(const std::vector<PowerSource>& sources, const Design& design)
{
  std::set<std::string> names;
  for (const auto& source : sources) {
    if (source.name.empty() || !names.insert(source.name).second) {
      throw std::runtime_error("Empty or duplicate supply source name: " + source.name);
    }
    if (source.net_name.empty()) {
      throw std::runtime_error("Supply source " + source.name + " must specify an explicit PG net");
    }
    if (design.findNet(source.net_name) == nullptr) {
      throw std::runtime_error("Supply source " + source.name + " refers to unknown PG net " + source.net_name);
    }
  }
}

}  // namespace iemir
