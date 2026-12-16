#pragma once

#include "runtime_defaults.hpp"

#include "agent.hpp"
#include "cockpit_consent.hpp"
#include "options.hpp"
#include <memory>

struct CockpitAppDeps {
    app::Options options;
    RuntimeDefaults runtime;
    std::shared_ptr<Agent> agent;
    std::shared_ptr<CockpitConsentProvider> consent;
};

int runCockpitUi(CockpitAppDeps deps);
