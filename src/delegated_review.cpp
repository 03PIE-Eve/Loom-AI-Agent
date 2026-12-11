#include "delegated_review.hpp"
#include "detached_worker.hpp"
#include "wuwe_engine.hpp"
#include <wuwe/agent/multi_agent/team_runtime.hpp>
#include <vector>

namespace loom_ai::delegation {
namespace ma = wuwe::agent::multi_agent;
namespace {

struct Member {
    const char* id;
    const char* name;
    const char* capability;
};

Member describe(Role role)
{
    switch (role) {
    case Role::Reviewer: return {"reviewer", "Text reviewer", "text-review"};
    case Role::Summarizer: return {"summarizer", "Text summarizer", "text-summary"};
    }
    throw engine::Error(engine::Code::Protocol, "Unknown delegated member role");
}

} // namespace

const char* roleId(Role role)
{
    return describe(role).id;
}

std::string run(Role role, const std::string& parentId, const std::string& childId, const Hooks& hooks)
{
    auto checkCancelled = [&] {
        if (hooks.cancelled()) throw engine::Error(engine::Code::Cancelled, "Delegated task cancelled");
    };
    checkCancelled();
    const auto member = describe(role);
    const std::vector<std::string> requiredSkills{member.capability};
    if (parentId.empty() || childId.empty())
        throw engine::Error(engine::Code::Protocol, "Invalid delegated task identity");

    bool started = false;
    bool completed = false;
    std::string answer;
    std::exception_ptr failure;
    DetachedWorker worker;
    ma::team_runtime_options options;
    options.max_parallel_tasks = 1;
    options.observer = [&](const ma::team_event& event) {
        const bool starting = event.type == ma::team_event_type::task_started;
        if ((!starting && event.type != ma::team_event_type::task_completed) || failure || hooks.cancelled()) return;
        try {
            if (event.task_id != childId || event.session_id != parentId || event.agent_id != member.id ||
                (starting ? started : !started || completed))
                throw engine::Error(engine::Code::Protocol, "Unexpected delegated member event");
            if (hooks.update) hooks.update(starting ? Event::Started : Event::Completed, event.task_id);
            if (starting) started = true;
            else completed = true;
        } catch (...) {
            // Wuwe treats observer errors as telemetry. In Loom a failed
            // public callback must prevent subsequent model admission.
            failure = std::current_exception();
        }
    };
    ma::team_runtime team(std::move(options));
    ma::agent_descriptor descriptor;
    descriptor.id = member.id;
    descriptor.name = member.name;
    descriptor.skills.push_back({.id = member.capability, .name = member.capability});
    team.registry()->add(std::move(descriptor), std::make_shared<ma::function_agent_executor>(
        [&](const ma::agent_task_request& task, const ma::agent_execution_context& context) -> ma::agent_task_result {
            try {
                if (!worker.retainCurrent()) throw std::runtime_error("Cannot retain delegated task worker");
                if (!failure) {
                    checkCancelled();
                    if (!started || !context.session || context.session->id() != parentId || task.id != childId ||
                        task.session_id != parentId || task.input != childId || !task.messages.empty() ||
                        task.required_skills != requiredSkills || task.preferred_agent != member.id)
                        throw engine::Error(engine::Code::Protocol, "Unexpected delegated member request");
                    answer = hooks.review(task.id);
                    checkCancelled();
                    if (answer.empty()) throw engine::Error(engine::Code::Protocol, "Delegated member returned no text");
                    return {};
                }
            } catch (...) {
                failure = std::current_exception();
            }
            return {.status = ma::agent_task_status::failed};
        }));
    // No deadline or early-return stop token. Once admitted, the child port
    // has its own cancellation token and the coordinator awaits actual return.
    const auto result = team.run({.id = childId, .session_id = parentId, .input = childId,
        .required_skills = requiredSkills, .preferred_agent = member.id});
    if (failure) std::rethrow_exception(failure);
    checkCancelled();
    if (!result || !completed || result.task_id != childId || result.session_id != parentId || result.agent_id != member.id)
        throw engine::Error(engine::Code::Protocol, "Wuwe could not complete delegated task");
    return answer;
}

std::string run(const std::string& parentId, const std::string& childId, const Hooks& hooks)
{
    return run(Role::Reviewer, parentId, childId, hooks);
}
}
