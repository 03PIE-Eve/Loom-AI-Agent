#include "service.hpp"
#include "skills_catalog.hpp"
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/preset_policies.hpp>
#include <loom_ai/skills.hpp>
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
#include <cstring>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

namespace sk = loom_ai::skills;
namespace pr = plugin_runtime;
namespace fs = std::filesystem;
using namespace loom_ai::ports;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
namespace {
void write(const QString& name, const QByteArray& bytes)
{
    QFile f(name);
    CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size());
}

void package(const QString& root, const QString& folder, const QString& id, QByteArray body,
             QJsonObject requirements = {}, QString path = "SKILL.md", QString kind = "instructions")
{
    QDir dir(root + "/" + folder);
    CHECK(dir.mkpath("."));
    const auto hash = QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex();
    QJsonObject descriptor{{"id", "main"}, {"path", path}, {"kind", kind}, {"media_type", "text/markdown"},
                           {"size", body.size()}, {"sha256", QString::fromLatin1(hash)}};
    QJsonObject manifest{{"schema_version", 1}, {"id", id}, {"name", id}, {"description", "Fixture"}, {"version", "1.2.3"},
        {"instructions", QJsonArray{"main"}}, {"resources", QJsonArray{descriptor}}, {"requires", requirements}};
    write(dir.filePath("skill.json"), QJsonDocument(manifest).toJson(QJsonDocument::Compact));
    write(dir.filePath("SKILL.md"), body);
}
QJsonObject depends(const QString& id)
{
    return {{"skills", QJsonArray{QJsonObject{{"id", id}, {"version", "^1.0.0"}}}}};
}
const sk::Catalog::Entry& entry(const sk::Catalog& catalog, const std::string& id)
{
    const auto it = std::find_if(catalog.entries.begin(), catalog.entries.end(),
        [&](const auto& e) { return e.advertised.id == id; });
    CHECK(it != catalog.entries.end());
    return *it;
}
QString token(const sk::Projection& p)
{
    return skillPresetId(QString::fromStdString(p.id), QString::fromStdString(p.version),
                         QString::fromStdString(p.activationHex), QString::fromStdString(p.instructions));
}
// A local mount-point reparse record works on NTFS without symlink privileges.
void junction(const QString& path, const QString& destination)
{
    CHECK(QDir().mkdir(path));
    const auto native = QDir::toNativeSeparators(destination);
    const auto target = QStringLiteral("\\??\\") + native;
    const WORD subBytes = WORD(target.size() * 2), printBytes = WORD(native.size() * 2);
    struct Header {
        DWORD tag;
        WORD length, reserved, subOffset, subLength, printOffset, printLength;
    } header{IO_REPARSE_TAG_MOUNT_POINT, WORD(8 + subBytes + printBytes + 4), 0, 0, subBytes,
             WORD(subBytes + 2), printBytes};
    static_assert(sizeof(Header) == 16);
    QByteArray buffer(int(header.length) + 8, '\0');
    std::memcpy(buffer.data(), &header, sizeof(header));
    std::memcpy(buffer.data() + sizeof(header), target.utf16(), subBytes);
    std::memcpy(buffer.data() + sizeof(header) + header.printOffset, native.utf16(), printBytes);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    CHECK(handle != INVALID_HANDLE_VALUE);
    DWORD ignored = 0;
    const auto ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(), DWORD(buffer.size()),
                                    nullptr, 0, &ignored, nullptr);
    CloseHandle(handle);
    CHECK(ok);
}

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
    junction(link, elsewhere.filePath("foreign"));
    auto refused = sk::loadCatalog(root);
    CHECK(sk::loadCatalog(fs::path(link.toStdWString())).entries.size() == 1);
    CHECK(RemoveDirectoryW(reinterpret_cast<LPCWSTR>(link.utf16())));
    CHECK(refused.entries.size() == 3 && !refused.diagnostics.empty());
    CHECK(token(entry(refused, "loom.summary").advertised) == token(builtin));
    CHECK(token(entry(refused, "custom.notes").advertised) == token(entry(reload, "custom.notes").advertised));
    for (int i = 0; i < 33; ++i) CHECK(QDir(tmp.path()).mkdir("extra" + QString::number(i)));
    CHECK(sk::loadCatalog(root).entries.size() == 1 && sk::loadCatalog("relative").entries.size() == 1);
}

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
class Gateway final : public ModelPort, public HarnessPort, public SkillModelPort {
public:
    mutable int other = 0;
    int calls = 0;
    pr::Promise<void> gate;
    pr::CancellationToken cancel;
    Delta delta;
    Task generate(ModelStep, Delta, std::shared_ptr<ModelReply>) override { ++other; return pr::completedTask(); }
    QVector<ToolDescription> tools() const override { ++other; return {}; }
    Task execute(const RunInput&, ToolAction, Update, std::shared_ptr<ToolReply>) override { ++other; return pr::completedTask(); }
    bool answer(const QString&, const QString&, bool) override { ++other; return false; }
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
    auto cfg = QJsonDocument(QJsonObject{{"skillsDir", tmp.path()}}).toJson(QJsonDocument::Compact).toStdString();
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
    CHECK(skill.retire().hasValue() && skill.release().hasValue());
    CHECK(harness.retire().hasValue() && harness.release().hasValue());
    CHECK(model.retire().hasValue() && model.release().hasValue());
    auto close = kernel.close();
    wait([&] { return close.isReady(); });
    CHECK(close.tryResult()->value().quiescent && scheduler->close().hasValue());
}
}
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { packages(); service(); }
    catch (const std::exception& e) { qCritical() << e.what(); return 1; }
    return 0;
}
