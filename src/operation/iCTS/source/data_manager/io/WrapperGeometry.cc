// SPDX-License-Identifier: MulanPSL-2.0
#include "CtsDesignSource.hh"
#include "design/Inst.hh"
#include "design/Pin.hh"

namespace icts {

auto Wrapper::collectLogicCellGeometries() const -> std::vector<WrapperCellGeometry>
{
  return _source ? _source->collectLogicCellGeometries() : std::vector<WrapperCellGeometry>{};
}

auto Wrapper::queryInstGeometry(const std::string& name) const -> std::optional<WrapperCellGeometry>
{
  return _source ? _source->queryInstGeometry(name) : std::nullopt;
}

auto Wrapper::queryCellMasterGeometry(const std::string& name) const -> std::optional<WrapperCellMasterGeometry>
{
  return _source ? _source->queryCellMasterGeometry(name) : std::nullopt;
}

auto Wrapper::queryClockBufferGeometry(const std::string& master, const std::string& input, const std::string& output) const
    -> std::optional<WrapperClockBufferGeometry>
{
  return _source ? _source->queryClockBufferGeometry(master, input, output) : std::nullopt;
}

auto Wrapper::queryClockPinLayers(const Pin& pin) const -> std::vector<int32_t>
{
  const auto* instance = pin.get_inst();
  const bool placed_port = pin.is_io() || instance == nullptr;
  return queryPinRoutingLayers(placed_port ? std::string{} : instance->get_cell_master(), pin.get_name());
}

auto Wrapper::queryPinRoutingLayers(const std::string& master, const std::string& pin) const -> std::vector<int32_t>
{
  return _source ? _source->queryPinRoutingLayers(master, pin) : std::vector<int32_t>{};
}

}  // namespace icts
