#include "coverage_review_engine.hpp"
#include "coverage_review_template.hpp"
#include "detached_worker.hpp"
#include <wuwe/agent/planning/plan_runner.hpp>
#include <array>
#include <filesystem>
#include <limits>

namespace loom_ai::coverage_review {
namespace {
namespace fs = std::filesystem;
namespace planning = wuwe::agent::planning;
using namespace ports;
using Json = nlohmann::json;
// The transport accepts up to 1 MiB per response. The checkpoint retains two
// verified responses plus their Markdown projection, which escapes punctuation.
constexpr std::size_t maxCheckpointBytes = 16 * 1024 * 1024;

struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

QByteArray checksum(const std::string& bytes)
{
    return QCryptographicHash::hash(QByteArray::fromRawData(bytes.data(), static_cast<int>(bytes.size())),
                                    QCryptographicHash::Sha256).toHex();
}

struct Paths {
    fs::path checkpoint;
    fs::path lock;
};

Paths paths(const QString& directory, const WorkflowRunIdentity& identity)
{
    const fs::path root(directory.toStdWString());
    if (!root.is_absolute() || !validWorkflowIdentity(identity) || identity.templateId != QLatin1String(templateId))
        throw Error(Code::Invalid, "Invalid coverage workflow scope");
    const Json key = Json::array({identity.owner.historyId.toStdString(), identity.owner.runId.toStdString()});
    const auto name = checksum(key.dump()).toStdString();
    const auto path = root / "requirements-coverage-v1";
    return {path / (name + ".json"), path / (name + ".lock")};
}

class RunLock {
public:
    RunLock(const Paths& paths, bool create)
    {
        if (create) {
            std::error_code error;
            fs::create_directories(paths.lock.parent_path(), error);
            if (error) throw Error(Code::Storage, "Cannot open coverage checkpoint directory");
        }
        file_.value = CreateFileW(paths.lock.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  create ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_.value == INVALID_HANDLE_VALUE) {
            const auto error = GetLastError();
            if (error == ERROR_SHARING_VIOLATION) throw Error(Code::Conflict, "Coverage workflow already running");
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                throw Error(Code::NotFound, "Coverage workflow has no checkpoint");
            throw Error(Code::Storage, "Cannot acquire coverage checkpoint lock");
        }
        char marker = 0;
        DWORD count = 0;
        if (!ReadFile(file_.value, &marker, 1, &count, nullptr) || (count != 0 && marker != '1'))
            throw Error(Code::Storage, "Invalid coverage checkpoint marker");
        initialized_ = count != 0;
    }

    bool initialized() const { return initialized_; }

    void markInitialized()
    {
        if (initialized_) return;
        DWORD count = 0;
        if (!WriteFile(file_.value, "1", 1, &count, nullptr) || count != 1 || !FlushFileBuffers(file_.value))
            throw Error(Code::Storage, "Cannot record coverage checkpoint initialization");
        initialized_ = true;
    }

private:
    Handle file_;
    bool initialized_ = false;
};

std::optional<std::string> readAtomic(const fs::path& path)
{
    Handle file;
    file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file.value == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return {};
        throw Error(Code::Storage, "Cannot read coverage checkpoint");
    }
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file.value, &size) || size.QuadPart <= 0 ||
        static_cast<std::uint64_t>(size.QuadPart) > maxCheckpointBytes)
        throw Error(Code::Storage, "Invalid coverage checkpoint size");
    auto bytes = std::string(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD count = 0;
    if (!ReadFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) || count != bytes.size())
        throw Error(Code::Storage, "Cannot read complete coverage checkpoint");
    return bytes;
}

void replaceAtomic(const fs::path& path, const std::string& bytes)
{
    if (bytes.size() > maxCheckpointBytes) throw Error(Code::Storage, "Coverage checkpoint exceeds its size limit");
    auto temporary = path;
    temporary += L".tmp";
    {
        Handle file;
        file.value = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD count = 0;
        if (file.value == INVALID_HANDLE_VALUE ||
            !WriteFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) ||
            count != bytes.size() || !FlushFileBuffers(file.value))
            throw Error(Code::Storage, "Cannot write coverage checkpoint");
    }
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        throw Error(Code::Storage, "Cannot commit coverage checkpoint");
}

Json identityJson(const WorkflowRunIdentity& identity)
{
    const auto& owner = identity.owner;
    return {{"history", owner.historyId.toStdString()}, {"conversation", owner.conversationId.toStdString()},
            {"workspace", owner.workspaceId.toStdString()}, {"task", owner.taskId.toStdString()}, {"run", owner.runId.toStdString()},
            {"template", identity.templateId.toStdString()}, {"input", identity.inputSha256.toStdString()},
            {"model", identity.modelBindingSha256.toStdString()}};
}

planning::plan graph(const WorkflowRunIdentity& identity)
{
    const auto stages = initialStages();
    planning::plan plan;
    plan.id = identity.owner.runId.toStdString();
    plan.goal = definition().label.toStdString();
    for (const auto& stage : stages) {
        planning::plan_step step{.id = stage.id.toStdString(), .title = stage.label.toStdString()};
        if (!plan.steps.empty()) step.depends_on.push_back(plan.steps.back().id);
        if (!stage.members.isEmpty()) step.assigned_agent = stage.members.front().id.toStdString();
        plan.steps.push_back(std::move(step));
    }
    return plan;
}

struct Checkpoint {
    WorkflowStatus status = WorkflowStatus::Pending;
    planning::plan plan;
};

bool terminal(WorkflowStatus status)
{
    return status == WorkflowStatus::Completed || status == WorkflowStatus::Failed || status == WorkflowStatus::Cancelled;
}

bool complete(const planning::plan_step& step)
{
    return step.status == planning::plan_step_status::completed;
}

std::size_t firstUnfinished(const planning::plan& plan)
{
    const auto step = std::find_if_not(plan.steps.begin(), plan.steps.end(), complete);
    return static_cast<std::size_t>(std::distance(plan.steps.begin(), step));
}

QJsonObject qobject(const Json& value)
{
    const auto bytes = value.dump();
    const auto parsed = QJsonDocument::fromJson(QByteArray::fromRawData(bytes.data(), static_cast<int>(bytes.size())));
    if (!parsed.isObject()) throw Error(Code::Protocol, "Coverage workflow artifact is not an object");
    return parsed.object();
}

Json json(const QJsonObject& object)
{
    const auto bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
    return Json::parse(bytes.constData(), bytes.constData() + bytes.size());
}

// Keep Wuwe's graph, attempts and committed outputs. Runtime inputs, raw model
// replies and callback diagnostics stay off disk.
Checkpoint projection(const WorkflowRunIdentity& identity, const planning::plan& value, WorkflowStatus status)
{
    auto plan = graph(identity);
    const auto finished = firstUnfinished(value);
    const auto count = status == WorkflowStatus::Completed ? finished : std::min(finished, plan.steps.size() - 1);
    for (std::size_t index = 0; index < plan.steps.size(); ++index) {
        auto& step = plan.steps[index];
        step.attempts = value.steps[index].attempts;
        if (index >= count) continue;
        step.status = planning::plan_step_status::completed;
        if (index + 1 == plan.steps.size()) {
            step.output = value.steps[index].output;
        } else {
            const auto artifact = value.artifacts.find(step.id);
            if (artifact == value.artifacts.end() || !artifact->second.is_object())
                throw Error(Code::Storage, "Completed coverage stage has no valid artifact");
            step.produced_artifacts = {step.id};
            plan.artifacts.emplace(step.id, artifact->second);
        }
    }
    return {status, std::move(plan)};
}

WorkflowRunSnapshot publicSnapshot(const WorkflowRunIdentity& identity, const Checkpoint& saved)
{
    auto view = WorkflowRunSnapshot{identity, saved.status, initialStages(), {}};
    const auto finished = firstUnfinished(saved.plan);
    for (std::size_t index = 0; index < view.stages.size(); ++index) {
        auto& stage = view.stages[static_cast<int>(index)];
        if (index < finished) stage.status = WorkflowStatus::Completed;
        else if (index == finished &&
                 (saved.status != WorkflowStatus::Running || saved.plan.steps[index].attempts != 0))
            stage.status = saved.status;
        for (auto& member : stage.members) member.status = stage.status;
    }
    if (saved.status == WorkflowStatus::Completed)
        view.report = QString::fromStdString(saved.plan.steps.back().output);
    return view;
}

Checkpoint decodeCheckpoint(Json envelope, const WorkflowRunIdentity& identity)
{
    try {
        const auto expected = envelope.at("checksum").get<std::string>();
        envelope.erase("checksum");
        if (checksum(envelope.dump()).toStdString() != expected || envelope.at("version") != 1)
            throw Error(Code::Storage, "Coverage checkpoint failed integrity verification");
        if (envelope.at("identity") != identityJson(identity))
            throw Error(Code::Conflict, "Coverage checkpoint belongs to a different scope");
        const auto statusValue = envelope.at("status").get<int>();
        if (statusValue < static_cast<int>(WorkflowStatus::Pending) ||
            statusValue > static_cast<int>(WorkflowStatus::Interrupted))
            throw Error(Code::Storage, "Invalid coverage checkpoint status");
        const auto status = static_cast<WorkflowStatus>(statusValue);
        auto plan = planning::plan_from_json(envelope.at("plan"));
        const auto expectedPlan = graph(identity);
        if (plan.steps.size() != expectedPlan.steps.size())
            throw Error(Code::Storage, "Invalid coverage checkpoint graph size");
        const auto canonical = projection(identity, plan, status);
        if (planning::plan_to_json(canonical.plan) != envelope.at("plan") ||
            ((status == WorkflowStatus::Completed) != (firstUnfinished(plan) == plan.steps.size())) ||
            (status == WorkflowStatus::Pending && std::any_of(plan.steps.begin(), plan.steps.end(),
                [](const auto& step) { return step.attempts != 0; })) ||
            (status == WorkflowStatus::Completed && plan.steps.back().output.empty()))
            throw Error(Code::Storage, "Invalid coverage checkpoint graph");
        for (const auto& step : plan.steps) {
            if (step.attempts > static_cast<std::size_t>((std::numeric_limits<int>::max)()) ||
                (complete(step) && step.attempts == 0))
                throw Error(Code::Storage, "Invalid coverage checkpoint attempt");
        }
        return Checkpoint{status, std::move(plan)};
    } catch (const Json::exception&) {
        throw Error(Code::Storage, "Malformed coverage checkpoint");
    }
}

std::optional<Checkpoint> readCheckpoint(const Paths& path, const WorkflowRunIdentity& identity)
{
    const auto bytes = readAtomic(path.checkpoint);
    if (!bytes) return {};
    try {
        return decodeCheckpoint(Json::parse(*bytes), identity);
    } catch (const Json::exception&) {
        throw Error(Code::Storage, "Malformed coverage checkpoint");
    }
}

void writeCheckpoint(const Paths& path, const WorkflowRunIdentity& identity, const Checkpoint& saved)
{
    Json envelope{{"version", 1}, {"identity", identityJson(identity)}, {"status", static_cast<int>(saved.status)},
                  {"plan", planning::plan_to_json(saved.plan)}};
    envelope["checksum"] = checksum(envelope.dump()).toStdString();
    replaceAtomic(path.checkpoint, envelope.dump());
}

WorkflowStatus stopped(StopReason reason)
{
    return reason == StopReason::Cancelled ? WorkflowStatus::Cancelled : WorkflowStatus::Interrupted;
}

WorkflowStatus failureStatus(const planning::plan_step& step)
{
    const auto reason = step.metadata.find("loom_stop");
    if (reason == step.metadata.end()) return WorkflowStatus::Failed;
    return reason->second == "cancelled" ? WorkflowStatus::Cancelled : WorkflowStatus::Interrupted;
}

class Store final : public planning::plan_store {
public:
    Store(const Paths& path, const WorkflowRunIdentity& identity, const Hooks& hooks, Checkpoint current)
        : path_(path), identity_(identity), hooks_(hooks), current_(std::move(current)) {}

    const Checkpoint& current() const { return current_; }

    void commit(const planning::plan& plan, WorkflowStatus status)
    {
        auto next = projection(identity_, plan, status);
        if (next.status == current_.status && planning::plan_to_json(next.plan) == planning::plan_to_json(current_.plan))
            return;
        writeCheckpoint(path_, identity_, next);
        current_ = std::move(next);
        if (hooks_.changed) {
            try { hooks_.changed(publicSnapshot(identity_, current_)); } catch (...) {}
        }
    }

    void save(const planning::plan& plan) override
    {
        if (terminal(current_.status) || current_.status == WorkflowStatus::Interrupted) return;
        const auto unfinished = firstUnfinished(plan);
        if (unfinished == plan.steps.size()) {
            const auto reason = hooks_.stop();
            commit(plan, reason == StopReason::None ? WorkflowStatus::Completed : stopped(reason));
        } else if (plan.steps[unfinished].status == planning::plan_step_status::failed ||
                   plan.steps[unfinished].status == planning::plan_step_status::blocked) {
            commit(plan, failureStatus(plan.steps[unfinished]));
        } else {
            commit(plan, current_.status);
        }
    }

    std::optional<planning::plan> load(const std::string& id) const override
    {
        if (id != current_.plan.id) return {};
        return current_.plan;
    }

    std::vector<planning::plan> list() const override { return {current_.plan}; }
    bool erase(const std::string&) override { return false; }

private:
    const Paths& path_;
    const WorkflowRunIdentity& identity_;
    const Hooks& hooks_;
    Checkpoint current_;
};

void verifyArtifacts(const WorkflowRunRequest& request, const Checkpoint& saved)
{
    const auto count = firstUnfinished(saved.plan);
    if (!count) return;
    const auto requirements = qobject(saved.plan.artifacts.at(extractStage));
    if (!validCommittedRequirements(request, requirements))
        throw Error(Code::Protocol, "Saved coverage requirements failed verification");
    if (count < 2) return;
    const auto coverage = qobject(saved.plan.artifacts.at(reviewStage));
    if (validateCoverage(request, requirements, coverage) != coverage)
        throw Error(Code::Protocol, "Saved coverage assessment failed verification");
    if (saved.status == WorkflowStatus::Completed &&
        renderReport(requirements, coverage).toStdString() != saved.plan.steps.back().output)
        throw Error(Code::Protocol, "Saved coverage report failed verification");
}

planning::plan_step_result stageFailure(StopReason reason)
{
    auto result = planning::plan_step_result::failed("Coverage workflow stage ended");
    if (reason != StopReason::None)
        result.metadata.emplace("loom_stop", reason == StopReason::Cancelled ? "cancelled" : "interrupted");
    return result;
}

planning::plan_step_result runStage(const WorkflowRunRequest& request, const planning::plan_step& step,
                                   const planning::plan_execution_context& context, const Hooks& hooks)
{
    const auto reason = hooks.stop();
    if (reason != StopReason::None) return stageFailure(reason);
    if (step.id == publishStage) {
        const auto report = renderReport(qobject(context.artifacts.at(extractStage)), qobject(context.artifacts.at(reviewStage)));
        return report.isEmpty() ? stageFailure(StopReason::None) : planning::plan_step_result::completed(report.toStdString());
    }
    const auto stageId = QString::fromStdString(step.id);
    const auto requirements = step.id == reviewStage ? qobject(context.artifacts.at(extractStage)) : QJsonObject{};
    const auto modelInput = prompt(request, stageId, static_cast<int>(step.attempts), requirements);
    if (modelInput.instruction.isEmpty() || modelInput.input.isEmpty()) return stageFailure(StopReason::None);
    const auto answer = hooks.model(modelInput);
    const auto afterModel = hooks.stop();
    if (afterModel != StopReason::None) return stageFailure(afterModel);
    const auto validated = step.id == extractStage ? validateRequirements(request, answer) :
        validateCoverage(request, requirements, answer);
    if (!validated) return stageFailure(StopReason::None);
    auto result = planning::plan_step_result::completed();
    result.artifacts.emplace(step.id, json(*validated));
    return result;
}

void runPlan(Store& store, const WorkflowRunRequest& request, const Hooks& hooks, bool resume)
{
    const auto canonical = graph(request.identity);
    std::array<DetachedWorker, 3> threads;
    // Let each cooperative gateway call settle before Wuwe advances or
    // returns. An eager runner timeout could detach before the worker starts.
    auto executor = std::make_shared<planning::function_plan_executor>(
        [&](const planning::plan_step& step, const planning::plan_execution_context& context) {
            const auto target = std::find_if(canonical.steps.begin(), canonical.steps.end(),
                [&](const auto& item) { return item.id == step.id; });
            if (target == canonical.steps.end() || !threads[std::distance(canonical.steps.begin(), target)].retainCurrent())
                return stageFailure(hooks.stop());
            try {
                return runStage(request, step, context, hooks);
            } catch (...) {
                return stageFailure(hooks.stop());
            }
        });
    planning::plan_runner runner({.planner = std::make_shared<planning::static_planner>(canonical),
        .executor = executor, .store = &store,
        .observer = [&](const planning::plan_event& event) {
            // Wuwe's ordinary save happens after the step. Commit the dispatch
            // attempt before the step worker can call its model.
            if (event.type == planning::plan_event_type::step_started) {
                if (event.step->attempts > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
                    throw Error(Code::Conflict, "Coverage step attempt limit exhausted");
                store.commit(*event.current_plan, WorkflowStatus::Running);
            }
        }});
    planning::planning_request work{.goal = canonical.goal};
    for (const auto& stage : canonical.steps)
        if (stage.assigned_agent) work.available_agents.push_back(*stage.assigned_agent);
    if (resume) {
        const auto previous = store.current().plan;
        runner.resume(previous, work);
    } else {
        runner.run(work);
    }
}

Checkpoint requireCheckpoint(const Paths& path, const WorkflowRunIdentity& identity, const RunLock& lock)
{
    auto saved = readCheckpoint(path, identity);
    if (!saved) {
        if (lock.initialized()) throw Error(Code::Storage, "Previously saved coverage checkpoint is missing");
        throw Error(Code::NotFound, "Coverage workflow has no checkpoint");
    }
    return std::move(*saved);
}

} // namespace

bool ownsCheckpoint(const QString& stem, const QByteArray& bytes)
{
    try {
        auto record = Json::parse(bytes.constData(), bytes.constData() + bytes.size());
        if (record.size() != 5 || record.dump() != bytes.toStdString()) return false;
        const auto& fields = record.at("identity");
        const auto text = [&](const char* key) { return QString::fromStdString(fields.at(key).get<std::string>()); };
        WorkflowRunIdentity identity{{text("history"), text("conversation"), text("workspace"), text("task"), text("run")},
                                     text("template"), text("input").toLatin1(), text("model").toLatin1()};
        if (identity.templateId != QLatin1String(templateId) || !validWorkflowIdentity(identity) ||
            checksum(Json::array({fields.at("history"), fields.at("run")}).dump()) != stem.toLatin1()) return false;
        decodeCheckpoint(std::move(record), identity);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

WorkflowRunSnapshot execute(const QString& directory, const WorkflowRunRequest& request, bool resume, const Hooks& hooks)
{
    if (!validWorkflowRequest(request) || !validFields(request.fields) || !hooks.model || !hooks.stop)
        throw Error(Code::Invalid, "Invalid coverage workflow request");
    const auto& identity = request.identity;
    const auto path = paths(directory, identity);
    RunLock lock(path, !resume);
    Checkpoint initial;
    if (resume) {
        initial = requireCheckpoint(path, identity, lock);
        verifyArtifacts(request, initial);
        if (terminal(initial.status)) return publicSnapshot(identity, initial);
    } else {
        if (readCheckpoint(path, identity) || lock.initialized())
            throw Error(Code::Conflict, "Coverage workflow is already initialized");
        initial.plan = graph(identity);
        writeCheckpoint(path, identity, initial);
    }
    lock.markInitialized();
    Store store(path, identity, hooks, std::move(initial));
    const auto reason = hooks.stop();
    if (reason != StopReason::None) {
        store.commit(store.current().plan, stopped(reason));
    } else {
        store.commit(store.current().plan, WorkflowStatus::Running);
        runPlan(store, request, hooks, resume);
        if (!terminal(store.current().status) && store.current().status != WorkflowStatus::Interrupted) {
            const auto reason = hooks.stop();
            store.commit(store.current().plan, reason == StopReason::None ? WorkflowStatus::Failed : stopped(reason));
        }
    }
    return publicSnapshot(identity, store.current());
}

WorkflowRunSnapshot inspect(const QString& directory, const WorkflowRunIdentity& identity)
{
    const auto path = paths(directory, identity);
    auto saved = readCheckpoint(path, identity);
    if (!saved || saved->status == WorkflowStatus::Running) {
        try {
            RunLock lock(path, false);
            saved = requireCheckpoint(path, identity, lock);
            if (saved->status == WorkflowStatus::Running) saved->status = WorkflowStatus::Interrupted;
        } catch (const Error& error) {
            if (error.code != Code::Conflict || !saved) throw;
            // While another process owns the run, the snapshot read above is
            // the last complete atomic view available to this observer.
        }
    }
    return publicSnapshot(identity, *saved);
}

WorkflowRunSnapshot cancel(const QString& directory, const WorkflowRunIdentity& identity)
{
    const auto path = paths(directory, identity);
    RunLock lock(path, false);
    auto saved = requireCheckpoint(path, identity, lock);
    if (!terminal(saved.status)) {
        saved.status = WorkflowStatus::Cancelled;
        writeCheckpoint(path, identity, saved);
    }
    return publicSnapshot(identity, saved);
}

} // namespace loom_ai::coverage_review
