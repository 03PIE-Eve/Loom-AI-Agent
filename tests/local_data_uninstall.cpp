/**
 * @file local_data_uninstall.cpp
 * @brief 验证卸载只清理 Agent 自有记录，保护重定向目录和其他数据。
 */
#include "local_data_uninstall.hpp"
#include "coverage_review_engine.hpp"
#include "material_workflow.hpp"
#include "team_text_receipt.hpp"
#include "user_question_engine.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <sqlite3.h>
#include <iostream>
#include <stdexcept>
#include "directory_junction.hpp"

namespace {
using namespace loom_ai;
using namespace loom_ai::ports;
namespace disk = delegation::receipt_detail;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__func__) + ':' + std::to_string(__LINE__) + ": " #condition); } while (false)

/** @brief 新建样本文件，禁止覆盖已有内容。 */
void write(const QString& path, const QByteArray& bytes)
{
    QFile f(path);
    CHECK(f.open(QIODevice::WriteOnly | QIODevice::NewOnly) && f.write(bytes) == bytes.size());
}

/** @brief 将工作流、技能和问题日志目录编码为插件配置。 */
QString config(const QString& workflows, const QString& questions)
{
    return QString::fromUtf8(QJsonDocument(QJsonObject{{"workflowDir", workflows}, {"questionJournalDir", questions},
        {"skillsDir", workflows}}).toJson(QJsonDocument::Compact));
}

/** @brief 用真实资料工作流生成检查点，返回不带后缀的路径。 */
QString material(const QString& dir)
{
    const std::string snapshot(64, 'a');
    const workflow::Scope scope{dir.toStdWString(), "task", "run", "source", snapshot};
    workflow::Hooks hooks;
    hooks.cancelled = [] { return false; };
    bool read = false;
    hooks.read = [&](const auto&) { read = true; };
    hooks.lookup = [&](const auto&) {
        if (!read) return workflow::Receipt{workflow::Status::Absent};
        return workflow::Receipt{workflow::Status::Completed, scope.materialId, snapshot, std::string(64, 'b')};
    };
    hooks.summarize = [](const auto&) { return "approved"; };
    CHECK(workflow::run(scope, hooks) == "approved");
    return QDir(dir).filePath(disk::sha256("task"));
}

/** @brief 在模型调用前中断覆盖审查，留下可识别的模板检查点。 */
QString coverage(const QString& dir)
{
    const QString templateId = "requirements-coverage/v1";
    const QVector<WorkflowTextField> fields{{"requirements", "Sample requirement"}, {"proposal", "Sample proposal"}};
    const WorkflowRunRequest request{{{"h", "conversation", "workspace", "task", "run"}, templateId,
                                      workflowInputDigest(templateId, fields), QByteArray(64, 'a')}, fields};
    const auto templates = QDir(dir).filePath("templates");
    coverage_review::Hooks hooks;
    hooks.model = [](auto) -> QJsonObject { throw std::runtime_error("unexpected model call"); };
    hooks.stop = [] { return coverage_review::StopReason::Cancelled; };
    coverage_review::execute(templates, request, false, hooks);
    return QDir(templates).filePath("requirements-coverage-v1/" + disk::sha256(R"(["h","run"])"));
}

/** @brief 按固定模型绑定创建团队文本回执。 */
void team(const QString& directory, const QString& run)
{
    using Role = TeamTextRole;
    TeamTextIdentity owner{{"history", "conversation", "workspace", "task", run},
        "review-and-summary/v1", skillPresetId("loom.summary", "1.0.0", QString(64, 'a'), "fixed"),
        teamTextInputDigest("approved"), {}};
    owner.modelBindingSha256 = teamTextModelBindingDigest(owner, "vllm", "model", "http://127.0.0.1:8000/v1/chat/completions");
    const QString generation = "7d314178-2570-4489-ad14-3ddfa18123d4";
    const team_text::Assignments assignments{{
        {{owner, Role::Reviewer, teamTextChildId(owner, Role::Reviewer)}, "reviewer", "text-review", generation},
        {{owner, Role::Summarizer, teamTextChildId(owner, Role::Summarizer)}, "summarizer", "text-summary", generation}}};
    delegation::TeamTextReceipt receipt(directory, owner, assignments);
}

/** @brief 创建含挂起问题和可选直接答复的运行数据库。 */
QString questionDb(const QString& directory, bool includeDirectReply = true)
{
    CHECK(QDir().mkpath(directory));
    const auto path = QDir(directory).filePath("question-runs.sqlite3");
    question::start(path, {{"history", "conversation", "workspace", "suspended"}, "prompt"}, [](ModelStep) {
        const QJsonObject fn{{"name", userQuestionToolName}, {"arguments", R"({"questions":[{"id":"title","question":"Title?"}]})"}};
        return ModelReply{{}, {QJsonObject{{"id", "callid"}, {"type", "function"}, {"function", fn}}}};
    }, [] { return false; });
    if (includeDirectReply)
        question::start(path, {{"history", "conversation", "workspace", "finished"}, "direct reply"},
                        [](ModelStep) { return ModelReply{"Done", {}}; }, [] { return false; });
    CHECK(QFile::exists(path));
    return path;
}

/** @brief 验证文件占用时拒绝清理，释放后仅移除自有记录且允许重试。 */
void verify()
{
    QTemporaryDir root(QDir::tempPath() + "/a-XXXXXX");
    CHECK(root.isValid());
    const auto profile = root.filePath("profile");
    const auto workflows = root.filePath("profile/loom-ai-agent/workflows");
    const auto questions = root.filePath("profile/loom-ai-agent/questions");
    const auto custom = root.filePath("custom #1");
    const auto a = material(workflows);
    const auto b = material(custom);
    const auto c = coverage(workflows);
    const auto d = coverage(custom);
    const auto single = disk::parentPaths(workflows, "delegated");
    const auto group = disk::parentPaths(custom, "team");
    const auto child = delegation::childIdForRole("delegated");
    { delegation::ReviewReceipt receipt(workflows, "delegated", child); }
    team(custom, "team");
    const auto localDatabase = questionDb(questions);
    const auto database = questionDb(custom);
    const QStringList configs{config(custom, custom), config(custom + "/.", custom.toUpper()),
                              config(workflows, questions), "{}", ""};
    QStringList owned{localDatabase, database, single.receipt(), group.receipt()};
    for (const auto& path : {a, b, c, d}) owned << path + ".json" << path + ".lock";
    CHECK(QFile::copy(c + ".json", c + ".json.tmp"));
    owned << c + ".json.tmp";
    const auto foreignStem = QDir(custom).filePath(QString(64, 'a'));
    const auto unknownReceipt = disk::parentPaths(custom, "someone-else");
    CHECK(QDir().mkpath(unknownReceipt.marker()));
    const QStringList keep{QDir(custom).filePath("skill.json"), QDir(workflows).filePath("notes.md"),
                           group.marker() + "/user.csv", unknownReceipt.receipt(), foreignStem + ".json",
                           foreignStem + ".lock", b + ".json.tmp"};
    for (const auto& path : keep) write(path, "user document");
    CHECK(!deleteAgentLocalData(profile, {R"({"workflowDir":"relative"})"}).hasValue());
    CHECK(!deleteAgentLocalData(profile, {"invalid"}).hasValue());
    {
        auto handle = CreateFileW(custom.toStdWString().c_str(), FILE_LIST_DIRECTORY, 0, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        CHECK(handle != INVALID_HANDLE_VALUE);
        const auto busy = deleteAgentLocalData(profile, configs);
        CloseHandle(handle);
        CHECK(!busy.hasValue());
    }
    {
        QFile lock(b + ".lock");
        CHECK(lock.open(QIODevice::ReadWrite));
        CHECK(!deleteAgentLocalData(profile, configs).hasValue());
    }
    {
        QFile busy(database);
        CHECK(busy.open(QIODevice::ReadWrite));
        CHECK(!deleteAgentLocalData(profile, configs).hasValue());
    }
    for (const auto& path : owned) CHECK(QFile::exists(path));
    const auto result = deleteAgentLocalData(profile, configs);
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    for (const auto& path : owned)
        if (QFile::exists(path)) throw std::runtime_error("owned path still present: " + path.toStdString());
    CHECK(!QFile::exists(single.marker()) && QDir(custom).exists());
    for (const auto& path : keep) {
        QFile file(path);
        CHECK(file.open(QIODevice::ReadOnly) && file.readAll() == "user document");
    }
    CHECK(deleteAgentLocalData(profile, configs).hasValue());
}

/** @brief 拒绝多硬链接数据库、外来日志和混有用户表的数据库。 */
void rejectLinksAndForeignFiles()
{
    QTemporaryDir root(QDir::tempPath() + "/a-XXXXXX");
    CHECK(root.isValid());
    const auto profile = root.filePath("profile");
    const auto target = root.filePath("chosen");
    const auto checkpoint = material(target);
    const auto db = questionDb(target);
    const auto link = root.filePath("alias.sqlite3");
    const QStringList configs{config(target, target)};
    CHECK(CreateHardLinkW(link.toStdWString().c_str(), db.toStdWString().c_str(), nullptr));
    CHECK(!deleteAgentLocalData(profile, configs).hasValue());
    CHECK(QFile::exists(db) && QFile::exists(checkpoint + ".json") && QFile::exists(link));
    CHECK(QFile::remove(link));
    write(db + "-wal", "unrelated");
    CHECK(!deleteAgentLocalData(profile, configs).hasValue());
    CHECK(QFile::exists(db) && QFile::exists(db + "-wal") && QFile::exists(checkpoint + ".json"));
    const auto foreign = root.filePath("other");
    const auto mixed = questionDb(foreign);
    sqlite3* connection = nullptr;
    CHECK(sqlite3_open(mixed.toUtf8().constData(), &connection) == SQLITE_OK);
    CHECK(sqlite3_exec(connection, "CREATE TABLE personal(file BLOB)", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(connection) == SQLITE_OK);
    CHECK(!deleteAgentLocalData(profile, {config(foreign, foreign)}).hasValue());
    CHECK(QFile::exists(mixed));
}

/**
 * @brief 用可访问的真实重解析点验证清理不会沿重定向删除目标数据。
 * 固定版发布流程只运行 agent_cleanup，须在该用例内保留符号链接断言。
 * 仅当本地缺少创建符号链接的特权时报告该项未执行，目录联接始终必测。
 */
void rejectDirectoryRedirect(bool symbolicLink)
{
    QTemporaryDir root(QDir::tempPath() + "/a-XXXXXX");
    CHECK(root.isValid());
    const auto target = root.filePath("chosen");
    const auto redirected = root.filePath("redirected");
    const auto checkpoint = material(target) + ".json";
    const auto db = questionDb(target);
    const auto alias = QDir::toNativeSeparators(redirected).toStdWString();
    if (symbolicLink) {
        const auto source = QDir::toNativeSeparators(target).toStdWString();
        if (!CreateSymbolicLinkW(alias.c_str(), source.c_str(),
                                 SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
            const auto error = GetLastError();
            if (error != ERROR_PRIVILEGE_NOT_HELD || qEnvironmentVariableIsSet("GITHUB_ACTIONS"))
                throw std::runtime_error("CreateSymbolicLinkW: " + std::to_string(error));
            std::cout << "SKIP directory symlink: ERROR_PRIVILEGE_NOT_HELD (1314)\n";
            return;
        }
    } else {
        CHECK(test::createDirectoryJunction(redirected, target));
    }
    const auto attributes = GetFileAttributesW(alias.c_str());
    CHECK(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT));
    CHECK(QFile::exists(QDir(redirected).filePath(QFileInfo(db).fileName())));
    CHECK(QFile::exists(QDir(redirected).filePath(QFileInfo(checkpoint).fileName())));
    CHECK(!deleteAgentLocalData(root.filePath("profile"), {config(redirected, redirected)}).hasValue());
    CHECK(RemoveDirectoryW(alias.c_str()));
    CHECK(QFile::exists(db) && QFile::exists(checkpoint));
    std::cout << "PASS directory " << (symbolicLink ? "symlink" : "junction") << '\n';
}

/** @brief 验证旧库中记录的归属不明确时保留整库。 */
void legacyDatabases()
{
    QTemporaryDir root(QDir::tempPath() + "/a-XXXXXX");
    CHECK(root.isValid());
    const auto profile = root.filePath("profile");
    for (const bool hasAmbiguousRow : {false, true}) {
        const auto dir = root.filePath(hasAmbiguousRow ? "unmarked" : "suspended");
        const auto db = questionDb(dir, hasAmbiguousRow);
        sqlite3* connection = nullptr;
        CHECK(sqlite3_open(db.toUtf8().constData(), &connection) == SQLITE_OK);
        CHECK(sqlite3_exec(connection,
            "UPDATE agent_runs SET document_json=json_remove(document_json,'$.context.application_id')",
            nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(sqlite3_close(connection) == SQLITE_OK);
        CHECK(deleteAgentLocalData(profile, {config(dir, dir)}).hasValue() == !hasAmbiguousRow);
        CHECK(QFile::exists(db) == hasAmbiguousRow);
    }
}

/** @brief 逐个损坏自有记录，验证拒绝部分清理和修复后的重试。 */
void rejectDamagedRecordsAndRetry()
{
    QTemporaryDir root(QDir::tempPath() + "/a-XXXXXX");
    CHECK(root.isValid());
    const auto profile = root.filePath("profile");
    const auto dir = root.filePath("data");
    const QStringList configs{config(dir, dir)};
    const auto checkpoint = material(dir);
    const auto templateCheckpoint = coverage(dir);
    const auto local = material(root.filePath("profile/loom-ai-agent/workflows")) + ".json";
    const auto db = questionDb(dir);
    const auto receipt = disk::parentPaths(dir, "delegated");
    { delegation::ReviewReceipt create(dir, "delegated", delegation::childIdForRole("delegated")); }
    const QStringList owned{checkpoint + ".json", templateCheckpoint + ".json", receipt.receipt(), db};
    for (const auto& path : owned) {
        QFile original(path);
        CHECK(original.open(QIODevice::ReadOnly));
        auto bytes = original.readAll();
        original.close();
        CHECK(bytes.size() > 32);
        const auto backup = root.filePath("backup");
        CHECK(original.rename(backup));
        if (path == checkpoint + ".json" || path == receipt.receipt())
            CHECK(!deleteAgentLocalData(profile, configs).hasValue());
        if (path == db) bytes.truncate(80);
        else bytes.chop(3);
        write(path, bytes);
        CHECK(!deleteAgentLocalData(profile, configs).hasValue());
        CHECK(QFile::exists(local));
        for (const auto& candidate : owned) CHECK(QFile::exists(candidate));
        CHECK(QFile::exists(checkpoint + ".lock") && QFile::exists(templateCheckpoint + ".lock"));
        CHECK(QFile::remove(path) && original.rename(path));
    }
    const auto savedDb = root.filePath("intact.sqlite3");
    CHECK(QFile::copy(db, savedDb));
    sqlite3* connection = nullptr;
    CHECK(sqlite3_open(db.toUtf8().constData(), &connection) == SQLITE_OK);
    CHECK(sqlite3_exec(connection, "UPDATE agent_run_events SET document_json='{}'", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_changes(connection) > 0);
    CHECK(sqlite3_close(connection) == SQLITE_OK);
    CHECK(!deleteAgentLocalData(profile, configs).hasValue());
    CHECK(QFile::exists(local) && QFile::exists(db));
    CHECK(QFile::remove(db) && QFile::rename(savedDb, db));
    const auto lock = checkpoint + ".lock";
    const auto backup = root.filePath("lock-backup");
    CHECK(QFile::rename(lock, backup));
    write(lock, "broken marker");
    CHECK(!deleteAgentLocalData(profile, configs).hasValue());
    CHECK(QFile::exists(local) && QFile::exists(checkpoint + ".json"));
    CHECK(QFile::remove(lock) && QFile::rename(backup, lock));
    CHECK(deleteAgentLocalData(profile, configs).hasValue());
    CHECK(deleteAgentLocalData(profile, configs).hasValue());
    CHECK(!QFile::exists(local));
    for (const auto& path : owned) CHECK(!QFile::exists(path));
}

/** @brief 确认同名用户数据库不会被误删。 */
void preserveUnrelatedDatabase()
{
    QTemporaryDir root(QDir::tempPath() + "/a-XXXXXX");
    CHECK(root.isValid());
    const auto dir = root.filePath("shared");
    const auto checkpoint = material(dir);
    const auto db = QDir(dir).filePath("question-runs.sqlite3");
    sqlite3* connection = nullptr;
    CHECK(sqlite3_open(db.toUtf8().constData(), &connection) == SQLITE_OK);
    CHECK(sqlite3_exec(connection, "CREATE TABLE personal(file BLOB)", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(connection) == SQLITE_OK);
    CHECK(deleteAgentLocalData(root.filePath("profile"), {config(dir, dir)}).hasValue());
    CHECK(QFile::exists(db) && !QFile::exists(checkpoint + ".json"));
}
}

/** @brief 在独立临时目录中验证卸载路径、重解析点和恢复处理。 */
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        verify();
        rejectLinksAndForeignFiles();
        rejectDirectoryRedirect(false);
        rejectDirectoryRedirect(true);
        legacyDatabases();
        rejectDamagedRecordsAndRetry();
        preserveUnrelatedDatabase();
        return 0;
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
