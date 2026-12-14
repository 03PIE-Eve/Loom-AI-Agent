#include "local_data_uninstall.hpp"
#include "coverage_review_engine.hpp"
#include "delegated_review_receipt.hpp"
#include "material_workflow.hpp"
#include "user_question_engine.hpp"
#include <plugin_runtime/module/qt_local_data_files.hpp>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>
#include <QtEndian>
#include <sqlite3.h>
#include <set>
#include <tuple>
#include <vector>

namespace loom_ai {
namespace {
using namespace plugin_runtime::module::local_data;
namespace receipt = delegation::receipt_detail;
enum class Kind { Material, Coverage, Delegation, Question };
enum class Ownership { Unrelated, Verified, Uncertain };

[[noreturn]] void uncertain(const QString& path)
{
    fail(QStringLiteral("无法确认 Agent 数据的归属或完整性。已停止清理，请检查并重试：%1").arg(path));
}

bool verified(Ownership state, const QString& path)
{
    if (state == Ownership::Uncertain) uncertain(path);
    return state == Ownership::Verified;
}

struct CloseSearch {
    void operator()(void* handle) const { FindClose(handle); }
};

// QDir cannot distinguish an empty listing from an interrupted one. Every
// directory passed here is already pinned, including the receipt marker.
template<class Visit>
void enumerate(const QDir& dir, Visit visit)
{
    const auto pattern = QDir::toNativeSeparators(dir.filePath("*")).toStdWString();
    WIN32_FIND_DATAW entry{};
    auto search = FindFirstFileW(pattern.c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) return;
        uncertain(dir.absolutePath());
    }
    const std::unique_ptr<void, CloseSearch> guard(search);
    do {
        const auto name = QString::fromWCharArray(entry.cFileName);
        if (name != "." && name != "..")
            visit(name, bool(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY));
    } while (FindNextFileW(search, &entry));
    if (GetLastError() != ERROR_NO_MORE_FILES) uncertain(dir.absolutePath());
}

QByteArray contents(const File& file, const QString& path, DWORD limit)
{
    const auto info = information(file, path, false);
    if (info.nFileSizeHigh || info.nFileSizeLow > limit || !info.nFileSizeLow) return {};
    const auto bytes = readBytes(file, info.nFileSizeLow, path);
    if (bytes.size() != int(info.nFileSizeLow)) fail(QStringLiteral("Agent 文件读取不完整。"));
    return bytes;
}

bool queryTrue(sqlite3* db, const char* statement, const char* owner = nullptr)
{
    const auto problem = [] { fail(QStringLiteral("无法核验 Agent 提问库，已停止清理。")); };
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, statement, -1, &raw, nullptr) != SQLITE_OK) problem();
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> guard(raw, sqlite3_finalize);
    if (owner && sqlite3_bind_text(raw, 1, owner, -1, SQLITE_STATIC) != SQLITE_OK) problem();
    if (sqlite3_step(raw) != SQLITE_ROW) problem();
    const auto answer = sqlite3_column_int(raw, 0) == 1;
    if (sqlite3_step(raw) != SQLITE_DONE) problem();
    return answer;
}

Ownership questionDatabase(const QString& path)
{
    // The caller holds a read-only handle denying writes and replacement.
    // Immutable mode prevents SQLite from creating, replaying or following sidecars.
    auto uri = QUrl::fromLocalFile(path).toEncoded(QUrl::FullyEncoded) + "?immutable=1";
    sqlite3* raw = nullptr;
    const int status = sqlite3_open_v2(uri.constData(), &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    if (status != SQLITE_OK) return Ownership::Uncertain;
    sqlite3_db_config(raw, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
    sqlite3_db_config(raw, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
    sqlite3_limit(raw, SQLITE_LIMIT_LENGTH, 32 * 1024 * 1024);
    // Reject unrelated schemas even when a configured directory is shared
    // with another Wuwe application. A filename alone proves no ownership.
    if (!queryTrue(raw, R"sql(
        SELECT EXISTS(SELECT 1 FROM sqlite_schema WHERE name IN
          ('agent_runtime_schema','agent_runs','agent_run_events')))sql"))
        return queryTrue(raw, "SELECT EXISTS(SELECT 1 FROM sqlite_schema)")
            ? Ownership::Unrelated : Ownership::Uncertain;
    if (!queryTrue(raw, R"sql(
        SELECT count(*)=3 AND sum(type='table' AND name IN
          ('agent_runtime_schema','agent_runs','agent_run_events'))=3
        FROM sqlite_schema WHERE name NOT GLOB 'sqlite_autoindex_*')sql")) return Ownership::Uncertain;
    if (!queryTrue(raw, "SELECT count(*)=1 AND min(quick_check)='ok' FROM pragma_quick_check"))
        return Ownership::Uncertain;
    return queryTrue(raw, R"sql(
        SELECT (SELECT count(*) FROM agent_runtime_schema)=1
          AND EXISTS(SELECT 1 FROM agent_runtime_schema WHERE component='run_store' AND version=1)
          AND (SELECT group_concat(name) FROM pragma_table_info('agent_runtime_schema'))='component,version'
          AND (SELECT group_concat(name) FROM pragma_table_info('agent_runs'))='id,revision,document_json'
          AND (SELECT group_concat(name) FROM pragma_table_info('agent_run_events'))='run_id,sequence,document_json'
          AND EXISTS(SELECT 1 FROM agent_runs)
          AND NOT EXISTS(SELECT 1 FROM agent_run_events e WHERE
            NOT EXISTS(SELECT 1 FROM agent_runs r WHERE r.id=e.run_id) OR NOT json_valid(e.document_json)
            OR json_extract(e.document_json,'$.run_id') IS NOT e.run_id
            OR json_extract(e.document_json,'$.sequence') IS NOT e.sequence)
          AND NOT EXISTS(SELECT 1 FROM agent_runs r WHERE
            typeof(id)!='text' OR length(id)!=64 OR id GLOB '*[^a-f0-9]*' OR NOT json_valid(document_json)
            OR json_extract(document_json,'$.id') IS NOT id
            OR json_extract(document_json,'$.revision') IS NOT revision
            OR json_extract(document_json,'$.context.run_id') IS NOT id
            OR NOT (json_extract(document_json,'$.context.application_id') IS ?1
                OR (coalesce(json_extract(document_json,'$.context.application_id'),'')=''
                    AND json_extract(document_json,'$.suspension.tool_name') IS 'ask_user_question'
                    AND json_type(document_json,'$.suspension.metadata."loom.user_question.wire_log.v1"') IS 'text'
                    AND json_type(document_json,'$.suspension.metadata."loom.user_question.batch_sha256"') IS 'text')))
        )sql", question::applicationId) ? Ownership::Verified : Ownership::Uncertain;
}

bool validSidecar(const File& file, const QString& path, const QString& suffix)
{
    const auto bytes = readBytes(file, 32, path);
    if (bytes.isEmpty()) return true;
    if (bytes.size() < 32) return false;
    if (suffix == "-wal") return bytes.startsWith(QByteArray::fromHex("377f0682")) ||
                                 bytes.startsWith(QByteArray::fromHex("377f0683"));
    if (suffix == "-shm") return qFromLittleEndian<quint32>(bytes.constData()) == 3007000;
    return bytes.startsWith(QByteArray::fromHex("d9d505f920a163d7"));
}

Ownership checkpointRecord(bool coverage, const QString& stem, const QByteArray& bytes)
{
    if (bytes.isEmpty()) return Ownership::Uncertain;
    if (QJsonDocument::fromJson(bytes).isObject() &&
        (coverage ? coverage_review::ownsCheckpoint(stem, bytes)
                  : workflow::ownsCheckpoint(stem.toStdString(), bytes.toStdString())))
        return Ownership::Verified;
    // A partial JSON document can still have a recognizable Loom envelope.
    if (bytes.contains("requirements-coverage/v1") ||
        (bytes.contains("\"identity\"") && bytes.contains("\"plan\"")) ||
        (bytes.contains("\"material\"") && bytes.contains("\"snapshot\"")) ||
        (bytes.contains("\"checksum\"") && bytes.contains("\"steps\"")))
        return Ownership::Uncertain;
    return Ownership::Unrelated;
}

Ownership receiptRecord(const QString& stem, const QByteArray& bytes)
{
    if (receipt::ownsReceipt(stem, bytes)) return Ownership::Verified;
    if (bytes.isEmpty() || bytes.contains(stem.toLatin1()) || bytes.contains("\"parent\"") ||
        (bytes.contains("\"format\"") && (bytes.contains("\"child\"") || bytes.contains("\"children\""))))
        return Ownership::Uncertain;
    return Ownership::Unrelated;
}

class Removal final {
public:
    void collect(const QString& workflows, const QString& questions)
    {
        if (!workflows.isEmpty()) {
            const QDir dir(fixedDrivePath(workflows));
            checkpoints(dir, false);
            checkpoints(QDir(dir.filePath("templates/requirements-coverage-v1")), true);
            receipts(QDir(dir.filePath("delegations")));
        }
        if (!questions.isEmpty()) database(QDir(fixedDrivePath(questions)));
    }

    void commit()
    {
        // Preflight all configured locations before disposing any verified handle.
        // Remove initialization flags first. If a later step fails the remaining
        // checkpoint can still be verified and removed on a subsequent call.
        for (auto& lock : locks_) requestDisposition(lock);
        for (auto& file : files_) requestDisposition(file);
        // Only markers containing a verified receipt alone were collected.
        // Windows refuses disposition if an unrelated entry appeared meanwhile.
        for (auto& marker : markers_) requestDisposition(marker);
    }

private:
    bool enter(const QDir& dir, Kind kind)
    {
        const auto path = dir.absolutePath();
        if (!pins_.hold(path)) return false;
        auto handle = openExisting(path, FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE);
        if (!handle) fail(QStringLiteral("Agent 数据目录已变化。"));
        const auto data = information(handle, path, true);
        return seen_.emplace(kind, data.dwVolumeSerialNumber, data.nFileIndexHigh, data.nFileIndexLow).second;
    }

    void checkpoints(const QDir& dir, bool coverage)
    {
        if (!enter(dir, coverage ? Kind::Coverage : Kind::Material)) return;
        std::set<QString> initialized, unexpectedLocks, saved;
        enumerate(dir, [&](const QString& name, bool directory) {
            const auto stem = name.left(64);
            const auto suffix = name.mid(64);
            if (directory || !receipt::validDigest(stem) ||
                (suffix != ".json" && suffix != ".json.tmp" && suffix != ".lock")) return;
            const auto path = dir.filePath(name);
            auto file = openFile(path, true);
            if (!file) uncertain(path);
            if (suffix == ".lock") {
                if (readBytes(file, 2, path) == "1") {
                    initialized.insert(stem);
                    locks_.push_back(std::move(file));
                } else unexpectedLocks.insert(stem);
                return;
            }
            const auto bytes = contents(file, path, coverage ? 16 * 1024 * 1024 : 64 * 1024);
            if (!verified(checkpointRecord(coverage, stem, bytes), path)) return;
            if (suffix == ".json") saved.insert(stem);
            files_.push_back(std::move(file));
        });
        for (const auto& stem : initialized)
            if (!saved.count(stem)) uncertain(dir.filePath(stem + ".json"));
        for (const auto& stem : unexpectedLocks)
            if (saved.count(stem)) uncertain(dir.filePath(stem + ".lock"));
    }

    void receipts(const QDir& dir)
    {
        if (!enter(dir, Kind::Delegation)) return;
        enumerate(dir, [&](const QString& stem, bool directory) {
            if (!directory || !receipt::validDigest(stem)) return;
            const receipt::ParentPaths paths{dir.absolutePath(), stem};
            auto marker = openExisting(paths.marker(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | DELETE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE);
            if (!marker) uncertain(paths.marker());
            information(marker, paths.marker(), true);
            bool other = false, found = false;
            enumerate(QDir(paths.marker()), [&](const QString& name, bool nested) {
                if (name == "receipt.json" && !nested) found = true;
                else other = true;
            });
            if (!found) {
                // A bare marker blocks dispatch even when its receipt is lost.
                if (!other) uncertain(paths.marker());
                return;
            }
            auto file = openFile(paths.receipt(), true);
            if (!file) uncertain(paths.receipt());
            if (!verified(receiptRecord(stem, contents(file, paths.receipt(), 4096)), paths.receipt())) return;
            if (openFile(paths.lock(), false)) fail(QStringLiteral("Agent 委派回执仍在使用中。"));
            files_.push_back(std::move(file));
            if (!other) markers_.push_back(std::move(marker));
            else retained_.push_back(std::move(marker));
        });
    }

    void database(const QDir& dir)
    {
        if (!enter(dir, Kind::Question)) return;
        const auto path = dir.filePath("question-runs.sqlite3");
        auto file = openFile(path, false);
        if (!file) {
            for (const auto suffix : {"-wal", "-shm", "-journal"})
                if (openFile(path + suffix, false)) uncertain(path + suffix);
            return;
        }
        if (!verified(questionDatabase(path), path)) return;
        const auto proof = information(file, path, false);
        file.reset();
        file = openFile(path, true);
        if (!file || !sameFile(proof, information(file, path, false)))
            fail(QStringLiteral("Agent 提问记录在检查期间已变化。"));
        for (const auto suffix : {"-wal", "-shm", "-journal"}) {
            const auto candidate = path + suffix;
            auto sidecar = openFile(candidate, true);
            if (!sidecar) continue;
            if (!validSidecar(sidecar, candidate, suffix)) fail(QStringLiteral("无法确认 Agent 提问库附属文件。"));
            files_.push_back(std::move(sidecar));
        }
        files_.push_back(std::move(file));
    }

    DirectoryPins pins_;
    std::set<std::tuple<Kind, DWORD, DWORD, DWORD>> seen_;
    std::vector<File> locks_, files_, markers_, retained_;
};

QString directory(const QJsonObject& settings, const QString& key)
{
    const auto value = settings.value(key);
    if (value.isUndefined()) return {};
    if (!value.isString() || !QDir::isAbsolutePath(value.toString()))
        fail(QStringLiteral("无法确认 Agent 的目录配置。"));
    return fixedDrivePath(value.toString());
}
}

plugin_runtime::Result<void> deleteAgentLocalData(const QString& appData, const QStringList& configurations)
{
    using Result = plugin_runtime::Result<void>;
    try {
        Removal plan;
        const QDir base(plugin_runtime::module::local_data::fixedDrivePath(appData));
        plan.collect(base.filePath("loom-ai-agent/workflows"), base.filePath("loom-ai-agent/questions"));
        for (const auto& config : configurations) {
            if (config.trimmed().isEmpty()) continue;
            const auto settings = QJsonDocument::fromJson(config.toUtf8());
            if (!settings.isObject()) return Result::failure(plugin_runtime::makeError(
                plugin_runtime::ErrorCode::ConfigInvalid, "Invalid Agent data location configuration"));
            plan.collect(directory(settings.object(), "workflowDir"), directory(settings.object(), "questionJournalDir"));
        }
        plan.commit();
        return Result::success();
    } catch (const std::exception& error) {
        return Result::failure(plugin_runtime::makeError(plugin_runtime::ErrorCode::ConfigIo, error.what()));
    }
}
} // namespace loom_ai
