#include "orchestration.hpp"
#include "wuwe_engine.hpp"
#include <QJsonDocument>
#include <QObject>
#include <chrono>
#include <future>
#include <type_traits>

namespace pr = plugin_runtime;
namespace engine = loom_ai::engine;
using namespace loom_ai::ports;

namespace {
struct PortFailure {
    pr::ErrorInfo error;
};

pr::ErrorCode codeFor(engine::Code code)
{
    switch (code) {
    case engine::Code::Protocol: return pr::ErrorCode::AbiProtocol;
    case engine::Code::Limit: return pr::ErrorCode::StepLimitExceeded;
    case engine::Code::MissingTool: return pr::ErrorCode::DependencyMissing;
    case engine::Code::Cancelled: return pr::ErrorCode::OperationCancelled;
    }
    return pr::ErrorCode::CallbackFailed;
}
}

struct Orchestration::State final : QObject {
    State(pr::ServiceRef<ModelPort> model, pr::ServiceRef<HarnessPort> harness, RunInput input,
          bool offerMaterials, Delta delta, Update update, std::function<bool()> cancelled)
        : model(std::move(model)), harness(std::move(harness)), input(std::move(input)),
          offerMaterials(offerMaterials), delta(std::move(delta)), update(std::move(update)),
          cancelled(std::move(cancelled)) {}

    pr::ServiceRef<ModelPort> model;
    pr::ServiceRef<HarnessPort> harness;
    RunInput input;
    bool offerMaterials;
    Delta delta;
    Update update;
    std::function<bool()> cancelled;
    QVector<ToolDescription> advertised;
    QStringList references;
    QString actionId;
    std::optional<Task> operation;
    std::function<void(const pr::Result<void>&)> deliver;
    std::future<pr::Result<QString>> worker;

    void checkAdmission() const
    {
        if (cancelled())
            throw PortFailure{pr::makeError(pr::ErrorCode::OperationCancelled, "Agent Run cancelled")};
        if (operation)
            throw PortFailure{pr::makeError(pr::ErrorCode::ConfigConflict, "Previous Agent service call still active")};
    }

    // Called only by Wuwe workers. The owner returns as soon as a service admits a
    // request; a separate future represents its actual completion, including callbacks.
    template<typename F> auto onOwner(F fn)
    {
        std::packaged_task<std::invoke_result_t<F>()> call(std::move(fn));
        auto result = call.get_future();
        if (!QMetaObject::invokeMethod(this, [&call] { call(); }, Qt::BlockingQueuedConnection))
            throw PortFailure{pr::makeError(pr::ErrorCode::SchedulerClosed, "Cannot reach Agent owner")};
        return result.get();
    }

    template<typename Submit, typename F> auto invoke(Submit submit, F collect)
    {
        using Value = std::invoke_result_t<F>;
        auto promise = std::make_shared<std::promise<Value>>();
        auto receipt = promise->get_future();
        deliver = [promise, collect = std::move(collect)](const pr::Result<void>& result) {
            try {
                if (!result.hasValue()) throw PortFailure{result.error()};
                promise->set_value(collect());
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        };
        // Allocate the completion bridge before giving a provider a callback
        // into this object. Every admitted call now has a tracked drain path.
        operation.emplace(submit());
        settlePort();
        return receipt;
    }

    void settlePort()
    {
        if (!operation) return;
        const auto settled = operation->tryResult();
        if (!settled) return;
        operation.reset();
        actionId.clear();
        auto notify = std::move(deliver);
        notify(*settled);
    }

    std::vector<engine::Tool> catalog()
    {
        checkAdmission();
        advertised.clear();
        std::vector<engine::Tool> tools;
        if (!offerMaterials || input.materialIds.isEmpty()) return tools;
        const auto loaded = harness.withService([&](HarnessPort& port) {
            for (const auto& tool : port.tools()) {
                if (tool.name != QStringLiteral("read_material") || tool.generation.isEmpty()) continue;
                advertised.append(tool);
                const auto schema = tool.function.value("parameters").toObject();
                tools.push_back({tool.name.toStdString(), tool.generation.toStdString(),
                    tool.function.value("description").toString().toStdString(),
                    QJsonDocument(schema).toJson(QJsonDocument::Compact).toStdString()});
            }
        });
        if (!loaded.hasValue()) throw PortFailure{loaded.error()};
        return tools;
    }

    std::future<engine::ModelReply> generate(int step, const std::string& continuation)
    {
        checkAdmission();
        const auto messages = QJsonDocument::fromJson(QByteArray::fromStdString(continuation));
        if (!messages.isArray())
            throw PortFailure{pr::makeError(pr::ErrorCode::AbiProtocol, "Invalid framework continuation")};
        if (update) update({"agent.model." + QString::number(step), "progress", QStringLiteral("正在调用模型")});
        checkAdmission();
        auto output = std::make_shared<ModelReply>();
        ModelStep request{input.runId, messages.array(), advertised, references, input.cancel};
        return invoke([&] {
            return model.invoke([this, request = std::move(request), output](ModelPort& port) mutable {
                return port.generate(std::move(request), [this](const QString& text) {
                    if (delta && !cancelled()) delta(text);
                }, output);
            });
        }, [output] {
            return engine::ModelReply{output->text.toStdString(),
                QJsonDocument(output->toolCalls).toJson(QJsonDocument::Compact).toStdString()};
        });
    }

    std::future<std::string> execute(const std::string& id, const engine::Tool& tool, const std::string& arguments)
    {
        checkAdmission();
        const auto args = QJsonDocument::fromJson(QByteArray::fromStdString(arguments));
        if (!args.isObject())
            throw PortFailure{pr::makeError(pr::ErrorCode::AbiProtocol, "Invalid tool arguments")};
        actionId = QString::fromStdString(id);
        ToolAction action{input.runId, actionId, QString::fromStdString(tool.name),
                          QString::fromStdString(tool.generation), args.object()};
        auto output = std::make_shared<ToolReply>();
        return invoke([&] {
            return harness.invoke([this, action = std::move(action), output](HarnessPort& port) mutable {
                return port.execute(input, std::move(action), update, output);
            });
        }, [this, output] {
            for (const auto& ref : output->references) {
                if (!input.materialIds.contains(ref))
                    throw PortFailure{pr::makeError(pr::ErrorCode::AbiProtocol, "Tool returned an out-of-scope reference")};
                if (!references.contains(ref)) references.append(ref);
            }
            return output->text.toStdString();
        });
    }

    pr::Result<QString> run(const std::string& prompt)
    {
        using Result = pr::Result<QString>;
        try {
            engine::Hooks hooks;
            hooks.catalog = [this] { return onOwner([this] { return catalog(); }); };
            hooks.model = [this](int step, const std::string& continuation, const std::vector<engine::Tool>&) {
                return onOwner([&] { return generate(step, continuation); }).get();
            };
            hooks.execute = [this](const std::string& action, const engine::Tool& tool, const std::string& args) {
                return onOwner([&] { return execute(action, tool, args); }).get();
            };
            hooks.cancelled = cancelled;
            const auto answer = QString::fromStdString(engine::run(prompt, std::move(hooks)));
            if (answer.trimmed().isEmpty())
                return Result::failure(pr::makeError(pr::ErrorCode::AbiProtocol, "Model returned an empty answer"));
            return Result::success(answer);
        } catch (const PortFailure& failure) {
            return Result::failure(failure.error);
        } catch (const engine::Error& error) {
            return Result::failure(pr::makeError(codeFor(error.code), error.what()));
        } catch (const std::exception& error) {
            return Result::failure(pr::makeError(pr::ErrorCode::CallbackFailed, error.what()));
        } catch (...) {
            return Result::failure(pr::makeError(pr::ErrorCode::CallbackFailed, "Agent callback failed"));
        }
    }
};

Orchestration::Orchestration(pr::ServiceRef<ModelPort> model, pr::ServiceRef<HarnessPort> harness,
                             RunInput input, bool offerMaterials, Delta delta, Update update,
                             std::function<bool()> cancelled)
    : state_(std::make_unique<State>(std::move(model), std::move(harness), std::move(input),
                                    offerMaterials, std::move(delta), std::move(update), std::move(cancelled))) {}

Orchestration::~Orchestration() = default;

void Orchestration::start()
{
    auto* state = state_.get();
    state->worker = std::async(std::launch::async, [state, prompt = state->input.prompt.toStdString()] {
        return state->run(prompt);
    });
}

bool Orchestration::answer(const QString& action, bool allow)
{
    auto& s = *state_;
    if (action.isEmpty() || action != s.actionId || s.cancelled()) return false;
    bool accepted = false;
    const auto call = s.harness.withService([&](HarnessPort& port) { accepted = port.answer(s.input.runId, action, allow); });
    return call.hasValue() && accepted;
}

std::optional<pr::Result<AgentReply>> Orchestration::poll()
{
    auto& s = *state_;
    s.settlePort();
    if (!s.worker.valid() || s.worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return {};
    const auto result = s.worker.get();
    if (!result.hasValue()) return pr::Result<AgentReply>::failure(result.error());
    return pr::Result<AgentReply>::success({result.value(), std::move(s.references)});
}
