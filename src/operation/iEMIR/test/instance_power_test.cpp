// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <source_location>
#include <stdexcept>

#include "GzipStream.h"
#include "InstancePowerReader.hpp"

namespace fs = std::filesystem;
using iemir::InstancePowerReader;

static void require(bool condition, std::source_location location = std::source_location::current())
{
  if (!condition)
    throw std::runtime_error("Instance power stream check failed at line " + std::to_string(location.line()));
}

static void reject(const fs::path& path, const std::string& diagnostic = {})
{
  try {
    InstancePowerReader::read(path.string());
  } catch (const std::runtime_error& e) {
    require(std::string(e.what()).find(diagnostic) != std::string::npos);
    return;
  }
  throw std::runtime_error("Invalid instance power file accepted");
}

int main()
{
  const auto dir = fs::temp_directory_path() / ("iemir-instance-power-" + std::to_string(getpid()));
  fs::create_directories(dir);
  const auto plain = dir / "power.tsv";
  const auto gzip = dir / "power.tsv.gz";
  const std::string header = "instance_name\tvoltage_v\tinternal_power_w\tswitching_power_w\tleakage_power_w\ttotal_power_w\taverage_current_a";
  const std::string row = "cell\t2\t1\t2\t3\t6\t3";
  for (bool v2 : {false, true}) {
    const std::string text = "#" + std::string(300000, 'x') + "\r\n\r\n" + header
                             + (v2 ? "\tpower_pin\tground_pin\r\n" + row + "\tVDD\tVSS\r\n" + row + "\tVDD2\t" : "\r\n" + row);
    std::ofstream(plain) << text;
    ecc::GzipOutputStream out(gzip);
    out << text;
    require(out.finish());
    for (const auto& path : {plain, gzip}) {
      const auto records = InstancePowerReader::read(path.string(), {{"VDD2", "VSS2"}});
      require(records.size() == (v2 ? 2 : 1) && records[0].instance_name == "cell" && records[0].average_current == 3);
      if (v2) {
        require(records[1].power_pin == "VDD2" && records[1].ground_pin == "VSS2");
        reject(path, "Missing return ground");
      }
    }
    std::ifstream input(gzip, std::ios::binary);
    std::string bytes(std::istreambuf_iterator<char>(input), {});
    fs::resize_file(gzip, bytes.size() - 1);
    reject(gzip, "Failed to read");
    bytes[bytes.size() - 8] ^= 1;
    std::ofstream(gzip, std::ios::binary) << bytes;
    reject(gzip, "Failed to read");
    std::ofstream(gzip) << text;
    reject(gzip, "Cannot open");
  }

  {
    ecc::GzipOutputStream out(gzip);
    out << "# comment\r\n" << header << "\r\ninvalid\n";
    require(out.finish());
  }
  reject(gzip, "line 3");
  {
    ecc::GzipOutputStream abandoned(gzip);
    abandoned << "incomplete replacement";
  }
  reject(gzip, "line 3");
  {
    ecc::GzipOutputStream blocked(plain);
    blocked << "failed rename";
    fs::remove(plain);
    fs::create_directory(plain);
    require(!blocked.finish());
  }
  for (const auto& entry : fs::directory_iterator(dir))
    require(entry.path() == plain || entry.path() == gzip);
  fs::remove_all(dir);
}
