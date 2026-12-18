#include "SpefParser.hh"

#include <memory>
#include <mutex>

#include "GzipStream.h"
#include "SpefAnnotationScanner.hh"
#include "utility/logger/Logger.hpp"

int spef_parse(spef::ParserContext* context);
void spef_bind_input(ecc::BufferedGzipInput* input, spef::ParserContext* context);
int spef_lex_destroy();

namespace spef {

Exchange* parseSpefFile(const char* spef_path)
{
  if (spef_path == nullptr) {
    return nullptr;
  }

  ecc::BufferedGzipInput file(spef_path);
  if (!file.is_open()) {
    ECCLOG.warn(ecc::Loc::current(), "open spef file failed: ", spef_path);
    return nullptr;
  }

  ParserContext context(spef_path);
  int parse_status;
  {
    // Flex and Bison use process-global state for this parser.
    static std::mutex parser_mutex;
    std::lock_guard lock(parser_mutex);
    struct LexerCleanup
    {
      ~LexerCleanup()
      {
        spef_bind_input(nullptr, nullptr);
        spef_lex_destroy();
      }
    } cleanup;
    spef_bind_input(&file, &context);
    parse_status = spef_parse(&context);
  }
  if (!file.finish() && context.ok())
    context.setError("Incomplete or corrupt SPEF stream");

  if (parse_status != 0 || !context.ok()) {
    ECCLOG.warn(ecc::Loc::current(), "parse spef file failed: ", spef_path, " ", context.errorMessage());
    return nullptr;
  }

  context.finishNet();
  auto exchange = std::make_unique<Exchange>(std::move(context.exchange()));
  if (!augmentAnnotations(*exchange))
    return nullptr;
  return exchange.release();
}

bool SpefReader::read(const std::string& file_path)
{
  spef_file_.reset(parseSpefFile(file_path.c_str()));
  return spef_file_ != nullptr;
}

void SpefReader::expandName(NameExpansion mode)
{
  if (spef_file_ != nullptr) {
    expandAllNames(*spef_file_, mode);
  }
}

std::string SpefReader::getSpefCapUnit() const
{
  return spef_file_ == nullptr ? std::string{} : spef::getSpefCapUnit(*spef_file_);
}

std::string SpefReader::getSpefResUnit() const
{
  return spef_file_ == nullptr ? std::string{} : spef::getSpefResUnit(*spef_file_);
}

}  // namespace spef
