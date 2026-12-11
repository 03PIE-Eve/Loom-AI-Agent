#pragma once

#include <loom_ai/team_text.hpp>
#include <functional>

namespace loom_ai::team_text {

struct Hooks {
    std::function<bool()> cancelled;
    std::function<void(const ports::TeamTextChild&)> started;
    std::function<ports::TeamTextRoleResult(const ports::TeamTextChild&)> generate;
    std::function<void(const ports::TeamTextRoleResult&)> finished;
};

// Runs off the Qt owner. Each callback may be called for either role
// concurrently. The returned result (or error) follows both worker drains.
ports::TeamTextResult run(const ports::TeamTextIdentity&, const Hooks&);

} // namespace loom_ai::team_text
