// SPDX-License-Identifier: MulanPSL-2.0
#include "PowerReporter.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>

#include "DataManager.hpp"
#include "PowerDatasetWriter.hpp"

namespace ipw {
namespace {

std::ofstream openOutput(const std::filesystem::path& path)
{
  std::ofstream output(path, std::ios::binary);
  if (!output)
    throw std::runtime_error("Cannot create power output " + path.string());
  output.exceptions(std::ios::failbit | std::ios::badbit);
  output.imbue(std::locale::classic());
  output << std::setprecision(17);
  return output;
}

void writeRows(std::ostream& output, std::size_t index, double begin_ns, double end_ns)
{
  auto& database = PWDM.getDatabase();
  auto& powers = database.get_instance_power_list();
  if (database.get_instance_map().empty())
    throw std::runtime_error("No instances in power dataset");
  std::ostringstream prefix;
  prefix.imbue(std::locale::classic());
  prefix << std::setprecision(17) << index << '\t';
  if (end_ns > begin_ns) {
    prefix << begin_ns << '\t' << end_ns;
  } else {
    prefix << '\t';  // An average without a waveform has no time bounds.
  }
  const auto time = prefix.str();
  for (const auto& [name, instance] : database.get_instance_map()) {
    auto& power = powers.at(instance.get_instance_id());
    auto write = [&](const std::string& pin, const std::string& ground, double voltage, const PowerValue& value) {
      const auto load = value.withClampedInternalPower();
      if (!std::isfinite(voltage) || voltage <= 0 || !std::isfinite(value.get_internal_power())
          || !std::isfinite(load.get_total_power() / voltage) || load.get_switching_power() < 0
          || load.get_leakage_power() < 0) {
        throw std::runtime_error("Invalid load for " + name + "/" + pin);
      }
      output << time << '\t' << name << '\t' << pin << '\t' << ground << '\t' << voltage << '\t'
             << load.get_internal_power() << '\t' << load.get_switching_power() << '\t' << load.get_leakage_power()
             << '\n';
    };
    if (power.get_supply_power().empty()) {
      write("", "", power.get_voltage(), power.get_power_value());
    } else {
      for (const auto& [pin, rail] : power.get_supply_power()) {
        write(pin, rail.supply.ground_pin, rail.supply.voltage, rail.power);
      }
    }
  }
}

}  // namespace

PowerDatasetWriter::PowerDatasetWriter(const std::filesystem::path& directory)
{
  const auto root = std::filesystem::absolute(directory);
  std::filesystem::create_directories(root);
  for (std::size_t i = 0;; ++i) {
    const auto name = i == 0 ? std::string("power") : "power_" + std::to_string(i);
    _destination = root / (name + ".tsv");
    _staging = root / ("." + name + ".tmp");
    if (!std::filesystem::exists(_destination) && std::filesystem::create_directory(_staging))
      break;
  }
}

PowerDatasetWriter::~PowerDatasetWriter()
{
  std::error_code ignored;
  std::filesystem::remove_all(_staging, ignored);
}

void PowerDatasetWriter::writeWindow(std::size_t index, double begin_ns, double end_ns) const
{
  auto output = openOutput(_staging / std::to_string(index));
  writeRows(output, index, begin_ns, end_ns);
  output.close();
}

ecc::PowerDataset PowerDatasetWriter::publishAverage(double begin_ns, double end_ns) const
{
  const auto file = _staging / "dataset";
  auto output = openOutput(file);
  output << "# mode=average\n" << ecc::kPowerColumns << '\n';
  writeRows(output, 0, begin_ns, end_ns);
  output.close();
  std::filesystem::rename(file, _destination);
  return {_destination, ecc::PowerMode::kAverage, 1};
}

ecc::PowerDataset PowerDatasetWriter::publishWindows(std::size_t count) const
{
  if (count == 0)
    throw std::invalid_argument("Cannot publish an empty windowed power dataset");
  const auto file = _staging / "dataset";
  auto output = openOutput(file);
  output << "# mode=windowed\n" << ecc::kPowerColumns << '\n';
  for (std::size_t index = 0; index < count; ++index) {
    const auto path = _staging / std::to_string(index);
    std::ifstream input(path, std::ios::binary);
    if (!input)
      throw std::runtime_error("Missing power window " + std::to_string(index));
    // Streambuf insertion does not set the ifstream's eofbit. Check that
    // every byte made it into the staging file before retiring this window.
    const auto expected = std::filesystem::file_size(path);
    const auto start = output.tellp();
    output << input.rdbuf();
    const auto copied = output.tellp() - start;
    if (copied <= 0 || static_cast<std::uintmax_t>(copied) != expected)
      throw std::runtime_error("Incomplete read of power window " + std::to_string(index));
    input.close();
    std::filesystem::remove(path);
  }
  output.close();
  std::filesystem::rename(file, _destination);
  return {_destination, ecc::PowerMode::kWindowed, count};
}

// Per-rail maxima can occur at different times. Keep these statistics out of
// the synchronized dataset used by the IR solver.
void PowerReporter::outputPeakStatistics()
{
  auto& database = PWDM.getDatabase();
  auto& summary = database.get_peak_power_summary();
  const auto path = std::filesystem::path(PWDM.getConfig().pr_temp_directory_path) / "power_peaks.tsv";
  if (!summary.get_is_enabled()) {
    std::filesystem::remove(path);
    return;
  }
  auto output = openOutput(path);
  output << "instance_name\tpower_pin\tground_pin\tpeak_window_index\tbegin_time_ns\tend_time_ns\tpeak_power_w\n";
  for (const auto& [name, instance] : database.get_instance_map()) {
    const auto id = instance.get_instance_id();
    const auto* peak = summary.findInstancePeakValue(id);
    if (!peak)
      continue;
    auto write = [&](const std::string& pin, const std::string& ground, const PeakPowerValue& value) {
      output << name << '\t' << pin << '\t' << ground << '\t' << value.get_window_index() << '\t'
             << value.get_begin_time() << '\t' << value.get_end_time() << '\t' << value.get_power() << '\n';
    };
    const auto& supplies = database.get_instance_power_list().at(id).get_supply_power();
    if (supplies.empty()) {
      write("", "", *peak);
    } else {
      for (const auto& [pin, rail] : supplies) {
        write(pin, rail.supply.ground_pin, peak->get_rail_peak_value_list().at(pin));
      }
    }
  }
  output.close();
}

void PowerReporter::outputPeakInstancePower(std::ofstream* output, const bool per_supply)
{
  Database& database = PWDM.getDatabase();
  auto& powers = database.get_instance_power_list();
  for (auto& [name, instance] : database.get_instance_map()) {
    const uint32_t id = static_cast<uint32_t>(instance.get_instance_id());
    auto* peak = database.get_peak_power_summary().findInstancePeakValue(id);
    if (peak == nullptr) {
      continue;
    }
    if (id < powers.size() && !powers[id].get_supply_power().empty()) {
      // 每轨峰值：一行一轨，取该轨自己的峰值窗口（可与实例总峰值窗口不同）。
      for (const auto& [pin, rail] : powers[id].get_supply_power()) {
        const PeakPowerValue* rail_peak = peak->findRailPeakValue(pin);
        if (rail_peak == nullptr) {
          continue;
        }
        writePower(*output, name, rail.supply.voltage, rail_peak->get_power_value());
        (*output) << '\t' << pin << '\t' << rail.supply.ground_pin << '\n';
      }
      continue;
    }
    double voltage = id < powers.size() ? powers[id].get_voltage() : 0.0;
    writePower(*output, name, voltage, peak->get_power_value());
    if (per_supply) {
      (*output) << "\t\t";
    }
    (*output) << '\n';
  }
}

}  // namespace ipw
