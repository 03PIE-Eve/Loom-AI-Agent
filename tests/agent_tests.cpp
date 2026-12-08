#include "service.hpp"
#include "timed_tool.hpp"
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/planning.hpp>
#include <loom_ai/preset_policies.hpp>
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
    bool forceToolCall = false;
    bool lastAdvertisedRead = false;
    Delta streamingDelta;
    pr::CancellationToken streamingStop;
    pr::Promise<void> streamDone;
    Task generate(ModelStep step, Delta delta, std::shared_ptr<ModelReply> reply) override {
        ++calls;
        if (step.runId == "streaming-retirement") {
            streamingStop = step.cancel;
            streamingDelta = std::move(delta);
            streamingDelta("first chunk");
            return streamDone.task();
        }
        lastAdvertisedRead = !step.tools.isEmpty();
        if (step.tools.isEmpty() && !forceToolCall) {
            reply->text = "analysis";
            return pr::completedTask();
        }
        if (lastAdvertisedRead) CHECK(step.tools.size() == 1 && step.tools[0].generation == "g1");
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
    bool readReady = true;
    std::unique_ptr<fixture::TimedTool> timedTool;
    QVector<ToolDescription> tools() const override {
        QVector<ToolDescription> tools{{"other_tool", "g2", {}}};
        if (readReady) tools.append({"read_material", "g1", {}});
        return tools;
    }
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
        if (runId == "retiring") {
            if (timedTool) return false;
            timedTool = std::make_unique<fixture::TimedTool>();
            return true;
        }
        *output = {"tool text", {"M"}};
        return gate.resolve();
    }
};

class Planner final : public PlanningPort {
public:
    pr::Promise<void> gate;
    pr::CancellationToken stop;
    bool hold = false;
    Task plan(const QString&, pr::CancellationToken token, std::shared_ptr<PlanReply> output) override
    {
        stop = token;
        output->steps = {{"Sort the cards"}, {"Label the boxes"}};
        return hold ? gate.task() : pr::completedTask();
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

    auto presets = registry.find<AgentPresetPort>({agentPresetsKey}).value();
    CHECK(presets.withService([](AgentPresetPort& p) {
        const auto choices = p.presets();
        CHECK(choices.size() == 2 && choices[0].id == "materials" && !choices[0].label.isEmpty()
              && choices[1].id == "analysis" && !choices[1].label.isEmpty());
    }).hasValue());
    auto runPreset = [&](const QString& preset) {
        return presets.invoke([&, preset](AgentPresetPort& p) {
            return p.start({input, preset}, {}, {}, reply);
        });
    };
    auto noPlan = runPreset("plan");
    wait([&] { return noPlan.isReady(); });
    CHECK(noPlan.tryResult()->error().code == pr::ErrorCode::DependencyMissing);
    auto planner = std::make_shared<Planner>();
    auto planningHandle = registry.stage<PlanningPort>({planningKey}, planner).value();
    CHECK(planningHandle.publish().hasValue());
    const auto policies = registry.find<AgentPresetPoliciesPort>({agentPresetPoliciesKey}).value();
    auto planOffered = [&] {
        bool offered = false;
        CHECK(policies.withService([&](AgentPresetPoliciesPort& p) {
            for (const auto& policy : p.policies()) {
                CHECK(policy.acceptsMaterials == (policy.id == "materials"));
                if (policy.id == "plan") offered = true;
            }
        }).hasValue());
        return offered;
    };
    wait(planOffered);
    input.runId = "my-plan";
    QVector<PublicUpdate> planEvents;
    const auto beforePlan = model->calls;
    auto planned = presets.invoke([&](AgentPresetPort& p) {
        return p.start({input, "plan"}, {}, [&](const PublicUpdate& u) { planEvents.append(u); }, reply);
    });
    wait([&] { return planned.isReady(); });
    CHECK(planned.tryResult()->hasValue() && model->calls == beforePlan && h->executions == 1);
    CHECK(planEvents.size() == 3 && planEvents.at(1).id == "plan.step.1" && planEvents.at(1).kind == "plan_step" &&
          planEvents.at(2).text == "Label the boxes" && reply->text == "- [ ] Sort the cards\n- [ ] Label the boxes");
    planner->hold = true;
    input.runId = "planner-loss";
    auto lost = runPreset("plan");
    CHECK(planningHandle.retire().hasValue());
    wait([&] { return planner->stop.isCancellationRequested(); });
    planner->gate.resolve();
    wait([&] { return lost.isReady(); });
    CHECK(!lost.tryResult()->hasValue() && planningHandle.release().hasValue() && !planOffered());
    input.runId = "unknown";
    const auto before = model->calls;
    auto unknown = runPreset("oops");
    wait([&] { return unknown.isReady(); });
    CHECK(unknown.tryResult()->error().code == pr::ErrorCode::InvalidArgument && model->calls == before);
    input.runId = "messages";
    auto messages = runPreset("analysis");
    wait([&] { return messages.isReady(); });
    CHECK(messages.tryResult()->hasValue() && reply->text == "analysis" && !model->lastAdvertisedRead && h->executions == 1);
    input.runId = "forbidden";
    model->forceToolCall = true;
    auto forbidden = runPreset("analysis");
    wait([&] { return forbidden.isReady(); });
    CHECK(!forbidden.tryResult()->hasValue() && h->executions == 1);
    model->forceToolCall = false;
    h->readReady = false;
    input.runId = "missing material tool";
    auto absent = runPreset("materials");
    wait([&] { return absent.isReady(); });
    CHECK(absent.tryResult()->hasValue() && !model->lastAdvertisedRead && h->executions == 1);
    h->readReady = true;

    input.runId = "r2";
    auto refuse = runPreset({});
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
    CHECK(agent.withService([&](AgentPort& p) { CHECK(p.answer(input.runId, h->action.actionId, true)); }).hasValue());
    wait([&] { return h->timedTool && h->timedTool->resultReady(); });
    const auto timeout = h->timedTool->result();
    CHECK(timeout == std::errc::timed_out && h->timedTool->callbackActive() && !interrupted.isReady());
    RunInput streamInput{"streaming-retirement", "answer", {}, {}, {}};
    QString streamed;
    auto streamReply = std::make_shared<AgentReply>();
    auto streaming = agent.invoke([&](AgentPort& port) {
        return port.start(streamInput, [&](const QString& chunk) { streamed += chunk; }, {}, streamReply);
    });
    wait([&] { return streamed == "first chunk"; });
    auto shutdown = agentInstance.stop();
    wait([&] { return h->last.cancel.isCancellationRequested() && model->streamingStop.isCancellationRequested(); });
    CHECK(!shutdown.isReady() && !interrupted.isReady());
    model->streamingDelta("late chunk");
    CHECK(streamed == "first chunk");
    CHECK(h->timedTool->callbackActive());
    h->timedTool->releaseAndJoin();
    CHECK(!h->timedTool->callbackActive());
    h->gate.reject(pr::makeError(pr::ErrorCode::CallbackFailed, timeout.message()));
    wait([&] { return interrupted.isReady(); });
    CHECK(!shutdown.isReady() && !streaming.isReady());
    model->streamingDelta = {};
    model->streamDone.resolve();
    wait([&] { return shutdown.isReady() && streaming.isReady(); });
    CHECK(streaming.tryResult()->error().code == pr::ErrorCode::OperationCancelled);
    CHECK(streamReply->text.isEmpty() && streamed == "first chunk");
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
