#pragma once

#include <cstddef>
#include <ostream>
#include <string>
#include <vector>

#include "CaptabPattern.hpp"
#include "FieldStack.hpp"

namespace ircx::field_solver {

struct CaptabGenStats
{
  std::size_t total_rows = 0;
  std::size_t solved_patterns = 0;
  double elapsed_sec = 0.0;
};

class CaptabGenerator
{
 public:
  static std::vector<double> parseSpacingRatios(const std::string& csv_text);

  static std::vector<CaptabSection> generateSections(const FieldStack& stack,
                                                     const CaptabOptions& options,
                                                     CaptabGenStats* out_stats = nullptr);

  static void writeStream(const std::vector<CaptabSection>& sections, std::ostream& os);

  // End-to-end generation + PatternGrid round-trip verification + atomic file write
  static CaptabGenStats generateToFile(const FieldStack& stack,
                                       const CaptabOptions& options,
                                       const std::string& output_path);
};

}  // namespace ircx::field_solver
