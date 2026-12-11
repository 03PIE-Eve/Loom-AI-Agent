#include "goal_service.hpp"
#include "orchestration.hpp"
#include <QHash>
#include <QTimer>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using pr::ErrorCode;
using pr::makeError;

bool validRound(const GoalRoundId& round)
{
    return !round.runId.trimmed().isEmpty() && !round.goalId.trimmed().isEmpty() && round.revision &&
        round.number >= 1 && round.number <= maxGoalRounds;
}

bool validRound(const GoalControlScope& scope) { return validGoalControlScope(scope); }
bool validRound(const GoalWorkspaceSearchRequest& request) { return validGoalWorkspaceSearchRequest(request); }

const QString& runId(const GoalRoundId& round) { return round.runId; }
const QString& runId(const GoalControlScope& scope) { return scope.round.runId; }
const QString& runId(const GoalWorkspaceSearchRequest& request) { return runId(request.scope); }

template<class RoundPort, class ModelPort, class Identity, class Reply, class Worker>
class GoalRounds final : public RoundPort {
    struct ActiveRound {
        pr::CancellationSource stop;
        pr::CancellationToken caller;
        std::shared_ptr<Reply> output;
        pr::Promise<void> done;
        std::unique_ptr<Worker> worker;
    };

public:
    explicit GoalRounds(pr::ServiceRef<ModelPort> model) : model_(std::move(model))
    {
        timer_.setInterval(15);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    void bindLifetime(pr::CancellationToken value) { lifetime_ = std::move(value); }

    Task run(Identity round, pr::CancellationToken caller, std::shared_ptr<Reply> output) override
    {
        if (retiring_ || lifetime_.isCancellationRequested())
            return pr::failedTask(makeError(ErrorCode::ServiceRetiring, "Goal service is retiring"));
        if (!validRound(round) || !output)
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid goal round identity or output"));
        if (caller.isCancellationRequested()) return pr::failedTask(cancelled());
        const auto id = runId(round);
        if (active_.contains(id))
            return pr::failedTask(makeError(ErrorCode::ConfigConflict, "Goal Run is already active"));

        auto work = std::make_shared<ActiveRound>();
        work->caller = caller;
        work->output = std::move(output);
        active_.insert(id, work);
        if (!timer_.isActive()) timer_.start();
        try {
            const auto token = work->stop.token();
            work->worker = std::make_unique<Worker>(std::move(round), token, [token, caller, lifetime = lifetime_] {
                return token.isCancellationRequested() || caller.isCancellationRequested() || lifetime.isCancellationRequested();
            });
            work->worker->start(model_);
        } catch (...) {
            finish(id, work, makeError(ErrorCode::CallbackFailed, "Cannot start goal work round"));
        }
        return work->done.task();
    }

    Task retire()
    {
        retiring_ = true;
        for (const auto& entry : active_) entry->stop.requestCancel();
        if (active_.isEmpty()) drained_.resolve();
        return drained_.task();
    }

private:
    static pr::ErrorInfo cancelled() { return makeError(ErrorCode::OperationCancelled, "Goal work round cancelled"); }

    void poll()
    {
        const auto pending = active_;
        for (auto entry = pending.constBegin(); entry != pending.constEnd(); ++entry) {
            const auto& work = entry.value();
            if (retiring_ || lifetime_.isCancellationRequested() || work->caller.isCancellationRequested())
                work->stop.requestCancel();
            auto result = work->worker->poll();
            if (!result) continue;
            if (work->stop.token().isCancellationRequested() || work->caller.isCancellationRequested() ||
                lifetime_.isCancellationRequested()) {
                finish(entry.key(), work, cancelled());
            } else if (!result->hasValue()) {
                finish(entry.key(), work, result->error());
            } else {
                *work->output = std::move(result->value());
                finish(entry.key(), work);
            }
        }
    }

    void finish(const QString& id, const std::shared_ptr<ActiveRound>& work, std::optional<pr::ErrorInfo> error = {})
    {
        active_.remove(id);
        if (error) work->done.reject(std::move(*error));
        else work->done.resolve();
        if (active_.isEmpty()) {
            timer_.stop();
            if (retiring_) drained_.resolve();
        }
    }

    pr::ServiceRef<ModelPort> model_;
    pr::CancellationToken lifetime_;
    QHash<QString, std::shared_ptr<ActiveRound>> active_;
    QTimer timer_;
    pr::Promise<void> drained_;
    bool retiring_ = false;
};
template<class RoundPort, class ModelPort, class Identity, class Reply, class Worker>
pr::Runtime goalRuntime(const char* modelKey, const char* roundKey, const char* effectName)
{
    return pr::Runtime([modelKey, roundKey, effectName](pr::Context context) {
        auto gateway = context.consume<ModelPort>({modelKey});
        if (!gateway.hasValue()) return pr::failedTask(gateway.error());
        auto service = std::make_shared<GoalRounds<RoundPort, ModelPort, Identity, Reply, Worker>>(gateway.value());
        const auto lifetime = context.effect([service](pr::EffectSetupContext scope) {
            service->bindLifetime(scope.cancellation());
            const auto cleanup = scope.addCleanup([service] { return service->retire(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, effectName);
        if (!lifetime.hasValue()) return pr::failedTask(lifetime.error());
        const auto output = context.provide<RoundPort>({roundKey}, service);
        return output.hasValue() ? lifetime.value().ready() : pr::failedTask(output.error());
    }, {pr::ServiceRequirement::of<ModelPort>({modelKey})},
       {pr::ServiceOutput::of<RoundPort>({roundKey})});
}
} // namespace

plugin_runtime::Runtime goalRoundRuntime()
{
    return goalRuntime<GoalRoundPort, GoalModelPort, GoalRoundId, GoalRoundReply, GoalOrchestration>(
        goalModelKey, goalRoundKey, "agent.goal-rounds");
}

plugin_runtime::Runtime goalControlRuntime()
{
    return goalRuntime<GoalControlRoundPort, GoalControlModelPort, GoalControlScope, GoalControlRoundResult,
                       GoalControlOrchestration>(goalControlModelKey, goalControlRoundKey, "agent.goal-control");
}

plugin_runtime::Runtime goalWorkspaceSearchRuntime()
{
    return goalRuntime<GoalWorkspaceSearchRoundPort, GoalWorkspaceSearchModelPort, GoalWorkspaceSearchRequest,
                       GoalWorkspaceSearchRoundResult, GoalWorkspaceSearchOrchestration>(
        goalWorkspaceSearchModelKey, goalWorkspaceSearchRoundKey, "agent.goal-workspace-search");
}
