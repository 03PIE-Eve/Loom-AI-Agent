#include "service.hpp"

#include <loom_ai/team_text_board.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QThread>
#include <array>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {

namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using Role = TeamTextRole;
using Status = WorkflowStatus;
using Source = TeamTextBoardSource;
using BoardRef = pr::ServiceRef<TeamTextBoardPort>;
using RunRef = pr::ServiceRef<TeamTextPort>;
using Output = std::shared_ptr<std::optional<TeamTextBoardSnapshot>>;
using Result = std::shared_ptr<TeamTextResult>;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__func__) + ':' + std::to_string(__LINE__) + ": " #condition); } while (false)

const auto provider = QStringLiteral("vllm");
const auto modelName = QStringLiteral("board-test-model");
const auto endpoint = QStringLiteral("http://127.0.0.1:8000/v1/chat/completions");

template<class T> T checked(pr::Result<T> result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}

template<class Predicate> void waitFor(Predicate predicate)
{
    QElapsedTimer deadline;
    deadline.start();
    while (!predicate() && deadline.elapsed() < 6000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
    }
    CHECK(predicate());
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

TeamTextIdentity identity(const TeamTextDefinition& definition, const QString& run)
{
    TeamTextIdentity value{{"history-test", "conversation-test", "workspace-test", "task-test", run},
        definition.id, definition.summarySkillToken, teamTextInputDigest("Approved Team input."), {}};
    value.modelBindingSha256 = teamTextModelBindingDigest(value, provider, modelName, endpoint);
    CHECK(validTeamTextIdentity(value));
    return value;
}

Task inspect(const BoardRef& board, const TeamTextIdentity& parent, const Output& output, pr::CancellationToken cancel = {})
{
    return board.invoke([=](TeamTextBoardPort& port) { return port.inspect(parent, cancel, output); });
}

std::optional<TeamTextBoardSnapshot> read(const BoardRef& board, const TeamTextIdentity& parent)
{
    auto output = std::make_shared<std::optional<TeamTextBoardSnapshot>>();
    succeeded(inspect(board, parent, output));
    CHECK(!*output || validTeamTextBoard(parent, **output));
    return std::move(*output);
}

void expectBoard(const std::optional<TeamTextBoardSnapshot>& value, Source source, Status reviewer, Status summarizer)
{
    CHECK(value && value->source == source && value->roles.size() == 2);
    CHECK(value->roles.at(0).member.id == "reviewer" && value->roles.at(0).member.status == reviewer);
    CHECK(value->roles.at(1).member.id == "summarizer" && value->roles.at(1).member.status == summarizer);
}

Task start(const RunRef& service, const TeamTextIdentity& parent, const Result& output)
{
    return service.invoke([=](TeamTextPort& port) { return port.start(parent, {}, output); });
}

class HeldModel final : public TeamTextModelPort {
public:
    void admit(const TeamTextIdentity& parent) { expected_ = parent; }

    Task generate(TeamTextModelRequest request, pr::CancellationToken stop, std::shared_ptr<TeamTextModelReply> output) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(output && validTeamTextModelRequest(request) && sameTeamTextIdentity(expected_, request.child.parent));
        auto& role = held(request.child.role);
        CHECK(!role && !stop.isCancellationRequested());
        role.emplace(Call{std::move(request.child), std::move(stop), std::move(output), {}});
        ++calls;
        return role->promise.task();
    }

    bool bothHeld() const
    {
        return slots_[0] && slots_[1] && !slots_[0]->promise.task().isReady() && !slots_[1]->promise.task().isReady();
    }

    bool bothCancelled() const
    {
        return slots_[0] && slots_[1] && slots_[0]->stop.isCancellationRequested() && slots_[1]->stop.isCancellationRequested();
    }

    void finish(Role role, bool fail = false)
    {
        auto& call = held(role);
        CHECK(call && !call->promise.task().isReady());
        if (call->stop.isCancellationRequested()) {
            call->promise.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Test transport drained"));
        } else if (fail) {
            call->promise.reject(pr::makeError(pr::ErrorCode::CallbackFailed, "Test review failed"));
        } else {
            *call->output = {call->child, QStringLiteral("Verified role text")};
            call->promise.resolve();
        }
    }

    void discardPending()
    {
        for (auto& call : slots_) {
            if (call && !call->promise.task().isReady())
                call->promise.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Test stopped early"));
        }
    }

    int calls = 0;

private:
    struct Call {
        TeamTextChild child;
        pr::CancellationToken stop;
        std::shared_ptr<TeamTextModelReply> output;
        pr::Promise<void> promise;
    };

    std::optional<Call>& held(Role role) { return slots_.at(role == Role::Reviewer ? 0 : 1); }

    TeamTextIdentity expected_;
    std::array<std::optional<Call>, 2> slots_;
};

template<class Exercise> void withAgent(const QString& directory, Exercise exercise)
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    const auto runtime = checked(kernel.registerPlugin("team-text-board-test", activateAgent));
    const auto config = QJsonDocument(QJsonObject{{"workflowDir", directory}}).toJson(QJsonDocument::Compact);
    const auto instance = checked(kernel.mount(runtime, config.toStdString()));
    succeeded(instance.ready());
    auto services = kernel.services();
    CHECK(!services.template find<TeamTextPort>({teamTextKey}).hasValue());
    CHECK(!services.template find<TeamTextBoardPort>({teamTextBoardKey}).hasValue());
    auto model = std::make_shared<HeldModel>();
    auto gateway = checked(services.template stage<TeamTextModelPort>({teamTextModelKey}, model));
    CHECK(gateway.publish().hasValue());
    waitFor([&] { return services.template find<TeamTextBoardPort>({teamTextBoardKey}).hasValue(); });
    const auto service = checked(services.template find<TeamTextPort>({teamTextKey}));
    const auto board = checked(services.template find<TeamTextBoardPort>({teamTextBoardKey}));
    std::optional<TeamTextDefinition> definition;
    CHECK(service.withService([&](TeamTextPort& port) { definition = port.definition(); }).hasValue());
    CHECK(definition && validTeamTextDefinition(*definition));
    try {
        exercise(instance, services, service, board, *model, gateway, *definition);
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

void live(const QString& directory)
{
    withAgent(directory, [&](auto&, auto&, const auto& service, const auto& board, HeldModel& model, auto&,
                             const TeamTextDefinition& definition) {
        const auto parent = identity(definition, "parallel-board");
        auto malformed = parent;
        malformed.owner.runId.clear();
        const auto stale = std::make_shared<std::optional<TeamTextBoardSnapshot>>(TeamTextBoardSnapshot{parent, Source::Receipt, {}});
        rejected(inspect(board, malformed, stale), pr::ErrorCode::InvalidArgument);
        rejected(inspect(board, parent, {}), pr::ErrorCode::InvalidArgument);
        CHECK(stale->value().source == Source::Receipt && stale->value().roles.isEmpty());
        succeeded(inspect(board, parent, stale));
        CHECK(!stale->has_value() && model.calls == 0);

        model.admit(parent);
        auto output = std::make_shared<TeamTextResult>();
        const auto run = start(service, parent, output);
        waitFor([&] { return model.bothHeld() || run.isReady(); });
        CHECK(model.bothHeld() && !run.isReady() && model.calls == 2);
        const auto both = read(board, parent);
        expectBoard(both, Source::Live, Status::Running, Status::Running);
        for (auto field : {&TeamTextOwner::historyId, &TeamTextOwner::conversationId, &TeamTextOwner::workspaceId,
                           &TeamTextOwner::taskId, &TeamTextOwner::runId}) {
            auto foreign = parent;
            foreign.owner.*field = "other-scope";
            foreign.modelBindingSha256 = teamTextModelBindingDigest(foreign, provider, modelName, endpoint);
            CHECK(!read(board, foreign));
        }
        auto foreignRoute = parent;
        foreignRoute.modelBindingSha256 = teamTextModelBindingDigest(parent, provider, "other-model", endpoint);
        CHECK(!read(board, foreignRoute));
        *stale = both;
        pr::CancellationSource stopped;
        stopped.requestCancel();
        rejected(inspect(board, parent, stale, stopped.token()), pr::ErrorCode::OperationCancelled);
        expectBoard(*stale, Source::Live, Status::Running, Status::Running);

        model.finish(Role::Summarizer);
        std::optional<TeamTextBoardSnapshot> partial;
        waitFor([&] {
            partial = read(board, parent);
            return partial && partial->roles.at(1).member.status == Status::Completed;
        });
        expectBoard(partial, Source::Live, Status::Running, Status::Completed);
        CHECK(!run.isReady() && model.calls == 2);
        model.finish(Role::Reviewer, true);
        succeeded(run);
        CHECK(validTeamTextResult(parent, *output));
        CHECK(output->roles[0].status == TeamTextRoleStatus::Failed && output->roles[1].status == TeamTextRoleStatus::Completed);
        expectBoard(read(board, parent), Source::Receipt, Status::Failed, Status::Completed);
        expectBoard(read(board, parent), Source::Receipt, Status::Failed, Status::Completed);
        CHECK(!read(board, foreignRoute));

        pr::CancellationSource abandoned;
        const auto coldRead = inspect(board, parent, stale, abandoned.token());
        abandoned.requestCancel();
        rejected(coldRead, pr::ErrorCode::OperationCancelled);
        expectBoard(*stale, Source::Live, Status::Running, Status::Running);
        CHECK(model.calls == 2);
    });
}

void retirement(const QString& directory, bool stopAgent)
{
    withAgent(directory, [&](auto& instance, auto& services, const auto& service, const auto& board, HeldModel& model,
                             auto& gateway, const TeamTextDefinition& definition) {
        const auto parent = identity(definition, "retiring-board");
        model.admit(parent);
        const auto result = std::make_shared<TeamTextResult>();
        const auto run = start(service, parent, result);
        waitFor([&] { return model.bothHeld() || run.isReady(); });
        CHECK(model.bothHeld() && !run.isReady());
        auto sentinel = std::make_shared<std::optional<TeamTextBoardSnapshot>>(read(board, parent));
        expectBoard(*sentinel, Source::Live, Status::Running, Status::Running);
        auto queuedOutput = std::make_shared<std::optional<TeamTextBoardSnapshot>>(*sentinel);
        std::optional<Task> queuedRead;
        const auto unknown = identity(definition, "unknown-near-retirement");
        CHECK(board.withService([&](TeamTextBoardPort& port) {
            queuedRead = port.inspect(unknown, {}, queuedOutput);
        }).hasValue());
        CHECK(queuedRead && !queuedRead->isReady());

        const auto stopped = stopAgent ? std::optional{instance.stop()} : std::nullopt;
        if (!stopAgent) CHECK(gateway.retire().hasValue());
        const auto drained = gateway.whenUnused();
        const auto stillDraining = [&] { return stopped ? !stopped->isReady() : !drained.isReady(); };
        waitFor([&] { return model.bothCancelled(); });
        CHECK(!run.isReady() && stillDraining());
        rejected(*queuedRead, pr::ErrorCode::OperationCancelled);
        expectBoard(*queuedOutput, Source::Live, Status::Running, Status::Running);
        rejected(inspect(board, parent, sentinel));
        expectBoard(*sentinel, Source::Live, Status::Running, Status::Running);
        model.finish(Role::Summarizer);
        CHECK(!run.isReady() && stillDraining());
        model.finish(Role::Reviewer);
        succeeded(run);
        CHECK(validTeamTextResult(parent, *result));
        CHECK(model.calls == 2 && result->roles[0].status == TeamTextRoleStatus::Cancelled &&
              result->roles[1].status == TeamTextRoleStatus::Cancelled);
        waitFor([&] { return !services.template find<TeamTextBoardPort>({teamTextBoardKey}).hasValue(); });
        rejected(inspect(board, parent, sentinel));
        expectBoard(*sentinel, Source::Live, Status::Running, Status::Running);
        if (stopped) {
            waitFor([&] { return stopped->isReady(); });
            CHECK(stopped->tryResult()->hasValue() && stopped->tryResult()->value().quiescent);
            return;
        }
        succeeded(drained);
        CHECK(gateway.release().hasValue());

        auto replacement = std::make_shared<HeldModel>();
        auto next = checked(services.template stage<TeamTextModelPort>({teamTextModelKey}, replacement));
        CHECK(next.publish().hasValue());
        waitFor([&] { return services.template find<TeamTextBoardPort>({teamTextBoardKey}).hasValue(); });
        const auto fresh = checked(services.template find<TeamTextBoardPort>({teamTextBoardKey}));
        expectBoard(read(fresh, parent), Source::Receipt, Status::Cancelled, Status::Cancelled);
        CHECK(replacement->calls == 0 && model.calls == 2);
        CHECK(next.retire().hasValue());
        succeeded(next.whenUnused());
        CHECK(next.release().hasValue());
    });
}

} // namespace

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    try {
        QTemporaryDir directory;
        CHECK(directory.isValid());
        const std::string_view mode = argc > 1 ? argv[1] : "";
        if (mode == "live") live(directory.path());
        else if (mode == "gateway-retirement") retirement(directory.path(), false);
        else if (mode == "agent-retirement") retirement(directory.path(), true);
        else throw std::runtime_error("Unknown board provider test mode");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
