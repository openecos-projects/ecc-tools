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
    const auto windows = InstancePowerReader::readWindowIndex(path.string());
    for (const auto& window : windows) {
      InstancePowerReader::read(path.string(), window);
    }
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
  const std::string header(ecc::kPowerColumns);
  for (bool per_supply : {false, true}) {
    const std::string text = "# mode=average\r\n#" + std::string(300000, 'x') + "\r\n\r\n" + header
                             + (per_supply ? "\r\n0\t\t\tcell\tVDD\tVSS\t2\t1\t2\t3\r\n0\t\t\tcell\tVDD2\t\t2\t1\t2\t3"
                                           : "\r\n0\t\t\tcell\t\t\t2\t1\t2\t3");
    std::ofstream(plain, std::ios::binary) << text;
    ecc::GzipOutputStream out(gzip);
    out << text;
    require(out.finish());
    for (const auto& path : {plain, gzip}) {
      const auto windows = InstancePowerReader::readWindowIndex(path.string());
      require(windows.size() == 1);
      const auto records = InstancePowerReader::read(path.string(), windows.front(), {{"VDD2", "VSS2"}});
      require(records.size() == (per_supply ? 2 : 1) && records[0].instance_name == "cell" && records[0].averageCurrent() == 3);
      if (per_supply) {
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
    std::ofstream(gzip, std::ios::binary) << text;
    reject(gzip, "Cannot open");
  }

  // Multi-window gzip and plain datasets must read every window accurately.
  {
    const std::string text = "# mode=windowed\r\n" + header
                             + "\r\n0\t0\t10\tcell\tVDD\tVSS\t2\t1\t2\t3"
                             + "\r\n1\t10\t20\tcell\tVDD\tVSS\t2\t0\t0\t4\r\n";
    std::ofstream(plain, std::ios::binary) << text;
    ecc::GzipOutputStream out(gzip);
    out << text;
    require(out.finish());
    for (const auto& path : {plain, gzip}) {
      const auto windows = InstancePowerReader::readWindowIndex(path.string());
      require(windows.size() == 2 && windows[0].index == 0 && windows[1].index == 1);
      const auto w0 = InstancePowerReader::read(path.string(), windows[0]);
      const auto w1 = InstancePowerReader::read(path.string(), windows[1]);
      require(w0.size() == 1 && w0[0].averageCurrent() == 3);
      require(w1.size() == 1 && w1[0].averageCurrent() == 2);
    }
  }

  {
    ecc::GzipOutputStream out(gzip);
    out << "# mode=average\r\n# comment\r\n" << header << "\r\ninvalid\n";
    require(out.finish());
  }
  reject(gzip, "line 4");
  {
    ecc::GzipOutputStream abandoned(gzip);
    abandoned << "incomplete replacement";
  }
  reject(gzip, "line 4");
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
