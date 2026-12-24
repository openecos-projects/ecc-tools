#pragma once

#include <filesystem>

namespace eccdb::test {

struct Ispd19Inputs
{
  std::filesystem::path lef;
  std::filesystem::path def;
};

inline Ispd19Inputs ispd19Inputs(const std::filesystem::path& root)
{
  const std::filesystem::path lef = "ispd19_test10/ispd19_test10.input.lef";
  const std::filesystem::path def = "test10/def/12.t10.def";
  const auto input = root / "input" / lef;
  const auto solution = root / "solutions/extracted" / def;
  return {std::filesystem::exists(root / lef) || !std::filesystem::exists(input) ? root / lef : input,
          std::filesystem::exists(root / def) || !std::filesystem::exists(solution) ? root / def : solution};
}

}
