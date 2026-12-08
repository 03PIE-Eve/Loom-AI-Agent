#include "timed_tool.hpp"
#include <wuwe/agent/llm/llm_agent_runner.h>

using namespace std::chrono_literals;
namespace fixture {
namespace {
class Model final : public wuwe::llm_client {
public:
    wuwe::llm_response complete(const wuwe::llm_request&) override
    {
        return {.tool_calls = {{"call", "delayed_read", "{}"}}};
    }
};

struct DelayedTool {
    std::atomic<bool>& active;
    std::shared_future<void> release;
    std::vector<wuwe::agent::tools::tool_descriptor> descriptors() const
    {
        return {{.name = "delayed_read", .timeout = 250ms}};
    }
    std::vector<wuwe::llm_tool> tools() const { return {descriptors().front().model_tool()}; }
    wuwe::llm_tool_result invoke(const wuwe::agent::tools::tool_invocation&)
    {
        active.store(true);
        release.wait();
        active.store(false);
        return {.content = "late result"};
    }
};
}

TimedTool::TimedTool()
{
    std::promise<std::error_code> report;
    result_ = report.get_future().share();
    auto tool = std::make_shared<DelayedTool>(DelayedTool{active_, release_.get_future().share()});
    worker_ = std::async(std::launch::async, [tool, report = std::move(report)]() mutable {
        try {
            namespace rt = wuwe::agent::runtime;
            Model model;
            wuwe::llm_agent_runner runner(model, tool);
            auto workers = std::make_shared<rt::thread_pool_executor>(rt::thread_pool_options{.threads = 1});
            auto scheduler = std::make_shared<rt::timer_scheduler>(workers);
            wuwe::llm_agent_run_options options;
            options.tool_executor = workers;
            options.scheduler = scheduler;
            std::error_code outcome;
            options.callbacks.prepare_tool_result = [&](const auto&, wuwe::llm_tool_result result) {
                if (result.error_category == wuwe::agent::tools::tool_error_category::timeout &&
                    result.metadata["late_result_discarded"] == "true")
                    outcome = result.error_code;
                return std::optional<wuwe::llm_tool_result>{};
            };
            runner.complete("run synthetic delayed tool", std::move(options));
            report.set_value(outcome);
            scheduler->shutdown();
            workers->shutdown(); // The public deadline result precedes this join.
        } catch (...) {
            report.set_exception(std::current_exception());
        }
    });
}

bool TimedTool::resultReady() const { return result_.wait_for(0ms) == std::future_status::ready; }

void TimedTool::releaseAndJoin()
{
    if (!worker_.valid()) return;
    release_.set_value();
    worker_.get();
}

TimedTool::~TimedTool()
{
    if (worker_.valid()) {
        release_.set_value();
        worker_.wait();
    }
}
}
