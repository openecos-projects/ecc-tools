// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace eccdb {
class ChipSession;
class DatabaseContext;
class DesignStore;
class LibraryStore;
class TechStore;
}  // namespace eccdb

namespace idb {
class LibCell;
class LibLibrary;
}  // namespace idb

namespace icts {
class CtsDesignSource;

namespace test {

// Each source retains its own native session and Liberty inputs. Replacing
// fixture inputs does not invalidate a wrapper still using the previous ones.
class EccdbFixture
{
 public:
  EccdbFixture();
  void setDbUnit(int dbu_per_um);
  void addUnitCells(std::initializer_list<std::string> names);
  auto load(std::vector<std::filesystem::path> lefs, std::filesystem::path def) -> bool;
  auto loadLiberty(const std::vector<std::string>& files) -> bool;
  auto libraries() const -> const std::vector<idb::LibLibrary*>&;
  auto findCell(const std::string& name) const -> idb::LibCell*;
  // Like the adapter, use an empty anchor for tests without platform settings.
  // An explicit std::nullopt requests automatic technology-layer selection.
  auto source(std::string sdc_path = {}, std::optional<std::string> routing_anchor_name = std::string{}, int thread_number = 4) const
      -> std::shared_ptr<CtsDesignSource>;

  auto context() const -> eccdb::DatabaseContext&;
  auto design() const -> eccdb::DesignStore&;
  auto technology() const -> eccdb::TechStore&;
  auto library() const -> eccdb::LibraryStore&;

 private:
  struct LibertyInputs;
  std::shared_ptr<eccdb::ChipSession> _session;
  std::shared_ptr<LibertyInputs> _liberty;
};

}  // namespace test
}  // namespace icts
