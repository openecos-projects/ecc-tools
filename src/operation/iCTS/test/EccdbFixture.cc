// SPDX-License-Identifier: MulanPSL-2.0
#include "EccdbFixture.hh"

#include <utility>

#include "adapters/common/ParallelLibertyLoader.h"
#include "adapters/icts/CtsEccdbAdapter.hh"
#include "database/Database.h"
#include "session/ChipSession.h"

namespace icts::test {

struct EccdbFixture::LibertyInputs
{
  std::vector<std::unique_ptr<eccdb::LibLibrary>> owned;
  std::vector<eccdb::LibLibrary*> raw;
};

EccdbFixture::EccdbFixture() : _session(std::make_shared<eccdb::ChipSession>()), _liberty(std::make_shared<LibertyInputs>())
{
}

void EccdbFixture::setDbUnit(int dbu_per_um)
{
  design().globalStorage().setInfo({.name = "cts_test", .database_units_per_micron = dbu_per_um});
}

void EccdbFixture::addUnitCells(std::initializer_list<std::string> names)
{
  for (const auto& name : names) {
    static_cast<void>(
        library().cellMasterStorage().createCellMaster({.name = name, .type = eccdb::LibraryCellMasterType::kCore, .width = 1000, .height = 1000}));
  }
}

auto EccdbFixture::load(std::vector<std::filesystem::path> lefs, std::filesystem::path def) -> bool
{
  auto session = eccdb::Database::open({.input = eccdb::LefDefInput{std::move(lefs), std::move(def)}}).takeSession();
  if (!session) {
    return false;
  }
  _session = std::move(session);
  return true;
}

auto EccdbFixture::loadLiberty(const std::vector<std::string>& files) -> bool
{
  auto inputs = std::make_shared<LibertyInputs>();
  inputs->owned = eccdb::adapters::loadLibertyLibrariesParallel(files);
  if (inputs->owned.size() != files.size()) {
    return false;
  }
  for (const auto& library : inputs->owned) {
    if (!library) {
      return false;
    }
    inputs->raw.push_back(library.get());
  }
  _liberty = std::move(inputs);
  return true;
}

auto EccdbFixture::libraries() const -> const std::vector<eccdb::LibLibrary*>&
{
  return _liberty->raw;
}

auto EccdbFixture::findCell(const std::string& name) const -> eccdb::LibCell*
{
  for (auto* library : libraries()) {
    if (auto* cell = library->findCell(name.c_str())) {
      return cell;
    }
  }
  return nullptr;
}

auto EccdbFixture::source(std::string sdc_path, std::optional<std::string> routing_anchor_name, int thread_number) const -> std::shared_ptr<CtsDesignSource>
{
  // The adapter borrows the context, callback and library pointers. Keep all
  // inputs alive until after the last shared source has destroyed its adapter.
  struct Binding
  {
    EccdbFixture inputs;
    eccdb::adapter::icts::CtsEccdbAdapter adapter;

    Binding(const EccdbFixture& fixture, std::string sdc, std::optional<std::string> anchor, int threads)
        : inputs(fixture),
          adapter(
              inputs.context(), [this](const std::string& name) { return inputs.findCell(name); }, std::move(sdc), inputs.libraries(), std::move(anchor),
              threads)
    {
    }
  };
  auto binding = std::make_shared<Binding>(*this, std::move(sdc_path), std::move(routing_anchor_name), thread_number);
  return {binding, &binding->adapter};
}

auto EccdbFixture::context() const -> eccdb::DatabaseContext&
{
  return _session->context();
}
auto EccdbFixture::design() const -> eccdb::DesignStore&
{
  return _session->design();
}
auto EccdbFixture::technology() const -> eccdb::TechStore&
{
  return _session->technology();
}
auto EccdbFixture::library() const -> eccdb::LibraryStore&
{
  return _session->library();
}

}  // namespace icts::test
