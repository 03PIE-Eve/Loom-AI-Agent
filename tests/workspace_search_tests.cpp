#include "service.hpp"
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/preset_policies.hpp>
#include <loom_ai/workspace_query_tool.hpp>
#include <loom_ai/workspace_read_tool.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <cstdio>

namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using pr::ErrorCode;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

namespace {
const auto wireId = QStringLiteral("provider-检索-001");
const auto literalQuery = QStringLiteral("  tag: \"资料\"  ");
const auto generation = QStringLiteral("workspace-search-g7");
const auto globPattern = QStringLiteral("**/*.{md,txt}");
const auto regexPattern = QStringLiteral(R"(^(tag: "资料"|标题)\s*$)");
const auto regexInclude = QStringLiteral("**/*.md");
const auto globGeneration = QStringLiteral("workspace-glob-g3");
const auto regexGeneration = QStringLiteral("workspace-regex-g5");
const auto readGeneration = QStringLiteral("workspace-read-g12");
const auto discoveredFile = QStringLiteral("selected/notes.md");
const auto readBody = QStringLiteral(R"({"file":"selected/notes.md","first_line":19,"text":"read proof","truncated":true})");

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
    if (!result->hasValue() && result->error().code != code)
        std::fprintf(stderr, "Expected error %d, got %d (%s)\n", static_cast<int>(code),
            static_cast<int>(result->error().code), result->error().message.c_str());
    CHECK(!result->hasValue() && result->error().code == code);
}

QJsonObject proposal(const QString& id, const QString& arguments, const QString& tool = workspaceSearchToolName)
{
    return {{"id", id}, {"type", "function"}, {"function", QJsonObject{{"name", tool}, {"arguments", arguments}}}};
}

WorkspaceMatches matches()
{
    WorkspaceMatches result;
    result.matches.append({QStringLiteral("selected/notes.md"), 19, QStringLiteral("tag: \"资料\""), QByteArray(64, 'a')});
    return result;
}

QString queryBody(WorkspaceQueryKind kind)
{
    WorkspaceQueryResult result;
    if (kind == WorkspaceQueryKind::Glob) result.paths.append({QStringLiteral("selected/notes.md"), 123});
    else result.matches.append({matches().matches.front(), 5, 4});
    return QString::fromUtf8(workspaceQueryToolBody(kind, result));
}

class Model final : public ModelPort {
public:
    QHash<QString, int> calls;
    QStringList catalog{workspaceSearchToolName};
    QStringList observedCatalog;
    QHash<QString, QJsonArray> proposed;

    Task generate(ModelStep step, Delta delta, std::shared_ptr<ModelReply> reply) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        ++calls[step.runId];
        CHECK(step.referencedMaterials.isEmpty());
        if (step.runId.startsWith("read-")) return generateRead(step, delta, reply);
        const bool glob = step.runId.startsWith("glob");
        const bool regex = step.runId.startsWith("regex");
        if (step.runId == "ordinary") {
            CHECK(step.tools.isEmpty() && step.continuation.isEmpty());
            reply->text = QStringLiteral("ordinary answer");
        } else if (step.continuation.isEmpty()) {
            QStringList names;
            for (const auto& tool : step.tools) {
                names.append(tool.name);
                if (tool.name == workspaceSearchToolName) CHECK(tool.generation == generation);
                if (tool.name == workspaceGlobToolName) CHECK(tool.generation == globGeneration);
                if (tool.name == workspaceRegexToolName) CHECK(tool.generation == regexGeneration);
            }
            if (step.runId == "catalog-probe") {
                observedCatalog = names;
                reply->text = QStringLiteral("catalog ready");
                return pr::completedTask();
            }
            CHECK(names == catalog);
            const auto args = QJsonDocument(QJsonObject{{"query", literalQuery}}).toJson(QJsonDocument::Compact);
            const auto globArgs = QJsonDocument(QJsonObject{{"pattern", globPattern}}).toJson(QJsonDocument::Compact);
            const auto regexArgs = QJsonDocument(QJsonObject{{"pattern", regexPattern}, {"include", regexInclude}}).toJson(QJsonDocument::Compact);
            if (step.runId == "duplicate-query") {
                reply->toolCalls = {proposal(wireId, QStringLiteral(R"({"query":"ignored","query":"second"})"))};
            } else if (step.runId == "multiline-query") {
                reply->toolCalls = {proposal(wireId, QStringLiteral(R"({"query":"one\ntwo"})"))};
            } else if (step.runId == "regex-duplicate") {
                reply->toolCalls = {proposal(wireId, QStringLiteral(R"({"pattern":"tag","include":"*.md","include":"*.txt"})"), workspaceRegexToolName)};
            } else if (step.runId == "glob-include") {
                reply->toolCalls = {proposal(wireId, QStringLiteral(R"({"pattern":"**/*","include":"*.md"})"), workspaceGlobToolName)};
            } else if (glob || regex) {
                reply->toolCalls = {proposal(wireId, QString::fromUtf8(glob ? globArgs : regexArgs),
                    glob ? workspaceGlobToolName : workspaceRegexToolName)};
            } else {
                reply->toolCalls = {proposal(wireId, QString::fromUtf8(args))};
                if (step.runId == "multiple") reply->toolCalls.append(proposal("other", QString::fromUtf8(args)));
                if (step.runId == "mixed" || step.runId == "mixed-same-id")
                    reply->toolCalls.append(proposal(step.runId == "mixed" ? QStringLiteral("other") : wireId,
                        QString::fromUtf8(regexArgs), workspaceRegexToolName));
            }
            proposed.insert(step.runId, reply->toolCalls);
        } else {
            CHECK(step.tools.isEmpty() && step.continuation.size() == 2);
            const auto sent = step.continuation.first().toObject().value("tool_calls").toArray();
            CHECK(sent.size() == 1 && sent.first().toObject().value("id") == wireId && sent == proposed.value(step.runId));
            const auto result = step.continuation.last().toObject();
            const auto body = glob ? queryBody(WorkspaceQueryKind::Glob) : regex ? queryBody(WorkspaceQueryKind::Regex) :
                QString::fromUtf8(workspaceSearchToolBody(matches()));
            CHECK(result.value("tool_call_id") == wireId && result.value("role") == "tool" &&
                  result.value("content") == body);
            if (step.runId == "repeat" || step.runId == "regex-repeat") reply->toolCalls = sent;
            else {
                reply->text = QStringLiteral("found selected/notes.md:19");
                if (delta) delta(reply->text);
            }
        }
        return pr::completedTask();
    }

private:
    Task generateRead(const ModelStep& step, const Delta& delta, const std::shared_ptr<ModelReply>& reply)
    {
        const auto search = proposal(wireId, QString::fromUtf8(
            QJsonDocument(QJsonObject{{"query", literalQuery}}).toJson(QJsonDocument::Compact)));
        const auto file = step.runId == "read-foreign" ? QStringLiteral("other/notes.md") : discoveredFile;
        const auto read = proposal(wireId, QString::fromUtf8(
            QJsonDocument(QJsonObject{{"file", file}}).toJson(QJsonDocument::Compact)), workspaceReadToolName);
        if (step.continuation.isEmpty()) {
            CHECK(step.tools.size() == 1 && step.tools.front().name == workspaceSearchToolName);
            reply->toolCalls = {step.runId == "read-first" ? read : search};
            return pr::completedTask();
        }

        const auto checkExchange = [&](int index, const QJsonObject& call, const QString& body) {
            const auto assistant = step.continuation.at(index).toObject();
            const auto result = step.continuation.at(index + 1).toObject();
            CHECK(assistant.value("role") == "assistant" && assistant.value("tool_calls").toArray() == QJsonArray{call});
            CHECK(result.value("role") == "tool" && result.value("tool_call_id") == wireId && result.value("content") == body);
        };
        const bool empty = step.runId == "read-empty";
        checkExchange(0, search, QString::fromUtf8(workspaceSearchToolBody(empty ? WorkspaceMatches{} : matches())));
        if (step.continuation.size() == 2) {
            if (empty || step.runId == "read-no-provider") CHECK(step.tools.isEmpty());
            else CHECK(step.tools.size() == 1 && step.tools.front().name == workspaceReadToolName &&
                       step.tools.front().generation == readGeneration);
            if (!empty && step.runId != "read-no-provider" && step.runId != "read-skip") {
                reply->toolCalls = {read};
                return pr::completedTask();
            }
        } else {
            CHECK(step.continuation.size() == 4 && step.tools.isEmpty());
            checkExchange(2, read, readBody);
            if (step.runId == "read-third") {
                reply->toolCalls = {read};
                return pr::completedTask();
            }
        }
        reply->text = QStringLiteral("workspace answer");
        if (delta) delta(reply->text);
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
        *output = {QString::fromUtf8(workspaceSearchToolBody(run == "read-empty" ? WorkspaceMatches{} : matches())), refs};
        return gate.resolve();
    }
};

class Patterns final : public WorkspaceQueryToolPort {
public:
    QVector<WorkspaceQueryAction> actions;
    pr::Promise<void> gate;
    pr::CancellationToken stop;
    std::shared_ptr<ToolReply> output;
    int decisions = 0;

    QVector<ToolDescription> tools() const override
    {
        return {workspaceQueryToolDescription(WorkspaceQueryKind::Regex, regexGeneration),
                workspaceQueryToolDescription(WorkspaceQueryKind::Glob, globGeneration)};
    }

    Task execute(WorkspaceQueryAction action, pr::CancellationToken cancel, Update update,
                 std::shared_ptr<ToolReply> result) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(action.actionId == "step-1-action-1" && action.wireCallId == wireId);
        if (action.runId.startsWith("glob")) {
            CHECK(action.query.kind == WorkspaceQueryKind::Glob && action.generation == globGeneration &&
                  action.query.pattern == globPattern && action.query.include.isEmpty());
        } else {
            CHECK(action.query.kind == WorkspaceQueryKind::Regex && action.generation == regexGeneration &&
                  action.query.pattern == regexPattern && action.query.include == regexInclude);
        }
        actions.append(action);
        if (action.runId == "glob-no-permission")
            return pr::failedTask(pr::makeError(ErrorCode::InvalidArgument, "No authorized directory"));
        stop = cancel;
        output = std::move(result);
        gate = {};
        update({action.actionId, "approval_requested", QStringLiteral("Search approved scope?")});
        return gate.task();
    }

    bool answer(const QString& run, const QString& action, bool allow) override
    {
        CHECK(!actions.isEmpty() && run == actions.last().runId && action == actions.last().actionId);
        ++decisions;
        if (!allow) return gate.reject(pr::makeError(ErrorCode::OperationCancelled, "Denied"));
        *output = {queryBody(actions.last().query.kind), {}};
        return gate.resolve();
    }
};

class Read final : public WorkspaceReadToolPort {
public:
    QVector<WorkspaceReadAction> actions;
    pr::Promise<void> gate;
    pr::CancellationToken stop;
    std::shared_ptr<ToolReply> output;

    ToolDescription describe() const override { return workspaceReadToolDescription(readGeneration); }

    Task execute(WorkspaceReadAction action, pr::CancellationToken cancel, Update update,
                 std::shared_ptr<ToolReply> result) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(action.actionId == "step-2-action-1" && action.wireCallId == wireId &&
              action.generation == readGeneration && action.relativeFile == discoveredFile);
        actions.append(action);
        stop = cancel;
        output = std::move(result);
        gate = {};
        update({action.actionId, "approval_requested", QStringLiteral("Read discovered file?")});
        return gate.task();
    }

    bool answer(const QString& run, const QString& action, bool allow) override
    {
        CHECK(!actions.isEmpty() && run == actions.last().runId && action == actions.last().actionId);
        if (!allow) return gate.reject(pr::makeError(ErrorCode::OperationCancelled, "Denied"));
        *output = {readBody, {}};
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

    rejected(run("regex-unoffered"), ErrorCode::DependencyMissing);
    CHECK(model->calls["regex-unoffered"] == 1 && search->actions.size() == 4);

    const auto patterns = std::make_shared<Patterns>();
    auto patternProvider = registry.stage<WorkspaceQueryToolPort>({workspaceQueryToolKey}, patterns).value();
    CHECK(patternProvider.publish().hasValue());
    model->catalog = QStringList{workspaceSearchToolName, workspaceGlobToolName, workspaceRegexToolName};
    auto probe = run("catalog-probe");
    wait([&] {
        if (!probe.isReady()) return false;
        CHECK(probe.tryResult()->hasValue());
        if (model->observedCatalog == model->catalog) return true;
        probe = run("catalog-probe");
        return false;
    });
    for (const auto& id : {"mixed", "mixed-same-id", "regex-duplicate", "glob-include"}) {
        rejected(run(id), ErrorCode::AbiProtocol);
        CHECK(model->calls[id] == 1 && search->actions.size() == 4 && patterns->actions.isEmpty());
    }
    rejected(run("glob-no-permission"), ErrorCode::InvalidArgument);
    CHECK(model->calls["glob-no-permission"] == 1 && approvals.size() == 4 && patterns->decisions == 0);

    auto awaitApproval = [&](const QString& id) {
        const auto count = approvals.size();
        auto task = run(id);
        wait([&] { return approvals.size() == count + 1; });
        CHECK(!task.isReady() && model->calls[id] == 1);
        return task;
    };
    for (const auto& id : {"glob", "regex"}) {
        auto query = awaitApproval(id);
        CHECK(!decide(id, wireId, true) && !decide("different-run", approvals.last(), true));
        CHECK(decide(id, approvals.last(), true));
        wait([&] { return query.isReady(); });
        CHECK(query.tryResult()->hasValue() && output->references.isEmpty() && model->calls[id] == 2);
    }
    auto queryDenied = awaitApproval("regex-denied");
    CHECK(decide("regex-denied", approvals.last(), false));
    rejected(queryDenied, ErrorCode::OperationCancelled);
    CHECK(model->calls["regex-denied"] == 1);

    auto queryRepeat = awaitApproval("regex-repeat");
    CHECK(decide("regex-repeat", approvals.last(), true));
    rejected(queryRepeat, ErrorCode::AbiProtocol);
    CHECK(model->calls["regex-repeat"] == 2 && patterns->decisions == 4 && search->actions.size() == 4);

    auto literalInFlight = awaitApproval("literal-with-patterns");
    auto queryRetiring = awaitApproval("regex-retiring");
    CHECK(patternProvider.retire().hasValue());
    wait([&] { return patterns->stop.isCancellationRequested(); });
    CHECK(!search->stop.isCancellationRequested() && !decide("regex-retiring", approvals.last(), true) && !queryRetiring.isReady());
    patterns->gate.reject(pr::makeError(ErrorCode::OperationCancelled, "Provider retired"));
    rejected(queryRetiring, ErrorCode::OperationCancelled);
    CHECK(model->calls["regex-retiring"] == 1 && patternProvider.release().hasValue());
    CHECK(decide("literal-with-patterns", approvals.last(), true));
    wait([&] { return literalInFlight.isReady(); });
    CHECK(literalInFlight.tryResult()->hasValue() && model->calls["literal-with-patterns"] == 2 && patterns->decisions == 4);

    model->catalog = QStringList{workspaceSearchToolName};
    rejected(run("regex-after-retire"), ErrorCode::DependencyMissing);
    CHECK(model->calls["regex-after-retire"] == 1);


    auto legacyRead = awaitApproval("read-no-provider");
    CHECK(decide("read-no-provider", approvals.last(), true));
    wait([&] { return legacyRead.isReady(); });
    CHECK(legacyRead.tryResult()->hasValue() && model->calls["read-no-provider"] == 2);

    const auto read = std::make_shared<Read>();
    auto readProvider = registry.stage<WorkspaceReadToolPort>({workspaceReadToolKey}, read).value();
    CHECK(readProvider.publish().hasValue());
    // Agent's optional binding is asynchronous. Probe readiness by running an
    // existing search preset through its two model requests.
    const auto awaitRead = [&](const QString& id) {
        auto task = awaitApproval(id);
        CHECK(approvals.last() == "step-1-action-1");
        const auto count = approvals.size();
        CHECK(decide(id, approvals.last(), true));
        wait([&] { return approvals.size() == count + 1; });
        CHECK(approvals.last() == "step-2-action-1" && model->calls[id] == 2 && !task.isReady());
        CHECK(!decide(id, "step-1-action-1", true) && !decide(id, wireId, true));
        return task;
    };

    const auto searchCount = search->actions.size();
    rejected(run("read-first"), ErrorCode::DependencyMissing);
    CHECK(model->calls["read-first"] == 1 && search->actions.size() == searchCount && read->actions.isEmpty());

    for (const auto& id : {"read-skip", "read-empty"}) {
        auto searchOnly = awaitApproval(id);
        CHECK(decide(id, approvals.last(), true));
        wait([&] { return searchOnly.isReady(); });
        CHECK(searchOnly.tryResult()->hasValue() && model->calls[id] == 2 && read->actions.isEmpty());
    }

    auto foreign = awaitApproval("read-foreign");
    const auto beforeForeign = approvals.size();
    CHECK(decide("read-foreign", approvals.last(), true));
    rejected(foreign, ErrorCode::AbiProtocol);
    CHECK(model->calls["read-foreign"] == 2 && approvals.size() == beforeForeign && read->actions.isEmpty());

    auto readSuccess = awaitRead("read-success");
    CHECK(decide("read-success", approvals.last(), true));
    wait([&] { return readSuccess.isReady(); });
    CHECK(readSuccess.tryResult()->hasValue() && model->calls["read-success"] == 3 && output->references.isEmpty() &&
          output->text == "workspace answer" && read->actions.size() == 1);

    auto readDenied = awaitRead("read-denied");
    CHECK(decide("read-denied", approvals.last(), false));
    rejected(readDenied, ErrorCode::OperationCancelled);
    CHECK(model->calls["read-denied"] == 2 && read->actions.size() == 2);

    auto third = awaitRead("read-third");
    CHECK(decide("read-third", approvals.last(), true));
    rejected(third, ErrorCode::AbiProtocol);
    CHECK(model->calls["read-third"] == 3 && read->actions.size() == 3);

    auto readRetiring = awaitRead("read-retiring");
    CHECK(readProvider.retire().hasValue());
    wait([&] { return read->stop.isCancellationRequested(); });
    CHECK(!decide("read-retiring", approvals.last(), true) && !readRetiring.isReady());
    CHECK(read->gate.reject(pr::makeError(ErrorCode::OperationCancelled, "Provider retired")));
    rejected(readRetiring, ErrorCode::OperationCancelled);
    CHECK(model->calls["read-retiring"] == 2 && read->actions.size() == 4 && readProvider.release().hasValue());

    auto retiring = awaitApproval("retiring");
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
    catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
    return 0;
}
