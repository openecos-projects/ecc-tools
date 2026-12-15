// SPDX-License-Identifier: MulanPSL-2.0
#include "PowerReporter.hpp"

#include <algorithm>

#include "DataManager.hpp"
#include "Utility.hpp"

namespace ipw {
namespace {

void writePower(std::ostream& output, const std::string& name, double voltage, const PowerValue& power)
{
  // Preserve the existing nonnegative load contract for Liberty internal-energy
  // cancellation, now independently per rail. P = V * I uses the exported sum.
  const double internal = std::max(0.0, power.get_internal_power());
  const double total = internal + power.get_switching_power() + power.get_leakage_power();
  output << name << '\t' << voltage << '\t' << internal << '\t' << power.get_switching_power() << '\t'
         << power.get_leakage_power() << '\t' << total << '\t' << (voltage > 0.0 ? total / voltage : 0.0);
}

}  // namespace

void PowerReporter::outputInstancePower()
{
  Database& database = PWDM.getDatabase();
  const bool peak = database.get_peak_power_summary().get_is_enabled();
  // 峰值模式下只要有实例带电源轨元数据，就按每轨形状导出（V3）；全部无轨时保留
  // 旧的单列形状（V1），保证既有单电源流程字节兼容。
  std::vector<InstancePower>& powers = database.get_instance_power_list();
  const bool per_supply = std::any_of(powers.begin(), powers.end(), [](InstancePower& power) {
    return !power.get_supply_power().empty();
  });
  std::ofstream* output
      = PWUTIL.getOutputFileStream(PWUTIL.getString(PWDM.getConfig().pr_temp_directory_path, "instance_power.tsv"));
  (*output)
      << (peak ? (per_supply ? "# iEMIR_INSTANCE_POWER_V3\n" : "# iEMIR_INSTANCE_POWER_V1\n")
               : "# iEMIR_INSTANCE_POWER_V2\n")
      << "instance_name\tvoltage_v\tinternal_power_w\tswitching_power_w\tleakage_power_w\ttotal_power_w\taverage_"
         "current_a";
  if (!peak || per_supply) {
    (*output) << "\tpower_pin\tground_pin";
  }
  (*output) << '\n' << std::setprecision(17);
  if (peak) {
    outputPeakInstancePower(output, per_supply);
  } else {
    for (auto& [name, instance] : database.get_instance_map()) {
      auto& power = database.get_instance_power_list()[instance.get_instance_id()];
      if (power.get_supply_power().empty()) {
        writePower(*output, name, power.get_voltage(), power.get_power_value());
        (*output) << "\t\t\n";
      } else {
        for (const auto& [pin, rail] : power.get_supply_power()) {
          writePower(*output, name, rail.supply.voltage, rail.power);
          (*output) << '\t' << pin << '\t' << rail.supply.ground_pin << '\n';
        }
      }
    }
  }
  PWUTIL.closeFileStream(output);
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
