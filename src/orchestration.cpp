#include "orchestration.hpp"
#include "delegated_review.hpp"
#include "delegated_review_receipt.hpp"
#include "goal_control_engine.hpp"
#include "owner_port_work.hpp"
#include "wuwe_engine.hpp"
#include "workflow_ports.hpp"
#include <QJsonDocument>
#include <QObject>
#include <QSet>
#include <algorithm>
#include <chrono>
#include <future>
#include <type_traits>
#include <utility>

namespace pr = plugin_runtime;
namespace engine = loom_ai::engine;
namespace wf = loom_ai::workflow;
namespace dg = loom_ai::delegation;
using namespace loom_ai::ports;

namespace {
engine::Tool frameworkTool(const ToolDescription& tool)
{
    const auto schema = tool.function.value("parameters").toObject();
    return {tool.name.toStdString(), tool.generation.toStdString(),
            tool.function.value("description").toString().toStdString(),
            QJsonDocument(schema).toJson(QJsonDocument::Compact).toStdString()};
}

bool sameWorkspaceSearchTool(const ToolDescription& left, const ToolDescription& right)
{
    return left.name == right.name && left.generation == right.generation && left.function == right.function;
}

auto workspaceSearchSkillExpired()
{
    return pr::makeError(pr::ErrorCode::OperationCancelled, "Workspace search skill dependency changed");
}

bool oneQueryMember(const std::string& json)
{
    // The parsed object must have one string member. Check the original text
    // as well, since the Qt parser retains only the last duplicate member.
    bool quoted = false;
    bool escaped = false;
    int separators = 0;
    for (const char ch : json) {
        if (escaped) escaped = false;
        else if (quoted && ch == '\\') escaped = true;
        else if (ch == '"') quoted = !quoted;
        else if (!quoted && ch == ':' && ++separators > 1) return false;
    }
    return separators == 1;
}

QString activateSkill(const QString& token, const std::function<loom_ai::skills::Projection()>& activate)
{
    const auto p = activate();
    const auto instructions = QString::fromStdString(p.instructions);
    if (skillPresetId(QString::fromStdString(p.id), QString::fromStdString(p.version),
                      QString::fromStdString(p.activationHex), instructions) != token)
        throw PortFailure{pr::makeError(pr::ErrorCode::ConfigConflict, "Skill activation changed")};
    return instructions;
}

pr::ErrorCode codeFor(engine::Code code)
{
    switch (code) {
    case engine::Code::Protocol: return pr::ErrorCode::AbiProtocol;
    case engine::Code::Limit: return pr::ErrorCode::StepLimitExceeded;
    case engine::Code::MissingTool: return pr::ErrorCode::DependencyMissing;
    case engine::Code::Cancelled: return pr::ErrorCode::OperationCancelled;
    }
    return pr::ErrorCode::CallbackFailed;
}

pr::ErrorCode codeFor(wf::Code code)
{
    switch (code) {
    case wf::Code::Conflict: return pr::ErrorCode::ConfigConflict;
    case wf::Code::Interrupted: return pr::ErrorCode::DependencyMissing;
    case wf::Code::Denied:
    case wf::Code::Cancelled: return pr::ErrorCode::OperationCancelled;
    case wf::Code::Storage: return pr::ErrorCode::ConfigIo;
    case wf::Code::Protocol: return pr::ErrorCode::AbiProtocol;
    }
    return pr::ErrorCode::CallbackFailed;
}
pr::ErrorCode codeFor(dg::ReceiptErrorCode code)
{
    switch (code) {
    case dg::ReceiptErrorCode::Invalid: return pr::ErrorCode::InvalidArgument;
    case dg::ReceiptErrorCode::Busy:
    case dg::ReceiptErrorCode::Duplicate: return pr::ErrorCode::ConfigConflict;
    case dg::ReceiptErrorCode::Storage: return pr::ErrorCode::ConfigIo;
    }
    return pr::ErrorCode::CallbackFailed;
}

struct OwnerWork : OwnerPortWork {
    using OwnerPortWork::OwnerPortWork;
    std::future<pr::Result<QString>> worker;

    template<class Port, class Input, class Output>
    Output callGateway(const pr::ServiceRef<Port>& gateway, Input input, const pr::CancellationToken& token,
                       Task (Port::*method)(Input, pr::CancellationToken, std::shared_ptr<Output>))
    {
        return onOwner([this, &gateway, input = std::move(input), token, method]() mutable {
            checkAdmission();
            auto output = std::make_shared<Output>();
            return invoke([&] {
                return gateway.invoke([input = std::move(input), token, output, method](Port& port) mutable {
                    return (port.*method)(std::move(input), token, output);
                });
            }, [output] { return *output; });
        }).get();
    }

    template<class Port, class Identity, class Reply, class Validate>
    std::string completeModel(const char* prompt, const pr::ServiceRef<Port>& gateway, const Identity& identity,
                              const pr::CancellationToken& token, Reply& reply, Validate validate)
    {
        std::string outputText;
        engine::Hooks hooks;
        hooks.catalog = [] { return std::vector<engine::Tool>{}; };
        hooks.cancelled = cancelled;
        hooks.model = [&](int step, const std::string& continuation, const std::vector<engine::Tool>&) {
            if (step != 1 || continuation != "[]")
                throw engine::Error(engine::Code::Protocol, "Unexpected prepared model step");
            reply = onOwner([&] {
                checkAdmission();
                auto output = std::make_shared<Reply>();
                return invoke([&] {
                    return gateway.invoke([identity, token, output](Port& port) {
                        return port.evaluate(identity, token, output);
                    });
                }, [output] { return *output; });
            }).get();
            outputText = validate(reply);
            return engine::ModelReply{outputText, "[]"};
        };
        auto result = engine::run(prompt, std::move(hooks));
        if (result != outputText)
            throw engine::Error(engine::Code::Protocol, "Prepared model output changed during orchestration");
        return result;
    }

    void launch(std::function<std::string()> run)
    {
        using Result = pr::Result<QString>;
        worker = std::async(std::launch::async, [run = std::move(run)] {
            try {
                const auto answer = QString::fromStdString(run());
                if (answer.trimmed().isEmpty())
                    return Result::failure(pr::makeError(pr::ErrorCode::AbiProtocol, "Model returned an empty answer"));
                return Result::success(answer);
            } catch (const PortFailure& failure) {
                return Result::failure(failure.error);
            } catch (const engine::Error& error) {
                return Result::failure(pr::makeError(codeFor(error.code), error.what()));
            } catch (const wf::Error& error) {
                return Result::failure(pr::makeError(codeFor(error.code), error.what()));
            } catch (const dg::ReceiptError& error) {
                return Result::failure(pr::makeError(codeFor(error.code), error.what()));
            } catch (const std::exception& error) {
                return Result::failure(pr::makeError(pr::ErrorCode::CallbackFailed, error.what()));
            } catch (...) {
                return Result::failure(pr::makeError(pr::ErrorCode::CallbackFailed, "Agent callback failed"));
            }
        });
    }

    std::optional<pr::Result<QString>> pollResult()
    {
        settlePort();
        if (!worker.valid() || worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return {};
        return worker.get();
    }
};
}

std::optional<ToolDescription> literalWorkspaceSearchTool(const BoundPort<WorkspaceSearchToolPort>& binding)
{
    if (binding.lifetime.isCancellationRequested()) return {};
    ToolDescription descriptor;
    const auto call = binding.service.withService([&](WorkspaceSearchToolPort& port) { descriptor = port.describe(); });
    if (!call.hasValue() || binding.lifetime.isCancellationRequested() || descriptor.name != workspaceSearchToolName ||
        descriptor.function.value("name").toString() != descriptor.name || descriptor.generation.isEmpty()) return {};
    return descriptor;
}

struct Orchestration::State final : OwnerWork {
    State(pr::ServiceRef<ModelPort> model, pr::ServiceRef<HarnessPort> harness, RunInput input,
          bool offerMaterials, Delta delta, Update update, std::function<bool()> cancelled,
          std::optional<BoundPort<AgentContextPort>> context)
        : OwnerWork(std::move(cancelled)), model(std::move(model)), harness(std::move(harness)), input(std::move(input)),
          offerMaterials(offerMaterials), delta(std::move(delta)), update(std::move(update)), context(std::move(context)) {}

    pr::ServiceRef<ModelPort> model;
    pr::ServiceRef<HarnessPort> harness;
    std::optional<pr::ServiceRef<RunToolsPort>> platform;
    std::optional<WorkspaceSearchPorts> workspace;
    std::optional<ToolDescription> workspaceSkillTool;
    RunInput input;
    bool offerMaterials;
    Delta delta;
    Update update;
    QVector<ToolDescription> advertised;
    QStringList references;
    QString actionId;
    QSet<QString> discoveredFiles;
    pr::CancellationToken workspaceSearchLifetime, workspaceReadLifetime;
    std::function<bool(const QString&, bool)> workspaceAnswer;
    const std::optional<BoundPort<AgentContextPort>> context;
    struct ContextBounds { int limit; int availableOmissions; };
    // Only the Wuwe worker updates budget policy for this Run.
    std::optional<ContextBounds> contextBounds;
    int retainedOmissions = 0;
    bool contextUnsupported = false;

    bool workspaceBindingRetired() const
    {
        return workspace && (workspaceSearchLifetime.isCancellationRequested() || workspaceReadLifetime.isCancellationRequested() ||
            (!available(workspace->literal) && !available(workspace->query)));
    }

    bool workspaceProviderRetired() const
    {
        if (workspaceBindingRetired()) return true;
        if (!workspaceSkillTool) return false;
        const auto current = literalWorkspaceSearchTool(*workspace->literal);
        return !current || !sameWorkspaceSearchTool(*workspaceSkillTool, *current);
    }

    bool workspaceSkillRevoked() const { return workspaceSkillTool && (cancelled() || workspaceProviderRetired()); }

    bool acceptsWorkspaceSkillTool(WorkspaceSearchToolPort& port) const
    {
        return !workspaceSkillTool || (!cancelled() && !workspace->literal->lifetime.isCancellationRequested() &&
                                      sameWorkspaceSearchTool(*workspaceSkillTool, port.describe()));
    }

    bool contextProviderRetired() const { return context && context->lifetime.isCancellationRequested(); }

    void checkAdmission() const
    {
        OwnerWork::checkAdmission();
        if (workspaceProviderRetired())
            throw engine::Error(engine::Code::Cancelled, "Workspace search provider retired");
        if (contextProviderRetired())
            throw engine::Error(engine::Code::Cancelled, "Agent context provider retired");
    }

    Delta stream()
    {
        return [this](const QString& text) {
            if (delta && !cancelled() && !workspaceBindingRetired() && !contextProviderRetired()) delta(text);
        };
    }

    void workspaceCatalog()
    {
        if (workspaceSkillTool) {
            advertised.append(*workspaceSkillTool);
            return;
        }
        if (available(workspace->literal)) {
            ToolDescription descriptor;
            const auto access = workspace->literal->service.withService([&](WorkspaceSearchToolPort& port) { descriptor = port.describe(); });
            if (!access.hasValue()) throw PortFailure{access.error()};
            if (descriptor.name != workspaceSearchToolName || descriptor.generation.isEmpty() ||
                descriptor.function.value("name").toString() != descriptor.name)
                throw engine::Error(engine::Code::MissingTool, "Workspace search generation unavailable");
            advertised.append(descriptor);
        }
        if (available(workspace->query)) {
            QVector<ToolDescription> descriptors;
            const auto access = workspace->query->service.withService([&](WorkspaceQueryToolPort& port) { descriptors = port.tools(); });
            if (!access.hasValue()) throw PortFailure{access.error()};
            for (const auto kind : {WorkspaceQueryKind::Glob, WorkspaceQueryKind::Regex}) {
                const auto name = workspaceQueryToolName(kind);
                QString generation;
                for (const auto& descriptor : descriptors) {
                    if (descriptor.name != name) continue;
                    if (!generation.isEmpty() || descriptor.generation.isEmpty() || descriptor.function.value("name") != name)
                        throw engine::Error(engine::Code::Protocol, "Invalid workspace query tool descriptor");
                    generation = descriptor.generation;
                }
                if (!generation.isEmpty()) advertised.append(workspaceQueryToolDescription(kind, generation));
            }
        }
        if (advertised.isEmpty()) throw engine::Error(engine::Code::MissingTool, "Workspace search tools unavailable");
    }

    std::vector<engine::Tool> catalog(int modelStep = 0)
    {
        checkAdmission();
        advertised.clear();
        std::vector<engine::Tool> tools;
        if (platform) {
            if (modelStep == 1) {
                const auto loaded = platform->withService([&](RunToolsPort& port) { advertised = port.tools(input.runId); });
                if (!loaded.hasValue()) throw PortFailure{loaded.error()};
                if (advertised.isEmpty()) throw engine::Error(engine::Code::MissingTool, "Platform tools retired");
                for (const auto& item : advertised) tools.push_back(frameworkTool(item));
            }
            return tools;
        }
        if (workspace) {
            if (modelStep == 1) workspaceCatalog();
            else if (modelStep == 2 && !discoveredFiles.isEmpty() && available(workspace->read)) {
                ToolDescription descriptor;
                const auto access = workspace->read->service.withService([&](WorkspaceReadToolPort& port) { descriptor = port.describe(); });
                if (!access.hasValue()) throw PortFailure{access.error()};
                if (descriptor.name != workspaceReadToolName || descriptor.generation.isEmpty() ||
                    descriptor.function.value("name") != descriptor.name)
                    throw engine::Error(engine::Code::Protocol, "Invalid workspace read tool descriptor");
                advertised.append(workspaceReadToolDescription(descriptor.generation));
            }
            for (const auto& descriptor : advertised) tools.push_back(frameworkTool(descriptor));
            return tools;
        }
        if (!offerMaterials || input.materialIds.isEmpty()) return tools;
        const auto loaded = harness.withService([&](HarnessPort& port) {
            for (const auto& tool : port.tools()) {
                if (tool.name != QStringLiteral("read_material") || tool.generation.isEmpty()) continue;
                advertised.append(tool);
                tools.push_back(frameworkTool(tool));
            }
        });
        if (!loaded.hasValue()) throw PortFailure{loaded.error()};
        return tools;
    }

    ModelStep modelStep(const std::string& continuation) const
    {
        checkAdmission();
        const auto messages = QJsonDocument::fromJson(QByteArray::fromStdString(continuation));
        if (!messages.isArray())
            throw PortFailure{pr::makeError(pr::ErrorCode::AbiProtocol, "Invalid framework continuation")};
        return {input.runId, messages.array(), advertised, references, input.cancel};
    }

    std::future<AgentContextMeasurement> measure(ModelStep request, int omittedPairs)
    {
        checkAdmission();
        auto output = std::make_shared<AgentContextMeasurement>();
        return invoke([&] {
            return context->service.invoke([this, request = std::move(request), omittedPairs, output](AgentContextPort& port) mutable {
                if (workspaceSkillRevoked()) return pr::failedTask(workspaceSearchSkillExpired());
                return port.measure(std::move(request), omittedPairs, output);
            });
        }, [this, output] {
            checkAdmission();
            return *output;
        });
    }

    AgentContextMeasurement measureCandidate(const ModelStep& request, int omittedPairs)
    {
        auto result = onOwner([&] { return measure(request, omittedPairs); }).get();
        if (!result.supported) {
            if (contextBounds || !result.preparedCall.isEmpty())
                throw engine::Error(engine::Code::Protocol, "Agent context metering support changed during the Run");
            return result;
        }
        if (result.contextLimit <= 0 || result.promptTokens <= 0 || result.availableOmissions < omittedPairs ||
            (result.promptTokens < result.contextLimit) != !result.preparedCall.isEmpty() ||
            (!result.preparedCall.isEmpty() && result.preparedCall.trimmed().isEmpty()))
            throw engine::Error(engine::Code::Protocol, "Invalid Agent context measurement");
        if (!contextBounds) contextBounds = ContextBounds{result.contextLimit, result.availableOmissions};
        else if (result.contextLimit != contextBounds->limit || result.availableOmissions != contextBounds->availableOmissions)
            throw engine::Error(engine::Code::Protocol, "The admitted Agent context range or budget changed");
        return result;
    }

    QString prepareMeasuredCall(const ModelStep& request)
    {
        if (!context || contextUnsupported) return {};
        auto candidate = measureCandidate(request, retainedOmissions);
        if (!candidate.supported) {
            contextUnsupported = true;
            return {};
        }
        const int limit = contextBounds->limit;
        const int inputBudget = limit - std::clamp(limit / 8, 1, 256);
        if (candidate.promptTokens <= inputBudget) return candidate.preparedCall;

        int low = retainedOmissions;
        int high = contextBounds->availableOmissions;
        if (low == high)
            throw engine::Error(engine::Code::Limit, "The Agent context leaves too little room for a model reply");
        candidate = measureCandidate(request, high);
        if (candidate.promptTokens > inputBudget)
            throw engine::Error(engine::Code::Limit, "The Agent context leaves too little room for a model reply");

        // Refine the fit with at most four additional probes. A probe replaces
        // the preceding receipt, so only the latest fitting request may launch.
        constexpr int maximumMidpointProbes = 4;
        int last = high;
        int fittingTokens = candidate.promptTokens;
        for (int probe = 0; probe < maximumMidpointProbes && high - low > 1; ++probe) {
            last = low + (high - low) / 2;
            candidate = measureCandidate(request, last);
            if (candidate.promptTokens <= inputBudget) {
                high = last;
                fittingTokens = candidate.promptTokens;
            } else {
                low = last;
            }
        }
        if (last != high) {
            candidate = measureCandidate(request, high);
            if (candidate.promptTokens != fittingTokens)
                throw engine::Error(engine::Code::Protocol, "The selected Agent context measurement changed");
        }
        retainedOmissions = high;
        return candidate.preparedCall;
    }

    std::future<engine::ModelReply> generate(int step, ModelStep request, QString preparedCall)
    {
        checkAdmission();
        if (update) update({"agent.model." + QString::number(step), "progress", QStringLiteral("正在调用模型")});
        checkAdmission();
        auto output = std::make_shared<ModelReply>();
        const int actionLimit = request.tools.isEmpty() ? 0 : 1;
        return invoke([&] {
            if (!preparedCall.isEmpty()) {
                return context->service.invoke([this, runId = std::move(request.runId), cancel = request.cancel,
                                                receipt = std::move(preparedCall), output](AgentContextPort& port) mutable {
                    if (workspaceSkillRevoked()) return pr::failedTask(workspaceSearchSkillExpired());
                    return port.generateMeasured(std::move(runId), std::move(receipt), std::move(cancel), stream(), output);
                });
            }
            return model.invoke([this, request = std::move(request), output](ModelPort& port) mutable {
                if (workspaceSkillRevoked()) return pr::failedTask(workspaceSearchSkillExpired());
                return port.generate(std::move(request), stream(), output);
            });
        }, [this, output, actionLimit] {
            if ((workspace || platform) && output->toolCalls.size() > actionLimit)
                throw engine::Error(engine::Code::Protocol, "This model step accepts at most one advertised call");
            return engine::ModelReply{output->text.toStdString(),
                QJsonDocument(output->toolCalls).toJson(QJsonDocument::Compact).toStdString()};
        });
    }

    std::future<std::string> execute(const std::string& id, const engine::Tool& tool, const QJsonObject& args,
                                     bool returnText)
    {
        checkAdmission();
        actionId = QString::fromStdString(id);
        ToolAction action{input.runId, actionId, QString::fromStdString(tool.name),
                          QString::fromStdString(tool.generation), args};
        auto output = std::make_shared<ToolReply>();
        return invoke([&] {
            return harness.invoke([this, action = std::move(action), output](HarnessPort& port) mutable {
                return port.execute(input, std::move(action), update, output);
            });
        }, [this, output, returnText] {
            for (const auto& ref : output->references) {
                if (!input.materialIds.contains(ref))
                    throw PortFailure{pr::makeError(pr::ErrorCode::AbiProtocol, "Tool returned an out-of-scope reference")};
                if (!references.contains(ref)) references.append(ref);
            }
            return returnText ? output->text.toStdString() : std::string{};
        }, [this] { actionId.clear(); });
    }

    /** @brief 将原始参数及两个编号交给 Harness。只有已确认披露的投影可进入 Wuwe 续写。 */
    std::future<std::string> executePlatform(const std::string& id, const engine::Tool& tool,
                                             const std::string& wire, const std::string& bytes)
    {
        checkAdmission();
        PlatformAction action{{input.runId, QString::fromStdString(wire), QString::fromStdString(tool.name),
                               QByteArray::fromStdString(bytes)}, QString::fromStdString(id),
                               QString::fromStdString(tool.generation)};
        auto output = std::make_shared<PlatformResult>();
        return invoke([&] {
            return platform->invoke([this, action = std::move(action), output](RunToolsPort& port) mutable {
                return port.execute(std::move(action), update, output);
            });
        }, [output] {
            if (output->state == PlatformState::Completed && !output->projection.isEmpty())
                return output->projection.toStdString();
            if (output->state == PlatformState::Cancelled || output->state == PlatformState::Denied)
                throw PortFailure{pr::makeError(pr::ErrorCode::OperationCancelled, "平台操作已取消或未获批准")};
            const auto message = output->state == PlatformState::Withheld ? "业务已执行，结果未发送给模型" :
                                 output->state == PlatformState::Reconcile ? "业务结果待核实，请勿重复执行" : "平台工具不可用";
            throw PortFailure{pr::makeError(pr::ErrorCode::CallbackFailed, message)};
        });
    }

    template<class Port, class Action>
    std::future<std::string> executeWorkspace(const std::optional<BoundPort<Port>>& binding, Action action)
    {
        checkAdmission();
        if (!available(binding)) throw engine::Error(engine::Code::Cancelled, "Selected workspace tool provider retired");
        actionId = action.actionId;
        if constexpr (std::is_same_v<Port, WorkspaceReadToolPort>) workspaceReadLifetime = binding->lifetime;
        else workspaceSearchLifetime = binding->lifetime;
        workspaceAnswer = [this, service = binding->service](const QString& action, bool allow) {
            bool accepted = false;
            const auto access = service.withService([&](Port& port) {
                if constexpr (std::is_same_v<Port, WorkspaceSearchToolPort>)
                    if (!acceptsWorkspaceSkillTool(port)) return;
                accepted = port.answer(input.runId, action, allow);
            });
            return access.hasValue() && accepted;
        };
        auto output = std::make_shared<ToolReply>();
        return invoke([&] {
            return binding->service.invoke([this, action = std::move(action), output](Port& port) mutable {
                if constexpr (std::is_same_v<Port, WorkspaceSearchToolPort>)
                    if (!acceptsWorkspaceSkillTool(port)) return pr::failedTask(workspaceSearchSkillExpired());
                return port.execute(std::move(action), input.cancel, update, output);
            });
        }, [this, output] {
            if (workspaceProviderRetired()) throw engine::Error(engine::Code::Cancelled, "Workspace search provider retired");
            const auto bytes = output->text.toUtf8();
            if (!output->references.isEmpty() || bytes.size() > maxWorkspaceToolResultBytes)
                throw engine::Error(engine::Code::Protocol, "Invalid workspace tool reply");
            const auto body = QJsonDocument::fromJson(bytes);
            if (!body.isObject()) throw engine::Error(engine::Code::Protocol, "Invalid workspace tool reply");
            if constexpr (!std::is_same_v<Port, WorkspaceReadToolPort>) {
                if (available(workspace->read)) {
                    const auto object = body.object();
                    for (const auto* key : {"matches", "paths"}) {
                        for (const auto& hit : object.value(key).toArray()) {
                            const auto file = hit.toObject().value("file").toString();
                            if (validWorkspaceReadPath(file)) discoveredFiles.insert(file);
                        }
                    }
                }
            }
            return bytes.toStdString();
        }, [this] { actionId.clear(); workspaceAnswer = {}; });
    }

    std::future<std::string> executeSearch(const std::string& id, const engine::Tool& tool, const std::string& wireCall,
                                          const QJsonObject& args, const std::string& raw)
    {
        const auto action = QString::fromStdString(id);
        const auto wire = QString::fromStdString(wireCall);
        const auto generation = QString::fromStdString(tool.generation);
        if (workspaceSkillTool && (tool.name != workspaceSearchToolName || generation != workspaceSkillTool->generation))
            throw engine::Error(engine::Code::Protocol, "Workspace search skill received a different tool");
        if (tool.name == workspaceReadToolName) {
            const auto file = workspaceReadToolArguments(QString::fromStdString(raw));
            if (!file || !discoveredFiles.contains(*file))
                throw engine::Error(engine::Code::Protocol, "Workspace read requires a file discovered by this Run");
            return executeWorkspace(workspace->read, WorkspaceReadAction{input.runId, action, wire, generation, *file});
        }
        if (tool.name != workspaceSearchToolName) {
            const auto query = workspaceQueryToolArguments(QString::fromStdString(tool.name), QString::fromStdString(raw));
            if (!query) throw engine::Error(engine::Code::Protocol, "Invalid workspace pattern query");
            return executeWorkspace(workspace->query, WorkspaceQueryAction{input.runId, action, wire, generation, *query});
        }
        const auto query = args.value("query").toString();
        if (args.size() != 1 || !args.value("query").isString() || !oneQueryMember(raw) || query.trimmed().isEmpty() ||
            query.size() > 160 || query.contains(QLatin1Char('\r')) || query.contains(QLatin1Char('\n')) || query.contains(QChar::Null))
            throw engine::Error(engine::Code::Protocol, "Invalid workspace search query");
        return executeWorkspace(workspace->literal, WorkspaceSearchAction{input.runId, action, wire, generation, query});
    }

    std::string runAgent(const std::string& prompt)
    {
        engine::Hooks hooks;
        hooks.catalog = [this, step = 0]() mutable {
            return onOwner([this, modelStep = ++step] { return catalog(modelStep); });
        };
        hooks.model = [this](int step, const std::string& continuation, const std::vector<engine::Tool>&) {
            auto request = onOwner([&] { return modelStep(continuation); });
            auto preparedCall = prepareMeasuredCall(request);
            return onOwner([&] { return generate(step, std::move(request), std::move(preparedCall)); }).get();
        };
        hooks.execute = [this](const std::string& action, const engine::Tool& tool, const std::string& args,
                             const std::string& wireCallId) {
            return onOwner([&] {
                if (platform) return executePlatform(action, tool, wireCallId, args);
                const auto arguments = QJsonDocument::fromJson(QByteArray::fromStdString(args));
                if (!arguments.isObject()) throw engine::Error(engine::Code::Protocol, "Invalid tool arguments");
                return workspace ? executeSearch(action, tool, wireCallId, arguments.object(), args) :
                                   execute(action, tool, arguments.object(), true);
            }).get();
        };
        hooks.cancelled = cancelled;
        return engine::run(prompt, std::move(hooks));
    }

    std::string runWorkspaceSearchSkill(const pr::ServiceRef<WorkspaceSearchSkillModelPort>& gateway, const QString& presetId)
    {
        if (cancelled()) throw engine::Error(engine::Code::Cancelled, "Skill Run cancelled");
        const auto instructions = activateSkill(presetId, [this] { return loom_ai::skills::activateWorkspaceSearchSkill(*workspaceSkillTool); });
        const WorkspaceSearchSkillActivation activation{input.runId, presetId, instructions, workspaceSkillTool->generation};
        onOwner([&] {
            checkAdmission();
            if (!matchesWorkspaceSearchSkillActivation(activation, input.runId, presetId, workspaceSkillTool->generation))
                throw engine::Error(engine::Code::Protocol, "Workspace search skill activation does not match the selected Run");
            return invoke([&] {
                return gateway.invoke([this, activation](WorkspaceSearchSkillModelPort& port) {
                    if (workspaceSkillRevoked()) return pr::failedTask(workspaceSearchSkillExpired());
                    return port.activate(activation, input.cancel);
                });
            }, [this, presetId] {
                checkAdmission();
                if (update) update({"skill.activated", "skill_activated", presetId});
                checkAdmission();
                return true;
            });
        }).get();
        return runAgent(input.prompt.toStdString());
    }

    std::string runWorkflow(const WorkflowPorts& ports, const QString& directory)
    {
        const auto scope = onOwner([&] { checkAdmission(); return workflowScope(ports, input, directory); });
        wf::Hooks hooks;
        hooks.cancelled = cancelled;
        hooks.lookup = [&](const wf::Ticket& ticket) {
            return onOwner([&] { checkAdmission(); return workflowReceipt(ports, ticket); });
        };
        hooks.read = [&](const wf::Ticket& ticket) {
            onOwner([&] {
                const auto tools = catalog();
                if (tools.size() != 1) throw PortFailure{pr::makeError(pr::ErrorCode::DependencyMissing, "Material tool unavailable")};
                if (ticket.runId != scope.runId) throw wf::Error(wf::Code::Protocol, "Read must belong to this Run");
                proposeWorkflowRead(ports, input.runId, QString::fromStdString(ticket.actionId));
                return execute(ticket.actionId, tools.front(), {{"materialId", input.materialIds.front()}}, false);
            }).get();
        };
        hooks.summarize = [&](const wf::Ticket& ticket) {
            return onOwner([&] {
                checkAdmission();
                auto out = std::make_shared<AgentReply>();
                return invoke([&] {
                    return ports.gateway.invoke([this, out, ticket](WorkflowMaterialPort& port) {
                        return port.summarize(input.runId, QString::fromStdString(ticket.runId),
                            QString::fromStdString(ticket.actionId), stream(), out);
                    });
                }, [this, out] {
                    if (out->references != input.materialIds)
                        throw wf::Error(wf::Code::Protocol, "Workflow result has unexpected references");
                    references = out->references;
                    return out->text.toStdString();
                });
            }).get();
        };
        hooks.progress = [&](const std::string& id, const std::string& status) {
            onOwner([&] {
                if (!update || cancelled()) return;
                const auto step = id == "read" ? QStringLiteral("读取所选资料") : QStringLiteral("生成摘要");
                const auto state = status == "started" ? QStringLiteral("开始") :
                    status == "reused" ? QStringLiteral("已核对上次读取") : QStringLiteral("完成");
                update({QString::fromStdString("workflow." + id + "." + status), "progress", step + QStringLiteral(" · ") + state});
            });
        };
        return wf::run(scope, hooks);
    }

    template<class Submit>
    std::string runDelegatedChild(dg::Role role, const QString& directory, const QString& skillToken, Submit submit)
    {
        if (cancelled()) throw engine::Error(engine::Code::Cancelled, "Delegated task cancelled");
        const auto child = dg::childIdForRole(input.runId, role, skillToken);
        dg::ReviewReceipt receipt(directory, input.runId, child, role, skillToken);
        const auto publish = [&](dg::Event event) {
            if (role != dg::Role::Reviewer) return;
            onOwner([&] {
                if (!update || cancelled()) return;
                if (event == dg::Event::Started) update({"delegation.started", "delegation_started", child});
                else update({"delegation.completed", "delegation_completed", child});
            });
        };
        dg::Hooks hooks;
        hooks.cancelled = cancelled;
        hooks.update = [&](dg::Event event, const std::string&) {
            if (event == dg::Event::Started) {
                receipt.markStarted();
                publish(event);
            }
        };
        hooks.review = [&](const std::string&) {
            return onOwner([&] {
                return textOnly([&](const auto& out) { return submit(child, out); });
            }).get();
        };

        std::string answer;
        try {
            answer = dg::run(role, input.runId.toStdString(), child.toStdString(), hooks);
            if (cancelled()) throw engine::Error(engine::Code::Cancelled, "Delegated task cancelled");
        } catch (const PortFailure& error) {
            receipt.settle(cancelled() || error.error.code == pr::ErrorCode::OperationCancelled
                ? dg::ReceiptStatus::Cancelled : dg::ReceiptStatus::Failed);
            throw;
        } catch (...) {
            receipt.settle(cancelled() ? dg::ReceiptStatus::Cancelled : dg::ReceiptStatus::Failed);
            throw;
        }
        receipt.settle(dg::ReceiptStatus::Completed);
        publish(dg::Event::Completed);
        return answer;
    }

    std::string runDelegatedReview(const pr::ServiceRef<DelegatedReviewPort>& gateway, const QString& directory)
    {
        return runDelegatedChild(dg::Role::Reviewer, directory, {}, [&](const QString& child, const auto& out) {
            return gateway.invoke([this, child, out](DelegatedReviewPort& port) {
                return port.review(input.runId, child, input.cancel, stream(), out);
            });
        });
    }

    template<class Submit> std::future<std::string> textOnly(Submit submit)
    {
        checkAdmission();
        auto out = std::make_shared<AgentReply>();
        return invoke([&] { return submit(out); }, [out] {
            if (!out->references.isEmpty() || out->text.trimmed().isEmpty())
                throw PortFailure{pr::makeError(pr::ErrorCode::AbiProtocol, "Invalid text-only response")};
            return out->text.toStdString();
        });
    }

    std::string runSkill(const pr::ServiceRef<SkillModelPort>& gateway, const QString& token,
                         const std::function<loom_ai::skills::Projection()>& activate, const QString& directory)
    {
        if (cancelled()) throw engine::Error(engine::Code::Cancelled, "Skill Run cancelled");
        const auto instructions = activateSkill(token, activate);
        const auto submit = [&](const auto& out) {
            if (update) update({"skill.activated", "skill_activated", token});
            checkAdmission();
            return gateway.invoke([this, token, instructions, out](SkillModelPort& port) {
                return port.generateWithSkill(input.runId, token, instructions, input.cancel, stream(), out);
            });
        };
        if (dg::supportsSummaryRole(token)) {
            return runDelegatedChild(dg::Role::Summarizer, directory, token,
                [&](const QString&, const auto& out) { return submit(out); });
        }
        return onOwner([&] { return textOnly(submit); }).get();
    }

    std::string routeSkill(const pr::ServiceRef<SkillRoutingPort>& gateway, const FrozenSkills& skills)
    {
        QVector<SkillRouteChoice> choices;
        QMap<QString, QString> tokens;
        QJsonArray names;
        for (auto i = skills.cbegin(); i != skills.cend(); ++i) {
            const auto name = skillRouteName(i.key());
            if (name.isEmpty() || tokens.contains(name) || choices.size() >= maxSkillRouteChoices)
                throw engine::Error(engine::Code::Protocol, "Invalid frozen Skill directory");
            choices.append({name, i.key(), i->label});
            tokens.insert(name, i.key());
            names.append(name);
        }
        const QJsonObject field{{"type", "string"}, {"enum", names}};
        const QJsonObject schema{{"type", "object"}, {"properties", QJsonObject{{"name", field}}},
            {"required", QJsonArray{"name"}}, {"additionalProperties", false}};
        const engine::Tool selector{"skill", "skill-routing-v1", "Select one advertised Skill by its exact name",
            QJsonDocument(schema).toJson(QJsonDocument::Compact).toStdString()};
        QString selected, instructions;
        engine::Hooks hooks;
        hooks.cancelled = cancelled;
        hooks.catalog = [&] {
            return selected.isEmpty() ? std::vector<engine::Tool>{selector} : std::vector<engine::Tool>{};
        };
        hooks.model = [&](int step, const std::string&, const std::vector<engine::Tool>&) {
            if (step != (selected.isEmpty() ? 1 : 2))
                throw engine::Error(engine::Code::Protocol, "Unexpected Skill model step");
            return onOwner([&] {
                checkAdmission();
                auto output = std::make_shared<ModelReply>();
                return invoke([&] {
                    return gateway.invoke([this, choices, selected, instructions, output](SkillRoutingPort& port) {
                        return selected.isEmpty() ? port.choose(input.runId, choices, input.cancel, stream(), output) :
                            port.apply(input.runId, selected, instructions, input.cancel, stream(), output);
                    });
                }, [output, step] {
                    if (output->toolCalls.size() > (step == 1 ? 1 : 0))
                        throw engine::Error(engine::Code::Protocol, "A routed turn allows one Skill selection");
                    return engine::ModelReply{output->text.toStdString(),
                        QJsonDocument(output->toolCalls).toJson(QJsonDocument::Compact).toStdString()};
                });
            }).get();
        };
        // Wuwe calls this provider after validating the first response and
        // waits for it to settle before requesting the next model step.
        hooks.execute = [&](const std::string&, const engine::Tool&, const std::string& raw, const std::string&) {
            const auto bytes = QByteArray::fromStdString(raw);
            const auto args = QJsonDocument::fromJson(bytes).object();
            const auto name = args.value("name").toString();
            // A valid route name cannot contain a colon. Extra separators
            // detect duplicate members that QJsonDocument otherwise coalesces.
            if (!selected.isEmpty() || args.size() != 1 || bytes.count(':') != 1 || !tokens.contains(name))
                throw engine::Error(engine::Code::Protocol, "Invalid or unadvertised Skill selection");
            selected = tokens.value(name);
            instructions = activateSkill(selected, skills.value(selected).activate);
            onOwner([&] {
                checkAdmission();
                if (update) update({"skill.activated", "skill_activated", selected});
            });
            return std::string("activated");
        };
        return engine::run(input.prompt.toStdString(), std::move(hooks));
    }
};

Orchestration::Orchestration(pr::ServiceRef<ModelPort> model, pr::ServiceRef<HarnessPort> harness,
                             RunInput input, bool offerMaterials, Delta delta, Update update,
                             std::function<bool()> cancelled, std::optional<BoundPort<AgentContextPort>> context)
    : state_(std::make_unique<State>(std::move(model), std::move(harness), std::move(input),
                                    offerMaterials, std::move(delta), std::move(update), std::move(cancelled), std::move(context))) {}

Orchestration::~Orchestration() = default;

void Orchestration::start()
{
    auto* state = state_.get();
    state->launch([state, prompt = state->input.prompt.toStdString()] {
        return state->runAgent(prompt);
    });
}

void Orchestration::startPlatform(pr::ServiceRef<RunToolsPort> port)
{
    state_->platform = port;
    start();
}

void Orchestration::startWorkspaceSearch(WorkspaceSearchPorts ports)
{
    state_->workspace = std::move(ports);
    start();
}

void Orchestration::startWorkspaceSearchSkill(pr::ServiceRef<WorkspaceSearchSkillModelPort> gateway, QString presetId,
                                              BoundPort<WorkspaceSearchToolPort> literal, ToolDescription descriptor)
{
    auto* state = state_.get();
    state->workspace = WorkspaceSearchPorts{std::move(literal), {}, {}};
    state->workspaceSkillTool = std::move(descriptor);
    state->launch([state, gateway = std::move(gateway), presetId = std::move(presetId)] {
        return state->runWorkspaceSearchSkill(gateway, presetId);
    });
}

void Orchestration::startWorkflow(const WorkflowPorts& ports, const QString& directory)
{
    auto* state = state_.get();
    state->launch([state, ports, directory] { return state->runWorkflow(ports, directory); });
}

void Orchestration::startDelegatedReview(pr::ServiceRef<DelegatedReviewPort> gateway, QString directory)
{
    auto* state = state_.get();
    state->launch([state, gateway = std::move(gateway), directory = std::move(directory)] {
        return state->runDelegatedReview(gateway, directory);
    });
}

void Orchestration::startSkill(pr::ServiceRef<SkillModelPort> gateway, QString token,
                              std::function<loom_ai::skills::Projection()> activate, QString directory)
{
    auto* state = state_.get();
    state->launch([state, gateway = std::move(gateway), token = std::move(token), activate = std::move(activate),
                   directory = std::move(directory)] {
        return state->runSkill(gateway, token, activate, directory);
    });
}

void Orchestration::startSkillRouting(pr::ServiceRef<SkillRoutingPort> gateway, FrozenSkills skills)
{
    auto* state = state_.get();
    state->launch([state, gateway = std::move(gateway), skills = std::move(skills)] {
        return state->routeSkill(gateway, skills);
    });
}

bool Orchestration::answer(const QString& action, bool allow)
{
    auto& s = *state_;
    if (action.isEmpty() || action != s.actionId || s.cancelled() || s.workspaceProviderRetired()) return false;
    if (s.workspace) return s.workspaceAnswer && s.workspaceAnswer(action, allow);
    bool accepted = false;
    const auto answer = [&](auto& port) { accepted = port.answer(s.input.runId, action, allow); };
    const auto call = s.harness.withService(answer);
    return call.hasValue() && accepted;
}

bool Orchestration::workspaceProviderRetired() const
{
    return state_->workspaceProviderRetired();
}

std::optional<pr::Result<AgentReply>> Orchestration::poll()
{
    auto& s = *state_;
    auto result = s.pollResult();
    if (!result) return {};
    if (!result->hasValue()) return pr::Result<AgentReply>::failure(result->error());
    return pr::Result<AgentReply>::success({result->value(), std::move(s.references)});
}

struct GoalOrchestration::State final : OwnerWork {
    State(GoalRoundId round, pr::CancellationToken token, std::function<bool()> cancelled)
        : OwnerWork(std::move(cancelled)), round(std::move(round)), token(std::move(token)) {}

    GoalRoundId round;
    pr::CancellationToken token;
    GoalRoundReply reply;

    std::string complete(const pr::ServiceRef<GoalModelPort>& gateway)
    {
        return completeModel("Authorized conversation goal round", gateway, round, token, reply,
            [](const GoalRoundReply& reply) {
                if (reply.disposition != GoalDisposition::Continue && reply.disposition != GoalDisposition::Complete &&
                    reply.disposition != GoalDisposition::Blocked)
                    throw engine::Error(engine::Code::Protocol, "Goal model returned an invalid disposition");
                return reply.report.toStdString();
            });
    }
};

GoalOrchestration::GoalOrchestration(GoalRoundId round, pr::CancellationToken cancel, std::function<bool()> cancelled)
    : state_(std::make_unique<State>(std::move(round), std::move(cancel), std::move(cancelled))) {}

GoalOrchestration::~GoalOrchestration() = default;

void GoalOrchestration::start(pr::ServiceRef<GoalModelPort> gateway)
{
    auto* state = state_.get();
    state->launch([state, gateway = std::move(gateway)] { return state->complete(gateway); });
}

std::optional<pr::Result<GoalRoundReply>> GoalOrchestration::poll()
{
    const auto result = state_->pollResult();
    if (!result) return {};
    if (!result->hasValue()) return pr::Result<GoalRoundReply>::failure(result->error());
    return pr::Result<GoalRoundReply>::success(std::move(state_->reply));
}

struct GoalControlOrchestration::State final : OwnerWork {
    State(GoalControlScope scope, pr::CancellationToken token, std::function<bool()> cancelled)
        : OwnerWork(std::move(cancelled)), scope(std::move(scope)), token(std::move(token)) {}

    GoalControlScope scope;
    pr::CancellationToken token;
    GoalControlRoundResult reply;

    std::string complete(const pr::ServiceRef<GoalControlModelPort>& gateway)
    {
        reply = engine::runGoalControl(scope, {
            [this, &gateway](GoalControlStep step) {
                return callGateway(gateway, std::move(step), token, &GoalControlModelPort::generate);
            },
            [this, &gateway](GoalControlCall call) {
                return callGateway(gateway, std::move(call), token, &GoalControlModelPort::invokeTool);
            },
            cancelled
        });
        return reply.reply.report.toStdString();
    }
};

GoalControlOrchestration::GoalControlOrchestration(GoalControlScope scope, pr::CancellationToken cancel,
                                                   std::function<bool()> cancelled)
    : state_(std::make_unique<State>(std::move(scope), std::move(cancel), std::move(cancelled))) {}

GoalControlOrchestration::~GoalControlOrchestration() = default;

void GoalControlOrchestration::start(pr::ServiceRef<GoalControlModelPort> gateway)
{
    auto* state = state_.get();
    state->launch([state, gateway = std::move(gateway)] { return state->complete(gateway); });
}

std::optional<pr::Result<GoalControlRoundResult>> GoalControlOrchestration::poll()
{
    const auto result = state_->pollResult();
    if (!result) return {};
    if (!result->hasValue()) return pr::Result<GoalControlRoundResult>::failure(result->error());
    return pr::Result<GoalControlRoundResult>::success(std::move(state_->reply));
}

struct GoalWorkspaceSearchOrchestration::State final : OwnerWork {
    State(GoalWorkspaceSearchRequest request, pr::CancellationToken token, std::function<bool()> cancelled)
        : OwnerWork(std::move(cancelled)), request(std::move(request)), token(std::move(token)) {}

    GoalWorkspaceSearchRequest request;
    pr::CancellationToken token;
    GoalWorkspaceSearchRoundResult reply;

    std::string complete(const pr::ServiceRef<GoalWorkspaceSearchModelPort>& gateway)
    {
        reply = engine::runGoalWorkspaceSearch(std::move(request), {
            [this, &gateway](GoalWorkspaceSearchStep step) {
                return callGateway(gateway, std::move(step), token, &GoalWorkspaceSearchModelPort::generate);
            },
            [this, &gateway](GoalControlCall call) {
                return callGateway(gateway, std::move(call), token, &GoalWorkspaceSearchModelPort::invokeTool);
            },
            [this, &gateway](GoalWorkspaceSearchInvocation invocation) {
                return callGateway(gateway, std::move(invocation), token, &GoalWorkspaceSearchModelPort::search);
            },
            cancelled
        });
        return reply.goal.reply.report.toStdString();
    }
};

GoalWorkspaceSearchOrchestration::GoalWorkspaceSearchOrchestration(GoalWorkspaceSearchRequest request,
        pr::CancellationToken cancel, std::function<bool()> cancelled)
    : state_(std::make_unique<State>(std::move(request), std::move(cancel), std::move(cancelled))) {}

GoalWorkspaceSearchOrchestration::~GoalWorkspaceSearchOrchestration() = default;

void GoalWorkspaceSearchOrchestration::start(pr::ServiceRef<GoalWorkspaceSearchModelPort> gateway)
{
    auto* state = state_.get();
    state->launch([state, gateway = std::move(gateway)] { return state->complete(gateway); });
}

std::optional<pr::Result<GoalWorkspaceSearchRoundResult>> GoalWorkspaceSearchOrchestration::poll()
{
    const auto result = state_->pollResult();
    if (!result) return {};
    if (!result->hasValue()) return pr::Result<GoalWorkspaceSearchRoundResult>::failure(result->error());
    return pr::Result<GoalWorkspaceSearchRoundResult>::success(std::move(state_->reply));
}

namespace {
bool reminderAlias(const QString& value)
{
    if (value.size() < 2 || value.size() > 9 || value.front() != 'R' ||
        value.at(1) < '1' || value.at(1) > '9') return false;
    for (int index = 2; index < value.size(); ++index) {
        const auto ch = value.at(index);
        if (ch < '0' || ch > '9') return false;
    }
    return true;
}

bool validReminderTiming(const ReminderTiming& value)
{
    if (value.calendar) {
        const auto kind = value.calendar->kind;
        return value.firstAtUtcMs == 0 && value.intervalMs == 0 &&
            (kind == ReminderCalendarKind::Daily || kind == ReminderCalendarKind::Weekly || kind == ReminderCalendarKind::Cron);
    }
    return value.firstAtUtcMs > 0 && (value.intervalMs == 0 || value.intervalMs >= minimumReminderIntervalMs);
}

std::string reminderDecision(const ReminderProposal& proposal)
{
    const auto& edit = proposal.edit;
    const bool hasTitle = !edit.title.isEmpty();
    const bool hasPrompt = !edit.prompt.isEmpty();
    const bool changed = hasTitle || hasPrompt || edit.timing;
    if ((!hasTitle || !edit.title.trimmed().isEmpty()) &&
        (!hasPrompt || !edit.prompt.trimmed().isEmpty()) &&
        (!edit.timing || validReminderTiming(*edit.timing))) {
        switch (proposal.kind) {
        case ReminderProposalKind::List:
            if (proposal.target.isEmpty() && !changed) return "list";
            break;
        case ReminderProposalKind::Create:
            if (proposal.target.isEmpty() && hasTitle && hasPrompt && edit.timing) return "create";
            break;
        case ReminderProposalKind::Update:
            if (reminderAlias(proposal.target) && changed) return "update";
            break;
        case ReminderProposalKind::Cancel:
            if (reminderAlias(proposal.target) && !changed) return "cancel";
            break;
        case ReminderProposalKind::Clarify:
            if (proposal.target.isEmpty() && !changed && !proposal.message.trimmed().isEmpty()) return "clarify";
            break;
        }
    }
    throw engine::Error(engine::Code::Protocol, "Invalid reminder proposal");
}
}

struct ReminderProposalOrchestration::State final : OwnerWork {
    State(QString id, pr::CancellationToken token, std::function<bool()> cancelled)
        : OwnerWork(std::move(cancelled)), id(std::move(id)), token(std::move(token)) {}

    QString id;
    pr::CancellationToken token;
    ReminderProposal reply;

    std::string complete(const pr::ServiceRef<ReminderProposalModelPort>& gateway)
    {
        // Wuwe completes one proposal decision; the session owner alone receives the typed candidate.
        return completeModel("Authorized conversation reminder proposal", gateway, id, token, reply, reminderDecision);
    }
};

ReminderProposalOrchestration::ReminderProposalOrchestration(QString id, pr::CancellationToken cancel,
                                                             std::function<bool()> cancelled)
    : state_(std::make_unique<State>(std::move(id), std::move(cancel), std::move(cancelled))) {}

ReminderProposalOrchestration::~ReminderProposalOrchestration() = default;

void ReminderProposalOrchestration::start(pr::ServiceRef<ReminderProposalModelPort> gateway)
{
    auto* state = state_.get();
    state->launch([state, gateway = std::move(gateway)] { return state->complete(gateway); });
}

std::optional<pr::Result<ReminderProposal>> ReminderProposalOrchestration::poll()
{
    const auto result = state_->pollResult();
    if (!result) return {};
    if (!result->hasValue()) return pr::Result<ReminderProposal>::failure(result->error());
    return pr::Result<ReminderProposal>::success(std::move(state_->reply));
}
