#include "service.hpp"
#include <loom_ai/agent_context.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHash>
#include <QThread>
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace pr = plugin_runtime;
using namespace loom_ai::ports;

namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

template<class Predicate> void wait(Predicate condition, const char* message)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!condition() && elapsed.elapsed() < 4000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    if (!condition()) throw std::runtime_error(message);
}

const QJsonObject readCall{{"id", "wire-call"}, {"type", "function"}, {"function", QJsonObject{
    {"name", "read_material"}, {"arguments", R"({"materialId":"M"})"}}}};

ToolDescription readTool()
{
    return {"read_material", "approved-generation", QJsonObject{{"name", "read_material"},
        {"description", "Read one approved document"},
        {"parameters", QJsonObject{{"type", "object"}, {"additionalProperties", false},
             {"required", QJsonArray{"materialId"}}, {"properties", QJsonObject{
                 {"materialId", QJsonObject{{"type", "string"}}}}}}}}};
}

const QJsonArray expectedContinuation{
    QJsonObject{{"role", "assistant"}, {"content", QString{}}, {"tool_calls", QJsonArray{readCall}}},
    QJsonObject{{"role", "tool"}, {"content", "admitted document text"}, {"tool_call_id", "wire-call"}}};

class LegacyModel final : public ModelPort {
public:
    QHash<QString, int> calls;

    Task generate(ModelStep step, Delta, std::shared_ptr<ModelReply> answer) override
    {
        ++calls[step.runId];
        if (!step.tools.isEmpty() && step.continuation.isEmpty()) answer->toolCalls = {readCall};
        else {
            if (!step.continuation.isEmpty())
                CHECK(step.continuation == expectedContinuation && step.referencedMaterials == QStringList{"M"});
            answer->text = "legacy reply";
        }
        return pr::completedTask();
    }
};

class Harness final : public HarnessPort {
public:
    QHash<QString, int> calls;
    pr::Promise<void> unmeteredTool;

    QVector<ToolDescription> tools() const override { return {readTool()}; }

    Task execute(const RunInput& input, ToolAction action, Update, std::shared_ptr<ToolReply> reply) override
    {
        CHECK(input.runId == action.runId && action.name == "read_material" && action.generation == readTool().generation &&
              action.arguments.value("materialId") == "M");
        ++calls[input.runId];
        *reply = {"admitted document text", {"M"}};
        return input.runId == "unmetered-active" ? unmeteredTool.task() : pr::completedTask();
    }

    bool answer(const QString&, const QString&, bool) override { return false; }
};

struct Probe {
    int omitted;
    QJsonArray continuation;
    QString receipt;
};

class Meter final : public AgentContextPort {
public:
    QHash<QString, QVector<Probe>> probes;
    QHash<QString, QVector<Probe>> generated;
    QString heldRun;
    pr::CancellationToken heldCancellation;
    pr::Promise<void> measurementGate;

    Task measure(ModelStep step, int omitted, std::shared_ptr<AgentContextMeasurement> result) override
    {
        const bool first = step.continuation.isEmpty();
        if (step.runId == "trimmed" || step.runId == "support-lost" || step.runId == "unsupported-route") {
            CHECK(step.tools.size() == 1 && step.tools[0].name == readTool().name &&
                  step.tools[0].generation == readTool().generation && step.tools[0].function == readTool().function);
        } else CHECK(step.tools.isEmpty());
        CHECK(first ? step.referencedMaterials.isEmpty() :
              step.referencedMaterials == QStringList{"M"} && step.continuation == expectedContinuation);
        auto& history = probes[step.runId];
        prepared_.remove(step.runId);
        history.append({omitted, step.continuation, {}});
        if (step.runId == "measurement-error")
            return pr::failedTask(pr::makeError(pr::ErrorCode::CallbackFailed, "meter I/O failed"));
        if (step.runId == "unsupported-route" || (step.runId == "support-lost" && !first)) {
            *result = {};
            return pr::completedTask();
        }

        const int available = step.runId == "capped-reserve" || step.runId == "small-window" ? 0 : 5;
        CHECK(omitted >= 0 && omitted <= available);
        const int limit = step.runId == "capped-reserve" ? 4096 :
                          step.runId == "small-window" || step.runId == "no-room" ? 7 : 128;
        const int count = step.runId == "trimmed" ? (omitted < 2 ? 113 : 112) :
                          step.runId == "capped-reserve" ? 3840 : step.runId == "small-window" ? 6 :
                          step.runId == "no-room" ? 7 : 80;
        QString receipt;
        if (count < limit) {
            receipt = step.runId + '/' + QString::number(history.size());
            history.last().receipt = receipt;
            prepared_.insert(step.runId, history.last());
        }
        *result = {true, count, limit, available, receipt};
        if (step.runId == heldRun) {
            heldCancellation = step.cancel;
            return measurementGate.task();
        }
        return pr::completedTask();
    }

    Task generateMeasured(QString run, QString receipt, pr::CancellationToken stop,
                          Delta delta, std::shared_ptr<ModelReply> answer) override
    {
        CHECK(!stop.isCancellationRequested() && prepared_.contains(run));
        const auto latest = prepared_.take(run);
        CHECK(!receipt.isEmpty() && receipt == latest.receipt && receipt == probes[run].last().receipt);
        generated[run].append(latest);
        if (latest.continuation.isEmpty() && (run == "trimmed" || run == "support-lost"))
            answer->toolCalls = {readCall};
        else {
            answer->text = "measured reply";
            if (delta) delta(answer->text);
        }
        return pr::completedTask();
    }

private:
    QHash<QString, Probe> prepared_;
};

void test()
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto services = kernel.services();
    auto legacy = std::make_shared<LegacyModel>();
    auto harness = std::make_shared<Harness>();
    auto legacyBinding = services.stage<ModelPort>({modelKey}, legacy).value();
    auto toolBinding = services.stage<HarnessPort>({harnessKey}, harness).value();
    CHECK(legacyBinding.publish().hasValue() && toolBinding.publish().hasValue());
    const auto runtime = kernel.registerPlugin("agent-test", activateAgent).value();
    auto instance = kernel.mount(runtime).value();
    wait([&] { return services.find<AgentPort>({agentKey}).hasValue(); }, "agent did not publish");
    const auto agent = services.find<AgentPort>({agentKey}).value();
    const auto start = [&](const QString& id, bool material = false) {
        const auto reply = std::make_shared<AgentReply>();
        const RunInput input{id, "Summarize the notes.", material ? QStringList{"M"} : QStringList{}, {}, {}};
        auto task = agent.invoke([input, reply](AgentPort& service) { return service.start(input, {}, {}, reply); });
        return std::make_pair(std::move(task), reply);
    };
    const auto succeeded = [&](const Task& task) {
        wait([&] { return task.isReady(); }, "agent run did not settle");
        CHECK(task.tryResult()->hasValue());
    };
    const auto failed = [&](const Task& task) {
        wait([&] { return task.isReady(); }, "failed agent run did not settle");
        CHECK(!task.tryResult()->hasValue());
    };
    const auto connectMeter = [&](const std::shared_ptr<Meter>& meter) {
        auto binding = services.stage<AgentContextPort>({agentContextKey}, meter).value();
        CHECK(binding.publish().hasValue());
        wait([&] { return binding.snapshot().value().committedLeases == 1; }, "Agent did not bind optional meter");
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        return binding;
    };

    auto [unmetered, unmeteredReply] = start("unmetered-active", true);
    wait([&] { return harness->calls.value("unmetered-active") == 1; }, "unmetered first step did not execute");
    auto meter = std::make_shared<Meter>();
    auto binding = connectMeter(meter);
    auto [unsupported, unsupportedReply] = start("unsupported-route", true);
    succeeded(unsupported);
    CHECK(meter->probes.value("unsupported-route").size() == 1 && legacy->calls.value("unsupported-route") == 2 &&
          meter->generated.value("unsupported-route").isEmpty() && unsupportedReply->text == "legacy reply");
    CHECK(harness->unmeteredTool.resolve());
    succeeded(unmetered);
    CHECK(meter->probes.value("unmetered-active").isEmpty() && legacy->calls.value("unmetered-active") == 2 &&
          unmeteredReply->text == "legacy reply");

    auto [trimmed, trimmedReply] = start("trimmed", true);
    succeeded(trimmed);
    const auto probes = meter->probes.value("trimmed");
    const auto chosen = meter->generated.value("trimmed");
    const auto continuation = std::find_if(probes.cbegin(), probes.cend(), [](const Probe& probe) { return !probe.continuation.isEmpty(); });
    CHECK(probes.size() >= 3 && probes.size() <= 8 && probes.first().omitted == 0 &&
          chosen.size() == 2 && chosen[0].omitted == 2 && chosen[1].omitted == chosen[0].omitted &&
          chosen[1].continuation == expectedContinuation && chosen[0].receipt != chosen[1].receipt);
    CHECK(continuation != probes.cend() && continuation->omitted == chosen[0].omitted);
    CHECK(legacy->calls.value("trimmed") == 0 && harness->calls.value("trimmed") == 1 &&
          trimmedReply->text == "measured reply" && trimmedReply->references == QStringList{"M"});

    for (const auto& id : {QStringLiteral("small-window"), QStringLiteral("capped-reserve")}) {
        const auto [task, reply] = start(id);
        succeeded(task);
        CHECK(meter->probes.value(id).size() == 1 && meter->generated.value(id).size() == 1 &&
              meter->generated.value(id).first().omitted == 0 && !legacy->calls.contains(id));
    }
    for (const auto& id : {QStringLiteral("measurement-error"), QStringLiteral("no-room"), QStringLiteral("support-lost")}) {
        const bool supportLost = id == "support-lost";
        const auto [task, reply] = start(id, supportLost);
        failed(task);
        CHECK(!legacy->calls.contains(id) && !meter->probes.value(id).isEmpty() &&
              meter->generated.value(id).size() == (supportLost ? 1 : 0) && reply->text.isEmpty());
    }

    meter->heldRun = "retire-meter";
    auto [retired, retiredReply] = start(meter->heldRun);
    wait([&] { return meter->probes.contains(meter->heldRun); }, "Active meter was not invoked");
    CHECK(binding.retire().hasValue());
    wait([&] { return meter->heldCancellation.isCancellationRequested(); }, "retiring provider did not cancel its held measurement");
    CHECK(!retired.isReady());
    CHECK(meter->measurementGate.resolve());
    failed(retired);
    CHECK(retired.tryResult()->error().code == pr::ErrorCode::OperationCancelled);
    CHECK(!legacy->calls.contains(meter->heldRun) && !meter->generated.contains(meter->heldRun) && retiredReply->text.isEmpty());
    CHECK(binding.release().hasValue());

    auto replacement = std::make_shared<Meter>();
    auto replacementBinding = connectMeter(replacement);
    replacement->heldRun = "retire-agent";
    auto [stopping, stoppingReply] = start(replacement->heldRun);
    wait([&] { return replacement->probes.contains(replacement->heldRun); }, "Replacement meter was not invoked");
    auto stop = instance.stop();
    wait([&] { return replacement->heldCancellation.isCancellationRequested(); }, "Agent stop did not cancel its held measurement");
    CHECK(!stop.isReady() && !stopping.isReady());
    CHECK(replacement->measurementGate.resolve());
    failed(stopping);
    CHECK(stopping.tryResult()->error().code == pr::ErrorCode::OperationCancelled);
    wait([&] { return stop.isReady(); }, "Agent did not drain after measurement settled");
    CHECK(stop.tryResult()->value().quiescent && !legacy->calls.contains(replacement->heldRun) &&
          !replacement->generated.contains(replacement->heldRun) && stoppingReply->text.isEmpty());
    CHECK(replacementBinding.retire().hasValue() && replacementBinding.release().hasValue());
    CHECK(legacyBinding.retire().hasValue() && legacyBinding.release().hasValue());
    CHECK(toolBinding.retire().hasValue() && toolBinding.release().hasValue());
    auto closed = kernel.close();
    wait([&] { return closed.isReady(); }, "kernel did not close");
    CHECK(closed.tryResult()->value().quiescent && scheduler->close().hasValue());
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { test(); }
    catch (const std::exception& error) { qCritical() << error.what(); return 1; }
    return 0;
}
