// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <filesystem>
#include <vector>

#include "AnalysisResults.hpp"
#include "Design.hpp"
#include "PowerGrid.hpp"
#include "RunOutput.hpp"

namespace iemir {

void writeIRReport(const std::filesystem::path& path, const Design& design, const PowerGrid& grid, const Snapshot& snapshot);
void writeEMReport(const std::filesystem::path& path, const Design& design, const PowerGrid& grid, const Snapshot& snapshot,
                   const EMResult& em_result);
void writeEMSummary(const std::filesystem::path& path, const EMResult& em_result);
void writeSupplyCoverageReport(const std::filesystem::path& path, const SupplyCoverage& coverage);
void writeWindowHistoryReport(const std::filesystem::path& path, const std::vector<WindowSummaryRow>& history);

void writeSourceConnectionsDiagnostic(const std::filesystem::path& path, const std::vector<SourceContactRecord>& contacts);
void writeSolverDiagnostics(const std::filesystem::path& path, const std::vector<NetSolverDiagnostic>& diagnostics);
void writeSupplyGapsDiagnostic(const std::filesystem::path& path, const SupplyCoverage& coverage);

void writeIRDisplays(const std::filesystem::path& reporter_dir, const Design& design, const PowerGrid& grid,
                     const Snapshot& snapshot);
void writeEMDisplays(const std::filesystem::path& reporter_dir, const Design& design, const PowerGrid& grid,
                     const EMResult& em_result);

void publishAllOutputs(const RunOutput& output, const Design& design, const PowerGrid& grid,
                       const WindowAnalysisResult& ir_result, const EMResult& em_result);

}  // namespace iemir
