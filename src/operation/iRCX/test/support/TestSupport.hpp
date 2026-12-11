// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ircx::test {

inline void require(bool condition, const std::string& message)
{
  if (!condition) throw std::runtime_error(message);
}

inline void requireNear(double actual, double expected, double tolerance = 1e-10)
{
  if (!std::isfinite(actual) || std::abs(actual - expected) > tolerance) {
    std::ostringstream message;
    message << std::setprecision(17) << "expected " << expected << ", got " << actual;
    throw std::runtime_error(message.str());
  }
}

using TestCase = std::pair<std::string, std::function<void()>>;

inline int runTests(const std::vector<TestCase>& tests)
{
  std::size_t failures = 0;
  for (const auto& [name, test] : tests) {
    try {
      test();
      std::cout << "PASS: " << name << '\n';
    } catch (const std::exception& error) {
      ++failures;
      std::cerr << "FAIL: " << name << ": " << error.what() << '\n';
    }
  }
  std::cout << tests.size() - failures << '/' << tests.size() << " cases passed\n";
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

// Each fixture owns its files, including cleanup when a check throws.
class TemporaryDirectory
{
 public:
  explicit TemporaryDirectory(const std::string& prefix)
  {
    auto pattern = (std::filesystem::temp_directory_path() / (prefix + "-XXXXXX")).string();
    require(mkdtemp(pattern.data()) != nullptr, "cannot create test directory: " + pattern);
    _path = pattern;
  }
  ~TemporaryDirectory()
  {
    std::error_code error;
    std::filesystem::remove_all(_path, error);
  }
  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

  const std::filesystem::path& path() const { return _path; }

 private:
  std::filesystem::path _path;
};

}  // namespace ircx::test
