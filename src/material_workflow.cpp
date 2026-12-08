#include "material_workflow.hpp"
#include <wuwe/agent/planning/plan_runner.hpp>
#include <wuwe/common/sha256.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <array>
#include <fstream>

namespace loom_ai::workflow {
namespace {
namespace p = wuwe::agent::planning;
namespace fs = std::filesystem;
using Json = nlohmann::json;

bool digest(const std::string& value)
{
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

void replace(const fs::path& target, const std::string& bytes)
{
    auto temp = target;
    temp += L".tmp";
    {
        Handle file;
        file.value = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD n = 0;
        if (file.value == INVALID_HANDLE_VALUE || bytes.size() > MAXDWORD ||
            !WriteFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr) ||
            n != bytes.size() || !FlushFileBuffers(file.value))
            throw Error(Code::Storage, "Cannot write workflow checkpoint");
    }
    if (!MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        throw Error(Code::Storage, "Cannot commit workflow checkpoint");
}

p::plan graph(const std::string& id)
{
    p::plan plan;
    plan.id = id;
    plan.goal = "Summarize selected material";
    plan.steps = {{.id = "read", .title = "Read selected material"},
                  {.id = "summary", .title = "Summarize selected material", .depends_on = {"read"}}};
    return plan;
}

class Store final : public p::plan_store {
public:
    explicit Store(const Scope& scope) : scope_(scope)
    {
        std::error_code ec;
        fs::create_directories(scope.directory, ec);
        if (ec) throw Error(Code::Storage, "Cannot open workflow checkpoint directory");
        const auto stem = wuwe::common::sha256_hex(scope.taskId);
        file_ = scope.directory / (stem + ".json");
        const auto lockPath = scope.directory / (stem + ".lock");
        // No sharing: Windows releases ownership on close or process death.
        lock_.value = CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (lock_.value == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_SHARING_VIOLATION)
                throw Error(Code::Conflict, "Workflow already running");
            throw Error(Code::Storage, "Cannot acquire workflow file lock");
        }
        // An initialized lock outlives process death and the data handle.
        // A missing checkpoint for such a task cannot authorize new actions.
        char marker = 0;
        DWORD read = 0;
        if (!ReadFile(lock_.value, &marker, 1, &read, nullptr) || (read != 0 && marker != '1'))
            throw Error(Code::Storage, "Invalid workflow lock marker");
        initialized_ = read != 0;
        if (!fs::exists(file_)) {
            if (initialized_) throw Error(Code::Interrupted, "Workflow checkpoint is missing");
            return;
        }
        if (fs::file_size(file_) > 64 * 1024) throw Error(Code::Storage, "Oversized workflow checkpoint");
        try {
            std::ifstream input(file_, std::ios::binary);
            Json saved = Json::parse(input);
            const auto checksum = saved.at("checksum").get<std::string>();
            saved.erase("checksum");
            if (checksum != wuwe::common::sha256_hex(saved.dump()))
                throw Error(Code::Storage, "Workflow checkpoint checksum mismatch");
            if (saved.at("version") != 1 || saved.at("task") != scope.taskId ||
                saved.at("material") != scope.materialId || saved.at("snapshot") != scope.snapshotSha256)
                throw Error(Code::Conflict, "Workflow scope has changed");
            states_ = saved.at("steps");
            if (states_.size() != 2 || !p::plan_step_status_from_string(states_.at("read").get<std::string>()) ||
                !p::plan_step_status_from_string(states_.at("summary").get<std::string>()))
                throw Error(Code::Storage, "Invalid workflow step checkpoint");
            const auto& action = saved.at("receipt");
            if (!action.is_null()) {
                ticket = Ticket{action.at("run").get<std::string>(), action.at("action").get<std::string>()};
                resultHash = action.at("result").get<std::string>();
                mustHaveReceipt = action.at("observed").get<bool>();
                if (ticket->runId.empty() || ticket->actionId != "workflow-read" ||
                    (!resultHash.empty() && (!digest(resultHash) || !mustHaveReceipt)))
                    throw Error(Code::Storage, "Invalid workflow receipt checkpoint");
            }
            if (states_.at("read") == "completed" && (!ticket || resultHash.empty()))
                throw Error(Code::Interrupted, "Completed step has no recorded receipt");
            existing_ = true;
        } catch (const Json::exception&) {
            throw Error(Code::Storage, "Invalid workflow checkpoint");
        }
    }

    void persist()
    {
        Json action;
        if (ticket) action = {{"run", ticket->runId}, {"action", ticket->actionId}, {"result", resultHash},
                              {"observed", mustHaveReceipt}};
        Json saved{{"version", 1}, {"task", scope_.taskId}, {"material", scope_.materialId},
                   {"snapshot", scope_.snapshotSha256}, {"steps", states_}, {"receipt", action}};
        saved["checksum"] = wuwe::common::sha256_hex(saved.dump());
        replace(file_, saved.dump());
        if (!initialized_) {
            DWORD written = 0;
            if (!WriteFile(lock_.value, "1", 1, &written, nullptr) || written != 1 || !FlushFileBuffers(lock_.value))
                throw Error(Code::Storage, "Cannot mark workflow checkpoint initialized");
            initialized_ = true;
        }
    }
    void save(const p::plan& plan) override
    {
        for (const auto& step : plan.steps) states_[step.id] = p::to_string(step.status);
        persist();
    }
    std::optional<p::plan> load(const std::string& id) const override
    {
        if (!existing_ || id != scope_.taskId) return {};
        // Reconcile even a previously completed read against authoritative
        // receipts; request a new summary under the current model grant.
        return graph(id);
    }
    std::vector<p::plan> list() const override
    {
        return existing_ ? std::vector<p::plan>{graph(scope_.taskId)} : std::vector<p::plan>{};
    }
    bool erase(const std::string&) override { throw Error(Code::Storage, "Cannot erase an active workflow"); }
    std::optional<Ticket> ticket;
    std::string resultHash;
    bool mustHaveReceipt = false;
private:
    const Scope& scope_;
    Handle lock_;
    fs::path file_;
    Json states_ = Json::object();
    bool existing_ = false;
    bool initialized_ = false;
};

void checkCancel(const Hooks& hooks)
{
    if (hooks.cancelled()) throw Error(Code::Cancelled, "Workflow cancelled");
}

void progress(const Hooks& hooks, const std::string& step, const std::string& state)
{
    if (hooks.progress) hooks.progress(step, state);
}

bool reconcile(Store& store, const Scope& scope, const Hooks& hooks)
{
    const Receipt receipt = hooks.lookup(*store.ticket);
    if (receipt.status != Status::Absent && !store.mustHaveReceipt) {
        store.mustHaveReceipt = true;
        store.persist();
    }
    switch (receipt.status) {
    case Status::Absent:
        if (store.mustHaveReceipt) throw Error(Code::Interrupted, "Previously observed action receipt is unavailable");
        return false;
    case Status::Denied:    throw Error(Code::Denied, "Workflow read was denied");
    case Status::Cancelled: throw Error(Code::Cancelled, "Workflow read was cancelled");
    case Status::Uncertain: throw Error(Code::Interrupted, "Workflow action requires reconciliation");
    case Status::Completed: break;
    }
    if (receipt.materialId != scope.materialId || receipt.snapshotSha256 != scope.snapshotSha256 ||
        !digest(receipt.resultSha256) || (!store.resultHash.empty() && store.resultHash != receipt.resultSha256))
        throw Error(Code::Interrupted, "Workflow receipt does not match the selected material");
    store.resultHash = receipt.resultSha256;
    store.persist();
    return true;
}

void approvedRead(Store& store, const Scope& scope, const Hooks& hooks)
{
    if (store.ticket && store.ticket->runId == scope.runId)
        throw Error(Code::Conflict, "Retry the interrupted workflow with a new Run");
    Ticket fresh{scope.runId, "workflow-read"};
    if (hooks.lookup(fresh).status != Status::Absent)
        throw Error(Code::Interrupted, "New workflow action identity already has a receipt");
    store.ticket = std::move(fresh);
    store.persist(); // Durable dispatch intent precedes any request to Harness.
    checkCancel(hooks);
    hooks.read(*store.ticket);
    store.mustHaveReceipt = true;
    store.persist();
    if (!reconcile(store, scope, hooks)) throw Error(Code::Interrupted, "Harness has not confirmed the read");
}

// The pinned runner detaches each std::thread even on normal completion.
// Its result future becomes ready before its final notify and C++ destructors.
struct StepThreads {
    std::array<Handle, 2> handles;
    DWORD unretainedId = 0;
    FILETIME unretainedCreation{};
    void observe(std::size_t index)
    {
        auto& handle = handles.at(index);
        HANDLE retained;
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &retained,
                             SYNCHRONIZE, FALSE, 0)) {
            unretainedId = GetCurrentThreadId();
            FILETIME exit, kernel, user;
            GetThreadTimes(GetCurrentThread(), &unretainedCreation, &exit, &kernel, &user);
            throw Error(Code::Storage, "Cannot retain workflow worker thread");
        }
        handle.value = retained;
    }
    ~StepThreads()
    {
        for (const auto& handle : handles)
            if (handle.value != INVALID_HANDLE_VALUE) WaitForSingleObject(handle.value, INFINITE);
        // A failed handle allocation still leaves Wuwe's detached worker to
        // unwind. Reopen it or verify that this thread instance has exited.
        while (unretainedId) {
            HANDLE thread = OpenThread(SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, unretainedId);
            if (thread) {
                FILETIME created, exit, kernel, user;
                const bool known = GetThreadTimes(thread, &created, &exit, &kernel, &user);
                if (!known || !(unretainedCreation.dwLowDateTime || unretainedCreation.dwHighDateTime) ||
                    CompareFileTime(&unretainedCreation, &created) == 0)
                    WaitForSingleObject(thread, INFINITE);
                CloseHandle(thread);
                break;
            }
            if (GetLastError() == ERROR_INVALID_PARAMETER) break;
            Sleep(1);
        }
    }
};
} // namespace

std::string run(const Scope& scope, const Hooks& hooks)
{
    if (!scope.directory.is_absolute() || scope.taskId.empty() || scope.runId.empty() ||
        scope.materialId.empty() || !digest(scope.snapshotSha256))
        throw Error(Code::Protocol, "Invalid workflow scope");
    checkCancel(hooks);
    Store store(scope);
    std::exception_ptr failure;
    std::string summary;
    StepThreads threads;
    const auto executor = std::make_shared<p::function_plan_executor>(
        [&](const p::plan_step& step, const p::plan_execution_context&) {
            try {
                threads.observe(step.id == "read" ? 0 : 1);
                checkCancel(hooks);
                progress(hooks, step.id, "started");
                if (step.id == "read") {
                    approvedRead(store, scope, hooks);
                } else {
                    if (!store.ticket || store.resultHash.empty())
                        throw Error(Code::Interrupted, "Summary requires a completed material receipt");
                    summary = hooks.summarize(*store.ticket);
                    if (summary.empty()) throw Error(Code::Protocol, "Model returned an empty workflow summary");
                }
                checkCancel(hooks);
                progress(hooks, step.id, "completed");
                return p::plan_step_result::completed();
            } catch (...) {
                failure = std::current_exception();
                return p::plan_step_result::failed("Workflow step interrupted");
            }
        });
    const auto plan = graph(scope.taskId);
    p::plan_runner runner({.planner = std::make_shared<p::static_planner>(plan), .executor = executor, .store = &store});
    const p::planning_request request{.goal = plan.goal};
    auto previous = store.load(scope.taskId);
    if (previous && store.ticket && reconcile(store, scope, hooks)) {
        previous->steps.front().status = p::plan_step_status::completed;
        progress(hooks, "read", "reused");
    }
    const auto result = previous ? runner.resume(*previous, request) : runner.run(request);
    if (failure) std::rethrow_exception(failure);
    checkCancel(hooks);
    if (!result.completed) throw Error(Code::Interrupted, "Workflow did not complete");
    return summary;
}
} // namespace loom_ai::workflow
