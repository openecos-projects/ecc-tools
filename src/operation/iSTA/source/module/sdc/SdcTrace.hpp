// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <string>
#include <vector>

namespace ista {

enum class SdcIgnoreReason
{
  kNone,
  kEmptyMatch,
  kInvalidStartpoint,
  kVirtualClock,
  kUnitMismatch
};

// Axis 1 - Execution Status.
namespace trace_status {
inline constexpr const char* kApplied = "APPLIED";
inline constexpr const char* kIgnored = "IGNORED";
inline constexpr const char* kRejected = "REJECTED";
inline constexpr const char* kNotExecuted = "NOT_EXECUTED";
inline constexpr const char* kUnknown = "UNKNOWN";
}  // namespace trace_status

// Axis 2 - Reason (why a command was rejected or ignored). Empty when the command applied.
namespace trace_reason {
inline constexpr const char* kNone = "";
inline constexpr const char* kNoHandler = "NO_HANDLER";
inline constexpr const char* kEmptyMatch = "EMPTY_MATCH";
inline constexpr const char* kVirtualClock = "VIRTUAL_CLOCK";
inline constexpr const char* kInvalidStartpoint = "INVALID_STARTPOINT";
inline constexpr const char* kUnitMismatch = "UNIT_MISMATCH";
inline constexpr const char* kParseError = "PARSE_ERROR";
inline constexpr const char* kOptionUnsupported = "OPTION_UNSUPPORTED";
inline constexpr const char* kExecutionError = "EXECUTION_ERROR";
}  // namespace trace_reason

// Why a command's outcome could not be established. Set only for UNKNOWN.
namespace trace_uncertainty {
inline constexpr const char* kNone = "";
// The error line carries several commands (`a; b` on one line) and Tcl reports
// only the line, so the failing one cannot be picked out.
inline constexpr const char* kSameLineAmbiguity = "SAME_LINE_AMBIGUITY";
// An earlier command may have stopped the file early (a bare `return`, `exit`,
// or a `source` whose target cannot be resolved), so reaching this one cannot
// be shown.
inline constexpr const char* kPossibleEarlyStop = "POSSIBLE_EARLY_STOP";
// The command lives in a nested `source`d file and which file the reported error
// belongs to cannot be determined.
inline constexpr const char* kNestedSource = "NESTED_SOURCE";
// The script does not parse past this point, so whether the command was reached
// is unknown.
inline constexpr const char* kParseError = "PARSE_ERROR";
// The command sits inside a conditional or loop body. Those bodies are not
// enumerated at top level, so nothing is claimed about them; this is used when
// a construct's own reachability is what is in doubt.
inline constexpr const char* kControlFlow = "CONTROL_FLOW";
}  // namespace trace_uncertainty

// Whether `resolved_objects` can be trusted for this command.
namespace trace_attribution {
inline constexpr const char* kProven = "PROVEN";
inline constexpr const char* kUnattributed = "UNATTRIBUTED";
inline constexpr const char* kNotApplicable = "NOT_APPLICABLE";
}  // namespace trace_attribution

// Only normal mode supports command tracing.
namespace trace_mode {
inline constexpr const char* kNormal = "normal";
inline constexpr const char* kIgnoreUnknown = "ignore_unknown_commands";
}  // namespace trace_mode

struct SdcParsedOption
{
  std::string name;
  std::string value;
  bool is_switch = false;
};

struct SdcSelectorResolution
{
  std::string selector_expr;
  std::vector<std::string> resolved_objects;
  long resolved_count = -1;
  std::string attribution;  // trace_attribution::k*
};

// A retained-model object written or erased by a constraint command. `role`
// distinguishes direct targets from sources, path endpoints and relation sides.
struct SdcAppliedObject
{
  std::string type;
  std::string name;
  std::string role;
};

struct SdcTraceRecord
{
  // Position within the enumeration of its own source file, 1-based. Together
  // with source_offset this identifies a command instance even when several
  // share a line.
  unsigned ordinal = 0;
  // Byte offset of the command's first character in its source file, 0-based.
  unsigned source_offset = 0;
  // File the command was read from. For a nested `source` this is the nested
  // file, so its line numbers stay meaningful.
  std::string source_file;
  // 1-based line within source_file.
  unsigned line = 0;
  std::string command;  // command name (first Tcl word)
  std::string raw;      // raw command text, whitespace-collapsed
  std::vector<SdcParsedOption> options_parsed;
  // Registered selector commands in the command's actual Tcl substitutions,
  // verbatim from source. Brace-quoted literals, escaped brackets and dynamic
  // command heads are not statically proven selectors.
  std::vector<std::string> selector_exprs;
  std::vector<SdcSelectorResolution> selector_resolutions;
  // Flattened names from the selector rows, in evaluation order, and only when
  // every row is PROVEN. UNATTRIBUTED never publishes command-level objects.
  std::vector<std::string> resolved_objects;
  std::string resolution_attribution = trace_attribution::kUnattributed;
  std::vector<SdcAppliedObject> applied_to;
  std::string applied_to_attribution = trace_attribution::kUnattributed;
  // OBJECTS, DESIGN_WIDE, CLOCK_DEFINITION, CLOCK_RELATION, PATH_PREDICATE,
  // TRANSITIVE_CLOSURE, NONE, UNBOUNDED_MUTATION, or empty when not applicable.
  std::string applied_to_scope;
  // Omitted wildcard sides for PATH_PREDICATE, e.g. {"from", "to"}.
  std::vector<std::string> applied_to_wildcards;
  // Set when the command itself reported UNATTRIBUTED. Later PROVEN evidence
  // must never silently upgrade such an explicit mark; a default UNATTRIBUTED,
  // which every constraint record starts with, stays upgradeable.
  bool applied_to_locked = false;

  // Applies an applied_to attribution. Once the record is locked, PROVEN
  // evidence is refused rather than applied. `apply` is false when an outer
  // rule (a higher-priority scope) forbids the change; the lock is only taken
  // when the mark is actually recorded.
  bool applyAppliedAttribution(const std::string& attribution, bool apply)
  {
    if (applied_to_locked && attribution == trace_attribution::kProven)
      return false;
    if (!apply)
      return false;
    applied_to_attribution = attribution;
    if (attribution == trace_attribution::kUnattributed)
      applied_to_locked = true;
    return true;
  }
  std::string execution_status;  // trace_status::k*
  std::string reason;            // trace_reason::k* ("" unless REJECTED or IGNORED)
  std::string uncertainty;       // trace_uncertainty::k* ("" unless UNKNOWN)
  std::string error;             // error message when REJECTED ("" otherwise)
  // Number of objects returned by the last selector evaluated for this command.
  // -1 = not captured. A captured 0 is a real empty result (including the
  // EMPTY_MATCH fact), never "not captured". See selector_resolutions for every
  // expression and its own count.
  long resolved_count = -1;
};

struct SdcTrace
{
  std::string mode;      // trace_mode::*
  bool aborted = false;  // script stopped at the first error
  std::vector<SdcTraceRecord> records;
  bool enabled = false;
};

}  // namespace ista
