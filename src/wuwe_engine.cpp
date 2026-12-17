#include "wuwe_engine.hpp"

#include <wuwe/agent/llm/llm_agent_runner.h>
#include <algorithm>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <set>

namespace loom_ai::engine {
namespace {
using Json = nlohmann::json;
namespace runtime = wuwe::agent::runtime;
constexpr int maxModelSteps = 16;
constexpr std::size_t maxCallsPerResponse = 16;

struct BoundCall {
    Json wire;
    Tool tool;
};

std::string stringField(const Json& object, const char* key)
{
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

// A model-generated ID is scoped to its response. Wuwe IDs must be unique for
// the whole run. Keep the provider's exact call object for the Loom gateway.
class Bindings final : public wuwe::llm_client {
public:
    explicit Bindings(Hooks hooks) : hooks_(std::move(hooks)) {}

    void checkCancellation() const
    {
        if (hooks_.cancelled()) throw Error(Code::Cancelled, "Agent Run cancelled");
    }

    std::vector<wuwe::llm_tool> tools() const
    {
        std::vector<wuwe::llm_tool> result;
        for (const auto& t : advertised_)
            result.push_back({t.name, t.description, t.parametersJson});
        return result;
    }

    wuwe::llm_response complete(const wuwe::llm_request& request) override
    {
        checkCancellation();
        if (++step_ > maxModelSteps)
            throw Error(Code::Limit, "Agent model step limit reached");
        advertised_ = hooks_.catalog();
        // The host delivers its transport deltas on the owner thread. The
        // settled reply here is the authoritative call envelope, not a UI delta.
        const auto reply = hooks_.model(step_, continuation(request).dump(), advertised_);
        checkCancellation();
        wuwe::llm_response response;
        response.content = reply.text;
        auto calls = Json::parse(reply.toolCallsJson, nullptr, false);
        if (!calls.is_array()) throw Error(Code::Protocol, "Invalid model tool call list");
        if (calls.size() > maxCallsPerResponse)
            throw Error(Code::Limit, "Agent tool call limit reached");
        std::set<std::string> ids;
        for (auto& call : calls) {
            const auto id = stringField(call, "id");
            if (id.empty() || !ids.insert(id).second || stringField(call, "type") != "function" ||
                !call.contains("function"))
                throw Error(Code::Protocol, "Invalid model tool call");
            const auto& function = call.at("function");
            const auto name = stringField(function, "name");
            const auto arguments = stringField(function, "arguments");
            if (name.empty() || !Json::parse(arguments, nullptr, false).is_object())
                throw Error(Code::Protocol, "Malformed model tool arguments");
            const auto tool = std::find_if(advertised_.begin(), advertised_.end(),
                [&](const Tool& item) { return item.name == name && !item.generation.empty(); });
            if (tool == advertised_.end())
                throw Error(Code::MissingTool, "Requested tool was not advertised");
            const auto action = "step-" + std::to_string(step_) + "-action-" +
                                std::to_string(response.tool_calls.size() + 1);
            bindings_.emplace(action, BoundCall{std::move(call), *tool});
            response.tool_calls.push_back({action, name, arguments});
        }
        return response;
    }

    wuwe::llm_tool_result invoke(const wuwe::agent::tools::tool_invocation& invocation)
    {
        try {
            checkCancellation();
            const auto& binding = bindings_.at(invocation.call_id);
            const auto& wireCallId = binding.wire.at("id").get_ref<const std::string&>();
            const auto& raw = binding.wire.at("function").at("arguments").get_ref<const std::string&>();
            if (raw != invocation.arguments_json)
                throw Error(Code::Protocol, "Tool arguments changed after model admission");
            return {.content = hooks_.execute(invocation.call_id, binding.tool, raw, wireCallId)};
        } catch (...) {
            // Wuwe converts provider exceptions into model-visible tool
            // failures. Preserve Loom's original error across that boundary.
            std::lock_guard lock(failureMutex_);
            toolFailure_ = std::current_exception();
            return {.error_code = std::make_error_code(std::errc::operation_canceled)};
        }
    }

    void checkToolResult(const wuwe::llm_tool_result& result) const
    {
        checkCancellation();
        if (!result.succeeded()) {
            std::lock_guard lock(failureMutex_);
            if (toolFailure_) std::rethrow_exception(toolFailure_);
            throw Error(Code::Protocol, "Framework rejected tool execution");
        }
    }

private:
    Json continuation(const wuwe::llm_request& request) const
    {
        Json result = Json::array();
        // Loom's gateway supplies the original prompt and authorized context.
        for (const auto& message : request.messages) {
            if (message.role == "user") continue;
            if (message.role == "assistant") {
                Json calls = Json::array();
                for (const auto& call : message.tool_calls)
                    calls.push_back(bindings_.at(call.id).wire);
                result.push_back({{"role", "assistant"}, {"content", message.content}, {"tool_calls", std::move(calls)}});
            } else if (message.role == "tool" && message.tool_call_id) {
                const auto& binding = bindings_.at(*message.tool_call_id);
                result.push_back({{"role", "tool"}, {"content", message.content}, {"tool_call_id", binding.wire.at("id")}});
            } else {
                throw Error(Code::Protocol, "Unexpected framework continuation");
            }
        }
        return result;
    }

    Hooks hooks_;
    int step_ = 0;
    std::vector<Tool> advertised_;
    std::map<std::string, BoundCall> bindings_;
    mutable std::mutex failureMutex_;
    std::exception_ptr toolFailure_;
};

} // namespace

std::string run(std::string prompt, Hooks hooks)
{
    auto bindings = std::make_shared<Bindings>(std::move(hooks));
    wuwe::llm_agent_runner runner(*bindings, bindings, maxModelSteps);
    auto workers = std::make_shared<runtime::thread_pool_executor>(
        runtime::thread_pool_options{.threads = 1, .queue_capacity = 1});
    auto scheduler = std::make_shared<runtime::timer_scheduler>(workers);
    wuwe::llm_agent_run_options options;
    options.tool_executor = workers;
    options.scheduler = scheduler;
    options.callbacks.prepare_tool_result = [bindings](const wuwe::llm_tool_call&, wuwe::llm_tool_result result) {
        bindings->checkToolResult(result);
        return std::optional<wuwe::llm_tool_result>(std::move(result));
    };
    options.callbacks.on_tool_output_projection = [](const auto&, const auto& report) {
        if (report.truncated) throw Error(Code::Limit, "Approved tool result exceeds model output budget");
    };
    // This call already runs off Qt's owner thread. Join even on failure:
    // a framework timeout may settle the Run before its tool callback exits.
    struct Drain {
        runtime::timer_scheduler& scheduler;
        runtime::thread_pool_executor& workers;
        ~Drain() { scheduler.shutdown(); workers.shutdown(); }
    } drain{*scheduler, *workers};
    const auto result = runner.complete(prompt, std::move(options));
    bindings->checkCancellation();
    if (!result) throw Error(Code::Protocol, "Agent framework rejected the model or tool response");
    return result.content;
}
} // namespace loom_ai::engine
