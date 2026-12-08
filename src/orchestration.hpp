#pragma once

#include <loom_ai/ports.hpp>
#include <loom_ai/delegated_review.hpp>
#include <loom_ai/skills.hpp>
#include "skills_catalog.hpp"
#include <optional>

struct WorkflowPorts;

// Owned on the Qt service thread until poll() reports the joined worker result.
class Orchestration {
public:
    Orchestration(plugin_runtime::ServiceRef<loom_ai::ports::ModelPort> model,
                  plugin_runtime::ServiceRef<loom_ai::ports::HarnessPort> harness,
                  loom_ai::ports::RunInput input, bool offerMaterials, loom_ai::ports::Delta delta,
                  loom_ai::ports::Update update, std::function<bool()> cancelled);
    ~Orchestration();
    void start();
    void startWorkflow(const WorkflowPorts&, const QString& directory);
    void startDelegatedReview(plugin_runtime::ServiceRef<loom_ai::ports::DelegatedReviewPort> gateway);
    void startSkill(plugin_runtime::ServiceRef<loom_ai::ports::SkillModelPort> gateway, QString token,
                    std::function<loom_ai::skills::Projection()> activate);
    bool answer(const QString& action, bool allow);
    std::optional<plugin_runtime::Result<loom_ai::ports::AgentReply>> poll();

private:
    struct State;
    std::unique_ptr<State> state_;
};
