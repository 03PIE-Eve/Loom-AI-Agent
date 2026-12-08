#include "service.hpp"
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/planning.hpp>
#include <loom_ai/preset_policies.hpp>
#include <QHash>
#include <QJsonDocument>
#include <QSet>
#include <QTimer>
#include <algorithm>
#include <optional>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using pr::ErrorCode;
using pr::makeError;

struct Run {
    RunInput input;
    pr::CancellationToken caller;
    pr::CancellationSource stop;
    Delta delta;
    Update update;
    std::shared_ptr<AgentReply> reply;
    pr::Promise<void> done;

    int step = 0;
    int nextAction = 0;
    QVector<ToolDescription> advertised;
    QJsonArray conversation;
    QStringList references;
    std::shared_ptr<ModelReply> modelReply;
    std::shared_ptr<ToolReply> toolReply;
    std::shared_ptr<PlanReply> plan;
    pr::CancellationToken planBinding;
    QString actionId;
    std::optional<Task> pending;
    bool allowMaterialTools = true;
};

class Agent final : public AgentPort, public AgentPresetPort, public AgentPresetPoliciesPort {
public:
    Agent(pr::ServiceRef<ModelPort> model, pr::ServiceRef<HarnessPort> harness)
        : model_(std::move(model)), harness_(std::move(harness))
    {
        timer_.setInterval(15);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    void bindLifetime(pr::CancellationToken token) { lifetime_ = std::move(token); }
    void bindPlanning(pr::ServiceRef<PlanningPort> ref, pr::CancellationToken token)
    {
        planner_ = std::move(ref);
        plannerLifetime_ = std::move(token);
    }
    void unbindPlanning() { planner_.reset(); }

    Task start(RunInput input, Delta delta, Update update, std::shared_ptr<AgentReply> reply) override
    {
        return start(PresetRunInput{std::move(input), {}}, std::move(delta), std::move(update), std::move(reply));
    }

    QVector<AgentPreset> presets() const override
    {
        QVector<AgentPreset> result{{QStringLiteral("materials"), QStringLiteral("读取所选资料")},
                                    {QStringLiteral("analysis"), QStringLiteral("只分析消息")}};
        if (planner_ && !plannerLifetime_.isCancellationRequested()) result.append({QStringLiteral("plan"), QStringLiteral("制定计划")});
        return result;
    }
    QVector<AgentPresetPolicy> policies() const override
    {
        QVector<AgentPresetPolicy> result;
        for (const auto& preset : presets()) result.append({preset.id, preset.id == QStringLiteral("materials")});
        return result;
    }

    Task start(PresetRunInput selection, Delta delta, Update update, std::shared_ptr<AgentReply> reply) override
    {
        auto& input = selection.run;
        const bool materialTools = selection.presetId.isEmpty() || selection.presetId == QStringLiteral("materials");
        const bool planning = selection.presetId == QStringLiteral("plan");
        const auto planner = planner_;
        if (planning && (!planner_ || plannerLifetime_.isCancellationRequested()))
            return pr::failedTask(makeError(ErrorCode::DependencyMissing, "Planning service is unavailable"));
        if (!materialTools && !planning && selection.presetId != QStringLiteral("analysis"))
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Unknown Agent preset"));
        if (retiring_ || lifetime_.isCancellationRequested())
            return pr::failedTask(makeError(ErrorCode::ServiceRetiring, "Agent is retiring"));
        if (input.runId.isEmpty() || !reply || input.prompt.trimmed().isEmpty())
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid Agent request"));
        if (runs_.contains(input.runId))
            return pr::failedTask(makeError(ErrorCode::ConfigConflict, "Agent Run is already active"));
        if (input.cancel.isCancellationRequested())
            return pr::failedTask(cancelled());
        auto run = std::make_shared<Run>();
        run->allowMaterialTools = materialTools;
        if (planning) {
            run->plan = std::make_shared<PlanReply>();
            run->planBinding = plannerLifetime_;
        }
        if (!materialTools) {
            input.snapshots.clear();
            input.materialIds.clear();
        }
        run->input = std::move(input);
        run->caller = run->input.cancel;
        run->input.cancel = run->stop.token();
        run->delta = std::move(delta);
        run->update = std::move(update);
        run->reply = std::move(reply);
        runs_.insert(run->input.runId, run);
        if (!timer_.isActive()) timer_.start();
        try {
            if (run->update)
                run->update({"agent.preset", "agent_preset", materialTools ? QStringLiteral("materials") : selection.presetId});
            if (stopping(*run)) finish(run, cancelled());
            else if (planning) {
                run->pending = planner->invoke([run](PlanningPort& service) {
                    return service.plan(run->input.runId, run->input.cancel, run->plan);
                });
            } else generate(run);
        } catch (...) {
            finish(run, makeError(ErrorCode::CallbackFailed, "Agent startup callback failed"));
        }
        return run->done.task();
    }

    bool answer(const QString& runId, const QString& actionId, bool allow) override
    {
        const auto run = runs_.value(runId);
        if (!run || actionId.isEmpty() || run->actionId != actionId || stopping(*run)) return false;
        bool accepted = false;
        const auto result = harness_.withService([&](HarnessPort& h) { accepted = h.answer(runId, actionId, allow); });
        return result.hasValue() && accepted;
    }

    Task retire()
    {
        retiring_ = true;
        for (auto& run : runs_) run->stop.requestCancel();
        if (runs_.isEmpty()) drained_.resolve();
        return drained_.task();
    }

private:
    using Active = std::shared_ptr<Run>;
    static pr::ErrorInfo cancelled() { return makeError(ErrorCode::OperationCancelled, "Agent Run cancelled"); }

    bool stopping(Run& run) const
    {
        if (retiring_ || lifetime_.isCancellationRequested() || run.caller.isCancellationRequested() ||
            (run.plan && run.planBinding.isCancellationRequested()))
            run.stop.requestCancel();
        return run.input.cancel.isCancellationRequested();
    }

    void finish(const Active& run, std::optional<pr::ErrorInfo> error = {})
    {
        runs_.remove(run->input.runId);
        if (error) run->done.reject(std::move(*error));
        else run->done.resolve();
        if (runs_.isEmpty()) {
            timer_.stop();
            if (retiring_) drained_.resolve();
        }
    }

    void generate(const Active& run)
    {
        if (stopping(*run)) return finish(run, cancelled());
        if (++run->step > 16)
            return finish(run, makeError(ErrorCode::StepLimitExceeded, "Agent model step limit reached"));
        run->advertised.clear();
        if (run->allowMaterialTools && !run->input.materialIds.isEmpty()) {
            const auto catalog = harness_.withService([&](HarnessPort& h) {
                for (const auto& tool : h.tools()) {
                    if (tool.name == QStringLiteral("read_material") && !tool.generation.isEmpty())
                        run->advertised.append(tool);
                }
            });
            if (!catalog.hasValue()) return finish(run, catalog.error());
        }
        run->actionId.clear();
        run->toolReply.reset();
        run->modelReply = std::make_shared<ModelReply>();
        ModelStep step{run->input.runId, run->conversation, run->advertised, run->references, run->input.cancel};
        if (run->update)
            run->update({"agent.model." + QString::number(run->step), "progress", QStringLiteral("正在调用模型")});
        if (stopping(*run)) return finish(run, cancelled());
        run->pending = model_.invoke([this, run, step = std::move(step)](ModelPort& model) {
            return model.generate(step, [this, run](const QString& text) {
                if (!stopping(*run) && run->delta) run->delta(text);
            }, run->modelReply);
        });
    }

    void acceptModel(const Active& run)
    {
        const auto& message = *run->modelReply;
        if (message.toolCalls.isEmpty()) {
            if (message.text.trimmed().isEmpty())
                return finish(run, makeError(ErrorCode::AbiProtocol, "Model returned an empty answer"));
            *run->reply = {message.text, run->references};
            return finish(run);
        }
        if (message.toolCalls.size() > 16)
            return finish(run, makeError(ErrorCode::StepLimitExceeded, "Agent tool call limit reached"));
        QSet<QString> ids;
        for (const auto& item : message.toolCalls) {
            const auto call = item.toObject();
            const auto id = call.value("id").toString();
            if (id.isEmpty() || ids.contains(id) || call.value("type") != "function")
                return finish(run, makeError(ErrorCode::AbiProtocol, "Invalid model tool call"));
            ids.insert(id);
        }
        run->conversation.append(QJsonObject{{"role", "assistant"}, {"content", message.text}, {"tool_calls", message.toolCalls}});
        run->nextAction = 0;
        executeNext(run);
    }

    void executeNext(const Active& run)
    {
        if (stopping(*run)) return finish(run, cancelled());
        const auto& calls = run->modelReply->toolCalls;
        if (run->nextAction == calls.size()) return generate(run);
        const auto call = calls.at(run->nextAction++).toObject();
        const auto fn = call.value("function").toObject();
        const auto name = fn.value("name").toString();
        const auto args = QJsonDocument::fromJson(fn.value("arguments").toString().toUtf8());
        if (name.isEmpty() || !args.isObject())
            return finish(run, makeError(ErrorCode::AbiProtocol, "Malformed model tool arguments"));
        const auto tool = std::find_if(run->advertised.cbegin(), run->advertised.cend(), [&](const auto& t) { return t.name == name; });
        if (tool == run->advertised.cend() || tool->generation.isEmpty())
            return finish(run, makeError(ErrorCode::DependencyMissing, "Requested tool was not advertised"));
        // The action ID belongs to this Run; provider-supplied tool IDs are only conversation correlations.
        run->actionId = QStringLiteral("step-%1-action-%2").arg(run->step).arg(run->nextAction);
        ToolAction action{run->input.runId, run->actionId, name, tool->generation, args.object()};
        run->toolReply = std::make_shared<ToolReply>();
        run->pending = harness_.invoke([run, action = std::move(action)](HarnessPort& harness) {
            return harness.execute(run->input, action, run->update, run->toolReply);
        });
    }

    void acceptTool(const Active& run)
    {
        for (const QString& ref : run->toolReply->references) {
            if (!run->input.materialIds.contains(ref))
                return finish(run, makeError(ErrorCode::AbiProtocol, "Tool returned an out-of-scope material reference"));
            if (!run->references.contains(ref)) run->references.append(ref);
        }
        const auto call = run->modelReply->toolCalls.at(run->nextAction - 1).toObject();
        run->conversation.append(QJsonObject{{"role", "tool"}, {"tool_call_id", call.value("id")}, {"content", run->toolReply->text}});
        run->actionId.clear();
        run->toolReply.reset();
        executeNext(run);
    }

    void acceptPlan(const Active& run)
    {
        if (!validPlan(*run->plan))
            return finish(run, makeError(ErrorCode::AbiProtocol, "Planning service returned an invalid checklist"));
        QStringList lines;
        for (const auto& item : run->plan->steps) {
            if (stopping(*run)) return finish(run, cancelled());
            lines.append(QStringLiteral("- [ ] ") + item.text);
            if (run->update) run->update({QStringLiteral("plan.step.%1").arg(lines.size()), QStringLiteral("plan_step"), item.text});
        }
        if (stopping(*run)) return finish(run, cancelled());
        *run->reply = {lines.join('\n'), {}};
        finish(run);
    }

    void poll()
    {
        // Copy shared handles: delivery may submit another Run or start retirement.
        const auto current = runs_.values();
        for (const auto& run : current) {
            const bool stop = stopping(*run);
            if (!run->pending) continue;
            const auto result = run->pending->tryResult();
            if (!result) continue;
            run->pending.reset();
            try {
                if (stop) finish(run, cancelled());
                else if (!result->hasValue()) finish(run, result->error());
                else if (run->plan) acceptPlan(run);
                else if (run->toolReply) acceptTool(run);
                else acceptModel(run);
            } catch (const std::exception& error) {
                finish(run, makeError(ErrorCode::CallbackFailed, error.what()));
            } catch (...) {
                finish(run, makeError(ErrorCode::CallbackFailed, "Agent callback failed"));
            }
        }
    }

    pr::ServiceRef<ModelPort> model_;
    pr::ServiceRef<HarnessPort> harness_;
    std::optional<pr::ServiceRef<PlanningPort>> planner_;
    pr::CancellationToken plannerLifetime_;
    QHash<QString, Active> runs_;
    QTimer timer_;
    pr::CancellationToken lifetime_;
    bool retiring_ = false;
    pr::Promise<void> drained_;
};

Task publishAgent(pr::Context context)
{
    auto model = context.consume<ModelPort>({modelKey});
    if (!model.hasValue()) return pr::failedTask(model.error());
    auto harness = context.consume<HarnessPort>({harnessKey});
    if (!harness.hasValue()) return pr::failedTask(harness.error());
    auto agent = std::make_shared<Agent>(model.value(), harness.value());
    auto cleanup = context.effect([agent](pr::EffectSetupContext scope) {
        // Retirement signals the effect token before the Runtime waits for in-flight AgentPort calls.
        agent->bindLifetime(scope.cancellation());
        auto finish = scope.addCleanup([agent] { return agent->retire(); });
        return finish.hasValue() ? pr::completedTask() : pr::failedTask(finish.error());
    }, "agent.runs");
    if (!cleanup.hasValue()) return pr::failedTask(cleanup.error());
    auto port = context.provide<AgentPort>({agentKey}, agent);
    if (!port.hasValue()) return pr::failedTask(port.error());
    auto presetPort = context.provide<AgentPresetPort>({agentPresetsKey}, agent);
    if (!presetPort.hasValue()) return pr::failedTask(presetPort.error());
    auto policyPort = context.provide<AgentPresetPoliciesPort>({agentPresetPoliciesKey}, agent);
    if (!policyPort.hasValue()) return pr::failedTask(policyPort.error());
    pr::Runtime planning([agent](pr::Context ctx) {
        auto planner = ctx.consume<PlanningPort>({planningKey});
        if (!planner.hasValue()) return pr::failedTask(planner.error());
        auto binding = ctx.effect([agent, ref = planner.value()](pr::EffectSetupContext setup) {
            agent->bindPlanning(ref, setup.cancellation());
            auto cleanup = setup.addCleanup([agent] { agent->unbindPlanning(); return pr::completedTask(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, "agent.planning");
        return binding.hasValue() ? binding.value().ready() : pr::failedTask(binding.error());
    }, {pr::ServiceRequirement::of<PlanningPort>({planningKey})});
    auto bound = context.inject(planning);
    return bound.hasValue() ? pr::completedTask() : pr::failedTask(bound.error());
}
}

plugin_runtime::Task<void> activateAgent(plugin_runtime::Context context)
{
    using namespace plugin_runtime;
    using namespace loom_ai::ports;
    Runtime runtime(publishAgent,
        {ServiceRequirement::of<ModelPort>({modelKey}), ServiceRequirement::of<HarnessPort>({harnessKey})},
        {ServiceOutput::of<AgentPort>({agentKey}), ServiceOutput::of<AgentPresetPort>({agentPresetsKey}),
         ServiceOutput::of<AgentPresetPoliciesPort>({agentPresetPoliciesKey})});
    const auto child = context.inject(runtime);
    return child.hasValue() ? completedTask() : failedTask(child.error());
}
