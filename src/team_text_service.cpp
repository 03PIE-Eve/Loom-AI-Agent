#include "team_text_service.hpp"

#include "agent_workflow_directory.hpp"
#include "owner_port_work.hpp"
#include "skills_catalog.hpp"
#include "team_text_engine.hpp"
#include "team_text_receipt.hpp"
#include "wuwe_engine.hpp"
#include <loom_ai/team_text_board.hpp>
#include <QHash>
#include <QTimer>
#include <QUuid>
#include <chrono>
#include <list>
#include <mutex>

namespace {
namespace pr = plugin_runtime;
namespace dg = loom_ai::delegation;
namespace team_text = loom_ai::team_text;
using namespace loom_ai::ports;
using pr::ErrorCode;
using pr::makeError;
using Board = std::optional<TeamTextBoardSnapshot>;
using BoardReply = pr::Result<Board>;

struct SummarySkill {
    TeamTextDefinition definition;
    QString instructions;
};

std::optional<SummarySkill> builtinSummary()
{
    for (const auto& entry : loom_ai::skills::loadCatalog({}).entries) {
        const auto& skill = entry.advertised;
        if (skill.id != "loom.summary" || skill.version != "1.0.0") continue;
        auto instructions = QString::fromStdString(skill.instructions);
        auto token = skillPresetId(QString::fromStdString(skill.id), QString::fromStdString(skill.version),
            QString::fromStdString(skill.activationHex), instructions);
        TeamTextDefinition definition{QLatin1String(teamTextDefinitionId), QObject::tr("审阅与结构化摘要"), std::move(token)};
        if (validTeamTextDefinition(definition)) return SummarySkill{std::move(definition), std::move(instructions)};
    }
    return {};
}

pr::ErrorInfo cancelledError()
{
    return makeError(ErrorCode::OperationCancelled, "Team Run cancelled");
}

TeamTextRoleError roleError(ErrorCode code)
{
    switch (code) {
    case ErrorCode::InvalidArgument:
    case ErrorCode::ConfigConflict: return TeamTextRoleError::Refused;
    case ErrorCode::DependencyMissing:
    case ErrorCode::ServiceRetiring:
    case ErrorCode::SchedulerClosed: return TeamTextRoleError::Unavailable;
    case ErrorCode::AbiProtocol: return TeamTextRoleError::InvalidReply;
    default: return TeamTextRoleError::ModelFailed;
    }
}

ErrorCode receiptError(dg::ReceiptErrorCode code)
{
    switch (code) {
    case dg::ReceiptErrorCode::Invalid: return ErrorCode::InvalidArgument;
    case dg::ReceiptErrorCode::Busy:
    case dg::ReceiptErrorCode::Duplicate: return ErrorCode::ConfigConflict;
    case dg::ReceiptErrorCode::Storage: return ErrorCode::ConfigIo;
    }
    return ErrorCode::CallbackFailed;
}

WorkflowStatus receiptStatus(dg::ReceiptStatus status)
{
    switch (status) {
    case dg::ReceiptStatus::Completed: return WorkflowStatus::Completed;
    case dg::ReceiptStatus::Failed: return WorkflowStatus::Failed;
    case dg::ReceiptStatus::Cancelled: return WorkflowStatus::Cancelled;
    case dg::ReceiptStatus::Interrupted: return WorkflowStatus::Interrupted;
    case dg::ReceiptStatus::Accepted:
    case dg::ReceiptStatus::Started: break;
    }
    throw loom_ai::engine::Error(loom_ai::engine::Code::Protocol, "Team board receipt is not sealed");
}

BoardReply inspectReceipt(const QString& directory, const TeamTextIdentity& identity)
{
    try {
        const auto saved = dg::TeamTextReceipt::inspect(directory, identity);
        if (!saved) return BoardReply::success(std::nullopt);
        TeamTextBoardSnapshot result{identity, TeamTextBoardSource::Receipt, {}};
        for (const auto& entry : *saved) {
            const auto& assignment = entry.assignment;
            const auto role = assignment.child.role == TeamTextRole::Reviewer ? dg::Role::Reviewer : dg::Role::Summarizer;
            const auto label = QString::fromLatin1(dg::describe(role).name);
            result.roles.append({assignment.child, {assignment.memberId, label, receiptStatus(entry.status)}});
        }
        if (!validTeamTextBoard(identity, result))
            return BoardReply::failure(makeError(ErrorCode::AbiProtocol, "Invalid recovered team board"));
        return BoardReply::success(std::move(result));
    } catch (const dg::ReceiptError& error) {
        if (error.code == dg::ReceiptErrorCode::Busy || error.code == dg::ReceiptErrorCode::Duplicate)
            return BoardReply::success(std::nullopt);
        return BoardReply::failure(makeError(receiptError(error.code), "Cannot read team board receipt"));
    } catch (const loom_ai::engine::Error& error) {
        return BoardReply::failure(makeError(ErrorCode::AbiProtocol, error.what()));
    } catch (...) {
        return BoardReply::failure(makeError(ErrorCode::CallbackFailed, "Cannot inspect team board"));
    }
}

TeamTextModelRequest roleRequest(const TeamTextIdentity& identity, TeamTextRole role, QString instructions = {})
{
    return {{identity, role, teamTextChildId(identity, role)}, std::move(instructions)};
}

class RoleCall final : public OwnerPortWork {
public:
    RoleCall(TeamTextModelRequest request, const std::function<bool()>& stopped)
        : OwnerPortWork(stopped), request_(std::move(request)) {}

    void requestStop()
    {
        if (!stop_.token().isCancellationRequested()) stop_.requestCancel();
    }

    TeamTextRoleResult run(const pr::ServiceRef<TeamTextModelPort>& gateway)
    {
        try {
            return onOwner([this, &gateway] {
                checkAdmission();
                auto reply = std::make_shared<TeamTextModelReply>();
                return invoke([&] {
                    return gateway.invoke([request = request_, token = stop_.token(), stopped = cancelled,
                                           reply](TeamTextModelPort& port) mutable {
                        if (stopped() || token.isCancellationRequested()) return pr::failedTask(cancelledError());
                        return port.generate(std::move(request), token, reply);
                    });
                }, [this, reply] {
                    if (!validTeamTextModelReply(request_.child, *reply))
                        throw PortFailure{makeError(ErrorCode::AbiProtocol, "Team model reply has wrong scope or text")};
                    return TeamTextRoleResult{request_.child, TeamTextRoleStatus::Completed, TeamTextRoleError::None,
                        std::move(reply->text)};
                }, [this] {
                    // Settle on the owner thread. A later parent stop cannot
                    // replace an outcome that this role has already accepted.
                    if (cancelled() || stop_.token().isCancellationRequested()) throw PortFailure{cancelledError()};
                });
            }).get();
        } catch (const PortFailure& failure) {
            if (failure.error.code == ErrorCode::OperationCancelled)
                return {request_.child, TeamTextRoleStatus::Cancelled, TeamTextRoleError::None, {}};
            return {request_.child, TeamTextRoleStatus::Failed, roleError(failure.error.code), {}};
        }
    }

private:
    const TeamTextModelRequest request_;
    pr::CancellationSource stop_;
};

class TeamWork final {
public:
    TeamWork(TeamTextIdentity identity, const QString& instructions, pr::CancellationToken caller,
             pr::CancellationToken lifetime, pr::CancellationToken retirement, std::shared_ptr<TeamTextResult> output)
        : identity_(std::move(identity)),
          stopped_([caller, lifetime, retirement] {
              return caller.isCancellationRequested() || lifetime.isCancellationRequested() ||
                  retirement.isCancellationRequested();
          }),
          reviewer_(roleRequest(identity_, TeamTextRole::Reviewer), stopped_),
          summarizer_(roleRequest(identity_, TeamTextRole::Summarizer, instructions), stopped_),
          output_(std::move(output)) {}

    Task task() const { return done_.task(); }

    Board board(const TeamTextIdentity& expected) const
    {
        if (!sameTeamTextIdentity(identity_, expected)) return std::nullopt;
        team_text::BoardReader reader;
        {
            const std::lock_guard lock(boardMutex_);
            reader = boardReader_;
        }
        return reader ? Board{reader()} : std::nullopt;
    }

    void launch(pr::ServiceRef<TeamTextModelPort> gateway, QString directory, QString generation)
    {
        using Result = pr::Result<TeamTextResult>;
        worker_ = std::async(std::launch::async, [this, gateway = std::move(gateway), directory = std::move(directory),
                                                generation = std::move(generation)] {
            try {
                if (stopped_()) return Result::failure(cancelledError());
                const auto assignments = team_text::makeAssignments(identity_, generation);
                dg::TeamTextReceipt receipt(directory, identity_, assignments);
                team_text::Hooks hooks;
                hooks.cancelled = stopped_;
                hooks.started = [&](const team_text::Assignment& assignment) { receipt.markStarted(assignment); };
                hooks.generate = [&](const TeamTextChild& child) {
                    return (child.role == TeamTextRole::Reviewer ? reviewer_ : summarizer_).run(gateway);
                };
                hooks.finished = [&](const team_text::Assignment& assignment, const TeamTextRoleResult& result) {
                    receipt.settle(assignment, result);
                };
                hooks.boardReady = [this](team_text::BoardReader reader) {
                    const std::lock_guard lock(boardMutex_);
                    boardReader_ = std::move(reader);
                };
                return Result::success(team_text::run(identity_, assignments, hooks));
            } catch (const dg::ReceiptError& error) {
                return Result::failure(makeError(receiptError(error.code), error.what()));
            } catch (const loom_ai::engine::Error& error) {
                return Result::failure(makeError(ErrorCode::AbiProtocol, error.what()));
            } catch (...) {
                return Result::failure(makeError(ErrorCode::CallbackFailed, "Agent team execution failed"));
            }
        });
    }

    std::optional<pr::Result<TeamTextResult>> poll()
    {
        if (stopped_()) {
            reviewer_.requestStop();
            summarizer_.requestStop();
        }
        reviewer_.settlePort();
        summarizer_.settlePort();
        if (!worker_.valid() || worker_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return {};
        return worker_.get();
    }

    void complete(pr::Result<TeamTextResult> result)
    {
        if (!result.hasValue()) {
            done_.reject(result.error());
            return;
        }
        *output_ = std::move(result.value());
        done_.resolve();
    }

private:
    const TeamTextIdentity identity_;
    const std::function<bool()> stopped_;
    RoleCall reviewer_;
    RoleCall summarizer_;
    std::shared_ptr<TeamTextResult> output_;
    pr::Promise<void> done_;
    mutable std::mutex boardMutex_;
    team_text::BoardReader boardReader_;
    std::future<pr::Result<TeamTextResult>> worker_;
};

class TeamTextService final : public QObject, public TeamTextPort, public TeamTextBoardPort {
public:
    TeamTextService(pr::ServiceRef<TeamTextModelPort> gateway, QString directory, SummarySkill skill)
        : gateway_(std::move(gateway)), directory_(std::move(directory)), skill_(std::move(skill))
    {
        timer_.setInterval(20);
        connect(&timer_, &QTimer::timeout, this, &TeamTextService::poll);
    }

    void bindLifetime(pr::CancellationToken lifetime) { lifetime_ = std::move(lifetime); }

    std::optional<TeamTextDefinition> definition() const override
    {
        return stopping() ? std::nullopt : std::optional{skill_.definition};
    }

    Task start(TeamTextIdentity identity, pr::CancellationToken caller, std::shared_ptr<TeamTextResult> output) override
    {
        if (stopping() || caller.isCancellationRequested()) return pr::failedTask(cancelledError());
        if (!output || !validTeamTextIdentity(identity))
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid team Run identity"));
        if (identity.summarySkillToken != skill_.definition.summarySkillToken || active_.contains(identity.owner.runId))
            return pr::failedTask(makeError(ErrorCode::ConfigConflict, "Team Run identity or skill is unavailable"));

        auto key = identity.owner.runId;
        auto work = std::make_shared<TeamWork>(std::move(identity), skill_.instructions, caller, lifetime_, retirement_.token(),
            std::move(output));
        const auto pending = work->task();
        active_.insert(key, work);
        if (!timer_.isActive()) timer_.start();
        try {
            work->launch(gateway_, directory_, generation_);
        } catch (...) {
            finish(key, work, pr::Result<TeamTextResult>::failure(
                makeError(ErrorCode::CallbackFailed, "Cannot start Agent team")));
        }
        return pending;
    }

    Task inspect(TeamTextIdentity identity, pr::CancellationToken caller, std::shared_ptr<Board> output) override
    {
        if (!output || !validTeamTextIdentity(identity))
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid team board query"));
        if (stopping() || caller.isCancellationRequested()) return pr::failedTask(cancelledError());

        if (const auto work = active_.value(identity.owner.runId)) {
            try {
                auto result = work->board(identity);
                if (stopping() || caller.isCancellationRequested()) return pr::failedTask(cancelledError());
                *output = std::move(result);
                return pr::completedTask();
            } catch (const loom_ai::engine::Error& error) {
                return pr::failedTask(makeError(ErrorCode::AbiProtocol, error.what()));
            } catch (...) {
                return pr::failedTask(makeError(ErrorCode::CallbackFailed, "Cannot inspect live team board"));
            }
        }

        try {
            auto worker = std::async(std::launch::async, [directory = directory_, identity = std::move(identity), caller,
                                                         lifetime = lifetime_, retirement = retirement_.token()] {
                if (caller.isCancellationRequested() || lifetime.isCancellationRequested() || retirement.isCancellationRequested())
                    return BoardReply::failure(cancelledError());
                return inspectReceipt(directory, identity);
            });
            auto& read = reads_.emplace_back(BoardRead{std::move(caller), std::move(output), {}, std::move(worker)});
            if (!timer_.isActive()) timer_.start();
            return read.done.task();
        } catch (...) {
            return pr::failedTask(makeError(ErrorCode::CallbackFailed, "Cannot start team board read"));
        }
    }

    Task retire()
    {
        retirement_.requestCancel();
        finishDrain();
        return drained_.task();
    }

private:
    struct BoardRead {
        pr::CancellationToken caller;
        std::shared_ptr<Board> output;
        pr::Promise<void> done;
        std::future<BoardReply> worker;
    };

    bool stopping() const
    {
        return lifetime_.isCancellationRequested() || retirement_.token().isCancellationRequested();
    }

    void poll()
    {
        const auto pending = active_;
        for (auto entry = pending.cbegin(); entry != pending.cend(); ++entry)
            if (auto result = entry.value()->poll()) finish(entry.key(), entry.value(), std::move(*result));
        for (auto entry = reads_.begin(); entry != reads_.end();) {
            if (entry->worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                ++entry;
                continue;
            }
            auto read = std::move(*entry);
            entry = reads_.erase(entry);
            auto result = read.worker.get();
            if (stopping() || read.caller.isCancellationRequested()) read.done.reject(cancelledError());
            else if (!result.hasValue()) read.done.reject(result.error());
            else {
                *read.output = std::move(result.value());
                read.done.resolve();
            }
        }
        finishDrain();
    }

    void finish(const QString& key, const std::shared_ptr<TeamWork>& work, pr::Result<TeamTextResult> result)
    {
        active_.remove(key);
        work->complete(std::move(result));
        finishDrain();
    }

    void finishDrain()
    {
        if (!active_.isEmpty() || !reads_.empty()) return;
        timer_.stop();
        if (stopping() && !drained_.task().isReady()) drained_.resolve();
    }

    pr::ServiceRef<TeamTextModelPort> gateway_;
    QString directory_;
    SummarySkill skill_;
    const QString generation_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    pr::CancellationToken lifetime_;
    pr::CancellationSource retirement_;
    QHash<QString, std::shared_ptr<TeamWork>> active_;
    std::list<BoardRead> reads_;
    QTimer timer_;
    pr::Promise<void> drained_;
};
} // namespace

plugin_runtime::Runtime teamTextRuntime()
{
    return pr::Runtime([](pr::Context context) {
        const auto gateway = context.consume<TeamTextModelPort>({teamTextModelKey});
        if (!gateway.hasValue()) return pr::failedTask(gateway.error());
        const auto directory = loom_ai::agent::workflowDirectory(context.config());
        if (!directory.hasValue()) return pr::failedTask(directory.error());
        auto skill = builtinSummary();
        if (!skill) return pr::failedTask(makeError(ErrorCode::DependencyMissing, "Built-in team summary skill unavailable"));
        auto service = std::make_shared<TeamTextService>(gateway.value(), directory.value(), std::move(*skill));
        const auto lifetime = context.effect([service](pr::EffectSetupContext scope) {
            service->bindLifetime(scope.cancellation());
            const auto cleanup = scope.addCleanup([service] { return service->retire(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, "agent.team-text");
        if (!lifetime.hasValue()) return pr::failedTask(lifetime.error());
        const auto provided = context.provide<TeamTextPort>({teamTextKey}, service);
        if (!provided.hasValue()) return pr::failedTask(provided.error());
        const auto board = context.provide<TeamTextBoardPort>({teamTextBoardKey}, service);
        return board.hasValue() ? lifetime.value().ready() : pr::failedTask(board.error());
    }, {pr::ServiceRequirement::of<TeamTextModelPort>({teamTextModelKey})},
       {pr::ServiceOutput::of<TeamTextPort>({teamTextKey}), pr::ServiceOutput::of<TeamTextBoardPort>({teamTextBoardKey})});
}
