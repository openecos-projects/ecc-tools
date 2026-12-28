// SPDX-License-Identifier: MulanPSL-2.0
//
// Structured execution trace for the SDC fidelity harness (plan P1).
//
// A constraint is described by three orthogonal axes (plan §4.6). This header
// records the two axes that originate inside iSTA:
//
//   Axis 1 - Execution Status : APPLIED | REJECTED | NOT_EXECUTED
//   Axis 2 - Reason           : NO_HANDLER | EMPTY_MATCH | PARSE_ERROR |
//                               OPTION_UNSUPPORTED (empty when APPLIED)
//
// The third axis (Fidelity Verdict: PRESERVED/NORMALIZED/LOST/CHANGED/...)
// is computed independently by the Python comparator against the hand-written
// golden oracle; it is deliberately NOT produced here (plan §4.6, Appendix C).
//
// Capture strategy (plan §4.1 feasibility finding): in normal mode the loader
// uses Tcl_EvalFile/Tcl_EvalEx (a single call), so there is no per-command
// dispatcher loop to hook. Records are reconstructed after evaluation from a
// read-only command enumeration plus Tcl_GetErrorLine, which identifies the
// single command that failed. Commands before it ran (APPLIED), the command at
// it failed (REJECTED), and commands after it never ran (NOT_EXECUTED).

#pragma once

#include <string>
#include <vector>

namespace ista {

// Axis 1 - Execution Status.
namespace trace_status {
inline constexpr const char* kApplied = "APPLIED";
inline constexpr const char* kRejected = "REJECTED";
inline constexpr const char* kNotExecuted = "NOT_EXECUTED";
}  // namespace trace_status

// Axis 2 - Reason (why a command was rejected).
namespace trace_reason {
inline constexpr const char* kNone = "";
inline constexpr const char* kNoHandler = "NO_HANDLER";
inline constexpr const char* kEmptyMatch = "EMPTY_MATCH";
inline constexpr const char* kParseError = "PARSE_ERROR";
inline constexpr const char* kOptionUnsupported = "OPTION_UNSUPPORTED";
}  // namespace trace_reason

// Evaluation mode the trace was captured under (plan §4.1: fidelity pins the
// normal mode; the ignore-unknown mode behaves differently).
namespace trace_mode {
inline constexpr const char* kNormal = "normal";
inline constexpr const char* kIgnoreUnknown = "ignore_unknown_commands";
}  // namespace trace_mode

struct SdcTraceRecord
{
  unsigned line = 0;              // 1-based line of the command in the evaluated script
  std::string command;            // command name (first Tcl word), e.g. "set_load"
  std::string raw;                // raw command text, whitespace-collapsed
  std::string execution_status;   // trace_status::k*
  std::string reason;             // trace_reason::k* ("" when APPLIED)
  std::string error;              // error message when REJECTED ("" otherwise)
  long resolved_count = -1;       // resolved selector count; -1 = not captured
};

struct SdcTrace
{
  std::string mode;               // trace_mode::*
  bool aborted = false;           // script stopped at the first error (partial application)
  std::vector<SdcTraceRecord> records;
};

}  // namespace ista
