// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "session/ChipSession.h"

#include <stdexcept>
#include <utility>

namespace eccdb {

ChipSession::ChipSession()
    : _library(_technology.techRegistry()),
      _design(_technology.techRegistry(), _library.libraryRegistry(), &_technology.geometryRegistry()),
      _context(_technology, _library, _design)
{
}

std::unique_ptr<DomainPack> ChipSession::attachPack(std::unique_ptr<DomainPack> pack)
{
  if (!pack) {
    throw std::invalid_argument("cannot attach a null domain pack");
  }
  auto& slot = _packs[pack->kind()];
  return std::exchange(slot, std::move(pack));
}

std::unique_ptr<DomainPack> ChipSession::removePack(DomainPackKind kind)
{
  auto node = _packs.extract(kind);
  return node.empty() ? nullptr : std::move(node.mapped());
}

}  // namespace eccdb
