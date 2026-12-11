#include "user_question_service.hpp"
#include "owner_port_work.hpp"
#include "user_question_engine.hpp"

#include <QDir>
#include <QHash>
#include <QJsonDocument>
#include <QStandardPaths>
#include <QTimer>
#include <chrono>

namespace {
namespace pr = plugin_runtime;
namespace question = loom_ai::question;
using namespace loom_ai::ports;
using pr::ErrorCode;
using pr::makeError;

pr::ErrorInfo cancelledQuestion()
{
    return makeError(ErrorCode::OperationCancelled, "Agent user question cancelled");
}

ErrorCode codeFor(question::Code code)
{
    switch (code) {
    case question::Code::Cancelled: return ErrorCode::OperationCancelled;
    case question::Code::Conflict: return ErrorCode::ConfigConflict;
    case question::Code::Protocol: return ErrorCode::AbiProtocol;
    case question::Code::Storage: return ErrorCode::ConfigIo;
    case question::Code::Limit: return ErrorCode::StepLimitExceeded;
    }
    return ErrorCode::CallbackFailed;
}

struct QuestionWork final : OwnerPortWork {
    QuestionWork(pr::CancellationToken caller, pr::CancellationToken lifetime)
        : OwnerPortWork([this, caller = std::move(caller), lifetime = std::move(lifetime)] {
              return stop.token().isCancellationRequested() || caller.isCancellationRequested() || lifetime.isCancellationRequested();
          }) {}

    using Job = std::function<void(QuestionWork&)>;

    void launch(Job job)
    {
        worker = std::async(std::launch::async, [this, job = std::move(job)] {
            using Result = pr::Result<void>;
            try {
                if (cancelled()) return Result::failure(cancelledQuestion());
                job(*this);
                return Result::success();
            } catch (const PortFailure& failure) {
                return Result::failure(failure.error);
            } catch (const question::Error& error) {
                return Result::failure(makeError(codeFor(error.code), error.what()));
            } catch (...) {
                return Result::failure(makeError(ErrorCode::CallbackFailed, "Agent user question could not finish"));
            }
        });
    }

    question::Generate gateway(pr::ServiceRef<UserQuestionModelPort> model, UserQuestionScope scope)
    {
        return [this, model = std::move(model), scope = std::move(scope)](ModelStep step) {
            if (step.runId != scope.runId || !step.referencedMaterials.isEmpty())
                throw PortFailure{makeError(ErrorCode::AbiProtocol, "User question model step is outside its scope")};
            return onOwner([&] {
                checkAdmission();
                auto result = std::make_shared<ModelReply>();
                step.cancel = stop.token();
                return invoke([&] {
                    return model.invoke([this, scope, step = std::move(step), result](UserQuestionModelPort& port) mutable {
                        if (cancelled()) return pr::failedTask(cancelledQuestion());
                        return port.generate(std::move(scope), std::move(step), {}, result);
                    });
                }, [result] { return std::move(*result); });
            }).get();
        };
    }

    std::optional<pr::Result<void>> poll()
    {
        settlePort();
        if (!worker.valid() || worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return {};
        return worker.get();
    }

    pr::CancellationSource stop;
    pr::Promise<void> done;
    std::shared_ptr<UserQuestionResult> output;
    UserQuestionResult value;
    std::future<pr::Result<void>> worker;
};

class UserQuestions final : public UserQuestionPort {
public:
    UserQuestions(pr::ServiceRef<UserQuestionModelPort> model, QString databasePath)
        : model_(std::move(model)), databasePath_(std::move(databasePath))
    {
        timer_.setInterval(15);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    void bindLifetime(pr::CancellationToken lifetime) { lifetime_ = std::move(lifetime); }

    Task start(UserQuestionInput input, pr::CancellationToken caller, std::shared_ptr<UserQuestionResult> output) override
    {
        if (!output || !validUserQuestionScope(input.scope) || input.prompt.trimmed().isEmpty())
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid user question Run input"));
        const auto id = input.scope.runId;
        return submit(id, std::move(caller), std::move(output),
            [db = databasePath_, model = model_, input = std::move(input)](QuestionWork& work) {
                work.value = question::start(db, input, work.gateway(model, input.scope), work.cancelled);
            });
    }

    Task resume(UserQuestionBatch batch, UserQuestionSubmission submission, pr::CancellationToken caller,
                std::shared_ptr<UserQuestionResult> output) override
    {
        if (!output || userQuestionSubmissionDigest(batch, submission).isEmpty())
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "User answer does not match the proposed batch"));
        const auto id = batch.scope.runId;
        return submit(id, std::move(caller), std::move(output),
            [db = databasePath_, model = model_, batch = std::move(batch), submission = std::move(submission)](QuestionWork& work) {
                work.value = question::resume(db, batch, submission, work.gateway(model, batch.scope), work.cancelled);
            });
    }

    Task cancel(UserQuestionBatch batch, pr::CancellationToken caller) override
    {
        if (userQuestionDigest(batch).isEmpty())
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid user question batch"));
        const auto id = batch.scope.runId;
        return submit(id, std::move(caller), {}, [db = databasePath_, batch = std::move(batch)](QuestionWork& work) {
            question::cancel(db, batch, work.cancelled);
        });
    }

    Task retire()
    {
        retiring_ = true;
        for (const auto& work : active_) work->stop.requestCancel();
        if (active_.isEmpty()) drained_.resolve();
        return drained_.task();
    }

private:
    Task submit(const QString& id, pr::CancellationToken caller, std::shared_ptr<UserQuestionResult> output,
                QuestionWork::Job job)
    {
        if (retiring_ || lifetime_.isCancellationRequested())
            return pr::failedTask(makeError(ErrorCode::ServiceRetiring, "Agent user question service is retiring"));
        if (caller.isCancellationRequested()) return pr::failedTask(cancelledQuestion());
        if (active_.contains(id))
            return pr::failedTask(makeError(ErrorCode::ConfigConflict, "User question Run is already advancing"));

        auto work = std::make_shared<QuestionWork>(std::move(caller), lifetime_);
        work->output = std::move(output);
        active_.insert(id, work);
        if (!timer_.isActive()) timer_.start();
        try {
            work->launch(std::move(job));
        } catch (...) {
            finish(id, work, makeError(ErrorCode::CallbackFailed, "Cannot start Agent user question"));
        }
        return work->done.task();
    }

    void poll()
    {
        const auto pending = active_;
        for (auto entry = pending.cbegin(); entry != pending.cend(); ++entry) {
            const auto& work = entry.value();
            if (work->cancelled()) work->stop.requestCancel();
            const auto result = work->poll();
            if (!result) continue;
            if (work->cancelled()) {
                finish(entry.key(), work, cancelledQuestion());
            } else if (!result->hasValue()) {
                finish(entry.key(), work, result->error());
            } else {
                if (work->output) *work->output = std::move(work->value);
                finish(entry.key(), work);
            }
        }
    }

    void finish(const QString& id, const std::shared_ptr<QuestionWork>& work, std::optional<pr::ErrorInfo> error = {})
    {
        active_.remove(id);
        if (error) work->done.reject(std::move(*error));
        else work->done.resolve();
        if (active_.isEmpty()) {
            timer_.stop();
            if (retiring_) drained_.resolve();
        }
    }

    pr::ServiceRef<UserQuestionModelPort> model_;
    QString databasePath_;
    pr::CancellationToken lifetime_;
    QHash<QString, std::shared_ptr<QuestionWork>> active_;
    QTimer timer_;
    pr::Promise<void> drained_;
    bool retiring_ = false;
};
}

plugin_runtime::Runtime userQuestionRuntime()
{
    return pr::Runtime([](pr::Context context) {
        auto model = context.consume<UserQuestionModelPort>({userQuestionModelKey});
        if (!model.hasValue()) return pr::failedTask(model.error());
        const auto config = QJsonDocument::fromJson(QByteArray::fromStdString(context.config())).object();
        const auto configured = config.value(QStringLiteral("questionJournalDir"));
        auto path = configured.toString();
        if (!configured.isUndefined() && (!configured.isString() || !QDir::isAbsolutePath(path)))
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "questionJournalDir must be an absolute directory"));
        if (path.isEmpty()) {
            const auto profile = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
            if (!profile.isEmpty()) path = QDir(profile).filePath(QStringLiteral("loom-ai-agent/questions"));
        }
        if (path.isEmpty() || !QDir().mkpath(path))
            return pr::failedTask(makeError(ErrorCode::ConfigIo, "Cannot create Agent user question journal directory"));

        auto service = std::make_shared<UserQuestions>(model.value(), QDir(path).filePath(QStringLiteral("question-runs.sqlite3")));
        const auto lifetime = context.effect([service](pr::EffectSetupContext scope) {
            service->bindLifetime(scope.cancellation());
            const auto cleanup = scope.addCleanup([service] { return service->retire(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, "agent.user-questions");
        if (!lifetime.hasValue()) return pr::failedTask(lifetime.error());
        const auto port = context.provide<UserQuestionPort>({userQuestionKey}, service);
        return port.hasValue() ? lifetime.value().ready() : pr::failedTask(port.error());
    }, {pr::ServiceRequirement::of<UserQuestionModelPort>({userQuestionModelKey})},
       {pr::ServiceOutput::of<UserQuestionPort>({userQuestionKey})});
}
