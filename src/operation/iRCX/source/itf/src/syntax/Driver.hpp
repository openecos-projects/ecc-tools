#pragma once

#include <iosfwd>

#include "Builder.hpp"

namespace ircx::itf::detail {

struct SourceRange
{
  Position begin;
  Position end;
};
std::ostream& operator<<(std::ostream& stream, const SourceRange& range);

class Driver
{
 public:
  explicit Driver(ParseOptions options) : options(options) {}

  void advance(std::string_view token);
  SourceRange eof_range() const { return {cursor, cursor}; }
  bool open_delimiter();
  void close_delimiter();
  bool fail(SourceRange range, std::string message, std::string code = "syntax_error");
  std::optional<Quantity> number(std::string_view literal, SourceRange range);

  Document document;
  ParseOptions options;
  Position cursor;
  SourceRange token_range;
  std::optional<Failure> error;

 private:
  std::size_t nesting_ = 0;
};

}  // namespace ircx::itf::detail
