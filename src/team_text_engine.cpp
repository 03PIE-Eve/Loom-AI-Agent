#include "detached_worker.hpp"
// Wuwe declares an emit method before the Qt headers define the emit macro.
#include <wuwe/agent/multi_agent/team_runtime.hpp>
#include "team_text_engine.hpp"
#include "delegated_review.hpp"
#include "wuwe_engine.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace loom_ai::team_text {
namespace {

namespace ma = wuwe::agent::multi_agent;
using namespace ports;

[[noreturn]] void protocolError(const char* message)
{
    throw engine::Error(engine::Code::Protocol, message);
}

ma::agent_task_status nativeStatus(TeamTextRoleStatus status)
{
    switch (status) {
    case TeamTextRoleStatus::Completed: return ma::agent_task_status::completed;
    case TeamTextRoleStatus::Failed: return ma::agent_task_status::failed;
    case TeamTextRoleStatus::Cancelled: return ma::agent_task_status::cancelled;
    }
    protocolError("Invalid terminal team role status");
}

ma::team_event_type terminalEvent(TeamTextRoleStatus status)
{
    switch (status) {
    case TeamTextRoleStatus::Completed: return ma::team_event_type::task_completed;
    case TeamTextRoleStatus::Failed: return ma::team_event_type::task_failed;
    case TeamTextRoleStatus::Cancelled: return ma::team_event_type::task_cancelled;
    }
    protocolError("Invalid terminal team role event");
}

bool relevant(ma::team_event_type event)
{
    return event == ma::team_event_type::task_started || event == ma::team_event_type::task_completed ||
        event == ma::team_event_type::task_failed || event == ma::team_event_type::task_cancelled ||
        event == ma::team_event_type::task_timed_out || event == ma::team_event_type::task_blocked;
}

struct ChildWork {
    ChildWork(const TeamTextIdentity& parent, TeamTextRole role, delegation::Role memberRole)
        : child{parent, role, teamTextChildId(parent, role)}, childId(child.childId.toStdString()),
          member(delegation::describe(memberRole)), skills{member.capability} {}

    ma::agent_task_request request(const std::string& session) const
    {
        return {.id = childId, .session_id = session, .input = childId,
            .required_skills = skills, .preferred_agent = member.id};
    }

    void observe(const ma::team_event& event, const std::string& session, const Hooks& hooks)
    {
        if (event.session_id != session || event.agent_id != member.id)
            protocolError("Wuwe reported a foreign team member event");
        const bool starting = event.type == ma::team_event_type::task_started;
        {
            std::lock_guard lock(mutex);
            if (starting ? sawStart : !sawStart || endEvent.has_value())
                protocolError("Unexpected Wuwe team member event order");
            if (starting) sawStart = true;
            else endEvent = event.type;
        }
        if (starting && !hooks.cancelled()) {
            hooks.started(child);
            std::lock_guard lock(mutex);
            readyForModel = true;
        }
    }

    bool prepared() const
    {
        std::lock_guard lock(mutex);
        if (failure) std::rethrow_exception(failure);
        if (!sawStart) protocolError("Wuwe team member did not report start");
        return readyForModel;
    }

    void fail(std::exception_ptr error)
    {
        std::lock_guard lock(mutex);
        if (!failure) failure = std::move(error);
    }

    const TeamTextChild child;
    const std::string childId;
    const delegation::Member member;
    const std::vector<std::string> skills;
    mutable std::mutex mutex;
    bool sawStart = false;
    bool readyForModel = false;
    std::optional<ma::team_event_type> endEvent;
    std::optional<TeamTextRoleResult> outcome;
    std::exception_ptr failure;
    // Destroy this first so no native thread can outlive the member state.
    DetachedWorker nativeWorker;
};

ma::agent_task_result execute(ChildWork& work, const std::string& session,
                             const ma::agent_task_request& request, const ma::agent_execution_context& context,
                             const std::atomic<bool>& unexpectedEvent, const Hooks& hooks)
{
    try {
        if (!work.nativeWorker.retainCurrent()) throw std::runtime_error("Cannot retain team member worker");
        const bool prepared = work.prepared();
        if (unexpectedEvent.load() || request.id != work.childId || request.session_id != session ||
            request.input != work.childId || !request.messages.empty() || request.required_skills != work.skills ||
            request.preferred_agent != work.member.id || !context.session || context.session->id() != session)
            protocolError("Wuwe dispatched a foreign team member request");

        TeamTextRoleResult outcome{work.child, TeamTextRoleStatus::Cancelled, TeamTextRoleError::None, {}};
        if (!hooks.cancelled()) {
            if (!prepared) protocolError("Team member has no persisted start");
            outcome = hooks.generate(work.child);
        }
        if (!sameTeamTextChild(outcome.child, work.child) || !team_text_detail::validRoleOutcome(outcome))
            protocolError("Team gateway returned an invalid role outcome");

        // The bridge has already settled transport. Retain a valid earlier
        // outcome even if the other role or the parent is cancelled later.
        hooks.finished(outcome);
        const auto status = nativeStatus(outcome.status);
        {
            std::lock_guard lock(work.mutex);
            work.outcome = std::move(outcome);
        }
        return {.status = status, .error_code = status == ma::agent_task_status::cancelled ?
            ma::agent_task_error_code::cancelled : ma::agent_task_error_code::none};
    } catch (...) {
        work.fail(std::current_exception());
        return {.status = ma::agent_task_status::failed};
    }
}

TeamTextRoleResult terminalResult(ChildWork& work, const ma::agent_task_result& result, const std::string& session)
{
    std::lock_guard lock(work.mutex);
    if (work.failure) std::rethrow_exception(work.failure);
    if (!work.outcome || !work.endEvent || result.detached || result.task_id != work.childId ||
        result.session_id != session || result.agent_id != work.member.id ||
        result.status != nativeStatus(work.outcome->status) || *work.endEvent != terminalEvent(work.outcome->status))
        protocolError("Wuwe did not settle the expected team member");
    return std::move(*work.outcome);
}

} // namespace

ports::TeamTextResult run(const ports::TeamTextIdentity& identity, const Hooks& hooks)
{
    if (!validTeamTextIdentity(identity) || !hooks.cancelled || !hooks.started || !hooks.generate || !hooks.finished)
        protocolError("Invalid team execution scope or callbacks");
    const auto session = identity.owner.runId.toStdString();
    std::atomic<bool> unexpectedEvent{false};
    std::array<ChildWork, 2> children{
        ChildWork(identity, TeamTextRole::Reviewer, delegation::Role::Reviewer),
        ChildWork(identity, TeamTextRole::Summarizer, delegation::Role::Summarizer)};

    ma::team_runtime_options options;
    options.max_parallel_tasks = children.size();
    options.observer = [&](const ma::team_event& event) {
        if (!relevant(event.type)) return;
        const auto found = std::find_if(children.begin(), children.end(), [&](const ChildWork& work) {
            return work.childId == event.task_id;
        });
        if (found == children.end()) {
            unexpectedEvent.store(true);
            return;
        }
        try {
            found->observe(event, session, hooks);
        } catch (...) {
            found->fail(std::current_exception());
        }
    };

    ma::team_runtime team(std::move(options));
    std::vector<ma::agent_task_request> requests;
    requests.reserve(children.size());
    for (auto& child : children) {
        ma::agent_descriptor descriptor;
        descriptor.id = child.member.id;
        descriptor.name = child.member.name;
        descriptor.skills.push_back({.id = child.member.capability, .name = child.member.capability});
        team.registry()->add(std::move(descriptor), std::make_shared<ma::function_agent_executor>(
            [&, work = &child](const ma::agent_task_request& request, const ma::agent_execution_context& context) {
                return execute(*work, session, request, context, unexpectedEvent, hooks);
            }));
        requests.push_back(child.request(session));
    }

    // Cancellation goes through the owner call tokens. A Wuwe stop token or
    // timeout can return while an admitted executor is still using its bridge.
    const auto native = team.run_parallel(std::move(requests));
    if (unexpectedEvent.load() || native.size() != children.size())
        protocolError("Wuwe returned an invalid team result");

    TeamTextResult result{identity, {}};
    for (std::size_t index = 0; index < children.size(); ++index)
        result.roles.append(terminalResult(children[index], native[index], session));
    if (!validTeamTextResult(identity, result)) protocolError("Invalid completed team result");
    return result;
}

} // namespace loom_ai::team_text
