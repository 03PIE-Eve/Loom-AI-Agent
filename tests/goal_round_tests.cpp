#include "service.hpp"
#include <loom_ai/conversation_goal.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QThread>

namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using pr::ErrorCode;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

namespace {
template<class Predicate> void wait(Predicate settled)
{
    QElapsedTimer timeout;
    timeout.start();
    while (!settled() && timeout.elapsed() < 3500) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    CHECK(settled());
}

void rejected(Task task, ErrorCode code)
{
    wait([&] { return task.isReady(); });
    const auto result = task.tryResult();
    CHECK(!result->hasValue() && result->error().code == code);
}

class GoalModel final : public GoalModelPort {
public:
    QVector<GoalRoundId> admitted;
    pr::Promise<void> gate;
    pr::CancellationToken cancel;

    Task evaluate(GoalRoundId round, pr::CancellationToken token, std::shared_ptr<GoalRoundReply> output) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        admitted.append(round);
        if (round.runId == "denied")
            return pr::failedTask(pr::makeError(ErrorCode::ConfigConflict, "Round was not admitted by the model owner"));
        if (round.runId == "invalid-report") return pr::completedTask();
        if (round.runId == "invalid-disposition") {
            *output = {QStringLiteral("Invalid protocol"), static_cast<GoalDisposition>(90)};
            return pr::completedTask();
        }
        *output = {QStringLiteral("研究进度\n\nNext step"), round.number == 3 ? GoalDisposition::Continue : GoalDisposition::Complete};
        if (round.runId.startsWith("held-")) {
            gate = {};
            cancel = std::move(token);
            return gate.task();
        }
        return pr::completedTask();
    }
};

void exercise()
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    const auto services = kernel.services();
    auto instance = kernel.mount(kernel.registerPlugin("goal-round-test", activateAgent).value()).value();
    CHECK(!services.find<GoalRoundPort>({goalRoundKey}).hasValue());
    auto gateway = std::make_shared<GoalModel>();
    auto provider = services.stage<GoalModelPort>({goalModelKey}, gateway).value();
    CHECK(provider.publish().hasValue());
    wait([&] { return services.find<GoalRoundPort>({goalRoundKey}).hasValue(); });
    auto rounds = services.find<GoalRoundPort>({goalRoundKey}).value();
    CHECK(!services.find<AgentPort>({agentKey}).hasValue());

    auto output = std::make_shared<GoalRoundReply>();
    auto run = [&](QString id, int number = 3, pr::CancellationToken token = {}) {
        return rounds.invoke([&, id, number, token](GoalRoundPort& port) {
            return port.run({id, "goal-one", 8, number}, token, output);
        });
    };
    rejected(run("invalid", 0), ErrorCode::InvalidArgument);
    rejected(run("too-many", maxGoalRounds + 1), ErrorCode::InvalidArgument);
    pr::CancellationSource cancelled;
    cancelled.requestCancel();
    rejected(run("unstarted", 1, cancelled.token()), ErrorCode::OperationCancelled);
    CHECK(gateway->admitted.isEmpty());

    rejected(run("denied"), ErrorCode::ConfigConflict);
    rejected(run("invalid-report"), ErrorCode::AbiProtocol);
    rejected(run("invalid-disposition"), ErrorCode::AbiProtocol);
    CHECK(output->report.isEmpty());
    auto valid = run("run-one");
    wait([&] { return valid.isReady(); });
    CHECK(valid.tryResult()->hasValue() && output->report == QStringLiteral("研究进度\n\nNext step") &&
          output->disposition == GoalDisposition::Continue);
    CHECK(gateway->admitted.size() == 4);
    const auto& observed = gateway->admitted.back();
    CHECK(observed.runId == "run-one" && observed.goalId == "goal-one" && observed.revision == 8 && observed.number == 3);
    valid = run("run-two", 4);
    wait([&] { return valid.isReady(); });
    CHECK(valid.tryResult()->hasValue() && output->disposition == GoalDisposition::Complete && gateway->admitted.size() == 5);

    pr::CancellationSource caller;
    *output = {};
    auto stopped = run("held-caller", 5, caller.token());
    wait([&] { return gateway->admitted.size() == 6; });
    rejected(run("held-caller", 6), ErrorCode::ConfigConflict);
    caller.requestCancel();
    wait([&] { return gateway->cancel.isCancellationRequested(); });
    CHECK(!stopped.isReady() && output->report.isEmpty());
    gateway->gate.resolve();
    rejected(stopped, ErrorCode::OperationCancelled);
    CHECK(output->report.isEmpty() && gateway->admitted.size() == 6);

    auto retiring = run("held-provider");
    wait([&] { return gateway->admitted.size() == 7; });
    CHECK(provider.retire().hasValue());
    wait([&] { return gateway->cancel.isCancellationRequested(); });
    CHECK(!retiring.isReady());
    gateway->gate.resolve();
    rejected(retiring, ErrorCode::OperationCancelled);
    wait([&] { return !services.find<GoalRoundPort>({goalRoundKey}).hasValue(); });
    CHECK(output->report.isEmpty() && provider.release().hasValue());

    auto replacement = services.stage<GoalModelPort>({goalModelKey}, gateway).value();
    CHECK(replacement.publish().hasValue());
    wait([&] { return services.find<GoalRoundPort>({goalRoundKey}).hasValue(); });
    rounds = services.find<GoalRoundPort>({goalRoundKey}).value();
    auto shutdownRun = run("held-agent");
    wait([&] { return gateway->admitted.size() == 8; });
    auto shutdown = instance.stop();
    wait([&] { return gateway->cancel.isCancellationRequested(); });
    CHECK(!shutdown.isReady() && !shutdownRun.isReady());
    gateway->gate.resolve();
    rejected(shutdownRun, ErrorCode::OperationCancelled);
    wait([&] { return shutdown.isReady(); });
    CHECK(shutdown.tryResult()->value().quiescent && output->report.isEmpty());
    CHECK(replacement.retire().hasValue() && replacement.release().hasValue());
    auto closed = kernel.close();
    wait([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->value().quiescent && scheduler->close().hasValue());
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { exercise(); }
    catch (const std::exception& error) { qCritical() << error.what(); return 1; }
    return 0;
}
