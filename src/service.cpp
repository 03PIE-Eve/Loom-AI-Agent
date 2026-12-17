#include "service.hpp"
#include "goal_service.hpp"
#include "plan_review_service.hpp"
#include "reminder_service.hpp"
#include "user_question_service.hpp"
#include "orchestration.hpp"
#include "workflow_ports.hpp"
#include "workflow_template_service.hpp"
#include "team_text_service.hpp"
#include <loom_ai/agent_context.hpp>
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/planning.hpp>
#include <loom_ai/preset_policies.hpp>
#include <QHash>
#include <QDir>
#include <QDebug>
#include <QJsonDocument>
#include <QMap>
#include <QStandardPaths>
#include <QTimer>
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

    std::unique_ptr<Orchestration> orchestration;
    std::shared_ptr<PlanReply> plan;
    pr::CancellationToken presetBinding;
    pr::CancellationToken contextBinding;
    std::optional<Task> planningTask;
};

struct SelectedPreset {
    bool materials = false;
    bool strictText = false;
    pr::CancellationToken lifetime;
    std::optional<pr::ServiceRef<PlanningPort>> planner;
    std::optional<BoundPort<AgentContextPort>> context;
    std::function<void(Orchestration&)> launch;
};

struct WorkspaceSearchSkillSelection {
    AgentPreset preset;
    BoundPort<WorkspaceSearchToolPort> literal;
    ToolDescription descriptor;
};

class Agent final : public AgentPort, public AgentPresetPort, public AgentPresetPoliciesPort {
public:
    Agent(pr::ServiceRef<ModelPort> model, pr::ServiceRef<HarnessPort> harness, QString directory,
          loom_ai::skills::Catalog catalog)
        : model_(std::move(model)), harness_(std::move(harness)), workflowDirectory_(std::move(directory))
    {
        for (const auto& diagnostic : catalog.diagnostics)
            qWarning().noquote() << "Loom AI Agent Skills:" << QString::fromStdString(diagnostic);
        for (auto& entry : catalog.entries) {
            const auto& p = entry.advertised;
            const auto version = QString::fromStdString(p.version);
            const auto id = skillPresetId(QString::fromStdString(p.id), version, QString::fromStdString(p.activationHex),
                                         QString::fromStdString(p.instructions));
            if (id.isEmpty()) {
                qWarning() << "Loom AI Agent Skills: projection has an invalid identity or instructions";
                continue;
            }
            if (isWorkspaceSearchSkillPreset(id)) continue;
            skills_.insert(id, {QString::fromStdString(p.title) + " (" + version + ")", std::move(entry.activate)});
        }
        timer_.setInterval(15);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    void bindLifetime(pr::CancellationToken token) { lifetime_ = std::move(token); }
    void bindPlanning(std::optional<BoundPort<PlanningPort>> value) { planner_ = std::move(value); }
    void bindContext(std::optional<BoundPort<AgentContextPort>> value) { context_ = std::move(value); }
    void bindReview(std::optional<BoundPort<DelegatedReviewPort>> value) { review_ = std::move(value); }
    void bindSkills(std::optional<BoundPort<SkillModelPort>> value) { skillModel_ = std::move(value); }
    void bindSkillRouting(std::optional<BoundPort<SkillRoutingPort>> value) { routing_ = std::move(value); }
    void bindWorkspaceSearchSkill(std::optional<BoundPort<WorkspaceSearchSkillModelPort>> value) { workspaceSearchSkill_ = std::move(value); }
    void bindWorkspaceSearch(std::optional<BoundPort<WorkspaceSearchToolPort>> value) { workspace_.literal = std::move(value); }
    void bindWorkspaceQuery(std::optional<BoundPort<WorkspaceQueryToolPort>> value) { workspace_.query = std::move(value); }
    void bindWorkspaceRead(std::optional<BoundPort<WorkspaceReadToolPort>> value) { workspace_.read = std::move(value); }
    /** @brief 只在本代 Harness 能提供工具时开放平台模式。 */
    void bindPlatform(std::optional<BoundPort<RunToolsPort>> value) { platform_ = std::move(value); }
    void bindWorkflow(WorkflowPorts ports) { workflow_ = std::move(ports); }
    void unbindWorkflow() { workflow_.reset(); }

    Task start(RunInput input, Delta delta, Update update, std::shared_ptr<AgentReply> reply) override
    {
        return start(PresetRunInput{std::move(input), {}}, std::move(delta), std::move(update), std::move(reply));
    }

    QVector<AgentPreset> presets() const override
    {
        QVector<AgentPreset> result{{QStringLiteral("materials"), QStringLiteral("读取所选资料")},
                                    {QStringLiteral("analysis"), QStringLiteral("只分析消息")}};
        if (available(planner_)) result.append({QStringLiteral("plan"), QStringLiteral("制定计划")});
        if (available(workflow_))
            result.append({QStringLiteral("material-workflow"), QStringLiteral("读取资料并生成摘要")});
        if (available(review_))
            result.append({QStringLiteral("delegated-review"), QStringLiteral("委派文字审阅")});
        if (canRouteSkills())
            result.append({QStringLiteral("skill-routing"), QStringLiteral("自动选择技能")});
        if (platformReady()) result.append({QString::fromLatin1(platformPreset), QStringLiteral("调用平台能力")});
        if (available(workspace_.literal) || available(workspace_.query))
            result.append({QString::fromLatin1(workspaceSearchPreset), QStringLiteral("查找工作区内容")});
        if (available(skillModel_))
            for (auto it = skills_.cbegin(); it != skills_.cend(); ++it) result.append({it.key(), it.value().label});
        if (const auto skill = workspaceSearchSkill()) result.append(skill->preset);
        return result;
    }
    QVector<AgentPresetPolicy> policies() const override
    {
        QVector<AgentPresetPolicy> result;
        for (const auto& preset : presets())
            result.append({preset.id, preset.id == QStringLiteral("materials") || preset.id == QStringLiteral("material-workflow")});
        return result;
    }

    Task start(PresetRunInput selection, Delta delta, Update update, std::shared_ptr<AgentReply> reply) override
    {
        auto& input = selection.run;
        const auto selected = select(selection.presetId);
        if (!selected.hasValue()) return pr::failedTask(selected.error());
        const auto& preset = selected.value();
        if (preset.strictText && (!input.materialIds.isEmpty() || !input.snapshots.isEmpty()))
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "This preset requires text alone"));
        if (retiring_ || lifetime_.isCancellationRequested())
            return pr::failedTask(makeError(ErrorCode::ServiceRetiring, "Agent is retiring"));
        if (input.runId.isEmpty() || !reply || input.prompt.trimmed().isEmpty())
            return pr::failedTask(makeError(ErrorCode::InvalidArgument, "Invalid Agent request"));
        if (runs_.contains(input.runId))
            return pr::failedTask(makeError(ErrorCode::ConfigConflict, "Agent Run is already active"));
        if (input.cancel.isCancellationRequested())
            return pr::failedTask(cancelled());
        auto run = std::make_shared<Run>();
        run->presetBinding = preset.lifetime;
        if (preset.context) run->contextBinding = preset.context->lifetime;
        if (preset.planner) run->plan = std::make_shared<PlanReply>();
        if (!preset.materials) {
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
                run->update({"agent.preset", "agent_preset", selection.presetId.isEmpty() ? QStringLiteral("materials") : selection.presetId});
            if (stopping(*run)) finish(run, cancelled());
            else if (preset.planner) {
                run->planningTask = preset.planner->invoke([run](PlanningPort& service) {
                    return service.plan(run->input.runId, run->input.cancel, run->plan);
                });
            } else {
                // Tokens alone cross the thread boundary; mutable Run state stays on the owner.
                auto cancelled = [stop = run->input.cancel, caller = run->caller, owner = lifetime_,
                                  preset = run->presetBinding, context = run->contextBinding] {
                    return stop.isCancellationRequested() || caller.isCancellationRequested() ||
                           owner.isCancellationRequested() || preset.isCancellationRequested() || context.isCancellationRequested();
                };
                run->orchestration = std::make_unique<Orchestration>(model_, harness_, run->input, preset.materials,
                    std::move(run->delta), std::move(run->update), std::move(cancelled), preset.context);
                preset.launch(*run->orchestration);
            }
        } catch (...) {
            finish(run, makeError(ErrorCode::CallbackFailed, "Agent startup callback failed"));
        }
        return run->done.task();
    }

    bool answer(const QString& runId, const QString& actionId, bool allow) override
    {
        const auto run = runs_.value(runId);
        return run && run->orchestration && !stopping(*run) && run->orchestration->answer(actionId, allow);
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

    std::optional<WorkspaceSearchSkillSelection> workspaceSearchSkill() const
    {
        if (!available(workspaceSearchSkill_) || !available(workspace_.literal)) return {};
        const auto literal = *workspace_.literal;
        const auto descriptor = literalWorkspaceSearchTool(literal);
        if (!descriptor) return {};
        try {
            const auto projection = loom_ai::skills::activateWorkspaceSearchSkill(*descriptor);
            const auto version = QString::fromStdString(projection.version);
            const auto id = skillPresetId(QString::fromStdString(projection.id), version, QString::fromStdString(projection.activationHex),
                                         QString::fromStdString(projection.instructions));
            if (!isWorkspaceSearchSkillPreset(id) || !available(workspaceSearchSkill_) || literal.lifetime.isCancellationRequested()) return {};
            return WorkspaceSearchSkillSelection{{id, QString::fromStdString(projection.title) + " (" + version + ")"}, literal, *descriptor};
        } catch (const std::exception&) {
            return {};
        }
    }

    /** @brief 模型计量和工具状态必须同时可用，不能仅凭服务键展示空预设。 */
    bool platformReady() const
    {
        bool active = false;
        return available(context_) && available(platform_) &&
            platform_->service.withService([&](RunToolsPort& port) { active = port.available(); }).hasValue() && active;
    }

    pr::Result<SelectedPreset> select(const QString& id) const
    {
        using Result = pr::Result<SelectedPreset>;
        const auto missing = [] { return Result::failure(makeError(ErrorCode::DependencyMissing, "Preset service unavailable")); };
        SelectedPreset preset;
        if (id.isEmpty() || id == "materials" || id == "analysis") {
            preset.materials = id != "analysis";
            preset.context = context_;
            preset.launch = [](Orchestration& worker) { worker.start(); };
        } else if (id == "plan") {
            if (!available(planner_)) return missing();
            preset.lifetime = planner_->lifetime;
            preset.planner = planner_->service;
        } else if (id == "material-workflow") {
            if (!available(workflow_)) return missing();
            preset.materials = true;
            preset.lifetime = workflow_->lifetime;
            preset.launch = [ports = *workflow_, directory = workflowDirectory_](Orchestration& worker) {
                worker.startWorkflow(ports, directory);
            };
        } else if (id == "delegated-review") {
            if (!available(review_)) return missing();
            preset.strictText = true;
            preset.lifetime = review_->lifetime;
            preset.launch = [port = review_->service, directory = workflowDirectory_](Orchestration& worker) {
                worker.startDelegatedReview(port, directory);
            };
        } else if (id == "skill-routing") {
            if (!canRouteSkills()) return missing();
            preset.strictText = true;
            preset.lifetime = routing_->lifetime;
            preset.launch = [port = routing_->service, skills = skills_](Orchestration& worker) {
                worker.startSkillRouting(port, skills);
            };
        } else if (id == platformPreset) {
            if (!platformReady()) return missing();
            preset.strictText = true;
            preset.context = context_;
            preset.lifetime = platform_->lifetime;
            preset.launch = [port = platform_->service](Orchestration& worker) { worker.startPlatform(port); };
        } else if (id == workspaceSearchPreset) {
            if (!available(workspace_.literal) && !available(workspace_.query)) return missing();
            preset.strictText = true;
            preset.context = context_;
            preset.launch = [ports = workspace_](Orchestration& worker) { worker.startWorkspaceSearch(ports); };
        } else if (isWorkspaceSearchSkillPreset(id)) {
            const auto skill = workspaceSearchSkill();
            if (!skill) return missing();
            if (skill->preset.id != id)
                return Result::failure(makeError(ErrorCode::ConfigConflict, "Selected Skill revision is unavailable"));
            preset.strictText = true;
            preset.lifetime = workspaceSearchSkill_->lifetime;
            preset.context = context_;
            preset.launch = [gateway = workspaceSearchSkill_->service, id, literal = skill->literal,
                             descriptor = skill->descriptor](Orchestration& worker) {
                worker.startWorkspaceSearchSkill(gateway, id, literal, descriptor);
            };
        } else if (isSkillPreset(id)) {
            if (!available(skillModel_)) return missing();
            auto skill = skills_.constFind(id);
            if (skill == skills_.cend())
                return Result::failure(makeError(ErrorCode::ConfigConflict, "Selected Skill revision is unavailable"));
            preset.strictText = true;
            preset.lifetime = skillModel_->lifetime;
            preset.launch = [port = skillModel_->service, id, activate = skill->activate,
                             directory = workflowDirectory_](Orchestration& worker) {
                worker.startSkill(port, id, activate, directory);
            };
        } else {
            return Result::failure(makeError(ErrorCode::InvalidArgument, "Unknown Agent preset"));
        }
        return Result::success(std::move(preset));
    }

    bool stopping(Run& run) const
    {
        if (retiring_ || lifetime_.isCancellationRequested() || run.caller.isCancellationRequested() ||
            run.presetBinding.isCancellationRequested() || run.contextBinding.isCancellationRequested() ||
            (run.orchestration && run.orchestration->workspaceProviderRetired()))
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
            try {
                if (run->orchestration) {
                    const auto result = run->orchestration->poll();
                    if (!result) continue;
                    if (stop || stopping(*run)) finish(run, cancelled());
                    else if (!result->hasValue()) finish(run, result->error());
                    else {
                        *run->reply = result->value();
                        finish(run);
                    }
                } else if (run->planningTask) {
                    const auto result = run->planningTask->tryResult();
                    if (!result) continue;
                    run->planningTask.reset();
                    if (stop) finish(run, cancelled());
                    else if (!result->hasValue()) finish(run, result->error());
                    else acceptPlan(run);
                }
            } catch (const std::exception& error) {
                finish(run, makeError(ErrorCode::CallbackFailed, error.what()));
            } catch (...) {
                finish(run, makeError(ErrorCode::CallbackFailed, "Agent callback failed"));
            }
        }
    }

    pr::ServiceRef<ModelPort> model_;
    pr::ServiceRef<HarnessPort> harness_;
    std::optional<BoundPort<PlanningPort>> planner_;
    std::optional<BoundPort<AgentContextPort>> context_;
    std::optional<BoundPort<DelegatedReviewPort>> review_;
    std::optional<BoundPort<SkillModelPort>> skillModel_;
    std::optional<BoundPort<SkillRoutingPort>> routing_;
    std::optional<BoundPort<WorkspaceSearchSkillModelPort>> workspaceSearchSkill_;
    std::optional<BoundPort<RunToolsPort>> platform_;
    WorkspaceSearchPorts workspace_;
    FrozenSkills skills_;
    bool canRouteSkills() const { return available(routing_) && available(skillModel_) && !skills_.isEmpty(); }
    QString workflowDirectory_;
    std::optional<WorkflowPorts> workflow_;
    QHash<QString, Active> runs_;
    QTimer timer_;
    pr::CancellationToken lifetime_;
    bool retiring_ = false;
    pr::Promise<void> drained_;
};

template<class Port>
pr::Runtime optionalPreset(const std::shared_ptr<Agent>& agent, const char* key,
                           void (Agent::*bind)(std::optional<BoundPort<Port>>))
{
    return pr::Runtime([agent, key, bind](pr::Context ctx) {
        const auto service = ctx.consume<Port>({key});
        if (!service.hasValue()) return pr::failedTask(service.error());
        const auto binding = ctx.effect([agent, ref = service.value(), bind](pr::EffectSetupContext setup) {
            (agent.get()->*bind)(BoundPort<Port>{ref, setup.cancellation()});
            const auto cleanup = setup.addCleanup([agent, bind] {
                (agent.get()->*bind)(std::nullopt);
                return pr::completedTask();
            });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, key);
        return binding.hasValue() ? binding.value().ready() : pr::failedTask(binding.error());
    }, {pr::ServiceRequirement::of<Port>({key})});
}

Task publishAgent(pr::Context context)
{
    auto model = context.consume<ModelPort>({modelKey});
    if (!model.hasValue()) return pr::failedTask(model.error());
    auto harness = context.consume<HarnessPort>({harnessKey});
    if (!harness.hasValue()) return pr::failedTask(harness.error());
    const auto config = QJsonDocument::fromJson(QByteArray::fromStdString(context.config())).object();
    auto directory = config.value("workflowDir").toString();
    if (config.contains("workflowDir") && !QDir::isAbsolutePath(directory))
        return pr::failedTask(makeError(ErrorCode::InvalidArgument, "workflowDir must be an absolute directory"));
    if (directory.isEmpty()) {
        const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        if (!local.isEmpty()) directory = QDir(local).filePath(QStringLiteral("loom-ai-agent/workflows"));
    }
    const auto skillDirectory = config.value("skillsDir");
    if (!skillDirectory.isUndefined() && (!skillDirectory.isString() || skillDirectory.toString().isEmpty()))
        qWarning() << "Loom AI Agent Skills: skillsDir must be an absolute local directory";
    auto catalog = loom_ai::skills::loadCatalog(std::filesystem::path(skillDirectory.toString().toStdWString()));
    auto agent = std::make_shared<Agent>(model.value(), harness.value(), directory, std::move(catalog));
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
    auto bound = context.inject(optionalPreset(agent, planningKey, &Agent::bindPlanning));
    if (!bound.hasValue()) return pr::failedTask(bound.error());
    auto meter = context.inject(optionalPreset(agent, agentContextKey, &Agent::bindContext));
    if (!meter.hasValue()) return pr::failedTask(meter.error());
    auto platform = context.inject(optionalPreset(agent, runToolsKey, &Agent::bindPlatform));
    if (!platform.hasValue()) return pr::failedTask(platform.error());
    auto review = context.inject(optionalPreset(agent, delegatedReviewKey, &Agent::bindReview));
    if (!review.hasValue()) return pr::failedTask(review.error());
    auto skills = context.inject(optionalPreset(agent, skillModelKey, &Agent::bindSkills));
    if (!skills.hasValue()) return pr::failedTask(skills.error());
    // Revoking either the published Skill catalog or its model authority
    // cancels the routing epoch, including a pending first-round decision.
    auto routing = context.inject(optionalPreset(agent, skillRoutingKey, &Agent::bindSkillRouting), {},
        {pr::ServiceRequirement::of<SkillModelPort>({skillModelKey})});
    if (!routing.hasValue()) return pr::failedTask(routing.error());
    auto search = context.inject(optionalPreset(agent, workspaceSearchToolKey, &Agent::bindWorkspaceSearch));
    if (!search.hasValue()) return pr::failedTask(search.error());
    auto searchSkill = context.inject(optionalPreset(agent, workspaceSearchSkillModelKey, &Agent::bindWorkspaceSearchSkill));
    if (!searchSkill.hasValue()) return pr::failedTask(searchSkill.error());
    auto query = context.inject(optionalPreset(agent, workspaceQueryToolKey, &Agent::bindWorkspaceQuery));
    if (!query.hasValue()) return pr::failedTask(query.error());
    auto read = context.inject(optionalPreset(agent, workspaceReadToolKey, &Agent::bindWorkspaceRead));
    if (!read.hasValue()) return pr::failedTask(read.error());
    pr::Runtime workflow([agent](pr::Context ctx) {
        const auto gateway = ctx.consume<WorkflowMaterialPort>({workflowMaterialKey});
        if (!gateway.hasValue()) return pr::failedTask(gateway.error());
        const auto receipts = ctx.consume<ActionReceiptPort>({actionReceiptsKey});
        if (!receipts.hasValue()) return pr::failedTask(receipts.error());
        auto binding = ctx.effect([agent, gateway = gateway.value(), receipts = receipts.value()](pr::EffectSetupContext setup) {
            agent->bindWorkflow({gateway, receipts, setup.cancellation()});
            auto cleanup = setup.addCleanup([agent] { agent->unbindWorkflow(); return pr::completedTask(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, "agent.material-workflow");
        return binding.hasValue() ? binding.value().ready() : pr::failedTask(binding.error());
    }, {pr::ServiceRequirement::of<WorkflowMaterialPort>({workflowMaterialKey}),
        pr::ServiceRequirement::of<ActionReceiptPort>({actionReceiptsKey})});
    auto attached = context.inject(workflow);
    return attached.hasValue() ? pr::completedTask() : pr::failedTask(attached.error());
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
    const auto child = context.inject(runtime, context.config());
    if (!child.hasValue()) return failedTask(child.error());
    const auto goals = context.inject(goalRoundRuntime());
    if (!goals.hasValue()) return failedTask(goals.error());
    const auto goalControl = context.inject(goalControlRuntime());
    if (!goalControl.hasValue()) return failedTask(goalControl.error());
    const auto goalSearch = context.inject(goalWorkspaceSearchRuntime());
    if (!goalSearch.hasValue()) return failedTask(goalSearch.error());
    const auto reminders = context.inject(reminderProposalRuntime());
    if (!reminders.hasValue()) return failedTask(reminders.error());
    const auto reviews = context.inject(planReviewRuntime());
    if (!reviews.hasValue()) return failedTask(reviews.error());
    const auto questions = context.inject(userQuestionRuntime(), context.config());
    if (!questions.hasValue()) return failedTask(questions.error());
    const auto templates = context.inject(workflowTemplateRuntime(), context.config());
    if (!templates.hasValue()) return failedTask(templates.error());
    const auto team = context.inject(teamTextRuntime(), context.config());
    return team.hasValue() ? completedTask() : failedTask(team.error());
}
