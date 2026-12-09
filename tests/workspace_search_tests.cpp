#include "service.hpp"
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/preset_policies.hpp>
#include <loom_ai/workspace_search_tool.hpp>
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
const auto wireId = QStringLiteral("provider-检索-001");
const auto literalQuery = QStringLiteral("  tag: \"资料\"  ");
const auto generation = QStringLiteral("workspace-search-g7");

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

QJsonObject proposal(const QString& id, const QString& arguments)
{
    return {{"id", id}, {"type", "function"}, {"function", QJsonObject{{"name", workspaceSearchToolName}, {"arguments", arguments}}}};
}

WorkspaceMatches matches()
{
    WorkspaceMatches result;
    result.matches.append({QStringLiteral("selected/notes.md"), 19, QStringLiteral("tag: \"资料\""), QByteArray(64, 'a')});
    return result;
}

class Model final : public ModelPort {
public:
    QHash<QString, int> calls;

    Task generate(ModelStep step, Delta delta, std::shared_ptr<ModelReply> reply) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        ++calls[step.runId];
        CHECK(step.referencedMaterials.isEmpty());
        if (step.runId == "ordinary") {
            CHECK(step.tools.isEmpty() && step.continuation.isEmpty());
            reply->text = QStringLiteral("ordinary answer");
        } else if (step.continuation.isEmpty()) {
            CHECK(step.tools.size() == 1 && step.tools.front().name == workspaceSearchToolName &&
                  step.tools.front().generation == generation);
            const auto args = QJsonDocument(QJsonObject{{"query", literalQuery}}).toJson(QJsonDocument::Compact);
            if (step.runId == "duplicate-query") {
                reply->toolCalls = {proposal(wireId, QStringLiteral(R"({"query":"ignored","query":"second"})"))};
            } else if (step.runId == "multiline-query") {
                reply->toolCalls = {proposal(wireId, QStringLiteral(R"({"query":"one\ntwo"})"))};
            } else {
                reply->toolCalls = {proposal(wireId, QString::fromUtf8(args))};
                if (step.runId == "multiple") reply->toolCalls.append(proposal("other", QString::fromUtf8(args)));
            }
        } else {
            CHECK(step.tools.isEmpty() && step.continuation.size() == 2);
            const auto sent = step.continuation.first().toObject().value("tool_calls").toArray();
            CHECK(sent.size() == 1 && sent.first().toObject().value("id") == wireId);
            const auto result = step.continuation.last().toObject();
            CHECK(result.value("tool_call_id") == wireId && result.value("role") == "tool" &&
                  result.value("content") == QString::fromUtf8(workspaceSearchToolBody(matches())));
            if (step.runId == "repeat") reply->toolCalls = sent;
            else {
                reply->text = QStringLiteral("found selected/notes.md:19");
                if (delta) delta(reply->text);
            }
        }
        return pr::completedTask();
    }
};

class LegacyHarness final : public HarnessPort {
public:
    QVector<ToolDescription> tools() const override
    {
        return {{"read_material", "g1", QJsonObject{{"name", "read_material"}}}};
    }
    Task execute(const RunInput&, ToolAction, Update, std::shared_ptr<ToolReply>) override
    {
        throw std::runtime_error("Search escaped into material execution");
    }
    bool answer(const QString&, const QString&, bool) override
    {
        throw std::runtime_error("Search approval escaped into the material service");
    }
};

class Search final : public WorkspaceSearchToolPort {
public:
    QVector<WorkspaceSearchAction> actions;
    pr::Promise<void> gate;
    pr::CancellationToken stop;
    std::shared_ptr<ToolReply> output;
    int approvals = 0;

    ToolDescription describe() const override
    {
        const QJsonObject schema{{"type", "object"}, {"required", QJsonArray{"query"}}, {"additionalProperties", false},
            {"properties", QJsonObject{{"query", QJsonObject{{"type", "string"}}}}}};
        return {workspaceSearchToolName, generation,
                QJsonObject{{"name", workspaceSearchToolName}, {"description", "Run literal search"}, {"parameters", schema}}};
    }

    Task execute(WorkspaceSearchAction action, pr::CancellationToken cancel, Update update,
                 std::shared_ptr<ToolReply> result) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(action.actionId == "step-1-action-1" && action.wireCallId == wireId &&
              action.generation == generation && action.query == literalQuery);
        actions.append(action);
        stop = cancel;
        output = std::move(result);
        gate = {};
        update({action.actionId, "approval_requested", QStringLiteral("Search approved scope?")});
        return gate.task();
    }

    bool answer(const QString& run, const QString& action, bool allow) override
    {
        CHECK(!actions.isEmpty() && run == actions.last().runId && action == actions.last().actionId);
        if (!allow) return gate.reject(pr::makeError(ErrorCode::OperationCancelled, "Denied"));
        ++approvals;
        const QStringList refs = run == "bad-reply" ? QStringList{"not-a-search-reference"} : QStringList{};
        *output = {QString::fromUtf8(workspaceSearchToolBody(matches())), refs};
        return gate.resolve();
    }
};

void exercise()
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    const auto registry = kernel.services();
    auto instance = kernel.mount(kernel.registerPlugin("workspace-search-test", activateAgent).value()).value();
    auto model = std::make_shared<Model>();
    auto harness = std::make_shared<LegacyHarness>();
    auto modelProvider = registry.stage<ModelPort>({modelKey}, model).value();
    auto harnessProvider = registry.stage<HarnessPort>({harnessKey}, harness).value();
    CHECK(modelProvider.publish().hasValue() && harnessProvider.publish().hasValue());
    wait([&] { return registry.find<AgentPort>({agentKey}).hasValue(); });
    const auto agent = registry.find<AgentPort>({agentKey}).value();
    const auto presets = registry.find<AgentPresetPort>({agentPresetsKey}).value();
    const auto policies = registry.find<AgentPresetPoliciesPort>({agentPresetPoliciesKey}).value();
    auto offered = [&] {
        bool result = false;
        CHECK(presets.withService([&](AgentPresetPort& port) {
            for (const auto& preset : port.presets()) if (preset.id == workspaceSearchPreset) result = true;
        }).hasValue());
        return result;
    };
    const auto search = std::make_shared<Search>();
    auto provider = registry.stage<WorkspaceSearchToolPort>({workspaceSearchToolKey}, search).value();
    auto output = std::make_shared<AgentReply>();
    QString delta;
    QStringList approvals;
    auto run = [&](const QString& id, const QString& preset = workspaceSearchPreset, QStringList materialIds = {}) {
        return presets.invoke([&](AgentPresetPort& port) {
            return port.start({{id, "find a note", materialIds, {}, {}}, preset},
                [&](const QString& text) { delta += text; }, [&](const PublicUpdate& event) {
                    if (event.kind == "approval_requested") approvals.append(event.id);
                }, output);
        });
    };
    auto decide = [&](const QString& id, const QString& action, bool allow) {
        bool answer = false;
        CHECK(agent.withService([&](AgentPort& port) { answer = port.answer(id, action, allow); }).hasValue());
        return answer;
    };

    CHECK(!offered());
    rejected(run("missing"), ErrorCode::DependencyMissing);
    CHECK(provider.publish().hasValue());
    wait(offered);
    CHECK(policies.withService([](AgentPresetPoliciesPort& port) {
        for (const auto& policy : port.policies()) if (policy.id == workspaceSearchPreset) { CHECK(!policy.acceptsMaterials); return; }
        throw std::runtime_error("Missing workspace search policy");
    }).hasValue());
    rejected(run("material", workspaceSearchPreset, {"M"}), ErrorCode::InvalidArgument);
    for (const auto& id : {"multiple", "duplicate-query", "multiline-query"}) {
        rejected(run(id), ErrorCode::AbiProtocol);
        CHECK(model->calls[id] == 1 && search->actions.isEmpty());
    }

    auto success = run("success");
    wait([&] { return approvals.size() == 1; });
    CHECK(model->calls["success"] == 1 && !success.isReady());
    CHECK(!decide("success", wireId, true));
    CHECK(decide("success", approvals.last(), true));
    wait([&] { return success.isReady(); });
    CHECK(success.tryResult()->hasValue() && output->text == "found selected/notes.md:19" && output->references.isEmpty() &&
          model->calls["success"] == 2 && delta == output->text && search->approvals == 1);

    auto denied = run("denied");
    wait([&] { return approvals.size() == 2; });
    CHECK(decide("denied", approvals.last(), false));
    rejected(denied, ErrorCode::OperationCancelled);
    CHECK(model->calls["denied"] == 1 && search->approvals == 1);

    auto bad = run("bad-reply");
    wait([&] { return approvals.size() == 3; });
    CHECK(decide("bad-reply", approvals.last(), true));
    rejected(bad, ErrorCode::AbiProtocol);
    CHECK(model->calls["bad-reply"] == 1);

    auto repeated = run("repeat");
    wait([&] { return approvals.size() == 4; });
    CHECK(decide("repeat", approvals.last(), true));
    rejected(repeated, ErrorCode::AbiProtocol);
    CHECK(model->calls["repeat"] == 2 && search->actions.size() == 4);

    auto retiring = run("retiring");
    wait([&] { return approvals.size() == 5; });
    CHECK(provider.retire().hasValue());
    wait([&] { return search->stop.isCancellationRequested(); });
    CHECK(!decide("retiring", approvals.last(), true) && !retiring.isReady());
    search->gate.reject(pr::makeError(ErrorCode::OperationCancelled, "Provider retired"));
    rejected(retiring, ErrorCode::OperationCancelled);
    wait([&] { return !offered(); });
    CHECK(model->calls["retiring"] == 1 && provider.release().hasValue());

    auto ordinary = run("ordinary", "analysis");
    wait([&] { return ordinary.isReady(); });
    CHECK(ordinary.tryResult()->hasValue() && output->text == "ordinary answer");
    auto stopped = instance.stop();
    wait([&] { return stopped.isReady(); });
    CHECK(stopped.tryResult()->value().quiescent);
    CHECK(modelProvider.retire().hasValue() && modelProvider.release().hasValue());
    CHECK(harnessProvider.retire().hasValue() && harnessProvider.release().hasValue());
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
