// SPDX-License-Identifier: MulanPSL-2.0

#include "SdcTraceContext.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <string_view>
#include <utility>

#include "SdcCommand.hpp"

namespace ista {
namespace {

constexpr const char* kContextKey = "ista.sdc.trace_context";
void deleteContextPlaceholder(ClientData, Tcl_Interp*)
{
}

std::string collapseWhitespace(std::string_view text)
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

std::string normalizeCommand(std::string_view command)
{
  while (command.starts_with("::"))
    command.remove_prefix(2);
  return std::string(command);
}

struct ParsedComponent
{
  int type = 0;
  std::string text;
};

struct ParsedWord
{
  int type = 0;
  std::string text;
  std::vector<ParsedComponent> components;
};

void collectComponents(const Tcl_Parse& parse, int& index, int count, std::vector<ParsedComponent>& out)
{
  for (int component = 0; component < count; ++component) {
    const Tcl_Token* token = &parse.tokenPtr[index++];
    out.push_back({token->type, std::string(token->start, static_cast<std::size_t>(token->size))});
    collectComponents(parse, index, token->numComponents, out);
  }
}

bool parseWords(const std::string& source, std::vector<ParsedWord>& words)
{
  if (source.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    return false;
  Tcl_Parse parse{};
  const int status = Tcl_ParseCommand(nullptr, source.data(), static_cast<int>(source.size()), 0, &parse);
  if (status != TCL_OK) {
    Tcl_FreeParse(&parse);
    return false;
  }
  int index = 0;
  words.reserve(static_cast<std::size_t>(parse.numWords));
  for (int word = 0; word < parse.numWords; ++word) {
    const Tcl_Token* token = &parse.tokenPtr[index++];
    ParsedWord parsed;
    parsed.type = token->type;
    parsed.text.assign(token->start, static_cast<std::size_t>(token->size));
    collectComponents(parse, index, token->numComponents, parsed.components);
    words.push_back(std::move(parsed));
  }
  Tcl_FreeParse(&parse);
  return true;
}

bool literalCommandName(const ParsedWord& word, std::string& name)
{
  if (word.components.size() != 1 || word.components.front().type != TCL_TOKEN_TEXT)
    return false;
  name = normalizeCommand(word.components.front().text);
  return !name.empty();
}

struct Expression
{
  std::string text;
  std::string command;
  std::string raw_command;
  std::size_t word_index = 0;
  bool entire_word = false;
  bool command_known = false;
  std::vector<Expression> nested;
};

bool parseCommandName(const std::string& source, std::string& command)
{
  std::vector<ParsedWord> words;
  if (!parseWords(source, words) || words.empty())
    return false;
  return literalCommandName(words.front(), command);
}

bool extractExpressions(const std::string& source, std::vector<Expression>& expressions, bool& uncertain, int depth = 0)
{
  if (depth > 64)
    return false;
  std::vector<ParsedWord> words;
  if (!parseWords(source, words))
    return false;
  for (std::size_t word_index = 0; word_index < words.size(); ++word_index) {
    const ParsedWord& word = words[word_index];
    std::vector<const ParsedComponent*> commands;
    for (const ParsedComponent& component : word.components) {
      if (component.type == TCL_TOKEN_COMMAND)
        commands.push_back(&component);
    }
    for (const ParsedComponent* command_token : commands) {
      Expression expression;
      expression.text = command_token->text;
      expression.word_index = word_index;
      expression.entire_word = word.type != TCL_TOKEN_EXPAND_WORD && word.components.size() == 1;
      if (expression.text.size() < 2 || expression.text.front() != '[' || expression.text.back() != ']')
        continue;
      expression.raw_command = expression.text.substr(1, expression.text.size() - 2);
      expression.command_known = parseCommandName(expression.raw_command, expression.command);
      if (!expression.command_known) {
        expression.command.clear();
        uncertain = true;
      }
      if (!extractExpressions(expression.raw_command, expression.nested, uncertain, depth + 1))
        uncertain = true;
      expressions.push_back(std::move(expression));
    }
  }
  return true;
}

struct BindingStep
{
  std::size_t word_index = 0;
  bool entire_word = false;
  bool selector = false;
  std::string command;
  std::string raw_command;
};

struct SelectorExpression
{
  std::string text;
  std::string command;
  std::vector<BindingStep> path;
  bool direct_self = false;
};

void collectSelectorExpressions(const std::vector<Expression>& expressions, const SdcCommand& commands, std::vector<BindingStep>& path,
                                std::vector<SelectorExpression>& out, bool& uncertain)
{
  for (const Expression& expression : expressions) {
    if (!expression.command_known) {
      uncertain = true;
      collectSelectorExpressions(expression.nested, commands, path, out, uncertain);
      continue;
    }
    BindingStep step{expression.word_index, expression.entire_word, commands.isSelectorCommand(expression.command), expression.command,
                     collapseWhitespace(expression.raw_command)};
    path.push_back(std::move(step));
    collectSelectorExpressions(expression.nested, commands, path, out, uncertain);
    if (commands.isSelectorCommand(expression.command))
      out.push_back({expression.text, expression.command, path, false});
    path.pop_back();
  }
}

bool parseSelectorExpressions(const std::string& source, const SdcCommand& commands, std::vector<SelectorExpression>& out, bool& uncertain)
{
  std::vector<Expression> expressions;
  if (!extractExpressions(source, expressions, uncertain))
    return false;

  std::vector<BindingStep> path;
  collectSelectorExpressions(expressions, commands, path, out, uncertain);
  std::vector<ParsedWord> words;
  if (!parseWords(source, words) || words.empty())
    return false;
  std::string direct_command;
  if (!literalCommandName(words.front(), direct_command)) {
    // A dynamic command head (`$cmd ...`) could resolve to a registered
    // selector, but that cannot be proven from source text alone.
    uncertain = true;
    return true;
  }
  if (commands.isSelectorCommand(direct_command))
    out.push_back({source, direct_command, {}, true});
  return true;
}

}  // namespace

struct SdcTraceContext::Invocation
{
  std::string command;
  std::string raw_command;
  int objc = 0;
  bool selector = false;
  std::vector<Tcl_Obj*> arguments;
  Tcl_Obj* result = nullptr;
  bool success = false;
  bool done = false;

  ~Invocation()
  {
    for (Tcl_Obj* argument : arguments)
      Tcl_DecrRefCount(argument);
    if (result != nullptr)
      Tcl_DecrRefCount(result);
  }
};

struct SdcTraceContext::ActiveCommand
{
  SdcTrace* trace = nullptr;
  std::size_t record_index = 0;
  std::string command;
  std::string source;
  bool selector = false;
  int objc = 0;
  std::vector<Tcl_Obj*> arguments;

  ~ActiveCommand()
  {
    for (Tcl_Obj* argument : arguments)
      Tcl_DecrRefCount(argument);
  }
};

SdcTraceContext::SdcTraceContext(Tcl_Interp* interp, const SdcCommand& commands) : _interp(interp), _commands(commands)
{
  _previous = static_cast<SdcTraceContext*>(Tcl_GetAssocData(_interp, kContextKey, nullptr));
  Tcl_SetAssocData(_interp, kContextKey, deleteContextPlaceholder, this);
}

SdcTraceContext::~SdcTraceContext()
{
  Tcl_SetAssocData(_interp, kContextKey, deleteContextPlaceholder, _previous);
}

SdcTraceContext* SdcTraceContext::current(Tcl_Interp* interp)
{
  return static_cast<SdcTraceContext*>(Tcl_GetAssocData(interp, kContextKey, nullptr));
}

namespace {
int scopePriority(const std::string& scope)
{
  if (scope == "UNBOUNDED_MUTATION")
    return 7;
  if (scope == "DESIGN_WIDE")
    return 6;
  if (scope == "PATH_PREDICATE")
    return 5;
  if (scope == "CLOCK_RELATION")
    return 4;
  if (scope == "TRANSITIVE_CLOSURE")
    return 3;
  if (scope == "CLOCK_DEFINITION")
    return 2;
  if (scope == "OBJECTS")
    return 1;
  return 0;
}
}  // namespace

void SdcTraceContext::recordResult(Tcl_Interp* interp, const char* command, int objc, Tcl_Obj* const objv[], Tcl_Obj* result)
{
  if (SdcTraceContext* context = current(interp))
    context->recordInvocationResult(command, objc, objv, result);
}

bool SdcTraceContext::isCapturing(Tcl_Interp* interp)
{
  return current(interp) != nullptr;
}

void SdcTraceContext::recordInvocationResult(const char* command, int objc, Tcl_Obj* const objv[], Tcl_Obj* result)
{
  const std::string invoked = normalizeCommand(command);
  for (auto invocation = _invocations.rbegin(); invocation != _invocations.rend(); ++invocation) {
    if ((*invocation)->command != invoked || (*invocation)->objc != objc || (*invocation)->result != nullptr)
      continue;
    bool same_arguments = true;
    for (int index = 0; index < objc; ++index)
      same_arguments = same_arguments && (*invocation)->arguments[static_cast<std::size_t>(index)] == objv[index];
    if (!same_arguments)
      continue;
    (*invocation)->result = result;
    if (result != nullptr)
      Tcl_IncrRefCount(result);
    (*invocation)->success = result != nullptr;
    return;
  }
}

void SdcTraceContext::recordParsedOptions(Tcl_Interp* interp, const char* command, int objc, Tcl_Obj* const objv[], const std::vector<SdcParsedOption>& options)
{
  if (SdcTraceContext* context = current(interp))
    context->recordOptions(command, objc, objv, options);
}

void SdcTraceContext::recordAppliedTo(Tcl_Interp* interp, const char* command, int objc, Tcl_Obj* const objv[], const std::vector<SdcAppliedObject>& objects,
                                      const std::string& scope, const std::vector<std::string>& wildcards)
{
  if (SdcTraceContext* context = current(interp))
    context->recordAppliedObjects(command, objc, objv, objects, scope, wildcards);
}

void SdcTraceContext::markAppliedTo(Tcl_Interp* interp, const char* command, int objc, Tcl_Obj* const objv[], const std::string& attribution,
                                    const std::string& scope, const std::vector<std::string>& wildcards)
{
  if (SdcTraceContext* context = current(interp))
    context->markAppliedObjects(command, objc, objv, attribution, scope, wildcards);
}

void SdcTraceContext::markAppliedObjects(const char* command, int objc, Tcl_Obj* const objv[], const std::string& attribution, const std::string& scope,
                                         const std::vector<std::string>& wildcards)
{
  const std::string invoked = normalizeCommand(command);
  for (auto active = _active_commands.rbegin(); active != _active_commands.rend(); ++active) {
    if ((*active)->command != invoked || (*active)->objc != objc)
      continue;
    bool same_arguments = true;
    for (int index = 0; index < objc; ++index)
      same_arguments = same_arguments && (*active)->arguments[static_cast<std::size_t>(index)] == objv[index];
    if (!same_arguments)
      continue;
    SdcTraceRecord& record = (*active)->trace->records[(*active)->record_index];
    const bool apply = record.applied_to_attribution != trace_attribution::kProven || record.applied_to.empty()
                       || scopePriority(scope) > scopePriority(record.applied_to_scope);
    record.applyAppliedAttribution(attribution, apply);
    if (record.applied_to_scope.empty() || scopePriority(scope) > scopePriority(record.applied_to_scope))
      record.applied_to_scope = scope;
    for (const std::string& wildcard : wildcards) {
      if (std::find(record.applied_to_wildcards.begin(), record.applied_to_wildcards.end(), wildcard) == record.applied_to_wildcards.end())
        record.applied_to_wildcards.push_back(wildcard);
    }
    return;
  }
}

void SdcTraceContext::recordAppliedObjects(const char* command, int objc, Tcl_Obj* const objv[], const std::vector<SdcAppliedObject>& objects,
                                           const std::string& scope, const std::vector<std::string>& wildcards)
{
  const std::string invoked = normalizeCommand(command);
  ActiveCommand* matched = nullptr;
  for (auto active = _active_commands.rbegin(); active != _active_commands.rend(); ++active) {
    if ((*active)->command != invoked || (*active)->objc != objc)
      continue;
    bool same_arguments = true;
    for (int index = 0; index < objc; ++index)
      same_arguments = same_arguments && (*active)->arguments[static_cast<std::size_t>(index)] == objv[index];
    if (same_arguments) {
      matched = active->get();
      break;
    }
  }
  if (matched == nullptr || matched->record_index >= matched->trace->records.size())
    return;
  SdcTraceRecord& record = matched->trace->records[matched->record_index];
  for (const SdcAppliedObject& object : objects) {
    const auto duplicate = std::find_if(record.applied_to.begin(), record.applied_to.end(), [&](const SdcAppliedObject& existing) {
      return existing.type == object.type && existing.name == object.name && existing.role == object.role;
    });
    if (duplicate == record.applied_to.end())
      record.applied_to.push_back(object);
  }
  const int current_priority = record.applied_to_scope.empty() ? 0 : scopePriority(record.applied_to_scope);
  if (scopePriority(scope) > current_priority)
    record.applied_to_scope = scope;
  for (const std::string& wildcard : wildcards) {
    if (std::find(record.applied_to_wildcards.begin(), record.applied_to_wildcards.end(), wildcard) == record.applied_to_wildcards.end())
      record.applied_to_wildcards.push_back(wildcard);
  }
  if (record.applied_to_attribution != trace_attribution::kProven)
    record.applyAppliedAttribution(trace_attribution::kProven, true);
}

void SdcTraceContext::prepareRecord(SdcTraceRecord& record, const std::string& source) const
{
  std::vector<SelectorExpression> expressions;
  bool uncertain = false;
  if (!parseSelectorExpressions(source, _commands, expressions, uncertain)) {
    record.selector_exprs.clear();
    record.selector_resolutions.clear();
    record.resolved_objects.clear();
    record.resolution_attribution = trace_attribution::kUnattributed;
    record.applied_to_attribution = trace_attribution::kUnattributed;
    return;
  }
  for (const SelectorExpression& expression : expressions) {
    record.selector_exprs.push_back(expression.text);
    record.selector_resolutions.push_back({expression.text, {}, -1, trace_attribution::kUnattributed});
  }
  record.resolution_attribution = expressions.empty() && !uncertain ? trace_attribution::kNotApplicable : trace_attribution::kUnattributed;
  record.applied_to_attribution
      = record.command.empty() || _commands.isConstraintCommand(record.command) ? trace_attribution::kUnattributed : trace_attribution::kNotApplicable;
}

void SdcTraceContext::observeEnter(const char* command, Tcl_Command token, int objc, Tcl_Obj* const objv[])
{
  if (objc <= 0 || command == nullptr)
    return;
  clearFailedInvocations();
  auto invocation = std::make_unique<Invocation>();
  invocation->command = normalizeCommand(Tcl_GetString(objv[0]));
  invocation->selector = _commands.isSelectorInvocation(invocation->command, token);
  invocation->raw_command = collapseWhitespace(command);
  invocation->objc = objc;
  invocation->arguments.reserve(static_cast<std::size_t>(objc));
  for (int index = 0; index < objc; ++index) {
    Tcl_IncrRefCount(objv[index]);
    invocation->arguments.push_back(objv[index]);
  }
  Invocation* pending = invocation.get();
  _invocations.push_back(std::move(invocation));
  Tcl_NRAddCallback(_interp, leaveInvocation, this, pending, nullptr, nullptr);
}

int SdcTraceContext::leaveInvocation(ClientData data[], Tcl_Interp* interp, int code)
{
  (void) data[0];
  auto& invocation = *static_cast<Invocation*>(data[1]);
  invocation.done = true;
  if (code == TCL_OK || code == TCL_RETURN) {
    // recordResult already captured the authoritative object from inside the
    // command; Tcl may reset its own result before this callback runs.
    if (invocation.result == nullptr) {
      invocation.result = Tcl_GetObjResult(interp);
      Tcl_IncrRefCount(invocation.result);
    }
    invocation.success = true;
  }
  return code;
}

void SdcTraceContext::recordOptions(const char* command, int objc, Tcl_Obj* const objv[], const std::vector<SdcParsedOption>& options)
{
  const std::string invoked = normalizeCommand(command);
  for (auto active = _active_commands.rbegin(); active != _active_commands.rend(); ++active) {
    if ((*active)->command != invoked || (*active)->objc != objc)
      continue;
    bool same_arguments = true;
    for (int index = 0; index < objc; ++index)
      same_arguments = same_arguments && (*active)->arguments[static_cast<std::size_t>(index)] == objv[index];
    if (!same_arguments)
      continue;
    if ((*active)->record_index >= (*active)->trace->records.size())
      return;
    (*active)->trace->records[(*active)->record_index].options_parsed = options;
    return;
  }
}

void SdcTraceContext::beginDirectCommand(SdcTrace& trace, std::size_t record_index, const std::string& source, Tcl_Command token, int objc,
                                         Tcl_Obj* const objv[])
{
  if (record_index >= trace.records.size())
    return;
  auto active = std::make_unique<ActiveCommand>();
  active->trace = &trace;
  active->record_index = record_index;
  active->command = normalizeCommand(Tcl_GetString(objv[0]));
  active->source = source;
  active->selector = _commands.isSelectorInvocation(active->command, token);
  active->objc = objc;
  active->arguments.reserve(static_cast<std::size_t>(objc));
  for (int index = 0; index < objc; ++index) {
    Tcl_IncrRefCount(objv[index]);
    active->arguments.push_back(objv[index]);
  }
  _active_commands.push_back(std::move(active));
  attributeSelectors(trace.records[record_index], source, objc, objv);
  clearCompletedInvocations();
}

void SdcTraceContext::endDirectCommand(SdcTrace& trace, std::size_t record_index, int code)
{
  for (auto active = _active_commands.rbegin(); active != _active_commands.rend(); ++active) {
    if ((*active)->trace != &trace || (*active)->record_index != record_index)
      continue;
    if ((code == TCL_OK || code == TCL_RETURN) && (*active)->selector) {
      bindDirectSelector(trace.records[record_index], (*active)->source, code);
    }
    _active_commands.erase(std::next(active).base());
    break;
  }
  clearCompletedInvocations();
}

void SdcTraceContext::clearCompletedInvocations()
{
  std::erase_if(_invocations, [](const std::unique_ptr<Invocation>& invocation) { return invocation->done; });
}

void SdcTraceContext::clearFailedInvocations()
{
  std::erase_if(_invocations, [](const std::unique_ptr<Invocation>& invocation) { return invocation->done && !invocation->success; });
}

void SdcTraceContext::attributeSelectors(SdcTraceRecord& record, const std::string& source, int objc, Tcl_Obj* const objv[]) const
{
  std::vector<SelectorExpression> expressions;
  bool uncertain = false;
  if (!parseSelectorExpressions(source, _commands, expressions, uncertain)) {
    record.resolution_attribution = trace_attribution::kUnattributed;
    record.resolved_objects.clear();
    return;
  }
  record.selector_exprs.clear();
  record.selector_resolutions.clear();
  record.resolved_objects.clear();
  record.resolved_count = -1;
  for (const SelectorExpression& expression : expressions) {
    record.selector_exprs.push_back(expression.text);
    record.selector_resolutions.push_back({expression.text, {}, -1, trace_attribution::kUnattributed});
  }
  if (expressions.empty()) {
    record.resolution_attribution = uncertain ? trace_attribution::kUnattributed : trace_attribution::kNotApplicable;
    return;
  }

  bool all_proven = true;
  std::vector<const Invocation*> used_invocations;
  for (std::size_t expression_index = 0; expression_index < expressions.size(); ++expression_index) {
    const SelectorExpression& expression = expressions[expression_index];
    if (expression.direct_self) {
      all_proven = false;
      continue;
    }
    int current_argc = objc;
    Tcl_Obj* const* current_argv = objv;
    const Invocation* final_invocation = nullptr;
    bool proven = !expression.path.empty();
    for (const BindingStep& step : expression.path) {
      if (!proven || !step.entire_word || step.word_index >= static_cast<std::size_t>(current_argc)) {
        proven = false;
        break;
      }
      Tcl_Obj* expected_result = current_argv[step.word_index];
      const Invocation* match = nullptr;
      for (const auto& invocation : _invocations) {
        if (!invocation->success || invocation->result != expected_result || invocation->command != step.command || invocation->raw_command != step.raw_command)
          continue;
        if (step.selector && !invocation->selector)
          continue;
        if (std::find(used_invocations.begin(), used_invocations.end(), invocation.get()) != used_invocations.end())
          continue;
        if (match != nullptr) {
          match = nullptr;
          break;
        }
        match = invocation.get();
      }
      if (match == nullptr) {
        proven = false;
        break;
      }
      final_invocation = match;
      current_argc = match->objc;
      current_argv = match->arguments.data();
    }
    if (!proven || final_invocation == nullptr) {
      all_proven = false;
      continue;
    }
    Tcl_Obj* copy = Tcl_DuplicateObj(final_invocation->result);
    Tcl_IncrRefCount(copy);
    const bool is_list = copy->typePtr == Tcl_GetObjType("list");
    int count = 0;
    Tcl_Obj** elements = nullptr;
    const bool list_result = !is_list || Tcl_ListObjGetElements(nullptr, copy, &count, &elements) == TCL_OK;
    std::vector<std::string> resolved_objects;
    if (list_result) {
      if (is_list) {
        resolved_objects.reserve(static_cast<std::size_t>(count));
        for (int index = 0; index < count; ++index)
          resolved_objects.emplace_back(Tcl_GetString(elements[index]));
      } else if (const char* text = Tcl_GetString(copy); *text != '\0') {
        resolved_objects.emplace_back(text);
      }
    }
    Tcl_DecrRefCount(copy);
    if (!list_result) {
      all_proven = false;
      continue;
    }
    record.selector_resolutions[expression_index] = {expression.text, resolved_objects, static_cast<long>(resolved_objects.size()), trace_attribution::kProven};
    used_invocations.push_back(final_invocation);
  }
  if (!all_proven || uncertain) {
    record.resolution_attribution = trace_attribution::kUnattributed;
    record.resolved_objects.clear();
    return;
  }
  record.resolution_attribution = trace_attribution::kProven;
  for (const SdcSelectorResolution& resolution : record.selector_resolutions)
    record.resolved_objects.insert(record.resolved_objects.end(), resolution.resolved_objects.begin(), resolution.resolved_objects.end());
  // The command-level count is the number of objects it resolved, so it always
  // matches resolved_objects. Per-selector counts stay on their own rows.
  record.resolved_count = static_cast<long>(record.resolved_objects.size());
}

void SdcTraceContext::bindDirectSelector(SdcTraceRecord& record, const std::string& source, int code) const
{
  std::vector<SelectorExpression> expressions;
  bool uncertain = false;
  if (!parseSelectorExpressions(source, _commands, expressions, uncertain))
    return;
  const auto direct = std::find_if(expressions.begin(), expressions.end(), [](const SelectorExpression& expression) { return expression.direct_self; });
  if (direct == expressions.end())
    return;
  const auto resolution = std::find_if(record.selector_resolutions.begin(), record.selector_resolutions.end(),
                                       [&](const SdcSelectorResolution& candidate) { return candidate.selector_expr == source; });
  if (resolution == record.selector_resolutions.end())
    return;
  if (code != TCL_OK && code != TCL_RETURN)
    return;
  Tcl_Obj* copy = Tcl_DuplicateObj(Tcl_GetObjResult(_interp));
  Tcl_IncrRefCount(copy);
  const bool is_list = copy->typePtr == Tcl_GetObjType("list");
  int count = 0;
  Tcl_Obj** elements = nullptr;
  std::vector<std::string> objects;
  const bool list_result = !is_list || Tcl_ListObjGetElements(nullptr, copy, &count, &elements) == TCL_OK;
  if (list_result) {
    if (is_list) {
      objects.reserve(static_cast<std::size_t>(count));
      for (int index = 0; index < count; ++index)
        objects.emplace_back(Tcl_GetString(elements[index]));
    } else if (const char* text = Tcl_GetString(copy); *text != '\0') {
      objects.emplace_back(text);
    }
  }
  Tcl_DecrRefCount(copy);
  if (!list_result)
    return;
  *resolution = {source, objects, static_cast<long>(objects.size()), trace_attribution::kProven};
  record.resolved_objects.clear();
  bool all_proven = !uncertain;
  for (const SdcSelectorResolution& row : record.selector_resolutions) {
    all_proven = all_proven && row.attribution == trace_attribution::kProven;
    record.resolved_objects.insert(record.resolved_objects.end(), row.resolved_objects.begin(), row.resolved_objects.end());
  }
  record.resolution_attribution = all_proven ? trace_attribution::kProven : trace_attribution::kUnattributed;
  if (all_proven)
    record.resolved_count = static_cast<long>(record.resolved_objects.size());
  else {
    record.resolved_objects.clear();
    record.resolved_count = -1;
  }
}

}  // namespace ista
