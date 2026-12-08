#include "delegated_review.hpp"
#include "detached_worker.hpp"
#include "wuwe_engine.hpp"
#include <wuwe/agent/multi_agent/team_runtime.hpp>

namespace loom_ai::delegation {
namespace ma = wuwe::agent::multi_agent;

std::string run(const std::string& parentId, const std::string& childId, const Hooks& hooks)
{
    auto checkCancelled = [&] {
        if (hooks.cancelled()) throw engine::Error(engine::Code::Cancelled, "Delegated review cancelled");
    };
    checkCancelled();
    std::string answer;
    std::exception_ptr failure;
    DetachedWorker worker;
    ma::team_runtime_options options;
    options.max_parallel_tasks = 1;
    options.observer = [&](const ma::team_event& event) {
        if (!hooks.update || failure || hooks.cancelled()) return;
        try {
            if (event.type == ma::team_event_type::task_started) hooks.update(Event::Started, event.task_id);
            if (event.type == ma::team_event_type::task_completed) hooks.update(Event::Completed, event.task_id);
        } catch (...) {
            // Wuwe treats observer errors as telemetry. In Loom a failed
            // public callback must prevent subsequent model admission.
            failure = std::current_exception();
        }
    };
    ma::team_runtime team(std::move(options));
    constexpr auto skill = "text-review";
    ma::agent_descriptor reviewer;
    reviewer.id = "reviewer";
    reviewer.name = "Text reviewer";
    reviewer.skills.push_back({.id = skill, .name = skill});
    team.registry()->add(std::move(reviewer), std::make_shared<ma::function_agent_executor>(
        [&](const ma::agent_task_request& task, const ma::agent_execution_context&) -> ma::agent_task_result {
            try {
                if (!worker.retainCurrent()) throw std::runtime_error("Cannot retain delegated review worker");
                if (!failure) {
                    checkCancelled();
                    answer = hooks.review(task.id);
                    checkCancelled();
                    return {};
                }
            } catch (...) {
                failure = std::current_exception();
            }
            return {.status = ma::agent_task_status::failed};
        }));
    // No deadline or early-return stop token. Once admitted, the child port
    // has its own cancellation token and the coordinator awaits actual return.
    const auto result = team.run({.id = childId, .session_id = parentId, .input = childId, .required_skills = {skill}});
    if (failure) std::rethrow_exception(failure);
    checkCancelled();
    if (!result) throw engine::Error(engine::Code::Protocol, "Wuwe could not complete delegated review");
    return answer;
}
}
