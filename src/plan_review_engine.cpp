#include "plan_review_engine.hpp"
#include "detached_worker.hpp"

#include <wuwe/agent/planning/plan_runner.hpp>

#include <memory>
#include <stdexcept>
#include <utility>

namespace loom_ai::review {
namespace {
namespace planning = wuwe::agent::planning;
constexpr auto publishStep = "publish-checklist";

bool matchesGate(const planning::plan& plan, const std::string& draftKey)
{
    return plan.id == draftKey && plan.steps.size() == 1 &&
        plan.steps.front().id == publishStep && plan.steps.front().requires_approval;
}
}

PlanGate runPlanGate(const std::string& draftKey, bool approve, const std::function<bool()>& cancelled)
{
    if (draftKey.size() != 64 || draftKey.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw std::invalid_argument("Invalid plan draft digest");
    bool cancellationObserved = false;
    const auto stopping = [&] {
        if (!cancellationObserved && cancelled) cancellationObserved = cancelled();
        return cancellationObserved;
    };
    if (stopping()) return PlanGate::Cancelled;

    const planning::plan plan{.id = draftKey, .goal = "Publish approved checklist", .steps = {
        {.id = publishStep, .title = "Publish approved checklist", .requires_approval = true}}};
    const planning::planning_request request{.goal = plan.goal, .max_steps = 1};
    DetachedWorker worker;
    planning::plan_runner_options options;
    options.planner = std::make_shared<planning::static_planner>(plan);
    options.policy.max_steps = 1;
    options.policy.reset_running_steps_on_resume = false;
    options.executor = std::make_shared<planning::function_plan_executor>(
        [&](const planning::plan_step& step, const planning::plan_execution_context& context) {
            if (!worker.retainCurrent()) return planning::plan_step_result::failed("Cannot retain the plan review worker");
            if (step.id != publishStep || !step.approved || step.attempts != 1 || !matchesGate(context.current_plan, draftKey))
                return planning::plan_step_result::failed("Unexpected plan review step");
            return planning::plan_step_result::completed(draftKey);
        });

    auto waiting = planning::plan_runner(options).run(request);
    if (!matchesGate(waiting.value, draftKey) || waiting.completed || waiting.steps_executed != 0 ||
        waiting.stop_reason != planning::plan_run_stop_reason::approval_required ||
        waiting.value.steps.front().status != planning::plan_step_status::pending || waiting.value.steps.front().approved)
        throw std::runtime_error("Wuwe did not wait at the plan review gate");
    if (stopping()) return PlanGate::Cancelled;
    if (!approve) return PlanGate::Waiting;

    options.approval_provider = [&](const planning::plan_step& step, const planning::plan& current) {
        if (step.id != publishStep || step.approved || !matchesGate(current, draftKey))
            throw std::runtime_error("Wuwe requested a different plan approval");
        return planning::plan_approval_result{.approved = !stopping()};
    };
    // Once accepted at the gate, the pure local worker must return before
    // cancellation is reported. Wuwe can otherwise detach it before entry.
    const auto accepted = planning::plan_runner(std::move(options)).resume(std::move(waiting.value), request);
    if (stopping()) return PlanGate::Cancelled;
    if (!matchesGate(accepted.value, draftKey) || !accepted.completed || accepted.steps_executed != 1 ||
        accepted.steps_completed != 1 || accepted.stop_reason != planning::plan_run_stop_reason::completed ||
        accepted.value.steps.front().status != planning::plan_step_status::completed ||
        !accepted.value.steps.front().approved || accepted.final_output != draftKey)
        throw std::runtime_error("Wuwe did not accept the same plan draft");
    return PlanGate::Accepted;
}
}
