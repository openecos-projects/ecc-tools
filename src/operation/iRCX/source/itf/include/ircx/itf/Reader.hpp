#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include "ircx/itf/Diagnostic.hpp"
#include "ircx/itf/Technology.hpp"

namespace ircx::itf {

struct ParseOptions
{
  std::size_t max_nesting = 128;
  // Compatibility mode accepts abbreviated resistance models and external via endpoints.
  bool strict = false;
};

struct ParseResult
{
  std::optional<Technology> technology;
  std::vector<Diagnostic> diagnostics;
  explicit operator bool() const noexcept { return technology.has_value(); }
};

// Both entry points parse ITF process content independently of the file name.
[[nodiscard]] ParseResult parse(std::string_view text, std::string_view source_name = "<string>", const ParseOptions& options = {});
[[nodiscard]] inline ParseResult parse(std::string_view text, const ParseOptions& options)
{
  return parse(text, "<string>", options);
}
[[nodiscard]] ParseResult readFile(const std::filesystem::path& file, const ParseOptions& options = {});

}  // namespace ircx::itf
