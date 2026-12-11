#include "goal_control_engine.hpp"

#include <QJsonDocument>
#include <QSet>
#include <algorithm>
#include <mutex>
#include <utility>

namespace loom_ai::engine {
namespace {
using namespace ports;

const Tool readGoal{getCurrentGoalToolName, "goal-control.v1", "Read the current admitted goal.",
    R"({"type":"object","properties":{},"additionalProperties":false})"};
const Tool proposePause{proposeGoalPauseToolName, "goal-control.v1", "Propose pausing the current admitted goal.",
    R"({"type":"object","properties":{},"additionalProperties":false})"};

using GoalToolCall = std::variant<GoalControlCall, GoalWorkspaceSearchCall>;

std::string json(const QJsonDocument& document)
{
    return document.toJson(QJsonDocument::Compact).toStdString();
}

const QString& originalCallId(const GoalToolCall& call)
{
    return std::visit([](const auto& tool) -> const QString& { return tool.modelCallId; }, call);
}

const char* toolName(const GoalToolCall& call)
{
    if (const auto* control = std::get_if<GoalControlCall>(&call)) return goalControlToolName(control->action);
    return workspaceSearchToolName;
}

QString toolArguments(const GoalToolCall& call)
{
    if (const auto* search = std::get_if<GoalWorkspaceSearchCall>(&call))
        return QString::fromUtf8(QJsonDocument(QJsonObject{{"query", search->query}}).toJson(QJsonDocument::Compact));
    return QStringLiteral("{}");
}

QJsonArray wireCall(const GoalToolCall& call)
{
    return {QJsonObject{{"id", originalCallId(call)}, {"type", "function"},
        {"function", QJsonObject{{"name", QString::fromLatin1(toolName(call))}, {"arguments", toolArguments(call)}}}}};
}

GoalControlStep controlStep(const GoalWorkspaceSearchStep& step)
{
    GoalControlStep control{step.scope, step.number, {}};
    if (step.previous) control.previous = std::get<GoalControlReceipt>(*step.previous);
    return control;
}

class GoalRun final {
public:
    GoalRun(GoalControlScope scope, GoalWorkspaceSearchHooks hooks, std::optional<GoalWorkspaceSearchRequest> request = {})
        : scope_(std::move(scope)), request_(std::move(request)), hooks_(std::move(hooks)) {}

    GoalWorkspaceSearchRoundResult complete()
    {
        if (!validGoalControlScope(scope_) || !hooks_.generate || !hooks_.invokeTool || !hooks_.cancelled)
            throw Error(Code::Protocol, "Invalid goal control scope or gateway");
        if (request_ && (!validGoalWorkspaceSearchRequest(*request_) || !hooks_.search))
            throw Error(Code::Protocol, "Invalid goal workspace search admission or gateway");
        auto output = run("Complete one authorized goal round.", Hooks{
            .catalog = [this] { return catalog(); },
            .model = [this](int step, const auto& continuation, const auto& tools) {
                return generate(step, continuation, tools);
            },
            .execute = [this](const auto& actionId, const Tool& tool, const auto& arguments, const auto& originalId) {
                return invokeTool(actionId, tool, arguments, originalId);
            },
            .cancelled = hooks_.cancelled,
        });
        checkCancellation();
        if (!result_ || pending_ || output != result_->goal.reply.report.toUtf8().toStdString())
            throw Error(Code::Protocol, "Goal report changed during orchestration");
        return std::move(*result_);
    }

private:
    void checkCancellation() const
    {
        if (hooks_.cancelled()) throw Error(Code::Cancelled, "Goal control round cancelled");
    }

    std::vector<Tool> catalog()
    {
        std::lock_guard lock(mutex_);
        if (!request_) {
            if (!previous_) return {readGoal, proposePause};
            if (std::get<GoalControlReceipt>(*previous_).call.action == GoalControlAction::ReadCurrent) return {proposePause};
            return {};
        }
        const auto offered = goalWorkspaceSearchOffers(*request_, {scope_, nextStep_, previous_});
        std::vector<Tool> tools;
        if (offered.read) tools.push_back(readGoal);
        if (offered.search) {
            tools.push_back({workspaceSearchToolName, request_->generation.toUtf8().toStdString(),
                "Find literal text within the approved workspace scope. Requires user approval.",
                R"({"type":"object","properties":{"query":{"type":"string"}},"required":["query"],"additionalProperties":false})"});
        }
        if (offered.pause) tools.push_back(proposePause);
        return tools;
    }

    void acceptReport(const GoalRoundReply& report)
    {
        GoalWorkspaceSearchRoundResult result{{report, {}}, searchReceipt_};
        if (previous_) {
            const auto* control = std::get_if<GoalControlReceipt>(&*previous_);
            if (control && control->call.action == GoalControlAction::ProposePause) result.goal.pause = control->call;
        }
        const bool valid = request_ ? validGoalWorkspaceSearchRoundResult(*request_, result) :
                                      validGoalControlRoundResult(scope_, result.goal);
        if (!valid) throw Error(Code::Protocol, "Invalid final goal report");
        result_ = std::move(result);
    }

    GoalToolCall acceptCall(const GoalWorkspaceSearchStepReply& response, int number, const std::vector<Tool>& advertised)
    {
        GoalToolCall call;
        if (const auto* control = std::get_if<GoalControlCall>(&response)) {
            if (control->step != number || !validGoalControlCall(scope_, *control))
                throw Error(Code::Protocol, "Unexpected goal tool call");
            call = *control;
        } else {
            const auto& search = std::get<GoalWorkspaceSearchCall>(response);
            if (!request_ || searchReceipt_ || search.step != number || !validGoalWorkspaceSearchCall(*request_, search))
                throw Error(Code::Protocol, "Unexpected goal workspace search");
            call = search;
        }
        const auto& originalId = originalCallId(call);
        if (issuedIds_.contains(originalId) || std::none_of(advertised.cbegin(), advertised.cend(), [&](const Tool& tool) {
                return tool.name == toolName(call);
            })) throw Error(Code::Protocol, "Unexpected goal tool call");
        issuedIds_.insert(originalId);
        return call;
    }

    ModelReply generate(int number, const std::string& continuation, const std::vector<Tool>& advertised)
    {
        std::lock_guard lock(mutex_);
        checkCancellation();
        const GoalWorkspaceSearchStep step{scope_, number, previous_};
        const auto transcript = QJsonDocument::fromJson(QByteArray::fromStdString(continuation));
        const bool valid = request_ ? validGoalWorkspaceSearchStep(*request_, step) : validGoalControlStep(scope_, controlStep(step));
        if (result_ || pending_ || number != nextStep_ || !valid ||
            !transcript.isArray() || transcript.array() != continuation_)
            throw Error(Code::Protocol, "Invalid goal control continuation");

        const auto response = hooks_.generate(step);
        checkCancellation();
        ++nextStep_;
        if (const auto* report = std::get_if<GoalRoundReply>(&response)) {
            acceptReport(*report);
            return {report->report.toUtf8().toStdString(), "[]"};
        }

        pending_ = acceptCall(response, number, advertised);
        return {{}, json(QJsonDocument(wireCall(*pending_)))};
    }

    std::string invokeTool(const std::string& actionId, const Tool& tool, const std::string& arguments, const std::string& originalId)
    {
        std::lock_guard lock(mutex_);
        checkCancellation();
        if (!pending_ || result_ || tool.name != toolName(*pending_) || arguments != toolArguments(*pending_).toUtf8().toStdString() ||
            originalId != originalCallId(*pending_).toUtf8().toStdString())
            throw Error(Code::Protocol, "The goal tool invocation does not match the admitted model call");

        QJsonValue status;
        if (const auto* control = std::get_if<GoalControlCall>(&*pending_)) {
            auto receipt = hooks_.invokeTool(*control);
            checkCancellation();
            if (!validGoalControlReceipt(*control, receipt)) throw Error(Code::Protocol, "Invalid goal tool receipt");
            status = goalControlToolPayload(receipt).value("status");
            previous_ = std::move(receipt);
        } else {
            const GoalWorkspaceSearchInvocation invocation{std::get<GoalWorkspaceSearchCall>(*pending_), QString::fromStdString(actionId)};
            if (!request_ || searchReceipt_ || tool.generation != request_->generation.toUtf8().toStdString() ||
                !goalWorkspaceSearchAction(*request_, invocation))
                throw Error(Code::Protocol, "The workspace search invocation is outside the admitted goal");
            auto receipt = hooks_.search(invocation);
            checkCancellation();
            if (!validGoalWorkspaceSearchReceipt(*request_, invocation, receipt))
                throw Error(Code::Protocol, "Invalid goal workspace search receipt");
            status = QStringLiteral("completed");
            searchReceipt_ = receipt;
            previous_ = std::move(receipt);
        }

        // The gateway owns the provider transcript and receipt body. Wuwe only carries the local outcome.
        const auto rendered = QString::fromUtf8(QJsonDocument(QJsonObject{{"status", status}}).toJson(QJsonDocument::Compact));
        continuation_.append(QJsonObject{{"role", "assistant"}, {"content", QStringLiteral("")},
            {"tool_calls", wireCall(*pending_)}});
        continuation_.append(QJsonObject{{"role", "tool"}, {"content", rendered}, {"tool_call_id", originalCallId(*pending_)}});
        pending_.reset();
        return rendered.toUtf8().toStdString();
    }

    const GoalControlScope scope_;
    const std::optional<GoalWorkspaceSearchRequest> request_;
    GoalWorkspaceSearchHooks hooks_;
    std::mutex mutex_;
    int nextStep_ = 1;
    QJsonArray continuation_;
    QSet<QString> issuedIds_;
    std::optional<GoalToolCall> pending_;
    std::optional<GoalWorkspaceSearchStepReceipt> previous_;
    std::optional<GoalWorkspaceSearchReceipt> searchReceipt_;
    std::optional<GoalWorkspaceSearchRoundResult> result_;
};

} // namespace

GoalControlRoundResult runGoalControl(GoalControlScope scope, GoalControlHooks hooks)
{
    if (!hooks.generate) throw Error(Code::Protocol, "Invalid goal control scope or gateway");
    auto generate = [legacy = std::move(hooks.generate)](GoalWorkspaceSearchStep step) {
        return std::visit([](auto&& output) -> GoalWorkspaceSearchStepReply {
            return std::forward<decltype(output)>(output);
        }, legacy(controlStep(step)));
    };
    return GoalRun(std::move(scope), {std::move(generate), std::move(hooks.invokeTool), {}, std::move(hooks.cancelled)}).complete().goal;
}

GoalWorkspaceSearchRoundResult runGoalWorkspaceSearch(GoalWorkspaceSearchRequest request, GoalWorkspaceSearchHooks hooks)
{
    auto scope = request.scope;
    return GoalRun(std::move(scope), std::move(hooks), std::move(request)).complete();
}

} // namespace loom_ai::engine
