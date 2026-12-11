#include "service.hpp"

#include <loom_ai/workflow_template.hpp>
#include <plugin_runtime/kernel.hpp>
#ifdef LOOM_AI_TEST_INSTALLED_WORKFLOW
#include <plugin_runtime/module/qt_module.hpp>
#include <QFileInfo>
#endif
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <stdexcept>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__func__) + ':' + std::to_string(__LINE__) + ": " #condition); } while (false)

const QString templateId = QStringLiteral("requirements-coverage/v1");
const QString extractId = QStringLiteral("extract-requirements");
const QString reviewId = QStringLiteral("review-coverage");
const QString publishId = QStringLiteral("publish-report");
const QString requirementsQuote = QStringLiteral("支持导出 Markdown");
const QString proposalQuote = QStringLiteral("提供 Markdown 下载");
const QString criterion = QStringLiteral("能够导出 Markdown");
const QString justification = QStringLiteral("方案描述了可下载的 Markdown 文件");
const QString unmetQuote = QStringLiteral("支持批量导出");
const QString unmetCriterion = QStringLiteral("可以批量导出");
const QString unmetReason = QStringLiteral("方案仅描述单个文件 <img src='x'>");
constexpr int crashedInReview = 81;

template<class Predicate>
void waitFor(Predicate ready)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!ready() && elapsed.elapsed() < 7000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    CHECK(ready());
}

void succeeded(const Task& task)
{
    waitFor([&] { return task.isReady(); });
    const auto result = task.tryResult();
    if (!result->hasValue()) throw std::runtime_error(result->error().message);
}

void rejected(const Task& task)
{
    waitFor([&] { return task.isReady(); });
    CHECK(!task.tryResult()->hasValue());
}

template<class T>
T checked(pr::Result<T> result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}

WorkflowRunRequest requestFor(const QString& name)
{
    const QVector<WorkflowTextField> fields{
        {"requirements", QStringLiteral("需求原文\n") + requirementsQuote + QStringLiteral("。\n") + unmetQuote + QStringLiteral("。")},
        {"proposal", QStringLiteral("方案原文\n") + proposalQuote + QStringLiteral("。")}};
    return {{{"history-A", "conversation-A", "workspace-A", name + "-task", name + "-run"},
             templateId, workflowInputDigest(templateId, fields), QByteArray(64, 'a')}, fields};
}

class StageModel final : public WorkflowStageModelPort {
public:
    explicit StageModel(WorkflowRunRequest scope) : scope_(std::move(scope)) {}

    Task generate(WorkflowStagePrompt prompt, pr::CancellationToken token,
                  std::shared_ptr<QJsonObject> output) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(sameWorkflowIdentity(prompt.identity, scope_.identity));
        CHECK(prompt.instruction.trimmed().size() > 0);
        CHECK(!prompt.instruction.contains(scope_.fields.at(0).text));
        CHECK(!prompt.instruction.contains(scope_.fields.at(1).text));
        QJsonObject requirement{{"criterion", criterion}, {"quote", requirementsQuote}};
        QJsonObject unmet{{"criterion", unmetCriterion}, {"quote", unmetQuote}};
        if (prompt.stageId == extractId) {
            CHECK(prompt.attempt == 1);
            CHECK((prompt.input == QJsonObject{{"requirements", scope_.fields.at(0).text}}));
            *output = {{"requirements", QJsonArray{requirement, unmet}}};
        } else {
            CHECK(prompt.stageId == reviewId && prompt.attempt == reviewAttempt);
            requirement.insert("id", "R1");
            unmet.insert("id", "R2");
            CHECK((prompt.input == QJsonObject{{"requirements", QJsonArray{requirement, unmet}}, {"proposal", scope_.fields.at(1).text}}));
            const QJsonObject covered{{"id", "R1"}, {"status", "covered"},
                {"quote", invalidQuote ? QStringLiteral("unsupported claim") : proposalQuote}, {"reason", justification}};
            const QJsonObject missing{{"id", "R2"}, {"status", "missing"}, {"quote", QStringLiteral("")}, {"reason", unmetReason}};
            *output = {{"coverage", QJsonArray{missing, covered}}};
        }
        calls.append(prompt);
        if (prompt.stageId == reviewId && exitInReview) std::_Exit(crashedInReview);
        if (prompt.stageId == heldStage) {
            heldToken = std::move(token);
            return gate_.task();
        }
        return pr::completedTask();
    }

    void release() { gate_.resolve(); }
    void expectScope(WorkflowRunRequest scope) { scope_ = std::move(scope); }

    QVector<WorkflowStagePrompt> calls;
    QString heldStage;
    pr::CancellationToken heldToken;
    int reviewAttempt = 1;
    bool invalidQuote = false;
    bool exitInReview = false;

private:
    WorkflowRunRequest scope_;
    pr::Promise<void> gate_;
};

class Observations {
public:
    void record(const WorkflowRunSnapshot& next)
    {
        const std::lock_guard lock(mutex_);
        snapshots_.append(next);
    }

    QVector<WorkflowRunSnapshot> copy()
    {
        const std::lock_guard lock(mutex_);
        return snapshots_;
    }

private:
    std::mutex mutex_;
    QVector<WorkflowRunSnapshot> snapshots_;
};

pr::Runtime registerAgent(pr::Kernel& kernel, const std::shared_ptr<pr::qt::QtScheduler>& scheduler,
                          const QString& installedManifest)
{
#ifdef LOOM_AI_TEST_INSTALLED_WORKFLOW
    if (!installedManifest.isEmpty()) {
        const QFileInfo source(installedManifest);
        CHECK(source.isAbsolute() && source.isFile());
        const auto loaded = checked(pr::module::loadQtModule(source.absolutePath().toStdString(), installedManifest.toStdString()));
        const auto resolved = checked(pr::module::qtRuntime(loaded.generation, {"loom.ai.agent", {}, {}}, scheduler));
        const auto runtime = checked(kernel.registerRuntime("loom.ai.agent", resolved));
        const auto origin = checked(pr::module::ModuleManager().runtimeOrigin(runtime.id()));
        CHECK(origin && origin->generation == loaded.generation && origin->moduleId == "org.loom.ai.agent" &&
              origin->pluginId == "loom.ai.agent");
        return runtime;
    }
#else
    Q_UNUSED(scheduler);
    Q_UNUSED(installedManifest);
#endif
    return checked(kernel.registerPlugin("workflow-template-test", activateAgent));
}

template<class Exercise>
void withAgent(const QString& location, Exercise exercise, const QString& installedManifest = {})
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    const auto runtime = registerAgent(kernel, scheduler, installedManifest);
    const auto config = QJsonDocument(QJsonObject{{"workflowDir", location}}).toJson(QJsonDocument::Compact);
    const auto instance = kernel.mount(runtime, config.toStdString()).value();
    succeeded(instance.ready());
    auto services = kernel.services();
    CHECK(!services.template find<WorkflowTemplatePort>({workflowTemplateKey}).hasValue());
    exercise(services);
    auto closed = kernel.close();
    waitFor([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->hasValue() && closed.tryResult()->value().quiescent);
    CHECK(scheduler->close().hasValue());
}

template<class Services>
auto publish(Services& services, const std::shared_ptr<StageModel>& model)
{
    auto provider = services.template stage<WorkflowStageModelPort>({workflowStageModelKey}, model).value();
    CHECK(!services.template find<WorkflowTemplatePort>({workflowTemplateKey}).hasValue());
    CHECK(provider.publish().hasValue());
    waitFor([&] { return services.template find<WorkflowTemplatePort>({workflowTemplateKey}).hasValue(); });
    CHECK(!services.template find<AgentPort>({agentKey}).hasValue());
    CHECK(!services.template find<HarnessPort>({harnessKey}).hasValue());
    return provider;
}

template<class Provider>
void withdraw(Provider& provider)
{
    CHECK(provider.retire().hasValue());
    succeeded(provider.whenUnused());
    CHECK(provider.release().hasValue());
}

using WorkflowRef = pr::ServiceRef<WorkflowTemplatePort>;
using Snapshot = std::shared_ptr<WorkflowRunSnapshot>;

Task execute(const WorkflowRef& port, const WorkflowRunRequest& request, const Snapshot& output,
             bool resume = false, const std::shared_ptr<Observations>& observed = {})
{
    return port.invoke([=](WorkflowTemplatePort& service) {
        WorkflowChanged changed;
        if (observed) changed = [observed](const WorkflowRunSnapshot& next) { observed->record(next); };
        return resume ? service.resume(request, {}, std::move(changed), output) :
                        service.start(request, {}, std::move(changed), output);
    });
}

Task inspect(const WorkflowRef& port, const WorkflowRunIdentity& identity, const Snapshot& output)
{
    return port.invoke([=](WorkflowTemplatePort& service) { return service.inspect(identity, output); });
}

Task cancel(const WorkflowRef& port, const WorkflowRunIdentity& identity, const Snapshot& output)
{
    return port.invoke([=](WorkflowTemplatePort& service) { return service.cancel(identity, output); });
}

void verifyCatalog(const WorkflowRef& port)
{
    auto catalog = std::make_shared<QVector<WorkflowTemplateDefinition>>();
    succeeded(port.invoke([catalog](WorkflowTemplatePort& service) {
        *catalog = service.templates();
        return pr::completedTask();
    }));
    CHECK(catalog->size() == 1);
    const auto& entry = catalog->front();
    CHECK(entry.id == templateId && !entry.label.trimmed().isEmpty());
    CHECK(entry.fields.size() == 2 && entry.fields.at(0).id == "requirements" && entry.fields.at(1).id == "proposal");
    CHECK(!entry.fields.at(0).label.trimmed().isEmpty() && !entry.fields.at(1).label.trimmed().isEmpty());
}

void verifyStages(const WorkflowRunSnapshot& snapshot, const WorkflowRunIdentity& identity)
{
    CHECK(sameWorkflowIdentity(snapshot.identity, identity));
    CHECK(snapshot.stages.size() == 3);
    CHECK(snapshot.stages.at(0).id == extractId && snapshot.stages.at(0).label == QStringLiteral("提取验收项"));
    CHECK(snapshot.stages.at(1).id == reviewId && snapshot.stages.at(1).label == QStringLiteral("复核方案覆盖"));
    CHECK(snapshot.stages.at(2).id == publishId && snapshot.stages.at(2).label == QStringLiteral("生成审阅报告"));
    CHECK(snapshot.stages.at(0).members.size() == 1 && snapshot.stages.at(1).members.size() == 1);
    CHECK(snapshot.stages.at(2).members.isEmpty());
    const auto& analyst = snapshot.stages.at(0).members.front();
    const auto& reviewer = snapshot.stages.at(1).members.front();
    CHECK(analyst.id == "requirements-analyst" && analyst.label == QStringLiteral("需求分析"));
    CHECK(reviewer.id == "coverage-reviewer" && reviewer.label == QStringLiteral("覆盖复核"));
    CHECK(snapshot.status == WorkflowStatus::Completed || snapshot.report.isEmpty());
}

void verifyReport(const WorkflowRunSnapshot& snapshot, const WorkflowRunIdentity& identity)
{
    verifyStages(snapshot, identity);
    CHECK(snapshot.status == WorkflowStatus::Completed);
    for (const auto& stage : snapshot.stages) {
        CHECK(stage.status == WorkflowStatus::Completed);
        for (const auto& member : stage.members) CHECK(member.status == WorkflowStatus::Completed);
    }
    CHECK(snapshot.report.startsWith(QStringLiteral("# 需求与方案对照审阅")));
    for (const auto& text : {criterion, proposalQuote, requirementsQuote, justification,
                             unmetCriterion, unmetQuote, QStringLiteral("已覆盖"), QStringLiteral("未覆盖")})
        CHECK(snapshot.report.contains(text));
    const auto first = snapshot.report.indexOf(QStringLiteral("| R1 |"));
    CHECK(first >= 0 && snapshot.report.indexOf(QStringLiteral("| R2 |")) > first);
    CHECK(!snapshot.report.contains(QStringLiteral("<img")) && snapshot.report.contains(QStringLiteral("&#60;img")));
}

void verifyObserved(const QVector<WorkflowRunSnapshot>& snapshots, const WorkflowRunIdentity& identity)
{
    for (const auto& snapshot : snapshots) verifyStages(snapshot, identity);
    const auto firstRunning = std::find_if(snapshots.cbegin(), snapshots.cend(), [](const auto& item) {
        return item.stages.at(0).status == WorkflowStatus::Running &&
               item.stages.at(0).members.front().status == WorkflowStatus::Running &&
               item.stages.at(1).status == WorkflowStatus::Pending;
    });
    CHECK(firstRunning != snapshots.cend());
    const auto secondRunning = std::find_if(firstRunning + 1, snapshots.cend(), [](const auto& item) {
        return item.stages.at(0).status == WorkflowStatus::Completed &&
               item.stages.at(1).status == WorkflowStatus::Running &&
               item.stages.at(1).members.front().status == WorkflowStatus::Running;
    });
    CHECK(secondRunning != snapshots.cend());
}

void protocol(const QString& directory, const QString& installedManifest = {})
{
    const auto request = requestFor("valid");
    withAgent(directory, [&](auto& services) {
        auto model = std::make_shared<StageModel>(request);
        auto provider = publish(services, model);
        const auto port = services.template find<WorkflowTemplatePort>({workflowTemplateKey}).value();
        auto output = std::make_shared<WorkflowRunSnapshot>();
        verifyCatalog(port);
        CHECK(model->calls.isEmpty());

        auto altered = request;
        altered.fields.front().text += QStringLiteral(" changed");
        rejected(execute(port, altered, output));
        std::reverse(altered.fields.begin(), altered.fields.end());
        altered.identity.inputSha256 = workflowInputDigest(templateId, altered.fields);
        rejected(execute(port, altered, output));
        CHECK(model->calls.isEmpty());

        auto observations = std::make_shared<Observations>();
        succeeded(execute(port, request, output, false, observations));
        CHECK(model->calls.size() == 2 && model->calls.at(0).stageId == extractId && model->calls.at(1).stageId == reviewId);
        verifyReport(*output, request.identity);
        verifyObserved(observations->copy(), request.identity);

        const auto report = output->report;
        auto readback = std::make_shared<WorkflowRunSnapshot>();
        succeeded(inspect(port, request.identity, readback));
        verifyReport(*readback, request.identity);
        CHECK(readback->report == report);
        succeeded(execute(port, request, readback, true));
        CHECK(readback->report == report);
        rejected(execute(port, request, readback));

        for (const auto field : {&WorkflowOwner::historyId, &WorkflowOwner::conversationId, &WorkflowOwner::workspaceId,
                                 &WorkflowOwner::taskId, &WorkflowOwner::runId}) {
            altered = request;
            altered.identity.owner.*field += QStringLiteral("-other");
            rejected(inspect(port, altered.identity, readback));
            rejected(execute(port, altered, readback, true));
        }
        altered = request;
        altered.identity.modelBindingSha256 = QByteArray(64, 'b');
        rejected(inspect(port, altered.identity, readback));
        rejected(execute(port, altered, readback, true));
        CHECK(model->calls.size() == 2);
        withdraw(provider);
    }, installedManifest);
}

void crossHistory(const QString& directory)
{
    const auto first = requestFor("shared-run-id");
    auto second = first;
    second.identity.owner.historyId = QStringLiteral("history-B");
    withAgent(directory, [&](auto& services) {
        auto model = std::make_shared<StageModel>(first);
        auto provider = publish(services, model);
        const auto port = services.template find<WorkflowTemplatePort>({workflowTemplateKey}).value();
        auto output = std::make_shared<WorkflowRunSnapshot>();
        succeeded(execute(port, first, output));
        verifyReport(*output, first.identity);
        rejected(inspect(port, second.identity, output));
        CHECK(model->calls.size() == 2);

        model->expectScope(second);
        succeeded(execute(port, second, output));
        verifyReport(*output, second.identity);
        CHECK(model->calls.size() == 4);
        succeeded(inspect(port, first.identity, output));
        verifyReport(*output, first.identity);
        succeeded(inspect(port, second.identity, output));
        verifyReport(*output, second.identity);
        CHECK(model->calls.size() == 4);
        withdraw(provider);
    });
}

void verifyStopped(const WorkflowRunSnapshot& snapshot, const WorkflowRunIdentity& identity, WorkflowStatus reason)
{
    verifyStages(snapshot, identity);
    CHECK(snapshot.status == reason);
    CHECK(snapshot.stages.at(0).status == WorkflowStatus::Completed);
    CHECK(snapshot.stages.at(1).status == reason && snapshot.stages.at(1).members.front().status == reason);
    CHECK(snapshot.stages.at(2).status == WorkflowStatus::Pending);
}

void failureAndCancel(const QString& directory)
{
    withAgent(directory, [&](auto& services) {
        const auto failing = requestFor("invalid-evidence");
        auto invalid = std::make_shared<StageModel>(failing);
        invalid->invalidQuote = true;
        auto provider = publish(services, invalid);
        const auto port = services.template find<WorkflowTemplatePort>({workflowTemplateKey}).value();
        auto output = std::make_shared<WorkflowRunSnapshot>();
        succeeded(execute(port, failing, output));
        verifyStopped(*output, failing.identity, WorkflowStatus::Failed);
        succeeded(inspect(port, failing.identity, output));
        verifyStopped(*output, failing.identity, WorkflowStatus::Failed);
        CHECK(invalid->calls.size() == 2);
        withdraw(provider);
        waitFor([&] { return !services.template find<WorkflowTemplatePort>({workflowTemplateKey}).hasValue(); });

        const auto request = requestFor("cancel");
        auto model = std::make_shared<StageModel>(request);
        model->heldStage = reviewId;
        auto nextProvider = publish(services, model);
        const auto current = services.template find<WorkflowTemplatePort>({workflowTemplateKey}).value();
        auto pending = execute(current, request, output);
        waitFor([&] { return model->calls.size() == 2; });
        auto readback = std::make_shared<WorkflowRunSnapshot>();
        succeeded(inspect(current, request.identity, readback));
        verifyStopped(*readback, request.identity, WorkflowStatus::Running);

        auto wrong = request.identity;
        wrong.owner.workspaceId += QStringLiteral("-other");
        rejected(cancel(current, wrong, readback));
        CHECK(!model->heldToken.isCancellationRequested() && !pending.isReady());

        auto stopping = cancel(current, request.identity, readback);
        waitFor([&] { return model->heldToken.isCancellationRequested(); });
        model->release();
        succeeded(stopping);
        succeeded(pending);
        verifyStopped(*readback, request.identity, WorkflowStatus::Cancelled);
        verifyStopped(*output, request.identity, WorkflowStatus::Cancelled);
        succeeded(inspect(current, request.identity, readback));
        verifyStopped(*readback, request.identity, WorkflowStatus::Cancelled);
        CHECK(model->calls.size() == 2);
        withdraw(nextProvider);
    });
}

void retirement(const QString& directory)
{
    const auto request = requestFor("retirement");
    withAgent(directory, [&](auto& services) {
        auto model = std::make_shared<StageModel>(request);
        model->heldStage = reviewId;
        auto provider = publish(services, model);
        const auto oldPort = services.template find<WorkflowTemplatePort>({workflowTemplateKey}).value();
        auto output = std::make_shared<WorkflowRunSnapshot>();
        auto pending = execute(oldPort, request, output);
        waitFor([&] { return model->calls.size() == 2; });
        CHECK(provider.retire().hasValue());
        waitFor([&] { return model->heldToken.isCancellationRequested(); });
        CHECK(!provider.whenUnused().isReady());
        model->release();
        waitFor([&] { return pending.isReady(); });
        succeeded(provider.whenUnused());
        CHECK(provider.release().hasValue());
        waitFor([&] { return !services.template find<WorkflowTemplatePort>({workflowTemplateKey}).hasValue(); });

        auto modelAfterRetirement = std::make_shared<StageModel>(request);
        modelAfterRetirement->reviewAttempt = 2;
        auto newProvider = publish(services, modelAfterRetirement);
        const auto port = services.template find<WorkflowTemplatePort>({workflowTemplateKey}).value();
        rejected(inspect(oldPort, request.identity, output));
        succeeded(inspect(port, request.identity, output));
        verifyStopped(*output, request.identity, WorkflowStatus::Interrupted);
        CHECK(modelAfterRetirement->calls.isEmpty());
        succeeded(execute(port, request, output, true));
        verifyReport(*output, request.identity);
        CHECK(modelAfterRetirement->calls.size() == 1 && modelAfterRetirement->calls.front().stageId == reviewId);
        withdraw(newProvider);
    });
}

void exitDuringReview(const QString& directory)
{
    const auto request = requestFor("cold-resume");
    withAgent(directory, [&](auto& services) {
        auto model = std::make_shared<StageModel>(request);
        model->exitInReview = true;
        auto provider = publish(services, model);
        const auto port = services.template find<WorkflowTemplatePort>({workflowTemplateKey}).value();
        succeeded(execute(port, request, std::make_shared<WorkflowRunSnapshot>()));
        throw std::runtime_error("Expected the process to exit during the second stage dispatch");
    });
}

void interruptedDispatch(const QString& directory)
{
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), {"exit-during-review", directory});
    CHECK(child.waitForStarted(5000));
    CHECK(child.waitForFinished(15000));
    if (child.exitStatus() != QProcess::NormalExit || child.exitCode() != crashedInReview)
        throw std::runtime_error("Unexpected child outcome: " + child.readAllStandardError().toStdString());

    const auto request = requestFor("cold-resume");
    withAgent(directory, [&](auto& services) {
        auto model = std::make_shared<StageModel>(request);
        model->reviewAttempt = 2;
        auto provider = publish(services, model);
        const auto port = services.template find<WorkflowTemplatePort>({workflowTemplateKey}).value();
        auto output = std::make_shared<WorkflowRunSnapshot>();
        succeeded(inspect(port, request.identity, output));
        verifyStopped(*output, request.identity, WorkflowStatus::Interrupted);
        CHECK(model->calls.isEmpty());
        auto changed = request;
        changed.fields[1].text += QStringLiteral(" changed");
        changed.identity.inputSha256 = workflowInputDigest(templateId, changed.fields);
        rejected(execute(port, changed, output, true));
        CHECK(model->calls.isEmpty());
        succeeded(execute(port, request, output, true));
        verifyReport(*output, request.identity);
        CHECK(model->calls.size() == 1 && model->calls.front().stageId == reviewId);
        withdraw(provider);
    });

    withAgent(directory, [&](auto& services) {
        auto model = std::make_shared<StageModel>(request);
        auto provider = publish(services, model);
        const auto port = services.template find<WorkflowTemplatePort>({workflowTemplateKey}).value();
        auto output = std::make_shared<WorkflowRunSnapshot>();
        succeeded(inspect(port, request.identity, output));
        verifyReport(*output, request.identity);
        succeeded(execute(port, request, output, true));
        CHECK(model->calls.isEmpty());
        withdraw(provider);
    });
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        const auto mode = app.arguments().value(1);
        if (mode == "exit-during-review") {
            CHECK(app.arguments().size() == 3);
            exitDuringReview(app.arguments().at(2));
            return 1;
        }
        QTemporaryDir directory;
        CHECK(directory.isValid());
        if (mode == "protocol") protocol(directory.path());
#ifdef LOOM_AI_TEST_INSTALLED_WORKFLOW
        else if (mode == "installed-protocol") {
            CHECK(app.arguments().size() == 3);
            protocol(directory.path(), app.arguments().at(2));
        }
#endif
        else if (mode == "cross-history") crossHistory(directory.path());
        else if (mode == "failure-cancel") failureAndCancel(directory.path());
        else if (mode == "retirement") retirement(directory.path());
        else if (mode == "interrupted-dispatch") interruptedDispatch(directory.path());
        else throw std::runtime_error("Unknown workflow fixture mode: " + mode.toStdString());
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
