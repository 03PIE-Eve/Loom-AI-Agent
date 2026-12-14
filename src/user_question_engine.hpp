#pragma once

#include <loom_ai/user_question.hpp>
#include <functional>
#include <stdexcept>

namespace loom_ai::question {

inline constexpr char applicationId[] = "loom.ai.agent.user-question";

using Generate = std::function<ports::ModelReply(ports::ModelStep)>;
using Cancelled = std::function<bool()>;

enum class Code { Cancelled, Conflict, Protocol, Storage, Limit };

class Error : public std::runtime_error {
public:
    Error(Code code, const char* message) : std::runtime_error(message), code(code) {}
    Code code;
};

// Called on a worker. Generate may synchronously bridge to the gateway owner.
ports::UserQuestionResult start(const QString& dbPath, const ports::UserQuestionInput&, Generate, Cancelled);
ports::UserQuestionResult resume(const QString& dbPath, const ports::UserQuestionBatch&,
                                 const ports::UserQuestionSubmission&, Generate, Cancelled);
void cancel(const QString& dbPath, const ports::UserQuestionBatch&, Cancelled);

} // namespace loom_ai::question
