#include "user_question_engine.hpp"

#include <wuwe/agent/llm/llm_agent_runner.h>
#include <wuwe/agent/runtime/sqlite_agent_run_store.hpp>
#include <algorithm>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <utility>

namespace loom_ai::question {
namespace {
namespace runtime = wuwe::agent::runtime;
namespace tools = wuwe::agent::tools;
using namespace ports;
using Status = runtime::agent_run_status;
using Resolution = runtime::approval_resolution;
constexpr int maxModelCalls = 16;
constexpr int maxWireBytes = 512 * 1024;
constexpr auto wireLogKey = "loom.user_question.wire_log.v1";
constexpr auto batchDigestKey = "loom.user_question.batch_sha256";
constexpr auto answerDigestKey = "loom.user_question.answer_sha256";

std::string utf8(const QString& value) { return value.toUtf8().toStdString(); }
QString fromUtf8(const std::string& value) { return QString::fromUtf8(value.data(), int(value.size())); }

void checkCancellation(const Cancelled& cancelled)
{
    if (cancelled()) throw Error(Code::Cancelled, "User question Run cancelled");
}

std::string runKey(const UserQuestionScope& scope)
{
    return user_question_detail::hash({QStringLiteral("loom.ai.user-question-run/v1"), scope.historyId,
        scope.conversationId, scope.workspaceId, scope.runId}).toStdString();
}

std::string localCallId(int sequence)
{
    return "question-" + std::to_string(sequence);
}

template<class Fn>
decltype(auto) storage(Fn&& readOrWrite)
{
    try {
        return std::forward<Fn>(readOrWrite)();
    } catch (const Error&) {
        throw;
    } catch (const std::logic_error&) {
        throw Error(Code::Conflict, "User question checkpoint changed");
    } catch (const std::exception&) {
        throw Error(Code::Storage, "User question checkpoint storage failed");
    }
}

std::shared_ptr<runtime::agent_run_runtime> openStore(const QString& path)
{
    return storage([&] {
        if (path.isEmpty()) throw Error(Code::Storage, "User question checkpoint path is empty");
        auto sqlite = std::make_shared<runtime::sqlite_agent_run_store>(std::filesystem::u8path(utf8(path)));
        return std::make_shared<runtime::agent_run_runtime>(std::move(sqlite));
    });
}

const ToolDescription& questionTool()
{
    static const auto function = QJsonDocument::fromJson(R"({
      "name":"ask_user_question",
      "description":"Pause the current turn to ask the user a batch of questions before continuing.",
      "parameters":{"type":"object","required":["questions"],"additionalProperties":false,"properties":{
        "questions":{"type":"array","minItems":1,"maxItems":8,"items":{
          "type":"object","required":["id","question"],"additionalProperties":false,"properties":{
            "id":{"type":"string","maxLength":256,"description":"Stable ID echoed by the answer."},
            "question":{"type":"string","maxLength":2048},
            "header":{"type":"string","maxLength":120},
            "multi_select":{"type":"boolean"},
            "options":{"type":"array","maxItems":16,"items":{
              "type":"object","required":["label"],"additionalProperties":false,"properties":{
                "label":{"type":"string","maxLength":180},"description":{"type":"string","maxLength":600},
                "recommended":{"type":"boolean"}
              }
            }}
          }
        }}
      }}
    })").object();
    static const ToolDescription tool{QString::fromLatin1(userQuestionToolName), QStringLiteral("user-question/v1"), function};
    return tool;
}

bool hasOnly(const QJsonObject& value, std::initializer_list<const char*> keys)
{
    for (auto it = value.constBegin(); it != value.constEnd(); ++it)
        if (std::none_of(keys.begin(), keys.end(), [&](const char* key) { return it.key() == QLatin1String(key); }))
            return false;
    return true;
}

QString textField(const QJsonObject& value, const char* key, bool required = false)
{
    const auto field = value.value(QLatin1String(key));
    if (field.isUndefined() && !required) return {};
    if (!field.isString()) throw Error(Code::Protocol, "Invalid user question text field");
    return field.toString();
}

bool boolField(const QJsonObject& value, const char* key, bool fallback = false)
{
    const auto field = value.value(QLatin1String(key));
    if (field.isUndefined()) return fallback;
    if (!field.isBool()) throw Error(Code::Protocol, "Invalid user question flag");
    return field.toBool();
}

// Decode the typed batch from the original model wire object, including on cold recovery.
UserQuestionBatch decodeBatch(const UserQuestionScope& scope, int sequence, const QJsonObject& wire)
{
    const auto function = wire.value(QStringLiteral("function")).toObject();
    if (wire.value(QStringLiteral("type")) != QStringLiteral("function") ||
        function.value(QStringLiteral("name")) != QString::fromLatin1(userQuestionToolName))
        throw Error(Code::Protocol, "Unexpected user question tool call");
    const auto arguments = textField(function, "arguments", true).toUtf8();
    if (arguments.size() > maxWireBytes || QJsonDocument(wire).toJson(QJsonDocument::Compact).size() > maxWireBytes)
        throw Error(Code::Limit, "User question tool call exceeds the byte limit");
    const auto request = QJsonDocument::fromJson(arguments).object();
    const auto offered = request.value(QStringLiteral("questions")).toArray();
    if (!hasOnly(request, {"questions"}) || offered.isEmpty() || offered.size() > maxUserQuestions)
        throw Error(Code::Protocol, "Invalid user question batch");

    UserQuestionBatch batch{scope, sequence, textField(wire, "id", true), {}};
    for (const auto item : offered) {
        const auto value = item.toObject();
        if (!hasOnly(value, {"id", "question", "header", "multi_select", "options"}))
            throw Error(Code::Protocol, "Unexpected user question field");
        UserQuestion question{textField(value, "id", true), textField(value, "question", true),
            textField(value, "header"), {}, boolField(value, "multi_select")};
        const auto choices = value.value(QStringLiteral("options"));
        if (!choices.isUndefined() && !choices.isArray()) throw Error(Code::Protocol, "Invalid user question options");
        const auto options = choices.toArray();
        if (options.size() > maxUserQuestionOptions) throw Error(Code::Limit, "Too many user question options");
        for (const auto entry : options) {
            const auto option = entry.toObject();
            if (!hasOnly(option, {"label", "description", "recommended"}))
                throw Error(Code::Protocol, "Unexpected user question option field");
            const auto label = textField(option, "label", true);
            question.options.append({QString::number(question.options.size() + 1), label,
                textField(option, "description"), boolField(option, "recommended", label.endsWith(QStringLiteral("(Recommended)")))});
        }
        batch.questions.append(std::move(question));
    }
    if (userQuestionDigest(batch).isEmpty()) throw Error(Code::Protocol, "Invalid typed user question batch");
    return batch;
}

struct AnswerTool {
    std::string id;
    std::string arguments;
    std::string output;
    Cancelled cancelled;

    std::vector<tools::tool_descriptor> descriptors() const
    {
        const auto& function = questionTool().function;
        return {{.name = userQuestionToolName, .description = utf8(function.value(QStringLiteral("description")).toString()),
            .input_schema = nlohmann::json::parse(QJsonDocument(function.value(QStringLiteral("parameters")).toObject())
                .toJson(QJsonDocument::Compact).toStdString())}};
    }

    std::vector<wuwe::llm_tool> tools() const { return {descriptors().front().model_tool()}; }

    wuwe::llm_tool_result invoke(const tools::tool_invocation& invocation) const
    {
        if (cancelled() || output.empty() || invocation.name != userQuestionToolName ||
            invocation.call_id != id || invocation.arguments_json != arguments)
            return {.error_code = std::make_error_code(std::errc::operation_canceled)};
        return {.content = output};
    }
};

std::string wireArguments(const QJsonObject& wire)
{
    return utf8(wire.value(QStringLiteral("function")).toObject().value(QStringLiteral("arguments")).toString());
}

class ModelBridge final : public wuwe::llm_client {
public:
    ModelBridge(UserQuestionScope scope, Generate generate, Cancelled cancelled, QJsonArray wire, std::string answer)
        : scope_(std::move(scope)), generate_(std::move(generate)), cancelled_(std::move(cancelled)),
          wire_(std::move(wire)), sequence_(wire_.size()), answer_(std::move(answer)) {}

    wuwe::llm_response complete(const wuwe::llm_request& request) override
    {
        try {
            checkCancellation(cancelled_);
            if (++modelCalls_ + sequence_ > maxModelCalls) throw Error(Code::Limit, "User question model-call limit reached");
            ModelStep step{.runId = scope_.runId, .continuation = continuation(request)};
            if (modelCalls_ + sequence_ < maxModelCalls) step.tools = {questionTool()};
            const bool offered = !step.tools.isEmpty();
            const auto reply = generate_(std::move(step));
            checkCancellation(cancelled_);
            wuwe::llm_response response{.content = utf8(reply.text)};
            if (reply.toolCalls.isEmpty()) {
                if (reply.text.trimmed().isEmpty()) throw Error(Code::Protocol, "User question run returned no answer");
                return response;
            }
            if (!offered) throw Error(Code::Limit, "User question model-call limit reached");
            if (reply.toolCalls.size() != 1) throw Error(Code::Protocol, "Expected one outstanding user question tool call");
            const auto call = reply.toolCalls.first().toObject();
            const auto draft = decodeBatch(scope_, wire_.size() + 1, call);
            for (const auto previous : wire_)
                if (previous.toObject().value(QStringLiteral("id")) == draft.modelCallId)
                    throw Error(Code::Protocol, "Model reused a user question tool call ID");
            wire_.append(call);
            response.tool_calls.push_back({localCallId(draft.sequence), userQuestionToolName, wireArguments(call)});
            return response;
        } catch (...) {
            // Finalize Wuwe's native state before reporting the original SDK or engine failure.
            failure_ = std::current_exception();
            return {.error_code = wuwe::agent::make_error_code(cancelled_() ? wuwe::agent::llm_error_code::cancelled :
                wuwe::agent::llm_error_code::invalid_response)};
        }
    }

    wuwe::llm_tool_authorization authorize(const tools::tool_invocation& invocation) const
    {
        if (cancelled_() || wire_.isEmpty() || invocation.name != userQuestionToolName ||
            invocation.call_id != localCallId(wire_.size()) || invocation.arguments_json != wireArguments(wire_.last().toObject()))
            return {.kind = wuwe::llm_tool_authorization_kind::deny};
        const auto draft = decodeBatch(scope_, wire_.size(), wire_.last().toObject());
        return {.kind = wuwe::llm_tool_authorization_kind::suspend, .reason = "Awaiting a user question reply",
            .metadata = {{wireLogKey, QJsonDocument(wire_).toJson(QJsonDocument::Compact).toStdString()},
                {batchDigestKey, userQuestionDigest(draft).toStdString()}}};
    }

    UserQuestionResult result(const wuwe::llm_response& response) const
    {
        if (failure_) std::rethrow_exception(failure_);
        checkCancellation(cancelled_);
        if (response.error_code == wuwe::agent::llm_error_code::run_state_conflict)
            throw Error(Code::Conflict, "User question checkpoint changed");
        if (response.error_code == wuwe::agent::llm_error_code::approval_required && !wire_.isEmpty())
            return decodeBatch(scope_, wire_.size(), wire_.last().toObject());
        if (!response) throw Error(Code::Protocol, "Wuwe rejected the user question Run");
        return fromUtf8(response.content);
    }

private:
    QJsonArray continuation(const wuwe::llm_request& request) const
    {
        if (request.messages.size() != 1 + std::size_t(wire_.size()) * 2 || request.messages.front().role != "user")
            throw Error(Code::Protocol, "Unexpected user question continuation");
        QJsonArray result;
        for (int i = 0; i < wire_.size(); ++i) {
            const auto& assistant = request.messages.at(1 + i * 2);
            const auto& tool = request.messages.at(2 + i * 2);
            const auto call = wire_.at(i).toObject();
            const auto id = localCallId(i + 1);
            if (assistant.role != "assistant" || assistant.tool_calls.size() != 1 ||
                assistant.tool_calls.front().id != id || assistant.tool_calls.front().name != userQuestionToolName ||
                assistant.tool_calls.front().arguments_json != wireArguments(call) ||
                tool.role != "tool" || tool.tool_call_id != id || tool.content.empty() ||
                (i + 1 == sequence_ && tool.content != answer_))
                throw Error(Code::Protocol, "User question continuation does not match the accepted calls and replies");
            result.append(QJsonObject{{"role", "assistant"}, {"content", fromUtf8(assistant.content)},
                {"tool_calls", QJsonArray{call}}});
            result.append(QJsonObject{{"role", "tool"}, {"content", fromUtf8(tool.content)},
                {"tool_call_id", call.value(QStringLiteral("id"))}});
        }
        return result;
    }

    UserQuestionScope scope_;
    Generate generate_;
    Cancelled cancelled_;
    QJsonArray wire_;
    int sequence_;
    std::string answer_;
    int modelCalls_ = 0;
    std::exception_ptr failure_;
};

wuwe::llm_agent_run_options options(const std::shared_ptr<runtime::agent_run_runtime>& store,
    const UserQuestionScope& scope, const std::string& key, const Cancelled& cancelled, const ModelBridge& model)
{
    wuwe::llm_agent_run_options result;
    result.runtime = store;
    result.context.run_id = key;
    result.context.application_id = applicationId;
    result.context.conversation_id = utf8(scope.conversationId);
    result.context.workspace_id = utf8(scope.workspaceId);
    result.max_in_flight_tool_invocations = 1;
    result.tool_output_projection = wuwe::agent::llm::tool_output_projection_policy{maxWireBytes, maxWireBytes};
    result.callbacks.on_model_start = [&cancelled](const wuwe::llm_request&) { return !cancelled(); };
    result.callbacks.authorize_tool_call = [&model](const tools::tool_invocation& call) { return model.authorize(call); };
    result.callbacks.prepare_tool_result = [&cancelled](const wuwe::llm_tool_call&, wuwe::llm_tool_result reply) {
        if (cancelled() || !reply.succeeded()) return std::optional<wuwe::llm_tool_result>{};
        return std::optional<wuwe::llm_tool_result>(std::move(reply));
    };
    return result;
}

bool digestMatches(const runtime::agent_run_suspension& suspension, const char* name, const QByteArray& digest)
{
    const auto found = suspension.metadata.find(name);
    return found != suspension.metadata.end() && found->second == digest.toStdString();
}

QJsonArray pendingWires(const runtime::agent_run_record& record, const UserQuestionBatch& batch, const QByteArray& digest)
{
    if (record.status != Status::waiting_for_approval || !record.suspension ||
        record.context.conversation_id != utf8(batch.scope.conversationId) ||
        record.context.workspace_id != utf8(batch.scope.workspaceId) ||
        record.suspension->tool_name != userQuestionToolName || record.suspension->tool_call_id != localCallId(batch.sequence) ||
        !digestMatches(*record.suspension, batchDigestKey, digest))
        throw Error(Code::Conflict, "User question batch does not match the pending checkpoint");
    const auto found = record.suspension->metadata.find(wireLogKey);
    if (found == record.suspension->metadata.end() || found->second.size() > maxWireBytes * maxModelCalls)
        throw Error(Code::Storage, "User question model calls are missing from the checkpoint");
    const auto wire = QJsonDocument::fromJson(QByteArray::fromStdString(found->second)).array();
    if (wire.size() != batch.sequence ||
        userQuestionDigest(decodeBatch(batch.scope, batch.sequence, wire.last().toObject())) != digest)
        throw Error(Code::Storage, "User question model calls do not match the saved batch");
    return wire;
}

} // namespace

UserQuestionResult start(const QString& dbPath, const UserQuestionInput& input, Generate generate, Cancelled cancelled)
{
    if (!validUserQuestionScope(input.scope) || input.prompt.trimmed().isEmpty() ||
        fromUtf8(utf8(input.prompt)) != input.prompt) throw Error(Code::Protocol, "Invalid user question input");
    checkCancellation(cancelled);
    const auto key = runKey(input.scope);
    const auto store = openStore(dbPath);
    if (storage([&] { return store->get(key); })) throw Error(Code::Conflict, "User question Run already exists");
    ModelBridge model(input.scope, std::move(generate), cancelled, {}, {});
    auto localTool = std::make_shared<AnswerTool>(AnswerTool{{}, {}, {}, cancelled});
    wuwe::llm_agent_runner runner(model, localTool, maxModelCalls - 1);
    wuwe::llm_request request;
    request.messages.push_back({.role = "user", .content = utf8(input.prompt)});
    const auto response = storage([&] { return runner.complete(std::move(request), options(store, input.scope, key, cancelled, model)); });
    return model.result(response);
}

UserQuestionResult resume(const QString& dbPath, const UserQuestionBatch& batch,
    const UserQuestionSubmission& submission, Generate generate, Cancelled cancelled)
{
    const auto digest = userQuestionDigest(batch);
    const auto answerDigest = userQuestionSubmissionDigest(batch, submission);
    const auto reply = userQuestionToolReply(batch, submission);
    if (digest.isEmpty() || answerDigest.isEmpty() || reply.isEmpty() || batch.sequence >= maxModelCalls)
        throw Error(Code::Protocol, "Invalid user question submission");
    checkCancellation(cancelled);
    const auto key = runKey(batch.scope);
    const auto store = openStore(dbPath);
    const auto record = storage([&] { return store->get(key); });
    if (!record) throw Error(Code::Conflict, "User question checkpoint not found");
    auto wire = pendingWires(*record, batch, digest);
    const auto& suspension = *record->suspension;
    auto revision = record->revision;
    checkCancellation(cancelled);
    if (suspension.resolution == Resolution::pending) {
        const auto approved = storage([&] {
            return store->resolve_approval(key, revision, suspension.continuation_token, Resolution::approved,
                "User question reply accepted", {{answerDigestKey, answerDigest.toStdString()}});
        });
        if (!approved) throw Error(Code::Conflict, "User question checkpoint changed before accepting the reply");
        revision = approved.revision;
    } else if (suspension.resolution != Resolution::approved || !digestMatches(suspension, answerDigestKey, answerDigest)) {
        throw Error(Code::Conflict, "User question reply differs from the accepted submission");
    }
    // Wuwe may reclaim a running continuation. This path only admits still-waiting checkpoints; once a
    // continuation is claimed, its model dispatch is uncertain until a new checkpoint or result is saved.
    checkCancellation(cancelled);
    const auto answer = QJsonDocument(reply).toJson(QJsonDocument::Compact).toStdString();
    auto localTool = std::make_shared<AnswerTool>(AnswerTool{localCallId(batch.sequence),
        wireArguments(wire.last().toObject()), answer, cancelled});
    ModelBridge model(batch.scope, std::move(generate), cancelled, std::move(wire), answer);
    wuwe::llm_agent_runner runner(model, localTool, maxModelCalls - 1);
    auto workers = std::make_shared<runtime::thread_pool_executor>(
        runtime::thread_pool_options{.threads = 1, .queue_capacity = 1});
    auto scheduler = std::make_shared<runtime::timer_scheduler>(workers);
    // Drain the tool execution domains on the Run worker before the plugin can unload.
    struct Drain {
        runtime::timer_scheduler& scheduler;
        runtime::thread_pool_executor& workers;
        ~Drain() { scheduler.shutdown(); workers.shutdown(); }
    } drain{*scheduler, *workers};
    auto runOptions = options(store, batch.scope, key, cancelled, model);
    runOptions.tool_executor = workers;
    runOptions.scheduler = scheduler;
    const auto response = storage([&] {
        return runner.resume(key, revision, suspension.continuation_token, std::move(runOptions));
    });
    return model.result(response);
}

void cancel(const QString& dbPath, const UserQuestionBatch& batch, Cancelled cancelled)
{
    const auto digest = userQuestionDigest(batch);
    if (digest.isEmpty() || batch.sequence >= maxModelCalls) throw Error(Code::Protocol, "Invalid user question cancellation");
    checkCancellation(cancelled);
    const auto key = runKey(batch.scope);
    const auto store = openStore(dbPath);
    const auto record = storage([&] { return store->get(key); });
    if (!record) throw Error(Code::Conflict, "User question checkpoint not found");
    const auto sha = digest.toStdString();
    const auto cancelledBatch = [&](const runtime::agent_run_record& candidate) {
        return candidate.status == Status::cancelled && candidate.result.is_object() &&
            candidate.result.value(batchDigestKey, std::string{}) == sha;
    };
    if (cancelledBatch(*record)) return;
    pendingWires(*record, batch, digest);
    checkCancellation(cancelled);
    const auto retired = storage([&] {
        return store->finish(key, record->revision, Status::cancelled, {{batchDigestKey, sha}}, "User question cancelled");
    });
    if (retired) return;
    const auto current = storage([&] { return store->get(key); });
    if (!current || !cancelledBatch(*current)) throw Error(Code::Conflict, "User question checkpoint changed before cancellation");
}

} // namespace loom_ai::question
