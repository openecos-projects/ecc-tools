// SPDX-License-Identifier: MulanPSL-2.0
//
// JSON projection of the structured execution trace (plan P1/P2).
//
// Kept separate from SdcTrace.hpp so SdcCommand.hpp - which is included across
// the whole engine - does not pull in the JSON library. The fidelity harness
// consumes two JSON documents produced by iSTA: this trace (what iSTA did) and
// the retained-model dump (what iSTA kept). Neither is Tcl, so the Python side
// never needs a Tcl parser (plan §5).

#pragma once

#include "SdcTrace.hpp"
#include "json.hpp"

namespace ista {

inline nlohmann::json traceToJson(const SdcTrace& trace)
{
  nlohmann::json root;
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
