/**
 * @file skills_tests.cpp
 * @brief 验证技能包目录隔离、服务生命周期与路由。
 */
#include "service.hpp"
#include "skills_catalog.hpp"
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/preset_policies.hpp>
#include <loom_ai/skills.hpp>
#include <loom_ai/skill_routing.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QThread>
#include <algorithm>
#include "directory_junction.hpp"

namespace sk = loom_ai::skills;
namespace pr = plugin_runtime;
namespace fs = std::filesystem;
using namespace loom_ai::ports;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
namespace {
/** @brief 完整写入清单或指令，允许覆盖以模拟重新扫描。 */
void write(const QString& name, const QByteArray& bytes)
{
    QFile f(name);
    CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size());
}

/** @brief 在独立子目录构造带内容摘要与依赖关系的技能包。 */
void package(const QString& root, const QString& folder, const QString& id, QByteArray body,
             QJsonObject requirements = {}, QString path = "SKILL.md", QString kind = "instructions", QString version = "1.2.3")
{
    QDir dir(root + "/" + folder);
    CHECK(dir.mkpath("."));
    const auto hash = QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex();
    QJsonObject descriptor{{"id", "main"}, {"path", path}, {"kind", kind}, {"media_type", "text/markdown"},
                           {"size", body.size()}, {"sha256", QString::fromLatin1(hash)}};
    QJsonObject manifest{{"schema_version", 1}, {"id", id}, {"name", id}, {"description", "Fixture"}, {"version", version},
        {"instructions", QJsonArray{"main"}}, {"resources", QJsonArray{descriptor}}, {"requires", requirements}};
    write(dir.filePath("skill.json"), QJsonDocument(manifest).toJson(QJsonDocument::Compact));
    write(dir.filePath("SKILL.md"), body);
}
/** @brief 构造依赖指定技能首个主版本的清单片段。 */
QJsonObject depends(const QString& id)
{
    return {{"skills", QJsonArray{QJsonObject{{"id", id}, {"version", "^1.0.0"}}}}};
}
/** @brief 查找已发布的技能，返回值借用目录快照。 */
const sk::Catalog::Entry& entry(const sk::Catalog& catalog, const std::string& id)
{
    const auto it = std::find_if(catalog.entries.begin(), catalog.entries.end(),
        [&](const auto& e) { return e.advertised.id == id; });
    CHECK(it != catalog.entries.end());
    return *it;
}
/** @brief 按技能身份、版本与指令计算预设标识。 */
QString token(const sk::Projection& p)
{
    return skillPresetId(QString::fromStdString(p.id), QString::fromStdString(p.version),
                         QString::fromStdString(p.activationHex), QString::fromStdString(p.instructions));
}

/** @brief 校验技能包发现、快照稳定性以及越界路径和链接的拒绝行为。 */
void packages()
{
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const fs::path root(tmp.path().toStdWString());
    package(tmp.path(), "dependency", "base", "依赖指令");
    package(tmp.path(), "summary", "custom.notes", "本包指令", depends("base"));
    auto first = sk::loadCatalog(root);
    if (!first.diagnostics.empty()) qWarning() << QString::fromStdString(first.diagnostics.front());
    CHECK(first.diagnostics.empty() && first.entries.size() == 3);
    const auto& selected = entry(first, "custom.notes");
    CHECK(selected.advertised.instructions == "依赖指令\n\n本包指令");
    CHECK(token(selected.activate()) == token(selected.advertised) && isSkillPreset(token(selected.activate())));
    package(tmp.path(), "dependency", "base", "新依赖");
    auto reload = sk::loadCatalog(root);
    CHECK(entry(reload, "custom.notes").advertised.activationHex != selected.advertised.activationHex);
    CHECK(token(entry(reload, "custom.notes").advertised) != token(selected.activate()));
    CHECK(selected.activate().instructions == "依赖指令\n\n本包指令");
    auto builtin = entry(first, "loom.summary").advertised;
    CHECK(token(builtin) == token(entry(reload, "loom.summary").advertised));
    package(tmp.path(), "bad-utf8", "badutf", QByteArray(1, char(0xff)));
    package(tmp.path(), "binary", "binary", QByteArray("a\0b", 3));
    package(tmp.path(), "tool", "tool", "bad", {{"tools", QJsonArray{QJsonObject{{"name", "read_material"}, {"optional", true}}}}});
    package(tmp.path(), "script", "script", "bad", {}, "SKILL.md", "script");
    package(tmp.path(), "missing", "missing", "bad", depends("absent"));
    package(tmp.path(), "cycle-a", "a", "bad", depends("b"));
    package(tmp.path(), "cycle-b", "b", "bad", depends("a"));
    package(tmp.path(), "changed", "changed", "declared");
    write(tmp.filePath("changed/SKILL.md"), "replaced");
    package(tmp.path(), "escape", "escape", "bad", {}, "../outside.txt");
    package(tmp.path(), "alias", "alias", "bad", {}, "CONIN$");
    package(tmp.path(), "reserved", "loom.summary", "override");
    package(tmp.path(), "large", "large", QByteArray(maxSkillInstructionBytes + 1, 'A'));
    package(tmp.path(), "hard-link", "hardlink", "hardlink");
    const auto linked = root / L"hard-link" / L"SKILL.md";
    fs::create_hard_link(linked, root / L"other-hard-link");
    package(tmp.path(), "unknown-file", "unknown", "bad");
    write(tmp.filePath("unknown-file/undeclared.txt"), "bad");
    package(tmp.path(), "same-1", "duplicate", "one");
    package(tmp.path(), "same-2", "duplicate", "two");
    QTemporaryDir elsewhere;
    CHECK(elsewhere.isValid());
    package(elsewhere.path(), "foreign", "foreign", "outside configured skillsDir");
    const auto link = tmp.filePath("linked-package");
    CHECK(loom_ai::test::createDirectoryJunction(link, elsewhere.filePath("foreign")));
    auto refused = sk::loadCatalog(root);
    CHECK(sk::loadCatalog(fs::path(link.toStdWString())).entries.size() == 1);
    CHECK(RemoveDirectoryW(reinterpret_cast<LPCWSTR>(link.utf16())));
    CHECK(refused.entries.size() == 3 && !refused.diagnostics.empty());
    CHECK(token(entry(refused, "loom.summary").advertised) == token(builtin));
    CHECK(token(entry(refused, "custom.notes").advertised) == token(entry(reload, "custom.notes").advertised));
    for (int i = 0; i < 33; ++i) CHECK(QDir(tmp.path()).mkdir("extra" + QString::number(i)));
    CHECK(sk::loadCatalog(root).entries.size() == 1 && sk::loadCatalog("relative").entries.size() == 1);
}

/** @brief 驱动 Qt 事件循环直到异步条件满足，超时视为失败。 */
template<class F> void wait(F ready)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!ready() && elapsed.elapsed() < 3500) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    CHECK(ready());
}
/** @brief 记录技能调用和误走普通入口的次数，允许停用期间延后返回。 */
class Gateway final : public ModelPort, public HarnessPort, public SkillModelPort {
public:
    mutable int other = 0;
    int calls = 0;
    pr::Promise<void> gate;
    pr::CancellationToken cancel;
    Delta delta;
    /** @brief 记录意外的普通模型调用。 */
    Task generate(ModelStep, Delta, std::shared_ptr<ModelReply>) override { ++other; return pr::completedTask(); }
    /** @brief 记录工具枚举并返回空集。 */
    QVector<ToolDescription> tools() const override { ++other; return {}; }
    /** @brief 记录意外的工具执行。 */
    Task execute(const RunInput&, ToolAction, Update, std::shared_ptr<ToolReply>) override { ++other; return pr::completedTask(); }
    /** @brief 拒绝问答回调并记录误调用。 */
    bool answer(const QString&, const QString&, bool) override { ++other; return false; }
    /** @brief 核对获准的指令，按运行标识模拟成功、拒绝或挂起。 */
    Task generateWithSkill(QString run, QString id, QString instructions, pr::CancellationToken stopped,
                           Delta stream, std::shared_ptr<AgentReply> reply) override
    {
        ++calls;
        CHECK(matchesSkillInstructions(id, instructions) && instructions == "admitted instructions");
        if (run == "denied") return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict, "Authorization denied"));
        if (run == "retire") {
            cancel = stopped; delta = std::move(stream); delta("first"); return gate.task();
        }
        reply->text = "answer"; stream("answer");
        return pr::completedTask();
    }
};
/** @brief 验证技能启用、拒绝及停用后丢弃迟到输出。 */
void service()
{
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    package(tmp.path(), "local", "custom.notes", "admitted instructions");
    const auto id = token(entry(sk::loadCatalog(fs::path(tmp.path().toStdWString())), "custom.notes").advertised);
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto registry = kernel.services();
    auto gateway = std::make_shared<Gateway>();
    auto model = registry.stage<ModelPort>({modelKey}, gateway).value();
    auto harness = registry.stage<HarnessPort>({harnessKey}, gateway).value();
    CHECK(model.publish().hasValue() && harness.publish().hasValue());
    const auto workflow = tmp.filePath("workflow");
    auto cfg = QJsonDocument(QJsonObject{{"skillsDir", tmp.path()}, {"workflowDir", workflow}}).toJson(QJsonDocument::Compact).toStdString();
    auto runtime = kernel.registerPlugin("skills-test", activateAgent).value();
    auto mounted = kernel.mount(runtime, cfg).value();
    wait([&] { return registry.find<AgentPresetPort>({agentPresetsKey}).hasValue(); });
    const auto presets = registry.find<AgentPresetPort>({agentPresetsKey}).value();
    auto hasPublished = [&] {
        bool offered = false;
        CHECK(presets.withService([&](AgentPresetPort& p) {
            for (const auto& item : p.presets())
                if (item.id == id) { offered = true; CHECK(item.label == "custom.notes (1.2.3)"); }
        }).hasValue());
        return offered;
    };
    CHECK(!hasPublished());
    auto skill = registry.stage<SkillModelPort>({skillModelKey}, gateway).value();
    CHECK(skill.publish().hasValue());
    wait(hasPublished);
    const auto policies = registry.find<AgentPresetPoliciesPort>({agentPresetPoliciesKey}).value();
    CHECK(policies.withService([&](AgentPresetPoliciesPort& p) {
        const auto all = p.policies();
        CHECK(std::any_of(all.begin(), all.end(), [&](const auto& i) { return i.id == id && !i.acceptsMaterials; }));
    }).hasValue());
    QVector<PublicUpdate> events;
    QString delivered;
    auto reply = std::make_shared<AgentReply>();
    pr::CancellationSource caller;
    auto run = [&](QString name, QString selection, QStringList material = {}) {
        delivered.clear(); events.clear(); reply = std::make_shared<AgentReply>();
        return presets.invoke([&, name, selection, material](AgentPresetPort& p) {
            return p.start({{name, "current question", material, {}, caller.token()}, selection},
                [&](const QString& part) { delivered += part; }, [&, name](const PublicUpdate& u) {
                    events.append(u);
                    if (name == "early" && u.kind == "skill_activated") caller.requestCancel();
                }, reply);
        });
    };
    auto failure = [&](Task task, pr::ErrorCode expected) {
        wait([&] { return task.isReady(); }); CHECK(task.tryResult()->error().code == expected && reply->text.isEmpty());
    };
    failure(run("attachment", id, {"M"}), pr::ErrorCode::InvalidArgument);
    auto stale = id;
    stale.back() = stale.back() == QChar('f') ? QChar('e') : QChar('f');
    failure(run("stale", stale), pr::ErrorCode::ConfigConflict);
    failure(run("early", id), pr::ErrorCode::OperationCancelled);
    CHECK(gateway->calls == 0);
    caller = {};
    failure(run("denied", id), pr::ErrorCode::ConfigConflict);
    CHECK(delivered.isEmpty() && gateway->calls == 1);
    package(tmp.path(), "local", "custom.notes", "modified after mounting");
    auto success = run("ok", id);
    wait([&] { return success.isReady(); });
    CHECK(success.tryResult()->hasValue() && reply->text == "answer" && delivered == "answer" && reply->references.isEmpty());
    CHECK(events.size() == 2 && events[1].id == "skill.activated" && events[1].kind == "skill_activated" && events[1].text == id);
    auto active = run("retire", id);
    wait([&] { return delivered == "first"; });
    auto stop = mounted.stop();
    wait([&] { return gateway->cancel.isCancellationRequested(); });
    CHECK(!active.isReady() && !stop.isReady());
    gateway->delta("discard"); gateway->delta = {}; gateway->gate.resolve();
    failure(active, pr::ErrorCode::OperationCancelled);
    wait([&] { return stop.isReady(); });
    CHECK(delivered == "first" && stop.tryResult()->value().quiescent && gateway->other == 0 && gateway->calls == 3);
    CHECK(QDir(QDir(workflow).filePath("delegations")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    CHECK(skill.retire().hasValue() && skill.release().hasValue());
    CHECK(harness.retire().hasValue() && harness.release().hasValue());
    CHECK(model.retire().hasValue() && model.release().hasValue());
    auto close = kernel.close();
    wait([&] { return close.isReady(); });
    CHECK(close.tryResult()->value().quiescent && scheduler->close().hasValue());
}

/** @brief 模拟模型选择技能和应用已校验预设两个阶段。 */
struct Router final : SkillRoutingPort {
    QVector<SkillRouteChoice> choices;
    int decisions = 0, applications = 0;
    QString applied, instructions;
    pr::CancellationToken held;
    pr::Promise<void> gate;
    pr::CancellationToken choosing;
    pr::Promise<void> decisionGate;
    Delta late;
    /** @brief 保留原调用标识和未经解析的参数构造工具调用。 */
    static QJsonObject call(const QString& name, const QString& args, const QString& id = "original-id")
    {
        return {{"id", id}, {"type", "function"}, {"function", QJsonObject{{"name", name}, {"arguments", args}}}};
    }
    /** @brief 记录可选目录，按运行标识生成决策及异常样本。 */
    Task choose(QString run, QVector<SkillRouteChoice> catalog, pr::CancellationToken stop, Delta stream,
                std::shared_ptr<ModelReply> out) override
    {
        choices = std::move(catalog); ++decisions;
        if (run == "detach") { choosing = stop; return decisionGate.task(); }
        if (run == "direct") { out->text = "plain answer"; stream(out->text); return pr::completedTask(); }
        if (run == "denied") return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict, "Run is not authorized"));
        QString name = "local.notes@2.0.0";
        if (run == "older") name = "local.notes@1.2.3";
        if (run == "unknown") name = "private@1.0.0";
        if (run == "auto-builtin-summary") name = "loom.summary@1.0.0";
        auto args = QString::fromUtf8(QJsonDocument(QJsonObject{{"name", name}}).toJson(QJsonDocument::Compact));
        if (run == "extra") args = R"({"name":"local.notes@2.0.0","instructions":"invented"})";
        if (run == "duplicate-key") args = R"({"name":"local.notes@1.2.3","name":"local.notes@2.0.0"})";
        out->toolCalls.append(call(run == "external" ? "read_file" : "skill", args));
        if (run == "two") out->toolCalls.append(call("skill", args, "another-id"));
        return pr::completedTask();
    }
    /** @brief 记录最终版本与指令，模拟重复路由或停用中的迟到输出。 */
    Task apply(QString run, QString preset, QString text, pr::CancellationToken stop, Delta stream,
               std::shared_ptr<ModelReply> out) override
    {
        ++applications; applied = std::move(preset); instructions = std::move(text);
        if (run == "repeat") out->toolCalls.append(call("skill", R"({"name":"local.notes@1.2.3"})"));
        else if (run == "retire") { held = stop; late = std::move(stream); late("first"); return gate.task(); }
        else { out->text = "routed answer"; stream(out->text); }
        return pr::completedTask();
    }
};
/** @brief 核对选择范围、版本约束和两阶段取消行为。 */
void routing()
{
    QTemporaryDir tmp;
    package(tmp.path(), "old", "local.notes", "old instructions");
    package(tmp.path(), "new", "local.notes", "new instructions", {}, "SKILL.md", "instructions", "2.0.0");
    package(tmp.path(), "invalid", "private", "never route a tool", {}, "SKILL.md", "tool");
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto registry = kernel.services();
    auto ordinary = std::make_shared<Gateway>();
    auto model = registry.stage<ModelPort>({modelKey}, ordinary).value();
    auto harness = registry.stage<HarnessPort>({harnessKey}, ordinary).value();
    auto skill = registry.stage<SkillModelPort>({skillModelKey}, ordinary).value();
    CHECK(model.publish().hasValue() && harness.publish().hasValue() && skill.publish().hasValue());
    const auto runtime = kernel.registerPlugin("routing", activateAgent).value();
    const auto workflow = tmp.filePath("workflow");
    const auto cfg = QJsonDocument(QJsonObject{{"skillsDir", tmp.path()}, {"workflowDir", workflow}}).toJson(QJsonDocument::Compact).toStdString();
    auto mounted = kernel.mount(runtime, cfg).value();
    wait([&] { return registry.find<AgentPresetPort>({agentPresetsKey}).hasValue(); });
    auto presets = registry.find<AgentPresetPort>({agentPresetsKey}).value();
    auto listed = [&] {
        bool present = false;
        CHECK(presets.withService([&](AgentPresetPort& p) {
            for (const auto& item : p.presets()) if (item.id == "skill-routing") {
                CHECK(item.label == QStringLiteral("自动选择技能")); present = true;
            }
        }).hasValue());
        return present;
    };
    CHECK(!listed());
    auto router = std::make_shared<Router>();
    auto registration = registry.stage<SkillRoutingPort>({skillRoutingKey}, router).value();
    CHECK(registration.publish().hasValue()); wait(listed);
    const auto policies = registry.find<AgentPresetPoliciesPort>({agentPresetPoliciesKey}).value();
    CHECK(policies.withService([](AgentPresetPoliciesPort& p) {
        const auto all = p.policies();
        CHECK(std::any_of(all.begin(), all.end(), [](const auto& i){ return i.id == "skill-routing" && !i.acceptsMaterials; }));
    }).hasValue());
    QStringList activated; QString streamed;
    pr::CancellationSource caller;
    std::shared_ptr<AgentReply> answer;
    auto start = [&](QString id, QStringList material = {}) {
        activated.clear(); streamed.clear(); caller = {}; answer = std::make_shared<AgentReply>();
        return presets.invoke([&, id, material](AgentPresetPort& agent) {
            return agent.start({{id, "current only", material, {}, caller.token()}, "skill-routing"},
                [&](const QString& delta) { streamed += delta; }, [&, id](const PublicUpdate& update) {
                    CHECK(update.kind != "delegation_started" && update.kind != "delegation_completed");
                    if (update.kind == "skill_activated") {
                        CHECK(update.id == "skill.activated"); activated.append(update.text);
                        if (id == "cancel-on-activation") caller.requestCancel();
                    }
                }, answer);
        });
    };
    auto finish = [](Task task, std::optional<pr::ErrorCode> expected = {}) {
        wait([&]{ return task.isReady(); });
        if (expected) CHECK(!task.tryResult()->hasValue() && task.tryResult()->error().code == *expected);
        else CHECK(task.tryResult()->hasValue());
    };
    finish(start("attachment", {"M"}), pr::ErrorCode::InvalidArgument);
    CHECK(router->decisions == 0);
    finish(start("direct"));
    CHECK(answer->text == "plain answer" && streamed == answer->text && activated.isEmpty() && router->applications == 0);
    QStringList names;
    for (const auto& choice : router->choices) {
        CHECK(choice.name == skillRouteName(choice.presetId) && !choice.label.isEmpty()); names.append(choice.name);
    }
    CHECK(names == QStringList({"local.notes@1.2.3", "local.notes@2.0.0", "loom.summary@1.0.0"}));
    for (const auto& id : {"unknown", "extra", "duplicate-key", "two"})
        { finish(start(id), pr::ErrorCode::AbiProtocol); CHECK(activated.isEmpty()); }
    finish(start("external"), pr::ErrorCode::DependencyMissing);
    finish(start("denied"), pr::ErrorCode::ConfigConflict);
    CHECK(activated.isEmpty() && router->applications == 0);
    finish(start("cancel-on-activation"), pr::ErrorCode::OperationCancelled);
    CHECK(activated.size() == 1 && router->applications == 0);
    // Changes on disk after publishing cannot replace the run's frozen package.
    package(tmp.path(), "new", "local.notes", "changed after mount", {}, "SKILL.md", "instructions", "2.0.0");
    finish(start("newer"));
    CHECK(activated == QStringList{router->applied} && router->instructions == "new instructions");
    CHECK(matchesSkillInstructions(router->applied, router->instructions) && answer->text == "routed answer");
    finish(start("older"));
    CHECK(activated == QStringList{router->applied} && router->instructions == "old instructions");
    finish(start("auto-builtin-summary"));
    CHECK(activated == QStringList{router->applied} && skillRouteName(router->applied) == "loom.summary@1.0.0" &&
          matchesSkillInstructions(router->applied, router->instructions) && answer->text == "routed answer");
    finish(start("repeat"), pr::ErrorCode::AbiProtocol);
    CHECK(activated.size() == 1 && router->applications == 4);
    const int decisions = router->decisions;
    auto detaching = start("detach");
    wait([&]{ return router->decisions > decisions; });
    CHECK(skill.retire().hasValue());
    wait([&]{ return !listed() && router->choosing.isCancellationRequested(); });
    CHECK(!detaching.isReady());
    router->decisionGate.resolve();
    finish(detaching, pr::ErrorCode::OperationCancelled);
    CHECK(activated.isEmpty() && router->applications == 4 && skill.release().hasValue());
    skill = registry.stage<SkillModelPort>({skillModelKey}, ordinary).value();
    CHECK(skill.publish().hasValue()); wait(listed);
    auto active = start("retire");
    wait([&]{ return streamed == "first"; });
    auto stop = mounted.stop();
    wait([&]{ return router->held.isCancellationRequested(); });
    CHECK(!active.isReady() && !stop.isReady());
    router->late("stale"); router->late = {}; router->gate.resolve();
    finish(active, pr::ErrorCode::OperationCancelled);
    wait([&]{ return stop.isReady(); });
    CHECK(stop.tryResult()->value().quiescent && streamed == "first" && ordinary->calls == 0 && ordinary->other == 0);
    CHECK(QDir(QDir(workflow).filePath("delegations")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    CHECK(registration.retire().hasValue() && registration.release().hasValue());
    CHECK(skill.retire().hasValue() && skill.release().hasValue());
    CHECK(harness.retire().hasValue() && harness.release().hasValue());
    CHECK(model.retire().hasValue() && model.release().hasValue());
    auto close = kernel.close(); wait([&]{ return close.isReady(); });
    CHECK(scheduler->close().hasValue());
}
}
/** @brief 按参数运行目录与服务测试或单独的路由测试。 */
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        if (app.arguments().contains("routing")) routing();
        else { packages(); service(); }
    }
    catch (const std::exception& e) { qCritical() << e.what(); return 1; }
    return 0;
}
