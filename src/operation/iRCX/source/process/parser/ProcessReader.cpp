#include <fstream>

#include "ProcessInput.hpp"
#include "ProcessSyntax.hpp"

namespace ircx {
namespace {
process_detail::Result<ProcessTechnology> readModel(std::string_view text, const ProcessParseOptions& options,
                                                    std::vector<ProcessDiagnostic>& diagnostics)
{
  using namespace process_detail;
  auto parsed = parseItf(text, options);
  if (!parsed) {
    auto error = std::move(parsed.error);
    error.message = "invalid ITF process input (only ITF process files are supported): " + error.message;
    return error;
  }
  if (text.empty() || parsed->fields.empty()) {
    return Failure{"empty_process", {}, {}, "file contains no process definitions"};
  }
  return buildTechnology(*parsed, diagnostics);
}
}  // namespace
ProcessParseResult parseProcess(std::string_view text, std::string_view source_name, const ProcessParseOptions& options)
{
  ProcessParseResult result;
  auto model = readModel(text, options, result.diagnostics);
  if (model) {
    result.technology = std::move(*model);
    result.technology->source_name = source_name;
    result.technology->source_text = text;
  } else {
    const auto& error = model.error;
    result.diagnostics.push_back({ProcessSeverity::kError, error.code, {}, error.position, error.position, error.field, error.message});
  }
  for (auto& diagnostic : result.diagnostics) diagnostic.source_name = source_name;
  return result;
}
ProcessParseResult readProcessFile(const std::filesystem::path& file, const ProcessParseOptions& options)
{
  std::ifstream stream(file, std::ios::binary);
  if (!stream) return {std::nullopt, {{ProcessSeverity::kError, "file_io", file.string(), {}, {}, {}, "cannot open process file"}}};
  std::string text;
  if (!process_detail::readText(stream, text))
    return {std::nullopt, {{ProcessSeverity::kError, "file_io", file.string(), {}, {}, {}, "cannot read process file"}}};
  return parseProcess(text, file.string(), options);
}
}  // namespace ircx
