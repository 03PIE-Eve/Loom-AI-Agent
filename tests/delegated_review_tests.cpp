#include "delegated_review.hpp"
#include "delegated_review_receipt.hpp"
#include "service.hpp"
#include "skills_catalog.hpp"
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/delegated_review.hpp>
#include <loom_ai/preset_policies.hpp>
#include <loom_ai/skills.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <cstdlib>
#include <future>
#include <optional>

namespace pr = plugin_runtime;
namespace dg = loom_ai::delegation;
using namespace loom_ai::ports;
using namespace std::chrono_literals;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

namespace {
constexpr int exitAtGateway = 81;
const auto interruptedParent = QStringLiteral("admitted-before-process-exit");
const auto interruptedSummary = QStringLiteral("summary-before-process-exit");

template<class F> void wait(F ready)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!ready() && elapsed.elapsed() < 3500) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    CHECK(ready());
}

class OtherPorts final : public ModelPort, public HarnessPort {
public:
    mutable int calls = 0;
    Task generate(ModelStep, Delta, std::shared_ptr<ModelReply>) override { ++calls; return pr::completedTask(); }
    QVector<ToolDescription> tools() const override { ++calls; return {}; }
    Task execute(const RunInput&, ToolAction, Update, std::shared_ptr<ToolReply>) override { ++calls; return pr::completedTask(); }
    bool answer(const QString&, const QString&, bool) override { ++calls; return false; }
};

class ReviewGateway final : public DelegatedReviewPort {
public:
    int calls = 0;
    bool exitOnReview = false;
    pr::Promise<void> gate;
    Delta stream;
    pr::CancellationToken cancel;
    QString lastParent;
    std::shared_ptr<AgentReply> heldOutput;
    Task review(QString parent, QString child, pr::CancellationToken token, Delta delta,
                std::shared_ptr<AgentReply> output) override
    {
        ++calls;
        lastParent = parent;
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(child == delegatedReviewChildId(parent));
        if (exitOnReview) {
            CHECK(parent == interruptedParent);
            std::_Exit(exitAtGateway);
        }
        if (parent == "denied")
            return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict, "Parent scope denied"));
        if (parent == "retire" || parent == "provider-loss" || parent == "held-parent") {
            gate = {};
            stream = std::move(delta);
            cancel = std::move(token);
            heldOutput = std::move(output);
            stream("part");
            return gate.task();
        }
        delta("reviewed");
        output->text = "reviewed";
        if (parent == "fabricated-citation") output->references.append("M");
        return pr::completedTask();
    }
};

template<class Provider> void withdraw(Provider& provider)
{
    CHECK(provider.retire().hasValue());
    const auto drained = provider.whenUnused();
    wait([&] { return drained.isReady(); });
    CHECK(drained.tryResult()->hasValue() && provider.release().hasValue());
}

template<class Checks> void withMountedAgent(const QString& directory, Checks checks)
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto services = kernel.services();
    auto others = std::make_shared<OtherPorts>();
    auto model = services.stage<ModelPort>({modelKey}, others).value();
    auto harness = services.stage<HarnessPort>({harnessKey}, others).value();
    CHECK(model.publish().hasValue() && harness.publish().hasValue());
    const auto config = QJsonDocument(QJsonObject{{"workflowDir", directory}}).toJson(QJsonDocument::Compact);
    auto instance = kernel.mount(kernel.registerPlugin("delegation-test", activateAgent).value(), config.toStdString()).value();
    wait([&] { return services.find<AgentPresetPort>({agentPresetsKey}).hasValue(); });
    const auto presets = services.find<AgentPresetPort>({agentPresetsKey}).value();
    checks(services, instance, presets);
    CHECK(others->calls == 0);
    withdraw(model);
    withdraw(harness);
    auto closed = kernel.close();
    wait([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->value().quiescent && scheduler->close().hasValue());
}

struct ReviewTrace {
    QVector<PublicUpdate> events;
    QString text;
    std::shared_ptr<AgentReply> reply = std::make_shared<AgentReply>();
};

Task beginPreset(const pr::ServiceRef<AgentPresetPort>& presets, const QString& parent, const QString& preset,
                 const std::shared_ptr<ReviewTrace>& trace, pr::CancellationToken token = {}, QStringList materials = {})
{
    return presets.invoke([parent, preset, trace, token, materials = std::move(materials)](AgentPresetPort& port) {
        return port.start({{parent, "private user text", materials, {}, token}, preset},
            [trace](const QString& part) { trace->text += part; },
            [trace](const PublicUpdate& event) { trace->events.append(event); }, trace->reply);
    });
}

Task beginReview(const pr::ServiceRef<AgentPresetPort>& presets, const QString& parent,
                 const std::shared_ptr<ReviewTrace>& trace, pr::CancellationToken token = {})
{
    return beginPreset(presets, parent, "delegated-review", trace, std::move(token));
}

void rejectedReview(const Task& task, const ReviewTrace& trace, pr::ErrorCode code)
{
    wait([&] { return task.isReady(); });
    CHECK(!task.tryResult()->hasValue() && task.tryResult()->error().code == code);
    CHECK(trace.reply->text.isEmpty());
    for (const auto& event : trace.events) CHECK(event.kind != "delegation_completed");
}

void verifyNoChildActivity(const ReviewTrace& trace)
{
    CHECK(trace.text.isEmpty());
    for (const auto& event : trace.events) CHECK(event.kind != "delegation_started" && event.kind != "delegation_completed");
}

std::optional<dg::ReceiptStatus> savedStatus(const QString& directory, const QString& parent)
{
    return dg::ReviewReceipt::inspect(directory, parent, delegatedReviewChildId(parent));
}

template<class Operation> void receiptError(dg::ReceiptErrorCode expected, Operation operation)
{
    try { operation(); }
    catch (const dg::ReceiptError& error) {
        CHECK(error.code == expected);
        return;
    }
    throw std::runtime_error("Expected delegated receipt to fail closed");
}

void receiptFailures(const QString& directory)
{
    const auto parent = QStringLiteral("accepted-without-dispatch");
    const auto child = delegatedReviewChildId(parent);
    receiptError(dg::ReceiptErrorCode::Invalid, [&] { dg::ReviewReceipt invalid(directory, parent, "foreign-child"); });
    CHECK(!savedStatus(directory, parent));
    {
        dg::ReviewReceipt accepted(directory, parent, child);
        receiptError(dg::ReceiptErrorCode::Busy, [&] { savedStatus(directory, parent); });
    }
    CHECK(savedStatus(directory, parent) == dg::ReceiptStatus::Interrupted);
    receiptError(dg::ReceiptErrorCode::Duplicate, [&] { dg::ReviewReceipt duplicate(directory, parent, child); });

    const auto digest = QCryptographicHash::hash(QByteArrayLiteral("loom.ai.delegated-review-receipt/v1/") + parent.toUtf8(),
                                                 QCryptographicHash::Sha256).toHex();
    QFile torn(QDir(directory).filePath(QStringLiteral("delegations/%1/receipt.json").arg(QString::fromLatin1(digest))));
    CHECK(torn.open(QIODevice::WriteOnly | QIODevice::Truncate) && torn.write("{") == 1);
    torn.close();
    receiptError(dg::ReceiptErrorCode::Storage, [&] { savedStatus(directory, parent); });
    receiptError(dg::ReceiptErrorCode::Storage, [&] { dg::ReviewReceipt duplicate(directory, parent, child); });
    CHECK(torn.remove());
    receiptError(dg::ReceiptErrorCode::Storage, [&] { dg::ReviewReceipt duplicate(directory, parent, child); });
}

bool reviewOffered(const pr::ServiceRef<AgentPresetPort>& presets)
{
    bool listed = false;
    CHECK(presets.withService([&](AgentPresetPort& port) {
        for (const auto& preset : port.presets()) {
            if (preset.id == "delegated-review") {
                CHECK(preset.label == QStringLiteral("委派文字审阅"));
                listed = true;
            }
        }
    }).hasValue());
    return listed;
}

template<class Services, class Instance>
void mountedServiceChecks(const QString& directory, Services& services, Instance& instance, const pr::ServiceRef<AgentPresetPort>& presets)
{
    const auto policies = services.template find<AgentPresetPoliciesPort>({agentPresetPoliciesKey}).value();
    auto offered = [&] {
        CHECK(policies.withService([&](AgentPresetPoliciesPort& port) {
            for (const auto& policy : port.policies())
                if (policy.id == "delegated-review") CHECK(!policy.acceptsMaterials);
        }).hasValue());
        return reviewOffered(presets);
    };
    QVector<PublicUpdate> events;
    QString text;
    std::shared_ptr<AgentReply> reply;
    pr::CancellationSource caller;
    auto run = [&](QString id, QStringList materials = {}) {
        events.clear(); text.clear(); reply = std::make_shared<AgentReply>();
        return presets.invoke([&, id, materials](AgentPresetPort& p) {
            return p.start({{id, "private user text", materials, {}, caller.token()}, "delegated-review"},
                [&](const QString& part) { text += part; },
                [&, id](const PublicUpdate& event) {
                    events.append(event);
                    if (id == "cancel-before-dispatch" && event.kind == "delegation_started") caller.requestCancel();
                }, reply);
        });
    };
    auto verifyFailure = [&](Task task, pr::ErrorCode code) {
        wait([&] { return task.isReady(); });
        CHECK(!task.tryResult()->hasValue() && task.tryResult()->error().code == code);
        CHECK(reply->text.isEmpty());
        for (const auto& event : events) CHECK(event.kind != "delegation_completed");
    };
    CHECK(!offered());
    verifyFailure(run("missing"), pr::ErrorCode::DependencyMissing);
    auto reviewer = std::make_shared<ReviewGateway>();
    auto registered = services.template stage<DelegatedReviewPort>({delegatedReviewKey}, reviewer).value();
    CHECK(registered.publish().hasValue());
    wait(offered);
    verifyFailure(run("attachment", {"M"}), pr::ErrorCode::InvalidArgument);
    CHECK(events.isEmpty() && reviewer->calls == 0 && !savedStatus(directory, "attachment"));
    verifyFailure(run("cancel-before-dispatch"), pr::ErrorCode::OperationCancelled);
    CHECK(events.size() == 2 && reviewer->calls == 0 && savedStatus(directory, "cancel-before-dispatch") == dg::ReceiptStatus::Cancelled);
    verifyFailure(run("already-cancelled"), pr::ErrorCode::OperationCancelled);
    CHECK(events.isEmpty() && reviewer->calls == 0 && !savedStatus(directory, "already-cancelled"));
    caller = {};
    verifyFailure(run("denied"), pr::ErrorCode::ConfigConflict);
    CHECK(events.size() == 2 && reviewer->calls == 1 && text.isEmpty() && savedStatus(directory, "denied") == dg::ReceiptStatus::Failed);
    verifyFailure(run("fabricated-citation"), pr::ErrorCode::AbiProtocol);
    CHECK(savedStatus(directory, "fabricated-citation") == dg::ReceiptStatus::Failed);
    auto success = run("parent-一");
    wait([&] { return success.isReady(); });
    CHECK(success.tryResult()->hasValue() && reply->text == "reviewed" && reply->references.isEmpty() && text == "reviewed");
    CHECK(reviewer->calls == 3 && events.size() == 3);
    const auto child = delegatedReviewChildId("parent-一");
    CHECK(events[0].kind == "agent_preset" && events[0].text == "delegated-review");
    CHECK(events[1].id == "delegation.started" && events[1].kind == "delegation_started" && events[1].text == child);
    CHECK(events[2].id == "delegation.completed" && events[2].kind == "delegation_completed" && events[2].text == child);
    CHECK(savedStatus(directory, "parent-一") == dg::ReceiptStatus::Completed);

    auto repeated = std::make_shared<ReviewTrace>();
    rejectedReview(beginReview(presets, "parent-一", repeated), *repeated, pr::ErrorCode::ConfigConflict);
    CHECK(reviewer->calls == 3);
    verifyNoChildActivity(*repeated);

    auto held = std::make_shared<ReviewTrace>();
    pr::CancellationSource heldParent;
    const auto waiting = beginReview(presets, "held-parent", held, heldParent.token());
    wait([&] { return reviewer->lastParent == "held-parent"; });
    CHECK(held->text == "part" && reviewer->calls == 4 && !waiting.isReady());
    auto duplicate = std::make_shared<ReviewTrace>();
    rejectedReview(beginReview(presets, "held-parent", duplicate), *duplicate, pr::ErrorCode::ConfigConflict);
    CHECK(reviewer->calls == 4);
    verifyNoChildActivity(*duplicate);
    heldParent.requestCancel();
    wait([&] { return reviewer->cancel.isCancellationRequested(); });
    auto independent = std::make_shared<ReviewTrace>();
    const auto parallel = beginReview(presets, "independent-parent", independent);
    wait([&] { return parallel.isReady(); });
    CHECK(parallel.tryResult()->hasValue() && independent->reply->text == "reviewed" && reviewer->calls == 5);
    CHECK(savedStatus(directory, "independent-parent") == dg::ReceiptStatus::Completed);
    reviewer->stream("late");
    reviewer->stream = {};
    reviewer->heldOutput->text = "late private result";
    reviewer->heldOutput.reset();
    CHECK(held->text == "part" && !waiting.isReady());
    receiptError(dg::ReceiptErrorCode::Busy, [&] { savedStatus(directory, "held-parent"); });
    reviewer->gate.resolve();
    rejectedReview(waiting, *held, pr::ErrorCode::OperationCancelled);
    CHECK(savedStatus(directory, "held-parent") == dg::ReceiptStatus::Cancelled);

    auto lost = run("provider-loss");
    wait([&] { return reviewer->lastParent == "provider-loss"; });
    CHECK(registered.retire().hasValue());
    wait([&] { return reviewer->cancel.isCancellationRequested(); });
    reviewer->stream("late"); reviewer->stream = {};
    CHECK(text == "part" && !lost.isReady());
    reviewer->gate.resolve();
    verifyFailure(lost, pr::ErrorCode::OperationCancelled);
    CHECK(savedStatus(directory, "provider-loss") == dg::ReceiptStatus::Cancelled);
    CHECK(registered.release().hasValue() && !offered());
    auto replacement = services.template stage<DelegatedReviewPort>({delegatedReviewKey}, reviewer).value();
    CHECK(replacement.publish().hasValue());
    wait(offered);
    auto interrupted = run("retire");
    wait([&] { return reviewer->lastParent == "retire"; });
    auto shutdown = instance.stop();
    wait([&] { return reviewer->cancel.isCancellationRequested(); });
    reviewer->stream("late"); reviewer->stream = {};
    CHECK(!shutdown.isReady() && !interrupted.isReady() && text == "part");
    reviewer->gate.resolve();
    verifyFailure(interrupted, pr::ErrorCode::OperationCancelled);
    wait([&] { return shutdown.isReady(); });
    CHECK(shutdown.tryResult()->value().quiescent && reviewer->calls == 7);
    CHECK(savedStatus(directory, "retire") == dg::ReceiptStatus::Cancelled);
    CHECK(replacement.retire().hasValue() && replacement.release().hasValue());

    QDirIterator receipts(QDir(directory).filePath("delegations"), {"receipt.json"}, QDir::Files, QDirIterator::Subdirectories);
    int receiptCount = 0;
    while (receipts.hasNext()) {
        QFile receipt(receipts.next());
        CHECK(receipt.open(QIODevice::ReadOnly));
        const auto wire = receipt.readAll();
        CHECK(!wire.contains("private user text") && !wire.contains("reviewed") && !wire.contains("late private result") &&
              !wire.contains("Parent scope denied"));
        ++receiptCount;
    }
    CHECK(receiptCount == 8);
}

void mountedService(const QString& directory)
{
    withMountedAgent(directory, [&](auto& services, auto& instance, const auto& presets) {
        mountedServiceChecks(directory, services, instance, presets);
    });
}

void exitDuringReview(const QString& directory)
{
    withMountedAgent(directory, [&](auto& services, auto&, const auto& presets) {
        auto reviewer = std::make_shared<ReviewGateway>();
        reviewer->exitOnReview = true;
        auto registered = services.template stage<DelegatedReviewPort>({delegatedReviewKey}, reviewer).value();
        CHECK(registered.publish().hasValue());
        wait([&] { return reviewOffered(presets); });
        const auto interrupted = beginReview(presets, interruptedParent, std::make_shared<ReviewTrace>());
        wait([&] { return interrupted.isReady(); });
        throw std::runtime_error("Expected process exit while Agent gateway was active");
    });
}

void runUntilGatewayExit(const QString& directory, const QString& mode)
{
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), {mode, directory});
    CHECK(child.waitForStarted(5000));
    CHECK(child.waitForFinished(15000));
    if (child.exitStatus() != QProcess::NormalExit || child.exitCode() != exitAtGateway)
        throw std::runtime_error("Unexpected child outcome: " + child.readAllStandardError().toStdString());
}

void restartDuringReview(const QString& directory)
{
    runUntilGatewayExit(directory, "--exit-during-review");
    withMountedAgent(directory, [&](auto& services, auto&, const auto& presets) {
        auto reviewer = std::make_shared<ReviewGateway>();
        auto registered = services.template stage<DelegatedReviewPort>({delegatedReviewKey}, reviewer).value();
        CHECK(registered.publish().hasValue());
        wait([&] { return reviewOffered(presets); });
        auto retry = std::make_shared<ReviewTrace>();
        rejectedReview(beginReview(presets, interruptedParent, retry), *retry, pr::ErrorCode::ConfigConflict);
        CHECK(reviewer->calls == 0 && savedStatus(directory, interruptedParent) == dg::ReceiptStatus::Interrupted);
        verifyNoChildActivity(*retry);
        auto explicitRetry = std::make_shared<ReviewTrace>();
        const auto task = beginReview(presets, "fresh-parent-after-restart", explicitRetry);
        wait([&] { return task.isReady(); });
        CHECK(task.tryResult()->hasValue() && explicitRetry->reply->text == "reviewed" && reviewer->calls == 1);
        CHECK(savedStatus(directory, "fresh-parent-after-restart") == dg::ReceiptStatus::Completed);
        withdraw(registered);
    });
}

struct SummarySkill {
    QString preset, instructions;
};

SummarySkill builtinSummary()
{
    const auto catalog = loom_ai::skills::loadCatalog({});
    CHECK(catalog.diagnostics.empty() && catalog.entries.size() == 1);
    const auto& summary = catalog.entries.front().advertised;
    CHECK(summary.id == "loom.summary" && summary.version == "1.0.0");
    const auto instructions = QString::fromStdString(summary.instructions);
    return {skillPresetId(QString::fromStdString(summary.id), QString::fromStdString(summary.version),
                         QString::fromStdString(summary.activationHex), instructions), instructions};
}

bool summaryOffered(const pr::ServiceRef<AgentPresetPort>& presets, const QString& expected)
{
    bool found = false;
    CHECK(presets.withService([&](AgentPresetPort& port) {
        for (const auto& item : port.presets()) {
            if (item.id == expected) {
                CHECK(item.label == QStringLiteral("结构化摘要 (1.0.0)"));
                found = true;
            }
        }
    }).hasValue());
    return found;
}

class SummaryGateway final : public SkillModelPort {
public:
    explicit SummaryGateway(SummarySkill frozen) : skill(std::move(frozen)) {}

    SummarySkill skill;
    QStringList parents;
    bool exitOnSummary = false;
    pr::Promise<void> gate;
    pr::CancellationToken stopped;
    Delta stream;
    std::shared_ptr<AgentReply> heldOutput;

    Task generateWithSkill(QString run, QString preset, QString instructions, pr::CancellationToken token,
                           Delta delta, std::shared_ptr<AgentReply> reply) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(preset == skill.preset && instructions == skill.instructions && matchesSkillInstructions(preset, instructions));
        CHECK(!instructions.contains("private user text"));
        parents.append(run);
        if (exitOnSummary) {
            CHECK(run == interruptedSummary);
            std::_Exit(exitAtGateway);
        }
        if (run == "held-summary") {
            stopped = std::move(token);
            stream = std::move(delta);
            heldOutput = std::move(reply);
            stream("summary start");
            return gate.task();
        }
        if (run == "denied-summary")
            return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict, "Summary was not authorized"));
        reply->text = "a structured summary";
        delta(reply->text);
        return pr::completedTask();
    }
};

std::optional<dg::ReceiptStatus> savedSummary(const QString& directory, const QString& parent, const SummarySkill& skill)
{
    const auto child = dg::childIdForRole(parent, dg::Role::Summarizer, skill.preset);
    CHECK(!child.isEmpty() && child != delegatedReviewChildId(parent));
    return dg::ReviewReceipt::inspect(directory, parent, child, dg::Role::Summarizer, skill.preset);
}

void verifySummaryActivation(const ReviewTrace& trace, const SummarySkill& skill)
{
    CHECK(trace.events.size() == 2);
    CHECK(trace.events[0].id == "agent.preset" && trace.events[0].kind == "agent_preset" && trace.events[0].text == skill.preset);
    CHECK(trace.events[1].id == "skill.activated" && trace.events[1].kind == "skill_activated" && trace.events[1].text == skill.preset);
}

QString receiptFile(const QString& directory, const QString& parent)
{
    const auto digest = QCryptographicHash::hash(QByteArrayLiteral("loom.ai.delegated-review-receipt/v1/") + parent.toUtf8(),
                                                 QCryptographicHash::Sha256).toHex();
    return QDir(directory).filePath(QStringLiteral("delegations/%1/receipt.json").arg(QString::fromLatin1(digest)));
}

QByteArray readReceiptFile(const QString& path)
{
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

QByteArray seedLegacyReview(const QString& directory, const QString& parent)
{
    const auto path = receiptFile(directory, parent);
    const QFileInfo fileInfo(path);
    CHECK(QDir().mkpath(fileInfo.absolutePath()));
    // Captured from the completed synthetic parent in the B-08.1 Agent 0.14.0 installed replay.
    const QByteArray bytes = QByteArrayLiteral(
        R"({"child":"31ef3dbbee6d63b94e95abcb4a796f1a0c6b85bdbfb69992a8a35f396f982e08","format":1,)"
        R"("parent":"b9225e8593c8197b60aa2bc41a14fdd675f80ff7cd12bfccc53763662d325040","role":"reviewer",)"
        R"("sha256":"65dbf83dfc3b84ec55e43fa7e88e709c2ae77dfced59f16e6ccfc043307284f3","status":"completed"})");
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
    return bytes;
}

void summaryControl(const QString& directory)
{
    const auto skill = builtinSummary();
    const auto legacy = QStringLiteral("8bb622ce-4716-4aa9-9da0-71f990074f9a");
    const auto legacyWire = seedLegacyReview(directory, legacy);
    withMountedAgent(directory, [&](auto& services, auto&, const auto& presets) {
        auto gateway = std::make_shared<SummaryGateway>(skill);
        auto reviews = std::make_shared<ReviewGateway>();
        auto skillPort = services.template stage<SkillModelPort>({skillModelKey}, gateway).value();
        auto reviewPort = services.template stage<DelegatedReviewPort>({delegatedReviewKey}, reviews).value();
        CHECK(skillPort.publish().hasValue() && reviewPort.publish().hasValue());
        wait([&] { return summaryOffered(presets, skill.preset) && reviewOffered(presets); });

        auto trace = std::make_shared<ReviewTrace>();
        rejectedReview(beginPreset(presets, "summary-attachment", skill.preset, trace, {}, {"M"}), *trace, pr::ErrorCode::InvalidArgument);
        CHECK(!savedSummary(directory, "summary-attachment", skill) && gateway->parents.isEmpty());
        CHECK(savedStatus(directory, legacy) == dg::ReceiptStatus::Completed);
        receiptError(dg::ReceiptErrorCode::Duplicate, [&] { savedSummary(directory, legacy, skill); });
        trace = std::make_shared<ReviewTrace>();
        rejectedReview(beginReview(presets, legacy, trace), *trace, pr::ErrorCode::ConfigConflict);
        trace = std::make_shared<ReviewTrace>();
        rejectedReview(beginPreset(presets, legacy, skill.preset, trace), *trace, pr::ErrorCode::ConfigConflict);
        CHECK(gateway->parents.isEmpty() && reviews->calls == 0 && readReceiptFile(receiptFile(directory, legacy)) == legacyWire);
        verifyNoChildActivity(*trace);

        pr::CancellationSource cancel;
        auto held = std::make_shared<ReviewTrace>();
        const auto running = beginPreset(presets, "held-summary", skill.preset, held, cancel.token());
        wait([&] { return held->text == "summary start"; });
        verifySummaryActivation(*held, skill);
        CHECK(!running.isReady() && gateway->parents == QStringList{"held-summary"});
        auto duplicate = std::make_shared<ReviewTrace>();
        rejectedReview(beginPreset(presets, "held-summary", skill.preset, duplicate), *duplicate, pr::ErrorCode::ConfigConflict);
        cancel.requestCancel();
        wait([&] { return gateway->stopped.isCancellationRequested(); });
        auto other = std::make_shared<ReviewTrace>();
        const auto independent = beginPreset(presets, "independent-summary", skill.preset, other);
        wait([&] { return independent.isReady(); });
        CHECK(independent.tryResult()->hasValue() && other->text == "a structured summary" &&
              other->reply->text == other->text && other->reply->references.isEmpty());
        verifySummaryActivation(*other, skill);
        CHECK((gateway->parents == QStringList{"held-summary", "independent-summary"}));
        CHECK(savedSummary(directory, "independent-summary", skill) == dg::ReceiptStatus::Completed);
        receiptError(dg::ReceiptErrorCode::Busy, [&] { savedSummary(directory, "held-summary", skill); });
        gateway->stream("late summary");
        gateway->stream = {};
        gateway->heldOutput->text = "late summary";
        gateway->heldOutput.reset();
        CHECK(!running.isReady() && held->text == "summary start");
        gateway->gate.resolve();
        rejectedReview(running, *held, pr::ErrorCode::OperationCancelled);
        CHECK(savedSummary(directory, "held-summary", skill) == dg::ReceiptStatus::Cancelled);

        trace = std::make_shared<ReviewTrace>();
        rejectedReview(beginPreset(presets, "denied-summary", skill.preset, trace), *trace, pr::ErrorCode::ConfigConflict);
        CHECK(savedSummary(directory, "denied-summary", skill) == dg::ReceiptStatus::Failed);
        trace = std::make_shared<ReviewTrace>();
        rejectedReview(beginPreset(presets, "independent-summary", skill.preset, trace), *trace, pr::ErrorCode::ConfigConflict);
        trace = std::make_shared<ReviewTrace>();
        rejectedReview(beginReview(presets, "independent-summary", trace), *trace, pr::ErrorCode::ConfigConflict);
        CHECK(gateway->parents.size() == 3 && reviews->calls == 0);
        verifyNoChildActivity(*trace);
        const auto summaryReceipt = readReceiptFile(receiptFile(directory, "independent-summary"));
        CHECK(QJsonDocument::fromJson(summaryReceipt).object().value("role").toString() == "summarizer");
        CHECK(!summaryReceipt.contains(skill.preset.toUtf8()) && !summaryReceipt.contains(skill.instructions.toUtf8()) &&
              !summaryReceipt.contains("private user text") && !summaryReceipt.contains("a structured summary"));
        withdraw(reviewPort);
        withdraw(skillPort);
    });
}

void exitDuringSummary(const QString& directory)
{
    const auto skill = builtinSummary();
    withMountedAgent(directory, [&](auto& services, auto&, const auto& presets) {
        auto gateway = std::make_shared<SummaryGateway>(skill);
        gateway->exitOnSummary = true;
        auto registration = services.template stage<SkillModelPort>({skillModelKey}, gateway).value();
        CHECK(registration.publish().hasValue());
        wait([&] { return summaryOffered(presets, skill.preset); });
        const auto interrupted = beginPreset(presets, interruptedSummary, skill.preset, std::make_shared<ReviewTrace>());
        wait([&] { return interrupted.isReady(); });
        throw std::runtime_error("Expected process exit during active summary request");
    });
}

void restartDuringSummary(const QString& directory)
{
    runUntilGatewayExit(directory, "--exit-during-summary");
    const auto skill = builtinSummary();
    withMountedAgent(directory, [&](auto& services, auto&, const auto& presets) {
        auto gateway = std::make_shared<SummaryGateway>(skill);
        auto registration = services.template stage<SkillModelPort>({skillModelKey}, gateway).value();
        CHECK(registration.publish().hasValue());
        wait([&] { return summaryOffered(presets, skill.preset); });
        auto original = std::make_shared<ReviewTrace>();
        rejectedReview(beginPreset(presets, interruptedSummary, skill.preset, original), *original, pr::ErrorCode::ConfigConflict);
        CHECK(gateway->parents.isEmpty() && savedSummary(directory, interruptedSummary, skill) == dg::ReceiptStatus::Interrupted);
        verifyNoChildActivity(*original);
        auto fresh = std::make_shared<ReviewTrace>();
        const auto other = beginPreset(presets, "fresh-summary", skill.preset, fresh);
        wait([&] { return other.isReady(); });
        CHECK(other.tryResult()->hasValue() && fresh->reply->text == "a structured summary" &&
              gateway->parents == QStringList{"fresh-summary"} && savedSummary(directory, "fresh-summary", skill) == dg::ReceiptStatus::Completed);
        verifySummaryActivation(*fresh, skill);
        withdraw(registration);
    });
}

void childThreadLifetime()
{
    struct ExitProbe {
        std::promise<void>& exiting;
        std::shared_future<void> resume;
        ~ExitProbe() { exiting.set_value(); resume.wait(); }
    };
    std::promise<void> exiting, resume, childCompleted;
    auto entered = exiting.get_future();
    auto release = resume.get_future().share();
    auto frameworkDone = childCompleted.get_future();
    dg::Hooks hooks;
    hooks.cancelled = [] { return false; };
    hooks.update = [&](dg::Event event, const std::string& id) {
        if (event == dg::Event::Completed && id == "child") childCompleted.set_value();
    };
    hooks.review = [&](const std::string& id) {
        thread_local ExitProbe probe{exiting, release};
        CHECK(id == "child");
        return "approved text";
    };
    auto run = std::async(std::launch::async, [&] { return dg::run("parent", "child", hooks); });
    const auto atExit = entered.wait_for(3s);
    const auto completed = frameworkDone.wait_for(3s);
    const auto pending = run.wait_for(10ms);
    resume.set_value();
    CHECK(atExit == std::future_status::ready && completed == std::future_status::ready &&
          pending == std::future_status::timeout && run.get() == "approved text");

    struct EventWriteFailure {};
    int requests = 0;
    hooks.update = [](dg::Event, const std::string&) { throw EventWriteFailure{}; };
    hooks.review = [&](const std::string&) { ++requests; return "unexpected"; };
    try {
        dg::run("other-parent", "other-child", hooks);
        throw std::runtime_error("failed event delivery must stop dispatch");
    } catch (const EventWriteFailure&) {
        CHECK(requests == 0);
    }
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        const auto args = app.arguments();
        if (args.value(1) == "--exit-during-review") {
            CHECK(args.size() == 3);
            exitDuringReview(args.at(2));
            return 1;
        }
        if (args.value(1) == "--exit-during-summary") {
            CHECK(args.size() == 3);
            exitDuringSummary(args.at(2));
            return 1;
        }
        QTemporaryDir mounted, restart, receipts;
        CHECK(mounted.isValid() && restart.isValid() && receipts.isValid());
        if (args.value(1) == "--delegated-summary") {
            summaryControl(mounted.path());
            restartDuringSummary(restart.path());
            return 0;
        }
        receiptFailures(receipts.path());
        mountedService(mounted.path());
        childThreadLifetime();
        restartDuringReview(restart.path());
    }
    catch (const std::exception& e) { qCritical() << e.what(); return 1; }
    return 0;
}
