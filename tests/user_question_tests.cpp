#include "service.hpp"

#include <loom_ai/user_question.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QThread>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__func__) + ':' + std::to_string(__LINE__) + ": " #condition); } while (false)

template<class Predicate>
void waitFor(Predicate ready)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!ready() && elapsed.elapsed() < 7000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    CHECK(ready());
}

void succeeded(const Task& task)
{
    waitFor([&] { return task.isReady(); });
    const auto result = task.tryResult();
    if (!result->hasValue()) throw std::runtime_error(result->error().message);
}

void rejected(const Task& task)
{
    waitFor([&] { return task.isReady(); });
    CHECK(!task.tryResult()->hasValue());
}

UserQuestionScope scopeFor(const QString& run)
{
    return {"history-first", "conversation-first", "workspace-first", run};
}

const QString originalPrompt = QStringLiteral("Configure a report from the user's preferences.");
const QString markdown = QStringLiteral("Markdown 格式");
const QString summary = QStringLiteral("摘要");
const QString detail = QStringLiteral("详细内容");
const QString extra = QStringLiteral("Also include an appendix.");
const QString custom = QStringLiteral("请保留中文原文。\nAdd page numbers.");
constexpr int interruptedAtGateway = 81;

QJsonObject toolCall(const QString& id, const QString& name, const QByteArray& arguments)
{
    return {{"id", id}, {"type", "function"},
            {"function", QJsonObject{{"name", name}, {"arguments", QString::fromUtf8(arguments)}}}};
}

QJsonObject firstCall()
{
    const auto choice = [](const QString& label, const QString& description = {}) {
        QJsonObject option{{"label", label}};
        if (!description.isEmpty()) option.insert("description", description);
        return option;
    };
    const QJsonArray questions{
        QJsonObject{{"id", "format"}, {"question", "Report format?"}, {"header", "Format"},
                    {"options", QJsonArray{choice(markdown, "Uses headings"), choice("Plain text")}}},
        QJsonObject{{"id", "sections"}, {"question", "Which sections?"}, {"multi_select", true},
                    {"options", QJsonArray{choice(summary), choice(detail)}}},
        QJsonObject{{"id", "notes"}, {"question", "Any final notes?"}},
        QJsonObject{{"id", "optional"}, {"question", "Optional preference?"}}
    };
    return toolCall("call_ExactProvider_01", userQuestionToolName,
                    QJsonDocument(QJsonObject{{"questions", questions}}).toJson(QJsonDocument::Compact));
}

QJsonObject followupCall()
{
    return toolCall("call_ExactProvider_02", userQuestionToolName,
                    R"({"questions":[{"id":"title","question":"What is the title?"}]})");
}

QJsonObject expectedFirstReply()
{
    return {{"answers", QJsonArray{
        QJsonObject{{"id", "format"}, {"selected", QJsonArray{markdown}}},
        QJsonObject{{"id", "sections"}, {"selected", QJsonArray{summary, detail}}, {"custom", extra}},
        QJsonObject{{"id", "notes"}, {"selected", QJsonArray{}}, {"custom", custom}},
        QJsonObject{{"id", "optional"}, {"selected", QJsonArray{}}}
    }}};
}

QJsonArray exchange(const QJsonObject& call, const QJsonObject& receipt)
{
    const auto raw = QJsonDocument(receipt).toJson(QJsonDocument::Compact);
    return {QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", QJsonArray{call}}},
            QJsonObject{{"role", "tool"}, {"tool_call_id", call.value("id")}, {"content", QString::fromUtf8(raw)}}};
}

// The session gateway is a fake, but every operation below goes through the actual activated Agent.
class Gateway final : public UserQuestionModelPort {
public:
    Task generate(UserQuestionScope scope, ModelStep step, Delta,
                  std::shared_ptr<ModelReply> output) override
    {
        CHECK(QThread::currentThread() == QCoreApplication::instance()->thread());
        CHECK(sameUserQuestionScope(scope, expectedScope));
        CHECK(step.runId == scope.runId && step.referencedMaterials.isEmpty());
        CHECK(step.tools.size() <= 1);
        if (!step.tools.isEmpty()) {
            const auto& tool = step.tools.front();
            CHECK(tool.name == QString::fromLatin1(userQuestionToolName) && !tool.generation.isEmpty());
            CHECK(tool.function.value("name") == tool.name);
            const auto schema = tool.function.value("parameters").toObject();
            CHECK(schema.value("properties").toObject().contains("questions"));
        }
        if (step.continuation.isEmpty()) CHECK(step.tools.size() == 1);
        steps.append(step);
        // Simulate process loss after the continuation is already admitted to the model.
        if (crashAfterAdmission) {
            CHECK(!step.continuation.isEmpty());
            std::_Exit(interruptedAtGateway);
        }
        *output = next;
        latest = std::move(output);
        return held ? completion.task() : pr::completedTask();
    }

    void setReply(const UserQuestionScope& scope, ModelReply reply)
    {
        expectedScope = scope;
        next = std::move(reply);
    }

    void hold()
    {
        held = true;
        completion = pr::Promise<void>{};
    }

    void settle()
    {
        CHECK(held);
        held = false;
        completion.resolve();
    }

    QVector<ModelStep> steps;
    std::shared_ptr<ModelReply> latest;
    bool crashAfterAdmission = false;

private:
    UserQuestionScope expectedScope;
    ModelReply next;
    pr::Promise<void> completion;
    bool held = false;
};

template<class Exercise>
void withAgent(const QString& journal, Exercise exercise)
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    const auto runtime = kernel.registerPlugin("user-question-test", activateAgent).value();
    const auto config = QJsonDocument(QJsonObject{{"questionJournalDir", journal}}).toJson(QJsonDocument::Compact);
    auto instance = kernel.mount(runtime, config.toStdString()).value();
    succeeded(instance.ready());
    auto services = kernel.services();
    CHECK(!services.template find<UserQuestionPort>({userQuestionKey}).hasValue());
    exercise(services);
    auto closed = kernel.close();
    waitFor([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->hasValue() && closed.tryResult()->value().quiescent);
    CHECK(scheduler->close().hasValue());
}

template<class Services>
auto publish(Services& services, const std::shared_ptr<Gateway>& gateway)
{
    auto provider = services.template stage<UserQuestionModelPort>({userQuestionModelKey}, gateway).value();
    CHECK(provider.publish().hasValue());
    waitFor([&] { return services.template find<UserQuestionPort>({userQuestionKey}).hasValue(); });
    CHECK(!services.template find<AgentPort>({agentKey}).hasValue());
    CHECK(!services.template find<HarnessPort>({harnessKey}).hasValue());
    return provider;
}

template<class Provider>
void withdraw(Provider& provider)
{
    CHECK(provider.retire().hasValue());
    succeeded(provider.whenUnused());
    CHECK(provider.release().hasValue());
}

template<class Services>
pr::ServiceRef<UserQuestionPort> questionPort(Services& services)
{
    return services.template find<UserQuestionPort>({userQuestionKey}).value();
}

Task start(const pr::ServiceRef<UserQuestionPort>& service, UserQuestionScope scope,
           const std::shared_ptr<UserQuestionResult>& output, pr::CancellationToken token = {})
{
    return service.invoke([scope = std::move(scope), output, token](UserQuestionPort& port) {
        return port.start({scope, originalPrompt}, token, output);
    });
}

Task resume(const pr::ServiceRef<UserQuestionPort>& service, const UserQuestionBatch& batch,
            const UserQuestionSubmission& submission, const std::shared_ptr<UserQuestionResult>& output)
{
    return service.invoke([batch, submission, output](UserQuestionPort& port) {
        return port.resume(batch, submission, {}, output);
    });
}

Task cancel(const pr::ServiceRef<UserQuestionPort>& service, const UserQuestionBatch& batch)
{
    return service.invoke([batch](UserQuestionPort& port) { return port.cancel(batch, {}); });
}

UserQuestionBatch seed(const pr::ServiceRef<UserQuestionPort>& port, Gateway& model, const UserQuestionScope& scope)
{
    const auto call = firstCall();
    const auto priorCount = model.steps.size();
    auto output = std::make_shared<UserQuestionResult>();
    model.setReply(scope, {{}, {call}});
    succeeded(start(port, scope, output));
    CHECK(model.steps.size() == priorCount + 1 && model.steps.back().continuation.isEmpty());
    const auto batch = std::get<UserQuestionBatch>(*output);
    CHECK(sameUserQuestionScope(scope, batch.scope));
    CHECK(batch.sequence == 1 && batch.modelCallId == call.value("id").toString());
    CHECK(!userQuestionDigest(batch).isEmpty() && batch.questions.size() == 4);
    CHECK(batch.questions[0].id == "format" && batch.questions[0].header == "Format" && !batch.questions[0].multiSelect);
    CHECK(batch.questions[0].options.size() == 2 && batch.questions[0].options[0].label == markdown);
    CHECK(batch.questions[0].options[0].description == "Uses headings");
    CHECK(batch.questions[1].id == "sections" && batch.questions[1].multiSelect && batch.questions[1].options.size() == 2);
    CHECK(batch.questions[1].options[0].label == summary && batch.questions[1].options[1].label == detail);
    CHECK(batch.questions[2].options.isEmpty() && batch.questions[3].options.isEmpty());
    return batch;
}

UserQuestionSubmission firstAnswer(const UserQuestionBatch& batch)
{
    return {userQuestionDigest(batch), {
        {"format", {batch.questions[0].options[0].id}, {}, false},
        {"sections", {batch.questions[1].options[0].id, batch.questions[1].options[1].id}, extra, false},
        {"notes", {}, custom, false},
        {"optional", {}, {}, true}
    }};
}

void checkContinuation(const ModelStep& step, const QJsonArray& expected)
{
    CHECK(step.continuation.size() == expected.size());
    for (int i = 0; i < expected.size(); i += 2) {
        const auto assistant = step.continuation.at(i).toObject();
        const auto expectedAssistant = expected.at(i).toObject();
        CHECK(assistant.value("role") == "assistant" && assistant.value("tool_calls") == expectedAssistant.value("tool_calls"));
        const auto reply = step.continuation.at(i + 1).toObject();
        const auto expectedReply = expected.at(i + 1).toObject();
        CHECK(reply.value("role") == "tool" && reply.value("tool_call_id") == expectedReply.value("tool_call_id"));
        CHECK(QJsonDocument::fromJson(reply.value("content").toString().toUtf8()).object() ==
              QJsonDocument::fromJson(expectedReply.value("content").toString().toUtf8()).object());
    }
}

void protocol(const QString& journal)
{
    withAgent(journal, [&](auto& services) {
        auto model = std::make_shared<Gateway>();
        auto provider = publish(services, model);
        const auto port = questionPort(services);
        auto output = std::make_shared<UserQuestionResult>(QStringLiteral("untouched"));
        rejected(start(port, scopeFor("missing-output"), {}));
        rejected(start(port, scopeFor(""), output));
        CHECK(model->steps.isEmpty());

        const auto direct = scopeFor("direct");
        model->setReply(direct, {"Here is the report.", {}});
        succeeded(start(port, direct, output));
        CHECK(std::get<QString>(*output) == "Here is the report.");
        rejected(start(port, direct, output));

        const auto foreignTool = scopeFor("other-tool");
        model->setReply(foreignTool, {{}, {toolCall("unexpected_call", "another_tool", "{}")}});
        rejected(start(port, foreignTool, output));
        CHECK(std::get<QString>(*output) == "Here is the report.");

        const auto multiple = scopeFor("multiple-calls");
        model->setReply(multiple, {{}, {firstCall(), followupCall()}});
        rejected(start(port, multiple, output));

        const auto malformed = scopeFor("malformed-question");
        model->setReply(malformed, {{}, {toolCall("missing_questions", userQuestionToolName, "{}")}});
        rejected(start(port, malformed, output));

        pr::CancellationSource cancelled;
        cancelled.requestCancel();
        rejected(start(port, scopeFor("cancelled-before-admission"), output, cancelled.token()));
        CHECK(model->steps.size() == 4 && std::get<QString>(*output) == "Here is the report.");

        const auto repeatedCall = scopeFor("repeated-provider-call");
        const auto draft = seed(port, *model, repeatedCall);
        model->setReply(repeatedCall, {{}, {firstCall()}});
        const auto answer = firstAnswer(draft);
        const auto invalidContinuation = resume(port, draft, answer, output);
        rejected(invalidContinuation);
        CHECK(invalidContinuation.tryResult()->error().code == pr::ErrorCode::AbiProtocol);
        rejected(resume(port, draft, answer, output));
        CHECK(model->steps.size() == 6 && std::get<QString>(*output) == "Here is the report.");

        withdraw(provider);
    });
}

void recovery(const QString& journal)
{
    const auto run = scopeFor("cold-chain");
    const auto cancelRun = scopeFor("cancel-after-restart");
    UserQuestionBatch first, next, toCancel;

    withAgent(journal, [&](auto& services) {
        auto model = std::make_shared<Gateway>();
        auto provider = publish(services, model);
        const auto port = questionPort(services);
        first = seed(port, *model, run);
        toCancel = seed(port, *model, cancelRun);
        CHECK(model->steps.size() == 2);
        withdraw(provider);
    });

    withAgent(journal, [&](auto& services) {
        auto model = std::make_shared<Gateway>();
        auto provider = publish(services, model);
        const auto port = questionPort(services);
        auto output = std::make_shared<UserQuestionResult>(QStringLiteral("untouched"));
        CHECK(model->steps.isEmpty());
        rejected(start(port, run, output));
        const auto answer = firstAnswer(first);
        CHECK(userQuestionToolReply(first, answer) == expectedFirstReply());
        for (const auto field : {&UserQuestionScope::historyId, &UserQuestionScope::conversationId,
                                 &UserQuestionScope::workspaceId, &UserQuestionScope::runId}) {
            auto foreign = first;
            foreign.scope.*field += "-foreign";
            // Recompute the public digest to prove the persisted scope is checked by the provider.
            rejected(resume(port, foreign, firstAnswer(foreign), output));
        }
        auto changed = first;
        changed.questions[0].prompt += " (different question)";
        rejected(resume(port, changed, firstAnswer(changed), output));
        auto differentCall = first;
        differentCall.modelCallId += "-other";
        rejected(resume(port, differentCall, firstAnswer(differentCall), output));
        auto invalidChoice = answer;
        invalidChoice.answers[0].optionIds = QStringList{"not-offered"};
        rejected(resume(port, first, invalidChoice, output));
        auto staleDigest = answer;
        staleDigest.batchSha256 = QByteArray(64, '0');
        rejected(resume(port, first, staleDigest, output));
        CHECK(model->steps.isEmpty() && std::get<QString>(*output) == "untouched");

        model->setReply(run, {{}, {followupCall()}});
        model->hold();
        const auto advancing = resume(port, first, answer, output);
        waitFor([&] { return model->steps.size() == 1; });
        rejected(resume(port, first, answer, output));
        CHECK(!advancing.isReady() && std::get<QString>(*output) == "untouched");
        model->settle();
        succeeded(advancing);
        CHECK(model->steps.size() == 1);
        checkContinuation(model->steps.front(), exchange(firstCall(), expectedFirstReply()));
        next = std::get<UserQuestionBatch>(*output);
        CHECK(next.sequence == first.sequence + 1 && next.modelCallId == "call_ExactProvider_02");
        CHECK(sameUserQuestionScope(first.scope, next.scope) && next.questions.size() == 1 && next.questions[0].id == "title");
        rejected(resume(port, first, answer, output));
        rejected(cancel(port, first));
        CHECK(model->steps.size() == 1 && userQuestionDigest(std::get<UserQuestionBatch>(*output)) == userQuestionDigest(next));
        withdraw(provider);
    });

    withAgent(journal, [&](auto& services) {
        auto model = std::make_shared<Gateway>();
        auto provider = publish(services, model);
        const auto port = questionPort(services);
        auto output = std::make_shared<UserQuestionResult>();
        const UserQuestionSubmission answer{userQuestionDigest(next), {{"title", {}, "Quarterly report", false}}};
        model->setReply(run, {"The report is ready.", {}});
        succeeded(resume(port, next, answer, output));
        CHECK(std::get<QString>(*output) == "The report is ready." && model->steps.size() == 1);
        auto history = exchange(firstCall(), expectedFirstReply());
        const auto last = exchange(followupCall(), {{"answers", QJsonArray{
            QJsonObject{{"id", "title"}, {"selected", QJsonArray{}}, {"custom", "Quarterly report"}}
        }}});
        for (const auto value : last) history.append(value);
        checkContinuation(model->steps.front(), history);
        rejected(resume(port, next, answer, output));
        CHECK(std::get<QString>(*output) == "The report is ready.");

        auto wrong = toCancel;
        wrong.scope.workspaceId += "-foreign";
        rejected(cancel(port, wrong));
        succeeded(cancel(port, toCancel));
        succeeded(cancel(port, toCancel));
        rejected(resume(port, toCancel, firstAnswer(toCancel), output));
        CHECK(model->steps.size() == 1);
        withdraw(provider);
    });

    withAgent(journal, [&](auto& services) {
        auto model = std::make_shared<Gateway>();
        auto provider = publish(services, model);
        const auto port = questionPort(services);
        succeeded(cancel(port, toCancel));
        auto output = std::make_shared<UserQuestionResult>();
        rejected(resume(port, toCancel, firstAnswer(toCancel), output));
        CHECK(model->steps.isEmpty());
        withdraw(provider);
    });
}

void retirement(const QString& journal)
{
    withAgent(journal, [&](auto& services) {
        auto model = std::make_shared<Gateway>();
        auto provider = publish(services, model);
        auto oldPort = questionPort(services);
        const auto draft = seed(oldPort, *model, scopeFor("survives-provider-retirement"));

        const auto inFlight = scopeFor("retired-before-reply");
        model->setReply(inFlight, {{}, {firstCall()}});
        model->hold();
        auto output = std::make_shared<UserQuestionResult>(QStringLiteral("untouched"));
        auto pending = start(oldPort, inFlight, output);
        waitFor([&] { return model->steps.size() == 2; });
        CHECK(provider.retire().hasValue());
        waitFor([&] { return model->steps.last().cancel.isCancellationRequested(); });
        CHECK(!pending.isReady() && !provider.whenUnused().isReady());
        model->settle();
        rejected(pending);
        CHECK(std::get<QString>(*output) == "untouched");
        waitFor([&] { return !services.template find<UserQuestionPort>({userQuestionKey}).hasValue(); });
        succeeded(provider.whenUnused());
        CHECK(provider.release().hasValue());

        auto replacement = std::make_shared<Gateway>();
        auto rebound = publish(services, replacement);
        const auto port = questionPort(services);
        replacement->setReply(draft.scope, {"Recovered with the new provider.", {}});
        const auto answer = firstAnswer(draft);
        rejected(resume(oldPort, draft, answer, output));
        CHECK(replacement->steps.isEmpty());
        succeeded(resume(port, draft, answer, output));
        CHECK(replacement->steps.size() == 1 && std::get<QString>(*output) == "Recovered with the new provider.");
        checkContinuation(replacement->steps.front(), exchange(firstCall(), expectedFirstReply()));
        withdraw(rebound);
    });
}

void saveBatch(const QString& path, const UserQuestionBatch& batch)
{
    QSaveFile file(path);
    CHECK(file.open(QIODevice::WriteOnly));
    QDataStream stream(&file);
    stream.setVersion(QDataStream::Qt_5_15);
    stream << batch.scope.historyId << batch.scope.conversationId << batch.scope.workspaceId << batch.scope.runId
           << qint32(batch.sequence) << batch.modelCallId << qint32(batch.questions.size());
    for (const auto& question : batch.questions) {
        stream << question.id << question.prompt << question.header << question.multiSelect << qint32(question.options.size());
        for (const auto& option : question.options)
            stream << option.id << option.label << option.description << option.recommended;
    }
    stream << userQuestionDigest(batch);
    CHECK(stream.status() == QDataStream::Ok && file.commit());
}

UserQuestionBatch loadBatch(const QString& path)
{
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    QDataStream stream(&file);
    stream.setVersion(QDataStream::Qt_5_15);
    UserQuestionBatch batch;
    qint32 sequence = 0, size = 0;
    stream >> batch.scope.historyId >> batch.scope.conversationId >> batch.scope.workspaceId >> batch.scope.runId
           >> sequence >> batch.modelCallId >> size;
    batch.sequence = sequence;
    CHECK(size > 0 && size <= maxUserQuestions);
    for (int i = 0; i < size; ++i) {
        qint32 optionCount = 0;
        UserQuestion question;
        stream >> question.id >> question.prompt >> question.header >> question.multiSelect >> optionCount;
        CHECK(optionCount >= 0 && optionCount <= maxUserQuestionOptions);
        for (int j = 0; j < optionCount; ++j) {
            UserQuestionOption option;
            stream >> option.id >> option.label >> option.description >> option.recommended;
            question.options.append(std::move(option));
        }
        batch.questions.append(std::move(question));
    }
    QByteArray suppliedDigest;
    stream >> suppliedDigest;
    CHECK(stream.status() == QDataStream::Ok && !suppliedDigest.isEmpty() && suppliedDigest == userQuestionDigest(batch));
    return batch;
}

void crashOnAdmittedReply(const QString& directory)
{
    const auto journal = QDir(directory).filePath("agent-journal");
    withAgent(journal, [&](auto& services) {
        auto model = std::make_shared<Gateway>();
        auto provider = publish(services, model);
        const auto port = questionPort(services);
        const auto draft = seed(port, *model, scopeFor("uncertain-continuation"));
        saveBatch(QDir(directory).filePath("submitted-batch.dat"), draft);
        model->setReply(draft.scope, {"Uncertain verdict", {}});
        model->crashAfterAdmission = true;
        auto output = std::make_shared<UserQuestionResult>();
        succeeded(resume(port, draft, firstAnswer(draft), output));
        throw std::runtime_error("The process was expected to exit from the resumed model request");
    });
}

void interruptedDispatch(const QString& directory)
{
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), {"crash-on-admitted-reply", directory});
    CHECK(child.waitForStarted(5000));
    CHECK(child.waitForFinished(15000));
    if (child.exitStatus() != QProcess::NormalExit || child.exitCode() != interruptedAtGateway)
        throw std::runtime_error("Unexpected child outcome: " + child.readAllStandardError().toStdString());

    const auto draft = loadBatch(QDir(directory).filePath("submitted-batch.dat"));
    const auto journal = QDir(directory).filePath("agent-journal");
    withAgent(journal, [&](auto& services) {
        auto model = std::make_shared<Gateway>();
        auto provider = publish(services, model);
        const auto port = questionPort(services);
        model->setReply(draft.scope, {"Must not repeat an uncertain request", {}});
        auto output = std::make_shared<UserQuestionResult>(QStringLiteral("untouched"));
        rejected(resume(port, draft, firstAnswer(draft), output));
        rejected(start(port, draft.scope, output));
        CHECK(model->steps.isEmpty() && std::get<QString>(*output) == "untouched");
        withdraw(provider);
    });
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        const auto mode = app.arguments().value(1);
        if (mode == "crash-on-admitted-reply") {
            CHECK(app.arguments().size() == 3);
            crashOnAdmittedReply(app.arguments().at(2));
            return 1;
        }
        QTemporaryDir journal;
        CHECK(journal.isValid());
        if (mode == "protocol") protocol(journal.path());
        else if (mode == "recovery") recovery(journal.path());
        else if (mode == "retirement") retirement(journal.path());
        else if (mode == "interrupted-dispatch") interruptedDispatch(journal.path());
        else throw std::runtime_error("Expected protocol, recovery, retirement or interrupted-dispatch");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
