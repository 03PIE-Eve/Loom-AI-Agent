#pragma once

#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>

namespace loom_ai::workflow {
bool ownsCheckpoint(const std::string& stem, const std::string& bytes);
struct Scope {
    std::filesystem::path directory;
    std::string taskId, runId, materialId, snapshotSha256;
};
struct Ticket {
    std::string runId, actionId;
};
enum class Status { Absent, Completed, Denied, Cancelled, Uncertain };
struct Receipt {
    Status status;
    std::string materialId, snapshotSha256, resultSha256;
};
struct Hooks {
    std::function<Receipt(const Ticket&)> lookup;
    std::function<void(const Ticket&)> read;
    // Must verify the current run's grant and receipt before model dispatch.
    std::function<std::string(const Ticket&)> summarize;
    std::function<bool()> cancelled;
    std::function<void(const std::string& stepId, const std::string& status)> progress;
};
enum class Code { Conflict, Interrupted, Denied, Cancelled, Storage, Protocol };
class Error : public std::runtime_error {
public:
    Error(Code code, const char* message) : std::runtime_error(message), code(code) {}
    Code code;
};
// Executed on the background worker. Returns after admitted callbacks drain.
std::string run(const Scope& scope, const Hooks& hooks);
} // namespace loom_ai::workflow
