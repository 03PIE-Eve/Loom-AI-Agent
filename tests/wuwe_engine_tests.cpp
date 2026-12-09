#include "wuwe_engine.hpp"
#include "timed_tool.hpp"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>

namespace {
using namespace loom_ai::engine;
using namespace std::chrono_literals;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

QJsonObject call(const QString& id)
{
    return {{"id", id}, {"type", "function"}, {"index", 1},
            {"function", QJsonObject{{"name", "read_material"}, {"arguments", "{ \"materialId\": \"M\" }"}}}};
}

ModelReply propose(const QJsonArray& calls)
{
    return {"", QJsonDocument(calls).toJson(QJsonDocument::Compact).toStdString()};
}

Hooks baseHooks()
{
    Hooks hooks;
    hooks.cancelled = [] { return false; };
    hooks.catalog = [] { return std::vector<Tool>{{"read_material", "g1", "Read", "{}"}}; };
    return hooks;
}

void batchAndHistory()
{
    auto hooks = baseHooks();
    std::vector<std::string> actions;
    std::vector<std::string> wireCalls;
    const std::string text = std::string(7000, 'a') + "\n\t资料🌳\r\n";
    int catalogs = 0;
    hooks.catalog = [&] {
        ++catalogs;
        return std::vector<Tool>{{"read_material", std::to_string(catalogs), "Read", "{}"}};
    };
    hooks.model = [&](int step, const std::string& json, const std::vector<Tool>& tools) {
        CHECK(tools.at(0).generation == std::to_string(step));
        const auto history = QJsonDocument::fromJson(QByteArray::fromStdString(json));
        CHECK(history.isArray());
        const auto rows = history.array();
        if (step == 1) {
            CHECK(rows.isEmpty());
            return propose({call("a"), call("b")});
        }
        CHECK(rows.at(0).toObject().value("tool_calls").toArray() == (QJsonArray{call("a"), call("b")}));
        const auto content = QString::fromUtf8(text.data(), int(text.size()));
        const auto expectedTool = [&](const QString& id) {
            return QJsonObject{{"role", "tool"}, {"content", content}, {"tool_call_id", id}};
        };
        CHECK(rows.at(1).toObject() == expectedTool("a"));
        CHECK(rows.at(2).toObject() == expectedTool("b"));
        if (step == 2) {
            CHECK(rows.size() == 3);
            return propose({call("a")});
        }
        CHECK(step == 3 && rows.size() == 5);
        CHECK(rows.at(3).toObject().value("tool_calls").toArray() == QJsonArray{call("a")});
        CHECK(rows.at(4).toObject() == expectedTool("a"));
        return ModelReply{"done", "[]"};
    };
    hooks.execute = [&](const std::string& action, const Tool& tool, const std::string& args, const std::string& wireCallId) {
        CHECK(tool.generation == (actions.size() < 2 ? "1" : "2"));
        CHECK(args == "{ \"materialId\": \"M\" }");
        actions.push_back(action);
        wireCalls.push_back(wireCallId);
        return text;
    };
    CHECK(run("test", hooks) == "done");
    CHECK((actions == std::vector<std::string>{"step-1-action-1", "step-1-action-2", "step-2-action-1"}));
    CHECK((wireCalls == std::vector<std::string>{"a", "b", "a"}));
    CHECK(catalogs == 3);
}

void rejectsBeforeContinuing(const QJsonArray& proposal, const std::string& content,
                            Code reason, int modelCount, int toolCount)
{
    auto hooks = baseHooks();
    int models = 0;
    int tools = 0;
    hooks.model = [&](int, const auto&, const auto&) { ++models; return propose(proposal); };
    hooks.execute = [&](const auto&, const auto&, const auto&, const auto&) { ++tools; return content; };
    try {
        run("test", hooks);
        throw std::runtime_error("expected framework run to fail");
    } catch (const Error& error) {
        CHECK(error.code == reason);
        CHECK(models == modelCount && tools == toolCount);
    }
}

void failuresAndBounds()
{
    auto missing = call("a");
    missing.remove("id");
    rejectsBeforeContinuing({call("a"), missing}, "", Code::Protocol, 1, 0);
    rejectsBeforeContinuing({call("a"), call("a")}, "", Code::Protocol, 1, 0);
    QJsonArray tooMany;
    for (int i = 0; i < 17; ++i) tooMany.append(call(QString::number(i)));
    rejectsBeforeContinuing(tooMany, "", Code::Limit, 1, 0);
    rejectsBeforeContinuing({call("a")}, std::string(65537, 'x'), Code::Limit, 1, 1);
    rejectsBeforeContinuing({call("a")}, "ok", Code::Limit, 16, 16);

    struct Denied { std::string receipt; };
    int models = 0;
    int attempts = 0;
    auto hooks = baseHooks();
    hooks.model = [&](int, const auto&, const auto&) { ++models; return propose({call("a"), call("b")}); };
    hooks.execute = [&](const auto& id, const auto&, const auto&, const auto&) -> std::string {
        ++attempts;
        throw Denied{id};
    };
    try {
        run("test", hooks);
        throw std::runtime_error("expected Harness rejection");
    } catch (const Denied& failure) {
        CHECK(failure.receipt == "step-1-action-1");
        CHECK(models == 1 && attempts == 1);
    }
}

void cancelDuringTool()
{
    auto hooks = baseHooks();
    std::atomic<bool> cancelled{false};
    std::promise<void> started, release;
    auto entered = started.get_future();
    auto settle = release.get_future();
    int models = 0;
    hooks.cancelled = [&] { return cancelled.load(); };
    hooks.model = [&](int, const auto&, const auto&) { ++models; return propose({call("a")}); };
    hooks.execute = [&](const auto&, const auto&, const auto&, const auto&) {
        started.set_value();
        settle.wait();
        return std::string("late tool result");
    };
    auto worker = std::async(std::launch::async, [&] { return run("test", hooks); });
    const auto enteredStatus = entered.wait_for(3s);
    cancelled.store(true);
    const auto pending = worker.wait_for(10ms);
    release.set_value();
    CHECK(enteredStatus == std::future_status::ready && pending == std::future_status::timeout);
    try {
        worker.get();
        throw std::runtime_error("expected cancellation");
    } catch (const Error& e) {
        CHECK(e.code == Code::Cancelled && models == 1);
    }
}

void timeoutDuringPhysicalExit()
{
    // Hold the actual Wuwe tool worker in its TLS destructor after the error
    // has reached the runner. Joining the error-bearing Task alone is too early.
    struct ExitProbe {
        std::promise<void>& entering;
        std::shared_future<void> release;
        ~ExitProbe() { entering.set_value(); release.wait(); }
    };
    std::promise<void> entering, resume;
    auto exiting = entering.get_future();
    auto released = resume.get_future().share();
    fixture::TimedTool downstream;
    auto hooks = baseHooks();
    int models = 0;
    hooks.model = [&](int, const auto&, const auto&) { ++models; return propose({call("a")}); };
    hooks.execute = [&](const auto&, const auto&, const auto&, const auto&) -> std::string {
        thread_local ExitProbe probe{entering, released};
        throw std::system_error(downstream.result());
    };
    auto completion = std::async(std::launch::async, [&] { return run("test", hooks); });
    const auto entered = exiting.wait_for(3s);
    const auto pending = completion.wait_for(10ms);
    const bool active = downstream.callbackActive();
    resume.set_value();
    downstream.releaseAndJoin();
    CHECK(entered == std::future_status::ready && active && pending == std::future_status::timeout);
    try {
        completion.get();
        throw std::runtime_error("expected tool timeout");
    } catch (const std::system_error& e) {
        CHECK(e.code() == std::errc::timed_out && models == 1);
    }
}
} // namespace

int main()
{
    try {
        batchAndHistory();
        failuresAndBounds();
        cancelDuringTool();
        timeoutDuringPhysicalExit();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
