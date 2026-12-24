#pragma once

#include <gtest/gtest.h>

#include <stdexcept>

#include "tech/TechRegistry.h"

namespace eccdb::test {

struct TechConstructionFailure : std::runtime_error
{
  TechConstructionFailure() : std::runtime_error("injected technology component construction failure") {}
};

struct FailingTechObserver
{
  TechEntity observed = entt::null;

  void fail(TechRegistry::registry_type&, TechEntity entity)
  {
    observed = entity;
    throw TechConstructionFailure{};
  }
};

template <typename Component>
void expectTechRollback(TechRegistry::registry_type& registry, auto create)
{
  FailingTechObserver observer;
  entt::scoped_connection connection{registry.on_construct<Component>().template connect<&FailingTechObserver::fail>(observer)};
  EXPECT_THROW((void) create(), TechConstructionFailure);
  ASSERT_NE(observer.observed, entt::null);
  EXPECT_FALSE(registry.valid(observer.observed));
}

}
