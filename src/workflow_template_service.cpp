#include "workflow_template_service.hpp"

#include "coverage_review_engine.hpp"
#include "coverage_review_template.hpp"
#include "owner_port_work.hpp"

#include <QDebug>
#include <QDir>
#include <QHash>
#include <QJsonDocument>
#include <QStandardPaths>
#include <QTimer>
#include <chrono>
#include <vector>

namespace {
namespace pr = plugin_runtime;
namespace coverage = loom_ai::coverage_review;
using namespace loom_ai::ports;
using pr::ErrorCode;
using pr::makeError;

enum class Operation { Start, Resume, Inspect, Cancel };

QString runtimeKey(const WorkflowRunIdentity& identity, Operation operation)
{
    const auto& owner = identity.owner;
    auto key = owner.historyId + QChar(0) + owner.runId;
    if (operation == Operation::Inspect) key.append(QChar(0));
    return key;
}

ErrorCode codeFor(coverage::Code code)
{
    switch (code) {
    case coverage::Code::Invalid: return ErrorCode::InvalidArgument;
    case coverage::Code::Conflict: return ErrorCode::ConfigConflict;
    case coverage::Code::Storage: return ErrorCode::ConfigIo;
    case coverage::Code::Protocol: return ErrorCode::AbiProtocol;
    case coverage::Code::NotFound: return ErrorCode::RecoveryFailed;
    }
    return ErrorCode::CallbackFailed;
}

struct Receipt {
    std::shared_ptr<WorkflowRunSnapshot> output;
    pr::Promise<void> done;
};

struct TemplateWork final : OwnerPortWork {
    TemplateWork(Operation operation, WorkflowRunIdentity identity, pr::CancellationToken caller,
                 pr::CancellationToken lifetime, pr::CancellationToken retiring)
        : OwnerPortWork([this] { return stopReason() != coverage::StopReason::None; }),
          operation(operation), identity(std::move(identity)), caller(std::move(caller)),
          lifetime(std::move(lifetime)), retiring(std::move(retiring)) {}

    using Job = std::function<WorkflowRunSnapshot(TemplateWork&)>;

    Task receipt(std::shared_ptr<WorkflowRunSnapshot> output)
    {
        receipts.push_back({std::move(output), {}});
        return receipts.back().done.task();
    }

    bool executes() const { return operation == Operation::Start || operation == Operation::Resume; }

    coverage::StopReason stopReason() const
    {
        if (userCancel.token().isCancellationRequested()) return coverage::StopReason::Cancelled;
        if (caller.isCancellationRequested() || lifetime.isCancellationRequested() || retiring.isCancellationRequested())
            return coverage::StopReason::Interrupted;
        return coverage::StopReason::None;
    }

    void launch(Job job)
    {
        worker = std::async(std::launch::async, [this, job = std::move(job)] {
            using Result = pr::Result<WorkflowRunSnapshot>;
            try {
                return Result::success(job(*this));
            } catch (const coverage::Error& error) {
                return Result::failure(makeError(codeFor(error.code), error.what()));
            } catch (const PortFailure& failure) {
                return Result::failure(failure.error);
            } catch (...) {
                return Result::failure(makeError(ErrorCode::CallbackFailed, "Agent workflow could not finish"));
            }
        });
    }

    coverage::Hooks hooks(pr::ServiceRef<WorkflowStageModelPort> model, WorkflowChanged changed)
    {
        return {
            [this, model = std::move(model)](WorkflowStagePrompt prompt) {
                return onOwner([&] {
                    checkAdmission();
                    auto output = std::make_shared<QJsonObject>();
                    return invoke([&] {
                        return model.invoke([this, output, prompt = std::move(prompt)](WorkflowStageModelPort& port) mutable {
                            if (cancelled()) return pr::failedTask(makeError(ErrorCode::OperationCancelled, "Workflow stage stopped"));
                            return port.generate(std::move(prompt), modelCancel.token(), output);
                        });
                    }, [output] { return std::move(*output); });
                }).get();
            },
            [this] { return stopReason(); },
            [this, changed = std::move(changed)](const WorkflowRunSnapshot& snapshot) {
                if (!changed) return;
                onOwner([&] {
                    try {
                        changed(snapshot);
                    } catch (...) {
                        qWarning() << "Loom AI Agent: workflow state observer failed";
                    }
                });
            }
        };
    }

    std::optional<pr::Result<WorkflowRunSnapshot>> poll()
    {
        if (executes() && cancelled()) modelCancel.requestCancel();
        settlePort();
        if (worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return {};
        return worker.get();
    }

    const Operation operation;
    const WorkflowRunIdentity identity;
    const pr::CancellationToken caller;
    const pr::CancellationToken lifetime;
    const pr::CancellationToken retiring;
    pr::CancellationSource userCancel;
    pr::CancellationSource modelCancel;
    std::vector<Receipt> receipts;
    std::future<pr::Result<WorkflowRunSnapshot>> worker;
};

class WorkflowTemplates final : public WorkflowTemplatePort {
public:
    WorkflowTemplates(pr::ServiceRef<WorkflowStageModelPort> model, QString directory)
        : model_(std::move(model)), directory_(std::move(directory))
    {
        timer_.setInterval(15);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    void bindLifetime(pr::CancellationToken lifetime) { lifetime_ = std::move(lifetime); }

    QVector<WorkflowTemplateDefinition> templates() const override { return {coverage::definition()}; }

    Task start(WorkflowRunRequest request, pr::CancellationToken caller, WorkflowChanged changed,
               std::shared_ptr<WorkflowRunSnapshot> output) override
    {
        return execute(Operation::Start, std::move(request), std::move(caller), std::move(changed), std::move(output));
    }

    Task resume(WorkflowRunRequest request, pr::CancellationToken caller, WorkflowChanged changed,
                std::shared_ptr<WorkflowRunSnapshot> output) override
    {
        return execute(Operation::Resume, std::move(request), std::move(caller), std::move(changed), std::move(output));
    }

    Task inspect(WorkflowRunIdentity identity, std::shared_ptr<WorkflowRunSnapshot> output) override
    {
        return submit(Operation::Inspect, identity, {}, std::move(output),
            [directory = directory_, identity](TemplateWork&) { return coverage::inspect(directory, identity); });
    }

    Task cancel(WorkflowRunIdentity identity, std::shared_ptr<WorkflowRunSnapshot> output) override
    {
        if (!validWorkflowIdentity(identity) || !output) return invalid();
        if (stopping()) return unavailable();
        const auto work = active_.value(runtimeKey(identity, Operation::Cancel));
        if (work) {
            if (!sameWorkflowIdentity(identity, work->identity)) return conflict();
            const auto task = work->receipt(std::move(output));
            work->userCancel.requestCancel();
            work->modelCancel.requestCancel();
            return task;
        }
        return submit(Operation::Cancel, identity, {}, std::move(output),
            [directory = directory_, identity](TemplateWork&) { return coverage::cancel(directory, identity); });
    }

    Task retire()
    {
        retirement_.requestCancel();
        for (const auto& work : active_) work->modelCancel.requestCancel();
        if (active_.isEmpty()) drained_.resolve();
        return drained_.task();
    }

private:
    static Task invalid() { return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid workflow Run request")); }
    static Task conflict() { return pr::failedTask(makeError(ErrorCode::ConfigConflict, "Workflow Run is already in use")); }
    static Task unavailable() { return pr::failedTask(makeError(ErrorCode::ServiceRetiring, "Workflow service is retiring")); }

    bool stopping() const { return retirement_.token().isCancellationRequested() || lifetime_.isCancellationRequested(); }

    Task execute(Operation operation, WorkflowRunRequest request, pr::CancellationToken caller,
                 WorkflowChanged changed, std::shared_ptr<WorkflowRunSnapshot> output)
    {
        if (!validWorkflowRequest(request) || !coverage::validFields(request.fields)) return invalid();
        const auto identity = request.identity;
        return submit(operation, identity, std::move(caller), std::move(output),
            [directory = directory_, model = model_, operation, request = std::move(request), changed = std::move(changed)]
            (TemplateWork& work) mutable {
                return coverage::execute(directory, request, operation == Operation::Resume,
                                         work.hooks(std::move(model), std::move(changed)));
            });
    }

    Task submit(Operation operation, WorkflowRunIdentity identity, pr::CancellationToken caller,
                std::shared_ptr<WorkflowRunSnapshot> output, TemplateWork::Job job)
    {
        if (!output || !validWorkflowIdentity(identity)) return invalid();
        if (stopping()) return unavailable();
        if (caller.isCancellationRequested()) return pr::failedTask(makeError(ErrorCode::OperationCancelled, "Workflow Run interrupted"));
        const auto key = runtimeKey(identity, operation);
        if (active_.contains(key)) return conflict();

        auto work = std::make_shared<TemplateWork>(operation, std::move(identity), std::move(caller), lifetime_, retirement_.token());
        const auto task = work->receipt(std::move(output));
        active_.insert(key, work);
        if (!timer_.isActive()) timer_.start();
        try {
            work->launch(std::move(job));
        } catch (...) {
            finish(key, work, pr::Result<WorkflowRunSnapshot>::failure(makeError(ErrorCode::CallbackFailed, "Cannot start Agent workflow")));
        }
        return task;
    }

    void poll()
    {
        const auto pending = active_;
        for (auto entry = pending.cbegin(); entry != pending.cend(); ++entry) {
            const auto result = entry.value()->poll();
            if (result) finish(entry.key(), entry.value(), *result);
        }
    }

    void finish(const QString& key, const std::shared_ptr<TemplateWork>& work, const pr::Result<WorkflowRunSnapshot>& result)
    {
        active_.remove(key);
        for (auto& receipt : work->receipts) {
            if (result.hasValue()) {
                *receipt.output = result.value();
                receipt.done.resolve();
            } else {
                receipt.done.reject(result.error());
            }
        }
        if (active_.isEmpty()) {
            timer_.stop();
            if (stopping()) drained_.resolve();
        }
    }

    pr::ServiceRef<WorkflowStageModelPort> model_;
    QString directory_;
    pr::CancellationToken lifetime_;
    pr::CancellationSource retirement_;
    QHash<QString, std::shared_ptr<TemplateWork>> active_;
    QTimer timer_;
    pr::Promise<void> drained_;
};
}

pr::Runtime workflowTemplateRuntime()
{
    return pr::Runtime([](pr::Context context) {
        auto model = context.consume<WorkflowStageModelPort>({workflowStageModelKey});
        if (!model.hasValue()) return pr::failedTask(model.error());
        const auto config = QJsonDocument::fromJson(QByteArray::fromStdString(context.config())).object();
        const auto configured = config.value(QStringLiteral("workflowDir"));
        auto directory = configured.toString();
        if (!configured.isUndefined() && (!configured.isString() || !QDir::isAbsolutePath(directory)))
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "workflowDir must be an absolute directory"));
        if (directory.isEmpty()) {
            const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
            if (!local.isEmpty()) directory = QDir(local).filePath(QStringLiteral("loom-ai-agent/workflows"));
        }
        if (directory.isEmpty()) return pr::failedTask(makeError(ErrorCode::ConfigIo, "No Agent workflow directory"));

        auto service = std::make_shared<WorkflowTemplates>(model.value(), QDir(directory).filePath(QStringLiteral("templates")));
        const auto lifetime = context.effect([service](pr::EffectSetupContext scope) {
            service->bindLifetime(scope.cancellation());
            auto cleanup = scope.addCleanup([service] { return service->retire(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, "agent.workflow-templates");
        if (!lifetime.hasValue()) return pr::failedTask(lifetime.error());
        const auto port = context.provide<WorkflowTemplatePort>({workflowTemplateKey}, service);
        return port.hasValue() ? lifetime.value().ready() : pr::failedTask(port.error());
    }, {pr::ServiceRequirement::of<WorkflowStageModelPort>({workflowStageModelKey})},
       {pr::ServiceOutput::of<WorkflowTemplatePort>({workflowTemplateKey})});
}
