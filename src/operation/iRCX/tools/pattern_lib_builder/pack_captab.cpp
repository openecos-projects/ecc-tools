// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

// Packs a 5-file pattern library directory into a single unified IRCX_CAP_TABLE_V2 .captab file:
//   usage: ircx_pack_captab <library_dir> <out.captab>

namespace {

std::string readFileBytes(const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::runtime_error("cannot read file: " + path.string());
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void appendSection(std::ostream& out, const std::string& name, const std::filesystem::path& path)
{
  if (!std::filesystem::is_regular_file(path)) {
    return;
  }
  const std::string payload = readFileBytes(path);
  out << "SECTION " << name << " " << payload.size() << "\n";
  if (!payload.empty()) {
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    if (payload.back() != '\n') {
      out << "\n";
    }
  }
  out << "END_SECTION\n";
}

}  // namespace

int main(int argc, char** argv)
{
  try {
    if (argc != 3) {
      throw std::runtime_error("usage: ircx_pack_captab <library_dir> <out.captab>");
    }
    const std::filesystem::path dir(argv[1]);
    const std::filesystem::path out_path(argv[2]);
    const auto base_path = dir / "base" / "patterns.captab";
    if (!std::filesystem::is_regular_file(base_path)) {
      throw std::runtime_error("missing base pattern table: " + base_path.string());
    }

    const std::string base_bytes = readFileBytes(base_path);
    if (base_bytes.rfind("IRCX_CAP_TABLE_V2", 0) != 0 && base_bytes.rfind("IRCX_CAP_TABLE_V1", 0) != 0) {
      throw std::runtime_error("base table must start with IRCX_CAP_TABLE_V2: " + base_path.string());
    }

    if (out_path.has_parent_path()) {
      std::filesystem::create_directories(out_path.parent_path());
    }
    std::ofstream out(out_path, std::ios::binary);
    if (!out) {
      throw std::runtime_error("cannot write output captab: " + out_path.string());
    }
    out.write(base_bytes.data(), static_cast<std::streamsize>(base_bytes.size()));
    if (!base_bytes.empty() && base_bytes.back() != '\n') {
      out << "\n";
    }
    appendSection(out, "FINITE", dir / "finite" / "finite.captab");
    appendSection(out, "GRID", dir / "grid" / "fallback.captab");
    appendSection(out, "XLAYER", dir / "xlayer.captab");
    appendSection(out, "RETENTION", dir / "retention.json");
    if (!out) {
      throw std::runtime_error("write error while creating unified captab: " + out_path.string());
    }
    std::cout << "packed unified IRCX_CAP_TABLE_V2 -> " << out_path.string() << " ("
              << std::filesystem::file_size(out_path) << " bytes)\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
