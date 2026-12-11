#pragma once

#include "wuwe_engine.hpp"
#include <loom_ai/goal_control.hpp>

namespace loom_ai::engine {

struct GoalControlHooks {
    std::function<ports::GoalControlStepReply(ports::GoalControlStep)> generate;
    std::function<ports::GoalControlReceipt(ports::GoalControlCall)> invokeTool;
    std::function<bool()> cancelled;
};

// Runs on a worker. Both gateway callbacks settle before returning.
ports::GoalControlRoundResult runGoalControl(ports::GoalControlScope scope, GoalControlHooks hooks);

} // namespace loom_ai::engine
