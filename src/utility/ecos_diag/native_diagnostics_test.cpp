// SPDX-License-Identifier: MulanPSL-2.0
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>

#include "interface/python/ecos_native/CrashSignalHandler.hpp"
#include "interface/python/ecos_native/ToolResultWriter.hpp"
#include "operation/iFP/source/toolkit/logger/Logger.hpp"
#include "operation/iPW/source/toolkit/logger/Logger.hpp"
#include "operation/iSTA/source/toolkit/logger/Logger.hpp"
#include "utility/ecos_diag/NativeToolError.hpp"
#include "utility/logger/Logger.hpp"

namespace {

int checks = 0;

void check(bool ok, const char* description)
{
  if (!ok) {
    std::cerr << "Failed: " << description << '\n';
    std::exit(1);
  }
  ++checks;
}

template <typename Fail>
void expectError(Fail fail, const std::string& code, const std::string& operation, const std::string& message)
{
  try {
    fail();
  } catch (const ecos::diag::NativeToolError& error) {
    check(error.canonical_code() == code && error.rule_id() == code, "canonical code");
    check(error.operation() == operation && error.substage() == operation, "operation");
    check(error.what() == message && ecos::diag::ToolResultWriter::IsValidUtf8(error.what()), "bounded message");
    return;
  }
  check(false, "expected NativeToolError");
}

}  // namespace

int main()
{
  using ecc::NativeOperation;
  using ecos::diag::NativeToolError;
  std::ostringstream logs;
  auto* original = std::cout.rdbuf(logs.rdbuf());
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  const auto location = ecc::Loc::current();
  expectError([&] { ECCLOG.error(location, "fatal ", 1); }, "ecc_tools.logger_error", location.function_name(), "fatal 1");
  expectError([&] { FPLOG.error(location, "fatal ", 2); }, "ecc_tools.logger_error", "iFP", "fatal 2");
  expectError([&] { PWLOG.error(location, "fatal ", 3); }, "ecc_tools.logger_error", "iPW", "fatal 3");
  expectError([&] { STALOG.error(location, "fatal ", 4); }, "sta.corner_failed", "iSTA", "fatal 4");

  for (const auto* value : {"", "false", "FALSE", "0"}) {
    setenv("ECC_LOGGER_THROW_ON_ERROR", value, 1);
    check(!NativeOperation::throwOnError(), "explicitly disabled standalone mode");
  }
  unsetenv("ECC_LOGGER_THROW_ON_ERROR");
  {
    NativeOperation outer("run_macro_placement");
    expectError(
        [&] {
          NativeOperation nested("run_pw");
          PWLOG.error(location, "nested");
        },
        "ecc_tools.logger_error", "run_pw", "nested");
    const std::string prefix(NativeToolError::kMaxMessageBytes - 1, 'a');
    expectError([&] { FPLOG.errorWithCode(ifp::Logger::kInfeasible, location, prefix, "界"); }, "placement.area_or_density_infeasible",
                "run_macro_placement", prefix);
  }
  check(!NativeOperation::throwOnError(), "restore standalone mode");
  std::cout.rdbuf(original);
  check(logs.str().find("fatal 4") != std::string::npos, "log before throwing");
  check(std::string(NativeToolError("artifact.missing", "init_pw", std::string("a\0b", 3)).what()) == "a?b", "embedded NUL");
  int fds[2];
  check(::pipe(fds) == 0, "create crash pipe");
  check(!ecos::diag::CrashSignalGuard::InstallWithPipeFd(fds[0], false), "reject read-only crash descriptor");
  ::close(fds[0]);
  ::close(fds[1]);

  ecc::Logger::destroyInst();
  ifp::Logger::destroyInst();
  ipw::Logger::destroyInst();
  ista::Logger::destroyInst();
  std::cout << checks << "/" << checks << " native diagnostics checks passed\n";
}
