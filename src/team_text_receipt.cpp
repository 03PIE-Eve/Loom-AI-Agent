#include "team_text_receipt.hpp"

#include <loom_ai/delegated_review.hpp>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <mutex>
#include <utility>

namespace loom_ai::delegation {
namespace {

namespace disk = receipt_detail;
using TeamRole = ports::TeamTextRole;
using Statuses = std::array<ReceiptStatus, 2>;
constexpr std::array<TeamRole, 2> roles{TeamRole::Reviewer, TeamRole::Summarizer};

struct Record {
    QString identity;
    std::array<QString, 2> children;
    Statuses statuses{ReceiptStatus::Accepted, ReceiptStatus::Accepted};
};

std::size_t roleIndex(TeamRole role)
{
    switch (role) {
    case TeamRole::Reviewer: return 0;
    case TeamRole::Summarizer: return 1;
    }
    throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid team text receipt role");
}

Record expectedRecord(const ports::TeamTextIdentity& identity)
{
    if (!ports::validTeamTextIdentity(identity))
        throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid team text receipt identity");

    const auto& owner = identity.owner;
    const QJsonArray scope{QStringLiteral("loom.ai.team-text-receipt-owner/v2"), owner.historyId, owner.conversationId,
        owner.workspaceId, owner.taskId, owner.runId, identity.definitionId, identity.summarySkillToken,
        QString::fromLatin1(identity.inputSha256), QString::fromLatin1(identity.modelBindingSha256)};
    return {disk::sha256(QJsonDocument(scope).toJson(QJsonDocument::Compact)),
        {ports::teamTextChildId(identity, TeamRole::Reviewer), ports::teamTextChildId(identity, TeamRole::Summarizer)}};
}

QByteArray encode(const disk::ParentPaths& paths, const Record& record)
{
    QJsonArray children;
    for (std::size_t i = 0; i < roles.size(); ++i) {
        children.append(QJsonObject{{QStringLiteral("role"), ports::teamTextRoleId(roles[i])},
            {QStringLiteral("child"), record.children[i]}, {QStringLiteral("status"), QString(disk::statusName(record.statuses[i]))}});
    }
    QJsonObject body{{QStringLiteral("format"), 2}, {QStringLiteral("parent"), paths.parent},
        {QStringLiteral("identity"), record.identity}, {QStringLiteral("children"), children}};
    body.insert(QStringLiteral("sha256"), disk::sha256(QJsonDocument(body).toJson(QJsonDocument::Compact)));
    return QJsonDocument(body).toJson(QJsonDocument::Compact);
}

[[noreturn]] void invalidStoredReceipt()
{
    throw ReceiptError(ReceiptErrorCode::Storage, "Invalid team text receipt");
}

Record decode(const disk::ParentPaths& paths, const QJsonObject& body, const QByteArray& bytes)
{
    Record record;
    record.identity = body.value(QStringLiteral("identity")).toString();
    const auto children = body.value(QStringLiteral("children")).toArray();
    if (children.size() != static_cast<int>(roles.size()) || !disk::validDigest(record.identity)) invalidStoredReceipt();
    for (std::size_t i = 0; i < roles.size(); ++i) {
        const auto child = children.at(static_cast<int>(i)).toObject();
        const auto status = disk::readStatus(child.value(QStringLiteral("status")).toString());
        record.children[i] = child.value(QStringLiteral("child")).toString();
        if (!status || child.value(QStringLiteral("role")).toString() != ports::teamTextRoleId(roles[i]) ||
            !disk::validDigest(record.children[i])) invalidStoredReceipt();
        record.statuses[i] = *status;
    }
    if (record.children[0] == record.children[1] || bytes != encode(paths, record)) invalidStoredReceipt();
    return record;
}

std::optional<Statuses> recover(const disk::ParentPaths& paths, const QString& runId, const Record& expected)
{
    const auto bytes = disk::read(paths);
    if (!bytes) return {};
    const auto body = QJsonDocument::fromJson(*bytes).object();
    if (body.value(QStringLiteral("format")).toInt() == 1) {
        // Verify the old record but leave it for its original reader to recover.
        disk::decodeSingle(paths, ports::delegatedReviewChildId(runId), *bytes);
        throw ReceiptError(ReceiptErrorCode::Duplicate, "Parent Run is already bound to a single delegated child");
    }
    auto saved = decode(paths, body, *bytes);
    if (saved.identity != expected.identity || saved.children != expected.children)
        throw ReceiptError(ReceiptErrorCode::Duplicate, "Parent Run is already bound to another team text identity");

    bool changed = false;
    for (auto& status : saved.statuses) {
        if (disk::unsettled(status)) {
            status = ReceiptStatus::Interrupted;
            changed = true;
        }
    }
    if (changed) disk::write(paths, encode(paths, saved));
    return saved.statuses;
}

} // namespace

struct TeamTextReceipt::State {
    State(const QString& directory, const ports::TeamTextIdentity& identity)
        : paths(disk::parentPaths(directory, identity.owner.runId)), record(expectedRecord(identity)), lease(paths.lock())
    {
        disk::createStore(paths);
        disk::acquire(lease);
        if (recover(paths, identity.owner.runId, record))
            throw ReceiptError(ReceiptErrorCode::Duplicate, "Parent Run already has a team text receipt");
        disk::createMarker(paths);
        disk::write(paths, encode(paths, record));
    }

    void save(std::size_t index, ReceiptStatus status)
    {
        auto next = record;
        next.statuses[index] = status;
        disk::write(paths, encode(paths, next));
        record = std::move(next);
    }

    disk::ParentPaths paths;
    Record record;
    QLockFile lease;
    std::mutex writer;
};

TeamTextReceipt::TeamTextReceipt(const QString& directory, const ports::TeamTextIdentity& identity)
    : state_(std::make_unique<State>(directory, identity)) {}

TeamTextReceipt::~TeamTextReceipt() = default;

void TeamTextReceipt::markStarted(TeamRole role)
{
    const auto index = roleIndex(role);
    const std::lock_guard lock(state_->writer);
    if (state_->record.statuses[index] != ReceiptStatus::Accepted)
        throw ReceiptError(ReceiptErrorCode::Invalid, "Team text child cannot start from its saved state");
    state_->save(index, ReceiptStatus::Started);
}

void TeamTextReceipt::settle(TeamRole role, ReceiptStatus status)
{
    const auto index = roleIndex(role);
    const std::lock_guard lock(state_->writer);
    const auto previous = state_->record.statuses[index];
    const bool completed = status == ReceiptStatus::Completed && previous == ReceiptStatus::Started;
    const bool stopped = (status == ReceiptStatus::Failed || status == ReceiptStatus::Cancelled) && disk::unsettled(previous);
    if (!completed && !stopped)
        throw ReceiptError(ReceiptErrorCode::Invalid, "Team text child cannot settle from its saved state");
    state_->save(index, status);
}

std::optional<std::array<ReceiptStatus, 2>> TeamTextReceipt::inspect(const QString& directory,
                                                                   const ports::TeamTextIdentity& identity)
{
    const auto expected = expectedRecord(identity);
    const auto paths = disk::parentPaths(directory, identity.owner.runId);
    if (!disk::hasStore(paths)) return {};
    QLockFile lease(paths.lock());
    disk::acquire(lease);
    return recover(paths, identity.owner.runId, expected);
}

} // namespace loom_ai::delegation
