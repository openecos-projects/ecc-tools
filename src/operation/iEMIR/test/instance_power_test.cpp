// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <cmath>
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
  if (!condition) {
    throw std::runtime_error("Instance power stream check failed at line " + std::to_string(location.line()));
  }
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

  // Multi-window gzip and plain datasets: verify both random-access read() and sequential openStream().
  {
    std::string text = "# mode=windowed\r\n" + header;
    for (int w = 0; w < 6; ++w) {
      text += "\r\n" + std::to_string(w) + "\t" + std::to_string(w * 10) + "\t" + std::to_string((w + 1) * 10)
              + "\tcell\tVDD\tVSS\t2\t0\t" + std::to_string(w + 1) + "\t0";
    }
    text += "\r\n";
    std::ofstream(plain, std::ios::binary) << text;
    ecc::GzipOutputStream out(gzip);
    out << text;
    require(out.finish());
    for (const auto& path : {plain, gzip}) {
      const auto windows = InstancePowerReader::readWindowIndex(path.string());
      require(windows.size() == 6);
      auto stream = InstancePowerReader::openStream(path.string(), windows);
      for (std::size_t i = 0; i < windows.size(); ++i) {
        require(stream.hasNext());
        iemir::InstancePowerWindow w_meta;
        const auto streamed = stream.readNext(&w_meta);
        const auto direct = InstancePowerReader::read(path.string(), windows[i]);
        require(w_meta.index == i && streamed.size() == 1 && direct.size() == 1);
        require(std::abs(streamed[0].averageCurrent() - static_cast<double>(i + 1) / 2.0) < 1e-12);
        require(std::abs(direct[0].averageCurrent() - streamed[0].averageCurrent()) < 1e-12);
      }
      require(!stream.hasNext());
    }

    // Both plain and gzip streams must reject unexpected trailing rows appended after indexing.
    const auto plain_windows = InstancePowerReader::readWindowIndex(plain.string());
    {
      std::ofstream append(plain, std::ios::binary | std::ios::app);
      append << "6\t60\t70\tcell\tVDD\tVSS\t2\t0\t1\t0\r\n";
    }
    bool plain_trailing_rejected = false;
    try {
      auto stream = InstancePowerReader::openStream(plain.string(), plain_windows);
      while (stream.hasNext()) {
        (void) stream.readNext();
      }
    } catch (const std::runtime_error& err) {
      plain_trailing_rejected = std::string(err.what()).find("trailing data") != std::string::npos;
    }
    require(plain_trailing_rejected);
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
  for (const auto& entry : fs::directory_iterator(dir)) {
    require(entry.path() == plain || entry.path() == gzip);
  }
  fs::remove_all(dir);
}
