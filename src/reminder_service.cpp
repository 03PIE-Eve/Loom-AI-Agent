#include "reminder_service.hpp"
#include "orchestration.hpp"
#include <QHash>
#include <QTimer>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using pr::ErrorCode;
using pr::makeError;

struct ActiveProposal {
    pr::CancellationSource stop;
    pr::CancellationToken caller;
    std::shared_ptr<ReminderProposal> output;
    pr::Promise<void> done;
    std::unique_ptr<ReminderProposalOrchestration> worker;
};

class ReminderProposals final : public ReminderProposalPort {
public:
    explicit ReminderProposals(pr::ServiceRef<ReminderProposalModelPort> model) : model_(std::move(model))
    {
        timer_.setInterval(15);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    void bindLifetime(pr::CancellationToken value) { lifetime_ = std::move(value); }

    Task propose(QString id, pr::CancellationToken caller, std::shared_ptr<ReminderProposal> output) override
    {
        if (retiring_ || lifetime_.isCancellationRequested())
            return pr::failedTask(makeError(ErrorCode::ServiceRetiring, "Reminder proposal service is retiring"));
        if (id.isEmpty() || id.size() > 128 || id.trimmed() != id || !output)
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid reminder proposal identity or output"));
        if (caller.isCancellationRequested()) return pr::failedTask(cancelled());
        if (active_.contains(id))
            return pr::failedTask(makeError(ErrorCode::ConfigConflict, "Reminder proposal is already active"));

        auto work = std::make_shared<ActiveProposal>();
        work->caller = caller;
        work->output = std::move(output);
        active_.insert(id, work);
        if (!timer_.isActive()) timer_.start();
        try {
            const auto token = work->stop.token();
            work->worker = std::make_unique<ReminderProposalOrchestration>(id, token, [token, caller, lifetime = lifetime_] {
                return token.isCancellationRequested() || caller.isCancellationRequested() || lifetime.isCancellationRequested();
            });
            work->worker->start(model_);
        } catch (...) {
            finish(id, work, makeError(ErrorCode::CallbackFailed, "Cannot start reminder proposal"));
        }
        return work->done.task();
    }

    Task retire()
    {
        retiring_ = true;
        for (const auto& work : active_) work->stop.requestCancel();
        if (active_.isEmpty()) drained_.resolve();
        return drained_.task();
    }

private:
    static pr::ErrorInfo cancelled() { return makeError(ErrorCode::OperationCancelled, "Reminder proposal cancelled"); }

    void poll()
    {
        const auto pending = active_;
        for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
            const auto& work = it.value();
            if (retiring_ || lifetime_.isCancellationRequested() || work->caller.isCancellationRequested())
                work->stop.requestCancel();
            auto result = work->worker->poll();
            if (!result) continue;
            if (work->stop.token().isCancellationRequested() || work->caller.isCancellationRequested() ||
                lifetime_.isCancellationRequested()) {
                finish(it.key(), work, cancelled());
            } else if (!result->hasValue()) {
                finish(it.key(), work, result->error());
            } else {
                *work->output = std::move(result->value());
                finish(it.key(), work);
            }
        }
    }

    void finish(const QString& id, const std::shared_ptr<ActiveProposal>& work, std::optional<pr::ErrorInfo> error = {})
    {
        active_.remove(id);
        if (error) work->done.reject(std::move(*error));
        else work->done.resolve();
        if (active_.isEmpty()) {
            timer_.stop();
            if (retiring_) drained_.resolve();
        }
    }

    pr::ServiceRef<ReminderProposalModelPort> model_;
    pr::CancellationToken lifetime_;
    QHash<QString, std::shared_ptr<ActiveProposal>> active_;
    QTimer timer_;
    pr::Promise<void> drained_;
    bool retiring_ = false;
};
}

plugin_runtime::Runtime reminderProposalRuntime()
{
    return pr::Runtime([](pr::Context context) {
        const auto gateway = context.consume<ReminderProposalModelPort>({reminderProposalModelKey});
        if (!gateway.hasValue()) return pr::failedTask(gateway.error());
        auto service = std::make_shared<ReminderProposals>(gateway.value());
        const auto lifetime = context.effect([service](pr::EffectSetupContext scope) {
            service->bindLifetime(scope.cancellation());
            const auto cleanup = scope.addCleanup([service] { return service->retire(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, "agent.reminder-proposals");
        if (!lifetime.hasValue()) return pr::failedTask(lifetime.error());
        const auto port = context.provide<ReminderProposalPort>({reminderProposalKey}, service);
        return port.hasValue() ? lifetime.value().ready() : pr::failedTask(port.error());
    }, {pr::ServiceRequirement::of<ReminderProposalModelPort>({reminderProposalModelKey})},
       {pr::ServiceOutput::of<ReminderProposalPort>({reminderProposalKey})});
}
