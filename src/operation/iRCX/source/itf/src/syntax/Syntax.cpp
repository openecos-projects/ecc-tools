#include <charconv>
#include <climits>
#include <cmath>
#include <ostream>
#include <utility>

#include "Driver.hpp"
#include "itf_parser.hpp"

struct yy_buffer_state;
using YY_BUFFER_STATE = yy_buffer_state*;
int ircx_itf_lex_init_extra(ircx::itf::detail::Driver*, yyscan_t*);
int ircx_itf_lex_destroy(yyscan_t);
YY_BUFFER_STATE ircx_itf__scan_bytes(const char*, int, yyscan_t);
void ircx_itf__delete_buffer(YY_BUFFER_STATE, yyscan_t);

namespace ircx::itf::detail {
namespace {

// Each parse owns its scanner and buffer, including on early error returns.
class Scanner
{
 public:
  Scanner(Driver& driver, std::string_view input)
  {
    if (ircx_itf_lex_init_extra(&driver, &handle_) != 0) {
      driver.fail({}, "cannot initialize ITF scanner");
      return;
    }
    buffer_ = ircx_itf__scan_bytes(input.empty() ? "" : input.data(), static_cast<int>(input.size()), handle_);
  }
  ~Scanner()
  {
    if (buffer_)
      ircx_itf__delete_buffer(buffer_, handle_);
    if (handle_)
      ircx_itf_lex_destroy(handle_);
  }
  Scanner(const Scanner&) = delete;
  Scanner& operator=(const Scanner&) = delete;

  explicit operator bool() const noexcept { return handle_ && buffer_; }
  yyscan_t handle() const noexcept { return handle_; }

 private:
  yyscan_t handle_ = nullptr;
  YY_BUFFER_STATE buffer_ = nullptr;
};

}  // namespace

std::ostream& operator<<(std::ostream& stream, const SourceRange& range)
{
  return stream << range.begin.line << ':' << range.begin.column;
}

Result<Document> parseSyntax(std::string_view input, const ParseOptions& options)
{
  Driver driver(options);
  if (input.size() > static_cast<std::size_t>(INT_MAX - 2))
    return Failure{"syntax_error", {}, {}, "input exceeds scanner size limit"};
  if (input.starts_with("\xef\xbb\xbf")) {
    input.remove_prefix(3);
    driver.cursor.offset = 3;
  }
  Scanner scanner(driver, input);
  if (!scanner)
    return Failure{"syntax_error", {}, {}, "cannot initialize ITF scanner"};
  Parser parser(driver, scanner.handle());
  const int status = parser.parse();
  if (driver.error)
    return std::move(*driver.error);
  if (status != 0)
    return Failure{"syntax_error", driver.cursor, {}, "parser stopped before the end of input"};
  return std::move(driver.document);
}

void Driver::advance(std::string_view token)
{
  token_range.begin = cursor;
  for (const char character : token) {
    ++cursor.offset;
    if (character == '\n') {
      ++cursor.line;
      cursor.column = 1;
    } else {
      ++cursor.column;
    }
  }
  token_range.end = cursor;
}

bool Driver::fail(SourceRange range, std::string message, std::string code)
{
  if (!error)
    error = Failure{std::move(code), range.begin, {}, std::move(message), range.end};
  return false;
}

bool Driver::open_delimiter()
{
  if (nesting_ >= options.max_nesting)
    return fail(token_range, "nesting limit exceeded");
  ++nesting_;
  return true;
}

void Driver::close_delimiter()
{
  if (nesting_ > 0)
    --nesting_;
}

std::optional<Quantity> Driver::number(std::string_view literal, SourceRange range)
{
  const auto text = literal;
  if (literal.starts_with('+') && !literal.starts_with("+-"))
    literal.remove_prefix(1);
  double value = 0;
  const auto converted = std::from_chars(literal.data(), literal.data() + literal.size(), value, std::chars_format::general);
  if (converted.ec != std::errc{} || converted.ptr != literal.data() + literal.size() || !std::isfinite(value)) {
    fail(range, "expected a finite ITF number: " + std::string(text), "invalid_number");
    return std::nullopt;
  }
  return Quantity{value, range.begin};
}

}  // namespace ircx::itf::detail
