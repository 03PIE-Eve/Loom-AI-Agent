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
#include <map>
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

delegation::Member memberForRole(TeamTextRole role)
{
    switch (role) {
    case TeamTextRole::Reviewer: return delegation::describe(delegation::Role::Reviewer);
    case TeamTextRole::Summarizer: return delegation::describe(delegation::Role::Summarizer);
    }
    protocolError("Invalid team board role");
}

Assignment assignmentForRole(const TeamTextIdentity& identity, TeamTextRole role, const QString& generation)
{
    const auto member = memberForRole(role);
    return {{identity, role, teamTextChildId(identity, role)}, QString::fromLatin1(member.id),
        QString::fromLatin1(member.capability), generation};
}

using Metadata = std::map<std::string, std::string>;

std::string assignmentKey(const std::string& childId)
{
    return "loom.team-text.assignment.v1/" + childId;
}

Metadata assignmentMetadata(const Assignment& assignment)
{
    return {{"child", assignment.child.childId.toStdString()},
        {"role", teamTextRoleId(assignment.child.role).toStdString()},
        {"member", assignment.memberId.toStdString()}, {"capability", assignment.capability.toStdString()},
        {"generation", assignment.generation.toStdString()}};
}

WorkflowStatus boardStatus(ma::agent_task_status status)
{
    switch (status) {
    case ma::agent_task_status::submitted:
    case ma::agent_task_status::working: return WorkflowStatus::Running;
    case ma::agent_task_status::completed: return WorkflowStatus::Completed;
    case ma::agent_task_status::failed:
    case ma::agent_task_status::blocked:
    case ma::agent_task_status::timed_out: return WorkflowStatus::Failed;
    case ma::agent_task_status::cancelled: return WorkflowStatus::Cancelled;
    case ma::agent_task_status::input_required: break;
    }
    protocolError("Unexpected Wuwe team board task status");
}

BoardReader makeBoardReader(std::shared_ptr<ma::team_session> session, const TeamTextIdentity& identity,
                            const Assignments& assignments, const Metadata& boardMetadata)
{
    TeamTextBoardSnapshot description{identity, TeamTextBoardSource::Live, {}};
    for (const auto& assignment : assignments) {
        const auto member = memberForRole(assignment.child.role);
        description.roles.append({assignment.child, {assignment.memberId, QString::fromLatin1(member.name), WorkflowStatus::Pending}});
    }
    return [session = std::move(session), assignments, boardMetadata, description = std::move(description)] {
        const auto board = session->snapshot();
        if (board.id != description.identity.owner.runId.toStdString() || board.metadata != boardMetadata ||
            board.shared_state.size() != assignments.size())
            protocolError("Wuwe team board has wrong parent or assignments");

        auto projected = description;
        std::size_t claimed = 0;
        for (std::size_t index = 0; index < assignments.size(); ++index) {
            const auto& assignment = assignments[index];
            const auto childId = assignment.child.childId.toStdString();
            const auto recorded = board.shared_state.find(assignmentKey(childId));
            if (recorded == board.shared_state.end() || recorded->second != nlohmann::json(assignmentMetadata(assignment)))
                protocolError("Wuwe team board has a foreign role assignment");
            const auto task = board.tasks.find(childId);
            if (task == board.tasks.end()) continue;
            projected.roles[static_cast<int>(index)].member.status = boardStatus(task->second);
            ++claimed;
        }
        if (claimed != board.tasks.size() || !validTeamTextBoard(description.identity, projected))
            protocolError("Wuwe team board has an invalid task snapshot");
        return projected;
    };
}

struct ChildWork {
    explicit ChildWork(const Assignment& expected)
        : assignment(expected), childId(assignment.child.childId.toStdString()),
          boardKey(assignmentKey(childId)), member(memberForRole(assignment.child.role)),
          skills{member.capability}, metadata(assignmentMetadata(assignment)) {}

    ma::agent_task_request request(const std::string& session) const
    {
        return {.id = childId, .session_id = session, .input = childId,
            .required_skills = skills, .preferred_agent = member.id, .metadata = metadata};
    }

    bool assigned(const ma::team_session& session, const ma::agent_registry& registry) const
    {
        const auto recorded = session.get(boardKey);
        const auto selected = registry.find(member.id);
        return recorded && *recorded == nlohmann::json(metadata) && selected &&
            selected->descriptor.id == member.id && selected->descriptor.role == metadata.at("role") &&
            selected->descriptor.skills.size() == 1 && selected->descriptor.skills.front().id == member.capability &&
            selected->descriptor.metadata == metadata;
    }

    void observe(const ma::team_event& event, const ma::team_session& session, const ma::agent_registry& registry,
                 const Hooks& hooks)
    {
        if (event.session_id != session.id() || event.agent_id != member.id || event.metadata != metadata ||
            !assigned(session, registry))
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
            hooks.started(assignment);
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

    const Assignment assignment;
    const std::string childId;
    const std::string boardKey;
    const delegation::Member member;
    const std::vector<std::string> skills;
    const Metadata metadata;
    mutable std::mutex mutex;
    bool sawStart = false;
    bool readyForModel = false;
    std::optional<ma::team_event_type> endEvent;
    std::optional<TeamTextRoleResult> outcome;
    std::exception_ptr failure;
    // Destroy this first so no native thread can outlive the member state.
    std::optional<DetachedWorker> nativeWorker{std::in_place};
};

ma::agent_task_result execute(ChildWork& work, const std::shared_ptr<ma::team_session>& session, const ma::agent_registry& registry,
                             const ma::agent_task_request& request, const ma::agent_execution_context& context,
                             const std::atomic<bool>& unexpectedEvent, const Hooks& hooks)
{
    try {
        if (!work.nativeWorker->retainCurrent()) throw std::runtime_error("Cannot retain team member worker");
        const bool prepared = work.prepared();
        if (unexpectedEvent.load() || request.id != work.childId || request.session_id != session->id() ||
            request.input != work.childId || !request.messages.empty() || request.required_skills != work.skills ||
            request.preferred_agent != work.member.id || request.metadata != work.metadata || context.session != session ||
            !work.assigned(*session, registry))
            protocolError("Wuwe dispatched a foreign team member request");

        const auto& child = work.assignment.child;
        TeamTextRoleResult outcome{child, TeamTextRoleStatus::Cancelled, TeamTextRoleError::None, {}};
        if (!hooks.cancelled()) {
            if (!prepared) protocolError("Team member has no persisted start");
            outcome = hooks.generate(child);
        }
        if (!sameTeamTextChild(outcome.child, child) || !team_text_detail::validRoleOutcome(outcome))
            protocolError("Team gateway returned an invalid role outcome");

        // The bridge has already settled transport. Retain a valid earlier
        // outcome even if the other role or the parent is cancelled later.
        hooks.finished(work.assignment, outcome);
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

TeamTextRoleResult terminalResult(ChildWork& work, const ma::agent_task_result& result, const ma::team_session_snapshot& board)
{
    std::lock_guard lock(work.mutex);
    if (work.failure) std::rethrow_exception(work.failure);
    const auto task = board.tasks.find(work.childId);
    const auto assigned = board.shared_state.find(work.boardKey);
    if (!work.outcome || !work.endEvent || result.detached || result.task_id != work.childId ||
        result.session_id != board.id || result.agent_id != work.member.id || result.status != nativeStatus(work.outcome->status) ||
        *work.endEvent != terminalEvent(work.outcome->status) || task == board.tasks.end() || task->second != result.status ||
        assigned == board.shared_state.end() || assigned->second != nlohmann::json(work.metadata))
        protocolError("Wuwe did not settle the expected team member");
    return std::move(*work.outcome);
}

} // namespace

Assignments makeAssignments(const ports::TeamTextIdentity& identity, const QString& generation)
{
    if (!validTeamTextIdentity(identity) || !validGeneration(generation))
        protocolError("Invalid team board scope or service generation");
    return {assignmentForRole(identity, TeamTextRole::Reviewer, generation),
        assignmentForRole(identity, TeamTextRole::Summarizer, generation)};
}

ports::TeamTextResult run(const ports::TeamTextIdentity& identity, const Assignments& assignments, const Hooks& hooks)
{
    const auto expected = makeAssignments(identity, assignments[0].generation);
    if (!sameAssignment(assignments[0], expected[0]) || !sameAssignment(assignments[1], expected[1]) ||
        !hooks.cancelled || !hooks.started || !hooks.generate || !hooks.finished)
        protocolError("Invalid team assignments or callbacks");
    const auto sessionId = identity.owner.runId.toStdString();
    const Metadata boardMetadata{{"definition", identity.definitionId.toStdString()},
        {"generation", assignments[0].generation.toStdString()}};
    std::atomic<bool> unexpectedEvent{false};
    std::shared_ptr<ma::team_session> session;
    std::shared_ptr<ma::agent_registry> registry;
    std::array<ChildWork, 2> children{ChildWork(assignments[0]), ChildWork(assignments[1])};

    ma::team_runtime_options options;
    options.max_parallel_tasks = children.size();
    options.observer = [&](const ma::team_event& event) {
        if (!relevant(event.type)) return;
        const auto found = std::find_if(children.begin(), children.end(), [&](const ChildWork& work) {
            return work.childId == event.task_id;
        });
        if (found == children.end() || !session || !registry) {
            unexpectedEvent.store(true);
            return;
        }
        try {
            found->observe(event, *session, *registry, hooks);
        } catch (...) {
            found->fail(std::current_exception());
        }
    };

    ma::team_runtime team(std::move(options));
    registry = team.registry();
    session = team.create_session(sessionId, boardMetadata);
    std::vector<ma::agent_task_request> requests;
    requests.reserve(children.size());
    for (auto& child : children) {
        // Record assignments without claiming Wuwe's tasks in advance.
        session->set(child.boardKey, nlohmann::json(child.metadata));
        ma::agent_descriptor descriptor;
        descriptor.id = child.member.id;
        descriptor.name = child.member.name;
        descriptor.role = child.metadata.at("role");
        descriptor.skills.push_back({.id = child.member.capability, .name = child.member.capability});
        descriptor.metadata = child.metadata;
        registry->add(std::move(descriptor), std::make_shared<ma::function_agent_executor>(
            [&, work = &child](const ma::agent_task_request& request, const ma::agent_execution_context& context) {
                return execute(*work, session, *registry, request, context, unexpectedEvent, hooks);
            }));
        requests.push_back(child.request(sessionId));
    }
    if (hooks.boardReady) hooks.boardReady(makeBoardReader(session, identity, assignments, boardMetadata));

    // Cancellation goes through the owner call tokens. A Wuwe stop token or
    // timeout can return while an admitted executor is still using its bridge.
    const auto native = team.run_parallel(std::move(requests));
    for (auto& child : children) child.nativeWorker.reset();
    const auto board = session->snapshot();
    if (unexpectedEvent.load() || native.size() != children.size() || board.id != sessionId ||
        board.metadata != boardMetadata || board.tasks.size() != children.size() || board.shared_state.size() != children.size())
        protocolError("Wuwe returned an invalid team result");

    TeamTextResult result{identity, {}};
    for (std::size_t index = 0; index < children.size(); ++index)
        result.roles.append(terminalResult(children[index], native[index], board));
    if (!validTeamTextResult(identity, result)) protocolError("Invalid completed team result");
    return result;
}

} // namespace loom_ai::team_text
