// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <span>
#include <stdexcept>
#include <string>
#include <variant>

#include "library/LibraryTypes.h"

namespace eccdb {

class LibraryStore;
class LibLibrary;

struct BufferPins
{
  std::string input, output;
};

struct BufferValidationError : std::invalid_argument
{
  BufferValidationError(std::string code, const std::string& reason) : std::invalid_argument(reason), code(std::move(code)) {}
  std::string code;
};

using BufferMasterResult = std::variant<BufferPins, BufferValidationError>;

class BufferMasterResolver
{
 public:
  BufferMasterResolver(const LibraryStore& library, std::span<LibLibrary* const> libraries) : _library(library), _libraries(libraries) {}

  BufferMasterResult resolve(LibraryCellMasterId master) const;
  BufferPins require(LibraryCellMasterId master, const std::string& input, const std::string& output) const;

 private:
  const LibraryStore& _library;
  std::span<LibLibrary* const> _libraries;
};

}  // namespace eccdb
