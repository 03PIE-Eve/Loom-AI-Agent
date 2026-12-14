#pragma once

#include <loom_ai/workflow_template.hpp>
#include <stdexcept>

namespace loom_ai::coverage_review {

bool ownsCheckpoint(const QString& stem, const QByteArray& bytes);

enum class StopReason { None, Interrupted, Cancelled };
enum class Code { Invalid, Conflict, Storage, Protocol, NotFound };

class Error final : public std::runtime_error {
public:
    Error(Code code, const char* message) : std::runtime_error(message), code(code) {}
    Code code;
};

struct Hooks {
    std::function<QJsonObject(ports::WorkflowStagePrompt)> model;
    std::function<StopReason()> stop;
    ports::WorkflowChanged changed;
};

ports::WorkflowRunSnapshot execute(const QString& directory, const ports::WorkflowRunRequest&, bool resume, const Hooks&);
ports::WorkflowRunSnapshot inspect(const QString& directory, const ports::WorkflowRunIdentity&);
ports::WorkflowRunSnapshot cancel(const QString& directory, const ports::WorkflowRunIdentity&);

} // namespace loom_ai::coverage_review
