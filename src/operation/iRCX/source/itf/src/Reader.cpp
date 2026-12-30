#include "ircx/itf/Reader.hpp"

#include <array>
#include <fstream>

#include "Builder.hpp"

namespace ircx::itf {

ParseResult parse(std::string_view text, std::string_view source_name, const ParseOptions& options)
{
  ParseResult result;
  auto parsed = detail::parseSyntax(text, options);
  if (!parsed) {
    parsed.error.message = "invalid ITF process input (only ITF process files are supported): " + parsed.error.message;
  }
  auto model = parsed ? detail::buildTechnology(*parsed, options, result.diagnostics) : detail::Result<Technology>(std::move(parsed.error));
  if (model) {
    result.technology = std::move(*model);
    result.technology->source_name = source_name;
  } else {
    const auto& error = model.error;
    result.diagnostics.push_back({Severity::kError, error.code, {}, error.position, error.end.value_or(error.position), error.field, error.message});
  }
  for (auto& diagnostic : result.diagnostics)
    diagnostic.source_name = source_name;
  return result;
}

ParseResult readFile(const std::filesystem::path& file, const ParseOptions& options)
{
  std::ifstream stream(file, std::ios::binary);
  if (!stream)
    return {std::nullopt, {{Severity::kError, "file_io", file.string(), {}, {}, {}, "cannot open process file"}}};
  std::string text;
  std::array<char, 8192> buffer;
  while (stream) {
    stream.read(buffer.data(), buffer.size());
    text.append(buffer.data(), static_cast<std::size_t>(stream.gcount()));
  }
  if (stream.bad() || !stream.eof())
    return {std::nullopt, {{Severity::kError, "file_io", file.string(), {}, {}, {}, "cannot read process file"}}};
  return parse(text, file.string(), options);
}

}  // namespace ircx::itf
