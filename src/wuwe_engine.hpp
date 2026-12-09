#pragma once

#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace loom_ai::engine {

struct Tool {
    std::string name;
    std::string generation;
    std::string description;
    std::string parametersJson;
};

struct ModelReply {
    std::string text;
    std::string toolCallsJson;
};

struct Hooks {
    std::function<std::vector<Tool>()> catalog;
    std::function<ModelReply(int step, const std::string& continuationJson,
                             const std::vector<Tool>& tools)> model;
    std::function<std::string(const std::string& actionId, const Tool& tool,
                              const std::string& argumentsJson, const std::string& wireCallId)> execute;
    std::function<bool()> cancelled;
};

enum class Code { Protocol, Limit, MissingTool, Cancelled };

class Error : public std::runtime_error {
public:
    Error(Code code, const char* message) : std::runtime_error(message), code(code) {}
    Code code;
};

// Call on a worker. A callback may throw to terminate the run with its original
// error. The caller retains streamed UI deltas and material receipts in its Run.
std::string run(std::string prompt, Hooks hooks);

} // namespace loom_ai::engine
