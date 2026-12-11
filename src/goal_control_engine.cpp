#include "goal_control_engine.hpp"

#include <QJsonDocument>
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

std::string json(const QJsonDocument& document)
{
    return document.toJson(QJsonDocument::Compact).toStdString();
}

QJsonArray wireCall(const GoalControlCall& call)
{
    return {QJsonObject{{"id", call.modelCallId}, {"type", "function"},
        {"function", QJsonObject{{"name", QString::fromLatin1(goalControlToolName(call.action))}, {"arguments", "{}"}}}}};
}

class GoalRun final {
public:
    GoalRun(GoalControlScope scope, GoalControlHooks hooks)
        : scope_(std::move(scope)), hooks_(std::move(hooks)) {}

    GoalControlRoundResult complete()
    {
        if (!validGoalControlScope(scope_) || !hooks_.generate || !hooks_.invokeTool || !hooks_.cancelled)
            throw Error(Code::Protocol, "Invalid goal control scope or gateway");
        auto output = run("Complete one authorized goal round.", Hooks{
            .catalog = [this] { return catalog(); },
            .model = [this](int step, const auto& continuation, const auto& tools) {
                return generate(step, continuation, tools);
            },
            .execute = [this](const auto&, const Tool& tool, const auto& arguments, const auto& originalId) {
                return invokeTool(tool, arguments, originalId);
            },
            .cancelled = hooks_.cancelled,
        });
        checkCancellation();
        if (!result_ || pending_ || output != result_->reply.report.toUtf8().toStdString())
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
        if (!previous_) return {readGoal, proposePause};
        if (previous_->call.action == GoalControlAction::ReadCurrent) return {proposePause};
        return {};
    }

    ModelReply generate(int number, const std::string& continuation, const std::vector<Tool>& advertised)
    {
        std::lock_guard lock(mutex_);
        checkCancellation();
        const GoalControlStep step{scope_, number, previous_};
        const auto transcript = QJsonDocument::fromJson(QByteArray::fromStdString(continuation));
        if (result_ || pending_ || !validGoalControlStep(scope_, step) ||
            !transcript.isArray() || transcript.array() != continuation_)
            throw Error(Code::Protocol, "Invalid goal control continuation");

        const auto response = hooks_.generate(step);
        checkCancellation();
        if (const auto* report = std::get_if<GoalRoundReply>(&response)) {
            GoalControlRoundResult result{*report, {}};
            if (previous_ && previous_->call.action == GoalControlAction::ProposePause) result.pause = previous_->call;
            if (!validGoalControlRoundResult(scope_, result))
                throw Error(Code::Protocol, "Invalid final goal report");
            result_ = std::move(result);
            return {report->report.toUtf8().toStdString(), "[]"};
        }

        const auto& call = std::get<GoalControlCall>(response);
        if (!validGoalControlCall(scope_, call) || call.step != number ||
            (previous_ && previous_->call.modelCallId == call.modelCallId) ||
            std::none_of(advertised.cbegin(), advertised.cend(), [&](const Tool& tool) {
                return tool.name == goalControlToolName(call.action);
            })) throw Error(Code::Protocol, "Unexpected goal tool call");

        pending_ = call;
        return {{}, json(QJsonDocument(wireCall(call)))};
    }

    std::string invokeTool(const Tool& tool, const std::string& arguments, const std::string& originalId)
    {
        std::lock_guard lock(mutex_);
        checkCancellation();
        if (!pending_ || result_ || tool.name != goalControlToolName(pending_->action) || arguments != "{}" ||
            originalId != pending_->modelCallId.toUtf8().toStdString())
            throw Error(Code::Protocol, "The goal tool invocation does not match the admitted model call");

        auto receipt = hooks_.invokeTool(*pending_);
        checkCancellation();
        if (!validGoalControlReceipt(*pending_, receipt)) throw Error(Code::Protocol, "Invalid goal tool receipt");

        // Wuwe dispatches the tool, while the gateway builds model messages from the full typed receipt.
        // Carry only the status through Wuwe so report-size goals do not consume its output projection budget.
        const QJsonObject status{{"status", goalControlToolPayload(receipt).value("status")}};
        const auto rendered = QString::fromUtf8(QJsonDocument(status).toJson(QJsonDocument::Compact));
        continuation_.append(QJsonObject{{"role", "assistant"}, {"content", QStringLiteral("")},
            {"tool_calls", wireCall(*pending_)}});
        continuation_.append(QJsonObject{{"role", "tool"}, {"content", rendered}, {"tool_call_id", pending_->modelCallId}});
        pending_.reset();
        previous_ = std::move(receipt);
        return rendered.toUtf8().toStdString();
    }

    GoalControlScope scope_;
    GoalControlHooks hooks_;
    std::mutex mutex_;
    QJsonArray continuation_;
    std::optional<GoalControlCall> pending_;
    std::optional<GoalControlReceipt> previous_;
    std::optional<GoalControlRoundResult> result_;
};

} // namespace

GoalControlRoundResult runGoalControl(GoalControlScope scope, GoalControlHooks hooks)
{
    return GoalRun(std::move(scope), std::move(hooks)).complete();
}

} // namespace loom_ai::engine
