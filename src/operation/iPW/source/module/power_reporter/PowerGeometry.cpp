// Spatial display of average power or independent per-instance peaks.
#include "PowerReporter.hpp"

#include "DataManager.hpp"
#include "GeometryDisplayWriter.h"
#include "Logger.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <vector>

namespace ipw {

void PowerReporter::outputInstancePowerGeometry()
{
  const auto& config = PWDM.getConfig();
  auto destination = std::filesystem::path(config.replay_geometry_directory).lexically_normal();
  if (!destination.has_filename())
    destination = destination.parent_path();
  if (!destination.has_filename() || destination.filename() == "." || destination.filename() == "..")
    throw std::runtime_error("Expected a power geometry directory name");
  if (std::filesystem::exists(destination)) {
    for (const auto& entry : std::filesystem::directory_iterator(destination)) {
      const auto filename = entry.path().filename();
      if (filename != "metadata.json" && filename != "instance_power_geometry.tsv" && filename != "power_map")
        throw std::runtime_error("Power geometry destination contains unrelated files");
    }
  }
  const auto staging = destination.parent_path() / (destination.filename().string() + ".tmp");
  if (!staging.parent_path().empty())
    std::filesystem::create_directories(staging.parent_path());
  std::filesystem::remove_all(staging);
  struct Cleanup
  {
    const std::filesystem::path& path;
    bool active = true;
    ~Cleanup()
    {
      if (active) {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
      }
    }
  } cleanup{staging};
  std::filesystem::create_directories(staging / "power_map");

  auto open = [&](const std::filesystem::path& name) {
    std::ofstream stream;
    stream.exceptions(std::ios::failbit | std::ios::badbit);
    stream.open(staging / name);
    stream << std::setprecision(17);
    return stream;
  };
  auto geometry = open("instance_power_geometry.tsv");
  geometry << "# ECOS_REPLAY_POWER_GEOMETRY_V1\n"
           << "instance_name\tlx\tly\thx\thy\tinternal_power_w\tswitching_power_w\tleakage_power_w\ttotal_power_w\n";
  auto layout = open("power_map/layout.csv");
  layout << "pixel_row,pixel_col,lx,ly,ux,uy\n";
  const std::array<std::string, 4> components = {"internal", "switching", "leakage", "total"};
  std::array<std::ofstream, 4> maps;
  for (size_t i = 0; i < components.size(); ++i) {
    maps[i] = open("power_map/" + components[i] + "_power_w.csv");
  }
  using Writer = ecc::geometry::GeometryDisplayWriter;
  auto& database = PWDM.getDatabase();
  auto& powers = database.get_instance_power_list();
  auto& peak = database.get_peak_power_summary();
  const bool windowed = peak.get_is_enabled();
  size_t reported = 0, matched = 0;
  struct Row
  {
    std::string name;
    std::array<int32_t, 4> bounds;
    std::array<double, 4> values;
  };
  std::vector<Row> matched_rows;
  for (auto& [name, instance] : database.get_instance_map()) {
    PowerValue* value;
    if (windowed) {
      auto* p = peak.findInstancePeakValue(instance.get_instance_id());
      if (!p)
        continue;
      value = &p->get_power_value();
    } else {
      value = &powers.at(instance.get_instance_id()).get_power_value();
    }
    ++reported;
    const auto bounds = config.replay_instance_bounds.find(name);
    if (bounds == config.replay_instance_bounds.end())
      continue;
    const auto& b = bounds->second;
    const double raw_internal = value->get_internal_power();
    const double internal = std::isfinite(raw_internal) ? std::max(0.0, raw_internal) : raw_internal;
    const std::array<double, 4> values
        = {internal,
           value->get_switching_power(),
           value->get_leakage_power(),
           internal + value->get_switching_power() + value->get_leakage_power()};
    if (std::any_of(values.begin(), values.end(), [](double v) { return !std::isfinite(v) || v < 0.0; })) {
      PWLOG.warn(Loc::current(), "Skipping invalid power for instance ", name);
      continue;
    }
    matched_rows.push_back({name, b, values});
  }
  Writer names(
      std::filesystem::path(config.pr_temp_directory_path) / "power-instances.gdisplay",
      {{"kind", "power_instances"}, {"key", "power:instances"}, {"label", "Power instances"}},
      Writer::Encoding::kRecords
  );
  std::array<std::unique_ptr<Writer>, 4> binary;
  for (size_t i = 0; i < components.size(); ++i) {
    binary[i] = std::make_unique<Writer>(
        std::filesystem::path(config.pr_temp_directory_path) / (components[i] + "-power.gdisplay"),
        nlohmann::json{
            {"kind", "power"},
            {"key", "power:" + components[i]},
            {"label", components[i] + " power [W]"},
            {"category", "power_map"},
            {"unit", "W"},
            {"coordinate_unit", "dbu"},
            {"component", components[i]},
            {"rows", matched_rows.size()},
            {"unresolved_instances", reported - matched_rows.size()},
            {"columns", 1},
            {"basis", windowed ? "per_instance_peak" : "average"}
        },
        Writer::Encoding::kCells
    );
  }
  for (const auto& [name, b, values] : matched_rows) {
    names.record(name);
    geometry << name;
    for (auto coordinate : b)
      geometry << '\t' << coordinate;
    for (size_t i = 0; i < components.size(); ++i) {
      geometry << '\t' << values[i];
      maps[i] << values[i] << '\n';
      binary[i]->cell(matched, 0, b, values[i]);
    }
    geometry << '\n';
    layout << matched++ << ",0," << b[0] << ',' << b[1] << ',' << b[2] << ',' << b[3] << '\n';
  }
  geometry.close();
  layout.close();
  for (auto& map : maps) map.close();
  auto metadata = open("metadata.json");
  metadata << nlohmann::json({{"schema", "ecos.power.geometry.v1"}, {"coordinate_unit", "dbu"},
                             {"value_unit", "W"}, {"reported_instances", reported}, {"matched_instances", matched},
                             {"unresolved_instances", reported - matched},
                             {"basis", PWDM.getDatabase().get_peak_power_summary().get_is_enabled()
                                           ? "per_instance_peak" : "average"}}).dump(2);
  metadata.close();
  // Readers only see the directory after all files have been closed successfully.
  std::filesystem::remove_all(destination);
  std::filesystem::rename(staging, destination);
  cleanup.active = false;
  names.finish();
  for (auto& writer : binary)
    writer->finish();
}

}  // namespace ipw
