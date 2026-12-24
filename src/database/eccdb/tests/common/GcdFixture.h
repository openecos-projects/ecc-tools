#pragma once

#include <cstdlib>
#include <filesystem>
#include <vector>

namespace eccdb::test {

inline std::filesystem::path fixturePath(const char* variable, const std::filesystem::path& fallback = {})
{
  const auto* path = std::getenv(variable);
  return path && *path ? std::filesystem::path(path) : fallback;
}

inline const auto kGcdInputs = std::filesystem::path(ECCDB_GCD_INPUT_ROOT);
inline const auto kIcsRoot = fixturePath("ECCDB_ICS55_V2_ROOT");
inline const auto kGcdDef = fixturePath("ECCDB_ICS55_V2_GCD_DEF", kGcdInputs / "harden_in.def.gz");

inline std::vector<std::filesystem::path> gcdLefs()
{
  return {
      kIcsRoot / "prtech/techLEF/N551P6M_ecos.lef",
      kIcsRoot / "IP/STD_cell/ICsprout55_SC9T_BASIC_HVT/lef/ICsprout55_9THVT_basic.lef",
      kIcsRoot / "IP/STD_cell/ICsprout55_SC9T_BASIC_LVT/lef/ICsprout55_9TLVT_basic.lef",
      kIcsRoot / "IP/STD_cell/ICsprout55_SC9T_BASIC_SVT/lef/ICsprout55_9TSVT_basic.lef",
  };
}

}
