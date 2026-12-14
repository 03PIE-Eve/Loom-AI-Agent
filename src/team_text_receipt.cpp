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
using TeamError = ports::TeamTextRoleError;
using TeamStatus = ports::TeamTextRoleStatus;
constexpr std::array<TeamRole, 2> roles{TeamRole::Reviewer, TeamRole::Summarizer};

struct OwnerProof {
    QString identity;
    std::array<QString, 2> children;
};

struct Entry {
    QString child, member, capability, generation;
    ReceiptStatus status = ReceiptStatus::Accepted;
    TeamError error = TeamError::None;
    QString outcomeSha256;
};

struct Record {
    int format = 3;
    QString identity;
    std::array<Entry, 2> children;
};

std::size_t roleIndex(TeamRole role)
{
    switch (role) {
    case TeamRole::Reviewer: return 0;
    case TeamRole::Summarizer: return 1;
    }
    throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid team text receipt role");
}

Member expectedMember(std::size_t index)
{
    return describe(index == 0 ? Role::Reviewer : Role::Summarizer);
}

OwnerProof expectedOwner(const ports::TeamTextIdentity& identity)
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

Record initialRecord(const ports::TeamTextIdentity& identity, const team_text::Assignments& assignments)
{
    const auto owner = expectedOwner(identity);
    if (assignments[0].generation != assignments[1].generation)
        throw ReceiptError(ReceiptErrorCode::Invalid, "Team board assignments must share one mounted generation");
    Record record;
    record.identity = owner.identity;
    for (std::size_t i = 0; i < roles.size(); ++i) {
        const auto& item = assignments[i];
        const auto member = expectedMember(i);
        const ports::TeamTextChild expected{identity, roles[i], owner.children[i]};
        if (!ports::sameTeamTextChild(item.child, expected) || item.memberId != QLatin1String(member.id) ||
            item.capability != QLatin1String(member.capability) || !team_text::validGeneration(item.generation))
            throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid team board assignment");
        record.children[i] = {item.child.childId, item.memberId, item.capability, item.generation};
    }
    return record;
}

QString errorName(TeamError error)
{
    switch (error) {
    case TeamError::None: return QStringLiteral("none");
    case TeamError::Refused: return QStringLiteral("refused");
    case TeamError::Unavailable: return QStringLiteral("unavailable");
    case TeamError::ModelFailed: return QStringLiteral("model_failed");
    case TeamError::InvalidReply: return QStringLiteral("invalid_reply");
    }
    return {};
}

std::optional<TeamError> readError(const QString& name)
{
    for (const auto error : {TeamError::None, TeamError::Refused, TeamError::Unavailable, TeamError::ModelFailed, TeamError::InvalidReply})
        if (name == errorName(error)) return error;
    return {};
}

QString outcomeDigest(std::size_t index, const Entry& entry, const QString& text)
{
    const QJsonArray record{QStringLiteral("loom.ai.team-text-board-outcome/v3"), ports::teamTextRoleId(roles[index]),
        entry.child, entry.member, entry.capability, entry.generation, QString(disk::statusName(entry.status)), errorName(entry.error), text};
    return disk::sha256(QJsonDocument(record).toJson(QJsonDocument::Compact));
}

std::optional<ReceiptStatus> validOutcomeStatus(const ports::TeamTextRoleResult& outcome)
{
    if (outcome.status == TeamStatus::Completed && outcome.error == TeamError::None &&
        ports::validTeamTextModelReply(outcome.child, {outcome.child, outcome.text})) return ReceiptStatus::Completed;
    if (outcome.status == TeamStatus::Failed && outcome.error != TeamError::None &&
        !errorName(outcome.error).isEmpty() && outcome.text.isEmpty()) return ReceiptStatus::Failed;
    if (outcome.status == TeamStatus::Cancelled && outcome.error == TeamError::None && outcome.text.isEmpty())
        return ReceiptStatus::Cancelled;
    return {};
}

QByteArray encode(const disk::ParentPaths& paths, const Record& record)
{
    QJsonArray children;
    for (std::size_t i = 0; i < roles.size(); ++i) {
        const auto& entry = record.children[i];
        QJsonObject child{{QStringLiteral("role"), ports::teamTextRoleId(roles[i])},
            {QStringLiteral("child"), entry.child}, {QStringLiteral("status"), QString(disk::statusName(entry.status))}};
        if (record.format == 3) {
            child.insert(QStringLiteral("member"), entry.member);
            child.insert(QStringLiteral("capability"), entry.capability);
            child.insert(QStringLiteral("generation"), entry.generation);
            child.insert(QStringLiteral("error"), errorName(entry.error));
            child.insert(QStringLiteral("outcome_sha256"), entry.outcomeSha256);
        }
        children.append(child);
    }
    QJsonObject body{{QStringLiteral("format"), record.format}, {QStringLiteral("parent"), paths.parent},
        {QStringLiteral("identity"), record.identity}, {QStringLiteral("children"), children}};
    body.insert(QStringLiteral("sha256"), disk::sha256(QJsonDocument(body).toJson(QJsonDocument::Compact)));
    return QJsonDocument(body).toJson(QJsonDocument::Compact);
}

[[noreturn]] void invalidStoredReceipt()
{
    throw ReceiptError(ReceiptErrorCode::Storage, "Invalid team text receipt");
}

bool validStoredOutcome(std::size_t index, const Entry& entry)
{
    if (entry.status == ReceiptStatus::Completed)
        return entry.error == TeamError::None && disk::validDigest(entry.outcomeSha256);
    if (entry.status == ReceiptStatus::Failed || entry.status == ReceiptStatus::Cancelled)
        return (entry.status == ReceiptStatus::Failed) == (entry.error != TeamError::None) &&
            entry.outcomeSha256 == outcomeDigest(index, entry, {});
    return entry.error == TeamError::None && entry.outcomeSha256.isEmpty();
}

Record decode(const disk::ParentPaths& paths, const QJsonObject& body, const QByteArray& bytes)
{
    Record record;
    record.format = body.value(QStringLiteral("format")).toInt();
    record.identity = body.value(QStringLiteral("identity")).toString();
    const auto children = body.value(QStringLiteral("children")).toArray();
    if ((record.format != 2 && record.format != 3) || children.size() != static_cast<int>(roles.size()) ||
        !disk::validDigest(record.identity)) invalidStoredReceipt();
    for (std::size_t i = 0; i < roles.size(); ++i) {
        const auto child = children.at(static_cast<int>(i)).toObject();
        const auto status = disk::readStatus(child.value(QStringLiteral("status")).toString());
        auto& entry = record.children[i];
        entry.child = child.value(QStringLiteral("child")).toString();
        if (!status || child.value(QStringLiteral("role")).toString() != ports::teamTextRoleId(roles[i]) ||
            !disk::validDigest(entry.child)) invalidStoredReceipt();
        entry.status = *status;
        const auto member = expectedMember(i);
        entry.member = QString::fromLatin1(member.id);
        entry.capability = QString::fromLatin1(member.capability);
        if (record.format == 3) {
            entry.generation = child.value(QStringLiteral("generation")).toString();
            const auto error = readError(child.value(QStringLiteral("error")).toString());
            if (!error || child.value(QStringLiteral("member")).toString() != entry.member ||
                child.value(QStringLiteral("capability")).toString() != entry.capability ||
                !team_text::validGeneration(entry.generation)) invalidStoredReceipt();
            entry.error = *error;
            entry.outcomeSha256 = child.value(QStringLiteral("outcome_sha256")).toString();
            if (!validStoredOutcome(i, entry)) invalidStoredReceipt();
        }
    }
    if (record.children[0].child == record.children[1].child ||
        record.children[0].generation != record.children[1].generation ||
        bytes != encode(paths, record)) invalidStoredReceipt();
    return record;
}

std::optional<Record> recover(const disk::ParentPaths& paths, const QString& runId, const OwnerProof& expected)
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
    if (saved.identity != expected.identity || saved.children[0].child != expected.children[0] ||
        saved.children[1].child != expected.children[1])
        throw ReceiptError(ReceiptErrorCode::Duplicate, "Parent Run is already bound to another team text identity");

    bool changed = false;
    for (auto& entry : saved.children) {
        if (disk::unsettled(entry.status)) {
            entry.status = ReceiptStatus::Interrupted;
            changed = true;
        }
    }
    if (changed) disk::write(paths, encode(paths, saved));
    return saved;
}

} // namespace

bool receipt_detail::ownsReceipt(const QString& parent, const QByteArray& bytes)
{
    const auto body = QJsonDocument::fromJson(bytes).object();
    if (!validDigest(parent) || body.value("parent") != parent) return false;
    const ParentPaths paths{{}, parent};
    try {
        if (body.value("format").toInt() == 1) {
            const auto child = body.value("child").toString();
            if (!validDigest(child)) return false;
            // A stored receipt contains only the parent's one-way digest.
            // Verify its canonical encoding, role, status and child digest.
            decodeSingle(paths, body.value("role") == QLatin1String(roleId(Role::Reviewer)) ? child : QString{}, bytes);
        } else {
            decode(paths, body, bytes);
        }
        return true;
    } catch (const ReceiptError&) {
        return false;
    }
}

struct TeamTextReceipt::State {
    State(const QString& directory, const ports::TeamTextIdentity& identity, const team_text::Assignments& expected)
        : paths(disk::parentPaths(directory, identity.owner.runId)), assignments(expected),
          record(initialRecord(identity, assignments)), lease(paths.lock())
    {
        disk::createStore(paths);
        disk::acquire(lease);
        if (recover(paths, identity.owner.runId, {record.identity, {record.children[0].child, record.children[1].child}}))
            throw ReceiptError(ReceiptErrorCode::Duplicate, "Parent Run already has a team text receipt");
        disk::createMarker(paths);
        disk::write(paths, encode(paths, record));
    }

    void save(std::size_t index, Entry entry)
    {
        auto next = record;
        next.children[index] = std::move(entry);
        disk::write(paths, encode(paths, next));
        record = std::move(next);
    }

    disk::ParentPaths paths;
    const team_text::Assignments assignments;
    Record record;
    QLockFile lease;
    std::mutex writer;
};

TeamTextReceipt::TeamTextReceipt(const QString& directory, const ports::TeamTextIdentity& identity,
                                 const team_text::Assignments& assignments)
    : state_(std::make_unique<State>(directory, identity, assignments)) {}

TeamTextReceipt::~TeamTextReceipt() = default;

void TeamTextReceipt::markStarted(const team_text::Assignment& assignment)
{
    const auto index = roleIndex(assignment.child.role);
    const std::lock_guard lock(state_->writer);
    auto entry = state_->record.children[index];
    if (!team_text::sameAssignment(assignment, state_->assignments[index]) || entry.status != ReceiptStatus::Accepted)
        throw ReceiptError(ReceiptErrorCode::Invalid, "Team text child cannot start from its saved state");
    entry.status = ReceiptStatus::Started;
    state_->save(index, std::move(entry));
}

void TeamTextReceipt::settle(const team_text::Assignment& assignment, const ports::TeamTextRoleResult& result)
{
    const auto index = roleIndex(assignment.child.role);
    const auto status = validOutcomeStatus(result);
    const std::lock_guard lock(state_->writer);
    auto entry = state_->record.children[index];
    const bool maySettle = status == ReceiptStatus::Completed ? entry.status == ReceiptStatus::Started : disk::unsettled(entry.status);
    if (!status || !maySettle || !team_text::sameAssignment(assignment, state_->assignments[index]) ||
        !ports::sameTeamTextChild(result.child, assignment.child))
        throw ReceiptError(ReceiptErrorCode::Invalid, "Team text child cannot settle from its saved state");
    entry.status = *status;
    entry.error = result.error;
    entry.outcomeSha256 = outcomeDigest(index, entry, result.text);
    state_->save(index, std::move(entry));
}

std::optional<team_text::BoardSnapshot> TeamTextReceipt::inspect(const QString& directory, const ports::TeamTextIdentity& identity)
{
    const auto expected = expectedOwner(identity);
    const auto paths = disk::parentPaths(directory, identity.owner.runId);
    if (!disk::hasStore(paths)) return {};
    QLockFile lease(paths.lock());
    disk::acquire(lease);
    const auto record = recover(paths, identity.owner.runId, expected);
    if (!record) return {};
    team_text::BoardSnapshot board;
    for (std::size_t i = 0; i < roles.size(); ++i) {
        const auto& entry = record->children[i];
        board[i] = {{{identity, roles[i], entry.child}, entry.member, entry.capability, entry.generation},
                    entry.status, entry.error, entry.outcomeSha256};
    }
    return board;
}

} // namespace loom_ai::delegation
