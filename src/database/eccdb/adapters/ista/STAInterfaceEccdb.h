// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#pragma once

#include "STAInterface.hpp"

namespace ista {
class Instance;
class Network;
}

namespace eccdb {
class DatabaseContext;
class PhysicalDesignService;
}

namespace eccdb::adapters {

// Installs or clears the borrowed EccDB projection for one iSTA session. The
// Context and every pointer in inputs must outlive initSTA through destroySTA
// or abortSTA. Passing nullptr clears both the projection and borrowed inputs.
void bindStaSource(ista::STAInterface& interface, DatabaseContext* context, ista::NativeTimingInputs inputs = {});

// Refresh one resized cell in a previously linked network before relinking Liberty.
void refreshSizedStaInstance(const PhysicalDesignService& physical, ista::Network& network, ista::Instance& inst);

}  // namespace eccdb::adapters
