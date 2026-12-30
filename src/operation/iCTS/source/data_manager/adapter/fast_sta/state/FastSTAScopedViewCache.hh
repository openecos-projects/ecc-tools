// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <memory>
#include <vector>

namespace icts {

struct FastStaContext;

struct FastStaScopedViewCache
{
  FastStaScopedViewCache() = default;
  FastStaScopedViewCache(const FastStaScopedViewCache&) {}
  auto operator=(const FastStaScopedViewCache&) -> FastStaScopedViewCache&
  {
    invalidate();
    return *this;
  }
  FastStaScopedViewCache(FastStaScopedViewCache&& other) noexcept : views(std::move(other.views)) {}
  auto operator=(FastStaScopedViewCache&& other) noexcept -> FastStaScopedViewCache&
  {
    invalidate();
    views = std::move(other.views);
    return *this;
  }

  auto invalidate() -> void { views.clear(); }

  std::vector<std::shared_ptr<const FastStaContext>> views;
};

}  // namespace icts
