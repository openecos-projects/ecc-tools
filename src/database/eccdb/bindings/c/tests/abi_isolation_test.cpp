// SPDX-License-Identifier: MulanPSL-2.0

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {

std::string quote(const fs::path& path)
{
  std::string quoted = "'";
  for (const char c : path.string()) {
    if (c == '\'')
      quoted += "'\\''";
    else
      quoted += c;
  }
  return quoted + "'";
}

void run(const std::string& command)
{
  if (std::system(command.c_str()) != 0) {
    throw std::runtime_error("failed command: " + command);
  }
}

struct TemporaryDirectory
{
  fs::path path;

  TemporaryDirectory()
  {
    char pattern[] = "/tmp/eccdb-wp08-sdk-XXXXXX";
    const char* created = mkdtemp(pattern);
    if (!created)
      throw std::runtime_error("could not create SDK test prefix");
    path = created;
  }

  ~TemporaryDirectory()
  {
    std::error_code error;
    fs::remove_all(path, error);
  }
};

}  // namespace

int main(int argc, char** argv)
{
  try {
    if (argc != 8)
      throw std::invalid_argument("expected CMake, build, compiler, pkg-config, libdir, includedir, and flags");
    const TemporaryDirectory tmp;
    const auto prefix = tmp.path / "install";
    const auto cwd = "cd " + quote(tmp.path) + " && ";
    const auto cmake = quote(argv[1]);
    run(cmake + " --install " + quote(argv[2]) + " --prefix " + quote(prefix));
    const auto library = prefix / argv[5];
    const auto headers = prefix / argv[6] / "eccdb_c";
    const std::regex include(R"(^\s*#\s*include\s*[<"]([^>"]+)[>"])");
    const std::regex allowed(R"(eccdb_[a-z_]+\.h|stdint\.h|stdatomic\.h)");
    uint32_t header_count = 0;
    std::ofstream consumer(tmp.path / "consumer.c");
    for (const auto& file : fs::directory_iterator(headers)) {
      if (file.path().extension() != ".h")
        throw std::runtime_error("unexpected C SDK header");
      ++header_count;
      consumer << "#include <" << file.path().filename().string() << ">\n";
      std::ifstream input(file.path());
      for (std::string line; std::getline(input, line);) {
        std::smatch match;
        if (std::regex_search(line, match, include) && !std::regex_match(match[1].str(), allowed)) {
          throw std::runtime_error("unexpected include in " + file.path().string() + ": " + match[1].str());
        }
      }
    }
    if (header_count != 8)
      throw std::runtime_error("incomplete C ABI header set");
    consumer << "int main(void) { eccdb_db_t* db;\n"
                "  if (eccdb_abi_version() != 65536 || eccdb_create_empty(&db) != ECCDB_OK) return 1;\n"
                "  return eccdb_close(db) != ECCDB_OK; }\n";
    consumer.close();

    const std::string cflags = argv[7];
    const auto pkg = "PKG_CONFIG_PATH=" + quote(library / "pkgconfig") + " " + quote(argv[4]);
    run(cwd + quote(argv[3]) + " -std=c11 -Wall -Wextra -Werror -pedantic " + cflags + " consumer.c $(" + pkg
        + " --cflags --libs eccdb_c) -o pkg_consumer");
    run(cwd + "LD_LIBRARY_PATH=" + quote(library) + " ./pkg_consumer");

    std::ofstream project(tmp.path / "CMakeLists.txt");
    project << "cmake_minimum_required(VERSION 3.20)\n"
               "project(eccdb_c_external LANGUAGES C)\n"
               "find_package(EccDB CONFIG REQUIRED COMPONENTS c)\n"
               "get_target_property(dirs EccDB::c INTERFACE_INCLUDE_DIRECTORIES)\n"
               "if(NOT dirs STREQUAL \""
            << headers.string()
            << "\")\n"
               "  message(FATAL_ERROR \"Unexpected include path: ${dirs}\")\n"
               "endif()\n"
               "add_executable(cmake_consumer consumer.c)\n"
               "set_target_properties(cmake_consumer PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)\n"
               "target_compile_options(cmake_consumer PRIVATE -Wall -Wextra -Werror -pedantic)\n"
               "target_link_libraries(cmake_consumer PRIVATE EccDB::c)\n";
    project.close();
    run(cwd + cmake + " -S . -B cmake-build -DCMAKE_DISABLE_FIND_PACKAGE_Boost=ON " + quote("-DCMAKE_C_COMPILER=" + std::string(argv[3]))
        + " " + quote("-DCMAKE_PREFIX_PATH=" + prefix.string()) + " " + quote("-DCMAKE_C_FLAGS=" + cflags));
    run(cwd + cmake + " --build cmake-build");
    run(cwd + "./cmake-build/cmake_consumer");
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
