// SPDX-License-Identifier: MulanPSL-2.0

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>
#include <utility>

#include "SdcCommand.hpp"
#include "SdcError.hpp"
#include "SdcTraceContext.hpp"

namespace ista {
namespace {
std::string collapseWhitespace(const std::string& text)
{
  std::string out;
  bool pending = false;
  for (char c : text) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      pending = !out.empty();
    } else {
      if (pending) {
        out.push_back(' ');
        pending = false;
      }
      out.push_back(c);
    }
  }
  return out;
}

// Read the return options of this failure without evaluating another script
// or consulting the interpreter's global errorCode variable.
std::string classifyReason(Tcl_Interp* interp, std::string_view command)
{
  Tcl_Obj* options = Tcl_GetReturnOptions(interp, TCL_ERROR);
  Tcl_IncrRefCount(options);
  Tcl_Obj* key = Tcl_NewStringObj("-errorcode", -1);
  Tcl_IncrRefCount(key);
  Tcl_Obj* code = nullptr;
  Tcl_DictObjGet(nullptr, options, key, &code);
  int count = 0;
  Tcl_Obj** parts = nullptr;
  const char* reason = trace_reason::kExecutionError;
  if (code && Tcl_ListObjGetElements(nullptr, code, &count, &parts) == TCL_OK && count >= 3) {
    const auto field = [&](int index) { return std::string_view(Tcl_GetString(parts[index])); };
    if (field(0) == "TCL" && field(1) == "LOOKUP" && field(2) == "COMMAND")
      reason = trace_reason::kNoHandler;
    if (field(0) == sdc::kErrorDomain && field(2) == command) {
      if (field(1) == sdc::EmptySelection::code)
        reason = trace_reason::kEmptyMatch;
      else if (field(1) == sdc::InvalidOption::code)
        reason = trace_reason::kOptionUnsupported;
    }
  }
  Tcl_DecrRefCount(key);
  Tcl_DecrRefCount(options);
  return reason;
}

struct CommandSpan
{
  SdcTraceRecord record;
  unsigned end_line;
};

// Parse coordinates only. A source command in the text is never a reason to
// open another file. Tcl alone controls dispatch, substitutions and recursion.
struct Script
{
  Tcl_Obj* const* arguments = nullptr;
  SdcIgnoreReason ignored = SdcIgnoreReason::kNone;
  std::vector<CommandSpan> spans;
  size_t next = 0;
  size_t active = 0;
  std::string invoked;
  bool rejected = false;
  bool pending_completion = false;

  void index(const SdcTraceContext& context, const std::string& name, const std::string& text)
  {
    if (text.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
      return;
    const char* begin = text.data();
    const char* end = begin + text.size();
    unsigned line = 1;
    for (const char* cursor = begin; cursor < end;) {
      Tcl_Parse parse{};
      const int status = Tcl_ParseCommand(nullptr, cursor, static_cast<int>(end - cursor), 0, &parse);
      const char* start = parse.commandStart ? parse.commandStart : cursor;
      line += std::count(cursor, start, '\n');
      const char* stop = start + parse.commandSize;
      if (status != TCL_OK || parse.numWords > 0) {
        auto& [record, last] = spans.emplace_back();
        record.ordinal = spans.size();
        record.source_offset = start - begin;
        record.source_file = name;
        record.line = last = line;
        if (status == TCL_OK) {
          record.command.assign(parse.tokenPtr->start, parse.tokenPtr->size);
          const auto length = parse.commandSize - (stop[-1] == '\n' || stop[-1] == ';');
          const std::string source_command(start, length);
          record.raw = collapseWhitespace(source_command);
          context.prepareRecord(record, source_command);
          last += std::count(start, start + length, '\n');
        }
      }
      Tcl_FreeParse(&parse);
      if (status != TCL_OK || stop <= cursor)
        break;
      line += std::count(start, stop, '\n');
      cursor = stop;
    }
  }

  void read(const SdcTraceContext& context, const std::string& file)
  {
    std::error_code error;
    if (!std::filesystem::is_regular_file(file, error))
      return;
    std::ifstream input(file);
    if (input)
      index(context, file, std::string(std::istreambuf_iterator<char>(input), {}));
  }
};

void reject(SdcTraceRecord& record, Tcl_Interp* interp, std::string_view invoked = {})
{
  record.execution_status = trace_status::kRejected;
  record.error = Tcl_GetStringResult(interp);
  record.reason = record.command.empty() ? trace_reason::kParseError : classifyReason(interp, invoked);
  if (record.reason == trace_reason::kEmptyMatch) {
    // A rejected empty match applied nothing, so it resolves no objects and
    // records the captured zero rather than a selector count.
    record.resolved_objects.clear();
    record.resolved_count = 0;
  }
}

// One observer per evaluation. Only direct commands of the current file
// participate; substitutions and control-flow bodies are not separate rows.
constexpr auto kTraceKey = "ista.sdc.execution_trace";
class ExecutionTrace
{
 public:
  ExecutionTrace(Tcl_Interp* interp, const SdcCommand& commands, SdcTrace& result, const std::string& input, bool file)
      : _interp(interp),
        _result(result),
        _root(file ? input : "<sdc>"),
        _source(Tcl_FindCommand(interp, "::source", nullptr, TCL_GLOBAL_ONLY)),
        _context(interp, commands)
  {
    auto& root = _scripts.emplace_back();
    if (file)
      root.read(_context, input);
    else
      root.index(_context, "<sdc>", input);
    _previous = Tcl_GetAssocData(interp, kTraceKey, nullptr);
    Tcl_SetAssocData(interp, kTraceKey, nullptr, this);
    _token = Tcl_CreateObjTrace(interp, 0, 0, enter, this, nullptr);
  }

  ~ExecutionTrace()
  {
    Tcl_DeleteTrace(_interp, _token);
    if (_previous)
      Tcl_SetAssocData(_interp, kTraceKey, nullptr, _previous);
    else
      Tcl_DeleteAssocData(_interp, kTraceKey);
  }

  void noteIgnored(Tcl_Obj* const objv[], SdcIgnoreReason reason)
  {
    // Nested control-flow bodies have their own argument vector. Their
    // outcome must not be attributed to the enclosing Tcl command.
    if (!_scripts.empty() && _scripts.back().arguments == objv)
      _scripts.back().ignored = reason;
  }
  ExecutionTrace(const ExecutionTrace&) = delete;
  ExecutionTrace& operator=(const ExecutionTrace&) = delete;

  void finish(int code)
  {
    _result.aborted = code != TCL_OK;
    _context.clearCompletedInvocations();
    closeScript(code);
    if (_result.aborted && _result.records.empty()) {
      auto& error = _result.records.emplace_back();
      error.source_file = _root;
      error.line = Tcl_GetErrorLine(_interp);
      error.execution_status = trace_status::kRejected;
      error.error = Tcl_GetStringResult(_interp);
    }
  }

 private:
  static int enter(ClientData data, Tcl_Interp* interp, int level, const char* command, Tcl_Command token, int objc, Tcl_Obj* const objv[])
  {
    auto& self = *static_cast<ExecutionTrace*>(data);
    auto& script = self._scripts.back();
    // A direct row is a command at this script's own level whose text is the
    // next expected span. Substitutions, control-flow bodies and commands from
    // other levels are evidence for those rows, not rows themselves.
    const bool top = level == static_cast<int>(self._scripts.size());
    const bool direct = top && script.next < script.spans.size() && script.spans[script.next].record.raw == collapseWhitespace(command);
    if (!direct) {
      self._context.observeEnter(command, token, objc, objv);
      return TCL_OK;
    }
    auto& record = script.spans[script.next].record;
    ++script.next;
    script.active = self._result.records.size();
    script.arguments = objv;
    script.ignored = SdcIgnoreReason::kNone;
    script.invoked = Tcl_GetString(objv[0]);
    self._result.records.push_back(std::move(record));
    self._context.beginDirectCommand(self._result, script.active, std::string(command), token, objc, objv);
    // The callback runs when this command returns, before its caller resumes.
    // Only follow source invocations made by Tcl, with the resolved filename.
    if (token == self._source && (objc == 2 || objc == 4)) {
      self._scripts.emplace_back().read(self._context, Tcl_GetString(objv[objc - 1]));
      Tcl_NRAddCallback(interp, leaveSource, data, nullptr, nullptr, nullptr);
    } else {
      Tcl_NRAddCallback(interp, leave, data, nullptr, nullptr, nullptr);
    }
    return TCL_OK;
  }

  static int leave(ClientData data[], Tcl_Interp* interp, int code)
  {
    auto& self = *static_cast<ExecutionTrace*>(data[0]);
    auto& script = self._scripts.back();
    auto& record = self._result.records[script.active];
    self._context.endDirectCommand(self._result, script.active, code);
    script.arguments = nullptr;
    if (code == TCL_OK && script.ignored != SdcIgnoreReason::kNone) {
      record.execution_status = trace_status::kIgnored;
      // An ignored command applied nothing, so it publishes no resolution. The
      // empty-match fact is still a captured zero, and it stays consistent with
      // an empty resolved_objects.
      record.resolved_objects.clear();
      record.resolved_count = -1;
      record.resolution_attribution = trace_attribution::kUnattributed;
      switch (script.ignored) {
        case SdcIgnoreReason::kEmptyMatch:
          record.reason = trace_reason::kEmptyMatch;
          record.resolved_count = 0;
          record.resolution_attribution = trace_attribution::kProven;
          break;
        case SdcIgnoreReason::kVirtualClock:
          record.reason = trace_reason::kVirtualClock;
          break;
        case SdcIgnoreReason::kInvalidStartpoint:
          record.reason = trace_reason::kInvalidStartpoint;
          break;
        case SdcIgnoreReason::kUnitMismatch:
          record.reason = trace_reason::kUnitMismatch;
          break;
        case SdcIgnoreReason::kNone:
          break;
      }
    } else if (code == TCL_OK) {
      record.execution_status = trace_status::kApplied;
    } else if (code != TCL_ERROR) {
      // Tcl normalizes return, break and continue at the script boundary.
      // The final result and diagnostic are not available on dispatch exit.
      script.pending_completion = true;
    } else {
      script.rejected = true;
      reject(record, interp, script.invoked);
    }
    return code;
  }

  static int leaveSource(ClientData data[], Tcl_Interp*, int code)
  {
    auto& self = *static_cast<ExecutionTrace*>(data[0]);
    self.closeScript(code);
    return leave(data, self._interp, code);
  }

  // A failed substitution or missing command never reaches the entry hook.
  // Use Tcl's error location only for those residual records.
  void closeScript(int code)
  {
    auto& script = _scripts.back();
    if (script.pending_completion) {
      auto& record = _result.records[script.active];
      if (code == TCL_OK || code == TCL_RETURN) {
        record.execution_status = trace_status::kApplied;
      } else {
        script.rejected = true;
        reject(record, _interp, script.invoked);
      }
    }
    const unsigned line = code == TCL_ERROR ? Tcl_GetErrorLine(_interp) : 0;
    const auto covers = [line](const CommandSpan& span) { return span.record.line <= line && line <= span.end_line; };
    const auto count = std::count_if(script.spans.begin() + script.next, script.spans.end(), covers);
    for (size_t i = script.next; i < script.spans.size(); ++i) {
      auto& span = script.spans[i];
      auto& record = span.record;
      if (script.rejected) {
        record.execution_status = trace_status::kNotExecuted;
      } else if (covers(span) && count == 1) {
        reject(record, _interp);
      } else if (line && record.line > line) {
        record.execution_status = trace_status::kNotExecuted;
      } else {
        record.execution_status = trace_status::kUnknown;
        record.uncertainty = covers(span) ? trace_uncertainty::kSameLineAmbiguity : trace_uncertainty::kPossibleEarlyStop;
      }
      _result.records.push_back(std::move(record));
    }
    _scripts.pop_back();
  }

  Tcl_Interp* _interp;
  SdcTrace& _result;
  const std::string _root;
  Tcl_Command _source;
  ClientData _previous = nullptr;
  Tcl_Trace _token;
  std::vector<Script> _scripts;
  SdcTraceContext _context;
};
}  // namespace

void SdcCommand::traceIgnored(Tcl_Interp* interp, Tcl_Obj* const objv[], SdcIgnoreReason reason)
{
  if (auto* observer = static_cast<ExecutionTrace*>(Tcl_GetAssocData(interp, kTraceKey, nullptr)))
    observer->noteIgnored(objv, reason);
}

int SdcCommand::evaluate(const std::string& input, bool is_file)
{
  clearTrace();
  _trace.mode = trace_mode::kNormal;
  _trace.enabled = isTraceEnabled();
  const auto run
      = [&] { return is_file ? Tcl_EvalFile(_interp, input.c_str()) : Tcl_EvalEx(_interp, input.c_str(), static_cast<int>(input.size()), TCL_EVAL_GLOBAL); };
  int code;
  if (_trace.enabled) {
    ExecutionTrace observer(_interp, *this, _trace, input, is_file);
    code = run();
    observer.finish(code);
  } else {
    code = run();
  }
  if (code != TCL_OK)
    addError(Tcl_GetErrorLine(_interp), Tcl_GetStringResult(_interp));
  return code;
}
}  // namespace ista
