#include <cstdlib>
#include <fstream>
#include <iostream>

#include "py_ipw.h"

int main()
{
  auto path = (std::filesystem::temp_directory_path() / "ecc-py-ipw-config-XXXXXX").string();
  if (!mkdtemp(path.data()))
    return EXIT_FAILURE;
  const auto config = std::filesystem::path(path) / "power.json";
  std::ofstream(config) << R"({"PW":{"-replay_geometry_directory":"replay/power"}})";
  std::map<std::string, std::any> options;
  const bool loaded = python_interface::initPwConfigMapByJSON(config.string(), options);
  std::filesystem::remove_all(path);
  const auto it = options.find("-replay_geometry_directory");
  if (!loaded || it == options.end() || std::any_cast<std::string>(it->second) != "replay/power") {
    std::cerr << "Power JSON did not forward -replay_geometry_directory\n";
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
