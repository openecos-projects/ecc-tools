// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "lef/LefTechImporter.h"

#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "lef/detail/LefTechImportState.h"
#include "lef/detail/LefTechPropertyParsing.h"
#include "lefiMisc.hpp"
#include "lefiNonDefault.hpp"
#include "lefiUnits.hpp"
#include "lefiVia.hpp"
#include "lefiViaRule.hpp"
#include "lefrReader.hpp"

namespace eccdb {

using namespace LefDefParser;

namespace {

using Staging = lef_detail::TechImport::State;
using lef_detail::property_parsing::upper;
using lef_detail::tech_import::StagedMaxViaStack;

int32_t checkedPositiveInteger(double value, const char* field)
{
  if (!std::isfinite(value) || value <= 0.0) {
    throw std::runtime_error(std::string(field) + " must be positive");
  }
  const auto rounded = std::llround(value);
  if (rounded <= 0 || rounded > std::numeric_limits<int32_t>::max()) {
    throw std::runtime_error(std::string(field) + " is outside int32 range");
  }
  return static_cast<int32_t>(rounded);
}

bool sameUnits(const TechGlobalUnits& lhs, const TechGlobalUnits& rhs) noexcept
{
  return lhs.flags == rhs.flags && lhs.nanoseconds == rhs.nanoseconds && lhs.picofarads == rhs.picofarads && lhs.ohms == rhs.ohms
         && lhs.milliwatts == rhs.milliwatts && lhs.milliamps == rhs.milliamps && lhs.volts == rhs.volts
         && lhs.database_units_per_micron == rhs.database_units_per_micron && lhs.megahertz == rhs.megahertz;
}

bool sameMaxViaStack(const StagedMaxViaStack& lhs, const StagedMaxViaStack& rhs) noexcept
{
  return lhs.max_stack_count == rhs.max_stack_count && lhs.range == rhs.range;
}

void mergeUnits(Staging& staging, TechGlobalUnits units)
{
  if (staging.units && !sameUnits(*staging.units, units)) {
    throw std::runtime_error("conflicting LEF UNITS statements");
  }
  staging.units = std::move(units);
}

void mergeManufacturingGrid(Staging& staging, double value)
{
  if (!std::isfinite(value) || value <= 0.0) {
    throw std::runtime_error("LEF MANUFACTURINGGRID must be positive");
  }
  if (staging.manufacturing_grid && *staging.manufacturing_grid != value) {
    throw std::runtime_error("conflicting LEF MANUFACTURINGGRID statements");
  }
  staging.manufacturing_grid = value;
}

void mergeUseMinSpacing(Staging& staging, const char* name, int value)
{
  if (name == nullptr || *name == '\0') {
    throw std::runtime_error("LEF USEMINSPACING type is empty");
  }
  if (value != 0 && value != 1) {
    throw std::runtime_error("LEF USEMINSPACING value must be ON or OFF");
  }

  std::optional<bool>* target = nullptr;
  const auto type = upper(name);
  if (type == "OBS") {
    target = &staging.use_min_spacing_obs;
  } else if (type == "PIN") {
    target = &staging.use_min_spacing_pin;
  } else {
    throw std::runtime_error("unsupported LEF USEMINSPACING type " + type);
  }

  const bool enabled = value != 0;
  if (*target && **target != enabled) {
    throw std::runtime_error("conflicting LEF USEMINSPACING " + type + " statements");
  }
  *target = enabled;
}

void mergeMaxViaStack(Staging& staging, StagedMaxViaStack value)
{
  if (value.max_stack_count == 0) {
    throw std::runtime_error("LEF MAXVIASTACK must be positive");
  }
  if (staging.max_via_stack && !sameMaxViaStack(*staging.max_via_stack, value)) {
    throw std::runtime_error("conflicting LEF MAXVIASTACK statements");
  }
  staging.max_via_stack = std::move(value);
}

void ensureEmptyTarget(const TechStore& database)
{
  const auto& registry = database.techRegistry().registry();
  if (!database.contains(database.techRootId()) || registry.storage<TechEntity>()->free_list() != 1u || !database.layerSequence().empty()
      || database.globalStorage().hasUnits() || database.globalStorage().hasManufacturingGrid()
      || database.globalStorage().hasUseMinSpacingObs() || database.globalStorage().hasUseMinSpacingPin()
      || database.globalStorage().hasMaxViaStack() || !database.geometryRegistry().registry().view<const GeometryShape>().empty()) {
    throw std::logic_error("direct LEF importer requires a new empty TechStore");
  }
}

}  // namespace

void lef_detail::TechImport::readUnits(State& staging, const lefiUnits& source, std::optional<double> database_units)
{
  TechGlobalUnits units;
  if (source.hasTime()) {
    units.flags |= TechGlobalUnitsFlag::kHasNanoseconds;
    units.nanoseconds = checkedPositiveInteger(source.time(), "LEF TIME NANOSECONDS");
  }
  if (source.hasCapacitance()) {
    units.flags |= TechGlobalUnitsFlag::kHasPicofarads;
    units.picofarads = checkedPositiveInteger(source.capacitance(), "LEF CAPACITANCE PICOFARADS");
  }
  if (source.hasResistance()) {
    units.flags |= TechGlobalUnitsFlag::kHasOhms;
    units.ohms = checkedPositiveInteger(source.resistance(), "LEF RESISTANCE OHMS");
  }
  if (source.hasPower()) {
    units.flags |= TechGlobalUnitsFlag::kHasMilliwatts;
    units.milliwatts = checkedPositiveInteger(source.power(), "LEF POWER MILLIWATTS");
  }
  if (source.hasCurrent()) {
    units.flags |= TechGlobalUnitsFlag::kHasMilliamps;
    units.milliamps = checkedPositiveInteger(source.current(), "LEF CURRENT MILLIAMPS");
  }
  if (source.hasVoltage()) {
    units.flags |= TechGlobalUnitsFlag::kHasVolts;
    units.volts = checkedPositiveInteger(source.voltage(), "LEF VOLTAGE VOLTS");
  }
  if (database_units) {
    units.flags |= TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron;
    units.database_units_per_micron = checkedPositiveInteger(*database_units, "LEF DATABASE MICRONS");
  }
  if (source.hasFrequency()) {
    units.flags |= TechGlobalUnitsFlag::kHasMegahertz;
    units.megahertz = checkedPositiveInteger(source.frequency(), "LEF FREQUENCY MEGAHERTZ");
  }
  mergeUnits(staging, units);
}

namespace {

int manufacturingCallback(lefrCallbackType_e type, double value, lefiUserData user_data) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState& parser) {
    auto& staging = *parser.tech;
    if (type != lefrManufacturingCbkType) {
      throw std::runtime_error("invalid SI2 MANUFACTURINGGRID callback");
    }
    mergeManufacturingGrid(staging, value);
  });
}

int useMinSpacingCallback(lefrCallbackType_e type, lefiUseMinSpacing* source, lefiUserData user_data) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState& parser) {
    auto& staging = *parser.tech;
    if (type != lefrUseMinSpacingCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 USEMINSPACING callback");
    }
    mergeUseMinSpacing(staging, source->name(), source->value());
  });
}

int maxViaStackCallback(lefrCallbackType_e type, lefiMaxStackVia* source, lefiUserData user_data) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState& parser) {
    auto& staging = *parser.tech;
    if (type != lefrMaxStackViaCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 MAXVIASTACK callback");
    }
    if (source->maxStackVia() <= 0) {
      throw std::runtime_error("LEF MAXVIASTACK must be positive");
    }
    StagedMaxViaStack stack{.max_stack_count = static_cast<uint32_t>(source->maxStackVia())};
    if (source->hasMaxStackViaRange()) {
      const auto* bottom = source->maxStackViaBottomLayer();
      const auto* top = source->maxStackViaTopLayer();
      if (bottom == nullptr || top == nullptr || *bottom == '\0' || *top == '\0') {
        throw std::runtime_error("LEF MAXVIASTACK RANGE requires two layer names");
      }
      stack.range = std::pair{std::string(bottom), std::string(top)};
    }
    mergeMaxViaStack(staging, std::move(stack));
  });
}

int viaCallback(lefrCallbackType_e type, lefiVia* source, lefiUserData user_data) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState& parser) {
    auto& staging = *parser.tech;
    if (type != lefrViaCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 VIA callback");
    }
    staging.objects.vias.push_back(lef_detail::stageVia(*source));
  });
}

int viaRuleCallback(lefrCallbackType_e type, lefiViaRule* source, lefiUserData user_data) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState& parser) {
    auto& staging = *parser.tech;
    if (type != lefrViaRuleCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 VIARULE callback");
    }
    staging.objects.via_rules.push_back(lef_detail::stageViaRule(*source));
  });
}

int nonDefaultCallback(lefrCallbackType_e type, lefiNonDefault* source, lefiUserData user_data) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState& parser) {
    auto& staging = *parser.tech;
    if (type != lefrNonDefaultCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 NONDEFAULTRULE callback");
    }
    staging.objects.non_default_rules.push_back(lef_detail::stageNonDefaultRule(*source));
  });
}

int spacingCallback(lefrCallbackType_e type, lefiSpacing*, lefiUserData user_data) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState&) {
    if (type != lefrSpacingCbkType) {
      throw std::runtime_error("invalid SI2 SPACING callback");
    }
  });
}

}  // namespace

lef_detail::TechImport::TechImport(TechStore& technology) : _technology(technology), _state(std::make_unique<State>())
{
  ensureEmptyTarget(_technology);
}

lef_detail::TechImport::~TechImport() = default;

void lef_detail::TechImport::registerCallbacks()
{
  lefrSetManufacturingCbk(manufacturingCallback);
  lefrSetUseMinSpacingCbk(useMinSpacingCallback);
  lefrSetMaxStackViaCbk(maxViaStackCallback);
  lefrSetLayerCbk(tech_import::layerCallback);
  lefrSetViaCbk(viaCallback);
  lefrSetViaRuleCbk(viaRuleCallback);
  lefrSetNonDefaultCbk(nonDefaultCallback);
  // SI2 only materializes pre-5.6 NONDEFAULTRULE SAMENET rows when this
  // callback is installed.
  lefrSetSpacingCbk(spacingCallback);
}

void LefTechImporter::import(const std::filesystem::path& file)
{
  const std::array files{file};
  import(std::span<const std::filesystem::path>(files));
}

void LefTechImporter::import(std::span<const std::filesystem::path> files)
{
  if (_used) {
    throw std::logic_error("direct LEF technology importer is one-shot");
  }
  _used = true;
  if (files.empty()) {
    throw std::invalid_argument("direct LEF technology importer requires at least one file");
  }
  lef_detail::TechImport technology(_database);
  lef_detail::parseLefFiles(files, &technology, nullptr);
  technology.commit();
}

}  // namespace eccdb
