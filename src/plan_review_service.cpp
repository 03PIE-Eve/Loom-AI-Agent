#include "plan_review_service.hpp"
#include "plan_review_engine.hpp"
#include <loom_ai/plan_review.hpp>
#include <QHash>
#include <QTimer>
#include <chrono>
#include <future>
#include <optional>
#include <utility>

namespace {
namespace pr = plugin_runtime;
namespace review = loom_ai::review;
using namespace loom_ai::ports;
using pr::ErrorCode;
using pr::makeError;

struct ActiveReview {
    PlanReviewDraft draft;
    PlanReviewChoice choice = PlanReviewChoice::Unspecified;
    pr::CancellationToken caller;
    pr::CancellationSource stop;
    pr::Promise<void> done;
    std::shared_ptr<PlanReviewDraft> output;
    std::shared_ptr<PlanReply> modelOutput;
    std::optional<Task> planning;
    std::future<review::PlanGate> gate;
};

class PlanReviews final : public PlanReviewPort {
public:
    explicit PlanReviews(pr::ServiceRef<PlanningPort> planner) : planner_(std::move(planner))
    {
        timer_.setInterval(15);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    void bindLifetime(pr::CancellationToken lifetime) { lifetime_ = std::move(lifetime); }

    Task prepare(PlanReviewScope scope, pr::CancellationToken caller,
                 std::shared_ptr<PlanReviewDraft> output) override
    {
        if (!output || !validPlanReviewScope(scope))
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid plan review scope or output"));
        if (const auto failure = admissionError(scope.runId, caller)) return pr::failedTask(*failure);

        auto work = std::make_shared<ActiveReview>();
        work->draft.scope = std::move(scope);
        work->caller = std::move(caller);
        work->output = std::move(output);
        work->modelOutput = std::make_shared<PlanReply>();
        track(work);
        try {
            work->planning = planner_.invoke([work, lifetime = lifetime_](PlanningPort& planner) {
                const auto stop = work->stop.token();
                if (stop.isCancellationRequested() || work->caller.isCancellationRequested() || lifetime.isCancellationRequested())
                    return pr::failedTask(cancelled());
                return planner.plan(work->draft.scope.runId, stop, work->modelOutput);
            });
        } catch (...) {
            finish(work, makeError(ErrorCode::CallbackFailed, "Cannot start plan drafting"));
        }
        return work->done.task();
    }

    Task decide(PlanReviewDraft draft, PlanReviewDecision decision, pr::CancellationToken caller) override
    {
        if (!matchesPlanReviewDecision(draft, decision))
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Plan review decision does not match the draft"));
        if (const auto failure = admissionError(draft.scope.runId, caller)) return pr::failedTask(*failure);

        auto work = std::make_shared<ActiveReview>();
        work->draft = std::move(draft);
        work->choice = decision.choice;
        work->caller = std::move(caller);
        track(work);
        try {
            startGate(work, decision.draftSha256);
        } catch (...) {
            finish(work, makeError(ErrorCode::CallbackFailed, "Cannot start plan review"));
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
    static pr::ErrorInfo cancelled() { return makeError(ErrorCode::OperationCancelled, "Plan review cancelled"); }

    std::optional<pr::ErrorInfo> admissionError(const QString& run, const pr::CancellationToken& caller) const
    {
        if (retiring_ || lifetime_.isCancellationRequested())
            return makeError(ErrorCode::ServiceRetiring, "Plan review service is retiring");
        if (caller.isCancellationRequested()) return cancelled();
        if (active_.contains(run)) return makeError(ErrorCode::ConfigConflict, "Plan review Run is already active");
        return std::nullopt;
    }

    void track(const std::shared_ptr<ActiveReview>& work)
    {
        active_.insert(work->draft.scope.runId, work);
        if (!timer_.isActive()) timer_.start();
    }

    bool stopping(ActiveReview& work) const
    {
        if (retiring_ || lifetime_.isCancellationRequested() || work.caller.isCancellationRequested())
            work.stop.requestCancel();
        return work.stop.token().isCancellationRequested();
    }

    void startGate(const std::shared_ptr<ActiveReview>& work, const QByteArray& digest)
    {
        const bool approve = work->choice == PlanReviewChoice::Approve;
        auto cancelled = [stop = work->stop.token(), caller = work->caller, lifetime = lifetime_] {
            return stop.isCancellationRequested() || caller.isCancellationRequested() || lifetime.isCancellationRequested();
        };
        work->gate = std::async(std::launch::async, [id = digest.toStdString(), approve, cancelled] {
            return review::runPlanGate(id, approve, cancelled);
        });
    }

    void pollPlanning(const std::shared_ptr<ActiveReview>& work)
    {
        const auto result = work->planning->tryResult();
        if (!result) return;
        work->planning.reset();
        if (stopping(*work)) return finish(work, cancelled());
        if (!result->hasValue()) return finish(work, result->error());

        work->draft.plan = std::move(*work->modelOutput);
        work->modelOutput.reset();
        const auto digest = planReviewDigest(work->draft);
        if (digest.isEmpty())
            return finish(work, makeError(ErrorCode::AbiProtocol, "Planning service returned an invalid review draft"));
        startGate(work, digest);
    }

    void pollGate(const std::shared_ptr<ActiveReview>& work)
    {
        if (!work->gate.valid() || work->gate.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        const auto result = work->gate.get();
        if (stopping(*work) || result == review::PlanGate::Cancelled) return finish(work, cancelled());
        const auto expected = work->choice == PlanReviewChoice::Approve ? review::PlanGate::Accepted : review::PlanGate::Waiting;
        if (result != expected)
            return finish(work, makeError(ErrorCode::AbiProtocol, "Wuwe returned an unexpected plan review state"));
        if (work->output) *work->output = work->draft;
        finish(work);
    }

    void poll()
    {
        const auto pending = active_.values();
        for (const auto& work : pending) {
            stopping(*work);
            try {
                if (work->planning) pollPlanning(work);
                else pollGate(work);
            } catch (...) {
                finish(work, makeError(ErrorCode::CallbackFailed, "Plan review callback failed"));
            }
        }
    }

    void finish(const std::shared_ptr<ActiveReview>& work, std::optional<pr::ErrorInfo> error = {})
    {
        active_.remove(work->draft.scope.runId);
        if (error) work->done.reject(std::move(*error));
        else work->done.resolve();
        if (active_.isEmpty()) {
            timer_.stop();
            if (retiring_) drained_.resolve();
        }
    }

    pr::ServiceRef<PlanningPort> planner_;
    pr::CancellationToken lifetime_;
    QHash<QString, std::shared_ptr<ActiveReview>> active_;
    QTimer timer_;
    pr::Promise<void> drained_;
    bool retiring_ = false;
};
}

plugin_runtime::Runtime planReviewRuntime()
{
    return pr::Runtime([](pr::Context context) {
        auto planner = context.consume<PlanningPort>({planningKey});
        if (!planner.hasValue()) return pr::failedTask(planner.error());
        auto service = std::make_shared<PlanReviews>(planner.value());
        const auto lifetime = context.effect([service](pr::EffectSetupContext scope) {
            service->bindLifetime(scope.cancellation());
            const auto cleanup = scope.addCleanup([service] { return service->retire(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, "agent.plan-review");
        if (!lifetime.hasValue()) return pr::failedTask(lifetime.error());
        const auto port = context.provide<PlanReviewPort>({planReviewKey}, service);
        return port.hasValue() ? lifetime.value().ready() : pr::failedTask(port.error());
    }, {pr::ServiceRequirement::of<PlanningPort>({planningKey})},
       {pr::ServiceOutput::of<PlanReviewPort>({planReviewKey})});
}
