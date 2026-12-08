#include "delegated_review.hpp"
#include "service.hpp"
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/delegated_review.hpp>
#include <loom_ai/preset_policies.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QThread>
#include <future>

namespace pr = plugin_runtime;
namespace dg = loom_ai::delegation;
using namespace loom_ai::ports;
using namespace std::chrono_literals;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

namespace {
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
    pr::Promise<void> gate;
    Delta stream;
    pr::CancellationToken cancel;
    QString lastParent;
    Task review(QString parent, QString child, pr::CancellationToken token, Delta delta,
                std::shared_ptr<AgentReply> output) override
    {
        ++calls;
        lastParent = parent;
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(child == delegatedReviewChildId(parent));
        if (parent == "denied")
            return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict, "Parent scope denied"));
        if (parent == "retire" || parent == "provider-loss") {
            gate = {};
            stream = std::move(delta);
            cancel = std::move(token);
            stream("part");
            return gate.task();
        }
        delta("reviewed");
        output->text = "reviewed";
        if (parent == "fabricated-citation") output->references.append("M");
        return pr::completedTask();
    }
};

void mountedService()
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto services = kernel.services();
    auto others = std::make_shared<OtherPorts>();
    auto model = services.stage<ModelPort>({modelKey}, others).value();
    auto harness = services.stage<HarnessPort>({harnessKey}, others).value();
    CHECK(model.publish().hasValue() && harness.publish().hasValue());
    auto instance = kernel.mount(kernel.registerPlugin("delegation-test", activateAgent).value()).value();
    wait([&] { return services.find<AgentPresetPort>({agentPresetsKey}).hasValue(); });
    const auto presets = services.find<AgentPresetPort>({agentPresetsKey}).value();
    const auto policies = services.find<AgentPresetPoliciesPort>({agentPresetPoliciesKey}).value();
    auto offered = [&] {
        bool listed = false;
        CHECK(presets.withService([&](AgentPresetPort& port) {
            for (const auto& preset : port.presets()) {
                if (preset.id == "delegated-review") {
                    CHECK(preset.label == QStringLiteral("委派文字审阅"));
                    listed = true;
                }
            }
        }).hasValue());
        CHECK(policies.withService([&](AgentPresetPoliciesPort& port) {
            for (const auto& policy : port.policies())
                if (policy.id == "delegated-review") CHECK(!policy.acceptsMaterials);
        }).hasValue());
        return listed;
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
    auto registered = services.stage<DelegatedReviewPort>({delegatedReviewKey}, reviewer).value();
    CHECK(registered.publish().hasValue());
    wait(offered);
    verifyFailure(run("attachment", {"M"}), pr::ErrorCode::InvalidArgument);
    CHECK(events.isEmpty() && reviewer->calls == 0);
    verifyFailure(run("cancel-before-dispatch"), pr::ErrorCode::OperationCancelled);
    CHECK(events.size() == 2 && reviewer->calls == 0);
    verifyFailure(run("already-cancelled"), pr::ErrorCode::OperationCancelled);
    CHECK(events.isEmpty() && reviewer->calls == 0);
    caller = {};
    verifyFailure(run("denied"), pr::ErrorCode::ConfigConflict);
    CHECK(events.size() == 2 && reviewer->calls == 1 && text.isEmpty());
    verifyFailure(run("fabricated-citation"), pr::ErrorCode::AbiProtocol);
    auto success = run("parent-一");
    wait([&] { return success.isReady(); });
    CHECK(success.tryResult()->hasValue() && reply->text == "reviewed" && reply->references.isEmpty() && text == "reviewed");
    CHECK(reviewer->calls == 3 && events.size() == 3);
    const auto child = delegatedReviewChildId("parent-一");
    CHECK(events[0].kind == "agent_preset" && events[0].text == "delegated-review");
    CHECK(events[1].id == "delegation.started" && events[1].kind == "delegation_started" && events[1].text == child);
    CHECK(events[2].id == "delegation.completed" && events[2].kind == "delegation_completed" && events[2].text == child);

    auto lost = run("provider-loss");
    wait([&] { return reviewer->lastParent == "provider-loss"; });
    CHECK(registered.retire().hasValue());
    wait([&] { return reviewer->cancel.isCancellationRequested(); });
    reviewer->stream("late"); reviewer->stream = {};
    CHECK(text == "part" && !lost.isReady());
    reviewer->gate.resolve();
    verifyFailure(lost, pr::ErrorCode::OperationCancelled);
    CHECK(registered.release().hasValue() && !offered());
    auto replacement = services.stage<DelegatedReviewPort>({delegatedReviewKey}, reviewer).value();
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
    CHECK(shutdown.tryResult()->value().quiescent && others->calls == 0 && reviewer->calls == 5);
    CHECK(replacement.retire().hasValue() && replacement.release().hasValue());
    CHECK(model.retire().hasValue() && model.release().hasValue());
    CHECK(harness.retire().hasValue() && harness.release().hasValue());
    auto closed = kernel.close();
    wait([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->value().quiescent && scheduler->close().hasValue());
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
    try { mountedService(); childThreadLifetime(); }
    catch (const std::exception& e) { qCritical() << e.what(); return 1; }
    return 0;
}
