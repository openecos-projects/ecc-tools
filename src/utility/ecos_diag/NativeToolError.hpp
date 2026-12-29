#pragma once

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ecos::diag {

// Native metadata fits the rule_id, substage and summary budgets of tool-result.v1.
// Keep this header independent of the result writer, loggers and language bindings.
class NativeToolError : public std::runtime_error
{
 public:
  static constexpr std::size_t kMaxMessageBytes = 512;
  static constexpr std::size_t kMaxIdentityBytes = 128;

  NativeToolError(std::string_view canonical_code, std::string_view operation, std::string_view message)
      : std::runtime_error(bounded(message.empty() ? "Native tool failure" : message, kMaxMessageBytes)),
        code_(bounded(canonical_code, kMaxIdentityBytes)),
        operation_(bounded(operation, kMaxIdentityBytes))
  {
  }

  const std::string& canonical_code() const noexcept { return code_; }
  const std::string& operation() const noexcept { return operation_; }

  // Compatibility with existing logger and result consumers.
  const std::string& rule_id() const noexcept { return code_; }
  const std::string& substage() const noexcept { return operation_; }

 private:
  static std::string bounded(std::string_view text, std::size_t limit)
  {
    // Never cut a UTF-8 character in half or let an embedded NUL truncate what().
    if (text.size() > limit) {
      while (limit > 0 && (static_cast<unsigned char>(text[limit]) & 0xc0) == 0x80) {
        --limit;
      }
      text = text.substr(0, limit);
    }
    std::string result(text);
    std::replace(result.begin(), result.end(), '\0', '?');
    return result;
  }

  std::string code_;
  std::string operation_;
};

// Bindings can retain the language's existing invalid-argument exception contract.
class NativeArgumentError : public NativeToolError
{
 public:
  using NativeToolError::NativeToolError;
};

}  // namespace ecos::diag
