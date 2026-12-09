#include "goal_service.hpp"
#include "orchestration.hpp"
#include <QHash>
#include <QTimer>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using pr::ErrorCode;
using pr::makeError;

struct ActiveRound {
    pr::CancellationSource stop;
    pr::CancellationToken caller;
    std::shared_ptr<GoalRoundReply> output;
    pr::Promise<void> done;
    std::unique_ptr<GoalOrchestration> worker;
};

class GoalRounds final : public GoalRoundPort {
public:
    explicit GoalRounds(pr::ServiceRef<GoalModelPort> model) : model_(std::move(model))
    {
        timer_.setInterval(15);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    void bindLifetime(pr::CancellationToken value) { lifetime_ = std::move(value); }

    Task run(GoalRoundId round, pr::CancellationToken caller, std::shared_ptr<GoalRoundReply> output) override
    {
        if (retiring_ || lifetime_.isCancellationRequested())
            return pr::failedTask(makeError(ErrorCode::ServiceRetiring, "Goal service is retiring"));
        if (round.runId.trimmed().isEmpty() || round.goalId.trimmed().isEmpty() || !round.revision ||
            round.number < 1 || round.number > maxGoalRounds || !output)
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid goal round identity or output"));
        if (caller.isCancellationRequested()) return pr::failedTask(cancelled());
        if (active_.contains(round.runId))
            return pr::failedTask(makeError(ErrorCode::ConfigConflict, "Goal Run is already active"));

        const auto id = round.runId;
        auto work = std::make_shared<ActiveRound>();
        work->caller = caller;
        work->output = std::move(output);
        active_.insert(id, work);
        if (!timer_.isActive()) timer_.start();
        try {
            const auto token = work->stop.token();
            work->worker = std::make_unique<GoalOrchestration>(std::move(round), token, [token, caller, lifetime = lifetime_] {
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

    pr::ServiceRef<GoalModelPort> model_;
    pr::CancellationToken lifetime_;
    QHash<QString, std::shared_ptr<ActiveRound>> active_;
    QTimer timer_;
    pr::Promise<void> drained_;
    bool retiring_ = false;
};
}

plugin_runtime::Runtime goalRoundRuntime()
{
    return pr::Runtime([](pr::Context context) {
        auto gateway = context.consume<GoalModelPort>({goalModelKey});
        if (!gateway.hasValue()) return pr::failedTask(gateway.error());
        auto service = std::make_shared<GoalRounds>(gateway.value());
        const auto lifetime = context.effect([service](pr::EffectSetupContext scope) {
            service->bindLifetime(scope.cancellation());
            const auto cleanup = scope.addCleanup([service] { return service->retire(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, "agent.goal-rounds");
        if (!lifetime.hasValue()) return pr::failedTask(lifetime.error());
        const auto output = context.provide<GoalRoundPort>({goalRoundKey}, service);
        return output.hasValue() ? lifetime.value().ready() : pr::failedTask(output.error());
    }, {pr::ServiceRequirement::of<GoalModelPort>({goalModelKey})},
       {pr::ServiceOutput::of<GoalRoundPort>({goalRoundKey})});
}
