// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include "FPDesignSource.hpp"
#include "design/netlist/model/NetlistComponents.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "tech/TechIds.h"
#include "tech/via_master/model/ViaMasterComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"
namespace eccdb {
class DatabaseContext;
class PhysicalDesignService;
}
namespace ifp {
class FPInterface;
class Database;
class PGSegment;
enum class PGNetType;
namespace eccdb_detail {
struct PgViaTechnology {
  struct RoutingLayer { eccdb::TechRoutingLayerId id; uint32_t position; };
  struct CutLayer { eccdb::TechCutLayerId id; uint32_t position; };
  std::vector<RoutingLayer> routing_layers;
  std::vector<CutLayer> cut_layers;
  std::unordered_map<std::string, eccdb::TechViaMasterId> tech_vias;
  std::unordered_map<uint64_t, std::vector<eccdb::TechViaRuleGenerateId>> rules_by_cut;
  std::map<std::pair<uint64_t, int32_t>, int32_t> followpin_limits;
  explicit PgViaTechnology(const eccdb::PhysicalDesignService& physical);
};
bool isMacro(eccdb::LibraryCellMasterType type) noexcept;
eccdb::DesignSignalUse toSignalUse(PGNetType type) noexcept;
eccdb::TechRoutingLayerId requireRoutingLayer(const eccdb::PhysicalDesignService& physical, std::string_view name);
void writePgSegments(eccdb::DatabaseContext& context, Database& database, FPInterface& interface);
}  // namespace eccdb_detail
class EccdbFpSource final : public FPDesignSource {
 public:
  EccdbFpSource(FPInterface& interface, eccdb::DatabaseContext* context, bool macro_only = false)
      : _interface(&interface), _database_context(context), _macro_only(macro_only) {}
  void wrapDatabase(Database& database, bool use_macro_placement) override;
  void output(Database& database) override;
  std::vector<InstancePinShape> pgViaShapes(const PGSegment& segment) override;
  std::pair<int32_t, int32_t> pgViaMinSize(const std::string& bottom, const std::string& top) override;
 private:
  FPInterface* _interface;
  eccdb::DatabaseContext* _database_context;
  bool _macro_only;
  std::optional<eccdb_detail::PgViaTechnology> _via_technology;
};
}  // namespace ifp
