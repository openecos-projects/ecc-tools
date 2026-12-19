#pragma once

#include <ostream>
#include <string>

#include "FieldStack.hpp"
#include "PreRouteCaptabPattern.hpp"

namespace ircx::field_solver {

class PreRouteCaptabGenerator
{
 public:
  static PreRouteCaptabData generate(const FieldStack& stack,
                                     const PreRouteCaptabOptions& options,
                                     PreRouteCaptabStats* out_stats = nullptr);

  static void writeStream(const PreRouteCaptabData& data, std::ostream& os);

  // End-to-end generation + full OpenCapTab 1.0 round-trip verification + atomic file publication
  static PreRouteCaptabStats generateToFile(const FieldStack& stack,
                                            const PreRouteCaptabOptions& options,
                                            const std::string& output_path);
};

}  // namespace ircx::field_solver
