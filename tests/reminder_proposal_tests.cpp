#include "service.hpp"
#include <loom_ai/reminder_proposal.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QThread>
#include <stdexcept>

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

class Model final : public ReminderProposalModelPort {
public:
    QStringList admitted;
    pr::Promise<void> gate;
    pr::CancellationToken cancel;

    Task evaluate(QString id, pr::CancellationToken token, std::shared_ptr<ReminderProposal> output) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        admitted.append(id);
        if (id == "denied") return pr::failedTask(pr::makeError(ErrorCode::ConfigConflict, "No admitted proposal"));
        if (id == "list") *output = {ReminderProposalKind::List, {}, {}, {}};
        else if (id == "create") *output = {ReminderProposalKind::Create, {}, {},
            {QStringLiteral("检查备份"), QStringLiteral("检查昨夜的备份记录"), ReminderTiming{4000, 0, {}}}};
        else if (id == "update") *output = {ReminderProposalKind::Update, "R12", {},
            {{}, QStringLiteral("检查备份与校验记录"), {}}};
        else if (id == "cancel") *output = {ReminderProposalKind::Cancel, "R2", {}, {}};
        else if (id == "clarify") *output = {ReminderProposalKind::Clarify, {}, QStringLiteral("请选择具体时间"), {}};
        else if (id == "bad-alias") *output = {ReminderProposalKind::Cancel, "R01", {}, {}};
        else if (id == "bad-timing") *output = {ReminderProposalKind::Create, {}, {},
            {"Backup", "Check logs", ReminderTiming{4000, -10, {}}}};
        else if (id == "bad-update") *output = {ReminderProposalKind::Update, "R1", {}, {}};
        else if (id == "bad-clarify") *output = {ReminderProposalKind::Clarify, {}, {}, {}};
        else if (id == "bad-cancel") *output = {ReminderProposalKind::Cancel, "R1", {}, {"Other", {}, {}}};
        else if (id == "bad-kind") *output = {static_cast<ReminderProposalKind>(63), {}, {}, {}};
        else {
            *output = {ReminderProposalKind::List, {}, {}, {}};
            if (id.startsWith("held-")) {
                gate = {};
                cancel = std::move(token);
                return gate.task();
            }
        }
        return pr::completedTask();
    }
};

void exercise()
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    const auto services = kernel.services();
    auto instance = kernel.mount(kernel.registerPlugin("reminder-proposal-test", activateAgent).value()).value();
    CHECK(!services.find<ReminderProposalPort>({reminderProposalKey}).hasValue());

    auto gateway = std::make_shared<Model>();
    auto provider = services.stage<ReminderProposalModelPort>({reminderProposalModelKey}, gateway).value();
    CHECK(provider.publish().hasValue());
    wait([&] { return services.find<ReminderProposalPort>({reminderProposalKey}).hasValue(); });
    auto proposals = services.find<ReminderProposalPort>({reminderProposalKey}).value();
    CHECK(!services.find<AgentPort>({agentKey}).hasValue());

    auto output = std::make_shared<ReminderProposal>();
    auto propose = [&](QString id, pr::CancellationToken token = {}) {
        return proposals.invoke([&, id, token](ReminderProposalPort& port) {
            return port.propose(id, token, output);
        });
    };
    auto check = [&](QString id, ReminderProposalKind kind) {
        auto task = propose(id);
        wait([&] { return task.isReady(); });
        CHECK(task.tryResult()->hasValue() && output->kind == kind && gateway->admitted.back() == id);
    };

    rejected(propose(""), ErrorCode::InvalidArgument);
    rejected(propose(" leading-space"), ErrorCode::InvalidArgument);
    rejected(propose(QString(129, 'Q')), ErrorCode::InvalidArgument);
    pr::CancellationSource cancelled;
    cancelled.requestCancel();
    rejected(propose("unstarted", cancelled.token()), ErrorCode::OperationCancelled);
    CHECK(gateway->admitted.isEmpty());

    rejected(propose("denied"), ErrorCode::ConfigConflict);
    for (const auto* id : {"bad-alias", "bad-timing", "bad-update", "bad-clarify", "bad-cancel", "bad-kind"})
        rejected(propose(id), ErrorCode::AbiProtocol);
    CHECK(output->kind == ReminderProposalKind::Clarify && output->message.isEmpty());

    check("list", ReminderProposalKind::List);
    check("create", ReminderProposalKind::Create);
    CHECK(output->edit.title == QStringLiteral("检查备份") && output->edit.timing &&
          output->edit.timing->firstAtUtcMs == 4000);
    check("update", ReminderProposalKind::Update);
    CHECK(output->target == "R12" && output->edit.prompt == QStringLiteral("检查备份与校验记录"));
    check("cancel", ReminderProposalKind::Cancel);
    CHECK(output->target == "R2");
    check("clarify", ReminderProposalKind::Clarify);
    CHECK(output->message == QStringLiteral("请选择具体时间") && gateway->admitted.size() == 12);

    pr::CancellationSource caller;
    auto held = propose("held-caller", caller.token());
    wait([&] { return gateway->admitted.size() == 13; });
    rejected(propose("held-caller"), ErrorCode::ConfigConflict);
    caller.requestCancel();
    wait([&] { return gateway->cancel.isCancellationRequested(); });
    CHECK(!held.isReady());
    gateway->gate.resolve();
    rejected(held, ErrorCode::OperationCancelled);

    auto retiring = propose("held-provider");
    wait([&] { return gateway->admitted.size() == 14; });
    CHECK(provider.retire().hasValue());
    wait([&] { return gateway->cancel.isCancellationRequested(); });
    CHECK(!retiring.isReady());
    gateway->gate.resolve();
    rejected(retiring, ErrorCode::OperationCancelled);
    wait([&] { return !services.find<ReminderProposalPort>({reminderProposalKey}).hasValue(); });
    CHECK(provider.release().hasValue());

    auto replacement = services.stage<ReminderProposalModelPort>({reminderProposalModelKey}, gateway).value();
    CHECK(replacement.publish().hasValue());
    wait([&] { return services.find<ReminderProposalPort>({reminderProposalKey}).hasValue(); });
    proposals = services.find<ReminderProposalPort>({reminderProposalKey}).value();
    auto shutdownRun = propose("held-agent");
    wait([&] { return gateway->admitted.size() == 15; });
    auto shutdown = instance.stop();
    wait([&] { return gateway->cancel.isCancellationRequested(); });
    CHECK(!shutdown.isReady() && !shutdownRun.isReady());
    gateway->gate.resolve();
    rejected(shutdownRun, ErrorCode::OperationCancelled);
    wait([&] { return shutdown.isReady(); });
    CHECK(shutdown.tryResult()->value().quiescent && output->message == QStringLiteral("请选择具体时间"));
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
