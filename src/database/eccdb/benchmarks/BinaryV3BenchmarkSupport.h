// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>

#include <zlib.h>

#include "RoutedDefFixture.h"
#include "binary/v3/BinaryV3Archive.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechImporter.h"

namespace eccdb::test {

inline void importLefDef(ChipSession& session, std::span<const std::filesystem::path> lefs, const std::filesystem::path& def)
{
  LefTechImporter(session.technology()).import(lefs);
  LefLibraryImporter(session.technology(), session.library()).import(lefs);
  DefDesignImporter(session.design()).import(def);
}

inline bool hasGcdFixture()
{
  return std::filesystem::exists(kGcdDef) && std::filesystem::is_directory(kIcsRoot);
}

inline void gunzipGcd(const std::filesystem::path& def)
{
  std::unique_ptr<gzFile_s, decltype(&gzclose)> input(gzopen(kGcdDef.c_str(), "rb"), gzclose);
  if (!input) throw std::runtime_error("cannot read gcd DEF gzip");
  std::ofstream output(def, std::ios::binary);
  std::array<char, 65536> buffer{};
  int bytes;
  while ((bytes = gzread(input.get(), buffer.data(), buffer.size())) > 0) output.write(buffer.data(), bytes);
  output.close();
  if (bytes < 0 || !output) throw std::runtime_error("cannot decompress gcd DEF gzip");
}

inline void reportV3RoundTrip(std::string_view label, const ChipSession& session, const std::filesystem::path& def,
                              const TemporaryDirectory& output)
{
  using namespace binary_v3;
  using Clock = std::chrono::steady_clock;
  const auto milliseconds = [](auto start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };
  const auto expected = DefDesignExporter(session.design()).exportText();
  const auto scan = [](const auto& file, BinaryLoadMask mask) {
    const auto start = Clock::now();
    const auto data = BinaryV3Reader(file).load(mask);
    if (data.empty()) throw std::runtime_error("empty Binary v3 benchmark read");
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };
  for (const auto codec : {BinaryCodec::kNone, BinaryCodec::kZstd, BinaryCodec::kZlib}) {
    if (codec == BinaryCodec::kZstd && BinaryV3Writer::availableCodec(codec) != codec) continue;
    const auto file = output.path("benchmark.edb");
    const auto before_write = Clock::now();
    BinaryV3Archive::save(file, session, BinaryDomainKind::kBundle, {codec});
    const auto write_ms = milliseconds(before_write);
    const auto before_full = Clock::now();
    auto restored = BinaryV3Archive::load(file);
    const auto full_ms = milliseconds(before_full);
    if (DefDesignExporter(restored->design()).exportText() != expected) {
      throw std::runtime_error(std::string(label) + " Binary v3 canonical DEF round trip differed");
    }
    // Minimum of ten warm selective reads, including reopening the file.
    double netlist_ms = std::numeric_limits<double>::max(), global_ms = netlist_ms;
    for (int sample = 0; sample < 10; ++sample) {
      netlist_ms = std::min(netlist_ms, scan(file, BinaryLoadMask::kNetlistOnly));
      global_ms = std::min(global_ms, scan(file, BinaryLoadMask::kGlobalOnly));
    }
    std::cout << std::fixed << std::setprecision(3)
              << label << " codec=" << (codec == BinaryCodec::kZstd ? "zstd" : codec == BinaryCodec::kZlib ? "zlib" : "none")
              << " binary_bytes=" << std::filesystem::file_size(file) << " def_bytes=" << std::filesystem::file_size(def)
              << " write_ms=" << write_ms << " full_ms=" << full_ms << " netlist_ms=" << netlist_ms << " global_ms=" << global_ms
              << std::endl;
  }
}

}  // namespace eccdb::test
