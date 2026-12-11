#pragma once

#include "team_text_board.hpp"
#include <functional>

namespace loom_ai::team_text {

struct Hooks {
    std::function<bool()> cancelled;
    std::function<void(const Assignment&)> started;
    std::function<ports::TeamTextRoleResult(const ports::TeamTextChild&)> generate;
    std::function<void(const Assignment&, const ports::TeamTextRoleResult&)> finished;
};

Assignments makeAssignments(const ports::TeamTextIdentity&, const QString& generation);

// Runs off the Qt owner. Each callback may be called for either role
// concurrently. The returned result (or error) follows both worker drains.
ports::TeamTextResult run(const ports::TeamTextIdentity&, const Assignments&, const Hooks&);

} // namespace loom_ai::team_text
