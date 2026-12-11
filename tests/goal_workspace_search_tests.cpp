#include "service.hpp"

#include <loom_ai/goal_workspace_search.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <QVector>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using pr::ErrorCode;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__func__) + ':' + std::to_string(__LINE__) + ": " #condition); } while (false)

using Request = GoalWorkspaceSearchRequest;
using SearchCall = GoalWorkspaceSearchCall;
using Invocation = GoalWorkspaceSearchInvocation;
using SearchReceipt = GoalWorkspaceSearchReceipt;
using Step = GoalWorkspaceSearchStep;
using Reply = GoalWorkspaceSearchStepReply;
using Result = GoalWorkspaceSearchRoundResult;
using Previous = std::optional<GoalWorkspaceSearchStepReceipt>;

const auto query = QStringLiteral("  搜索 \"Quartz\"\t ");
const auto report = QStringLiteral("已核对工作区正文。\n保留原始报告。");

Request requestFor(QString run)
{
    return {{"history-one", "conversation-one", "actual-workspace", "attempt-one", {std::move(run), "goal-one", 4, 2}},
            "harness-search-generation", QByteArray(64, 'a')};
}

SearchCall searchCall(const Request& request, int step = 1)
{
    return {request.scope, step, "provider-search/raw.0007", query};
}

GoalControlCall readCall(const Request& request)
{
    return {request.scope, 1, "provider-read/raw.001", GoalControlAction::ReadCurrent};
}

GoalControlCall pauseCall(const Request& request)
{
    return {request.scope, 2, "provider-pause/raw.001", GoalControlAction::ProposePause};
}

GoalRoundReply finalReport() { return {report, GoalDisposition::Continue}; }

template<class T> T checked(pr::Result<T> result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}

template<class Predicate> void waitFor(Predicate predicate)
{
    QElapsedTimer deadline;
    deadline.start();
    while (!predicate() && deadline.elapsed() < 5000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
    }
    CHECK(predicate());
}

void completed(const Task& task)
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
    if (result->error().code != code)
        throw std::runtime_error("Unexpected Agent error: " + result->error().message);
}

bool samePrevious(const Previous& accepted, const Previous& actual, const Request& request)
{
    if (!accepted || !actual) return !accepted && !actual;
    if (const auto* search = std::get_if<SearchReceipt>(&*accepted)) {
        const auto* returned = std::get_if<SearchReceipt>(&*actual);
        return returned && validGoalWorkspaceSearchReceipt(request, search->invocation, *returned) &&
               search->receipt.resultSha256 == returned->receipt.resultSha256;
    }
    const auto& expected = std::get<GoalControlReceipt>(*accepted);
    const auto* returned = std::get_if<GoalControlReceipt>(&*actual);
    return returned && sameGoalControlCall(expected.call, returned->call) &&
           goalControlToolPayload(expected) == goalControlToolPayload(*returned);
}

class WorkspaceModel final : public GoalWorkspaceSearchModelPort {
public:
    enum class SearchOutcome { Success, Denied, WrongScope, WrongAction, Hold };

    void reset(Request request, QVector<Reply> replies, SearchOutcome outcome = SearchOutcome::Success)
    {
        request_ = std::move(request);
        replies_ = std::move(replies);
        outcome_ = outcome;
        accepted_ = std::nullopt;
        generated = 0;
        searches.clear();
        controls.clear();
        token = {};
    }

    Task generate(Step step, pr::CancellationToken, std::shared_ptr<Reply> output) override
    {
        const auto count = ++generated;
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(validGoalWorkspaceSearchStep(request_, step) && step.number == count);
        CHECK(count <= replies_.size() && samePrevious(accepted_, step.previous, request_));
        *output = replies_.at(count - 1);
        return pr::completedTask();
    }

    Task invokeTool(GoalControlCall call, pr::CancellationToken, std::shared_ptr<GoalControlReceipt> output) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(generated > 0 && sameGoalControlCall(std::get<GoalControlCall>(replies_.at(generated - 1)), call));
        controls.append(call);
        *output = {call, {}};
        if (call.action == GoalControlAction::ReadCurrent) output->snapshot = GoalControlSnapshot{QStringLiteral("当前目标"), 8};
        accepted_ = *output;
        return pr::completedTask();
    }

    Task search(Invocation invocation, pr::CancellationToken stop, std::shared_ptr<SearchReceipt> output) override
    {
        searches.append(invocation);
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(generated > 0 && searches.size() == 1);
        const auto& call = std::get<SearchCall>(replies_.at(generated - 1));
        CHECK(sameGoalControlScope(call.scope, invocation.call.scope) && call.step == invocation.call.step &&
              call.query == invocation.call.query && call.modelCallId == invocation.call.modelCallId);
        CHECK(invocation.actionId == QStringLiteral("step-%1-action-1").arg(call.step));
        if (outcome_ == SearchOutcome::Denied)
            return pr::failedTask(pr::makeError(ErrorCode::OperationCancelled, "Workspace action denied"));

        const auto action = goalWorkspaceSearchAction(request_, invocation);
        CHECK(action && action->wireCallId == call.modelCallId && action->query == query &&
              action->generation == request_.generation && action->runId == request_.scope.round.runId);
        *output = {invocation, {*action, request_.scopeSha256, QByteArray(64, 'd')}};
        if (outcome_ == SearchOutcome::WrongScope) output->receipt.scopeSha256 = QByteArray(64, 'b');
        if (outcome_ == SearchOutcome::WrongAction) output->receipt.action.actionId = "forged-local-action";
        accepted_ = *output;
        if (outcome_ == SearchOutcome::Hold) {
            token = std::move(stop);
            return gate.task();
        }
        return pr::completedTask();
    }

    int generated = 0;
    QVector<Invocation> searches;
    QVector<GoalControlCall> controls;
    pr::Promise<void> gate;
    pr::CancellationToken token;

private:
    Request request_;
    QVector<Reply> replies_;
    SearchOutcome outcome_ = SearchOutcome::Success;
    Previous accepted_;
};

class LegacyModel final : public GoalModelPort {
public:
    Task evaluate(GoalRoundId, pr::CancellationToken, std::shared_ptr<GoalRoundReply> output) override
    {
        *output = finalReport();
        return pr::completedTask();
    }
};

class ControlModel final : public GoalControlModelPort {
public:
    Task generate(GoalControlStep step, pr::CancellationToken, std::shared_ptr<GoalControlStepReply> output) override
    {
        CHECK(step.number == 1 && !step.previous);
        *output = finalReport();
        return pr::completedTask();
    }

    Task invokeTool(GoalControlCall, pr::CancellationToken, std::shared_ptr<GoalControlReceipt>) override
    {
        return pr::failedTask(pr::makeError(ErrorCode::AbiProtocol, "Unexpected fallback goal tool"));
    }
};

Task run(const pr::ServiceRef<GoalWorkspaceSearchRoundPort>& service, Request request, std::shared_ptr<Result> output,
         pr::CancellationToken stop = {})
{
    return service.invoke([request = std::move(request), output = std::move(output), stop](GoalWorkspaceSearchRoundPort& round) {
        return round.run(request, stop, output);
    });
}

std::shared_ptr<Result> sentinel()
{
    return std::make_shared<Result>(Result{{{"sentinel", GoalDisposition::Blocked}, {}}, {}});
}

void unchanged(const Result& output)
{
    CHECK(output.goal.reply.report == "sentinel" && output.goal.reply.disposition == GoalDisposition::Blocked &&
          !output.goal.pause && !output.search);
}

struct Runtime {
    Runtime()
    {
        completed(agent.ready());
        CHECK(!kernel.services().find<GoalWorkspaceSearchRoundPort>({goalWorkspaceSearchRoundKey}).hasValue());
    }

    void close()
    {
        const auto closed = kernel.close();
        waitFor([&] { return closed.isReady(); });
        CHECK(closed.tryResult()->hasValue() && closed.tryResult()->value().quiescent && scheduler->close().hasValue());
    }

    std::shared_ptr<pr::qt::QtScheduler> scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel{scheduler};
    pr::Instance agent = checked(kernel.mount(checked(kernel.registerPlugin("goal-workspace-search-test", activateAgent))));
};

auto publishGateway(Runtime& runtime, const std::shared_ptr<WorkspaceModel>& model)
{
    auto gateway = checked(runtime.kernel.services().stage<GoalWorkspaceSearchModelPort>({goalWorkspaceSearchModelKey}, model));
    CHECK(gateway.publish().hasValue());
    waitFor([&] { return runtime.kernel.services().find<GoalWorkspaceSearchRoundPort>({goalWorkspaceSearchRoundKey}).hasValue(); });
    return gateway;
}

void protocol()
{
    Runtime runtime;
    const auto services = runtime.kernel.services();
    auto model = std::make_shared<WorkspaceModel>();
    auto gateway = publishGateway(runtime, model);
    CHECK(!services.find<GoalRoundPort>({goalRoundKey}).hasValue());
    CHECK(!services.find<GoalControlRoundPort>({goalControlRoundKey}).hasValue());
    const auto service = checked(services.find<GoalWorkspaceSearchRoundPort>({goalWorkspaceSearchRoundKey}));

    const auto first = requestFor("search-before-pause");
    const auto pause = pauseCall(first);
    model->reset(first, {searchCall(first), pause, finalReport()});
    auto result = sentinel();
    completed(run(service, first, result));
    CHECK(result->goal.reply.report == report && result->goal.reply.disposition == GoalDisposition::Continue);
    CHECK(result->goal.pause && sameGoalControlCall(*result->goal.pause, pause));
    CHECK(result->search && validGoalWorkspaceSearchReceipt(first, model->searches.value(0), *result->search));
    CHECK(result->search->receipt.resultSha256 == QByteArray(64, 'd'));
    CHECK(model->generated == 3 && model->searches.size() == 1 && model->controls.size() == 1);

    const auto second = requestFor("read-before-search");
    const auto read = readCall(second);
    model->reset(second, {read, searchCall(second, 2), finalReport()});
    result = sentinel();
    completed(run(service, second, result));
    CHECK(!result->goal.pause && result->goal.reply.report == report && result->search);
    CHECK(validGoalWorkspaceSearchReceipt(second, model->searches.value(0), *result->search));
    CHECK(result->search->invocation.actionId == "step-2-action-1");
    CHECK(model->generated == 3 && model->searches.size() == 1 && model->controls.size() == 1);

    const auto direct = requestFor("goal-report-without-search");
    model->reset(direct, {GoalRoundReply{report, GoalDisposition::Complete}});
    result = sentinel();
    completed(run(service, direct, result));
    CHECK(!result->search && !result->goal.pause && result->goal.reply.report == report &&
          result->goal.reply.disposition == GoalDisposition::Complete);
    CHECK(model->generated == 1 && model->searches.isEmpty() && model->controls.isEmpty());

    auto legacy = checked(services.stage<GoalModelPort>({goalModelKey}, std::make_shared<LegacyModel>()));
    auto control = checked(services.stage<GoalControlModelPort>({goalControlModelKey}, std::make_shared<ControlModel>()));
    CHECK(legacy.publish().hasValue());
    CHECK(control.publish().hasValue());
    waitFor([&] { return services.find<GoalRoundPort>({goalRoundKey}).hasValue() &&
                         services.find<GoalControlRoundPort>({goalControlRoundKey}).hasValue(); });
    CHECK(gateway.retire().hasValue());
    completed(gateway.whenUnused());
    CHECK(gateway.release().hasValue());
    waitFor([&] { return !services.find<GoalWorkspaceSearchRoundPort>({goalWorkspaceSearchRoundKey}).hasValue(); });
    auto legacyOutput = std::make_shared<GoalRoundReply>();
    completed(checked(services.find<GoalRoundPort>({goalRoundKey})).invoke([legacyOutput](GoalRoundPort& round) {
        return round.run({"legacy-run", "legacy-goal", 3, 2}, {}, legacyOutput);
    }));
    CHECK(legacyOutput->report == report);
    auto controlOutput = std::make_shared<GoalControlRoundResult>();
    const auto controlScope = requestFor("control-fallback-run").scope;
    completed(checked(services.find<GoalControlRoundPort>({goalControlRoundKey})).invoke([controlScope, controlOutput](GoalControlRoundPort& round) {
        return round.run(controlScope, {}, controlOutput);
    }));
    CHECK(controlOutput->reply.report == report && !controlOutput->pause);
    CHECK(control.retire().hasValue());
    completed(control.whenUnused());
    CHECK(control.release().hasValue());
    CHECK(legacy.retire().hasValue());
    completed(legacy.whenUnused());
    CHECK(legacy.release().hasValue());
    runtime.close();
}

void rejections()
{
    Runtime runtime;
    auto model = std::make_shared<WorkspaceModel>();
    auto gateway = publishGateway(runtime, model);
    const auto service = checked(runtime.kernel.services().find<GoalWorkspaceSearchRoundPort>({goalWorkspaceSearchRoundKey}));
    const auto output = sentinel();
    using Outcome = WorkspaceModel::SearchOutcome;

    auto invalid = requestFor("invalid-admission");
    invalid.scope.workspaceId.clear();
    rejected(run(service, invalid, output), ErrorCode::InvalidArgument);
    unchanged(*output);
    CHECK(model->generated == 0);

    auto selected = requestFor("foreign-action");
    auto foreign = searchCall(selected);
    foreign.scope.attemptId = "other-attempt";
    model->reset(selected, {foreign});
    rejected(run(service, selected, output), ErrorCode::AbiProtocol);
    unchanged(*output);
    CHECK(model->generated == 1 && model->searches.isEmpty());

    selected = requestFor("repeated-search");
    auto repeated = searchCall(selected, 2);
    repeated.modelCallId = "second-provider-call";
    model->reset(selected, {searchCall(selected), repeated});
    rejected(run(service, selected, output), ErrorCode::AbiProtocol);
    unchanged(*output);
    CHECK(model->generated == 2 && model->searches.size() == 1 && model->controls.isEmpty());

    selected = requestFor("duplicate-wire-id-across-tools");
    auto duplicate = searchCall(selected, 2);
    duplicate.modelCallId = readCall(selected).modelCallId;
    model->reset(selected, {readCall(selected), duplicate});
    rejected(run(service, selected, output), ErrorCode::AbiProtocol);
    unchanged(*output);
    CHECK(model->generated == 2 && model->searches.isEmpty() && model->controls.size() == 1);

    for (const auto outcome : {Outcome::WrongScope, Outcome::WrongAction, Outcome::Denied}) {
        selected = requestFor(QStringLiteral("search-rejection-%1").arg(int(outcome)));
        model->reset(selected, {searchCall(selected), finalReport()}, outcome);
        rejected(run(service, selected, output), outcome == Outcome::Denied ? ErrorCode::OperationCancelled : ErrorCode::AbiProtocol);
        unchanged(*output);
        CHECK(model->generated == 1 && model->searches.size() == 1);
    }

    selected = requestFor("cancelled-during-search");
    model->reset(selected, {searchCall(selected), finalReport()}, Outcome::Hold);
    try {
        pr::CancellationSource caller;
        const auto running = run(service, selected, output, caller.token());
        waitFor([&] { return model->searches.size() == 1 || running.isReady(); });
        CHECK(!running.isReady() && model->generated == 1);
        caller.requestCancel();
        waitFor([&] { return model->token.isCancellationRequested(); });
        CHECK(!running.isReady());
        CHECK(model->gate.resolve());
        rejected(running, ErrorCode::OperationCancelled);
        unchanged(*output);
        CHECK(model->generated == 1 && model->searches.size() == 1);
    } catch (...) {
        model->gate.resolve();
        runtime.close();
        throw;
    }

    CHECK(gateway.retire().hasValue());
    completed(gateway.whenUnused());
    CHECK(gateway.release().hasValue());
    runtime.close();
}

void retirement(bool stopAgent)
{
    Runtime runtime;
    const auto services = runtime.kernel.services();
    auto model = std::make_shared<WorkspaceModel>();
    auto gateway = publishGateway(runtime, model);
    const auto service = checked(services.find<GoalWorkspaceSearchRoundPort>({goalWorkspaceSearchRoundKey}));
    const auto request = requestFor("search-drain");
    model->reset(request, {searchCall(request), finalReport()}, WorkspaceModel::SearchOutcome::Hold);
    const auto output = sentinel();

    try {
        const auto running = run(service, request, output);
        waitFor([&] { return model->searches.size() == 1 || running.isReady(); });
        CHECK(!running.isReady() && model->generated == 1);
        auto duplicate = request;
        duplicate.scope.attemptId = "another-attempt";
        rejected(run(service, duplicate, output), ErrorCode::ConfigConflict);
        CHECK(model->generated == 1 && model->searches.size() == 1);

        const auto agentStopped = stopAgent ? std::optional{runtime.agent.stop()} : std::nullopt;
        if (!stopAgent) CHECK(gateway.retire().hasValue());
        const auto gatewayDrained = gateway.whenUnused();
        waitFor([&] { return model->token.isCancellationRequested(); });
        CHECK(!running.isReady() && (agentStopped ? !agentStopped->isReady() : !gatewayDrained.isReady()));
        unchanged(*output);

        CHECK(model->gate.resolve());
        rejected(running, ErrorCode::OperationCancelled);
        unchanged(*output);
        CHECK(model->generated == 1 && model->searches.size() == 1);
        waitFor([&] { return !services.find<GoalWorkspaceSearchRoundPort>({goalWorkspaceSearchRoundKey}).hasValue(); });

        if (agentStopped) {
            waitFor([&] { return agentStopped->isReady(); });
            CHECK(agentStopped->tryResult()->hasValue() && agentStopped->tryResult()->value().quiescent);
            CHECK(gateway.retire().hasValue());
        }
        completed(gateway.whenUnused());
        CHECK(gateway.release().hasValue());
    } catch (...) {
        model->gate.resolve();
        runtime.close();
        throw;
    }
    runtime.close();
}
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    try {
        const std::string_view mode = argc > 1 ? argv[1] : "";
        if (mode == "protocol") protocol();
        else if (mode == "rejections") rejections();
        else if (mode == "gateway-retirement") retirement(false);
        else if (mode == "agent-retirement") retirement(true);
        else return 2;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
