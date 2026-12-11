#include "service.hpp"

#include <loom_ai/agent_presets.hpp>
#include <loom_ai/preset_policies.hpp>
#include <loom_ai/skill_routing.hpp>
#include <loom_ai/workspace_query_tool.hpp>
#include <loom_ai/workspace_search_skill.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonDocument>
#include <QThread>
#include <algorithm>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using pr::ErrorCode;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__func__) + ':' + std::to_string(__LINE__) + ": " #condition); } while (false)

const auto literalQuery = QStringLiteral("  标签: \"资料\"  ");
const auto originalCall = QStringLiteral("provider/检索.001");
const auto localAction = QStringLiteral("step-1-action-1");
const auto firstGeneration = QStringLiteral("actual-harness-generation-7");
const auto nextGeneration = QStringLiteral("actual-harness-generation-8");
const auto builtInInstructions = QStringLiteral(
    "使用 search_workspace_text 对用户本轮指定的内容发起一次单行字面检索，等待用户审批。"
    "将获准的节录作为审阅依据，列出要点和待确认的问题，引用相关的相对文件路径和行号。查询未命中或结果截断时注明。");

template<class Predicate> void waitFor(Predicate predicate)
{
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < 5000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    CHECK(predicate());
}

void finished(const Task& task, std::optional<ErrorCode> expected = {})
{
    waitFor([&] { return task.isReady(); });
    const auto result = task.tryResult();
    if (expected) {
        CHECK(!result->hasValue() && result->error().code == *expected);
    } else if (!result->hasValue()) {
        throw std::runtime_error(result->error().message);
    }
}

QString resultBody()
{
    WorkspaceMatches matches;
    matches.matches.append({QStringLiteral("selected/notes.md"), 19, literalQuery, QByteArray(64, 'a')});
    return QString::fromUtf8(workspaceSearchToolBody(matches));
}

QJsonArray providerCall()
{
    const auto argument = QString::fromUtf8(QJsonDocument(QJsonObject{{"query", literalQuery}}).toJson(QJsonDocument::Compact));
    return {QJsonObject{{"id", originalCall}, {"type", "function"},
                       {"function", QJsonObject{{"name", workspaceSearchToolName}, {"arguments", argument}}}}};
}

class Activation final : public WorkspaceSearchSkillModelPort {
public:
    Task activate(WorkspaceSearchSkillActivation value, pr::CancellationToken token) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        calls.append(value);
        CHECK(matchesWorkspaceSearchSkillActivation(value, value.runId, selection, expectedGeneration));
        CHECK(value.instructions == builtInInstructions);
        if (value.runId == "activation-denied")
            return pr::failedTask(pr::makeError(ErrorCode::ConfigConflict, "Synthetic skill activation denied"));
        if (value.runId == "cancel-activation") {
            stop = std::move(token);
            return gate.task();
        }
        return pr::completedTask();
    }

    QString selection;
    QString expectedGeneration = firstGeneration;
    QVector<WorkspaceSearchSkillActivation> calls;
    pr::CancellationToken stop;
    pr::Promise<void> gate;
};

class Model final : public ModelPort {
public:
    explicit Model(std::shared_ptr<Activation> activation) : activation_(std::move(activation)) {}

    Task generate(ModelStep step, Delta, std::shared_ptr<ModelReply> output) override
    {
        ++generations[step.runId];
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread() && step.referencedMaterials.isEmpty());
        CHECK(!activation_->calls.isEmpty() && activation_->calls.constLast().runId == step.runId);
        if (step.continuation.isEmpty()) {
            CHECK(generations[step.runId] == 1 && step.tools.size() == 1);
            const auto& literal = step.tools.front();
            CHECK(literal.name == workspaceSearchToolName && literal.generation == activation_->calls.constLast().toolGeneration);
            const auto schema = literal.function.value("parameters").toObject();
            const QJsonObject literalQueryProperty{{"query", QJsonObject{{"type", "string"}}}};
            CHECK(schema.value("properties").toObject() == literalQueryProperty &&
                  schema.value("required").toArray() == QJsonArray{"query"} && schema.value("additionalProperties") == false);
            output->toolCalls = providerCall();
        } else {
            CHECK(generations[step.runId] == 2 && step.tools.isEmpty() && step.continuation.size() == 2);
            const auto assistant = step.continuation.first().toObject();
            const auto receipt = step.continuation.last().toObject();
            CHECK(assistant.value("role") == "assistant" && assistant.value("tool_calls").toArray() == providerCall());
            CHECK(receipt.value("role") == "tool" && receipt.value("tool_call_id") == originalCall &&
                  receipt.value("content") == resultBody());
            output->text = QStringLiteral("reviewed selected/notes.md:19");
        }
        return pr::completedTask();
    }

    QHash<QString, int> generations;

private:
    std::shared_ptr<Activation> activation_;
};

class MaterialHarness final : public HarnessPort {
public:
    QVector<ToolDescription> tools() const override { return {{"read_material", "material-g1", {{"name", "read_material"}}}}; }
    Task execute(const RunInput&, ToolAction, Update, std::shared_ptr<ToolReply>) override
    { throw std::runtime_error("The workspace skill escaped into material execution"); }
    bool answer(const QString&, const QString&, bool) override
    { throw std::runtime_error("The workspace skill escaped into material approval"); }
};

class LiteralSearch final : public WorkspaceSearchToolPort {
public:
    explicit LiteralSearch(QString generation) : generation_(std::move(generation)) {}

    ToolDescription describe() const override
    {
        const QJsonObject parameters{{"type", "object"}, {"required", QJsonArray{"query"}}, {"additionalProperties", false},
            {"properties", QJsonObject{{"query", QJsonObject{{"type", "string"}}}}}};
        return {workspaceSearchToolName, generation_,
                {{"name", workspaceSearchToolName}, {"description", "Search approved workspace text"}, {"parameters", parameters}}};
    }

    Task execute(WorkspaceSearchAction action, pr::CancellationToken token, Update update, std::shared_ptr<ToolReply> output) override
    {
        calls.append(action);
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(action.actionId == localAction && action.wireCallId == originalCall &&
              action.generation == generation_ && action.query == literalQuery);
        gate = {};
        stop = std::move(token);
        output_ = std::move(output);
        update({action.actionId, "approval_requested", "Allow the synthetic scoped search?"});
        return gate.task();
    }

    bool answer(const QString& run, const QString& action, bool allow) override
    {
        CHECK(!calls.isEmpty() && run == calls.constLast().runId && action == localAction);
        ++decisions;
        if (!allow) return gate.reject(pr::makeError(ErrorCode::OperationCancelled, "Synthetic search denied"));
        return deliver();
    }

    bool deliver()
    {
        CHECK(output_ != nullptr);
        *output_ = {resultBody(), {}};
        return gate.resolve();
    }

    void updateGeneration(QString value) { generation_ = std::move(value); }

    QVector<WorkspaceSearchAction> calls;
    int decisions = 0;
    pr::CancellationToken stop;
    pr::Promise<void> gate;

private:
    QString generation_;
    std::shared_ptr<ToolReply> output_;
};

class Patterns final : public WorkspaceQueryToolPort {
public:
    QVector<ToolDescription> tools() const override { return {workspaceQueryToolDescription(WorkspaceQueryKind::Regex, "regex-g1")}; }
    Task execute(WorkspaceQueryAction, pr::CancellationToken, Update, std::shared_ptr<ToolReply>) override
    { throw std::runtime_error("The literal skill called the regex provider"); }
    bool answer(const QString&, const QString&, bool) override
    { throw std::runtime_error("The literal skill used the regex approval path"); }
};

class Router final : public SkillRoutingPort, public SkillModelPort {
public:
    Task choose(QString, QVector<SkillRouteChoice> choices, pr::CancellationToken, Delta, std::shared_ptr<ModelReply> output) override
    {
        called = true;
        CHECK(!choices.isEmpty());
        CHECK(std::none_of(choices.cbegin(), choices.cend(), [](const auto& choice) {
            return isWorkspaceSearchSkillPreset(choice.presetId);
        }));
        output->text = "ordinary routed answer";
        return pr::completedTask();
    }
    Task apply(QString, QString, QString, pr::CancellationToken, Delta, std::shared_ptr<ModelReply>) override
    { throw std::runtime_error("The routing fixture did not select a skill"); }
    Task generateWithSkill(QString, QString, QString, pr::CancellationToken, Delta, std::shared_ptr<AgentReply>) override
    { throw std::runtime_error("The workspace search skill used the text-only gateway"); }
    bool called = false;
};

void retire(const pr::ProviderHandle& provider)
{
    CHECK(provider.retire().hasValue());
    finished(provider.whenUnused());
    CHECK(provider.release().hasValue());
}

class Runtime {
public:
    Runtime()
    {
        waitFor([&] { return services.find<AgentPresetPort>({agentPresetsKey}).hasValue(); });
    }

    template<class Port, class Fake> pr::ProviderHandle publish(const char* key, std::shared_ptr<Fake> service)
    {
        auto handle = services.stage<Port>({key}, std::move(service)).value();
        CHECK(handle.publish().hasValue());
        return handle;
    }

    QString selection() const
    {
        QString selected;
        const auto presets = services.find<AgentPresetPort>({agentPresetsKey}).value();
        CHECK(presets.withService([&](AgentPresetPort& port) {
            for (const auto& preset : port.presets()) {
                if (!isWorkspaceSearchSkillPreset(preset.id)) continue;
                CHECK(selected.isEmpty());
                selected = preset.id;
            }
        }).hasValue());
        return selected;
    }

    void chooseSkill()
    {
        waitFor([&] { return !selection().isEmpty(); });
        activation->selection = selection();
    }

    Task run(QString run, QString preset, pr::CancellationToken token = {})
    {
        output = std::make_shared<AgentReply>();
        updates.clear();
        deliveries.clear();
        auto entry = services.find<AgentPresetPort>({agentPresetsKey}).value();
        return entry.invoke([this, run = std::move(run), preset = std::move(preset), token](AgentPresetPort& port) {
            return port.start({{run, "review a selected workspace", {}, {}, token}, preset},
                [this](const QString& text) { deliveries += text; },
                [this](const PublicUpdate& update) { updates.append(update); }, output);
        });
    }

    bool answer(const QString& run, bool allow)
    {
        bool decided = false;
        const auto agent = services.find<AgentPort>({agentKey}).value();
        CHECK(agent.withService([&](AgentPort& port) { decided = port.answer(run, localAction, allow); }).hasValue());
        return decided;
    }

    void close()
    {
        const auto stopped = instance.stop();
        waitFor([&] { return stopped.isReady(); });
        CHECK(stopped.tryResult()->hasValue() && stopped.tryResult()->value().quiescent);
        retire(modelProvider);
        retire(materialProvider);
        const auto closed = kernel.close();
        waitFor([&] { return closed.isReady(); });
        CHECK(closed.tryResult()->hasValue() && closed.tryResult()->value().quiescent && scheduler->close().hasValue());
    }

    std::shared_ptr<Activation> activation = std::make_shared<Activation>();
    std::shared_ptr<Model> model = std::make_shared<Model>(activation);
    std::shared_ptr<pr::qt::QtScheduler> scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel{scheduler};
    pr::ServiceRegistry services = kernel.services();
    pr::Instance instance = kernel.mount(kernel.registerPlugin("workspace-search-skill-test", activateAgent).value()).value();
    pr::ProviderHandle modelProvider = publish<ModelPort>(modelKey, model);
    pr::ProviderHandle materialProvider = publish<HarnessPort>(harnessKey, std::make_shared<MaterialHarness>());
    std::shared_ptr<AgentReply> output;
    QVector<PublicUpdate> updates;
    QString deliveries;
};

void waitForSearch(const Task& task, const LiteralSearch& search, const QString& run)
{
    waitFor([&] { return task.isReady() || (!search.calls.isEmpty() && search.calls.constLast().runId == run); });
    CHECK(!task.isReady());
}

void activation()
{
    Runtime runtime;
    const auto search = std::make_shared<LiteralSearch>(firstGeneration);
    const auto literal = runtime.publish<WorkspaceSearchToolPort>(workspaceSearchToolKey, search);
    const auto patterns = runtime.publish<WorkspaceQueryToolPort>(workspaceQueryToolKey, std::make_shared<Patterns>());
    const auto activationPort = runtime.publish<WorkspaceSearchSkillModelPort>(workspaceSearchSkillModelKey, runtime.activation);
    runtime.chooseSkill();
    const auto selection = runtime.activation->selection;
    const auto task = runtime.run("approved", selection);
    waitForSearch(task, *search, "approved");
    CHECK(runtime.activation->calls.size() == 1 && runtime.model->generations.value("approved") == 1);
    CHECK(runtime.activation->calls[0].presetId == selection && runtime.activation->calls[0].toolGeneration == firstGeneration);
    CHECK(runtime.output->text.isEmpty() && runtime.deliveries.isEmpty());
    CHECK(std::count_if(runtime.updates.cbegin(), runtime.updates.cend(), [&](const auto& event) {
        return event.kind == "skill_activated" && event.id == "skill.activated" && event.text == selection;
    }) == 1);
    CHECK(runtime.answer("approved", true));
    finished(task);
    CHECK(runtime.output->text == "reviewed selected/notes.md:19" && runtime.output->references.isEmpty());
    CHECK(runtime.model->generations.value("approved") == 2 && search->calls.size() == 1 && search->decisions == 1);

    const auto denied = runtime.run("search-denied", selection);
    waitForSearch(denied, *search, "search-denied");
    CHECK(runtime.answer("search-denied", false));
    finished(denied, ErrorCode::OperationCancelled);
    CHECK(runtime.model->generations.value("search-denied") == 1 && runtime.output->text.isEmpty());
    retire(activationPort);
    retire(patterns);
    retire(literal);
    runtime.close();
}

void dependency()
{
    Runtime runtime;
    const auto search = std::make_shared<LiteralSearch>(firstGeneration);
    const auto literal = runtime.publish<WorkspaceSearchToolPort>(workspaceSearchToolKey, search);
    CHECK(runtime.selection().isEmpty());
    const auto patterns = runtime.publish<WorkspaceQueryToolPort>(workspaceQueryToolKey, std::make_shared<Patterns>());
    const auto activationPort = runtime.publish<WorkspaceSearchSkillModelPort>(workspaceSearchSkillModelKey, runtime.activation);
    runtime.chooseSkill();
    const auto selection = runtime.activation->selection;

    finished(runtime.run("activation-denied", selection), ErrorCode::ConfigConflict);
    CHECK(runtime.activation->calls.size() == 1 && runtime.model->generations.isEmpty() && search->calls.isEmpty() && runtime.output->text.isEmpty());

    const auto router = std::make_shared<Router>();
    const auto textSkill = runtime.publish<SkillModelPort>(skillModelKey, router);
    const auto routing = runtime.publish<SkillRoutingPort>(skillRoutingKey, router);
    const auto presets = runtime.services.find<AgentPresetPort>({agentPresetsKey}).value();
    waitFor([&] {
        bool offered = false;
        CHECK(presets.withService([&](AgentPresetPort& port) {
            const auto choices = port.presets();
            offered = std::any_of(choices.cbegin(), choices.cend(), [](const auto& item) { return item.id == "skill-routing"; });
        }).hasValue());
        return offered;
    });
    finished(runtime.run("auto", "skill-routing"));
    CHECK(router->called && runtime.output->text == "ordinary routed answer" && runtime.activation->calls.size() == 1);

    retire(literal);
    waitFor([&] { return runtime.selection().isEmpty(); });
    finished(runtime.run("no-literal", selection), ErrorCode::DependencyMissing);
    CHECK(runtime.activation->calls.size() == 1 && runtime.model->generations.isEmpty() && search->calls.isEmpty());
    retire(routing);
    retire(textSkill);
    retire(activationPort);
    retire(patterns);
    runtime.close();
}

void retirement()
{
    Runtime runtime;
    const auto search = std::make_shared<LiteralSearch>(firstGeneration);
    const auto literal = runtime.publish<WorkspaceSearchToolPort>(workspaceSearchToolKey, search);
    const auto activationPort = runtime.publish<WorkspaceSearchSkillModelPort>(workspaceSearchSkillModelKey, runtime.activation);
    runtime.chooseSkill();
    const auto selection = runtime.activation->selection;

    pr::CancellationSource caller;
    try {
        const auto cancelled = runtime.run("cancel-activation", selection, caller.token());
        waitFor([&] { return !runtime.activation->calls.isEmpty() || cancelled.isReady(); });
        CHECK(!cancelled.isReady());
        caller.requestCancel();
        waitFor([&] { return runtime.activation->stop.isCancellationRequested(); });
        CHECK(runtime.activation->gate.resolve());
        finished(cancelled, ErrorCode::OperationCancelled);
        CHECK(runtime.model->generations.isEmpty() && search->calls.isEmpty());

        const auto changed = runtime.run("changed-descriptor", selection);
        waitForSearch(changed, *search, "changed-descriptor");
        search->updateGeneration(nextGeneration);
        waitFor([&] { return search->stop.isCancellationRequested(); });
        CHECK(!runtime.answer("changed-descriptor", true) && search->deliver());
        finished(changed, ErrorCode::OperationCancelled);
        CHECK(runtime.model->generations.value("changed-descriptor") == 1 && runtime.output->text.isEmpty());
        search->updateGeneration(firstGeneration);

        const auto active = runtime.run("old-generation", selection);
        waitForSearch(active, *search, "old-generation");
        CHECK(literal.retire().hasValue());
        const auto drained = literal.whenUnused();
        waitFor([&] { return search->stop.isCancellationRequested(); });
        CHECK(!drained.isReady() && !active.isReady() && !runtime.answer("old-generation", true));
        CHECK(search->deliver());
        finished(active, ErrorCode::OperationCancelled);
        finished(drained);
        CHECK(literal.release().hasValue());
        CHECK(runtime.model->generations.value("old-generation") == 1 && runtime.output->text.isEmpty());
    } catch (...) {
        runtime.activation->gate.resolve();
        search->gate.resolve();
        runtime.close();
        throw;
    }

    const auto updatedSearch = std::make_shared<LiteralSearch>(nextGeneration);
    const auto replacement = runtime.publish<WorkspaceSearchToolPort>(workspaceSearchToolKey, updatedSearch);
    runtime.activation->expectedGeneration = nextGeneration;
    runtime.chooseSkill();
    CHECK(runtime.activation->selection == selection);
    const auto restarted = runtime.run("new-generation", selection);
    waitForSearch(restarted, *updatedSearch, "new-generation");
    CHECK(runtime.activation->calls.constLast().toolGeneration == nextGeneration && runtime.answer("new-generation", true));
    finished(restarted);
    CHECK(runtime.model->generations.value("new-generation") == 2 && updatedSearch->calls.size() == 1);
    retire(replacement);
    retire(activationPort);
    runtime.close();
}
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        const std::string_view mode = argc > 1 ? argv[1] : "";
        if (mode == "activation") activation();
        else if (mode == "dependency") dependency();
        else if (mode == "retirement") retirement();
        else return 2;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
