#pragma once

#include "wuwe_engine.hpp"
#include <loom_ai/goal_control.hpp>
#include <loom_ai/goal_workspace_search.hpp>

namespace loom_ai::engine {

struct GoalControlHooks {
    std::function<ports::GoalControlStepReply(ports::GoalControlStep)> generate;
    std::function<ports::GoalControlReceipt(ports::GoalControlCall)> invokeTool;
    std::function<bool()> cancelled;
};

struct GoalWorkspaceSearchHooks {
    std::function<ports::GoalWorkspaceSearchStepReply(ports::GoalWorkspaceSearchStep)> generate;
    std::function<ports::GoalControlReceipt(ports::GoalControlCall)> invokeTool;
    std::function<ports::GoalWorkspaceSearchReceipt(ports::GoalWorkspaceSearchInvocation)> search;
    std::function<bool()> cancelled;
};

// Runs on a worker. Gateway callbacks settle before returning.
ports::GoalControlRoundResult runGoalControl(ports::GoalControlScope scope, GoalControlHooks hooks);
ports::GoalWorkspaceSearchRoundResult runGoalWorkspaceSearch(ports::GoalWorkspaceSearchRequest request,
                                                            GoalWorkspaceSearchHooks hooks);

} // namespace loom_ai::engine
