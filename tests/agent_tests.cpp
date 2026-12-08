#include "service.hpp"
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QThread>
#include <QDebug>
#include <stdexcept>

namespace pr = plugin_runtime;
using namespace loom_ai::ports;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

template<class Predicate> void wait(Predicate condition)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!condition() && elapsed.elapsed() < 3500) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    CHECK(condition());
}

class Model final : public ModelPort {
public:
    bool repeat = false;
    bool badTool = false;
    int calls = 0;
    Task generate(ModelStep step, Delta delta, std::shared_ptr<ModelReply> reply) override {
        ++calls;
        CHECK(step.tools.size() == 1 && step.tools[0].generation == "g1");
        if (step.continuation.isEmpty() || repeat) {
            const QJsonObject fn{{"name", badTool ? "unknown" : "read_material"}, {"arguments", "{\"materialId\":\"M\"}"}};
            reply->toolCalls = {QJsonObject{{"id", "c"}, {"type", "function"}, {"function", fn}}};
        } else {
            CHECK(step.referencedMaterials == QStringList{"M"});
            CHECK(step.continuation.last().toObject()["content"] == "tool text");
            CHECK(step.continuation.last().toObject()["tool_call_id"] == "c");
            if (delta) delta("answer");
            reply->text = "answer";
        }
        return pr::completedTask();
    }
};

class Harness final : public HarnessPort {
public:
    bool automatic = false;
    int executions = 0;
    RunInput last;
    ToolAction action;
    std::shared_ptr<ToolReply> output;
    pr::Promise<void> gate;
    QVector<ToolDescription> tools() const override { return {{"read_material", "g1", {}}}; }
    Task execute(const RunInput& input, ToolAction call, Update update, std::shared_ptr<ToolReply> reply) override {
        ++executions;
        CHECK(call.runId == input.runId && call.generation == "g1" && call.arguments["materialId"] == "M");
        gate = {};
        action = std::move(call); last = input; output = std::move(reply);
        if (automatic) answer(action.runId, action.actionId, true);
        else if (update) update({action.actionId, "approval", "read_material"});
        return gate.task();
    }
    bool answer(const QString& runId, const QString& actionId, bool allow) override {
        if (gate.task().isReady() || runId != action.runId || actionId != action.actionId) return false;
        if (!allow) return gate.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "rejected"));
        *output = {"tool text", {"M"}};
        return gate.resolve();
    }
};

static void test()
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto registry = kernel.services();
    auto agentRuntime = kernel.registerPlugin("agent-test", activateAgent).value();
    auto agentInstance = kernel.mount(agentRuntime).value();
    wait([&] { return agentInstance.ready().isReady(); });
    CHECK(!registry.find<AgentPort>({agentKey}).hasValue());
    auto model = std::make_shared<Model>();
    auto h = std::make_shared<Harness>();
    auto modelHandle = registry.stage<ModelPort>({modelKey}, model).value();
    auto harnessHandle = registry.stage<HarnessPort>({harnessKey}, h).value();
    CHECK(modelHandle.publish().hasValue() && harnessHandle.publish().hasValue());
    wait([&] { return registry.find<AgentPort>({agentKey}).hasValue(); });
    auto agent = registry.find<AgentPort>({agentKey}).value();
    auto reply = std::make_shared<AgentReply>();
    pr::CancellationSource caller;
    RunInput input{"r1", "summarize", {"M"}, {}, caller.token()};
    QString delta; QStringList events;
    auto start = [&] {
        return agent.invoke([&](AgentPort& p) {
            return p.start(input, [&](const QString& v) { delta += v; },
                [&](const PublicUpdate& u) { events.append(u.kind); }, reply);
        });
    };
    auto success = start();
    wait([&] { return h->executions == 1; });
    auto duplicate = start();
    wait([&] { return duplicate.isReady(); });
    CHECK(!duplicate.tryResult()->hasValue() && duplicate.tryResult()->error().code == pr::ErrorCode::ConfigConflict);
    CHECK(agent.withService([&](AgentPort& p) {
        CHECK(!p.answer("wrong", h->action.actionId, true));
        CHECK(p.answer("r1", h->action.actionId, true));
    }).hasValue());
    wait([&] { return success.isReady(); });
    CHECK(success.tryResult()->hasValue() && reply->text == "answer" && delta == "answer");
    CHECK(events.contains("approval") && reply->references == QStringList{"M"});

    input.runId = "r2";
    auto refuse = start();
    wait([&] { return h->last.runId == "r2"; });
    CHECK(agent.withService([&](AgentPort& p) { CHECK(p.answer("r2", h->action.actionId, false)); }).hasValue());
    wait([&] { return refuse.isReady(); });
    CHECK(!refuse.tryResult()->hasValue());

    input.runId = "bad";
    model->badTool = true;
    auto missing = start();
    wait([&] { return missing.isReady(); });
    CHECK(missing.tryResult()->error().code == pr::ErrorCode::DependencyMissing && h->executions == 2);
    model->badTool = false;

    input.runId = "loop";
    model->repeat = true;
    h->automatic = true;
    auto limit = start();
    wait([&] { return limit.isReady(); });
    CHECK(limit.tryResult()->error().code == pr::ErrorCode::StepLimitExceeded);
    CHECK(h->executions == 18);
    model->repeat = false;
    h->automatic = false;

    input.runId = "stopping";
    auto stopped = start();
    wait([&] { return h->last.runId == input.runId; });
    caller.requestCancel();
    wait([&] { return h->last.cancel.isCancellationRequested(); });
    CHECK(!stopped.isReady());
    h->gate.resolve();
    wait([&] { return stopped.isReady(); });
    CHECK(stopped.tryResult()->error().code == pr::ErrorCode::OperationCancelled);

    input.runId = "retiring";
    input.cancel = {};
    auto interrupted = start();
    wait([&] { return h->last.runId == input.runId; });
    auto shutdown = agentInstance.stop();
    wait([&] { return h->last.cancel.isCancellationRequested(); });
    CHECK(!shutdown.isReady() && !interrupted.isReady());
    h->gate.resolve();
    wait([&] { return shutdown.isReady() && interrupted.isReady(); });
    CHECK(shutdown.tryResult()->value().quiescent && !interrupted.tryResult()->hasValue());
    CHECK(!registry.find<AgentPort>({agentKey}).hasValue());
    CHECK(modelHandle.retire().hasValue() && modelHandle.release().hasValue());
    CHECK(harnessHandle.retire().hasValue() && harnessHandle.release().hasValue());
    auto closed = kernel.close();
    wait([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->value().quiescent);
    CHECK(scheduler->close().hasValue());
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { test(); }
    catch (const std::exception& ex) { qCritical() << ex.what(); return 1; }
    return 0;
}
