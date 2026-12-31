// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "SdcTrace.hpp"
#include "json.hpp"

namespace ista {

inline nlohmann::json traceToJson(const SdcTrace& trace)
{
  nlohmann::json root;
  root["enabled"] = trace.enabled;
  root["mode"] = trace.mode;
  root["aborted"] = trace.aborted;

  nlohmann::json records = nlohmann::json::array();
  for (const SdcTraceRecord& record : trace.records) {
    nlohmann::json entry;
    entry["ordinal"] = record.ordinal;
    entry["source_offset"] = record.source_offset;
    entry["source_file"] = record.source_file;
    entry["line"] = record.line;
    entry["command"] = record.command;
    entry["raw"] = record.raw;
    nlohmann::json options = nlohmann::json::array();
    for (const SdcParsedOption& option : record.options_parsed)
      options.push_back({{"name", option.name}, {"value", option.value}, {"is_switch", option.is_switch}});
    entry["options_parsed"] = std::move(options);
    entry["selector_exprs"] = record.selector_exprs;
    nlohmann::json resolutions = nlohmann::json::array();
    for (const SdcSelectorResolution& resolution : record.selector_resolutions) {
      nlohmann::json objects = nlohmann::json::array();
      for (const std::string& object : resolution.resolved_objects)
        objects.push_back(object);
      resolutions.push_back({{"selector_expr", resolution.selector_expr},
                             {"resolved_objects", std::move(objects)},
                             {"resolved_count", resolution.resolved_count < 0 ? nlohmann::json(nullptr) : nlohmann::json(resolution.resolved_count)},
                             {"attribution", resolution.attribution}});
    }
    entry["selector_resolutions"] = std::move(resolutions);
    entry["resolved_objects"] = record.resolved_objects;
    entry["resolution_attribution"] = record.resolution_attribution;
    nlohmann::json applied_to = nlohmann::json::array();
    for (const SdcAppliedObject& object : record.applied_to)
      applied_to.push_back({{"type", object.type}, {"name", object.name}, {"role", object.role}});
    entry["applied_to"] = std::move(applied_to);
    entry["applied_to_attribution"] = record.applied_to_attribution;
    entry["applied_to_scope"] = record.applied_to_scope;
    entry["applied_to_wildcards"] = record.applied_to_wildcards;
    entry["execution_status"] = record.execution_status;
    entry["reason"] = record.reason;
    entry["uncertainty"] = record.uncertainty;
    entry["error"] = record.error;
    // -1 means "not captured"; emitted as null so a consumer never mistakes it
    // for a real zero (which is the EMPTY_MATCH fact).
    entry["resolved_count"] = record.resolved_count < 0 ? nlohmann::json(nullptr) : nlohmann::json(record.resolved_count);
    records.push_back(std::move(entry));
  }
  root["records"] = std::move(records);

  return root;
}

}  // namespace ista
