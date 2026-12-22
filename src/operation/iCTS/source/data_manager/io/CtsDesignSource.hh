// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "Wrapper.hh"
#include "adapter/sdc/clock_trace/ClockTrace.hh"
#include "CtsGeometrySource.hh"
#include "CtsConnectionSource.hh"
#include "CtsTimingSource.hh"

namespace icts {

// Owned LEF facts for comparing replacement masters. A terminal with an
// unrepresentable shape (e.g. VIA geometry) is never resize-compatible.
struct ClockMasterPin
{
  int direction;
  int use;
  bool signal;
  std::optional<std::multiset<std::tuple<std::string, int, int, int, int>>> shapes;
};

struct ClockMaster
{
  int width;
  int height;
  bool core;
  std::map<std::string, ClockMasterPin> pins;
};

// A backend supplies the existing CTS models and query results. It owns no
// CTS algorithm state; its database must outlive the active CTS session.
// Source configuration and Liberty data stay fixed during a session. Queries
// return validated values in the units documented by Wrapper, or nullopt.
class CtsDesignSource : public CtsGeometrySource, public CtsTimingSource, public CtsConnectionSource
{
 public:
  virtual ~CtsDesignSource() = default;

  virtual auto clockMaster(const std::string& name) const -> std::optional<ClockMaster> = 0;
  virtual auto clockMasterNames() const -> std::vector<std::string> = 0;
  virtual auto workerCount() const noexcept -> int = 0;
  virtual auto isDesignReady() const noexcept -> bool = 0;
  virtual auto isLayoutReady() const noexcept -> bool = 0;
  virtual auto readClockData(const std::string& work_dir) const -> SdcClockData = 0;
  virtual auto findLibertyCell(const std::string& master) const -> eccdb::LibCell* = 0;
  virtual auto hasSignalTrunk(const std::string& name) const -> bool = 0;
  virtual auto isPreexistingRoutedNet(const std::string& name) const -> bool = 0;
  virtual auto queryDbUnit() const -> std::optional<int32_t> = 0;
  virtual auto withinCore(int32_t x, int32_t y) const -> std::optional<bool> = 0;
  virtual auto queryInstGeometry(const std::string& name) const -> std::optional<WrapperCellGeometry> = 0;
  virtual auto collectLogicCellGeometries() const -> std::vector<WrapperCellGeometry> = 0;
  virtual auto queryCellHeightUm(const std::string& master) const -> std::optional<double> = 0;
  virtual auto queryCellAreaUm2(const std::string& master) const -> std::optional<double> = 0;
  virtual auto queryWireResistance(int layer, double length_um, std::optional<double> width_um) const -> std::optional<double> = 0;
  virtual auto queryWireCapacitanceProfile(int layer, double length_um, std::optional<double> width_um) const
      -> std::optional<Wrapper::WireCapacitanceProfile> = 0;
  virtual auto traceSdcClocks(const SdcClockTraceInput& input) const -> ClockTraceBuild = 0;
  virtual auto readTraceClockTargets(Design& design, const std::vector<ClockTraceClockTarget>& targets) -> bool = 0;
  virtual auto writeClocks(Design& design, const std::vector<Clock*>& clocks, const ClockWireTechnology* technology = nullptr,
                           std::span<const FastStaParasiticNetFact> routes = {}, Wrapper* wrapper = nullptr) -> WrapperWriteSummary = 0;
};

}  // namespace icts
