#include "service.hpp"

#include <loom_ai/plan_review.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QThread>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using pr::ErrorCode;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error(#condition); } while (false)

template<class Predicate>
void waitFor(Predicate predicate)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!predicate() && elapsed.elapsed() < 4000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    CHECK(predicate());
}

void accepted(const Task& task)
{
    waitFor([&] { return task.isReady(); });
    const auto result = task.tryResult();
    if (!result->hasValue()) throw std::runtime_error(result->error().message);
}

void rejected(const Task& task, ErrorCode code)
{
    waitFor([&] { return task.isReady(); });
    const auto result = task.tryResult();
    CHECK(!result->hasValue());
    if (result->error().code != code) throw std::runtime_error(result->error().message);
}

PlanReply samplePlan()
{
    return {{{QStringLiteral("Review the source notes")}, {QStringLiteral("Assemble the checklist")}}};
}

PlanReviewScope scopeFor(const QString& run)
{
    return {QStringLiteral("history-A"), QStringLiteral("conversation-A"), QStringLiteral("workspace-A"), run};
}

class Planner final : public PlanningPort {
public:
    Task plan(const QString& runId, pr::CancellationToken token, std::shared_ptr<PlanReply> output) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        calls.append(runId);
        stop = std::move(token);
        latest = std::move(output);
        *latest = malformed ? PlanReply{{{QStringLiteral("duplicate")}, {QStringLiteral("duplicate")}}} : samplePlan();
        return held ? pending.task() : pr::completedTask();
    }

    void holdNext()
    {
        held = true;
        pending = pr::Promise<void>{};
    }

    void settle()
    {
        held = false;
        pending.resolve();
    }

    QStringList calls;
    pr::CancellationToken stop;
    std::shared_ptr<PlanReply> latest;
    bool malformed = false;

private:
    pr::Promise<void> pending;
    bool held = false;
};

Task prepare(const pr::ServiceRef<PlanReviewPort>& review, const PlanReviewScope& scope,
             const std::shared_ptr<PlanReviewDraft>& output, pr::CancellationToken token = {})
{
    return review.invoke([scope, token, output](PlanReviewPort& service) { return service.prepare(scope, token, output); });
}

Task decide(const pr::ServiceRef<PlanReviewPort>& review, const PlanReviewDraft& draft,
            const PlanReviewDecision& decision, pr::CancellationToken token = {})
{
    return review.invoke([draft, decision, token](PlanReviewPort& service) { return service.decide(draft, decision, token); });
}

void verifyDecision(const pr::ServiceRef<PlanReviewPort>& review, const PlanReviewDraft& draft,
                    const PlanReviewDecision& approval)
{
    for (const auto field : {&PlanReviewScope::historyId, &PlanReviewScope::conversationId,
                             &PlanReviewScope::workspaceId, &PlanReviewScope::runId}) {
        auto altered = draft;
        altered.scope.*field += QStringLiteral("-other");
        CHECK(!planReviewDigest(altered).isEmpty());
        rejected(decide(review, altered, approval), ErrorCode::InvalidArgument);
    }
    auto changedStep = draft;
    changedStep.plan.steps.front().text.append(QStringLiteral(" from a different draft"));
    CHECK(validPlan(changedStep.plan));
    rejected(decide(review, changedStep, approval), ErrorCode::InvalidArgument);

    auto reversed = draft;
    std::swap(reversed.plan.steps[0], reversed.plan.steps[1]);
    CHECK(validPlan(reversed.plan));
    rejected(decide(review, reversed, approval), ErrorCode::InvalidArgument);

    auto otherStamp = approval;
    otherStamp.draftSha256[0] = otherStamp.draftSha256.at(0) == '0' ? '1' : '0';
    rejected(decide(review, draft, otherStamp), ErrorCode::InvalidArgument);
    rejected(decide(review, draft, {approval.draftSha256, PlanReviewChoice::Unspecified}), ErrorCode::InvalidArgument);
    rejected(decide(review, draft, {approval.draftSha256, static_cast<PlanReviewChoice>(42)}), ErrorCode::InvalidArgument);

    const auto declined = PlanReviewDraft{scopeFor("declined-draft"), draft.plan};
    accepted(decide(review, declined, {planReviewDigest(declined), PlanReviewChoice::Reject}));
    accepted(decide(review, draft, approval));
    accepted(decide(review, draft, approval));
}

void exercise()
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto services = kernel.services();
    const auto runtime = kernel.registerPlugin("plan-review-test", activateAgent).value();
    const auto instance = kernel.mount(runtime).value();
    accepted(instance.ready());
    auto portAvailable = [&] { return services.find<PlanReviewPort>({planReviewKey}).hasValue(); };
    CHECK(!portAvailable());

    auto model = std::make_shared<Planner>();
    auto provider = services.stage<PlanningPort>({planningKey}, model).value();
    CHECK(!portAvailable());
    CHECK(provider.publish().hasValue());
    waitFor(portAvailable);
    auto review = services.find<PlanReviewPort>({planReviewKey}).value();
    CHECK(!services.find<AgentPort>({agentKey}).hasValue());

    auto output = std::make_shared<PlanReviewDraft>();
    auto invalid = scopeFor("invalid");
    invalid.workspaceId = QStringLiteral("unexpected\nscope");
    rejected(prepare(review, invalid, output), ErrorCode::InvalidArgument);
    rejected(prepare(review, scopeFor("null-output"), {}), ErrorCode::InvalidArgument);
    CHECK(model->calls.isEmpty());

    const auto scope = scopeFor("saved-plan");
    accepted(prepare(review, scope, output));
    CHECK(model->calls == QStringList{scope.runId});
    CHECK(output->scope.historyId == scope.historyId && output->scope.conversationId == scope.conversationId &&
          output->scope.workspaceId == scope.workspaceId && output->scope.runId == scope.runId);
    CHECK(output->plan.steps.size() == 2 && output->plan.steps[0].text == "Review the source notes" &&
          output->plan.steps[1].text == "Assemble the checklist");
    const auto saved = *output;
    const PlanReviewDecision approval{planReviewDigest(saved), PlanReviewChoice::Approve};
    CHECK(approval.draftSha256.size() == 64);
    *model->latest = PlanReply{{{QStringLiteral("late provider modification")}}};
    CHECK(planReviewDigest(*output) == approval.draftSha256);

    verifyDecision(review, saved, approval);
    CHECK(model->calls.size() == 1);

    auto blockedOutput = std::make_shared<PlanReviewDraft>(saved);
    model->malformed = true;
    rejected(prepare(review, scopeFor("invalid-model-plan"), blockedOutput), ErrorCode::AbiProtocol);
    model->malformed = false;
    CHECK(planReviewDigest(*blockedOutput) == approval.draftSha256);

    pr::CancellationSource alreadyCancelled;
    alreadyCancelled.requestCancel();
    rejected(prepare(review, scopeFor("cancelled-before-call"), blockedOutput, alreadyCancelled.token()), ErrorCode::OperationCancelled);
    rejected(decide(review, saved, approval, alreadyCancelled.token()), ErrorCode::OperationCancelled);
    CHECK(model->calls.size() == 2);

    model->holdNext();
    pr::CancellationSource caller;
    const auto pending = prepare(review, scopeFor("held-request"), blockedOutput, caller.token());
    waitFor([&] { return model->calls.size() == 3; });
    rejected(prepare(review, scopeFor("held-request"), output), ErrorCode::ConfigConflict);
    caller.requestCancel();
    waitFor([&] { return model->stop.isCancellationRequested(); });
    CHECK(!pending.isReady());
    model->settle();
    rejected(pending, ErrorCode::OperationCancelled);
    CHECK(planReviewDigest(*blockedOutput) == approval.draftSha256 && model->calls.size() == 3);

    model->holdNext();
    const auto retiring = prepare(review, scopeFor("provider-retirement"), blockedOutput);
    waitFor([&] { return model->calls.size() == 4; });
    CHECK(provider.retire().hasValue());
    waitFor([&] { return model->stop.isCancellationRequested(); });
    CHECK(!retiring.isReady());
    model->settle();
    rejected(retiring, ErrorCode::OperationCancelled);
    waitFor([&] { return !portAvailable(); });
    accepted(provider.whenUnused());
    CHECK(provider.release().hasValue());
    CHECK(planReviewDigest(*blockedOutput) == approval.draftSha256);

    auto replacement = std::make_shared<Planner>();
    auto replacementProvider = services.stage<PlanningPort>({planningKey}, replacement).value();
    CHECK(replacementProvider.publish().hasValue());
    waitFor(portAvailable);
    const auto stale = decide(review, saved, approval);
    waitFor([&] { return stale.isReady(); });
    CHECK(!stale.tryResult()->hasValue() && replacement->calls.isEmpty());
    review = services.find<PlanReviewPort>({planReviewKey}).value();

    replacement->holdNext();
    const auto pendingAtShutdown = prepare(review, scopeFor("agent-retirement"), blockedOutput);
    waitFor([&] { return replacement->calls.size() == 1; });
    const auto stopped = instance.stop();
    waitFor([&] { return replacement->stop.isCancellationRequested(); });
    CHECK(!stopped.isReady() && !pendingAtShutdown.isReady());
    replacement->settle();
    rejected(pendingAtShutdown, ErrorCode::OperationCancelled);
    waitFor([&] { return stopped.isReady() && !portAvailable(); });
    CHECK(stopped.tryResult()->hasValue() && stopped.tryResult()->value().quiescent);
    CHECK(planReviewDigest(*blockedOutput) == approval.draftSha256);

    const auto newInstance = kernel.mount(runtime).value();
    accepted(newInstance.ready());
    waitFor(portAvailable);
    const auto restored = services.find<PlanReviewPort>({planReviewKey}).value();
    accepted(decide(restored, saved, approval));
    rejected(decide(restored, PlanReviewDraft{scopeFor("different-run"), saved.plan}, approval), ErrorCode::InvalidArgument);
    CHECK(replacement->calls.size() == 1);

    CHECK(replacementProvider.retire().hasValue());
    waitFor([&] { return !portAvailable(); });
    accepted(replacementProvider.whenUnused());
    CHECK(replacementProvider.release().hasValue());
    const auto closed = kernel.close();
    waitFor([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->hasValue() && closed.tryResult()->value().quiescent);
    CHECK(scheduler->close().hasValue());
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { exercise(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return 0;
}
