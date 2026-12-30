// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <map>
#include <memory>

#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/hierarchy/DesignHierarchyStorage.h"
#include "library/LibraryStore.h"
#include "session/DomainPack.h"
#include "tech/TechStore.h"

namespace eccdb {

class ChipSession
{
 public:
  ChipSession();

  [[nodiscard]] SymbolTable& symbols() noexcept { return _design.designRegistry().symbols(); }
  [[nodiscard]] const SymbolTable& symbols() const noexcept { return _design.designRegistry().symbols(); }
  [[nodiscard]] TechStore& technology() noexcept { return _technology; }
  [[nodiscard]] const TechStore& technology() const noexcept { return _technology; }
  [[nodiscard]] LibraryStore& library() noexcept { return _library; }
  [[nodiscard]] const LibraryStore& library() const noexcept { return _library; }
  [[nodiscard]] DesignStore& design() noexcept { return _design; }
  [[nodiscard]] const DesignStore& design() const noexcept { return _design; }
  [[nodiscard]] DatabaseContext& context() noexcept { return _context; }
  [[nodiscard]] const DatabaseContext& context() const noexcept { return _context; }

  [[nodiscard]] DesignHierarchyStorage& hierarchy() noexcept { return _hierarchy; }
  [[nodiscard]] const DesignHierarchyStorage& hierarchy() const noexcept { return _hierarchy; }

  // Takes ownership and returns the former pack of this kind, if any.
  std::unique_ptr<DomainPack> attachPack(std::unique_ptr<DomainPack> pack);
  [[nodiscard]] std::unique_ptr<DomainPack> removePack(DomainPackKind kind);
  [[nodiscard]] bool hasPack(DomainPackKind kind) const { return _packs.contains(kind); }

  template <class Pack>
  [[nodiscard]] Pack* findPack()
  {
    const auto found = _packs.find(Pack::kKind);
    return found == _packs.end() ? nullptr : dynamic_cast<Pack*>(found->second.get());
  }

  template <class Pack>
  [[nodiscard]] const Pack* findPack() const
  {
    const auto found = _packs.find(Pack::kKind);
    return found == _packs.end() ? nullptr : dynamic_cast<const Pack*>(found->second.get());
  }

 private:
  TechStore _technology;
  LibraryStore _library;
  DesignStore _design;
  DatabaseContext _context;
  DesignHierarchyStorage _hierarchy;
  std::map<DomainPackKind, std::unique_ptr<DomainPack>> _packs;
};

}  // namespace eccdb
