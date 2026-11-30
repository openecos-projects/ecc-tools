#include <unistd.h>

#include <cstdlib>
#include <iostream>
#include <iterator>

#include "GeometrySpefDisplay.h"

using ecc::geometry::writeSpefDisplay;

int main()
{
  const auto root = std::filesystem::temp_directory_path() / ("ecos_spef_display_test-" + std::to_string(getpid()));
  std::filesystem::create_directories(root);
  const auto source = root / "corner.spef";
  const auto destination = root / "corner.gdisplay";
  std::ofstream(source) << R"SPEF(
/* Ignore an entire line and a fake directive
*C_UNIT 99 NF
*/ *C_UNIT /* value and units follow */ 1 pF // trailing unit comment
*NAME_MAP // begin aliases
*1 bus[3] // keep only the net name
*2 n2 /* a multiline alias comment
*3 fake
*/ // no extra alias text
*D_NET *1 0.125
*END
*C_UNIT 1 fF
*D_NET *2 0.25
*END
)SPEF";
  writeSpefDisplay(source);
  std::ifstream file(destination, std::ios::binary);
  auto integer = [&](unsigned size) {
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i)
      value |= uint64_t(uint8_t(file.get())) << (8 * i);
    return value;
  };
  file.seekg(16);
  const auto size = integer(4);
  file.seekg(24);
  if (integer(8) != 2)
    return EXIT_FAILURE;
  const auto index = integer(8);
  auto record = [&](uint64_t row) {
    file.seekg(index + row * 8);
    const auto start = integer(8), end = integer(8);
    file.seekg(40 + size + start);
    std::vector<uint8_t> bytes(end - start);
    file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    return nlohmann::json::from_msgpack(bytes);
  };
  if (record(0) != nlohmann::json({{"label", "bus[3]"}, {"nets", {"bus[3]"}}, {"value", 125.0}})
      || record(1) != nlohmann::json({{"label", "n2"}, {"nets", {"n2"}}, {"value", 0.25}}))
    return EXIT_FAILURE;
  file.close();
  const auto length = std::filesystem::file_size(destination);
  std::ofstream(source) << "*C_UNIT 1 PF\n*D_NET *99 1\n";
  try {
    writeSpefDisplay(source);
    return EXIT_FAILURE;
  } catch (const std::runtime_error&) {
    if (std::filesystem::file_size(destination) != length)
      return EXIT_FAILURE;
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
      if (entry.path() != source && entry.path() != destination)
        return EXIT_FAILURE;
    }
  }
  std::filesystem::remove_all(root);
  std::cout << "SPEF geometry units, name map, records and failed publication passed\n";
  return EXIT_SUCCESS;
}
