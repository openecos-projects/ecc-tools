#pragma once

#include <cstddef>
#include <string>

namespace ircx::itf {

enum class Severity
{
  kWarning,
  kError
};

struct Position
{
  std::size_t line = 1;
  std::size_t column = 1;
  std::size_t offset = 0;
};

struct Diagnostic
{
  Severity severity = Severity::kError;
  std::string code;
  std::string source_name;
  Position begin;
  Position end;
  std::string field_path;
  std::string message;
};

}  // namespace ircx::itf
