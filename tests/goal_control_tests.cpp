#include "goal_control_engine.hpp"
#include "service.hpp"

#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <atomic>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
namespace pr = plugin_runtime;
namespace engine = loom_ai::engine;
using namespace loom_ai::ports;
using pr::ErrorCode;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__func__) + ':' + std::to_string(__LINE__) + ": " #condition); } while (false)

GoalControlScope scopeFor(QString run = QStringLiteral("original-run"))
{
    return {"history-one", "conversation-one", "actual-workspace", "attempt-one", {std::move(run), "goal-one", 4, 2}};
}

const auto report = QStringLiteral("已核对本轮目标\n本轮报告保留原样。");
const auto objective = QStringLiteral("在原会话继续\n保留现有结果");

GoalControlCall readCall(const GoalControlScope& scope)
{
    return {scope, 1, "call_Read003", GoalControlAction::ReadCurrent};
}

GoalControlCall pauseCall(const GoalControlScope& scope, int step = 2)
{
    return {scope, step, "call_Pause004", GoalControlAction::ProposePause};
}

GoalControlReceipt accepted(const GoalControlCall& call)
{
    if (call.action == GoalControlAction::ReadCurrent) return {call, GoalControlSnapshot{objective, 8}};
    return {call, {}};
}

GoalRoundReply finalReport() { return {report, GoalDisposition::Continue}; }

struct Script {
    Script(GoalControlScope scope, QVector<GoalControlStepReply> replies)
        : scope(std::move(scope)), replies(std::move(replies)) {}

    engine::GoalControlHooks hooks()
    {
        return {
            [this](GoalControlStep step) -> GoalControlStepReply {
                const std::lock_guard lock(mutex);
                CHECK(validGoalControlStep(scope, step) && step.number == steps.size() + 1 && steps.size() < replies.size());
                steps.append(step);
                return replies.at(steps.size() - 1);
            },
            [this](GoalControlCall call) {
                const std::lock_guard lock(mutex);
                CHECK(validGoalControlCall(scope, call));
                calls.append(call);
                if (cancelInTool) cancelled = true;
                if (resolveTool) return resolveTool(call);
                return accepted(call);
            },
            [this] { return cancelled.load(); }
        };
    }

    const GoalControlScope scope;
    const QVector<GoalControlStepReply> replies;
    QVector<GoalControlStep> steps;
    QVector<GoalControlCall> calls;
    std::function<GoalControlReceipt(const GoalControlCall&)> resolveTool;
    bool cancelInTool = false;
    std::atomic<bool> cancelled{false};
    std::mutex mutex;
};

void assertPrevious(const GoalControlStep& step, const GoalControlReceipt& expected)
{
    CHECK(step.previous && sameGoalControlCall(step.previous->call, expected.call));
    CHECK(step.previous->snapshot.has_value() == expected.snapshot.has_value());
    if (expected.snapshot) {
        CHECK(step.previous->snapshot->objective == expected.snapshot->objective);
        CHECK(step.previous->snapshot->roundLimit == expected.snapshot->roundLimit);
    }
}

void engineProtocol()
{
    const auto scope = scopeFor();
    const auto read = readCall(scope);
    const auto pause = pauseCall(scope);
    Script both(scope, {read, pause, finalReport()});
    const auto result = engine::runGoalControl(scope, both.hooks());
    CHECK(result.reply.report == report && result.reply.disposition == GoalDisposition::Continue);
    CHECK(result.pause && sameGoalControlCall(*result.pause, pause));
    CHECK(both.steps.size() == 3 && both.calls.size() == 2 && !both.steps[0].previous);
    CHECK(sameGoalControlCall(both.calls[0], read) && sameGoalControlCall(both.calls[1], pause));
    assertPrevious(both.steps[1], accepted(read));
    assertPrevious(both.steps[2], accepted(pause));

    Script readOnly(scope, {read, finalReport()});
    CHECK(!engine::runGoalControl(scope, readOnly.hooks()).pause);
    CHECK(readOnly.steps.size() == 2 && readOnly.calls.size() == 1);
    assertPrevious(readOnly.steps[1], accepted(read));

    const GoalControlReceipt fullRead{read, GoalControlSnapshot{QString(8192, QLatin1Char('x')), 8}};
    Script fullObjective(scope, {read, finalReport()});
    fullObjective.resolveTool = [&](const GoalControlCall&) { return fullRead; };
    CHECK(!engine::runGoalControl(scope, fullObjective.hooks()).pause);
    CHECK(fullObjective.steps.size() == 2 && fullObjective.calls.size() == 1);
    assertPrevious(fullObjective.steps[1], fullRead);

    const auto immediatePause = pauseCall(scope, 1);
    Script pauseOnly(scope, {immediatePause, finalReport()});
    const auto paused = engine::runGoalControl(scope, pauseOnly.hooks());
    CHECK(paused.pause && sameGoalControlCall(*paused.pause, immediatePause));
    CHECK(pauseOnly.steps.size() == 2 && pauseOnly.calls.size() == 1);
    assertPrevious(pauseOnly.steps[1], accepted(immediatePause));

    const GoalRoundReply complete{report, GoalDisposition::Complete};
    Script direct(scope, {complete});
    const auto directReply = engine::runGoalControl(scope, direct.hooks());
    CHECK(!directReply.pause && directReply.reply.report == report && directReply.reply.disposition == GoalDisposition::Complete);
    CHECK(direct.steps.size() == 1 && direct.calls.isEmpty());
}

void expectEngineError(Script& script, engine::Code code, int stepCount, int callCount)
{
    bool rejected = false;
    try { engine::runGoalControl(script.scope, script.hooks()); }
    catch (const engine::Error& error) { rejected = error.code == code; }
    CHECK(rejected && script.steps.size() == stepCount && script.calls.size() == callCount);
}

void engineRejections()
{
    const auto selected = scopeFor();
    const auto read = readCall(selected);
    auto foreign = read;
    foreign.scope.attemptId = "a-new-attempt";
    Script scopeMismatch(selected, {foreign});
    expectEngineError(scopeMismatch, engine::Code::Protocol, 1, 0);

    Script wrongStep(selected, {pauseCall(selected)});
    expectEngineError(wrongStep, engine::Code::Protocol, 1, 0);

    auto replay = pauseCall(selected);
    replay.modelCallId = read.modelCallId;
    Script duplicate(selected, {read, replay});
    expectEngineError(duplicate, engine::Code::Protocol, 2, 1);

    Script afterPause(selected, {pauseCall(selected, 1), pauseCall(selected)});
    expectEngineError(afterPause, engine::Code::Protocol, 2, 1);

    Script receiptMismatch(selected, {read, finalReport()});
    receiptMismatch.resolveTool = [](const auto& call) {
        auto receipt = accepted(call);
        receipt.call.modelCallId = "spoofed_receipt_id";
        return receipt;
    };
    expectEngineError(receiptMismatch, engine::Code::Protocol, 1, 1);

    Script invalidFinal(selected, {pauseCall(selected, 1), GoalRoundReply{}});
    expectEngineError(invalidFinal, engine::Code::Protocol, 2, 1);

    Script notStarted(selected, {read});
    notStarted.cancelled = true;
    expectEngineError(notStarted, engine::Code::Cancelled, 0, 0);

    Script cancelledReceipt(selected, {read, finalReport()});
    cancelledReceipt.cancelInTool = true;
    expectEngineError(cancelledReceipt, engine::Code::Cancelled, 1, 1);
}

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
    CHECK(!result->hasValue() && result->error().code == code);
}

class LegacyModel final : public GoalModelPort {
public:
    Task evaluate(GoalRoundId, pr::CancellationToken, std::shared_ptr<GoalRoundReply> out) override
    {
        *out = finalReport();
        return pr::completedTask();
    }
};

class ControlModel final : public GoalControlModelPort {
public:
    Task generate(GoalControlStep step, pr::CancellationToken, std::shared_ptr<GoalControlStepReply> out) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(validGoalControlStep(scope, step) && step.number == calls.size() + 1);
        ++generations;
        if (step.number == 1) {
            *out = readCall(scope);
        } else if (step.number == 2) {
            assertPrevious(step, accepted(readCall(scope)));
            *out = pauseCall(scope);
        } else {
            assertPrevious(step, accepted(pauseCall(scope)));
            *out = finalReport();
        }
        return pr::completedTask();
    }

    Task invokeTool(GoalControlCall call, pr::CancellationToken stop, std::shared_ptr<GoalControlReceipt> out) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(sameGoalControlCall(calls.isEmpty() ? readCall(scope) : pauseCall(scope), call));
        calls.append(call);
        *out = accepted(call);
        if (holdPause && call.action == GoalControlAction::ProposePause) {
            token = std::move(stop);
            return gate.task();
        }
        return pr::completedTask();
    }

    const GoalControlScope scope = scopeFor();
    int generations = 0;
    QVector<GoalControlCall> calls;
    bool holdPause = false;
    pr::Promise<void> gate;
    pr::CancellationToken token;
};

Task run(const pr::ServiceRef<GoalControlRoundPort>& service, const GoalControlScope& scope,
         const std::shared_ptr<GoalControlRoundResult>& output)
{
    return service.invoke([scope, output](GoalControlRoundPort& round) { return round.run(scope, {}, output); });
}

void detachedCompatibility(bool stopAgent)
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto services = kernel.services();
    auto instance = checked(kernel.mount(checked(kernel.registerPlugin("goal-control-test", activateAgent))));
    completed(instance.ready());
    CHECK(!services.find<GoalRoundPort>({goalRoundKey}).hasValue());
    CHECK(!services.find<GoalControlRoundPort>({goalControlRoundKey}).hasValue());

    auto gateway = checked(services.stage<GoalModelPort>({goalModelKey}, std::make_shared<LegacyModel>()));
    CHECK(gateway.publish().hasValue());
    waitFor([&] { return services.find<GoalRoundPort>({goalRoundKey}).hasValue(); });
    auto legacy = checked(services.find<GoalRoundPort>({goalRoundKey}));
    const auto exerciseLegacy = [&] {
        const auto output = std::make_shared<GoalRoundReply>();
        completed(legacy.invoke([output](GoalRoundPort& port) {
            return port.run({"legacy-run", "legacy-goal", 3, 2}, {}, output);
        }));
        CHECK(output->report == report);
    };
    exerciseLegacy();
    CHECK(!services.find<GoalControlRoundPort>({goalControlRoundKey}).hasValue());

    auto model = std::make_shared<ControlModel>();
    model->holdPause = true;
    auto control = checked(services.stage<GoalControlModelPort>({goalControlModelKey}, model));
    CHECK(control.publish().hasValue());
    waitFor([&] { return services.find<GoalControlRoundPort>({goalControlRoundKey}).hasValue(); });
    const auto service = checked(services.find<GoalControlRoundPort>({goalControlRoundKey}));
    auto output = std::make_shared<GoalControlRoundResult>(GoalControlRoundResult{{"sentinel", GoalDisposition::Blocked}, {}});
    try {
        auto malformed = model->scope;
        malformed.attemptId.clear();
        rejected(run(service, malformed, output), ErrorCode::InvalidArgument);
        CHECK(model->generations == 0 && output->reply.report == "sentinel");

        const auto running = run(service, model->scope, output);
        waitFor([&] { return model->calls.size() == 2 || running.isReady(); });
        CHECK(!running.isReady() && model->calls.size() == 2 && model->generations == 2);
        auto duplicate = model->scope;
        duplicate.attemptId = "changed-attempt";
        rejected(run(service, duplicate, output), ErrorCode::ConfigConflict);
        CHECK(model->generations == 2);

        const auto stopped = stopAgent ? std::optional{instance.stop()} : std::nullopt;
        if (!stopAgent) CHECK(control.retire().hasValue());
        const auto drained = control.whenUnused();
        waitFor([&] { return model->token.isCancellationRequested(); });
        CHECK(!running.isReady() && (stopped ? !stopped->isReady() : !drained.isReady()));
        CHECK(output->reply.report == "sentinel" && !output->pause);
        CHECK(model->gate.resolve());
        rejected(running, ErrorCode::OperationCancelled);
        CHECK(output->reply.report == "sentinel" && !output->pause && model->generations == 2);
        waitFor([&] { return !services.find<GoalControlRoundPort>({goalControlRoundKey}).hasValue(); });
        if (stopped) {
            waitFor([&] { return stopped->isReady(); });
            const auto result = stopped->tryResult();
            CHECK(result->hasValue() && result->value().quiescent);
            CHECK(control.retire().hasValue());
            completed(control.whenUnused());
            CHECK(control.release().hasValue());
        } else {
            completed(drained);
            CHECK(control.release().hasValue());
            exerciseLegacy();
        }
    } catch (...) {
        model->gate.resolve();
        const auto closed = kernel.close();
        waitFor([&] { return closed.isReady(); });
        throw;
    }
    CHECK(gateway.retire().hasValue());
    completed(gateway.whenUnused());
    CHECK(gateway.release().hasValue());
    const auto closed = kernel.close();
    waitFor([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->hasValue() && closed.tryResult()->value().quiescent && scheduler->close().hasValue());
}
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    try {
        const std::string_view mode = argc > 1 ? argv[1] : "";
        if (mode == "protocol") engineProtocol();
        else if (mode == "rejections") engineRejections();
        else if (mode == "gateway-retirement") detachedCompatibility(false);
        else if (mode == "agent-retirement") detachedCompatibility(true);
        else return 2;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
