// SPDX-License-Identifier: MulanPSL-2.0
//
// Structured execution trace for the SDC fidelity harness (plan P1).
//
// A constraint is described by three orthogonal axes (plan §4.6). This header
// records the two axes that originate inside iSTA:
//
//   Axis 1 - Execution Status : APPLIED | REJECTED | NOT_EXECUTED | UNKNOWN
//   Axis 2 - Reason           : why a command was refused (empty otherwise)
//
// The third axis (Fidelity Verdict) is computed independently by the Python
// comparator against the hand-written golden oracle; it is deliberately NOT
// produced here (plan §4.6, Appendix C).
//
// WHY UNKNOWN EXISTS
// ------------------
// The loader evaluates a whole file with one Tcl_EvalFile call, so there is no
// per-command dispatcher to observe (plan §4.1). The trace is reconstructed
// afterwards from a read-only parse of the source. That reconstruction can
// *prove* some things and cannot prove others, and the difference is the whole
// point of this design:
//
//   REJECTED      - positively identified: it is the command the error names.
//   NOT_EXECUTED  - positively established: execution stopped before it.
//   APPLIED       - positively established: execution demonstrably reached it
//                   and completed it.
//   UNKNOWN       - nothing can be established. `uncertainty` says why.
//
// An UNKNOWN is never a pass. A consumer that treats UNKNOWN as APPLIED will
// certify constraints the tool may never have seen, which is exactly the failure
// this harness exists to catch.
//
// LOCATING A COMMAND
// ------------------
// Line numbers alone are not enough: Tcl allows `cmd1; cmd2` on one line, so
// two commands can share a line and an error reported at that line does not say
// which one failed. Every record therefore carries the command's ordinal in the
// enumeration and its byte offset in its own source file, plus the source file
// name so a nested `source` keeps its own coordinates.

#pragma once

#include <string>
#include <vector>

namespace ista {

// Axis 1 - Execution Status.
namespace trace_status {
inline constexpr const char* kApplied = "APPLIED";
inline constexpr const char* kRejected = "REJECTED";
inline constexpr const char* kNotExecuted = "NOT_EXECUTED";
inline constexpr const char* kUnknown = "UNKNOWN";
}  // namespace trace_status

// Axis 2 - Reason (why a command was rejected). Empty when the command applied.
namespace trace_reason {
inline constexpr const char* kNone = "";
inline constexpr const char* kNoHandler = "NO_HANDLER";
inline constexpr const char* kEmptyMatch = "EMPTY_MATCH";
inline constexpr const char* kParseError = "PARSE_ERROR";
inline constexpr const char* kOptionUnsupported = "OPTION_UNSUPPORTED";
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

// Evaluation mode the trace was captured under (plan §4.1: fidelity pins the
// normal mode; the ignore-unknown mode behaves differently).
namespace trace_mode {
inline constexpr const char* kNormal = "normal";
inline constexpr const char* kIgnoreUnknown = "ignore_unknown_commands";
}  // namespace trace_mode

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
  std::string command;           // command name (first Tcl word)
  std::string raw;               // raw command text, whitespace-collapsed
  std::string execution_status;  // trace_status::k*
  std::string reason;            // trace_reason::k* ("" unless REJECTED)
  std::string uncertainty;       // trace_uncertainty::k* ("" unless UNKNOWN)
  std::string error;             // error message when REJECTED ("" otherwise)
  // Resolved selector count; -1 = not captured. A captured 0 is the EMPTY_MATCH
  // fact and must not be confused with "not captured".
  long resolved_count = -1;
};

struct SdcTrace
{
  std::string mode;      // trace_mode::*
  bool aborted = false;  // script stopped at the first error
  std::vector<SdcTraceRecord> records;
};

}  // namespace ista
