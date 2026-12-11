#ifndef LOOM_AI_TEST_INSTALLED_TEAM
#include "service.hpp"
#include "team_text_engine.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <plugin_runtime/module/qt_module.hpp>
#endif

#include <loom_ai/delegated_review.hpp>
#include <loom_ai/team_text.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>
#include <array>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <stdexcept>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using Role = TeamTextRole;
using Status = TeamTextRoleStatus;
using Error = TeamTextRoleError;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__func__) + ':' + std::to_string(__LINE__) + ": " #condition); } while (false)

constexpr std::array<Role, 2> roles{Role::Reviewer, Role::Summarizer};
constexpr auto crashStatus = 82;
const QString reviewText = QStringLiteral("REVIEW_RESULT_2601");
const QString summaryText = QStringLiteral("SUMMARY_RESULT_2601");
const QString currentText = QStringLiteral("PRIVATE_CURRENT_TURN_2601");

template<class T> T checked(pr::Result<T> result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}

template<class Condition> void waitFor(Condition condition)
{
    QElapsedTimer deadline;
    deadline.start();
    while (!condition() && deadline.elapsed() < 7000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
    }
    CHECK(condition());
}

void succeeded(const Task& task)
{
    waitFor([&] { return task.isReady(); });
    const auto result = task.tryResult();
    if (!result->hasValue()) throw std::runtime_error(result->error().message);
}

void rejected(const Task& task, std::optional<pr::ErrorCode> code = {})
{
    waitFor([&] { return task.isReady(); });
    const auto result = task.tryResult();
    CHECK(!result->hasValue() && (!code || result->error().code == *code));
}

std::size_t index(Role role) { return role == Role::Reviewer ? 0 : 1; }

TeamTextIdentity identity(const TeamTextDefinition& definition, const QString& run, const QString& history = "history-source-2601")
{
    TeamTextIdentity value{{history, "conversation-2601", "workspace-2601", "task-2601", run}, definition.id,
                           definition.summarySkillToken, teamTextInputDigest(currentText), {}};
    value.modelBindingSha256 = teamTextModelBindingDigest(value, "vllm", "qwen35-4b", "http://127.0.0.1:8000/v1/chat/completions");
    CHECK(validTeamTextIdentity(value));
    return value;
}

QByteArray sha256(const QByteArray& bytes)
{
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

QString receiptPath(const QString& directory, const QString& run)
{
    const auto parent = sha256("loom.ai.delegated-review-receipt/v1/" + run.toUtf8());
    return QDir(directory).filePath("delegations/" + QString::fromLatin1(parent) + "/receipt.json");
}

QString ownerDigest(const TeamTextIdentity& parent)
{
    const auto& owner = parent.owner;
    const QJsonArray identity{"loom.ai.team-text-receipt-owner/v2", owner.historyId, owner.conversationId,
        owner.workspaceId, owner.taskId, owner.runId, parent.definitionId, parent.summarySkillToken,
        QString::fromLatin1(parent.inputSha256), QString::fromLatin1(parent.modelBindingSha256)};
    return QString::fromLatin1(sha256(QJsonDocument(identity).toJson(QJsonDocument::Compact)));
}

QJsonObject savedChild(const TeamTextIdentity& parent, Role role, const QString& status)
{
    return {{"role", teamTextRoleId(role)}, {"child", teamTextChildId(parent, role)}, {"status", status}};
}

QByteArray writeFixtureReceipt(const QString& path, QJsonObject record)
{
    CHECK(QDir().mkpath(QFileInfo(path).absolutePath()));
    record.insert("sha256", QString::fromLatin1(sha256(QJsonDocument(record).toJson(QJsonDocument::Compact))));
    const auto bytes = QJsonDocument(record).toJson(QJsonDocument::Compact);
    QFile output(path);
    CHECK(output.open(QIODevice::WriteOnly) && output.write(bytes) == bytes.size() && output.flush());
    return bytes;
}

QByteArray seedLegacyReceipt(const QString& directory, const QString& run)
{
    const auto path = receiptPath(directory, run);
    const QFileInfo file(path);
    const auto parent = QFileInfo(file.absolutePath()).fileName();
    return writeFixtureReceipt(path, {{"format", 1}, {"parent", parent}, {"child", delegatedReviewChildId(run)},
                                     {"role", "reviewer"}, {"status", "completed"}});
}

QByteArray seedTeamV2(const QString& directory, const TeamTextIdentity& parent, const std::array<QString, 2>& states)
{
    const auto path = receiptPath(directory, parent.owner.runId);
    const auto parentDigest = QFileInfo(QFileInfo(path).path()).fileName();
    return writeFixtureReceipt(path, {{"format", 2}, {"parent", parentDigest}, {"identity", ownerDigest(parent)},
        {"children", QJsonArray{savedChild(parent, Role::Reviewer, states[0]), savedChild(parent, Role::Summarizer, states[1])}}});
}

QByteArray readReceipt(const QString& directory, const QString& run)
{
    QFile receipt(receiptPath(directory, run));
    return receipt.open(QIODevice::ReadOnly) ? receipt.readAll() : QByteArray{};
}

QString roleStatus(const QString& directory, const TeamTextIdentity& parent, Role role)
{
    const auto children = QJsonDocument::fromJson(readReceipt(directory, parent.owner.runId)).object().value("children").toArray();
    if (children.size() != 2) return {};
    return children.at(static_cast<int>(index(role))).toObject().value("status").toString();
}

QByteArray verifyReceipt(const QString& directory, const TeamTextIdentity& parent, const std::array<QString, 2>& states,
                        const std::array<QString, 2>& errors = {QStringLiteral("none"), QStringLiteral("none")}, int format = 3)
{
    const auto bytes = readReceipt(directory, parent.owner.runId);
    const auto stored = QJsonDocument::fromJson(bytes).object();
    const auto parentDigest = QFileInfo(QFileInfo(receiptPath(directory, parent.owner.runId)).path()).fileName();
    CHECK(stored.size() == 5 && stored.value("format").toInt() == format && stored.value("parent").toString() == parentDigest);
    CHECK(stored.value("identity").toString() == ownerDigest(parent));
    const auto children = stored.value("children").toArray();
    CHECK(children.size() == 2);
    const auto generation = children.at(0).toObject().value("generation").toString();
    const QUuid generationId(generation);
    if (format == 3) CHECK(!generationId.isNull() && generationId.toString(QUuid::WithoutBraces) == generation);
    auto canonical = stored;
    const auto checksum = canonical.take("sha256").toString().toLatin1();
    CHECK(checksum == sha256(QJsonDocument(canonical).toJson(QJsonDocument::Compact)));
    QJsonArray expected;
    for (auto role : roles) {
        const auto status = states.at(index(role));
        auto child = savedChild(parent, role, status);
        if (format == 3) {
            const auto member = teamTextRoleId(role);
            const auto capability = role == Role::Reviewer ? QStringLiteral("text-review") : QStringLiteral("text-summary");
            const auto childId = child.value("child").toString();
            const auto& error = errors.at(index(role));
            QString outcome;
            if (status == "completed" || status == "failed" || status == "cancelled") {
                const auto text = status != "completed" ? QString{} : role == Role::Reviewer ? reviewText : summaryText;
                const QJsonArray terminal{"loom.ai.team-text-board-outcome/v3", member, childId, member, capability,
                    generation, status, error, text};
                outcome = QString::fromLatin1(sha256(QJsonDocument(terminal).toJson(QJsonDocument::Compact)));
            }
            child.insert("member", member);
            child.insert("capability", capability);
            child.insert("generation", generation);
            child.insert("error", error);
            child.insert("outcome_sha256", outcome);
        }
        expected.append(child);
    }
    CHECK(children == expected);
    CHECK(!bytes.contains(parent.owner.runId.toUtf8()) && !bytes.contains(parent.owner.workspaceId.toUtf8()) &&
          !bytes.contains(parent.summarySkillToken.toUtf8()) && !bytes.contains(currentText.toUtf8()) &&
          !bytes.contains(reviewText.toUtf8()) && !bytes.contains(summaryText.toUtf8()));
    return bytes;
}

QString savedGeneration(const QByteArray& receipt)
{
    const auto children = QJsonDocument::fromJson(receipt).object().value("children").toArray();
    return children.at(0).toObject().value("generation").toString();
}

class ModelGate final : public TeamTextModelPort {
public:
    enum class Finish { Success, ModelFailed, WrongEcho };

    void admit(const TeamTextIdentity& parent)
    {
        for (const auto& child : children_) CHECK(!child || child->done.task().isReady());
        children_ = {};
        parent_ = parent;
    }

    Task generate(TeamTextModelRequest request, pr::CancellationToken stop, std::shared_ptr<TeamTextModelReply> output) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(validTeamTextModelRequest(request) && sameTeamTextIdentity(request.child.parent, parent_) && output);
        CHECK(!stop.isCancellationRequested());
        auto& slot = children_.at(index(request.child.role));
        CHECK(!slot);
        slot.emplace(Held{std::move(request.child), std::move(stop), std::move(output), {}});
        ++calls;
        return slot->done.task();
    }

    bool bothPending() const
    {
        for (const auto& child : children_) if (!child || child->done.task().isReady()) return false;
        return true;
    }

    bool cancelled(Role role) const { return children_.at(index(role))->stop.isCancellationRequested(); }

    void finish(Role role, Finish action = Finish::Success)
    {
        const auto& slot = children_.at(index(role));
        CHECK(slot && !slot->done.task().isReady());
        auto& child = *children_.at(index(role));
        if (child.stop.isCancellationRequested()) {
            child.done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Model transport drained after cancellation"));
            return;
        }
        if (action == Finish::ModelFailed) {
            child.done.reject(pr::makeError(pr::ErrorCode::CallbackFailed, "PRIVATE_MODEL_FAILURE_2601"));
            return;
        }
        const auto& echo = action == Finish::WrongEcho ? children_.at(index(Role::Summarizer))->identity : child.identity;
        *child.output = {echo, role == Role::Reviewer ? reviewText : summaryText};
        child.done.resolve();
    }

    int calls = 0;

    void discardPending()
    {
        for (auto& child : children_) {
            if (child && !child->done.task().isReady())
                child->done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Test stopped early"));
        }
    }

private:
    struct Held {
        TeamTextChild identity;
        pr::CancellationToken stop;
        std::shared_ptr<TeamTextModelReply> output;
        pr::Promise<void> done;
    };
    TeamTextIdentity parent_;
    std::array<std::optional<Held>, 2> children_;
};

pr::Runtime registerAgent(pr::Kernel& kernel, const std::shared_ptr<pr::qt::QtScheduler>& scheduler, const QString& manifest)
{
#ifdef LOOM_AI_TEST_INSTALLED_TEAM
    const QFileInfo source(manifest);
    CHECK(source.isAbsolute() && source.isFile());
    const auto loaded = checked(pr::module::loadQtModule(source.absolutePath().toStdString(), manifest.toStdString()));
    const auto resolved = checked(pr::module::qtRuntime(loaded.generation, {"loom.ai.agent", {}, {}}, scheduler));
    const auto runtime = checked(kernel.registerRuntime("loom.ai.agent", resolved));
    const auto origin = checked(pr::module::ModuleManager().runtimeOrigin(runtime.id()));
    CHECK(origin && origin->generation == loaded.generation && origin->moduleId == "org.loom.ai.agent" &&
          origin->pluginId == "loom.ai.agent");
    return runtime;
#else
    Q_UNUSED(scheduler);
    Q_UNUSED(manifest);
    return checked(kernel.registerPlugin("team-text-test", activateAgent));
#endif
}

using TeamRef = pr::ServiceRef<TeamTextPort>;
using Result = std::shared_ptr<TeamTextResult>;

Task start(const TeamRef& service, const TeamTextIdentity& parent, const Result& output, pr::CancellationToken stop = {})
{
    return service.invoke([=](TeamTextPort& port) { return port.start(parent, stop, output); });
}

template<class Cases> void withAgent(const QString& directory, const QString& module, Cases cases)
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    const auto runtime = registerAgent(kernel, scheduler, module);
    const auto config = QJsonDocument(QJsonObject{{"workflowDir", directory}}).toJson(QJsonDocument::Compact);
    const auto instance = checked(kernel.mount(runtime, config.toStdString()));
    succeeded(instance.ready());
    auto services = kernel.services();
    CHECK(!services.template find<TeamTextPort>({teamTextKey}).hasValue());
    auto model = std::make_shared<ModelGate>();
    auto gateway = checked(services.template stage<TeamTextModelPort>({teamTextModelKey}, model));
    CHECK(gateway.publish().hasValue());
    waitFor([&] { return services.template find<TeamTextPort>({teamTextKey}).hasValue(); });
    CHECK(!services.template find<ModelPort>({modelKey}).hasValue() && !services.template find<AgentPort>({agentKey}).hasValue() &&
          !services.template find<HarnessPort>({harnessKey}).hasValue());
    const auto service = checked(services.template find<TeamTextPort>({teamTextKey}));
    std::optional<TeamTextDefinition> definition;
    CHECK(service.withService([&](TeamTextPort& port) { definition = port.definition(); }).hasValue());
    CHECK(definition && validTeamTextDefinition(*definition));
    try {
        cases(instance, services, service, *model, gateway, *definition);
    } catch (...) {
        model->discardPending();
        const auto closed = kernel.close();
        waitFor([&] { return closed.isReady(); });
        throw;
    }
    if (checked(gateway.snapshot()).state == pr::BindingState::Published) {
        CHECK(gateway.retire().hasValue());
        succeeded(gateway.whenUnused());
        CHECK(gateway.release().hasValue());
    }
    const auto closed = kernel.close();
    waitFor([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->hasValue() && closed.tryResult()->value().quiescent && scheduler->close().hasValue());
}

const TeamTextRoleResult& resultFor(const TeamTextResult& result, Role role) { return result.roles.at(static_cast<int>(index(role))); }

void verifyRole(const TeamTextResult& result, Role role, Status status, Error error, const QString& text = {})
{
    const auto& actual = resultFor(result, role);
    CHECK(actual.status == status && actual.error == error && actual.text == text);
}

void beginBoth(ModelGate& model, const Task& parent)
{
    waitFor([&] { return model.bothPending() || parent.isReady(); });
    CHECK(model.bothPending() && !parent.isReady());
}

void parallelProtocol(const QString& directory, const QString& module)
{
    withAgent(directory, module, [&](auto&, auto&, const auto& service, ModelGate& model, auto&, const TeamTextDefinition& definition) {
        const auto scope = identity(definition, "parallel-normal-2601");
        model.admit(scope);
        auto output = std::make_shared<TeamTextResult>();
        auto wrongSkill = definition;
        wrongSkill.summarySkillToken.chop(1);
        wrongSkill.summarySkillToken += definition.summarySkillToken.endsWith('0') ? '1' : '0';
        rejected(start(service, identity(wrongSkill, scope.owner.runId), output), pr::ErrorCode::ConfigConflict);
        CHECK(output->roles.isEmpty() && model.calls == 0 && readReceipt(directory, scope.owner.runId).isEmpty());
        const auto task = start(service, scope, output);
        beginBoth(model, task);
        CHECK(model.calls == 2);
        verifyReceipt(directory, scope, {"started", "started"});
        auto ignored = std::make_shared<TeamTextResult>();
        rejected(start(service, scope, ignored), pr::ErrorCode::ConfigConflict);
        rejected(start(service, identity(definition, scope.owner.runId, "foreign-history"), ignored), pr::ErrorCode::ConfigConflict);
        CHECK(ignored->roles.isEmpty() && model.calls == 2 && model.bothPending());

        model.finish(Role::Summarizer);
        waitFor([&] { return roleStatus(directory, scope, Role::Summarizer) == "completed"; });
        CHECK(!task.isReady() && roleStatus(directory, scope, Role::Reviewer) == "started");
        model.finish(Role::Reviewer);
        succeeded(task);
        CHECK(validTeamTextResult(scope, *output));
        verifyRole(*output, Role::Reviewer, Status::Completed, Error::None, reviewText);
        verifyRole(*output, Role::Summarizer, Status::Completed, Error::None, summaryText);
        verifyReceipt(directory, scope, {"completed", "completed"});

        for (const auto finish : {ModelGate::Finish::ModelFailed, ModelGate::Finish::WrongEcho}) {
            const auto parent = identity(definition, finish == ModelGate::Finish::ModelFailed ? "model-failure-2601" : "bad-echo-2601");
            model.admit(parent);
            auto result = std::make_shared<TeamTextResult>();
            const auto pending = start(service, parent, result);
            beginBoth(model, pending);
            model.finish(Role::Reviewer, finish);
            waitFor([&] { return roleStatus(directory, parent, Role::Reviewer) == "failed"; });
            CHECK(!pending.isReady());
            model.finish(Role::Summarizer);
            succeeded(pending);
            CHECK(validTeamTextResult(parent, *result));
            verifyRole(*result, Role::Reviewer, Status::Failed,
                       finish == ModelGate::Finish::ModelFailed ? Error::ModelFailed : Error::InvalidReply);
            verifyRole(*result, Role::Summarizer, Status::Completed, Error::None, summaryText);
            const auto error = finish == ModelGate::Finish::ModelFailed ? QStringLiteral("model_failed") : QStringLiteral("invalid_reply");
            CHECK(!verifyReceipt(directory, parent, {"failed", "completed"}, {error, "none"}).contains("PRIVATE_MODEL_FAILURE_2601"));
        }
        CHECK(model.calls == 6);
    });
}

void verifyDrain(const QString& directory, const TeamTextIdentity& scope, ModelGate& model, const Task& parent,
                 const Result& output, const std::function<void()>& assertStillDraining = {})
{
    waitFor([&] { return model.cancelled(Role::Reviewer) && model.cancelled(Role::Summarizer); });
    CHECK(!parent.isReady());
    if (assertStillDraining) assertStillDraining();
    model.finish(Role::Reviewer);
    waitFor([&] { return roleStatus(directory, scope, Role::Reviewer) == "cancelled"; });
    CHECK(!parent.isReady() && roleStatus(directory, scope, Role::Summarizer) == "started");
    if (assertStillDraining) assertStillDraining();
    model.finish(Role::Summarizer);
    succeeded(parent);
    CHECK(validTeamTextResult(scope, *output));
    for (auto role : roles) verifyRole(*output, role, Status::Cancelled, Error::None);
    verifyReceipt(directory, scope, {"cancelled", "cancelled"});
}

void parentCancel(const QString& directory, const QString& module)
{
    withAgent(directory, module, [&](auto&, auto&, const auto& service, ModelGate& model, auto&, const TeamTextDefinition& definition) {
        const auto scope = identity(definition, "cancel-parent-2601");
        model.admit(scope);
        auto output = std::make_shared<TeamTextResult>();
        pr::CancellationSource preCancelled;
        preCancelled.requestCancel();
        rejected(start(service, scope, output, preCancelled.token()), pr::ErrorCode::OperationCancelled);
        CHECK(output->roles.isEmpty() && model.calls == 0 && readReceipt(directory, scope.owner.runId).isEmpty());
        pr::CancellationSource cancel;
        const auto pending = start(service, scope, output, cancel.token());
        beginBoth(model, pending);
        cancel.requestCancel();
        verifyDrain(directory, scope, model, pending, output);

        const auto partial = identity(definition, "cancel-after-one-completion-2601");
        model.admit(partial);
        pr::CancellationSource cancelSecond;
        output = std::make_shared<TeamTextResult>();
        const auto next = start(service, partial, output, cancelSecond.token());
        beginBoth(model, next);
        model.finish(Role::Summarizer);
        waitFor([&] { return roleStatus(directory, partial, Role::Summarizer) == "completed"; });
        cancelSecond.requestCancel();
        waitFor([&] { return model.cancelled(Role::Reviewer); });
        CHECK(!next.isReady());
        model.finish(Role::Reviewer);
        succeeded(next);
        CHECK(validTeamTextResult(partial, *output) && model.calls == 4);
        verifyRole(*output, Role::Reviewer, Status::Cancelled, Error::None);
        verifyRole(*output, Role::Summarizer, Status::Completed, Error::None, summaryText);
        verifyReceipt(directory, partial, {"cancelled", "completed"});
    });
}

void retirement(const QString& directory, const QString& module, bool stopAgent)
{
    withAgent(directory, module, [&](auto& instance, auto& services, const auto& service, ModelGate& model, auto& gateway,
                                     const TeamTextDefinition& definition) {
        const auto scope = identity(definition, "retire-2601");
        model.admit(scope);
        auto output = std::make_shared<TeamTextResult>();
        const auto pending = start(service, scope, output);
        beginBoth(model, pending);
        if (stopAgent) {
            const auto stopped = instance.stop();
            verifyDrain(directory, scope, model, pending, output, [&] { CHECK(!stopped.isReady()); });
            waitFor([&] { return stopped.isReady(); });
            CHECK(stopped.tryResult()->hasValue() && stopped.tryResult()->value().quiescent);
        } else {
            CHECK(gateway.retire().hasValue());
            const auto drained = gateway.whenUnused();
            verifyDrain(directory, scope, model, pending, output, [&] { CHECK(!drained.isReady()); });
            succeeded(drained);
            CHECK(gateway.release().hasValue());
        }
        rejected(start(service, identity(definition, "new-after-retirement"), std::make_shared<TeamTextResult>()));
        CHECK(model.calls == 2);
        if (stopAgent) return;

        const auto retiredReceipt = verifyReceipt(directory, scope, {"cancelled", "cancelled"});
        waitFor([&] { return !services.template find<TeamTextPort>({teamTextKey}).hasValue(); });
        auto replacement = std::make_shared<ModelGate>();
        auto replacementGateway = checked(services.template stage<TeamTextModelPort>({teamTextModelKey}, replacement));
        CHECK(replacementGateway.publish().hasValue());
        waitFor([&] { return services.template find<TeamTextPort>({teamTextKey}).hasValue(); });
        try {
            const auto remounted = checked(services.template find<TeamTextPort>({teamTextKey}));
            auto ignored = std::make_shared<TeamTextResult>();
            rejected(start(remounted, scope, ignored), pr::ErrorCode::ConfigConflict);
            CHECK(ignored->roles.isEmpty() && replacement->calls == 0 && readReceipt(directory, scope.owner.runId) == retiredReceipt);

            const auto fresh = identity(definition, "new-provider-generation-2601");
            replacement->admit(fresh);
            auto result = std::make_shared<TeamTextResult>();
            const auto freshRun = start(remounted, fresh, result);
            beginBoth(*replacement, freshRun);
            const auto whileRunning = verifyReceipt(directory, fresh, {"started", "started"});
            CHECK(savedGeneration(whileRunning) != savedGeneration(retiredReceipt));
            for (auto role : roles) replacement->finish(role);
            succeeded(freshRun);
            CHECK(validTeamTextResult(fresh, *result) && replacement->calls == 2 && model.calls == 2);
            CHECK(savedGeneration(verifyReceipt(directory, fresh, {"completed", "completed"})) == savedGeneration(whileRunning));
            CHECK(readReceipt(directory, scope.owner.runId) == retiredReceipt);
        } catch (...) {
            replacement->discardPending();
            throw;
        }
        CHECK(replacementGateway.retire().hasValue());
        succeeded(replacementGateway.whenUnused());
        CHECK(replacementGateway.release().hasValue());
    });
}

void coldStorage(const QString& directory, const QString& module)
{
    QByteArray original;
    withAgent(directory, module, [&](auto&, auto&, const auto& service, ModelGate& model, auto&, const TeamTextDefinition& definition) {
        const auto scope = identity(definition, "cold-2601");
        model.admit(scope);
        const auto run = start(service, scope, std::make_shared<TeamTextResult>());
        beginBoth(model, run);
        for (auto role : roles) model.finish(role);
        succeeded(run);
        original = verifyReceipt(directory, scope, {"completed", "completed"});
    });

    withAgent(directory, module, [&](auto&, auto&, const auto& service, ModelGate& model, auto&, const TeamTextDefinition& definition) {
        const auto scope = identity(definition, "cold-2601");
        auto output = std::make_shared<TeamTextResult>();
        rejected(start(service, identity(definition, scope.owner.runId, "foreign-history"), output), pr::ErrorCode::ConfigConflict);
        rejected(start(service, scope, output), pr::ErrorCode::ConfigConflict);
        CHECK(output->roles.isEmpty() && readReceipt(directory, scope.owner.runId) == original && model.calls == 0);

        const auto file = receiptPath(directory, scope.owner.runId);
        QFile bad(file);
        CHECK(bad.open(QIODevice::WriteOnly | QIODevice::Truncate) && bad.write("{") == 1);
        bad.close();
        rejected(start(service, scope, output), pr::ErrorCode::ConfigIo);
        CHECK(readReceipt(directory, scope.owner.runId) == "{" && model.calls == 0);
        CHECK(QFile::remove(file));
        rejected(start(service, scope, output), pr::ErrorCode::ConfigIo);
        CHECK(!QFileInfo::exists(file) && model.calls == 0);

        const auto legacy = identity(definition, "legacy-reviewer-2601");
        const auto legacyBytes = seedLegacyReceipt(directory, legacy.owner.runId);
        rejected(start(service, legacy, output), pr::ErrorCode::ConfigConflict);
        CHECK(readReceipt(directory, legacy.owner.runId) == legacyBytes && model.calls == 0);

        const auto v2Completed = identity(definition, "v2-team-completed-2601");
        const auto v2CompletedBytes = seedTeamV2(directory, v2Completed, {"completed", "completed"});
        rejected(start(service, v2Completed, output), pr::ErrorCode::ConfigConflict);
        CHECK(readReceipt(directory, v2Completed.owner.runId) == v2CompletedBytes && model.calls == 0);

        const auto v2Partial = identity(definition, "v2-team-partial-2601");
        const auto v2PartialBytes = seedTeamV2(directory, v2Partial, {"started", "completed"});
        rejected(start(service, identity(definition, v2Partial.owner.runId, "foreign-history"), output), pr::ErrorCode::ConfigConflict);
        CHECK(readReceipt(directory, v2Partial.owner.runId) == v2PartialBytes && model.calls == 0);
        rejected(start(service, v2Partial, output), pr::ErrorCode::ConfigConflict);
        const auto v2Recovered = verifyReceipt(directory, v2Partial, {"interrupted", "completed"}, {}, 2);
        rejected(start(service, v2Partial, output), pr::ErrorCode::ConfigConflict);
        CHECK(readReceipt(directory, v2Partial.owner.runId) == v2Recovered && model.calls == 0);
    });
}

void exitWithPartialReceipt(const QString& directory, const QString& module)
{
    withAgent(directory, module, [&](auto&, auto&, const auto& service, ModelGate& model, auto&, const TeamTextDefinition& definition) {
        const auto scope = identity(definition, "crash-2601");
        model.admit(scope);
        const auto pending = start(service, scope, std::make_shared<TeamTextResult>());
        beginBoth(model, pending);
        model.finish(Role::Summarizer);
        waitFor([&] { return roleStatus(directory, scope, Role::Summarizer) == "completed"; });
        CHECK(!pending.isReady());
        verifyReceipt(directory, scope, {"started", "completed"});
        std::_Exit(crashStatus);
    });
}

void crashRecovery(const QString& directory, const QString& module)
{
    QProcess child;
    QStringList arguments{"exit-partial-receipt", directory};
    if (!module.isEmpty()) arguments.append(module);
    child.start(QCoreApplication::applicationFilePath(), arguments);
    CHECK(child.waitForStarted(5000) && child.waitForFinished(15000));
    if (child.exitStatus() != QProcess::NormalExit || child.exitCode() != crashStatus)
        throw std::runtime_error("Partial-receipt process did not reach interruption: " + child.readAllStandardError().toStdString());
    withAgent(directory, module, [&](auto&, auto&, const auto& service, ModelGate& model, auto&, const TeamTextDefinition& definition) {
        const auto scope = identity(definition, "crash-2601");
        const auto original = verifyReceipt(directory, scope, {"started", "completed"});
        auto output = std::make_shared<TeamTextResult>();
        rejected(start(service, identity(definition, scope.owner.runId, "foreign-history"), output), pr::ErrorCode::ConfigConflict);
        CHECK(readReceipt(directory, scope.owner.runId) == original && model.calls == 0);
        rejected(start(service, scope, output), pr::ErrorCode::ConfigConflict);
        CHECK(output->roles.isEmpty() && model.calls == 0);
        const auto recovered = verifyReceipt(directory, scope, {"interrupted", "completed"});
        CHECK(savedGeneration(recovered) == savedGeneration(original));
        rejected(start(service, scope, output), pr::ErrorCode::ConfigConflict);
        CHECK(model.calls == 0 && readReceipt(directory, scope.owner.runId) == recovered);
    });
}

#ifndef LOOM_AI_TEST_INSTALLED_TEAM
void nativeWorkerDrain()
{
    using namespace std::chrono_literals;
    struct ExitPoint {
        std::promise<void> callEntered, releaseCall, exitEntered, releaseExit;
        std::shared_future<void> callGate = releaseCall.get_future().share();
        std::shared_future<void> exitGate = releaseExit.get_future().share();
        HANDLE thread = nullptr;
        DWORD threadId = 0;
        ~ExitPoint() { if (thread) CloseHandle(thread); }
    };
    struct ExitProbe {
        ExitPoint& point;
        ~ExitProbe()
        {
            point.exitEntered.set_value();
            point.exitGate.wait();
        }
    };
    const auto token = skillPresetId("loom.summary", "1.0.0", QString(64, 'a'), "Summarize the approved text.");
    for (auto heldRole : roles) {
        const auto scope = identity({QLatin1String(teamTextDefinitionId), "Native drain fixture", token},
                                    "native-worker-drain-2601-" + teamTextRoleId(heldRole));
        const auto assignments = loom_ai::team_text::makeAssignments(scope, QUuid::createUuid().toString(QUuid::WithoutBraces));
        std::array<ExitPoint, 2> exits;
        auto& held = exits.at(index(heldRole));
        auto& released = exits.at(1 - index(heldRole));
        auto heldStarted = held.callEntered.get_future();
        auto releasedStarted = released.callEntered.get_future();
        auto heldAtExit = held.exitEntered.get_future();
        const loom_ai::team_text::Hooks hooks{
            [] { return false; },
            [&](const loom_ai::team_text::Assignment& assignment) {
                CHECK(loom_ai::team_text::sameAssignment(assignment, assignments.at(index(assignment.child.role))));
            },
            [&](const TeamTextChild& child) {
                auto& exitPoint = exits.at(index(child.role));
                thread_local ExitProbe probe{exitPoint};
                exitPoint.threadId = GetCurrentThreadId();
                CHECK(DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &exitPoint.thread,
                                      SYNCHRONIZE, FALSE, 0));
                exitPoint.callEntered.set_value();
                exitPoint.callGate.wait();
                return TeamTextRoleResult{child, Status::Completed, Error::None,
                                          child.role == Role::Reviewer ? reviewText : summaryText};
            },
            [&](const loom_ai::team_text::Assignment& assignment, const TeamTextRoleResult& result) {
                CHECK(loom_ai::team_text::sameAssignment(assignment, assignments.at(index(result.child.role))));
                CHECK(sameTeamTextChild(assignment.child, result.child));
            },
        };
        auto parent = std::async(std::launch::async, [&] { return loom_ai::team_text::run(scope, assignments, hooks); });
        const bool heldRunning = heldStarted.wait_for(4s) == std::future_status::ready;
        const bool siblingRunning = releasedStarted.wait_for(4s) == std::future_status::ready;
        const bool waitingForBoth = parent.wait_for(20ms) == std::future_status::timeout;
        // Windows may serialize TLS teardown. Confirm each role independently
        // while its sibling has already exited at the OS handle boundary.
        released.releaseExit.set_value();
        released.releaseCall.set_value();
        const bool siblingExited = siblingRunning && WaitForSingleObject(released.thread, 4000) == WAIT_OBJECT_0;
        held.releaseCall.set_value();
        const bool heldExiting = heldAtExit.wait_for(4s) == std::future_status::ready;
        const bool heldAlive = heldRunning && WaitForSingleObject(held.thread, 0) == WAIT_TIMEOUT;
        const bool waitingForHeld = parent.wait_for(20ms) == std::future_status::timeout;
        held.releaseExit.set_value();
        const auto result = parent.get();

        CHECK(heldRunning && siblingRunning && held.threadId != released.threadId && waitingForBoth);
        CHECK(siblingExited && heldExiting && heldAlive && waitingForHeld);
        CHECK(WaitForSingleObject(held.thread, 0) == WAIT_OBJECT_0 && validTeamTextResult(scope, result));
        verifyRole(result, Role::Reviewer, Status::Completed, Error::None, reviewText);
        verifyRole(result, Role::Summarizer, Status::Completed, Error::None, summaryText);
    }
}
#endif

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    try {
        const auto arguments = application.arguments();
        const auto mode = arguments.value(1);
        if (mode == "exit-partial-receipt") {
            exitWithPartialReceipt(arguments.at(2), arguments.value(3));
            return 1;
        }
#ifndef LOOM_AI_TEST_INSTALLED_TEAM
        if (mode == "native-worker-drain") {
            nativeWorkerDrain();
            return 0;
        }
#endif
        const auto module = arguments.value(2);
        QTemporaryDir directory;
        CHECK(directory.isValid());
        if (mode == "parallel") parallelProtocol(directory.path(), module);
        else if (mode == "parent-cancel") parentCancel(directory.path(), module);
        else if (mode == "gateway-retirement") retirement(directory.path(), module, false);
        else if (mode == "agent-retirement") retirement(directory.path(), module, true);
        else if (mode == "cold-storage") coldStorage(directory.path(), module);
        else if (mode == "process-crash") crashRecovery(directory.path(), module);
        else throw std::runtime_error("Unknown team fixture mode: " + mode.toStdString());
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
