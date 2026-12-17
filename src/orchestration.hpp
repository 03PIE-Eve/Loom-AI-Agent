#pragma once

#include <loom_ai/ports.hpp>
#include <loom_ai/platform_tools.hpp>
#include <loom_ai/agent_context.hpp>
#include <loom_ai/delegated_review.hpp>
#include <loom_ai/conversation_goal.hpp>
#include <loom_ai/goal_control.hpp>
#include <loom_ai/goal_workspace_search.hpp>
#include <loom_ai/reminder_proposal.hpp>
#include <loom_ai/skills.hpp>
#include <loom_ai/skill_routing.hpp>
#include <loom_ai/workspace_query_tool.hpp>
#include <loom_ai/workspace_read_tool.hpp>
#include <loom_ai/workspace_search_skill.hpp>
#include "skills_catalog.hpp"
#include <QMap>
#include <optional>

struct WorkflowPorts;
struct FrozenSkill {
    QString label;
    std::function<loom_ai::skills::Projection()> activate;
};
using FrozenSkills = QMap<QString, FrozenSkill>;

template<class Port> struct BoundPort {
    plugin_runtime::ServiceRef<Port> service;
    plugin_runtime::CancellationToken lifetime;
};

template<class Binding> bool available(const std::optional<Binding>& binding)
{
    return binding && !binding->lifetime.isCancellationRequested();
}

struct WorkspaceSearchPorts {
    std::optional<BoundPort<loom_ai::ports::WorkspaceSearchToolPort>> literal;
    std::optional<BoundPort<loom_ai::ports::WorkspaceQueryToolPort>> query;
    std::optional<BoundPort<loom_ai::ports::WorkspaceReadToolPort>> read;
};

std::optional<loom_ai::ports::ToolDescription> literalWorkspaceSearchTool(
    const BoundPort<loom_ai::ports::WorkspaceSearchToolPort>&);

// Owned on the Qt service thread until poll() reports the joined worker result.
class Orchestration {
public:
    Orchestration(plugin_runtime::ServiceRef<loom_ai::ports::ModelPort> model,
                  plugin_runtime::ServiceRef<loom_ai::ports::HarnessPort> harness,
                  loom_ai::ports::RunInput input, bool offerMaterials, loom_ai::ports::Delta delta,
                  loom_ai::ports::Update update, std::function<bool()> cancelled,
                  std::optional<BoundPort<loom_ai::ports::AgentContextPort>> context = {});
    ~Orchestration();
    void start();
    /** @brief 只读取 Session 已打开的快照，首轮最多派发一次。 */
    void startPlatform(plugin_runtime::ServiceRef<loom_ai::ports::RunToolsPort>);
    void startWorkspaceSearch(WorkspaceSearchPorts);
    void startWorkspaceSearchSkill(plugin_runtime::ServiceRef<loom_ai::ports::WorkspaceSearchSkillModelPort> gateway,
                                   QString presetId, BoundPort<loom_ai::ports::WorkspaceSearchToolPort> literal,
                                   loom_ai::ports::ToolDescription descriptor);
    void startWorkflow(const WorkflowPorts&, const QString& directory);
    void startDelegatedReview(plugin_runtime::ServiceRef<loom_ai::ports::DelegatedReviewPort> gateway, QString directory);
    void startSkill(plugin_runtime::ServiceRef<loom_ai::ports::SkillModelPort> gateway, QString token,
                    std::function<loom_ai::skills::Projection()> activate, QString directory);
    void startSkillRouting(plugin_runtime::ServiceRef<loom_ai::ports::SkillRoutingPort>, FrozenSkills);
    bool answer(const QString& action, bool allow);
    bool workspaceProviderRetired() const;
    std::optional<plugin_runtime::Result<loom_ai::ports::AgentReply>> poll();

private:
    struct State;
    std::unique_ptr<State> state_;
};

class GoalOrchestration {
public:
    GoalOrchestration(loom_ai::ports::GoalRoundId round, plugin_runtime::CancellationToken cancel,
                      std::function<bool()> cancelled);
    ~GoalOrchestration();
    void start(plugin_runtime::ServiceRef<loom_ai::ports::GoalModelPort> gateway);
    std::optional<plugin_runtime::Result<loom_ai::ports::GoalRoundReply>> poll();

private:
    struct State;
    std::unique_ptr<State> state_;
};

class GoalControlOrchestration {
public:
    GoalControlOrchestration(loom_ai::ports::GoalControlScope scope, plugin_runtime::CancellationToken cancel,
                             std::function<bool()> cancelled);
    ~GoalControlOrchestration();
    void start(plugin_runtime::ServiceRef<loom_ai::ports::GoalControlModelPort> gateway);
    std::optional<plugin_runtime::Result<loom_ai::ports::GoalControlRoundResult>> poll();

private:
    struct State;
    std::unique_ptr<State> state_;
};

class GoalWorkspaceSearchOrchestration {
public:
    GoalWorkspaceSearchOrchestration(loom_ai::ports::GoalWorkspaceSearchRequest request,
                                     plugin_runtime::CancellationToken cancel, std::function<bool()> cancelled);
    ~GoalWorkspaceSearchOrchestration();
    void start(plugin_runtime::ServiceRef<loom_ai::ports::GoalWorkspaceSearchModelPort> gateway);
    std::optional<plugin_runtime::Result<loom_ai::ports::GoalWorkspaceSearchRoundResult>> poll();

private:
    struct State;
    std::unique_ptr<State> state_;
};

class ReminderProposalOrchestration {
public:
    ReminderProposalOrchestration(QString id, plugin_runtime::CancellationToken cancel, std::function<bool()> cancelled);
    ~ReminderProposalOrchestration();
    void start(plugin_runtime::ServiceRef<loom_ai::ports::ReminderProposalModelPort> gateway);
    std::optional<plugin_runtime::Result<loom_ai::ports::ReminderProposal>> poll();

private:
    struct State;
    std::unique_ptr<State> state_;
};
